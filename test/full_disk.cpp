////////////////////////////////////////////////////////////////////////////////
///
/// \file full_disk.cpp
/// -------------------
///
/// storage_allocation::up_front, on a disk that is really full: a growth fails,
/// and the containers that keep their storage in a file stay what they were and
/// can be used on.
///
/// The tests make a small filesystem of their own on Linux. Elsewhere, and to
/// test on another filesystem, PSI_VM_SMALL_DISK names an empty directory on one
/// of 1 to 200 MiB.
///
////////////////////////////////////////////////////////////////////////////////
//------------------------------------------------------------------------------
#include <psi/vm/containers/allocator.hpp>
#include <psi/vm/containers/b+tree.hpp>
#include <psi/vm/containers/vm_vector.hpp>
#include <psi/vm/mapped_view/resizable_mapping.hpp>

#include "refused_growth.hpp"

#include <gtest/gtest.h>

#include <algorithm>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <numeric>
#include <ranges>
#include <string>
#include <system_error>
#include <vector>

#ifndef _WIN32
#   include <cerrno>
#   include <csignal>
#   include <sys/wait.h>
#   include <unistd.h>
#endif
#ifdef __linux__
#   include <fcntl.h>
#   include <sched.h>
#   include <sys/mount.h>
#endif
//------------------------------------------------------------------------------
namespace psi::vm
{
//------------------------------------------------------------------------------

namespace
{
    auto constexpr create{ flags::named_object_construction_policy::create_new_or_truncate_existing };
    auto constexpr reopen{ flags::named_object_construction_policy::open_existing                   };

    using file_vector = vm_vector<std::uint64_t, std::uint32_t>;
    using file_tree   = bptree_set<std::uint64_t>;

    // With storage_allocation::up_front. (Windows: a file is as long as the
    // capacity, and has the storage for it.)
#ifdef _WIN32
    bool constexpr capacity_is_free{ false };
#else
    bool constexpr capacity_is_free{ true  };
#endif

    enum exit_code : int { passed, no_filesystem, failed }; // from failed on: which check
#   define PSI_VM_CHECK( ... ) do { if ( !( __VA_ARGS__ ) ) return static_cast<exit_code>( failed + __LINE__ % 200 ); } while ( false )

    std::uintmax_t free_space( std::filesystem::path const & disk ) { return std::filesystem::space( disk ).available; }

    // (some filesystems count the space of a deleted file as used for a while)
    std::size_t    too_much  ( std::filesystem::path const & disk ) { return static_cast<std::size_t>( 2 * std::filesystem::space( disk ).capacity ); }

    using scenario = exit_code ( * )( std::filesystem::path const & disk, storage_allocation );

    exit_code mapping_on_a_full_disk( std::filesystem::path const & disk, storage_allocation const allocation )
    {
        auto const path{ ( disk / "file" ).string() };
        resizable_mapping storage;
        PSI_VM_CHECK( storage.open( path.c_str(), allocation )() && storage.expand( 5 )() );
        std::memcpy( storage.data(), "kept\n", 5 );
        auto const target{ too_much( disk ) };
        auto const room  { free_space( disk ) };
        auto const grown { storage.expand( target )() };
        if ( grown )
        {
            std::memset( storage.data(), 'x', target ); // SIGBUS
            return failed;
        }
#   ifdef _WIN32
        PSI_VM_CHECK( grown.error().value == ERROR_DISK_FULL );
#   else
        PSI_VM_CHECK( grown.error().value == ENOSPC );
#   endif
        PSI_VM_CHECK( ( storage.mapped_size() == 5 ) && ( storage.storage_size() == 5 ) && ( std::memcmp( storage.data(), "kept\n", 5 ) == 0 ) );
        PSI_VM_CHECK( free_space( disk ) + 65536 >= room );
        PSI_VM_CHECK( storage.expand( 1000 )() );
        return passed;
    }

    exit_code allocator_on_a_full_disk( std::filesystem::path const & disk, storage_allocation const allocation )
    {
        allocator_backing_mapping storage;
        PSI_VM_CHECK( storage.open( ( disk / "file" ).string().c_str(), allocation )() );
        PSI_VM_CHECK( storage.expand( 5 ) );
        std::memcpy( storage.data(), "kept\n", 5 );
        auto const target{ too_much( disk ) };
        if ( storage.expand( target ) )
        {
            std::memset( storage.data(), 'x', target ); // SIGBUS
            return failed;
        }
        PSI_VM_CHECK( ( storage.size() == 5 ) && ( std::memcmp( storage.data(), "kept\n", 5 ) == 0 ) && storage.expand( 1000 ) );
        return passed;
    }

    exit_code vector_on_a_full_disk( std::filesystem::path const & disk, storage_allocation const allocation )
    {
        auto const path{ ( disk / "vector" ).string() };
        auto const has { []( file_vector const & vector, std::uint32_t const size )
        {
            return ( vector.size() == size ) && std::ranges::equal( vector, std::views::iota( std::uint64_t{ 0 }, std::uint64_t{ size } ) );
        } };
        std::uint32_t size;
        {
            file_vector vector;
            PSI_VM_CHECK( vector.map_file( path.c_str(), create, {}, size_check::strict, allocation )() );
            auto const room{ free_space( disk ) };
            if ( !refused( [ & ] { vector.grow_to( static_cast<std::uint32_t>( too_much( disk ) / sizeof( vector[ 0 ] ) ), default_init ); } ) )
            {
                std::ranges::fill( vector, 1U ); // SIGBUS
                return failed;
            }
            PSI_VM_CHECK( vector.empty() && ( free_space( disk ) + 65536 >= room ) ); // what the growth had got until it failed is free again
            if ( !refused( [ & ] { for ( ;; ) vector.push_back( vector.size() ); } ) ) // SIGBUS
                return failed;
            size = vector.size();
            PSI_VM_CHECK( ( size > 10'000 ) && has( vector, size ) );
            PSI_VM_CHECK( refused( [ & ] { vector.grow_to( 2 * size    , default_init ); } ) && has( vector, size ) );
            // room to grow into is not storage: it is the growth into it that fails
            auto const reserved{ !refused( [ & ] { vector.reserve( static_cast<std::uint32_t>( too_much( disk ) / sizeof( vector[ 0 ] ) ) ); } ) };
            PSI_VM_CHECK( ( reserved == capacity_is_free || allocation == storage_allocation::on_write ) && has( vector, size ) );
            if ( !refused( [ & ] { for ( ;; ) vector.push_back( vector.size() ); } ) ) // SIGBUS
                return failed;
            size = vector.size();
            PSI_VM_CHECK( has( vector, size ) );
            PSI_VM_CHECK( refused( [ & ] { vector.grow_to( std::max( vector.capacity(), 2 * size ) + 1, default_init ); } ) && has( vector, size ) );
            // a copy-on-write copy grows in memory
            {
                auto copy{ vector };
                for ( auto i{ 0U }; i < 10'000; ++i )
                    copy.push_back( copy.size() );
                PSI_VM_CHECK( has( copy, size + 10'000 ) );
            }
            // a vector made smaller gives room to itself...
            vector.shrink_to( 5'000 );
            vector.shrink_to_fit();
            for ( auto i{ 0U }; i < 5'000; ++i )
                vector.push_back( vector.size() );
            PSI_VM_CHECK( has( vector, 10'000 ) );
            // ...and to others, and takes what they leave (a full APFS disk keeps
            // the blocks of a file that got shorter, whoever made it shorter)
            auto const gives_back{ get_allocated_size( vector.underlying_file() ) < ( std::uint64_t{ 1 } << 20 ) };
#       ifndef __APPLE__
            PSI_VM_CHECK( gives_back );
#       endif
            if ( gives_back )
            {
                file_vector other;
                PSI_VM_CHECK( other.map_file( ( disk / "other" ).string().c_str(), create, {}, size_check::strict, allocation )() );
                PSI_VM_CHECK( refused( [ & ] { for ( ;; ) other.push_back( other.size() ); } ) );
                PSI_VM_CHECK( refused( [ & ] { for ( ;; ) vector.push_back( vector.size() ); } ) );
                size = vector.size();
                PSI_VM_CHECK( has( vector, size ) && has( other, other.size() ) );
                // no room for a new file either
                while ( !refused( [ & ] { other.grow_by( 512, default_init ); } ) ) {}
                file_vector third;
                PSI_VM_CHECK( !third.map_file( ( disk / "third" ).string().c_str(), create, header_info{ 65536, header_info::minimal_data_alignment }, size_check::strict, allocation )() );
            }
            else
            {
                size = vector.size();
            }
        }
        file_vector vector;
        PSI_VM_CHECK( vector.map_file( path.c_str(), reopen, {}, size_check::strict, allocation )() && has( vector, size ) );
        return passed;
    }

    exit_code tree_on_a_full_disk( std::filesystem::path const & disk, storage_allocation const allocation )
    {
        auto const path{ ( disk / "tree" ).string() };
        auto const key { []( std::uint64_t const i ) { return i * 0x9E37'79B9'7F4A'7C15U; } }; // each a different one, in no order
        auto const has { [ & ]( file_tree const & tree, std::uint64_t const size )
        {
            return ( tree.size() == size )
                && ( static_cast<std::uint64_t>( std::ranges::distance( tree ) ) == size )
                && std::ranges::is_sorted( tree )
                && std::ranges::all_of( std::views::iota( std::uint64_t{ 0 }, size ), [ & ]( auto const i ) { return tree.contains( key( i ) ); } );
        } };
        std::uint64_t size{ 0 };
        {
            file_tree tree;
            PSI_VM_CHECK( tree.map_file( path.c_str(), create, {}, allocation )() );
            if ( !refused( [ & ] { for ( ;; ++size ) tree.insert( key( size ) ); } ) ) // SIGBUS
                return failed;
            PSI_VM_CHECK( ( size > 10'000 ) && has( tree, size ) );
            std::vector<std::uint64_t> const many{ std::from_range, std::views::iota( std::uint64_t{ 0 }, 2 * size ) };
            PSI_VM_CHECK( refused( [ & ] { tree.insert_presorted( many ); } ) && has( tree, size ) );
            // erased keys give room to others
            for ( std::uint64_t i{ size / 2 }; i < size; ++i )
                tree.erase( key( i ) );
            for ( std::uint64_t i{ size / 2 }; i < size / 4 * 3; ++i )
                tree.insert( key( i ) );
            size = size / 4 * 3;
            PSI_VM_CHECK( has( tree, size ) );
        }
        file_tree tree;
        PSI_VM_CHECK( tree.map_file( path.c_str(), reopen, {}, allocation )() && has( tree, size ) );
        return passed;
    }

#ifndef __APPLE__ // (see allocate_holes())
    // Holes that the file had when it was opened are a part of it too.
    exit_code holes_on_a_full_disk( std::filesystem::path const & disk, storage_allocation const allocation )
    {
        auto const path  { ( disk / "holes" ).string() };
        auto const target{ too_much( disk ) };
        {
            auto file{ create_file( path.c_str(), create_rw_file_flags() ) };
            PSI_VM_CHECK( file );
            make_sparse( file );
            PSI_VM_CHECK( set_size( file, target )() );
        }
        resizable_mapping storage;
        auto const opened{ storage.open( path.c_str(), allocation )() };
        if ( opened )
        {
            std::memset( storage.data(), 'x', target ); // SIGBUS
            return failed;
        }
        PSI_VM_CHECK( !storage && ( std::filesystem::file_size( path ) == target ) );
        {
            auto file{ create_file( path.c_str(), create_rw_file_flags() ) };
            PSI_VM_CHECK( set_size( file, target / 4 )() );
        }
        PSI_VM_CHECK( storage.open( path.c_str(), allocation )() && ( get_allocated_size( storage.underlying_file() ) >= target / 4 ) );
        std::memset( storage.data(), 'x', target / 4 );
        return passed;
    }
#endif
#   undef PSI_VM_CHECK

#ifdef __linux__
    // A filesystem of 1 MiB that only this process sees.
    bool mount_a_small_disk( char const * const directory )
    {
        auto const uid{ ::getuid() };
        auto const gid{ ::getgid() };
        if ( ::unshare( CLONE_NEWUSER | CLONE_NEWNS ) != 0 )
            return false;
        auto const put{ []( char const * const file, std::string const & line ) noexcept
        {
            auto const handle { ::open( file, O_WRONLY | O_CLOEXEC ) };
            auto const written{ ::write( handle, line.data(), line.size() ) };
            ::close( handle );
            return written == static_cast<ssize_t>( line.size() );
        } };
        // (a file cannot be created by a user or a group without a number)
        return put( "/proc/self/setgroups", "deny" )
            && put( "/proc/self/uid_map", "0 " + std::to_string( uid ) + " 1" )
            && put( "/proc/self/gid_map", "0 " + std::to_string( gid ) + " 1" )
            && ( ::mount( nullptr, "/", nullptr, MS_REC | MS_PRIVATE, nullptr ) == 0 )
            && ( ::mount( "tmpfs", directory, "tmpfs", 0, "size=1m" ) == 0 );
    }
#endif // __linux__

    class full_disk : public testing::TestWithParam<std::pair<char const *, scenario>>
    {
    protected:
        void TearDown() override
        {
            if ( disk )
                for ( auto const name : { "file", "vector", "other", "third", "tree", "holes" } )
                {
                    std::error_code ec;
                    std::filesystem::remove( std::filesystem::path{ disk } / name, ec );
                }
        }

        exit_code run( storage_allocation const allocation ) const
        {
#       ifdef __linux__
            if ( !disk )
                return mount_a_small_disk( "/tmp" ) ? GetParam().second( "/tmp", allocation ) : no_filesystem;
#       endif
            return disk ? GetParam().second( disk, allocation ) : no_filesystem;
        }

        char const * const disk{ std::getenv( "PSI_VM_SMALL_DISK" ) };
    };
} // anonymous namespace

TEST_P( full_disk, is_an_error_of_the_growth )
{
#ifdef _WIN32
    auto const result{ run( storage_allocation::up_front ) };
#else
    auto const run_in_a_process{ [ this ]( storage_allocation const allocation )
    {
        auto const pid{ ::fork() };
        if ( pid == 0 )
        {
            std::signal( SIGBUS, SIG_DFL ); // (not a sanitizer's)
            auto result{ static_cast<int>( failed ) };
            try { result = run( allocation ); } catch ( ... ) {}
            ::_exit( result );
        }
        int status{ -1 };
        EXPECT_EQ( ::waitpid( pid, &status, 0 ), pid );
        return status;
    } };
    auto const status{ run_in_a_process( storage_allocation::up_front ) };
    ASSERT_TRUE( WIFEXITED( status ) ) << "signal " << WTERMSIG( status );
    auto const result{ WEXITSTATUS( status ) };
#endif
    if ( result == no_filesystem )
        GTEST_SKIP() << "no filesystem of its own for this process: name one with PSI_VM_SMALL_DISK";
    EXPECT_EQ( result, passed );

#ifdef __linux__
    TearDown();
    auto const without{ run_in_a_process( storage_allocation::on_write ) };
    EXPECT_TRUE( WIFSIGNALED( without ) && ( WTERMSIG( without ) == SIGBUS ) ) << "status " << without << ": without the option it is the store that fails, so the test above shows something";
#endif
}

// (named here because MSVC takes no preprocessor directive in the arguments of a macro)
static auto const growing_files
{
    testing::Values
    (
        std::pair{ "mapping"  , &  mapping_on_a_full_disk },
        std::pair{ "allocator", &allocator_on_a_full_disk },
        std::pair{ "vector"   , &   vector_on_a_full_disk },
#   ifndef __APPLE__
        std::pair{ "holes"    , &    holes_on_a_full_disk },
#   endif
        std::pair{ "tree"     , &     tree_on_a_full_disk }
    )
};

INSTANTIATE_TEST_SUITE_P( , full_disk, growing_files, []( auto const & info ) { return info.param.first; } );

////////////////////////////////////////////////////////////////////////////////
// The option
////////////////////////////////////////////////////////////////////////////////

namespace
{
    class storage_allocation_test : public testing::Test
    {
    protected:
        void TearDown() override
        {
            std::error_code ec;
            std::filesystem::remove( path , ec );
            std::filesystem::remove( other, ec );
        }

        static constexpr auto path { "storage_allocation.bin"       };
        static constexpr auto other{ "storage_allocation_other.bin" };
    };

    std::uint64_t allocated   ( auto const & storage ) { return get_allocated_size( storage.underlying_file() ); }
    std::uint64_t size_in_file( file_vector const & vector )
    {
        auto const & bytes{ vector.storage_base() };
        return bytes.mapped_size() - bytes.vm_capacity() + bytes.size();
    }
} // anonymous namespace

TEST_F( storage_allocation_test, a_vector_has_storage_for_its_size_and_not_for_its_capacity )
{
    std::uint32_t constexpr mebi{ 1U << 17 }; // elements in 1 MiB
    file_vector vector;
    ASSERT_TRUE( vector.map_file( path, create, {}, size_check::strict, storage_allocation::up_front )() );
    vector.reserve( 64 * mebi );
    EXPECT_GE( vector.capacity(), 64 * mebi );
    if constexpr ( capacity_is_free )
        EXPECT_LE( allocated( vector ), 65536U ) << "reserved room costs no disk space";
    EXPECT_TRUE( vector.flush_blocking()() ); // the view is longer than the file
    // growth into the capacity, by one, by many, and to the end of it
    auto const grows_to{ [ & ]( std::uint32_t const size )
    {
        vector.grow_to( size, default_init );
        EXPECT_GE( allocated( vector ), size_in_file( vector ) );
        if constexpr ( capacity_is_free )
            EXPECT_LE( allocated( vector ), size_in_file( vector ) + ( std::uint64_t{ 2 } << 20 ) );
    } };
    auto   largest{ allocated( vector ) };
    auto   steps  { 0U };
    while ( vector.size() < 4 * mebi )
    {
        vector.push_back( vector.size() );
        if ( vector.size() % 256 ) // (looking costs a system call)
            continue;
        auto const now{ allocated( vector ) };
        ASSERT_GE( now, size_in_file( vector ) );
        steps  += now > largest;
        largest = std::max( largest, now );
    }
    EXPECT_LE( steps, 64U ) << "one allocation is for many elements";
    grows_to( 20 * mebi );
    grows_to( vector.capacity() );
    // smaller and larger again
    vector.shrink_to( 10 );
    vector.shrink_to_fit();
    if constexpr ( capacity_is_free )
        EXPECT_LE( allocated( vector ), 65536U );
    vector.reserve( 64 * mebi );
    grows_to( 11 );
    grows_to( 3 * mebi );
    // what is punched past the size comes back with the growth
    auto const kept{ 2 * mebi };
    vector.resize( kept );
    if ( vector.punch_hole( size_in_file( vector ), std::uint64_t{ 32 } << 20 ) )
        grows_to( 3 * mebi );
    // the option goes with a move, and ends with make_sparse()
    auto moved{ std::move( vector ) };
    vector.push_back( 1 ); // in memory: it has no file now
    EXPECT_EQ( vector.size(), 1U );
    vector = std::move( moved );
    moved.push_back( 1 );
    EXPECT_EQ( moved.size(), 1U );
    grows_to( 5 * mebi );
#ifndef __APPLE__ // (a hole needs more than a length there)
    if ( vector.make_sparse() )
    {
        vector.back() = 7;
        vector.grow_to( vector.capacity(), default_init );
        vector.back() = 8; // capacity from before is in the file now
        vector.grow_to( 100 * mebi, default_init );
        EXPECT_LT( allocated( vector ), size_in_file( vector ) );
    }
#endif
    vector.close();
    vector.push_back( 1 );
    EXPECT_EQ( vector.size(), 1U );
}

#ifndef __APPLE__
TEST_F( storage_allocation_test, opening_allocates_the_holes_below_the_size_and_keeps_the_content )
{
    std::uint32_t constexpr size{ 1U << 20 }; // 8 MiB
    {
        file_vector vector;
        ASSERT_TRUE( vector.map_file( path, create )() );
        if ( !vector.make_sparse() )
            GTEST_SKIP() << "no sparse files here";
        vector.reserve( 8 * size );
        vector.grow_to( size, default_init );
        vector[ 0        ] = 1;
        vector[ size / 2 ] = 2;
        vector[ size - 1 ] = 3;
        ASSERT_TRUE( vector.flush_blocking()() );
        ASSERT_LT  ( allocated( vector ), size_in_file( vector ) );
    }
    {
        file_vector vector;
        ASSERT_TRUE( vector.map_file( path, reopen )() );
        EXPECT_LT  ( allocated( vector ), size_in_file( vector ) ) << "nobody asked";
    }
    file_vector vector;
    ASSERT_TRUE( vector.map_file( path, reopen, {}, size_check::strict, storage_allocation::up_front )() );
    EXPECT_GE  ( allocated( vector ), size_in_file( vector ) );
    if constexpr ( capacity_is_free )
        EXPECT_LE( allocated( vector ), size_in_file( vector ) + ( std::uint64_t{ 2 } << 20 ) );
    ASSERT_EQ  ( vector.size(), size );
    EXPECT_EQ  ( vector[ 0        ], 1U );
    EXPECT_EQ  ( vector[ size / 2 ], 2U );
    EXPECT_EQ  ( vector[ size - 1 ], 3U );
    EXPECT_EQ  ( std::accumulate( vector.begin(), vector.end(), std::uint64_t{ 0 } ), 6U );
    // a length that the caller has a record of can reach into holes too
    ASSERT_TRUE( vector.set_committed_size( 2 * size ) );
    EXPECT_GE  ( allocated( vector ), size_in_file( vector ) );
    EXPECT_EQ  ( std::accumulate( vector.begin(), vector.end(), std::uint64_t{ 0 } ), 6U );
}
#endif // !__APPLE__

#ifndef _WIN32
TEST_F( storage_allocation_test, growth_near_the_limit_takes_what_the_size_needs )
{
    std::uint32_t constexpr size{ 1U << 15 }; // 256 KiB
    file_vector vector;
    ASSERT_TRUE( vector.map_file( path, create, {}, size_check::strict, storage_allocation::up_front )() );
    vector.reserve( 8 * size );
    {
        file_size_limit const limit{ ( size + 1 ) * sizeof( vector[ 0 ] ) + 65536 - 1 }; // not enough to allocate ahead
        EXPECT_FALSE( refused( [ & ] { vector.grow_to( size    , default_init ); } ) );
        EXPECT_TRUE ( refused( [ & ] { vector.grow_to( 2 * size, default_init ); } ) );
        EXPECT_EQ   ( vector.size(), size );
    }
    vector.grow_to( 8 * size, default_init );
    EXPECT_GE( allocated( vector ), size_in_file( vector ) );
#ifndef __APPLE__ // (the limit is on the length there, not on F_PREALLOCATE)
    // a growth that fails keeps nothing of what it got for a hole on the way
    vector.resize( size );
    if ( vector.punch_hole( size_in_file( vector ), 7 * size * sizeof( vector[ 0 ] ) ) )
    {
        auto const before{ allocated( vector ) };
        file_size_limit const no_longer{ get_size( vector.underlying_file() ) };
        EXPECT_TRUE( refused( [ & ] { vector.grow_to( 16 * size, default_init ); } ) );
        EXPECT_LE  ( allocated( vector ), before + 65536 );
    }
#endif
}
#endif // !_WIN32

// The file can end where the size does: a store ahead of the size is a fault.
TEST_F( storage_allocation_test, every_way_to_insert_grows_before_it_stores )
{
    std::uint32_t constexpr many{ 1U << 15 }; // 256 KiB, more than one step at first

    std::vector<std::uint64_t> const values{ std::from_range, std::views::iota( std::uint64_t{ 0 }, std::uint64_t{ many } ) };
    std::vector<std::uint64_t>       expected;
    file_vector                      vector;
    ASSERT_TRUE( vector.map_file( path, create, {}, size_check::strict, storage_allocation::up_front )() );
    vector.reserve( 16 * many );
    auto const same_for_both{ [ & ]( auto const & insertion )
    {
        insertion( expected );
        insertion( vector   );
        ASSERT_TRUE( std::ranges::equal( vector, expected ) );
        ASSERT_GE  ( allocated( vector ), size_in_file( vector ) );
    } };
    same_for_both( [ & ]( auto & target ) { target.assign( values.begin(), values.end() ); } );
    same_for_both( [ & ]( auto & target ) { for ( auto const value : values ) target.emplace_back( value ); } );
    same_for_both( [ & ]( auto & target ) { target.append_range( values ); } );
    same_for_both( [ & ]( auto & target ) { target.insert( target.end  ()     , values.begin(), values.end() ); } );
    same_for_both( [ & ]( auto & target ) { target.insert( target.begin() + 10, values.begin(), values.end() ); } );
    same_for_both( [ & ]( auto & target ) { target.insert( target.begin() + 10, many, 7U ); } );
    same_for_both( [ & ]( auto & target ) { for ( auto i{ 0U }; i < 100; ++i ) target.insert( target.begin(), i ); } );
    same_for_both( [ & ]( auto & target ) { target.resize( target.size() + many      ); } );
    same_for_both( [ & ]( auto & target ) { target.resize( target.size() + many, 9U ); } );
}

TEST_F( storage_allocation_test, a_tree_has_it_too )
{
    file_tree tree;
    ASSERT_TRUE( tree.map_file( path, create, {}, storage_allocation::up_front )() );
    std::vector<std::uint64_t> const keys{ std::from_range, std::views::iota( std::uint64_t{ 0 }, std::uint64_t{ 100'000 } ) };
    tree.insert_presorted( keys );
    EXPECT_TRUE( std::ranges::equal( tree, keys ) );
    auto file{ create_file( path, create_rw_file_flags() ) };
    EXPECT_GE( get_allocated_size( file ), tree.node_pool_bytes().size() );
}

//------------------------------------------------------------------------------
} // namespace psi::vm
//------------------------------------------------------------------------------
