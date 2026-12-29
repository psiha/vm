////////////////////////////////////////////////////////////////////////////////
///
/// \file resizable_mapping.cpp
/// ---------------------------
///
/// A plain file (no header) mapped whole: the file always holds exactly the
/// bytes of the view, from empty through every growth and shrinkage.
///
////////////////////////////////////////////////////////////////////////////////
//------------------------------------------------------------------------------
#include <psi/vm/containers/allocator.hpp>
#include <psi/vm/mapped_view/ops.hpp>
#include <psi/vm/mapped_view/resizable_mapping.hpp>

#include "refused_growth.hpp"

#include <gtest/gtest.h>

#include <algorithm>
#include <cstddef>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <string>
#include <string_view>
#include <utility>

#ifndef _WIN32
#   include <cerrno>
#endif
//------------------------------------------------------------------------------
namespace psi::vm
{
//------------------------------------------------------------------------------

namespace
{
    class resizable_mapping_test : public testing::Test
    {
    protected:
        void SetUp() override { std::filesystem::remove( path ); }
        void TearDown() override
        {
            storage.close();
            std::error_code ec;
            std::filesystem::remove( path, ec );
            std::filesystem::remove( other, ec );
        }

        static std::string content( char const * const file )
        {
            std::ifstream stream{ file, std::ios::binary };
            return { std::istreambuf_iterator<char>{ stream }, {} };
        }

        std::string_view text() const { return { reinterpret_cast<char const *>( storage.data() ), storage.mapped_size() }; }

        void append( std::string_view const bytes )
        {
            auto const end{ storage.mapped_size() };
            ASSERT_TRUE( storage.expand( end + bytes.size() )() );
            std::memcpy( storage.data() + end, bytes.data(), bytes.size() );
        }

        static constexpr auto path { "resizable_mapping.bin"       };
        static constexpr auto other{ "resizable_mapping_other.bin" };

        resizable_mapping storage;
    };
} // anonymous namespace

TEST_F( resizable_mapping_test, a_missing_file_opens_as_an_empty_one )
{
    EXPECT_FALSE( storage );
    ASSERT_TRUE( storage.open( path )() );
    EXPECT_TRUE ( storage );
    EXPECT_TRUE ( storage.file_backed() );
    EXPECT_EQ   ( storage.data(), nullptr );
    EXPECT_EQ   ( storage. mapped_size(), 0U );
    EXPECT_EQ   ( storage.storage_size(), 0U );
    storage.close();
    EXPECT_FALSE( storage );
    EXPECT_EQ   ( std::filesystem::file_size( path ), 0U );
}

TEST_F( resizable_mapping_test, the_file_holds_the_bytes_of_the_view_and_nothing_else )
{
    for ( auto const allocation : { storage_allocation::on_write, storage_allocation::up_front } )
    {
        std::filesystem::remove( path );
        ASSERT_TRUE( storage.open( path, allocation )() );
        std::string expected;
        // within a page, to its end, past an allocation granule and past a huge page
        for ( std::size_t const size : { 5U, 4091U, 1U, 70'000U, 3U << 20, 7U } )
        {
            std::string const piece( size, static_cast<char>( 'a' + expected.size() % 23 ) );
            append( piece );
            expected += piece;
            ASSERT_TRUE( text() == expected ) << size;
            ASSERT_EQ  ( storage.storage_size(), expected.size() );
        }
        for ( std::size_t const size : { std::size_t{ 2U << 20 }, std::size_t{ 65536 }, std::size_t{ 4097 }, std::size_t{ 10 } } )
        {
            expected.resize( size );
            ASSERT_TRUE( storage.shrink( size )() );
            ASSERT_TRUE( text() == expected ) << size;
            ASSERT_EQ  ( storage.storage_size(), size );
        }
        // what was cut off does not come back
        ASSERT_TRUE( storage.expand( 5000 )() );
        expected.resize( 5000 );
        EXPECT_TRUE( text() == expected );
        storage.close();
        EXPECT_TRUE( content( path ) == expected );
    }
}

TEST_F( resizable_mapping_test, it_shrinks_to_empty_and_grows_again )
{
    ASSERT_TRUE( storage.open( path )() );
    ASSERT_TRUE( storage.shrink( 0 )() ) << "of an empty file";
    append( "first" );
    ASSERT_TRUE( storage.shrink( 0 )() );
    EXPECT_TRUE( storage );
    EXPECT_EQ  ( storage.data(), nullptr );
    EXPECT_EQ  ( std::filesystem::file_size( path ), 0U );
    append( "second" );
    EXPECT_EQ  ( text(), "second" );
    storage.close();
    EXPECT_EQ  ( content( path ), "second" );
}

TEST_F( resizable_mapping_test, an_open_file_is_taken_over_with_its_content )
{
    std::ofstream{ path, std::ios::binary } << "present";
    ASSERT_TRUE( storage.open( create_file( path, create_rw_file_flags() ) )() );
    EXPECT_EQ  ( text(), "present" );
    append( " and new" );
    ASSERT_TRUE( storage.flush_blocking( 7, 8 )() ) << "a range that begins inside a page";
    storage.flush_async( 0, storage.mapped_size() );
    ASSERT_TRUE( storage.shrink( 3 )() );
    ASSERT_TRUE( flush_blocking( storage.underlying_file() )() );
    auto moved{ std::move( storage ) };
    EXPECT_FALSE( storage ); // NOLINT(bugprone-use-after-move): a moved from mapping is a closed one
    EXPECT_EQ   ( moved.mapped_size(), 3U );
    moved.close();
    EXPECT_EQ   ( content( path ), "pre" );
}

TEST_F( resizable_mapping_test, a_file_that_does_not_open_is_an_error_with_its_reason )
{
    auto const opened{ storage.open( "no such directory/file" )() };
    ASSERT_FALSE( opened );
#ifdef _WIN32
    EXPECT_EQ( opened.error().value, static_cast<error::value_type>( ERROR_PATH_NOT_FOUND ) );
#else
    EXPECT_EQ( opened.error().value, ENOENT );
#endif
    EXPECT_FALSE( storage );
}

TEST_F( resizable_mapping_test, growth_allocates_storage_up_front_on_request )
{
    std::size_t constexpr size{ std::size_t{ 8 } << 20 };
    ASSERT_TRUE( storage.open( path, storage_allocation::up_front )() );
    append( "x" );
    ASSERT_TRUE( storage.expand( size )() );
    auto const allocated{ get_allocated_size( storage.underlying_file() ) };
    EXPECT_GE( allocated, size ); // nothing was written to the new bytes
    // by many small steps: the storage follows the length
    for ( auto i{ 0U }; i < 1000; ++i )
        ASSERT_TRUE( storage.expand( storage.mapped_size() + 200 )() );
    EXPECT_LE( get_allocated_size( storage.underlying_file() ), size + ( std::size_t{ 4 } << 20 ) );
}

TEST_F( resizable_mapping_test, the_allocator_reports_failure_and_shrinks )
{
    allocator_backing_mapping backing;
    EXPECT_FALSE( backing.open( "no such directory/file" )() );
    std::ofstream{ path, std::ios::binary } << "0123456789";
    {
        auto const opened{ backing.open( path )() };
        ASSERT_TRUE( opened );
        EXPECT_EQ  ( *opened, 10U );
    }
    EXPECT_TRUE( backing.expand( 100'000 ) );
    EXPECT_EQ  ( backing.mapped_size(), 100'000U );
    backing.shrink( 4 );
    EXPECT_EQ  ( backing.size(), 4U );
    EXPECT_EQ  ( std::memcmp( backing.data(), "0123", 4 ), 0 );
    backing.shrink( 0 );
    EXPECT_NE  ( backing.initial_allocation( 8 ), nullptr );
    EXPECT_EQ  ( backing.size(), 8U );
}

#ifdef _WIN32
namespace
{
    mapping map_file( char const * const file, flags::access_privileges::value_type const access, std::uint64_t const size )
    {
        using ap = flags::access_privileges;
        return create_mapping( create_file( file, create_rw_file_flags() ), ap::object{ access }, ap::child_process::does_not_inherit, flags::mapping::share_mode::shared, size );
    }
} // anonymous namespace

TEST_F( resizable_mapping_test, a_view_that_cannot_be_mapped_is_an_error_with_its_reason )
{
    std::ofstream{ path, std::ios::binary } << "0123456789";
    auto section{ map_file( path, flags::access_privileges::read, 10 ) };
    ASSERT_TRUE( section );
    ::SetLastError( ERROR_ALREADY_EXISTS ); // of an earlier call
    auto const view{ read_only_mapped_view::map( section, 0, 100'000 )() }; // past the end of the section
    ASSERT_FALSE( view );
    EXPECT_EQ( view.error().value, static_cast<error::value_type>( ERROR_ACCESS_DENIED ) );
}

// What a failure to make the section again leaves behind.
TEST_F( resizable_mapping_test, a_mapping_that_lost_its_section_resizes_its_file )
{
    for ( std::uint64_t const size : { 0U, 4U, 10U, 20U } )
    {
        std::ofstream{ path, std::ios::binary | std::ios::trunc } << "0123456789";
        auto section{ map_file( path, flags::access_privileges::readwrite, 10 ) };
        ASSERT_TRUE( section );
        static_cast<handle &>( section ).close();
        ASSERT_TRUE( set_size( section, size )() );
        EXPECT_EQ  ( get_size( section.underlying_file() ), size );
        EXPECT_EQ  ( get_size( section ), size );
    }
}
#endif // _WIN32

#ifndef _WIN32 // Windows neither renames over nor deletes a mapped file
TEST_F( resizable_mapping_test, it_stays_with_its_file_whatever_happens_to_the_name )
{
    ASSERT_TRUE( storage.open( path, storage_allocation::up_front )() );
    ASSERT_TRUE( std::filesystem::remove( path ) );
    std::string const first( 10'000, 'a' );
    append( first ); // a mapping of a new file at the path would end where that one does
    EXPECT_TRUE( text() == first );
    EXPECT_FALSE( std::filesystem::exists( path ) );

    std::ofstream{ other, std::ios::binary } << "short";
    std::filesystem::rename( other, path );
    ASSERT_TRUE( storage.shrink( 9'000 )() );
    append( "b" );
    EXPECT_TRUE( text() == first.substr( 0, 9'000 ) + "b" );
    EXPECT_EQ  ( content( path ), "short" );
}

TEST_F( resizable_mapping_test, a_refused_growth_leaves_the_file_and_the_view_as_they_were )
{
    for ( auto const allocation : { storage_allocation::on_write, storage_allocation::up_front } )
    {
        std::filesystem::remove( path );
        ASSERT_TRUE( storage.open( path, allocation )() );
        append( "kept" );
        {
            file_size_limit const limit{ 10'000 };
            auto const grown{ storage.expand( 100'000 )() };
            EXPECT_FALSE( grown );
            if ( !grown )
                EXPECT_EQ( grown.error().value, EFBIG );
        }
        EXPECT_EQ( text(), "kept" );
        EXPECT_EQ( storage.storage_size(), 4U );
        append( " and grown" );
        EXPECT_EQ( text(), "kept and grown" );
        storage.close();
    }
}
#endif // !_WIN32

//------------------------------------------------------------------------------
} // namespace psi::vm
//------------------------------------------------------------------------------
