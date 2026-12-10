////////////////////////////////////////////////////////////////////////////////
///
/// \file cow.cpp
/// -------------
///
/// Copy-on-write (COW) unit tests for vm_vector and b+tree.
///
/// Tests both memory-backed (anonymous) and file-backed COW cloning,
/// independent mutation of clones, and selective dirty-page commit.
///
////////////////////////////////////////////////////////////////////////////////
//------------------------------------------------------------------------------
#include <psi/vm/containers/b+tree.hpp>
#include "../src/containers/storage/dirty_tracker.hpp"
#include <psi/vm/containers/vm_vector.hpp>

#ifdef _WIN32
#   include <windows.h>
#   include <psapi.h>
#else
#   include <sys/mman.h>
#   include <sys/resource.h>
#endif

#include <gtest/gtest.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <cerrno>
#include <chrono>
#include <cstdio>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <numeric>
#include <optional>
#include <random>
#include <print>
#include <string>
#include <ranges>
#include <thread>
#include <vector>
//------------------------------------------------------------------------------
namespace psi::vm
{
//------------------------------------------------------------------------------

// Helper: check if a value exists in a b+tree (workaround for contains() not
// being available at the bp_tree level).
template <typename Tree>
bool has( Tree const & tree, auto const & key ) { return tree.find( key ) != tree.end(); }

////////////////////////////////////////////////////////////////////////////////
// vm_vector COW tests
////////////////////////////////////////////////////////////////////////////////

TEST( vm_vector_cow, anon_memory_basic_clone )
{
    vm_vector<double, std::uint32_t> src;
    src.map_memory();
    src.append_range({ 1.0, 2.0, 3.0, 4.0, 5.0 });
    ASSERT_EQ( src.size(), 5 );

    auto clone{ src };

    // Clone has identical content
    ASSERT_EQ( clone.size(), src.size() );
    for ( std::uint32_t i{ 0 }; i < src.size(); ++i )
        EXPECT_EQ( clone[ i ], src[ i ] );
}

TEST( vm_vector_cow, anon_memory_independent_mutation )
{
    vm_vector<std::uint32_t, std::uint32_t> src;
    src.map_memory();

    // Fill with enough data to span multiple pages
    auto constexpr count{ 4096u }; // 4096 * 4 = 16KB, multiple pages
    for ( std::uint32_t i{ 0 }; i < count; ++i )
        src.push_back( i );
    ASSERT_EQ( src.size(), count );

    auto clone{ src };
    ASSERT_EQ( clone.size(), count );

    // Mutate the clone: modify a few elements
    clone[ 0 ]          = 0xDEAD;
    clone[ count / 2 ]  = 0xBEEF;
    clone[ count - 1 ]  = 0xCAFE;

    // Source must be unaffected
    EXPECT_EQ( src[ 0 ]         , 0u          );
    EXPECT_EQ( src[ count / 2 ] , count / 2   );
    EXPECT_EQ( src[ count - 1 ] , count - 1   );

    // Clone has the new values
    EXPECT_EQ( clone[ 0 ]         , 0xDEADu );
    EXPECT_EQ( clone[ count / 2 ] , 0xBEEFu );
    EXPECT_EQ( clone[ count - 1 ] , 0xCAFEu );
}

TEST( vm_vector_cow, anon_memory_source_mutation )
{
    // Note: for anonymous (memory-backed) COW on Windows, the clone gets a
    // PAGE_WRITECOPY view of the same section while the source retains
    // PAGE_READWRITE. Source writes go directly to the shared section and
    // ARE visible to the clone (until the clone itself writes to that page,
    // triggering a private copy).
    // True bidirectional isolation only exists for file-backed mappings
    // (both sides MAP_PRIVATE / WRITECOPY) or on macOS anonymous
    // (mach_vm_remap copy=TRUE).
    //
    // This test verifies the actual semantics: clone writes are isolated
    // from the source.
    vm_vector<std::uint32_t, std::uint32_t> src;
    src.map_memory();
    src.append_range({ 10u, 20u, 30u });

    auto clone{ src };

    // Clone writes are isolated from the source
    clone[ 0 ] = 42u;
    EXPECT_EQ( src[ 0 ], 10u ); // source unaffected
    EXPECT_EQ( clone[ 0 ], 42u );
}

TEST( vm_vector_cow, file_backed_basic_clone )
{
    auto const test_vec{ "test_cow.vec" };
    {
        vm_vector<double, std::uint32_t> src;
        src.map_file( test_vec, flags::named_object_construction_policy::create_new_or_truncate_existing );
        src.append_range({ 3.14, 2.72, 1.41, 1.73 });
        ASSERT_EQ( src.size(), 4 );

        auto clone{ src };
        ASSERT_EQ( clone.size(), 4 );
        EXPECT_EQ( clone[ 0 ], 3.14 );
        EXPECT_EQ( clone[ 1 ], 2.72 );
        EXPECT_EQ( clone[ 2 ], 1.41 );
        EXPECT_EQ( clone[ 3 ], 1.73 );

        // Mutate clone -- source (and file) unaffected
        clone[ 0 ] = 0.0;
        EXPECT_EQ( src[ 0 ], 3.14 );
    }
    // Verify the original file is intact
    {
        vm_vector<double, std::uint32_t> reopened;
        reopened.map_file( test_vec, flags::named_object_construction_policy::open_existing );
        EXPECT_EQ( reopened.size(), 4 );
        EXPECT_EQ( reopened[ 0 ], 3.14 );
    }
}

namespace
{
    std::vector<char> file_bytes( char const * const path )
    {
        std::ifstream file( path, std::ios::binary );
        return { std::istreambuf_iterator<char>( file ), std::istreambuf_iterator<char>{} };
    }
} // anonymous namespace

TEST( vm_vector_cow, file_backed_clone_grows_without_touching_the_file )
{
    // A clone maps the source's file privately: growing it past the file's
    // length must leave the file - its length and its bytes - as it was.
    auto const test_vec{ "test_cow_grow.vec" };
    auto constexpr count      { 1000u };
    auto constexpr grown_count{ 100 * count }; // many pages past the file's end
    {
        vm_vector<std::uint32_t, std::uint32_t> src;
        src.map_file( test_vec, flags::named_object_construction_policy::create_new_or_truncate_existing );
        for ( std::uint32_t i{ 0 }; i < count; ++i )
            src.push_back( 3 * i + 1 );

        auto const file_length{ std::filesystem::file_size( test_vec ) };
        auto const file_before{ file_bytes( test_vec ) };
        ASSERT_EQ( file_before.size(), file_length );

        auto clone{ src };
        clone[ 0         ] = 0xDEAD; // the clone's own writes, which the file never saw
        clone[ count - 1 ] = 0xBEEF;
        clone.resize( grown_count );

        EXPECT_EQ( std::filesystem::file_size( test_vec ), file_length );
        EXPECT_TRUE( file_bytes( test_vec ) == file_before );

        // The clone keeps its own elements, and the grown part reads as zero
        // and holds what is written to it.
        ASSERT_EQ( clone.size(), grown_count );
        EXPECT_EQ( clone[ 0         ], 0xDEADu );
        EXPECT_EQ( clone[ count - 1 ], 0xBEEFu );
        for ( std::uint32_t i{ 1 }; i < count - 1; ++i )
            ASSERT_EQ( clone[ i ], 3 * i + 1 );
        for ( std::uint32_t i{ count }; i < grown_count; ++i )
            ASSERT_EQ( clone[ i ], 0u );
        for ( std::uint32_t i{ count }; i < grown_count; ++i )
            clone[ i ] = i;
        for ( std::uint32_t i{ count }; i < grown_count; ++i )
            ASSERT_EQ( clone[ i ], i );

        // ...and so does the source.
        ASSERT_EQ( src.size(), count );
        for ( std::uint32_t i{ 0 }; i < count; ++i )
            ASSERT_EQ( src[ i ], 3 * i + 1 );
        EXPECT_EQ( std::filesystem::file_size( test_vec ), file_length );
        EXPECT_TRUE( file_bytes( test_vec ) == file_before );
    }
    {
        vm_vector<std::uint32_t, std::uint32_t> reopened;
        reopened.map_file( test_vec, flags::named_object_construction_policy::open_existing );
        ASSERT_EQ( reopened.size(), count );
        for ( std::uint32_t i{ 0 }; i < count; ++i )
            ASSERT_EQ( reopened[ i ], 3 * i + 1 );
    }
    std::filesystem::remove( test_vec );
}

TEST( vm_vector_cow, file_backed_clone_shrinks_without_touching_the_file )
{
    // Nor may a clone that shrinks cut the file short under its source.
    auto const test_vec{ "test_cow_shrink.vec" };
    auto constexpr count{ 100000u }; // many pages
    {
        vm_vector<std::uint32_t, std::uint32_t> src;
        src.map_file( test_vec, flags::named_object_construction_policy::create_new_or_truncate_existing );
        for ( std::uint32_t i{ 0 }; i < count; ++i )
            src.push_back( i );

        auto const file_length{ std::filesystem::file_size( test_vec ) };
        auto const file_before{ file_bytes( test_vec ) };

        auto clone{ src };
        for ( std::uint32_t i{ 0 }; i < 10; ++i )
            clone[ i ] = 0xC0DE + i; // the clone's own writes, which the file never saw
        clone.resize( 10 );
        clone.shrink_to_fit();

        EXPECT_EQ( std::filesystem::file_size( test_vec ), file_length );
        EXPECT_TRUE( file_bytes( test_vec ) == file_before );

        ASSERT_EQ( clone.size(), 10u );
        for ( std::uint32_t i{ 0 }; i < 10; ++i )
            ASSERT_EQ( clone[ i ], 0xC0DE + i );
        ASSERT_EQ( src.size(), count );
        for ( std::uint32_t i{ 0 }; i < count; ++i )
            ASSERT_EQ( src[ i ], i );

        // Growing again after the shrink leaves the file alone too.
        clone.resize( 2 * count );
        EXPECT_EQ( std::filesystem::file_size( test_vec ), file_length );
        EXPECT_TRUE( file_bytes( test_vec ) == file_before );
        for ( std::uint32_t i{ 0 }; i < 10; ++i )
            ASSERT_EQ( clone[ i ], 0xC0DE + i );
    }
    std::filesystem::remove( test_vec );
}

namespace
{
    enum struct backing { file, cow_memory, memory };

    void map_source( vm_vector<std::uint32_t, std::uint32_t> & vec, backing const kind, char const * const file )
    {
        switch ( kind )
        {
            case backing::file      : vec.map_file( file, flags::named_object_construction_policy::create_new_or_truncate_existing ); break;
            case backing::cow_memory: vec.map_cow_memory(); break;
            case backing::memory    : vec.map_memory    (); break;
        }
    }
} // anonymous namespace

// A clone of memory backed storage shares the object behind it (on Linux the
// memfd of map_cow_memory(), on Windows the pagefile section) with its source
// just as a clone of a file shares the file: it must not resize it either.
TEST( vm_vector_cow, memory_backed_clone_grows_without_resizing_its_source )
{
    for ( auto const kind : { backing::cow_memory, backing::memory } )
    {
        auto constexpr count      { 1000u };
        auto constexpr grown_count{ 100 * count };
        vm_vector<std::uint32_t, std::uint32_t> src;
        map_source( src, kind, nullptr );
        for ( std::uint32_t i{ 0 }; i < count; ++i )
            src.push_back( 3 * i + 1 );
        auto const storage_size{ src.storage_size() };
        auto const capacity    { src.capacity    () };

        auto clone{ src };
        auto other{ src };
        clone[ 0 ] = 0xDEAD;
        clone.resize( grown_count );

        EXPECT_EQ( src.storage_size(), storage_size );
        EXPECT_EQ( src.capacity    (), capacity     );
        ASSERT_EQ( src.size(), count );
        for ( std::uint32_t i{ 0 }; i < count; ++i )
            ASSERT_EQ( src[ i ], 3 * i + 1 );

        ASSERT_EQ( clone.size(), grown_count );
        EXPECT_EQ( clone[ 0 ], 0xDEADu );
        for ( std::uint32_t i{ 1 }; i < count; ++i )
            ASSERT_EQ( clone[ i ], 3 * i + 1 );
        for ( std::uint32_t i{ count }; i < grown_count; ++i )
            ASSERT_EQ( clone[ i ], 0u );

        // What the source later writes past the clones' ends is no part of
        // them: neither of a clone that grew before it, nor of one that grows
        // after it.
        src.resize( grown_count );
        for ( std::uint32_t i{ count }; i < grown_count; ++i )
            src[ i ] = 0xFFFF'FFFF;
        for ( std::uint32_t i{ count }; i < grown_count; ++i )
            ASSERT_EQ( clone[ i ], 0u );
        other.resize( grown_count );
        for ( std::uint32_t i{ 0 }; i < count; ++i )
            ASSERT_EQ( other[ i ], 3 * i + 1 );
        for ( std::uint32_t i{ count }; i < grown_count; ++i )
            ASSERT_EQ( other[ i ], 0u );
    }
}

TEST( vm_vector_cow, memory_backed_clone_shrinks_without_resizing_its_source )
{
    for ( auto const kind : { backing::cow_memory, backing::memory } )
    {
        auto constexpr count{ 100000u }; // many pages
        vm_vector<std::uint32_t, std::uint32_t> src;
        map_source( src, kind, nullptr );
        for ( std::uint32_t i{ 0 }; i < count; ++i )
            src.push_back( i );
        auto const storage_size{ src.storage_size() };

        auto clone{ src };
        for ( std::uint32_t i{ 0 }; i < 10; ++i )
            clone[ i ] = 0xC0DE + i;
        clone.resize( 10 );
        clone.shrink_to_fit();

        EXPECT_EQ( src.storage_size(), storage_size );
        ASSERT_EQ( src.size(), count );
        for ( std::uint32_t i{ 0 }; i < count; ++i ) // the source still has every page it maps
            ASSERT_EQ( src[ i ], i );

        ASSERT_EQ( clone.size(), 10u );
        for ( std::uint32_t i{ 0 }; i < 10; ++i )
            ASSERT_EQ( clone[ i ], 0xC0DE + i );
    }
}

// A clone snapshots what its source currently shows - which, for a source that
// is itself a clone, includes that clone's own writes (which live in its
// private pages, not in the object both map).
TEST( vm_vector_cow, clone_of_a_clone_sees_the_first_clones_writes )
{
    auto const test_vec{ "test_cow_clone_of_clone.vec" };
    for ( auto const kind : { backing::file, backing::cow_memory, backing::memory } )
    {
        auto constexpr count{ 10000u }; // several pages
        vm_vector<std::uint32_t, std::uint32_t> src;
        map_source( src, kind, test_vec );
        for ( std::uint32_t i{ 0 }; i < count; ++i )
            src.push_back( i );
        std::vector<char> file_before;
        if ( kind == backing::file )
        {
            src.flush_blocking();
            file_before = file_bytes( test_vec );
        }

        auto first{ src };
        if ( kind == backing::file )
            EXPECT_TRUE( first.file_backed() ); // a clone of a non-clone still maps the source's file
        first[ 0         ] = 0xDEAD;
        first[ count / 2 ] = 0xBEEF;

        auto second{ first };
        ASSERT_EQ( second.size(), count );
        EXPECT_EQ( second[ 0         ], 0xDEADu );
        EXPECT_EQ( second[ count / 2 ], 0xBEEFu );
        for ( std::uint32_t i{ 1 }; i < count; ++i )
            if ( i != count / 2 )
                ASSERT_EQ( second[ i ], i );

        // The second clone's writes are its own.
        second[ 1 ] = 0xCAFE;
        EXPECT_EQ( first[ 1 ], 1u );
        EXPECT_EQ( src  [ 1 ], 1u );
        EXPECT_EQ( src  [ 0 ], 0u );
        EXPECT_EQ( first[ 0 ], 0xDEADu );

        if ( kind == backing::file )
            EXPECT_TRUE( file_bytes( test_vec ) == file_before );
    }
    std::filesystem::remove( test_vec );
}

namespace
{
    //! Occupies the address range right past a container's mapping for as
    //! long as it lives, so that the container cannot grow in place - unless
    //! something else already occupies it (blocks() either way).
    class address_blocker
    {
    public:
        explicit address_blocker( auto const & vec ) noexcept
        {
            auto const end{ reinterpret_cast<std::uintptr_t>( vec.data() + vec.capacity() ) };
#       ifdef _WIN32
            auto const at{ align_up( end, std::uintptr_t{ 64 * 1024 } ) };
            address_ = ::VirtualAlloc( reinterpret_cast<void *>( at ), size, MEM_RESERVE, PAGE_NOACCESS );
#       else
            auto const at{ align_up( end, std::uintptr_t{ page_size } ) };
            address_ = ::mmap( reinterpret_cast<void *>( at ), size, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0 );
            if ( address_ == MAP_FAILED )
                address_ = nullptr;
#       endif
            placed_ = ( address_ == reinterpret_cast<void *>( at ) );
#       ifndef _WIN32
            if ( !placed_ )
            {
                // The kernel put it elsewhere: the page past the mapping is
                // taken already (mincore() fails with ENOMEM where nothing
                // is mapped).
                if ( address_ ) { ::munmap( address_, size ); address_ = nullptr; }
                taken_ = mapped( ::mincore, reinterpret_cast<void *>( at ) );
            }
#       endif
        }
        address_blocker( address_blocker const & ) = delete;
       ~address_blocker() noexcept
        {
#       ifdef _WIN32
            if ( address_ ) ::VirtualFree( address_, 0, MEM_RELEASE );
#       else
            if ( address_ ) ::munmap( address_, size );
#       endif
        }
        bool blocks() const noexcept { return placed_ || taken_; }
    private:
#   ifndef _WIN32
        // (mincore()'s vector is unsigned char * on Linux, char * on macOS)
        template <typename Address, typename Residency>
        static bool mapped( int (*mincore)( Address, std::size_t, Residency * ), void * const address ) noexcept
        {
            Residency resident;
            return ( mincore( address, page_size, &resident ) == 0 ) || ( errno != ENOMEM );
        }
#   endif
        // one allocation granule: a larger range could be refused where just
        // its first page is free, which leaves room to grow in place
#   ifdef _WIN32
        static std::size_t constexpr size{ 64 * 1024 };
#   else
        static std::size_t constexpr size{ page_size };
#   endif
        void * address_{};
        bool   placed_ {};
        bool   taken_  {};
    };
} // anonymous namespace

namespace
{
    //! Whether the memory at address is (still) backed by a file, memfd or
    //! section, rather than by private memory - i.e. that it was not copied.
    [[ maybe_unused ]] bool backed_by_an_object( void const * const address )
    {
#   ifdef __linux__
        std::ifstream maps( "/proc/self/maps" );
        std::string   line;
        auto const    a{ reinterpret_cast<std::uintptr_t>( address ) };
        while ( std::getline( maps, line ) )
        {
            unsigned long lo, hi, offset, inode;
            char perms[ 8 ], dev[ 16 ];
            if ( std::sscanf( line.c_str(), "%lx-%lx %7s %lx %15s %lu", &lo, &hi, perms, &offset, dev, &inode ) == 6 && a >= lo && a < hi )
                return inode != 0;
        }
        return false;
#   elif defined( _WIN32 )
        MEMORY_BASIC_INFORMATION info;
        return ( ::VirtualQuery( address, &info, sizeof( info ) ) == sizeof( info ) ) && ( info.Type == MEM_MAPPED );
#   else
        (void)address;
        return true;
#   endif
    }
} // anonymous namespace

// A clone that cannot grow where it is moves - its shared part still shared,
// its own writes still its own.
TEST( vm_vector_cow, clone_grows_where_it_has_no_room_to_grow_in_place )
{
    auto const test_vec{ "test_cow_no_room.vec" };
    for ( auto const kind : { backing::file, backing::cow_memory, backing::memory } )
    {
        auto constexpr count      { 10000u };
        auto constexpr grown_count{ 30 * count };
        vm_vector<std::uint32_t, std::uint32_t> src;
        map_source( src, kind, test_vec );
        for ( std::uint32_t i{ 0 }; i < count; ++i )
            src.push_back( i );
        std::vector<char> file_before;
        if ( kind == backing::file )
        {
            src.flush_blocking();
            file_before = file_bytes( test_vec );
        }

        auto clone{ src };
        clone[ 1 ] = 0xDEAD;
        clone.resize( 2 * count ); // a part of the clone's own, which must move along
        for ( std::uint32_t i{ count }; i < 2 * count; ++i )
            clone[ i ] = ~i;
        {
            // (on Windows a clone keeps address space in reserve past its
            // view, which a blocker cannot take)
            address_blocker const blocker{ clone };
#       ifndef _WIN32
            ASSERT_TRUE( blocker.blocks() );
#       endif
            clone.resize( grown_count );
        }
        EXPECT_EQ( clone[ 1 ], 0xDEADu );
        // The object still backs the view's first page, its header's: the
        // clone grew at its end and moved whole, never growing at its front.
        EXPECT_TRUE( backed_by_an_object( clone.data() ) );
        for ( std::uint32_t i{ 0 }; i < count; ++i )
            if ( i != 1 )
                ASSERT_EQ( clone[ i ], i );
        for ( std::uint32_t i{ count }; i < 2 * count; ++i )
            ASSERT_EQ( clone[ i ], ~i );
        for ( std::uint32_t i{ 2 * count }; i < grown_count; ++i )
            ASSERT_EQ( clone[ i ], 0u );
        ASSERT_EQ( src.size(), count );
        for ( std::uint32_t i{ 0 }; i < count; ++i )
            ASSERT_EQ( src[ i ], i );
        // Moved, not copied: what the clone never wrote is still mapped
        // from the object it shares with the source (a copy would be
        // anonymous memory) - on Windows but for a file whose length is not a
        // multiple of the allocation granule, where a clone does copy.
#   ifdef _WIN32
        if ( kind != backing::file )
#   endif
        EXPECT_TRUE( backed_by_an_object( &clone[ count / 2 ] ) );
        if ( kind == backing::file )
            EXPECT_TRUE( file_bytes( test_vec ) == file_before );
    }
    std::filesystem::remove( test_vec );
}

#ifdef __linux__
namespace
{
    //! How many mappings (VMAs) make up [ begin, end ).
    std::size_t mappings_in( void const * const begin, void const * const end )
    {
        std::ifstream maps( "/proc/self/maps" );
        std::string   line;
        auto const    b{ reinterpret_cast<std::uintptr_t>( begin ) };
        auto const    e{ reinterpret_cast<std::uintptr_t>( end   ) };
        std::size_t   count{ 0 };
        while ( std::getline( maps, line ) )
        {
            unsigned long lo, hi;
            if ( std::sscanf( line.c_str(), "%lx-%lx", &lo, &hi ) == 2 && hi > b && lo < e )
                ++count;
        }
        return count;
    }
} // anonymous namespace

// A clone's own memory past the object it shares stays one mapping however
// often the clone grows in place or moves, so that it always moves in one
// call and is never copied: the view is two mappings, the object's and the
// clone's own.
TEST( vm_vector_cow, clone_that_grows_and_moves_stays_two_mappings )
{
    auto const test_vec{ "test_cow_two_mappings.vec" };
    for ( auto const kind : { backing::file, backing::cow_memory } )
    {
        auto constexpr count{ 10000u };
        vm_vector<std::uint32_t, std::uint32_t> src;
        map_source( src, kind, test_vec );
        for ( std::uint32_t i{ 0 }; i < count; ++i )
            src.push_back( i );
        if ( kind == backing::file )
            src.flush_blocking();

        auto clone{ src };
        auto const grow{ [ & ]( std::uint32_t const target_count, bool const in_place ) {
            std::optional<address_blocker> blocker;
            if ( !in_place )
                ASSERT_TRUE( blocker.emplace( clone ).blocks() );
            auto const from{ clone.size() };
            clone.resize( target_count );
            for ( auto i{ from }; i < target_count; ++i )
                clone[ i ] = ~i;
        } };
        auto const mappings{ [ & ] {
            auto const * const begin{ reinterpret_cast<void const *>( align_down( reinterpret_cast<std::uintptr_t>( clone.data() ), std::uintptr_t{ page_size } ) ) };
            return mappings_in( begin, clone.data() + clone.capacity() );
        } };
        grow(  2 * count, true  ); EXPECT_EQ( mappings(), 2U ) << "grown";
        grow(  4 * count, false ); EXPECT_EQ( mappings(), 2U ) << "moved";
        grow(  8 * count, true  ); EXPECT_EQ( mappings(), 2U ) << "grown after a move";
        grow( 16 * count, false ); EXPECT_EQ( mappings(), 2U ) << "moved again";
        EXPECT_TRUE( backed_by_an_object( clone.data() ) );
        for ( std::uint32_t i{ 0 }; i < count; ++i )
            ASSERT_EQ( clone[ i ], i );
        for ( std::uint32_t i{ count }; i < 16 * count; ++i )
            ASSERT_EQ( clone[ i ], ~i );
    }
    std::filesystem::remove( test_vec );
}
#endif // __linux__

// What a clone shrank away is not the source's to fill: growing back over it
// never shows what the source has since written there.
TEST( vm_vector_cow, clone_regrown_after_a_shrink_does_not_see_the_sources_writes )
{
    for ( auto const kind : { backing::cow_memory, backing::memory } )
    {
        auto constexpr count{ 100000u };
        auto constexpr kept { count / 2 + 7 }; // mid page, in a page the clone never wrote
        vm_vector<std::uint32_t, std::uint32_t> src;
        map_source( src, kind, nullptr );
        for ( std::uint32_t i{ 0 }; i < count; ++i )
            src.push_back( i );

        auto clone{ src };
        clone.resize( kept );
        clone.shrink_to_fit();
        for ( std::uint32_t i{ kept }; i < count; ++i )
            src[ i ] = 0xFFFF'FFFF;
        clone.resize( count );
        EXPECT_TRUE( backed_by_an_object( clone.data() ) ); // (shrunk and regrown at its end only)
        for ( std::uint32_t i{ 0 }; i < kept; ++i )
            ASSERT_EQ( clone[ i ], i );
        for ( std::uint32_t i{ kept }; i < count; ++i )
            ASSERT_NE( clone[ i ], 0xFFFF'FFFFu );
    }
}

// A clone of a clone that has grown copies both what it shares with its
// source and what it grew by.
TEST( vm_vector_cow, clone_of_a_grown_clone )
{
    for ( auto const kind : { backing::cow_memory, backing::memory } )
    {
        auto constexpr count{ 10000u };
        vm_vector<std::uint32_t, std::uint32_t> src;
        map_source( src, kind, nullptr );
        for ( std::uint32_t i{ 0 }; i < count; ++i )
            src.push_back( i );

        auto first{ src };
        first[ 2 ] = 0xDEAD;
        first.resize( 3 * count );
        for ( std::uint32_t i{ count }; i < 3 * count; ++i )
            first[ i ] = ~i;

        auto second{ first };
        ASSERT_EQ( second.size(), 3 * count );
        EXPECT_EQ( second[ 2 ], 0xDEADu );
        for ( std::uint32_t i{ 0 }; i < count; ++i )
            if ( i != 2 )
                ASSERT_EQ( second[ i ], i );
        for ( std::uint32_t i{ count }; i < 3 * count; ++i )
            ASSERT_EQ( second[ i ], ~i );
        second[ count ] = 0;
        EXPECT_EQ( first[ count ], ~count );
    }
}

TEST( vm_vector_cow, empty_clone )
{
    vm_vector<int, std::uint32_t> src;
    src.map_memory();
    ASSERT_EQ( src.size(), 0 );

    auto clone{ src };
    EXPECT_EQ( clone.size(), 0 );
}

////////////////////////////////////////////////////////////////////////////////
// b+tree COW tests
////////////////////////////////////////////////////////////////////////////////

TEST( bptree_cow, anon_memory_basic_clone )
{
    bptree_set<int> src;
    src.map_memory();

    std::vector<int> values( 1000 );
    std::iota( values.begin(), values.end(), 0 );
    src.insert( values );
    ASSERT_EQ( src.size(), 1000u );

    bptree_set<int> clone{ src };

    // Clone has identical content
    ASSERT_EQ( clone.size(), src.size() );
    EXPECT_TRUE( std::ranges::equal( src, clone ) );
}

TEST( bptree_cow, anon_memory_independent_mutation )
{
    bptree_set<int> src;
    src.map_memory();

    auto constexpr N{ 5000 };
    std::vector<int> values( N );
    std::iota( values.begin(), values.end(), 0 );
    src.insert( values );

    bptree_set<int> clone{ src };

    // Insert into clone
    EXPECT_TRUE( clone.insert( N + 0 ).second );
    EXPECT_TRUE( clone.insert( N + 1 ).second );
    EXPECT_TRUE( clone.insert( N + 2 ).second );

    // Erase from clone
    EXPECT_TRUE( clone.erase( 0 ) );
    EXPECT_TRUE( clone.erase( 1 ) );

    // Source is unmodified
    EXPECT_EQ( src.size(), static_cast<std::size_t>( N ) );
    EXPECT_TRUE ( has( src, 0 ) );
    EXPECT_TRUE ( has( src, 1 ) );
    EXPECT_FALSE( has( src, N ) );

    // Clone has the modifications
    EXPECT_EQ( clone.size(), static_cast<std::size_t>( N + 3 - 2 ) );
    EXPECT_FALSE( has( clone, 0 ) );
    EXPECT_FALSE( has( clone, 1 ) );
    EXPECT_TRUE ( has( clone, 2 ) );
    EXPECT_TRUE ( has( clone, N + 0 ) );
    EXPECT_TRUE ( has( clone, N + 1 ) );
    EXPECT_TRUE ( has( clone, N + 2 ) );
}

TEST( bptree_cow, anon_memory_source_mutation )
{
    // Same semantics note as the vm_vector source_mutation test:
    // For anonymous COW on Windows the source retains a read-write view
    // so source writes propagate to the clone's shared pages. Only clone
    // writes are isolated (via WRITECOPY).
    // This test verifies clone-write isolation.
    bptree_set<int> src;
    src.map_memory();

    std::vector<int> values( 500 );
    std::iota( values.begin(), values.end(), 0 );
    src.insert( values );

    bptree_set<int> clone{ src };

    // Clone writes are isolated from the source
    EXPECT_TRUE( clone.insert( 9999 ).second );
    EXPECT_TRUE( clone.erase( 42 ) );

    // Source retains original state
    EXPECT_EQ( src.size(), 500u );
    EXPECT_TRUE ( has( src, 42   ) );
    EXPECT_FALSE( has( src, 9999 ) );

    // Clone has the mutations
    EXPECT_EQ( clone.size(), 500u ); // erased one, inserted one
    EXPECT_FALSE( has( clone, 42   ) );
    EXPECT_TRUE ( has( clone, 9999 ) );
}

TEST( bptree_cow, anon_memory_sorted_order_preserved )
{
    bptree_set<int> src;
    src.map_memory();

    auto constexpr N{ 2000 };
    std::vector<int> values( N );
    std::iota( values.begin(), values.end(), 0 );
    src.insert( values );

    bptree_set<int> clone{ src };

    // Insert some values that interleave with existing ones
    for ( int i{ 0 }; i < 100; ++i )
        clone.insert( N + i );

    // Erase some from the middle
    for ( int i{ 100 }; i < 200; ++i )
        (void)clone.erase( i );

#if !__SANITIZE_ADDRESS__
    EXPECT_TRUE( std::ranges::is_sorted( clone, clone.comp() ) );
#endif

    // Verify source is still perfectly sorted
#if !__SANITIZE_ADDRESS__
    EXPECT_TRUE( std::ranges::is_sorted( src, src.comp() ) );
#endif
    EXPECT_TRUE( std::ranges::equal( src, std::ranges::iota_view{ 0, N } ) );
}

TEST( bptree_cow, file_backed_basic_clone )
{
    auto const test_bpt{ "test_cow.bpt" };

    bptree_set<int> src;
    src.map_file( test_bpt, flags::named_object_construction_policy::create_new_or_truncate_existing );

    auto constexpr N{ 3000 };
    std::vector<int> values( N );
    std::iota( values.begin(), values.end(), 0 );
    src.insert( values );
    ASSERT_EQ( src.size(), static_cast<std::size_t>( N ) );

    bptree_set<int> clone{ src };

    // Clone is readable and correct
    ASSERT_EQ( clone.size(), src.size() );
    EXPECT_TRUE( std::ranges::equal( src, clone ) );

    // Mutate clone -- source unaffected
    clone.insert( N );
    (void)clone.erase( 0 );

    EXPECT_EQ( src.size(), static_cast<std::size_t>( N ) );
    EXPECT_TRUE ( has( src, 0 ) );
    EXPECT_FALSE( has( src, N ) );
}

TEST( bptree_cow, file_backed_clone_does_not_corrupt_file )
{
    auto const test_bpt{ "test_cow_persist.bpt" };
    auto constexpr N{ 1000 };

    // Create and populate the file-backed tree
    {
        bptree_set<int> src;
        src.map_file( test_bpt, flags::named_object_construction_policy::create_new_or_truncate_existing );
        std::vector<int> values( N );
        std::iota( values.begin(), values.end(), 0 );
        src.insert( values );

        // Create a COW clone and heavily mutate it
        bptree_set<int> clone{ src };
        for ( int i{ 0 }; i < N / 2; ++i )
            (void)clone.erase( i * 2 ); // erase all even values
        for ( int i{ 0 }; i < 500; ++i )
            clone.insert( N + i );

        // Both go out of scope -- clone's changes must NOT leak to the file
    }

    // Reopen and verify original data
    {
        bptree_set<int> reopened;
        reopened.map_file( test_bpt, flags::named_object_construction_policy::open_existing );
        EXPECT_EQ( reopened.size(), static_cast<std::size_t>( N ) );
        EXPECT_TRUE( std::ranges::equal( reopened, std::ranges::iota_view{ 0, N } ) );
    }
}

TEST( bptree_cow, commit_to_memory_backed )
{
    bptree_set<int> src;
    src.map_memory();

    auto constexpr N{ 2000 };
    std::vector<int> values( N );
    std::iota( values.begin(), values.end(), 0 );
    src.insert( values );

    // COW clone and mutate
    bptree_set<int> clone{ src };
    (void)clone.erase( 0 );
    (void)clone.erase( 1 );
    clone.insert( N );
    clone.insert( N + 1 );

    auto const expected_size{ clone.size() };
    clone.commit_to( src );

    // Source now reflects the clone's state
    EXPECT_EQ( src.size(), expected_size );
    EXPECT_FALSE( has( src, 0 ) );
    EXPECT_FALSE( has( src, 1 ) );
    EXPECT_TRUE ( has( src, N     ) );
    EXPECT_TRUE ( has( src, N + 1 ) );
}

// commit_to() with an executor (the copy cut into chunks and run on several
// threads) leaves the target exactly as the plain commit does - the same
// elements, the same answers for present, missing and duplicate keys - and uses
// the executor as documented: every chunk once, the chunk bounds on whole
// dirty-set words, nothing at all below the threshold.
namespace
{
struct recording_executor
{
    std::atomic<std::uint32_t>                  run_calls{ 0 };
    std::atomic<std::uint32_t>                  chunks_asked{ 0 };
    std::array<std::atomic<std::uint8_t>, 4096> chunk_runs{};
    std::uint32_t                               threads{ 3 };

    static void run_chunks( void * const self, std::uint32_t const chunks, commit_executor::chunk_fn const body, void * const body_context ) noexcept
    {
        auto & r{ *static_cast<recording_executor *>( self ) };
        ++r.run_calls;
        r.chunks_asked = chunks;
        std::atomic<std::uint32_t> next{ 0 };
        auto const work{ [ & ] {
            for ( auto chunk{ next++ }; chunk < chunks; chunk = next++ ) {
                ++r.chunk_runs[ chunk ];
                body( body_context, chunk );
            }
        } };
        std::vector<std::jthread> pool;
        for ( auto t{ 0U }; t < r.threads; ++t ) pool.emplace_back( work );
        pool.clear(); // joins
    }
};
} // anonymous namespace

TEST( bptree_cow, commit_to_with_an_executor_matches_the_plain_commit )
{
    auto constexpr N{ 200'000 };
    auto const make_source{ []( bptree_set<int> & src ) {
        src.map_cow_memory();
        std::vector<int> values( N );
        std::iota( values.begin(), values.end(), 0 );
        src.insert( values );
    } };
    // erases a third of the keys, inserts keys past the end (the pool grows),
    // and repeats keys that are there already
    auto const mutate{ []( bptree_set<int> & clone ) {
        for ( int k{ 0 }; k < N; k += 3 ) (void)clone.erase( k );
        for ( int k{ 0 }; k < 30'000; ++k ) clone.insert( N + 2 * k );
        for ( int k{ 1 }; k < N; k += 1000 ) EXPECT_EQ( clone.insert( k ).second, k % 3 == 0 ) << "key " << k; // a repeat unless erased above
        (void)clone.erase( -1 ); // a key that is not there
    } };

    bptree_set<int> plain_src;
    make_source( plain_src );
    {
        bptree_set<int> clone{ plain_src };
        mutate( clone );
        clone.commit_to( plain_src );
    }

    struct arm { char const * name; std::uint32_t chunk_count; std::uint32_t min_dirty_nodes; bool chunked; };
    for ( auto const & a : { arm{ "7 chunks", 7, 1, true }, arm{ "12 chunks", 12, 1, true }, arm{ "one chunk is the plain loop", 1, 1, false }, arm{ "below the threshold", 7, 1'000'000, false } } )
    {
        SCOPED_TRACE( a.name );
        bptree_set<int> src;
        make_source( src );
        recording_executor recorder;
        commit_executor executor;
        executor.context         = &recorder;
        executor.run_chunks      = &recording_executor::run_chunks;
        executor.chunk_count     = a.chunk_count;
        executor.min_dirty_nodes = a.min_dirty_nodes;
        {
            bptree_set<int> clone{ src };
            mutate( clone );
            clone.commit_to( src, executor );
        }

        EXPECT_EQ( src.size(), plain_src.size() );
        EXPECT_TRUE( std::ranges::equal( src, plain_src ) );
        for ( int k{ -5 }; k < N + 70'000; k += 7 )
            ASSERT_EQ( has( src, k ), has( plain_src, k ) ) << "key " << k;

        EXPECT_EQ( recorder.run_calls.load(), a.chunked ? 1U : 0U );
        if ( a.chunked )
        {
            EXPECT_GT( recorder.chunks_asked.load(), 1U );
            EXPECT_LE( recorder.chunks_asked.load(), a.chunk_count );
            for ( auto chunk{ 0U }; chunk < recorder.chunks_asked.load(); ++chunk )
                EXPECT_EQ( recorder.chunk_runs[ chunk ].load(), 1 ) << "chunk " << chunk << " must run exactly once";
        }

        // the target keeps working as a tree: another round of clone, edit, commit
        {
            bptree_set<int> clone{ src };
            for ( int k{ 0 }; k < 5000; ++k ) clone.insert( -1 - k );
            clone.commit_to( src, executor );
        }
        EXPECT_TRUE( has( src, -5000 ) );
        EXPECT_EQ( src.size(), plain_src.size() + 5000 );
    }
}

// erase_all() in a copy-on-write clone: the source keeps every element until
// the commit, which leaves it empty with all of its nodes free (and so their
// pages releasable once no clone shares them); the emptied tree takes new
// elements; on an empty tree it does nothing.
TEST( bptree_cow, erase_all_in_a_clone_empties_the_target_on_commit )
{
    auto constexpr N{ 200'000 }; // a tree of three levels
    bptree_set<int> src;
    src.map_cow_memory();
    std::vector<int> values( N );
    std::iota( values.begin(), values.end(), 0 );
    src.insert( values );

    {
        bptree_set<int> clone{ src };
        clone.erase_all();
        EXPECT_TRUE( clone.empty() );
        EXPECT_EQ( clone.size(), 0U );
        EXPECT_EQ( clone.begin(), clone.end() );
        EXPECT_TRUE( std::ranges::equal( src, values ) ) << "the source saw the clone's erase";

        clone.commit_to( src );
    }
    EXPECT_TRUE( src.empty() );
    EXPECT_EQ( src.size(), 0U );
    EXPECT_EQ( src.begin(), src.end() );
    EXPECT_FALSE( has( src, 0 ) );
    EXPECT_EQ( src.nodes_used(), 0U );
    // the clone is gone, so the target may hand the freed nodes' pages back
    (void)src.release_free_nodes_if_due();
#ifndef __APPLE__
    EXPECT_GT( src.nodes_released(), 0U );
#endif

    // the emptied tree takes elements again
    src.insert( values );
    EXPECT_TRUE( std::ranges::equal( src, values ) );
    for ( auto const v : { 0, N / 2, N - 1 } ) { EXPECT_TRUE( has( src, v ) ); }

    // ...and erases them all again, now without a clone
    src.erase_all();
    EXPECT_TRUE( src.empty() );
    src.erase_all(); // an empty tree: nothing to do
    EXPECT_TRUE( src.empty() );
    EXPECT_TRUE( src.insert( 42 ).second );
    EXPECT_EQ( src.size(), 1U );
}

TEST( bptree_cow, erase_all_of_a_single_leaf_tree )
{
    bptree_set<int> src;
    src.map_memory();
    for ( int i{ 0 }; i < 5; ++i ) src.insert( i );
    bptree_set<int> clone{ src };
    clone.erase_all();
    clone.commit_to( src );
    EXPECT_TRUE( src.empty() );
    EXPECT_TRUE( src.insert( 7 ).second );
    EXPECT_TRUE( has( src, 7 ) );
}

TEST( bptree_cow, commit_clone_grows_beyond_source )
{
    // Verify correctness when the clone's node pool grows past the source's
    // initial mapped size. commit_to() pre-grows the target's node pool to
    // make room, then copies all dirty nodes (including the newly allocated ones).
    bptree_set<int> src;
    src.map_memory();

    auto constexpr N{ 50 };
    for ( int i{ 0 }; i < N; ++i )
        src.insert( i );

    // Clone and insert many more elements to force node-pool growth
    bptree_set<int> clone{ src };
    auto constexpr M{ 5000 };
    for ( int i{ N }; i < M; ++i )
        clone.insert( i );

    auto const expected_size{ clone.size() };
    EXPECT_EQ( expected_size, static_cast<std::size_t>( M ) );

    clone.commit_to( src );

    // src must have all M elements including those from the growth region
    EXPECT_EQ( src.size(), expected_size );
    EXPECT_TRUE( has( src, 0 ) );
    EXPECT_TRUE( has( src, N - 1 ) );
    EXPECT_TRUE( has( src, N     ) ); // first element from growth area
    EXPECT_TRUE( has( src, M - 1 ) ); // last element from growth area
    EXPECT_FALSE( src.empty() );
}

// map_cow_memory(): the same tree semantics over a pool that (on Linux) is
// memfd-backed, so the clone shares the source's pages instead of copying them.
// A preallocated pool exercises the fresh-pool setup (free list threaded over
// every node) that map_memory() also performs.

TEST( bptree_cow, cow_memory_clone_mutate_commit )
{
    auto constexpr N{ 20000 };
    bptree_set<int> src;
    src.map_cow_memory( N );

    std::vector<int> values( N );
    std::iota( values.begin(), values.end(), 0 );
    src.insert( values );

    for ( auto cycle{ 0 }; cycle < 3; ++cycle )
    {
        bptree_set<int> clone{ src };
        EXPECT_TRUE( std::ranges::equal( src, clone ) );

        EXPECT_TRUE( clone.erase( cycle ) );
        EXPECT_TRUE( clone.insert( N + cycle ).second );

        // the source does not see the clone's writes
        EXPECT_TRUE ( has( src, cycle     ) );
        EXPECT_FALSE( has( src, N + cycle ) );

        clone.commit_to( src );
        EXPECT_FALSE( has( src, cycle     ) );
        EXPECT_TRUE ( has( src, N + cycle ) );
        EXPECT_EQ( src.size(), static_cast<std::size_t>( N ) );
    }
    // a clone taken after the commits sees what they wrote into the pool
    bptree_set<int> const late_clone{ src };
    EXPECT_TRUE( std::ranges::equal( src, late_clone ) );
}

TEST( bptree_cow, cow_memory_clone_grows_beyond_source )
{
    bptree_set<int> src;
    src.map_cow_memory( 64 );

    auto constexpr N{ 50 };
    for ( int i{ 0 }; i < N; ++i )
        src.insert( i );

    bptree_set<int> clone{ src };
    auto constexpr M{ 20000 };
    for ( int i{ N }; i < M; ++i )
        clone.insert( i );

    clone.commit_to( src );
    EXPECT_EQ( src.size(), static_cast<std::size_t>( M ) );
    EXPECT_TRUE( std::ranges::equal( src, std::ranges::iota_view{ 0, M } ) );

    bptree_set<int> const late_clone{ src };
    EXPECT_TRUE( std::ranges::equal( late_clone, std::ranges::iota_view{ 0, M } ) );
}

TEST( bptree_cow, cow_memory_source_grows_then_clones )
{
    bptree_set<int> src;
    src.map_cow_memory();

    auto constexpr N{ 30000 };
    for ( int i{ 0 }; i < N; ++i ) // scattered growth of the source's own pool
        src.insert( ( i * 7919 ) % N );

    bptree_set<int> clone{ src };
    EXPECT_EQ( clone.size(), static_cast<std::size_t>( N ) );
    EXPECT_TRUE( std::ranges::equal( clone, std::ranges::iota_view{ 0, N } ) );
    EXPECT_TRUE( clone.erase( N / 2 ) );
    EXPECT_TRUE( has( src, N / 2 ) );
}

TEST( bptree_cow, commit_to_file_backed )
{
    auto const test_bpt{ "test_cow_commit.bpt" };
    auto constexpr N{ 1500 };

    // Create and populate a file-backed tree
    {
        bptree_set<int> src;
        src.map_file( test_bpt, flags::named_object_construction_policy::create_new_or_truncate_existing );
        std::vector<int> values( N );
        std::iota( values.begin(), values.end(), 0 );
        src.insert( values );

        // COW clone, mutate, commit back
        bptree_set<int> clone{ src };
        for ( int i{ 0 }; i < 100; ++i )
            (void)clone.erase( i ); // erase [0..99]
        for ( int i{ N }; i < N + 50; ++i )
            clone.insert( i ); // add [N..N+49]

        clone.commit_to( src );

        // Source now has the clone's state
        EXPECT_EQ( src.size(), static_cast<std::size_t>( N - 100 + 50 ) );
        EXPECT_FALSE( has( src, 0   ) );
        EXPECT_TRUE ( has( src, 100 ) );
        EXPECT_TRUE ( has( src, N   ) );
    }

    // Reopen and verify committed changes persisted
    {
        bptree_set<int> reopened;
        reopened.map_file( test_bpt, flags::named_object_construction_policy::open_existing );
        EXPECT_EQ( reopened.size(), static_cast<std::size_t>( N - 100 + 50 ) );
        EXPECT_FALSE( has( reopened, 0      ) );
        EXPECT_FALSE( has( reopened, 99     ) );
        EXPECT_TRUE ( has( reopened, 100    ) );
        EXPECT_TRUE ( has( reopened, N - 1  ) );
        EXPECT_TRUE ( has( reopened, N      ) );
        EXPECT_TRUE ( has( reopened, N + 49 ) );
    }
}

TEST( bptree_cow, commit_to_file_backed_clone_grows_beyond_target )
{
    // A clone of a file-backed tree that allocates far more nodes than its
    // target holds: commit_to() must grow the target's pool (and so its file)
    // before copying, or the committed header would point at nodes the target
    // never received.
    auto const test_bpt{ "test_cow_commit_grow.bpt" };
    auto constexpr N{ 50 };
    auto constexpr M{ 20000 };

    {
        bptree_set<int> src;
        src.map_file( test_bpt, flags::named_object_construction_policy::create_new_or_truncate_existing );
        for ( int i{ 0 }; i < N; ++i )
            src.insert( i );

        auto const file_length{ std::filesystem::file_size( test_bpt ) };
        auto const file_before{ file_bytes( test_bpt ) };

        bptree_set<int> clone{ src };
        for ( int i{ N }; i < M; ++i )
            clone.insert( i );

        // Growing a private view must neither drop the clone's own writes nor
        // leak them into the target it was cloned from - not even its length.
        EXPECT_EQ( clone.size(), static_cast<std::size_t>( M ) );
        EXPECT_TRUE( std::ranges::equal( clone, std::ranges::iota_view{ 0, M } ) );
        EXPECT_EQ( src.size(), static_cast<std::size_t>( N ) );
        EXPECT_TRUE( std::ranges::equal( src, std::ranges::iota_view{ 0, N } ) );
        EXPECT_EQ( std::filesystem::file_size( test_bpt ), file_length );
        EXPECT_TRUE( file_bytes( test_bpt ) == file_before );

        clone.commit_to( src );

        EXPECT_EQ( src.size(), static_cast<std::size_t>( M ) );
        EXPECT_TRUE( std::ranges::equal( src, std::ranges::iota_view{ 0, M } ) );
        EXPECT_TRUE( has( src, 0     ) );
        EXPECT_TRUE( has( src, N     ) );
        EXPECT_TRUE( has( src, M - 1 ) );
        EXPECT_FALSE( has( src, M ) );
    }

    {
        bptree_set<int> reopened;
        reopened.map_file( test_bpt, flags::named_object_construction_policy::open_existing );
        EXPECT_EQ( reopened.size(), static_cast<std::size_t>( M ) );
        EXPECT_TRUE( std::ranges::equal( reopened, std::ranges::iota_view{ 0, M } ) );
        EXPECT_TRUE( has( reopened, M - 1 ) );
    }
}

TEST( bptree_cow, empty_tree_clone )
{
    bptree_set<int> src;
    src.map_memory();
    ASSERT_TRUE( src.empty() );

    bptree_set<int> clone{ src };
    EXPECT_TRUE( clone.empty() );
    EXPECT_EQ( clone.size(), 0u );
}

TEST( bptree_cow, large_tree_clone )
{
    bptree_set<int> src;
    src.map_memory();

    // Large enough to span many nodes and tree levels
    auto constexpr N{ 100'000 };
    std::vector<int> values( N );
    std::iota( values.begin(), values.end(), 0 );
    src.insert( values );

    bptree_set<int> clone{ src };
    ASSERT_EQ( clone.size(), static_cast<std::size_t>( N ) );

    // Spot-check a few values via find
    EXPECT_TRUE ( has( clone, 0       ) );
    EXPECT_TRUE ( has( clone, N / 2   ) );
    EXPECT_TRUE ( has( clone, N - 1   ) );
    EXPECT_FALSE( has( clone, N       ) );

    // Verify iteration produces the same elements
    EXPECT_TRUE( std::ranges::equal( src, clone ) );
}

TEST( bptree_cow, multiset_clone )
{
    bptree_multiset<int> src;
    src.map_memory();

    // Insert duplicates
    for ( int i{ 0 }; i < 100; ++i )
    {
        src.insert( i );
        src.insert( i ); // duplicate
    }
    ASSERT_EQ( src.size(), 200u );

    bptree_multiset<int> clone{ src };
    ASSERT_EQ( clone.size(), 200u );
    EXPECT_TRUE( std::ranges::equal( src, clone ) );

    // Mutate clone
    clone.insert( 50 ); // third copy of 50
    EXPECT_EQ( clone.size(), 201u );
    EXPECT_EQ( src.size(), 200u );
}


////////////////////////////////////////////////////////////////////////////////
// b+tree COW commit: dirty tracking edge cases
//
// These tests verify selective dirty-page commit through the b+tree
// commit_to() interface, which uses node_header::dirty bits and memcmp.
////////////////////////////////////////////////////////////////////////////////

TEST( bptree_cow, commit_no_mutations )
{
    // Clone with no mutations -- commit should be a no-op (source unchanged).
    bptree_set<int> src;
    src.map_memory();

    auto constexpr N{ 1000 };
    std::vector<int> values( N );
    std::iota( values.begin(), values.end(), 0 );
    src.insert( values );

    // Snapshot source state
    std::vector<int> before( src.begin(), src.end() );

    bptree_set<int> clone{ src };
    // No mutations on clone
    clone.commit_to( src );

    // Source must be identical to before
    EXPECT_EQ( src.size(), static_cast<std::size_t>( N ) );
    std::vector<int> after( src.begin(), src.end() );
    EXPECT_EQ( before, after );
}

TEST( bptree_cow, commit_selective_only_dirty_nodes )
{
    // Verify that a small mutation on a large tree only changes the affected
    // portion -- the rest of the source should remain untouched.
    bptree_set<int> src;
    src.map_memory();

    auto constexpr N{ 10'000 };
    std::vector<int> values( N );
    std::iota( values.begin(), values.end(), 0 );
    src.insert( values );

    bptree_set<int> clone{ src };

    // Mutate only a single element (touches ~1-2 nodes in a large tree)
    clone.insert( N ); // new max element

    clone.commit_to( src );

    // Source must now contain the single new element
    EXPECT_EQ( src.size(), static_cast<std::size_t>( N + 1 ) );
    EXPECT_TRUE( has( src, N ) );

    // All original elements still present
    EXPECT_TRUE( has( src, 0 ) );
    EXPECT_TRUE( has( src, N / 2 ) );
    EXPECT_TRUE( has( src, N - 1 ) );

    // Verify sorted order
#if !__SANITIZE_ADDRESS__
    EXPECT_TRUE( std::ranges::is_sorted( src, src.comp() ) );
#endif
}

TEST( bptree_cow, commit_erase_only )
{
    // Single clone→erase→commit cycle: erase-only mutations stay within
    // the source's node capacity (freed nodes, no new allocations).
    bptree_set<int> src;
    src.map_memory();

    auto constexpr N{ 5000 };
    std::vector<int> values( N );
    std::iota( values.begin(), values.end(), 0 );
    src.insert( values );

    bptree_set<int> clone{ src };

    // Erase a scattered set of values
    for ( int i{ 0 }; i < N; i += 3 )
        (void)clone.erase( i );

    auto const expected_size{ static_cast<std::size_t>( N - ( ( N + 2 ) / 3 ) ) };
    EXPECT_EQ( clone.size(), expected_size );

    clone.commit_to( src );

    EXPECT_EQ( src.size(), expected_size );
    EXPECT_FALSE( has( src, 0 ) );
    EXPECT_FALSE( has( src, 3 ) );
    EXPECT_TRUE ( has( src, 1 ) );
    EXPECT_TRUE ( has( src, 2 ) );
    EXPECT_TRUE ( has( src, N - 1 ) ); // last value untouched
#if !__SANITIZE_ADDRESS__
    EXPECT_TRUE( std::ranges::is_sorted( src, src.comp() ) );
#endif
}

TEST( bptree_cow, commit_heavy_erase )
{
    // Heavy erase touching many nodes across the tree.
    // Verifies dirty tracking with large-scale node modifications.
    bptree_set<int> src;
    src.map_memory();

    auto constexpr N{ 5000 };
    std::vector<int> values( N );
    std::iota( values.begin(), values.end(), 0 );
    src.insert( values );

    bptree_set<int> clone{ src };

    // Erase all even numbers (half the tree, touching every leaf node)
    for ( int i{ 0 }; i < N; i += 2 )
        (void)clone.erase( i );

    EXPECT_EQ( clone.size(), static_cast<std::size_t>( N / 2 ) );

    clone.commit_to( src );

    EXPECT_EQ( src.size(), static_cast<std::size_t>( N / 2 ) );
    EXPECT_FALSE( has( src, 0 ) );
    EXPECT_FALSE( has( src, 2 ) );
    EXPECT_FALSE( has( src, N - 2 ) );
    EXPECT_TRUE ( has( src, 1 ) );
    EXPECT_TRUE ( has( src, 3 ) );
    EXPECT_TRUE ( has( src, N - 1 ) );
#if !__SANITIZE_ADDRESS__
    EXPECT_TRUE( std::ranges::is_sorted( src, src.comp() ) );
#endif
}

TEST( bptree_cow, commit_clone_shrinks_below_source )
{
    // Clone shrinks significantly (lots of erases). commit_to must handle
    // the case where the clone's size is much smaller than the source.
    bptree_set<int> src;
    src.map_memory();

    auto constexpr N{ 5000 };
    std::vector<int> values( N );
    std::iota( values.begin(), values.end(), 0 );
    src.insert( values );

    bptree_set<int> clone{ src };

    // Erase 80% of elements
    for ( int i{ 0 }; i < N; i += 5 )
    {
        (void)clone.erase( i );
        (void)clone.erase( i + 1 );
        (void)clone.erase( i + 2 );
        (void)clone.erase( i + 3 );
        // keep i+4
    }
    auto const clone_size{ clone.size() };
    EXPECT_EQ( clone_size, static_cast<std::size_t>( N / 5 ) );

    clone.commit_to( src );

    // Source now reflects the clone's heavily pruned state.
    // (After swap-based commit_to, we only verify size — clone holds old src state.)
    EXPECT_EQ( src.size(), clone_size );
}

TEST( bptree_cow, commit_scattered_erase )
{
    // Erase elements scattered throughout the tree (every 7th element).
    // This touches many different leaf nodes -- verifies dirty tracking
    // catches modifications across the entire tree.
    bptree_set<int> src;
    src.map_memory();

    auto constexpr N{ 7000 };
    std::vector<int> values( N );
    std::iota( values.begin(), values.end(), 0 );
    src.insert( values );

    bptree_set<int> clone{ src };

    auto erased_count{ 0 };
    for ( int i{ 0 }; i < N; i += 7 )
    {
        (void)clone.erase( i );
        ++erased_count;
    }

    auto const expected_size{ static_cast<std::size_t>( N - erased_count ) };
    EXPECT_EQ( clone.size(), expected_size );

    clone.commit_to( src );

    EXPECT_EQ( src.size(), expected_size );
    EXPECT_FALSE( has( src, 0 ) );
    EXPECT_FALSE( has( src, 7 ) );
    EXPECT_FALSE( has( src, 6993 ) ); // last multiple of 7 < N
    EXPECT_TRUE ( has( src, 1 ) );
    EXPECT_TRUE ( has( src, 6 ) );
    EXPECT_TRUE ( has( src, 6999 ) ); // 6999 % 7 == 6 → not erased
#if !__SANITIZE_ADDRESS__
    EXPECT_TRUE( std::ranges::is_sorted( src, src.comp() ) );
#endif
}

TEST( bptree_cow, commit_to_file_backed_erase )
{
    // File-backed commit with erases: verify persistence to disk.
    auto const test_bpt{ "test_cow_file_erase.bpt" };
    auto constexpr N{ 2000 };

    // Create file-backed tree, clone→erase→commit, verify file persistence.
    {
        bptree_set<int> src;
        src.map_file( test_bpt, flags::named_object_construction_policy::create_new_or_truncate_existing );
        std::vector<int> values( N );
        std::iota( values.begin(), values.end(), 0 );
        src.insert( values );

        // Clone, erase first 400 elements, commit back
        {
            bptree_set<int> clone{ src };
            for ( int i{ 0 }; i < 400; ++i )
                (void)clone.erase( i );
            clone.commit_to( src );
        }

        EXPECT_EQ( src.size(), static_cast<std::size_t>( N - 400 ) );
        EXPECT_FALSE( has( src, 0 ) );
        EXPECT_FALSE( has( src, 399 ) );
        EXPECT_TRUE ( has( src, 400 ) );
        EXPECT_TRUE ( has( src, N - 1 ) );
    }

    // Reopen and verify final state persisted to file
    {
        bptree_set<int> reopened;
        reopened.map_file( test_bpt, flags::named_object_construction_policy::open_existing );
        EXPECT_EQ( reopened.size(), static_cast<std::size_t>( N - 400 ) );
        EXPECT_FALSE( has( reopened, 0   ) );
        EXPECT_FALSE( has( reopened, 399 ) );
        EXPECT_TRUE ( has( reopened, 400 ) );
        EXPECT_TRUE ( has( reopened, N - 1 ) );
#if !__SANITIZE_ADDRESS__
        EXPECT_TRUE( std::ranges::is_sorted( reopened, reopened.comp() ) );
#endif
    }
}

TEST( bptree_cow, commit_single_element_change )
{
    // Minimal commit: change exactly one element. Verifies that the dirty
    // tracking identifies the single modified leaf node.
    bptree_set<int> src;
    src.map_memory();

    auto constexpr N{ 10000 };
    std::vector<int> values( N );
    std::iota( values.begin(), values.end(), 0 );
    src.insert( values );

    bptree_set<int> clone{ src };

    // Erase one element from the middle
    auto const target{ N / 2 };
    (void)clone.erase( target );
    EXPECT_EQ( clone.size(), static_cast<std::size_t>( N - 1 ) );

    clone.commit_to( src );

    EXPECT_EQ( src.size(), static_cast<std::size_t>( N - 1 ) );
    EXPECT_FALSE( has( src, target ) );
    // Neighbors are untouched
    EXPECT_TRUE( has( src, target - 1 ) );
    EXPECT_TRUE( has( src, target + 1 ) );
    EXPECT_TRUE( has( src, 0 ) );
    EXPECT_TRUE( has( src, N - 1 ) );
#if !__SANITIZE_ADDRESS__
    EXPECT_TRUE( std::ranges::is_sorted( src, src.comp() ) );
#endif
}

TEST( bptree_cow, commit_then_continue_using_source )
{
    // After committing to source, source should be fully functional for
    // further inserts/erases/iteration.
    bptree_set<int> src;
    src.map_memory();

    auto constexpr N{ 1500 };
    std::vector<int> values( N );
    std::iota( values.begin(), values.end(), 0 );
    src.insert( values );

    // Clone, mutate, commit
    {
        bptree_set<int> clone{ src };
        for ( int i{ 0 }; i < 100; ++i )
            (void)clone.erase( i );
        clone.insert( N );
        clone.commit_to( src );
    }

    // Source is now modified; verify it's fully usable
    EXPECT_EQ( src.size(), static_cast<std::size_t>( N - 100 + 1 ) );

    // Continue mutating source directly
    src.insert( N + 1 );
    src.insert( N + 2 );
    (void)src.erase( 200 );

    EXPECT_EQ( src.size(), static_cast<std::size_t>( N - 100 + 1 + 2 - 1 ) );
    EXPECT_TRUE ( has( src, N + 1 ) );
    EXPECT_TRUE ( has( src, N + 2 ) );
    EXPECT_FALSE( has( src, 200 ) );

#if !__SANITIZE_ADDRESS__
    EXPECT_TRUE( std::ranges::is_sorted( src, src.comp() ) );
#endif

    // Clone again from the mutated source -- verify it works
    bptree_set<int> clone2{ src };
    EXPECT_EQ( clone2.size(), src.size() );
    EXPECT_TRUE( std::ranges::equal( src, clone2 ) );
}

TEST( bptree_cow, commit_multiset_clone )
{
    // multiset_clone: bptree_multiset COW (allows duplicate keys).
    // Verifies that duplicate keys are correctly handled by COW + commit.
    bptree_multiset<int> src;
    src.map_memory();

    // Insert values with duplicates
    for ( int i{ 0 }; i < 500; ++i )
    {
        src.insert( i );
        src.insert( i ); // duplicate
    }
    ASSERT_EQ( src.size(), 1000u );

    bptree_multiset<int> clone{ src };
    ASSERT_EQ( clone.size(), 1000u );

    // Add more duplicates to clone
    for ( int i{ 0 }; i < 100; ++i )
        clone.insert( i ); // third copy of 0..99

    // Erase one copy of 499
    auto it{ clone.find( 499 ) };
    ASSERT_NE( it, clone.end() );
    clone.erase( it );

    EXPECT_EQ( clone.size(), 1099u ); // +100 -1

    clone.commit_to( src );

    EXPECT_EQ( src.size(), 1099u );
    EXPECT_EQ( std::ranges::count( src, 50 ), 3 );   // 3 copies of 50
    EXPECT_EQ( std::ranges::count( src, 499 ), 1 );   // 1 copy left
    EXPECT_EQ( std::ranges::count( src, 250 ), 2 );   // untouched duplicates
    EXPECT_TRUE( std::ranges::is_sorted( src, src.comp() ) );
}

TEST( bptree_cow, commit_bulk_erase )
{
    // Regression test for missing mark_dirty() in unlink_left/unlink_right.
    // Bulk erase (sorted span) goes through erase_sorted_impl which frees
    // nodes via unlink_right. The sibling whose .left pointer was cleared
    // must be marked dirty for commit_to's memcmp check to pass.
    bptree_set<int> src;
    src.map_memory();

    auto constexpr N{ 2000 };
    std::vector<int> values( N );
    std::iota( values.begin(), values.end(), 0 );
    src.insert( values );

    bptree_set<int> clone{ src };

    // Bulk erase a contiguous range -- triggers node unlinking/freeing
    std::vector<int> to_erase( 500 );
    std::iota( to_erase.begin(), to_erase.end(), 100 ); // erase keys [100..599]
    clone.erase_sorted( to_erase );
    EXPECT_EQ( clone.size(), static_cast<std::size_t>( N - 500 ) );

    // commit_to: in Debug builds this asserts that every modified node was
    // marked dirty. Before the fix, unlink_right left sibling nodes
    // un-marked, causing the assertion to fire here.
    clone.commit_to( src );

    EXPECT_EQ( src.size(), static_cast<std::size_t>( N - 500 ) );
    EXPECT_FALSE( has( src, 100 ) );
    EXPECT_FALSE( has( src, 599 ) );
    EXPECT_TRUE ( has( src, 99  ) );
    EXPECT_TRUE ( has( src, 600 ) );
    EXPECT_TRUE ( has( src, 0   ) );
    EXPECT_TRUE ( has( src, N - 1 ) );
#if !__SANITIZE_ADDRESS__
    EXPECT_TRUE( std::ranges::is_sorted( src, src.comp() ) );
#endif
}

TEST( bptree_cow, commit_bulk_insert_reuses_freed_leaves )
{
    // Regression test for missing mark_dirty() in bulk_insert_prepare's
    // free-list reuse path.
    //
    // Sequence that exposes the bug:
    //   1. Populate src with N keys (allocates several leaves).
    //   2. COW clone + erase a contiguous range so multiple whole leaves
    //      get freed; commit back so src ends up with a non-empty free
    //      list whose nodes are clean from the master's point of view.
    //   3. COW clone again + bulk-insert keys via the sized-range insert
    //      overload. bulk_insert_prepare's `can_preallocate` branch then
    //      walks the free list directly (no `new_node()` call) and fills
    //      the freed leaves with new keys. Before the fix it did NOT call
    //      mark_dirty() on those populated leaves.
    //   4. commit_to: selective dirty-node copy skips the populated leaves
    //      (their dirty bit was left at the post-erase clean state from
    //      the master) and src never receives the new key bytes.
    //   5. Reading src would then return wrong contents — `has()` for the
    //      inserted keys would fail, and tree walks could even hit stale
    //      bytes left over from the freed nodes.
    //
    // To stress the bug, the inserted batch must span multiple leaves so
    // the middle ones (which no incidental mark_dirty path reaches) are
    // exercised, not just the head/tail.
    bptree_set<int> src;
    src.map_memory();

    auto constexpr N        { 4000 };
    auto constexpr erase_lo { 500  };
    auto constexpr erased   { 1500 };
    auto constexpr erase_hi { erase_lo + erased }; // 2000
    auto constexpr inserts  { 1500 }; // disjoint keys [N..N+inserts)
    static_assert( erase_hi <= N );

    {
        std::vector<int> values( N );
        std::iota( values.begin(), values.end(), 0 );
        src.insert( values );
    }
    ASSERT_EQ( src.size(), static_cast<std::size_t>( N ) );

    // Step 2: drop a contiguous middle range so several whole leaves end up
    // on src's free list after the commit.
    {
        bptree_set<int> clone{ src };
        std::vector<int> to_erase( erased );
        std::iota( to_erase.begin(), to_erase.end(), erase_lo );
        clone.erase_sorted( to_erase );
        ASSERT_EQ( clone.size(), static_cast<std::size_t>( N - erased ) );
        clone.commit_to( src );
    }
    ASSERT_EQ( src.size(), static_cast<std::size_t>( N - erased ) );

    // Step 3+4: bulk-insert a sized range so bulk_insert_prepare takes the
    // can_preallocate branch and pulls leaves straight off src's free list.
    {
        bptree_set<int> clone{ src };
        std::vector<int> to_insert( inserts );
        std::iota( to_insert.begin(), to_insert.end(), N );
        EXPECT_EQ( clone.insert( to_insert ), static_cast<std::size_t>( inserts ) );
        ASSERT_EQ( clone.size(), static_cast<std::size_t>( N - erased + inserts ) );
        clone.commit_to( src );
    }

    // Step 5: every freshly inserted key must be visible in src.  Before the
    // fix, leaves drawn from the free list were populated but not marked
    // dirty, so commit_to skipped them and these lookups would fail
    // (or worse, blow up while traversing stale free-list bytes).
    EXPECT_EQ( src.size(), static_cast<std::size_t>( N - erased + inserts ) );
    for ( int k{ N }; k < N + inserts; ++k )
    {
        EXPECT_TRUE( has( src, k ) ) << "missing inserted key " << k;
    }
    // Surviving keys from the initial population are untouched.
    EXPECT_TRUE ( has( src, 0              ) );
    EXPECT_TRUE ( has( src, erase_lo - 1   ) );
    EXPECT_TRUE ( has( src, erase_hi       ) );
    EXPECT_TRUE ( has( src, N - 1          ) );
    EXPECT_FALSE( has( src, erase_lo       ) );
    EXPECT_FALSE( has( src, erase_hi - 1   ) );
#if !__SANITIZE_ADDRESS__
    EXPECT_TRUE( std::ranges::is_sorted( src, src.comp() ) );
#endif
}

////////////////////////////////////////////////////////////////////////////////
// COW expand test: clone a b+tree, grow it (trigger mapped_view::expand on the
// COW view), verify both source and clone are intact.
// This exercises the Windows COW-aware expand fallback (memcpy of private pages
// to new section view) and the Linux/macOS paths (mremap/mach_vm_remap).
////////////////////////////////////////////////////////////////////////////////

TEST( cow, bptree_cow_expand )
{
    bptree_set<int> src;
    src.map_memory( 1000 );

    // Populate source with 500 elements (fills several leaf nodes)
    for ( int i{ 0 }; i < 500; ++i )
        src.insert( i * 2 ); // even numbers 0..998

    ASSERT_EQ( src.size(), 500 );

    // COW clone
    bptree_set<int> clone{ src };
    ASSERT_EQ( clone.size(), 500 );

    // Verify clone has the same data
    EXPECT_TRUE( has( clone, 0   ) );
    EXPECT_TRUE( has( clone, 498 ) );
    EXPECT_TRUE( has( clone, 998 ) );

    // Mutate the clone (triggers COW page breaks)
    clone.insert( 1 );   // odd number between 0 and 2
    clone.insert( 999 ); // new max
    clone.erase( 0 );    // remove min
    EXPECT_EQ( clone.size(), 501 ); // 500 + 2 inserts - 1 erase

    // Now grow the clone significantly — this triggers expand() on the COW view.
    // The expand must preserve COW-modified pages (insert/erase above).
    for ( int i{ 1000 }; i < 5000; i += 2 )
        clone.insert( i );

    EXPECT_EQ( clone.size(), 501 + 2000 ); // 501 + 2000 new elements

    // Verify clone integrity after expand
    EXPECT_FALSE( has( clone, 0 ) );    // was erased
    EXPECT_TRUE ( has( clone, 1 ) );     // was inserted
    EXPECT_TRUE ( has( clone, 999 ) );   // was inserted
    EXPECT_TRUE ( has( clone, 4998 ) );  // new element after expand
    EXPECT_TRUE ( std::ranges::is_sorted( clone, clone.comp() ) );

    // Verify source is UNMODIFIED (COW isolation)
    EXPECT_EQ( src.size(), 500 );
    EXPECT_TRUE ( has( src, 0 ) );    // still present in source
    EXPECT_FALSE( has( src, 1 ) );    // not in source
    EXPECT_FALSE( has( src, 999 ) );  // not in source
    EXPECT_FALSE( has( src, 4998 ) ); // not in source
    EXPECT_TRUE ( std::ranges::is_sorted( src, src.comp() ) );
}

// free() marks every node it writes dirty, and map_memory() threads the whole
// reserved pool through it - so without care a tree nobody has touched owes its
// entire pool to the first commit_to() of its first COW clone.  Measured before
// the fix: 169 of the 170 nodes that commit copied held no values at all.
// The dirty set is indexed by node, so it belongs to a pool: when two trees
// swap pools (merge into an empty tree does exactly that) each must take the
// other's set with it.  Left behind, the set is sized for the wrong pool, and
// the next node allocated past its end is marked outside it.
TEST( bptree_cow, swapped_pools_keep_their_dirty_sets )
{
    bptree_set<int> filled;
    filled.map_memory( 200 * bptree_set<int>::node_byte_size() / sizeof( int ) );
    std::vector<int> values( 20000 );
    std::iota( values.begin(), values.end(), 0 );
    filled.insert( values );

    bptree_set<int> empty;
    empty.map_memory();
    ASSERT_EQ( empty.merge( std::move( filled ) ), values.size() ); // takes the pool over

    // grow the adopted pool well past what the set it arrived with would cover -
    // one key at a time: a bulk insert reserves first, and reserving resizes
    // the set, which would hide a set left behind by the swap
    std::iota( values.begin(), values.end(), 100000 );
    for ( auto const v : values )
        empty.insert( v );
    EXPECT_EQ( empty.size(), 2 * values.size() );
    EXPECT_GT( empty.nodes_dirty(), 0u );
    EXPECT_LE( empty.nodes_dirty(), empty.nodes_reserved() );
    // and the tree that got the empty pool is just as usable
    filled.insert( values );
    EXPECT_EQ( filled.size(), values.size() );
}

TEST( bptree_cow, a_fresh_tree_owes_a_commit_nothing )
{
    bptree_set<int> src;
    // Reserve far more than the tree will hold, so the free pool dominates and
    // a per-pool-node cost would be unmissable.  map_memory counts values, and
    // how many nodes a given count comes to depends on the node size, so ask
    // for roughly 200 nodes' worth whatever that size is.
    src.map_memory( 200 * bptree_set<int>::node_byte_size() / sizeof( int ) );
    EXPECT_GT( src.nodes_reserved(), 100u ) << "the pool has to be large for this to measure anything";
    EXPECT_EQ( src.nodes_dirty(), 0u ) << "a just-created tree has nothing to commit";

    std::vector<int> values( 100 );
    std::iota( values.begin(), values.end(), 0 );
    src.insert( values );
    // The fill dirties what it fills and a little free-list bookkeeping, and
    // nothing like the whole pool.  Not "dirty <= used": taking a node off the
    // free list also rewrites its successor's back-link (new_node ->
    // unlink_right), so one allocation legitimately dirties two nodes.
    auto constexpr free_list_bookkeeping{ 2u };
    EXPECT_LE( src.nodes_dirty(), src.nodes_used() + free_list_bookkeeping );
    EXPECT_LT( src.nodes_dirty(), src.nodes_reserved() / 2 );

    // And a clone's commit stays proportional to what the clone changed, on the
    // first commit as much as on the second - commit_to clears the bit in its
    // target, so a pool that started dirty would have made only the first one
    // expensive and hidden the cost from a single-commit test.
    for ( auto const key : { 1000, 1001 } )
    {
        bptree_set<int> clone{ src };
        auto const before{ clone.nodes_dirty() };
        clone.insert( key );
        // One key touches its leaf, the path above it, and the free-list
        // bookkeeping for anything it had to allocate - a handful, not a pool.
        EXPECT_LT( clone.nodes_dirty() - before, clone.nodes_reserved() / 2 );
        clone.commit_to( src );
        EXPECT_TRUE( has( src, key ) );
    }
}

#ifdef NDEBUG // bench only release builds (the debug build memcmps every clean node)

namespace
{
    // Soft page faults taken by this process: what the commit's search for
    // changed nodes actually costs on a copy-on-write clone, as opposed to the
    // copying it then does.
    [[ nodiscard ]] std::uint64_t soft_page_faults() noexcept
    {
#   ifdef _WIN32
        PROCESS_MEMORY_COUNTERS pmc{};
        return GetProcessMemoryInfo( GetCurrentProcess(), &pmc, sizeof( pmc ) ) ? pmc.PageFaultCount : 0;
#   else
        rusage ru{};
        return ( getrusage( RUSAGE_SELF, &ru ) == 0 ) ? static_cast<std::uint64_t>( ru.ru_minflt ) : 0;
#   endif
    }
} // anonymous namespace

// What a COW commit costs when almost nothing changed.
//
// commit_to() decides per node, and it reads that decision out of the node
// itself - so it touches the first cache line of every node in the RESERVED
// pool, however few of them the transaction actually wrote.  On a clone whose
// pages are copy-on-write that read is also what faults them in.  The numbers
// below are the ones a different dirty-tracking mechanism has to beat: a pool
// sweep that is paid per reserved node, not per changed one.
TEST( bptree_cow, benchmark_commit_of_a_small_change )
{
    auto constexpr reps{ 5 };
    for ( auto const keys : { 10'000u, 100'000u, 1'000'000u, 4'000'000u } )
    {
        bptree_set<std::uint32_t> src;
        src.map_memory();
        std::vector<std::uint32_t> values( keys );
        std::iota( values.begin(), values.end(), 0u );
        src.insert( values );

        // The build leaves every node it wrote dirty, so the first commit after
        // it copies the whole tree.  That is a one-off; what a transaction pays
        // over and over is the steady state below, so settle it first.
        {
            bptree_set<std::uint32_t> warmup{ src };
            warmup.commit_to( src );
        }

        std::uint64_t ns{ 0 };
        std::uint64_t faults{ 0 };
        std::size_t   dirty_total{ 0 };
        for ( auto rep{ 0 }; rep < reps; ++rep )
        {
            bptree_set<std::uint32_t> clone{ src };
            clone.insert( keys + 1 + static_cast<std::uint32_t>( rep ) );
            auto const dirty{ clone.nodes_dirty() };
            auto const faults0{ soft_page_faults() };
            auto const start{ std::chrono::steady_clock::now() };
            clone.commit_to( src );
            ns += static_cast<std::uint64_t>( std::chrono::duration_cast<std::chrono::nanoseconds>( std::chrono::steady_clock::now() - start ).count() );
            faults += soft_page_faults() - faults0;
            dirty_total += dirty;
        }
        std::println
        (
            "{:>9} keys, {:6} nodes ({:6} KiB): commit {:8.1f} us, {:8.1f} page faults, for {:4.1f} dirty nodes",
            keys, src.nodes_used(),
            std::size_t( src.nodes_used() ) * bptree_set<std::uint32_t>::node_byte_size() / 1024,
            double( ns ) / reps / 1000.0,
            double( faults ) / reps,
            double( dirty_total ) / reps
        );
    }
} // bptree_cow.benchmark_commit_of_a_small_change

// What the OS's own dirty-page tracking costs per commit, for comparison with
// the dirty_node_set above: one batch query over the clone's whole mapping,
// then a lookup per page.  Kernel tracking exists on Linux and Windows and not
// on macOS, which is why it cannot be the only mechanism.
TEST( bptree_cow, benchmark_kernel_dirty_tracking )
{
    auto constexpr reps{ 5 };
    for ( auto const keys : { 1'000'000u, 4'000'000u } )
    {
        bptree_set<std::uint32_t> src;
        src.map_memory();
        std::vector<std::uint32_t> values( keys );
        std::iota( values.begin(), values.end(), 0u );
        src.insert( values );
        { bptree_set<std::uint32_t> warmup{ src }; warmup.commit_to( src ); }

        auto const bytes{ src.node_pool_bytes().size() };

        std::uint64_t arm_ns{ 0 }, snap_ns{ 0 }, scan_ns{ 0 };
        bool kernel{ false };
        std::size_t reported_dirty{ 0 };
        for ( auto rep{ 0 }; rep < reps; ++rep )
        {
            bptree_set<std::uint32_t> clone{ src };
            detail::dirty_tracker tracker;
            auto const t0{ std::chrono::steady_clock::now() };
            tracker.arm( const_cast<std::byte *>( clone.node_pool_bytes().data() ), clone.node_pool_bytes().size() );
            auto const t1{ std::chrono::steady_clock::now() };
            clone.insert( keys + 1 + static_cast<std::uint32_t>( rep ) );
            auto const t2{ std::chrono::steady_clock::now() };
            tracker.snapshot();
            auto const t3{ std::chrono::steady_clock::now() };
            std::size_t dirty{ 0 };
            for ( std::size_t off{ 0 }; off < bytes; off += page_size )
                dirty += tracker.is_dirty( off );
            auto const t4{ std::chrono::steady_clock::now() };
            kernel = tracker.has_kernel_tracking();
            arm_ns  += static_cast<std::uint64_t>( std::chrono::duration_cast<std::chrono::nanoseconds>( t1 - t0 ).count() );
            snap_ns += static_cast<std::uint64_t>( std::chrono::duration_cast<std::chrono::nanoseconds>( t3 - t2 ).count() );
            scan_ns += static_cast<std::uint64_t>( std::chrono::duration_cast<std::chrono::nanoseconds>( t4 - t3 ).count() );
            reported_dirty += dirty;
        }
        std::println
        (
            "{:>9} keys ({:6} KiB, {} pages): kernel tracking {}: arm {:7.1f} us, snapshot {:7.1f} us, per-page scan {:7.1f} us, {:.1f} pages reported dirty",
            keys, bytes / 1024, bytes / page_size, kernel ? "YES" : "no",
            double( arm_ns ) / reps / 1000.0, double( snap_ns ) / reps / 1000.0, double( scan_ns ) / reps / 1000.0,
            double( reported_dirty ) / reps
        );
    }
} // bptree_cow.benchmark_kernel_dirty_tracking

// Bit per node vs byte per node, both in ONE binary.
//
// Two builds cannot answer this: the marking path is a few instructions inside
// a much larger tree operation, and the difference between two builds of the
// whole library moved an unrelated metric (lookup) by 1.5%.  Here the two sets
// are measured back to back in the same process, over the same sequence of
// node indices, so what is left is the mechanism: a byte store versus an
// or-into-a-word read-modify-write on the marking side, and 1/8th the memory
// to walk on the scanning side.
namespace
{
    struct byte_per_node
    {
        void reset( std::size_t const n ) { bytes_.clear(); bytes_.resize( n, std::uint8_t{ 0 } ); }
        void set  ( std::uint32_t const i ) noexcept { bytes_[ i ] = 1; }
        [[ nodiscard ]] std::uint32_t scan( std::uint32_t const past_the_last ) const noexcept
        {
            std::uint32_t seen{ 0 };
            for ( std::uint32_t i{ 0 }; i < past_the_last; ++i )
                seen += ( bytes_[ i ] != 0 ) ? ( i + 1 ) : 0;
            return seen;
        }
        heap_vector<std::uint8_t> bytes_;
    };
} // anonymous namespace

TEST( bptree_cow, benchmark_bit_vs_byte_per_node )
{
    auto constexpr nodes { 33'604u };  // the 4M-key tree above
    auto constexpr marks { 3'000'000u };
    auto constexpr blocks{ 4 };

    // A random insert marks the leaf it lands in, its parent, and now and then
    // a sibling: indices that are near each other within a level, and far
    // apart between levels.
    std::mt19937 rng{ 20260923 };
    std::vector<std::uint32_t> sequence( marks );
    {
        std::uniform_int_distribution<std::uint32_t> leaf { nodes / 3, nodes - 1 };
        std::uniform_int_distribution<std::uint32_t> inner{ 0u, nodes / 3 };
        for ( std::size_t i{ 0 }; i < sequence.size(); ++i )
            sequence[ i ] = ( i % 3 ) ? leaf( rng ) : inner( rng );
    }

    dirty_node_set bits; byte_per_node bytes;
    std::uint64_t bit_mark_ns{ 0 }, byte_mark_ns{ 0 }, bit_scan_ns{ 0 }, byte_scan_ns{ 0 };
    std::uint64_t sink{ 0 };

    for ( auto block{ 0 }; block < blocks; ++block )
    {
        auto const mark_bits{ [ & ]
        {
            bits.reset( nodes );
            auto const t0{ std::chrono::steady_clock::now() };
            for ( auto const i : sequence ) bits.set( i );
            bit_mark_ns += static_cast<std::uint64_t>( std::chrono::duration_cast<std::chrono::nanoseconds>( std::chrono::steady_clock::now() - t0 ).count() );
        } };
        auto const mark_bytes{ [ & ]
        {
            bytes.reset( nodes );
            auto const t0{ std::chrono::steady_clock::now() };
            for ( auto const i : sequence ) bytes.set( i );
            byte_mark_ns += static_cast<std::uint64_t>( std::chrono::duration_cast<std::chrono::nanoseconds>( std::chrono::steady_clock::now() - t0 ).count() );
        } };
        // reversed on alternate blocks, so a monotone drift cannot read as an arm effect
        if ( block % 2 ) { mark_bytes(); mark_bits(); } else { mark_bits(); mark_bytes(); }

        // the scan, with a single node dirty - what a commit of a small change does
        bits.reset( nodes ); bits.set( nodes - 7 );
        bytes.reset( nodes ); bytes.set( nodes - 7 );
        {
            auto const t0{ std::chrono::steady_clock::now() };
            for ( auto i{ bits.next_set( 0 ) }; i < nodes; i = bits.next_set( i + 1 ) ) sink += i + 1;
            bit_scan_ns += static_cast<std::uint64_t>( std::chrono::duration_cast<std::chrono::nanoseconds>( std::chrono::steady_clock::now() - t0 ).count() );
        }
        {
            auto const t0{ std::chrono::steady_clock::now() };
            sink += bytes.scan( nodes );
            byte_scan_ns += static_cast<std::uint64_t>( std::chrono::duration_cast<std::chrono::nanoseconds>( std::chrono::steady_clock::now() - t0 ).count() );
        }
    }

    EXPECT_GT( sink, 0u ); // the timed work must not be dead code
    std::println
    (
        "{} nodes: mark {:6.3f} ns/mark (bit) vs {:6.3f} ns/mark (byte)   |   scan of one dirty node {:8.2f} us (bit) vs {:8.2f} us (byte)   |   footprint {} vs {} KiB",
        nodes,
        double( bit_mark_ns  ) / ( blocks * marks ), double( byte_mark_ns ) / ( blocks * marks ),
        double( bit_scan_ns  ) / blocks / 1000.0,    double( byte_scan_ns ) / blocks / 1000.0,
        nodes / 8 / 1024, nodes / 1024
    );
} // bptree_cow.benchmark_bit_vs_byte_per_node

#endif // NDEBUG

//------------------------------------------------------------------------------
} // namespace psi::vm
//------------------------------------------------------------------------------
