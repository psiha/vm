#include <psi/vm/containers/vm_vector.hpp>
#include <psi/vm/align.hpp>

#include "resident_pages.hpp"

#include <gtest/gtest.h>

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <limits>
#include <new>
#include <print>
#include <system_error>
#include <vector>

#ifdef _WIN32
#   include <windows.h>
#else
#   include <sys/mman.h>
#   include <sys/stat.h>
#endif
//------------------------------------------------------------------------------
namespace psi::vm
{
//------------------------------------------------------------------------------

TEST( vm_vector, anon_memory_backed )
{
    psi::vm::vm_vector<double, std::uint32_t> vec;
    vec.map_memory();
    EXPECT_EQ( vec.size(), 0 );
    vec.append_range({ 3.14, 0.14, 0.04 });
    EXPECT_EQ( vec.size(), 3 );
    EXPECT_EQ( vec[ 0 ], 3.14 );
    EXPECT_EQ( vec[ 1 ], 0.14 );
    EXPECT_EQ( vec[ 2 ], 0.04 );
    vec.grow_by( 12345678, default_init );
    // test growth (with 'probable' relocation) does not destroy contents
    EXPECT_EQ( vec[ 0 ], 3.14 );
    EXPECT_EQ( vec[ 1 ], 0.14 );
    EXPECT_EQ( vec[ 2 ], 0.04 );
}

// A request the process cannot map must fail and leave nothing attached. Where
// the section object is created before the view, a failed view used to keep
// the section, and destruction then stored the length through that view.
TEST( vm_vector, impossible_map_leaves_storage_unattached )
{
    psi::vm::vm_vector<std::byte> vec;
    auto const tooLarge{ std::numeric_limits<std::size_t>::max() / 4 };
    auto mapped{ vec.map_memory( tooLarge )() };
    EXPECT_FALSE( static_cast<bool>( mapped ) );
    EXPECT_FALSE( vec.storage_base().has_attached_storage() );
}

// A default constructed vm_vector has no backing store: it reads as empty,
// clearing or shrinking it is a no-op, and the first growth attaches anonymous
// memory, so it can be used as a plain container without map_memory().
TEST( vm_vector, first_growth_attaches_anonymous_memory )
{
    psi::vm::vm_vector<std::uint32_t, std::uint32_t> vec;
    EXPECT_TRUE ( vec.empty() );
    EXPECT_EQ   ( vec.size(), 0 );
    EXPECT_EQ   ( vec.capacity(), 0 );
    EXPECT_EQ   ( vec.data(), nullptr );
    vec.clear();
    vec.shrink_to_fit();
    EXPECT_FALSE( vec.storage_base().has_attached_storage() );

    vec.grow_by_amortized( 3, no_init );
    EXPECT_TRUE( vec.storage_base().has_attached_storage() );
    ASSERT_EQ  ( vec.size(), 3 );
    vec[ 0 ] = 1; vec[ 1 ] = 2; vec[ 2 ] = 3;
    for ( std::uint32_t i{ 4 }; i <= 100'000; ++i )
        vec.push_back( i );
    ASSERT_EQ( vec.size(), 100'000 );
    for ( std::uint32_t i{ 0 }; i < vec.size(); ++i )
        ASSERT_EQ( vec[ i ], i + 1 );

    // The first reserve() maps the requested capacity in one go: filling it
    // then neither grows nor moves the mapping.
    psi::vm::vm_vector<std::uint32_t, std::uint32_t> reserved;
    reserved.reserve( 1000 );
    EXPECT_GE( reserved.capacity(), 1000 );
    EXPECT_EQ( reserved.size(), 0 );
    auto const * const first_data{ reserved.data() };
    auto const mapped{ reserved.mapped_size() };
    reserved.grow_by( 1000, value_init );
    EXPECT_EQ( reserved.data(), first_data );
    EXPECT_EQ( reserved.mapped_size(), mapped );
}

// A first growth of at least a PMD span (2 MiB with the 4 KiB granule) through
// the amortized append entry maps the whole request in the one call and, on
// Linux, ends on a PMD boundary like every later growth: filling what it
// reserved then neither grows nor moves the mapping.
TEST( vm_vector, first_amortized_growth_maps_whole_pmd_spans )
{
    std::size_t constexpr pmd_span{ std::size_t{ page_size } * ( page_size / sizeof( std::uint64_t ) ) };
    std::uint32_t constexpr request{ static_cast<std::uint32_t>( 3 * pmd_span / 2 / sizeof( std::uint32_t ) ) }; // 1.5 spans

    psi::vm::vm_vector<std::uint32_t, std::uint32_t> vec;
    vec.grow_by_amortized( request, no_init );
    ASSERT_EQ( vec.size(), request );
    ASSERT_GE( vec.capacity(), request );
    EXPECT_GE( vec.mapped_size(), std::size_t{ request } * sizeof( std::uint32_t ) );
#if defined( __linux__ ) && !defined( __ANDROID__ )
    EXPECT_EQ( vec.mapped_size() % pmd_span, 0U ) << "the first growth left its last span in small pages";
#endif
    auto const * const first_data{ vec.data() };
    auto const mapped  { vec.mapped_size() };
    auto const capacity{ vec.capacity() };
    for ( std::uint32_t i{ 0 }; i < request; ++i )
        vec[ i ] = i;
    while ( vec.size() < capacity )
        vec.push_back( vec.size() );
    EXPECT_EQ( vec.data(), first_data );
    EXPECT_EQ( vec.mapped_size(), mapped );
    for ( std::uint32_t i{ 0 }; i < vec.size(); ++i )
        ASSERT_EQ( vec[ i ], i );
}

// A 32 bit counter of 8 byte elements counts more elements than 32 bits of
// bytes hold: the storage's byte counts must not be narrowed to the counter
// (only address space is taken: nothing past two pages is written).
TEST( vm_vector, narrow_counter_of_wide_elements_passes_4_gib )
{
#ifdef _WIN32
    GTEST_SKIP() << "anonymous storage on Windows is a pagefile backed section of at most 2 GiB (max_anonymous_pf_mapping_size)";
#endif
    psi::vm::vm_vector<std::uint64_t, std::uint32_t> vec;
    vec.map_memory();
    auto const count{ static_cast<std::uint32_t>( ( std::uint64_t{ 1 } << 32 ) / sizeof( std::uint64_t ) + 1 ) }; // 4 GiB + 8 bytes
    try { vec.grow_to( count, default_init ); }
    catch ( std::bad_alloc const & ) { GTEST_SKIP() << "no room for 4 GiB here"; }
    ASSERT_EQ( vec.size(), count );
    EXPECT_GE( vec.capacity(), count );
    vec.front() = 1;
    vec.back () = 2;
    EXPECT_EQ( vec.front(), 1U );
    EXPECT_EQ( vec.back (), 2U );
}

TEST( vm_vector, file_backed )
{
    auto const test_vec{ "test.vec" };
    {
        psi::vm::vm_vector<double, std::uint16_t> vec;
        vec.map_file( test_vec, flags::named_object_construction_policy::create_new_or_truncate_existing );
        EXPECT_EQ( vec.size(), 0 );
        vec.append_range({ 3.14, 0.14, 0.04 });
        EXPECT_EQ( vec.size(), 3 );
        EXPECT_EQ( vec[ 0 ], 3.14 );
        EXPECT_EQ( vec[ 1 ], 0.14 );
        EXPECT_EQ( vec[ 2 ], 0.04 );
    }
    {
        psi::vm::vm_vector<double, std::uint16_t> vec;
        vec.map_file( test_vec, flags::named_object_construction_policy::open_existing );
        EXPECT_EQ( vec.size(), 3 );
        EXPECT_EQ( vec[ 0 ], 3.14 );
        EXPECT_EQ( vec[ 1 ], 0.14 );
        EXPECT_EQ( vec[ 2 ], 0.04 );
    }
}

// A whole-container flush has to keep working after the storage has grown past
// its initially mapped view: growth expands in place where it can, which on
// Win32 maps the extra pages over the trailing placeholder - i.e. as a second,
// adjacent view. The span stays contiguous to read and write through, but
// FlushViewOfFile() only accepts a range lying within a single view and fails
// with ERROR_INVALID_ADDRESS for anything crossing the boundary.
TEST( vm_vector, flush_after_in_place_growth )
{
    auto const test_vec{ "test_flush.vec" };
    psi::vm::vm_vector<std::uint32_t, std::uint32_t> vec;
    vec.map_file( test_vec, flags::named_object_construction_policy::create_new_or_truncate_existing );
    // Grow in small steps, well past any initial view size, flushing the whole
    // container every time.
    for ( unsigned i{ 0 }; i < 512; ++i )
    {
        vec.grow_by( 1024, default_init );
        auto result{ vec.flush_blocking()() };
        EXPECT_TRUE( result ) << "whole-container flush failed at growth step " << i;
    }
}

// flush_async() on a file-backed container only starts writing the dirty
// pages (on Linux through sync_file_range): the contents stay intact, here
// and after a reopen. (That the write actually starts early is not asserted:
// the page cache counters are too noisy for a stable check.)
TEST( vm_vector, flush_async_keeps_contents )
{
    auto const test_vec{ "test_flush_async.vec" };
    {
        psi::vm::vm_vector<std::uint32_t, std::uint32_t> vec;
        vec.map_file( test_vec, flags::named_object_construction_policy::create_new_or_truncate_existing );
        vec.grow_by( 4 * 1024 * 1024, default_init );
        for ( std::uint32_t i{ 0 }; i < vec.size(); ++i ) { vec[ i ] = i * 7; }
        vec.flush_async();
        for ( std::uint32_t i{ 0 }; i < vec.size(); ++i ) { ASSERT_EQ( vec[ i ], i * 7 ); }
    }
    {
        psi::vm::vm_vector<std::uint32_t, std::uint32_t> vec;
        vec.map_file( test_vec, flags::named_object_construction_policy::open_existing );
        ASSERT_EQ( vec.size(), 4u * 1024 * 1024 );
        for ( std::uint32_t i{ 0 }; i < vec.size(); ++i ) { ASSERT_EQ( vec[ i ], i * 7 ); }
    }
}

// A file-backed container keeps its on-disk EOF page aligned, on both the
// growth and the shrink path, so that an extending resize never has to flush
// and wait for a dirty tail block (see file_length_for in vm_vector.cpp). The
// slack this leaves is invisible: the logical size lives in the header, so the
// contents have to read back exactly - including after a close/reopen cycle,
// where the file is deliberately longer than the data it holds.
TEST( vm_vector, file_length_stays_page_aligned_across_growth_and_shrink )
{
    auto  const test_vec{ "test_align.vec" };
    auto  const file_length{ [ & ]{ return static_cast<std::size_t>( std::filesystem::file_size( test_vec ) ); } };
    std::error_code ec;
    std::filesystem::remove( test_vec, ec );

    std::uint32_t constexpr grown_count { 40'000 };
    std::uint32_t constexpr shrunk_count{  1'000 };

    std::size_t grown_length{ 0 };
    {
        psi::vm::vm_vector<std::uint32_t, std::uint32_t> vec;
        vec.map_file( test_vec, flags::named_object_construction_policy::create_new_or_truncate_existing );

        // Drive many separate capacity expansions rather than one big reserve.
        for ( std::uint32_t i{ 0 }; i < grown_count; ++i )
            vec.emplace_back( i );

        grown_length = file_length();
        EXPECT_EQ( grown_length % commit_granularity, 0U ) << "grown file length is not page aligned";
        for ( std::uint32_t i{ 0 }; i < grown_count; ++i )
            ASSERT_EQ( vec[ i ], i ) << "contents corrupted by growth at " << i;

        vec.resize( shrunk_count );
        vec.shrink_to_fit();

        auto const shrunk_length{ file_length() };
        EXPECT_EQ( shrunk_length % commit_granularity, 0U ) << "shrunk file length is not page aligned";
        EXPECT_LE( shrunk_length, grown_length ) << "a shrink must never grow the file";
        for ( std::uint32_t i{ 0 }; i < shrunk_count; ++i )
            ASSERT_EQ( vec[ i ], i ) << "contents corrupted by shrink at " << i;
    }

    // The file outlives the mapping longer than its logical content: reopening
    // must report the stored size, not the (larger, aligned) file length.
    {
        psi::vm::vm_vector<std::uint32_t, std::uint32_t> vec;
        vec.map_file( test_vec, flags::named_object_construction_policy::open_existing );
        ASSERT_EQ( vec.size(), shrunk_count );
        for ( std::uint32_t i{ 0 }; i < shrunk_count; ++i )
            ASSERT_EQ( vec[ i ], i ) << "contents corrupted across reopen at " << i;
    }

    std::filesystem::remove( test_vec, ec );
}


#ifdef _WIN32
// Windows does not let a file get shorter while any process maps a view of it,
// and a view outlives the handles it was made through. A shrink then keeps the
// file length, the storage stays usable, and a shrink after the view is gone
// makes the file shorter.
TEST( vm_vector, a_shrink_keeps_the_file_length_while_another_view_maps_the_file )
{
    auto const test_vec{ "test_other_view.vec" };
    auto const file_length{ [ & ]{ return static_cast<std::size_t>( std::filesystem::file_size( test_vec ) ); } };
    std::error_code ec;
    std::filesystem::remove( test_vec, ec );
    {
        psi::vm::vm_vector<std::uint32_t, std::uint32_t> vec;
        vec.map_file( test_vec, flags::named_object_construction_policy::create_new_or_truncate_existing );
        for ( std::uint32_t i{ 0 }; i < 40'000; ++i )
            vec.emplace_back( i );
        auto const grown_length{ file_length() };

        void const * other_view;
        {
            auto const file   { ::CreateFileA( test_vec, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING, 0, nullptr ) };
            ASSERT_NE( file, INVALID_HANDLE_VALUE ) << ::GetLastError();
            auto const section{ ::CreateFileMappingA( file, nullptr, PAGE_READONLY, 0, 0, nullptr ) };
            ASSERT_NE( section, nullptr ) << ::GetLastError();
            other_view = ::MapViewOfFile( section, FILE_MAP_READ, 0, 0, 0 );
            ::CloseHandle( section );
            ::CloseHandle( file    );
        }
        ASSERT_NE( other_view, nullptr );

        vec.resize( 1'000 );
        vec.shrink_to_fit();
        EXPECT_EQ( file_length(), grown_length );
        for ( std::uint32_t i{ 0 }; i < 1'000; ++i )
            ASSERT_EQ( vec[ i ], i );
        for ( std::uint32_t i{ 1'000 }; i < 2'000; ++i )
            vec.emplace_back( i );

        ::UnmapViewOfFile( other_view );
        vec.shrink_to_fit();
        EXPECT_LT( file_length(), grown_length );
        for ( std::uint32_t i{ 0 }; i < 2'000; ++i )
            ASSERT_EQ( vec[ i ], i );
    }
    std::filesystem::remove( test_vec, ec );
}
#endif


// A container whose file was made sparse takes disk space only for what is
// written: a large extension stays a hole, on Windows too, where a plain one
// reserves the whole range. The contents read back unchanged across a reopen,
// the never-written range as zeros.
TEST( vm_vector, sparse_file_allocates_only_what_is_written )
{
    auto const test_vec{ "test_sparse.vec" };
    std::error_code ec;
    std::filesystem::remove( test_vec, ec );

    using element = std::uint64_t;
    std::uint32_t constexpr count{ ( 1U << 30 ) / sizeof( element ) }; // 1 GiB of elements
    {
        psi::vm::vm_vector<element, std::uint32_t> vec;
        vec.map_file( test_vec, flags::named_object_construction_policy::create_new_or_truncate_existing );
        ASSERT_TRUE( vec.make_sparse() );
        vec.grow_to( count, default_init );
        vec.front() = 1;
        vec.back () = 2;
        EXPECT_TRUE( vec.flush_blocking()() );

        EXPECT_GE( std::filesystem::file_size( test_vec ), count * sizeof( element ) );
#   ifdef _WIN32
        DWORD high{};
        DWORD const low{ ::GetCompressedFileSizeA( test_vec, &high ) };
        std::uint64_t const allocated{ ( std::uint64_t{ high } << 32 ) | low };
        EXPECT_LT( allocated, 16U << 20 ) << "the unwritten range was allocated";
#   endif
    }
    {
        psi::vm::vm_vector<element, std::uint32_t> vec;
        vec.map_file( test_vec, flags::named_object_construction_policy::open_existing );
        ASSERT_EQ( vec.size(), count );
        EXPECT_EQ( vec.front(), 1U );
        EXPECT_EQ( vec[ count / 2 ], 0U );
        EXPECT_EQ( vec.back (), 2U );
    }
    std::filesystem::remove( test_vec, ec );
}

namespace
{
    // Disk space the file occupies (what a punched hole gives back).
    std::uint64_t allocated_size( char const * const path )
    {
#   ifdef _WIN32
        DWORD high{};
        DWORD const low{ ::GetCompressedFileSizeA( path, &high ) };
        return ( std::uint64_t{ high } << 32 ) | low;
#   else
        struct stat info{};
        EXPECT_EQ( ::stat( path, &info ), 0 );
        return static_cast<std::uint64_t>( info.st_blocks ) * 512;
#   endif
    }

    using byte_vector = psi::vm::vm_vector<std::uint8_t, std::uint32_t>;
    std::uint32_t constexpr punch_file_size{ 48U << 20 };
    std::uint8_t  constexpr pattern( std::uint32_t const i ) noexcept { return static_cast<std::uint8_t>( i % 251 + 1 ); } // never zero

    // Fills a new file-backed container with the (non-zero) pattern, flushed.
    void fill( byte_vector & vec, char const * const path )
    {
        std::error_code ec;
        std::filesystem::remove( path, ec );
        EXPECT_TRUE( vec.map_file( path, flags::named_object_construction_policy::create_new_or_truncate_existing )() );
        vec.make_sparse(); // required on Windows for the punch to deallocate; no-op elsewhere
        vec.grow_to( punch_file_size, default_init );
        for ( std::uint32_t i{ 0 }; i < punch_file_size; ++i )
            vec[ i ] = pattern( i );
        EXPECT_TRUE( vec.flush_blocking()() );
    }

    // The file offset of the first element (the container keeps a header in front of the data).
    std::uint64_t data_offset( byte_vector const & vec, char const * const path )
    {
        return std::filesystem::file_size( path ) - vec.fs_capacity();
    }

    void expect_punched( byte_vector const & vec, std::uint32_t const begin, std::uint32_t const end )
    {
        ASSERT_EQ( vec.size(), punch_file_size );
        std::uint32_t wrong{ 0 };
        for ( std::uint32_t i{ 0 }; i < punch_file_size; ++i )
            wrong += ( vec[ i ] != ( ( i >= begin && i < end ) ? std::uint8_t{ 0 } : pattern( i ) ) );
        EXPECT_EQ( wrong, 0U ) << "bytes that are not zero inside the range or changed outside it";
    }
} // anonymous namespace

// Punching a hole in the backing file of a mapped container: the range reads
// back as zeros through the mapping (and after a reopen), the rest is intact,
// the file size is unchanged and the range stops occupying disk space.
TEST( vm_vector, punch_hole_deallocates_a_page_aligned_range )
{
    auto const test_vec{ "test_punch.vec" };
    std::uint32_t begin{}, end{}; // element indices of the range, chosen to be file offsets 16 MiB .. 32 MiB
    {
        byte_vector vec;
        fill( vec, test_vec );
        auto const offset{ data_offset( vec, test_vec ) };
        begin = static_cast<std::uint32_t>( ( 16U << 20 ) - offset );
        end   = static_cast<std::uint32_t>( ( 32U << 20 ) - offset );
        auto const file_size{ std::filesystem::file_size( test_vec ) };
        auto const before{ allocated_size( test_vec ) };
        ASSERT_GE( before, punch_file_size );
        if ( !vec.punch_hole( offset + begin, end - begin ) )
            GTEST_SKIP() << "the file system does not support punching holes";
        expect_punched( vec, begin, end );
        EXPECT_TRUE( vec.flush_blocking()() );
        EXPECT_EQ( std::filesystem::file_size( test_vec ), file_size );
        auto const after{ allocated_size( test_vec ) };
        std::uint64_t constexpr slack{ 128U << 10 };
        EXPECT_LT( after, before - ( end - begin ) + slack ) << "the range was not deallocated";
        EXPECT_GT( after, before - ( end - begin ) - slack ) << "more than the range was deallocated";
    }
    {
        byte_vector vec;
        ASSERT_TRUE( vec.map_file( test_vec, flags::named_object_construction_policy::open_existing )() );
        expect_punched( vec, begin, end );
    }
    std::error_code ec;
    std::filesystem::remove( test_vec, ec );
}

// The edges of a range that is not block aligned are zeroed, the content
// right outside them is untouched; whole blocks inside are deallocated.
TEST( vm_vector, punch_hole_zeroes_the_unaligned_edges )
{
    auto const test_vec{ "test_punch_unaligned.vec" };
    std::uint32_t begin{}, end{}; // file offsets 16 MiB + 100 .. 32 MiB + 57
    {
        byte_vector vec;
        fill( vec, test_vec );
        auto const offset{ data_offset( vec, test_vec ) };
        begin = static_cast<std::uint32_t>( ( 16U << 20 ) + 100 - offset );
        end   = static_cast<std::uint32_t>( ( 32U << 20 ) +  57 - offset );
        auto const file_size{ std::filesystem::file_size( test_vec ) };
        auto const before{ allocated_size( test_vec ) };
        if ( !vec.punch_hole( offset + begin, end - begin ) )
            GTEST_SKIP() << "the file system does not support punching holes";
        expect_punched( vec, begin, end );
        EXPECT_TRUE( vec.flush_blocking()() );
        EXPECT_EQ( std::filesystem::file_size( test_vec ), file_size );
        EXPECT_LT( allocated_size( test_vec ), before - ( 15U << 20 ) ) << "the whole blocks inside the range were not deallocated";
    }
    {
        byte_vector vec;
        ASSERT_TRUE( vec.map_file( test_vec, flags::named_object_construction_policy::open_existing )() );
        expect_punched( vec, begin, end );
    }
    std::error_code ec;
    std::filesystem::remove( test_vec, ec );
}

// Memory-backed storage has no file to punch.
TEST( vm_vector, punch_hole_is_unsupported_for_memory_backed_storage )
{
    byte_vector vec;
    vec.map_memory();
    vec.grow_by( 1U << 20, default_init );
    EXPECT_FALSE( vec.punch_hole( 0, 4096 ) );
}

// The persisted length denotes the last COMMITTED extent, not an in-flight
// cursor: growth alone must not move it - only a header-covering flush (or an
// orderly detach) publishes it.
TEST( vm_vector, committed_size_is_not_moved_by_growth )
{
    auto const test_vec{ "committed_size.vec" };
    std::filesystem::remove( test_vec );
    psi::vm::vm_vector<double, std::uint16_t> vec;
    vec.map_file( test_vec, flags::named_object_construction_policy::create_new_or_truncate_existing );
    EXPECT_EQ( vec.size(), 0 );
    EXPECT_EQ( vec.committed_size(), 0 );

    vec.append_range({ 3.14, 0.14, 0.04 });
    // live length moved, committed one did not
    EXPECT_EQ( vec.size(), 3 );
    EXPECT_EQ( vec.committed_size(), 0 );

    (void)vec.flush_blocking()();
    // after a header-covering flush the two agree
    EXPECT_EQ( vec.size(), 3 );
    EXPECT_EQ( vec.committed_size(), 3 );

    // ...and further growth again only moves the live one
    vec.append_range({ 1.0, 2.0 });
    EXPECT_EQ( vec.size(), 5 );
    EXPECT_EQ( vec.committed_size(), 3 );
}

// The point of the change: a length that was never published is not visible to
// a reopen - the header only ever holds a length some commit point published,
// never an in-flight cursor. This is a statement about PUBLISHING, not about
// fsync: the test asserts what the mapping's header describes, and makes no
// claim that any particular value was forced to the device. A process dying
// without publishing is simulated faithfully by leaking the container so that
// no destructor (and therefore no write-through) ever runs.
TEST( vm_vector, unpublished_growth_is_not_visible_to_a_reopen )
{
    auto const test_vec{ "committed_size_crash.vec" };
    std::filesystem::remove( test_vec );
    {
        auto * const leaked{ new psi::vm::vm_vector<double, std::uint16_t>{} }; // deliberately never deleted
        leaked->map_file( test_vec, flags::named_object_construction_policy::create_new_or_truncate_existing );
        leaked->append_range({ 3.14, 0.14, 0.04 });
        (void)leaked->flush_blocking()(); // publishes (and flushes) length 3
        leaked->append_range({ 1.0, 2.0 });                      // unpublished growth: live 5
        EXPECT_EQ( leaked->size(), 5 );
        EXPECT_EQ( leaked->committed_size(), 3 );
        // no destruction, no close, no further flush: nothing publishes the 5
    }
    {
        psi::vm::vm_vector<double, std::uint16_t> reopened;
        reopened.map_file( test_vec, flags::named_object_construction_policy::open_existing );
        EXPECT_EQ( reopened.size(), 3 ); // the published extent, NOT the in-flight 5
        EXPECT_EQ( reopened.committed_size(), 3 );
        EXPECT_EQ( reopened[ 0 ], 3.14 );
        EXPECT_EQ( reopened[ 2 ], 0.04 );
    }
}


// A failed open must not WRITE to the file it just rejected. Detaching after
// the header was declared corrupt used to run through close(), which
// publishes the live length - quietly repairing the very field that made the
// header invalid, so a second open (or an external consistency checker) saw a
// plausible file and the corruption vanished.
TEST( vm_vector, rejected_open_does_not_rewrite_the_corrupt_header )
{
    auto const test_vec{ "corrupt_header.vec" };
    std::filesystem::remove( test_vec );
    {
        psi::vm::vm_vector<double, std::uint16_t> vec;
        vec.map_file( test_vec, flags::named_object_construction_policy::create_new_or_truncate_existing );
        vec.append_range({ 3.14, 0.14, 0.04 });
    } // published on destruction

    // Corrupt the persisted length into something the file could not possibly
    // hold - exactly what the open-time validation rejects. data_size follows
    // two std::uint32_t fields at the start of sizes_hdr.
    auto constexpr dataSizeOffset{ 2 * sizeof( std::uint32_t ) };
    {
        std::fstream f{ test_vec, std::ios::binary | std::ios::in | std::ios::out };
        ASSERT_TRUE( f.is_open() );
        f.seekp( static_cast<std::streamoff>( dataSizeOffset ) );
        std::uint64_t const bogus{ 0xFFFF'FFFF'0000u };
        f.write( reinterpret_cast<char const *>( &bogus ), sizeof( bogus ) );
    }

    auto const readDataSize{ [ & ]() {
        std::ifstream in{ test_vec, std::ios::binary };
        in.seekg( static_cast<std::streamoff>( dataSizeOffset ) );
        std::uint64_t v{};
        in.read( reinterpret_cast<char *>( &v ), sizeof( v ) );
        return v;
    } };
    auto const before{ readDataSize() };
    {
        psi::vm::vm_vector<double, std::uint16_t> vec;
        // The open is EXPECTED to fail - that is the scenario. What matters is
        // what it leaves behind.
        try { vec.map_file( test_vec, flags::named_object_construction_policy::open_existing ); }
        catch ( ... ) {}
    }
    // The rejected header must still be rejected next time - the failed open
    // must not have written a plausible length over the corrupt one.
    EXPECT_EQ( readDataSize(), before ) << "a rejected open repaired the corrupt length it rejected";
}

namespace
{
    // data_size follows two std::uint32_t fields at the start of sizes_hdr
    auto constexpr data_size_offset{ 2 * sizeof( std::uint32_t ) };

    std::uint64_t read_data_size( char const * const file )
    {
        std::ifstream in{ file, std::ios::binary };
        in.seekg( static_cast<std::streamoff>( data_size_offset ) );
        std::uint64_t v{};
        in.read( reinterpret_cast<char *>( &v ), sizeof( v ) );
        return v;
    }

    void write_data_size( char const * const file, std::uint64_t const data_size )
    {
        std::fstream f{ file, std::ios::binary | std::ios::in | std::ios::out };
        f.seekp( static_cast<std::streamoff>( data_size_offset ) );
        f.write( reinterpret_cast<char const *>( &data_size ), sizeof( data_size ) );
    }

    using test_vector = psi::vm::vm_vector<double, std::uint32_t>;

    // A file holding the elements 0, 1, 2, ... `held` of them, whose header
    // records `recorded` elements: what a crash can leave behind when the
    // header page reaches storage while the file size change it relies on
    // does not. Returns the data offset.
    std::uint64_t make_recorded_past_file_end( char const * const file, std::uint32_t const held, std::uint32_t const recorded )
    {
        std::filesystem::remove( file );
        std::uint64_t data_offset;
        {
            test_vector vec;
            vec.map_file( file, flags::named_object_construction_policy::create_new_or_truncate_existing );
            for ( std::uint32_t i{ 0 }; i < held; ++i )
                vec.emplace_back( i );
            data_offset = vec.storage_size() - vec.fs_capacity();
        } // published on destruction
        std::filesystem::resize_file( file, data_offset + held * sizeof( double ) );
        write_data_size( file, recorded * sizeof( double ) );
        return data_offset;
    }
} // anonymous namespace

TEST( vm_vector, recorded_length_past_the_file_end_is_refused )
{
    auto const test_vec{ "recorded_past_file_end.vec" };
    make_recorded_past_file_end( test_vec, 1000, 5000 );
    {
        test_vector vec;
        EXPECT_ANY_THROW( vec.map_file( test_vec, flags::named_object_construction_policy::open_existing ) );
    }
    EXPECT_EQ( read_data_size( test_vec ), 5000 * sizeof( double ) );
}

// A relaxed open takes what the file holds, and that length is published like
// any other: by a flush and by a close.
TEST( vm_vector, relaxed_open_takes_what_the_file_holds )
{
    auto const test_vec{ "relaxed_open.vec" };
    make_recorded_past_file_end( test_vec, 1000, 5000 );
    {
        test_vector vec;
        vec.map_file( test_vec, flags::named_object_construction_policy::open_existing, {}, size_check::relaxed );
        EXPECT_EQ( vec.size(), 1000 );
        for ( std::uint32_t i{ 0 }; i < 1000; ++i )
            ASSERT_EQ( vec[ i ], i );
        vec.flush_blocking();
        EXPECT_EQ( vec.committed_size(), 1000 );
        EXPECT_EQ( read_data_size( test_vec ), 1000 * sizeof( double ) );
    }
    EXPECT_EQ( read_data_size( test_vec ), 1000 * sizeof( double ) );
}

TEST( vm_vector, relaxed_open_publishes_the_clamped_length_on_close )
{
    auto const test_vec{ "relaxed_open_close.vec" };
    make_recorded_past_file_end( test_vec, 1000, 5000 );
    {
        test_vector vec;
        vec.map_file( test_vec, flags::named_object_construction_policy::open_existing, {}, size_check::relaxed );
    }
    EXPECT_EQ( read_data_size( test_vec ), 1000 * sizeof( double ) );
    test_vector vec;
    vec.map_file( test_vec, flags::named_object_construction_policy::open_existing );
    EXPECT_EQ( vec.size(), 1000 );
}

TEST( vm_vector, set_length_shrinks )
{
    auto const test_vec{ "set_length_shrinks.vec" };
    make_recorded_past_file_end( test_vec, 1000, 5000 );
    {
        test_vector vec;
        vec.map_file( test_vec, flags::named_object_construction_policy::open_existing, {}, size_check::relaxed );
        ASSERT_TRUE( vec.set_committed_size( 800 ) );
        EXPECT_EQ( vec.size(), 800 );
        EXPECT_EQ( vec.committed_size(), 800 );
        for ( std::uint32_t i{ 0 }; i < 800; ++i )
            ASSERT_EQ( vec[ i ], i );
        vec.emplace_back( 800 );
    }
    test_vector vec;
    vec.map_file( test_vec, flags::named_object_construction_policy::open_existing );
    EXPECT_EQ( vec.size(), 801 );
}

// Growing exposes the file's bytes as they are, after any open.
TEST( vm_vector, set_length_grows_up_to_what_the_file_holds )
{
    auto const test_vec{ "set_length_grows.vec" };
    make_recorded_past_file_end( test_vec, 1000, 500 );
    {
        test_vector vec;
        vec.map_file( test_vec, flags::named_object_construction_policy::open_existing );
        ASSERT_EQ( vec.size(), 500 );
        ASSERT_TRUE( vec.set_committed_size( 1000 ) );
        EXPECT_EQ( vec.size(), 1000 );
        for ( std::uint32_t i{ 0 }; i < 1000; ++i )
            ASSERT_EQ( vec[ i ], i );
    }
    EXPECT_EQ( read_data_size( test_vec ), 1000 * sizeof( double ) );
}

TEST( vm_vector, set_length_past_what_the_file_holds_changes_nothing )
{
    auto const test_vec{ "set_length_past_file_end.vec" };
    make_recorded_past_file_end( test_vec, 1000, 5000 );
    {
        test_vector vec;
        vec.map_file( test_vec, flags::named_object_construction_policy::open_existing, {}, size_check::relaxed );
        auto const result{ vec.set_committed_size( 1001 ) };
        ASSERT_FALSE( result );
        EXPECT_TRUE( result.error().value == error::invalid_data );
        EXPECT_TRUE( vec.has_attached_storage() );
        EXPECT_EQ( vec.size(), 1000 );
    }
    EXPECT_EQ( read_data_size( test_vec ), 1000 * sizeof( double ) );
}

// The length counts from the data offset, not from the start of the file: a
// length that the file holds only together with its header is past its end.
TEST( vm_vector, length_past_the_file_end_by_less_than_the_header_is_refused )
{
    auto const test_vec{ "past_file_end_by_header.vec" };
    auto const data_offset{ make_recorded_past_file_end( test_vec, 1000, 1001 ) };
    ASSERT_GE( data_offset, sizeof( double ) );
    test_vector vec;
    EXPECT_ANY_THROW( vec.map_file( test_vec, flags::named_object_construction_policy::open_existing ) );
    vec.map_file( test_vec, flags::named_object_construction_policy::open_existing, {}, size_check::relaxed );
    EXPECT_EQ( vec.size(), 1000 );
    EXPECT_FALSE( vec.set_committed_size( 1001 ) );
}

// The caller's record of the length can live in the file's own client header.
TEST( vm_vector, the_length_is_read_from_the_client_header )
{
    auto const test_vec{ "length_in_client_header.vec" };
    std::filesystem::remove( test_vec );
    using header = std::uint32_t;
    {
        test_vector vec;
        vec.map_file( test_vec, flags::named_object_construction_policy::create_new, header_info{ std::in_place_type<header> } );
        for ( std::uint32_t i{ 0 }; i < 10; ++i )
            vec.emplace_back( i );
        *header_data<header>( vec.user_header_data() ).first = 7;
    }
    test_vector vec;
    vec.map_file( test_vec, flags::named_object_construction_policy::open_existing, header_info{ std::in_place_type<header> }, size_check::relaxed );
    ASSERT_TRUE( vec.set_committed_size( *header_data<header>( vec.user_header_data() ).first ) );
    EXPECT_EQ( vec.size(), 7 );
}

#if defined( __linux__ ) && !defined( __ANDROID__ )
namespace
{
    // The span of one PMD (huge page) mapping: 2 MiB with 4 KiB pages.
    std::size_t constexpr pmd_span{ std::size_t{ page_size } * ( page_size / sizeof( std::uint64_t ) ) };

    template <typename Vector>
    std::uintptr_t view_begin( Vector const & vec ) noexcept
    {
        static_assert( sizeof( typename Vector::value_type ) == 1 );
        return reinterpret_cast<std::uintptr_t>( vec.data() + vec.capacity() ) - vec.mapped_size();
    }
} // anonymous namespace

// The kernel maps a huge (or any large) folio of a file - memfd/shmem or page
// cache - only where the view's address and the file offset agree modulo the
// folio size. A pool is mapped small and grown in place, so its view would
// keep its starting address: the growth that first makes it span a PMD moves
// it to an address PMD congruent to offset 0 (once), and later growth keeps
// that, or the pool would never get huge pages whatever the THP settings.
TEST( vm_vector, memfd_and_file_views_are_pmd_aligned_once_they_span_a_pmd )
{
    auto const check{ []( auto & vec ) {
        vec.grow_by( 3 * pmd_span, value_init );
        EXPECT_EQ( view_begin( vec ) % pmd_span, 0U ) << "the growth into a PMD did not move the view to its phase";
        vec.grow_by( 5 * pmd_span, value_init );
        EXPECT_EQ( view_begin( vec ) % pmd_span, 0U ) << "growth lost the view's phase";
    } };
    {
        psi::vm::vm_vector<std::uint8_t, std::size_t> vec;
        vec.map_cow_memory();
        ASSERT_TRUE ( static_cast<bool>( vec.underlying_file() ) ) << "map_cow_memory fell back to anonymous memory";
        ASSERT_FALSE( vec.file_backed() );
        check( vec );
    }
    auto const test_vec{ "test_pmd_phase.vec" };
    {
        psi::vm::vm_vector<std::uint8_t, std::size_t> vec;
        vec.map_file( test_vec, flags::named_object_construction_policy::create_new_or_truncate_existing );
        ASSERT_TRUE( vec.file_backed() );
        check( vec );
    }
    std::error_code ec;
    std::filesystem::remove( test_vec, ec );
}

// The kernel faults a huge page in only where a whole aligned PMD span lies
// inside the mapping, and the small pages a view ending mid-span gets there
// stay small when a later growth covers the rest of that span. So a memory
// backed view (anonymous or memfd) that reaches a PMD span grows to end on a
// PMD boundary - checked here across one-element-at-a-time growth, the way a
// b+tree node pool built by random insertion grows.
TEST( vm_vector, memory_backed_growth_past_a_pmd_ends_on_a_pmd_boundary )
{
    auto const check{ []( auto & vec ) {
        std::size_t expansions{ 0 };
        auto        capacity  { vec.capacity() };
        while ( vec.mapped_size() < 5 * pmd_span )
        {
            vec.emplace_back( static_cast<std::uint8_t>( vec.size() ) );
            if ( vec.capacity() == capacity )
                continue;
            capacity = vec.capacity();
            ++expansions;
            if ( vec.mapped_size() >= pmd_span )
                ASSERT_EQ( ( view_begin( vec ) + vec.mapped_size() ) % pmd_span, 0U ) << "mapped size " << vec.mapped_size();
        }
        EXPECT_GT( expansions, 3U );
        for ( std::size_t i{ 0 }; i < vec.size(); ++i )
            ASSERT_EQ( vec[ i ], static_cast<std::uint8_t>( i ) ) << "contents corrupted by growth at " << i;
    } };
    {
        psi::vm::vm_vector<std::uint8_t, std::size_t> vec;
        vec.map_memory();
        check( vec );
    }
    {
        psi::vm::vm_vector<std::uint8_t, std::size_t> vec;
        vec.map_cow_memory();
        check( vec );
    }
    {
        // A copy-on-write clone grows privately, in place or moved whole,
        // keeping its phase - never moved into its file's phase.
        psi::vm::vm_vector<std::uint8_t, std::size_t> source;
        source.map_cow_memory();
        auto clone{ source };
        check( clone );
    }
}
#endif // server Linux

// Many ranges released in one call (single pages apart - more of them than
// one process_madvise() takes - and runs): exactly those pages leave
// residency, the rest keep their contents, and the released ones are usable
// again.  Where the OS takes the ranges at once (Linux 6.13 on, Windows) that
// is the path tried first, so the same is checked with it switched off: the
// path an OS without it takes.
namespace
{
    void release_many_ranges()
    {
        vm_vector<std::uint8_t, std::uint32_t> vec;
        vec.map_memory();
        std::size_t const pages{ 4096 };
        vec.grow_by( static_cast<std::uint32_t>( ( pages + 1 ) * page_size ), default_init );
        auto * const first_page{ reinterpret_cast<std::byte *>( align_up( reinterpret_cast<std::uintptr_t>( vec.data() ), std::uintptr_t{ page_size } ) ) };
        std::memset( first_page, 0x5A, pages * page_size );

        std::vector<mem_mapping::page_range> ranges;
        std::vector<bool> released( pages );
        for ( std::size_t p{ 0 }; p < 3 * pages / 4; p += 2 ) { ranges.push_back( { first_page + p * page_size, page_size } ); released[ p ] = true; } // scattered single pages
        for ( std::size_t p{ 3 * pages / 4 }; p + 16 <= pages; p += 32 ) { ranges.push_back( { first_page + p * page_size, 16 * page_size } ); for ( auto q{ p }; q < p + 16; ++q ) released[ q ] = true; } // runs
        auto const released_pages{ static_cast<std::size_t>( std::ranges::count( released, true ) ) };

        auto const bytes{ std::span<std::byte const>{ first_page, pages * page_size } };
        auto const resident_before{ resident_pages( bytes ) };
        ASSERT_TRUE( vec.release_pages( ranges, false ) );
        auto const resident_after{ resident_pages( bytes ) };
        std::println( "release_pages(): {} ranges, {} pages, {}", ranges.size(), released_pages, mem_mapping::release_takes_ranges_at_once() ? "fewer calls than ranges" : "a call per range" );
        if ( resident_before && resident_after ) {
            EXPECT_EQ( *resident_before, pages );
            EXPECT_EQ( *resident_after, pages - released_pages );
        }
        for ( std::size_t p{ 0 }; p < pages; ++p )
            if ( !released[ p ] )
                ASSERT_EQ( first_page[ p * page_size + 7 ], std::byte{ 0x5A } ) << "page " << p << " was not released";
        for ( std::size_t p{ 0 }; p < pages; ++p ) {
            first_page[ p * page_size ] = std::byte( p );
            ASSERT_EQ( first_page[ p * page_size ], std::byte( p ) );
        }
        EXPECT_FALSE( vec.release_pages( std::span<mem_mapping::page_range const>{}, false ) ) << "nothing to release";
    }
} // anonymous namespace

TEST( vm_vector, release_pages_takes_many_ranges )
{
    release_many_ranges();
    ASSERT_FALSE( testing::Test::HasFatalFailure() );
    mem_mapping::allow_release_ranges_at_once( false );
    EXPECT_FALSE( mem_mapping::release_takes_ranges_at_once() );
    release_many_ranges();
    mem_mapping::allow_release_ranges_at_once( true );
}

#ifndef _WIN32
// A shrunk view gives back every whole page past its new end, also when
// neither size is a whole number of pages.
TEST( vm_vector, shrink_unmaps_every_page_past_the_new_end )
{
    auto const is_mapped{ []( std::byte * const page ) { return ::msync( page, page_size, MS_ASYNC ) == 0; } };

    struct view_sizes { std::size_t before, after; };
    for
    (
        auto const [ before, after ] : std::initializer_list<view_sizes>
        {
            { 2 * page_size + 100, page_size + 200     }, // the old tail is shorter than the new one
            { 9 * page_size + 1  , 2 * page_size + 2   },
            { 2 * page_size + 100, page_size           }, // new end on a page boundary
            { 2 * page_size + 100, 2 * page_size + 50  }, // same last page
        }
    )
    {
        psi::vm::vm_vector<std::byte> vec;
        vec.map_memory( 1 );
        auto const header_size{ vec.mapped_size() - vec.capacity() };
        vec.grow_to( before - header_size, default_init );
        ASSERT_EQ( vec.mapped_size(), before );

        vec.shrink_to( after - header_size );
        vec.shrink_to_fit();
        ASSERT_EQ( vec.mapped_size(), after );

        auto * const base{ vec.data() - header_size };
        for ( auto page{ align_up( after, std::size_t{ page_size } ) }; page < before; page += page_size )
            EXPECT_FALSE( is_mapped( base + page ) ) << "view of " << before << " shrunk to " << after << ": page " << page / page_size;
        EXPECT_TRUE( is_mapped( base + align_down( after - 1, std::size_t{ page_size } ) ) );
    }
}
#endif

namespace
{
    // Fill with ones, shrink, grow again with value_init: the elements that
    // come back have to be zero.
    template <typename Vector>
    void expect_zeros_after_regrowth( Vector & vec, std::size_t const large, std::size_t const small, bool const release_memory )
    {
        vec.grow_to( large, value_init );
        std::ranges::fill( vec, std::uint8_t{ 0xFF } );
        vec.shrink_to( small );
        if ( release_memory )
            vec.shrink_to_fit();
        vec.grow_to( large, value_init );
        EXPECT_EQ( std::ranges::count( vec, std::uint8_t{ 0xFF } ), static_cast<std::ptrdiff_t>( small ) )
            << large << " -> " << small << ( release_memory ? " (memory released)" : "" );
    }
} // anonymous namespace

TEST( vm_vector, value_init_growth_after_a_shrink_gives_zeros )
{
    for ( auto const release_memory : { false, true } )
    {
        { // within one page: only the size changes
            psi::vm::vm_vector<std::uint8_t> vec;
            vec.map_memory();
            expect_zeros_after_regrowth( vec, 100, 10, release_memory );
        }
        { // across pages: the last kept page keeps its tail
            psi::vm::vm_vector<std::uint8_t> vec;
            vec.map_memory();
            expect_zeros_after_regrowth( vec, 5 * page_size + 100, page_size + 10, release_memory );
        }
        {
            auto const test_vec{ "regrow.vec" };
            std::filesystem::remove( test_vec );
            psi::vm::vm_vector<std::uint8_t> vec;
            vec.map_file( test_vec, flags::named_object_construction_policy::create_new );
            expect_zeros_after_regrowth( vec, 100, 10, release_memory );
            vec.clear();
            expect_zeros_after_regrowth( vec, 5 * page_size + 100, page_size + 10, release_memory );
        }
    }
}

// A clone's view can end in the middle of a page. The rest of that page still
// holds old bytes, and the shorter source object does not cover it.
TEST( vm_vector, value_init_growth_of_a_clone_after_a_shrink_gives_zeros )
{
    for ( auto const release_memory : { false, true } )
    {
        psi::vm::vm_vector<std::uint8_t> source;
        source.map_cow_memory();
        source.grow_to( 100, value_init );
        auto clone{ source };
        expect_zeros_after_regrowth( clone, 5 * page_size + 100, page_size + 10, release_memory );
    }
}

#if defined( __linux__ ) && defined( NDEBUG ) // the debug check of the zeros reads every new page
// The source's object getting longer does not make a clone write what it grows
// into.
TEST( vm_vector, value_init_growth_of_a_clone_leaves_fresh_memory_untouched )
{
    psi::vm::vm_vector<std::uint8_t> source;
    source.map_cow_memory();
    source.grow_to( 100, value_init );
    auto clone{ source };
    source.grow_to( 64 * page_size, value_init );
    clone .grow_to( 32 * page_size, value_init );

    auto * const page{ align_down( clone.data() + 16 * page_size, std::size_t{ page_size } ) };
    unsigned char residency{ 1 };
    ASSERT_EQ( ::mincore( page, page_size, &residency ), 0 );
    EXPECT_EQ( residency & 1, 0 );
    EXPECT_EQ( clone[ 16 * page_size ], 0 );
}
#endif

#ifndef _WIN32
// A file can be longer than the view of it (a shrink that could not shorten it
// leaves it so): the bytes the view grows into are then old ones.
TEST( vm_vector, value_init_growth_into_a_longer_file_gives_zeros )
{
    auto const test_vec{ "regrow_longer_file.vec" };
    std::filesystem::remove( test_vec );
    psi::vm::vm_vector<std::uint8_t> vec;
    vec.map_file( test_vec, flags::named_object_construction_policy::create_new );
    vec.grow_to( 10, value_init );
    {
        std::ofstream file{ test_vec, std::ios::binary | std::ios::app };
        std::vector<char> const old_bytes( 3 * page_size, '\xFF' );
        file.write( old_bytes.data(), static_cast<std::streamsize>( old_bytes.size() ) );
    }
    vec.grow_to( 2 * page_size, value_init );
    EXPECT_EQ( std::ranges::count( vec, std::uint8_t{ 0 } ), static_cast<std::ptrdiff_t>( vec.size() ) );
}
#endif

TEST( vm_vector, open_or_create_creates_a_missing_file_and_keeps_an_existing_one )
{
    auto const test_vec{ "open_or_create.vec" };
    std::filesystem::remove( test_vec );
    {
        psi::vm::vm_vector<std::uint32_t> vec;
        ASSERT_TRUE( vec.map_file( test_vec, flags::named_object_construction_policy::open_or_create )() );
        EXPECT_TRUE( vec.empty() );
        vec.append_range({ 1U, 2U, 3U });
    }
    {
        psi::vm::vm_vector<std::uint32_t> vec;
        ASSERT_TRUE( vec.map_file( test_vec, flags::named_object_construction_policy::open_or_create )() );
        ASSERT_EQ( vec.size(), 3 );
        EXPECT_EQ( vec[ 2 ], 3U );
    }
}

namespace
{
    // 20 bytes: the padding up to the 32 byte data alignment then shows in the
    // stored header size.
    struct base_header  { std::uint32_t values[ 5 ]; };
    struct extra_header { std::uint64_t values[ 4 ]; };
    // Stricter than the base header: everything after the sizes moves further on.
    struct alignas( 32 ) aligned_header { std::uint64_t values[ 4 ]; };
    // Stricter and no longer: it starts further on, with less padding after it.
    struct alignas( 32 ) derived_header : base_header {};

    // The fields at the start of a file, as sizes_hdr lays them out.
    struct stored_layout
    {
        std::uint32_t data_offset;
        std::uint32_t hdr_size   : 24;
        std::uint32_t hdr_offset :  8;
    };

    bool opens( char const * const file, bool const extendable )
    {
        psi::vm::vm_vector<std::uint32_t> vec;
        auto const result{ vec.map_file( file, flags::named_object_construction_policy::open_existing, header_info{ std::in_place_type<base_header>, extendable } )() };
        return static_cast<bool>( result );
    }
} // anonymous namespace

TEST( vm_vector, a_file_with_a_larger_header_opens_only_as_extendable )
{
    auto const test_vec{ "larger_header.vec" };
    for
    (
        auto const written :
        {
            header_info{ std::in_place_type<extra_header  > }.add_header<base_header>(),
            header_info{ std::in_place_type<aligned_header> }.add_header<base_header>(),
            header_info{ std::in_place_type<derived_header> }
        }
    )
    {
        std::filesystem::remove( test_vec );
        {
            psi::vm::vm_vector<std::uint32_t> vec;
            ASSERT_TRUE( vec.map_file( test_vec, flags::named_object_construction_policy::create_new, written )() );
            vec.append_range({ 1U, 2U, 3U });
        }
        EXPECT_FALSE( opens( test_vec, false ) );
        EXPECT_TRUE ( opens( test_vec, true  ) );
    }
}

TEST( vm_vector, a_header_that_does_not_fit_the_expected_layout_is_refused )
{
    header_info const own   { std::in_place_type<base_header> };
    header_info const longer{ header_info{ std::in_place_type<extra_header> }.add_header<base_header>() };
    struct damage { char const * what; header_info written; int data_offset, hdr_size, hdr_offset; };
    for
    (
        auto const & change : std::initializer_list<damage>
        {
            // shorter than the client's own bytes
            { "smaller header"          , own   ,  0, -32, +32 },
            { "smaller header offset"   , own   ,  0,  +8,  -8 },
            { "fields that disagree"    , own   ,  0,  +8,   0 },
            { "misaligned data offset"  , own   , +1,  +1,   0 },
            // still long enough for an extendable open
            { "misaligned header offset", longer,  0,  -1,  +1 },
        }
    )
    {
        auto const test_vec{ "damaged_header.vec" };
        std::filesystem::remove( test_vec );
        {
            psi::vm::vm_vector<std::uint32_t> vec;
            ASSERT_TRUE( vec.map_file( test_vec, flags::named_object_construction_policy::create_new, change.written )() );
            vec.grow_to( 64, value_init );
        }
        {
            std::fstream file{ test_vec, std::ios::binary | std::ios::in | std::ios::out };
            stored_layout layout;
            file.read( reinterpret_cast<char *>( &layout ), sizeof( layout ) );
            layout.data_offset = static_cast<std::uint32_t>( static_cast<int>( layout.data_offset ) + change.data_offset );
            layout.hdr_size    = static_cast<std::uint32_t>( static_cast<int>( layout.hdr_size    ) + change.hdr_size    ) & 0xFF'FFFF;
            layout.hdr_offset  = static_cast<std::uint32_t>( static_cast<int>( layout.hdr_offset  ) + change.hdr_offset  ) & 0xFF;
            file.seekp( 0 );
            file.write( reinterpret_cast<char const *>( &layout ), sizeof( layout ) );
        }
        EXPECT_FALSE( opens( test_vec, false ) ) << change.what;
        EXPECT_FALSE( opens( test_vec, true  ) ) << change.what;
    }
}

TEST( vm_vector, writing_a_whole_header_leaves_the_next_one_unchanged )
{
    // Tail padding that the next, less aligned header would fit in.
    struct first_header { std::uint64_t a{}; std::uint32_t b{}; };
    struct  next_header { std::uint32_t value; };

    psi::vm::vm_vector<std::uint32_t> vec;
    ASSERT_TRUE( vec.map_memory( 0, header_info{ std::in_place_type<next_header> }.add_header<first_header>() )() );
    auto const [ first, rest ]{ header_data<first_header>( vec.user_header_data() ) };
    auto &       next         { *header_data<next_header>( rest ).first };
    next.value = 42;
    std::memset( static_cast<void *>( first ), 0xFF, sizeof( *first ) );
    EXPECT_EQ( next.value, 42U );
}

//------------------------------------------------------------------------------
} // namespace psi::vm
//------------------------------------------------------------------------------
