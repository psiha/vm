#include <psi/vm/align.hpp>
#include <psi/vm/allocation.hpp>
#include <psi/vm/containers/vm_vector.hpp>
#include <psi/vm/mappable_objects/file/file.hpp>
#include <psi/vm/mappable_objects/file/utility.hpp>
#include <psi/vm/mapped_view/mapped_view.hpp>
#include <psi/vm/mapped_view/ops.hpp>
#include <psi/vm/mapped_view/resizable_mapping.hpp>
#include <psi/vm/protection.hpp>

#include <gtest/gtest.h>

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <span>
#include <utility>
#include <vector>

#ifdef _WIN32
#   include <windows.h>
#else
#   include <sys/mman.h>
#endif
//------------------------------------------------------------------------------
namespace psi::vm
{
//------------------------------------------------------------------------------

namespace
{
    struct test_file
    {
        char const * const name;
        ~test_file() noexcept { std::error_code ec; std::filesystem::remove( name, ec ); }
    };

    mapping make_mapping( char const * const file_name, std::size_t const file_size, flags::access_privileges::object const access )
    {
        auto file{ create_file( file_name, create_rw_file_flags( flags::named_object_construction_policy::open_or_create ) ) };
        EXPECT_TRUE( set_size( file, file_size )() );
        using ap = flags::access_privileges;
        return create_mapping
        (
            std::move( file ),
            access,
            ap::child_process::does_not_inherit,
            flags::mapping::share_mode::shared,
            file_size
        );
    }

    mapping make_rw_mapping       ( char const * const file_name, std::size_t const file_size ) { return make_mapping( file_name, file_size, { flags::access_privileges::readwrite } ); }
    mapping make_read_only_mapping( char const * const file_name, std::size_t const file_size ) { return make_mapping( file_name, file_size, { flags::access_privileges::read      } ); }

    bool is_mapped( std::byte * const page_begin ) noexcept
    {
#   ifdef _WIN32
        MEMORY_BASIC_INFORMATION info;
        return ::VirtualQuery( page_begin, &info, sizeof( info ) ) && ( info.State != MEM_FREE );
#   else
        return ::msync( page_begin, commit_granularity, MS_ASYNC ) == 0;
#   endif
    }

    bool is_mapped_whole( std::span<std::byte const> const view ) noexcept
    {
        for ( std::size_t offset{ 0 }; offset < view.size(); offset += commit_granularity )
            if ( !is_mapped( const_cast<std::byte *>( view.data() ) + offset ) )
                return false;
        return true;
    }

    bool holds_only( std::span<std::byte const> const bytes, std::byte const value ) noexcept
    {
        return std::ranges::all_of( bytes, [ = ]( std::byte const byte ) { return byte == value; } );
    }

    // What a view of three allocation granules consists of on Windows. (On other
    // systems all of them are one range of pages.)
    enum struct layout
    {
        one_view,
        one_view_and_reserve, // with reserved address space behind it
        two_views_and_reserve // the second one begins at the third granule
    };
    layout constexpr layouts[]{ layout::one_view, layout::one_view_and_reserve, layout::two_views_and_reserve };

    std::size_t constexpr granule       { reserve_granularity };
    std::size_t constexpr three_granules{ 3 * granule };

    std::byte constexpr stored{ 0x5a };

    // what goes when such a view is unmapped, with the first granule of the reserve
    std::size_t extent( [[ maybe_unused ]] layout const which ) noexcept
    {
#   ifdef _WIN32
        if ( which != layout::one_view )
            return 4 * granule;
#   endif
        return three_granules;
    }

    extendable_mapped_view make_view( mapping & source, layout const wanted )
    {
        if ( wanted == layout::one_view )
            return extendable_mapped_view{ source, 0, three_granules };

        extendable_mapped_view view{ source, 0, granule };
#   ifdef _WIN32
        // With no room to grow in place the view moves to a place with as much
        // address space again reserved behind it.
        auto * const blocker{ ::VirtualAlloc( view.data() + granule, granule, MEM_RESERVE, PAGE_NOACCESS ) };
#   endif
        if ( wanted == layout::two_views_and_reserve )
            EXPECT_TRUE( view.expand( 2 * granule, source )() );
        EXPECT_TRUE( view.expand( three_granules, source )() );
#   ifdef _WIN32
        EXPECT_TRUE( !blocker || ::VirtualFree( blocker, 0, MEM_RELEASE ) );

        MEMORY_BASIC_INFORMATION last;
        EXPECT_TRUE( ::VirtualQuery( view.data() + 2 * granule, &last, sizeof( last ) ) );
        EXPECT_EQ  ( last.AllocationBase, view.data() + ( ( wanted == layout::two_views_and_reserve ) ? 2 * granule : 0 ) );
        MEMORY_BASIC_INFORMATION behind;
        EXPECT_TRUE( ::VirtualQuery( view.data() + three_granules, &behind, sizeof( behind ) ) );
        EXPECT_EQ  ( behind.State, static_cast<DWORD>( MEM_RESERVE ) );
#   endif
        return view;
    }
} // anonymous namespace

TEST( reserving_mapped_view, base_address_stability_across_growth )
{
    auto  constexpr file_name  { "reserving_view.bin" };
    std::size_t constexpr step { reserve_granularity };
    std::size_t constexpr steps{ 24 };
    std::size_t constexpr file_size{ step * steps };
    test_file cleanup{ file_name };

    auto mapping{ make_rw_mapping( file_name, file_size ) };
    ASSERT_TRUE( mapping );

    auto view{ reserving_mapped_view::map( mapping, file_size, step )() };
    ASSERT_TRUE( view );
    ASSERT_EQ( view->size(), step );
    ASSERT_EQ( view->reservation_size(), align_up( file_size, reserve_granularity ) );

    auto * const original_base{ view->data() };
    ASSERT_NE( original_base, nullptr );

    // Write a recognizable pattern through a pointer captured before any growth.
    auto * const persistent_pointer{ reinterpret_cast<std::uint64_t *>( original_base ) };
    *persistent_pointer = 0x0123456789abcdefULL;

    for ( std::size_t target_step{ 2 }; target_step <= steps; ++target_step )
    {
        auto const target_size{ step * target_step };
        ASSERT_TRUE( view->expand( target_size, mapping )() ) << "growth step " << target_step;
        ASSERT_EQ( view->data(), original_base ) << "base address changed at step " << target_step;
        ASSERT_EQ( view->size(), target_size );
        // The tail is writable and zero-filled (fresh file pages).
        auto * const tail{ view->data() + target_size - step };
        EXPECT_EQ( tail[ 0 ], std::byte{ 0 } );
        std::memset( tail, static_cast<int>( target_step ), step );
    }

    // The pre-growth pointer still reads the original data.
    EXPECT_EQ( *persistent_pointer, 0x0123456789abcdefULL );
    for ( std::size_t target_step{ 2 }; target_step <= steps; ++target_step )
    {
        EXPECT_EQ( view->data()[ step * target_step - 1 ], std::byte( static_cast<unsigned char>( target_step ) ) );
    }
}

TEST( reserving_mapped_view, reopened_file_contents_and_stability )
{
    auto constexpr file_name{ "reserving_view_reopen.bin" };
    std::size_t constexpr size{ reserve_granularity * 4 };
    test_file cleanup{ file_name };

    {
        auto mapping{ make_rw_mapping( file_name, size ) };
        ASSERT_TRUE( mapping );
        auto view{ reserving_mapped_view::map( mapping, size, size )() };
        ASSERT_TRUE( view );
        std::memset( view->data(), 0x5a, size );
        ASSERT_TRUE( flush_blocking( *view, mapping.underlying_file() )() );
    }

    auto mapping{ make_rw_mapping( file_name, size ) };
    ASSERT_TRUE( mapping );

    // Start with a pure reservation (zero initial size), grow over the reopened file.
    auto view{ reserving_mapped_view::map( mapping, size * 2 )() };
    ASSERT_TRUE( view );
    ASSERT_EQ( view->size(), 0 );
    auto * const base{ view->data() };
    ASSERT_NE( base, nullptr );

    ASSERT_TRUE( view->expand( size / 2, mapping )() );
    ASSERT_EQ( view->data(), base );
    ASSERT_TRUE( view->expand( size, mapping )() );
    ASSERT_EQ( view->data(), base );

    for ( std::size_t i{ 0 }; i < size; i += reserve_granularity )
    {
        ASSERT_EQ( view->data()[ i ], std::byte{ 0x5a } ) << "offset " << i;
    }
}

TEST( reserving_mapped_view, exhaustion_is_a_clean_failure )
{
    auto constexpr file_name{ "reserving_view_exhaust.bin" };
    std::size_t constexpr reservation{ reserve_granularity * 2 };
    std::size_t constexpr file_size  { reserve_granularity * 8 };
    test_file cleanup{ file_name };

    auto mapping{ make_rw_mapping( file_name, file_size ) };
    ASSERT_TRUE( mapping );

    auto view{ reserving_mapped_view::map( mapping, reservation, reserve_granularity )() };
    ASSERT_TRUE( view );
    auto * const base{ view->data() };
    base[ 0 ] = std::byte{ 0x77 };

    // Within the reservation: succeeds, base stable.
    ASSERT_TRUE( view->expand( reservation, mapping )() );
    ASSERT_EQ( view->data(), base );

    // Beyond the reservation: fails cleanly, existing range untouched.
    auto const overgrown{ view->expand( reservation + reserve_granularity, mapping )() };
    ASSERT_FALSE( overgrown );
    ASSERT_EQ( view->data(), base        );
    ASSERT_EQ( view->size(), reservation );
    EXPECT_EQ( base[ 0 ], std::byte{ 0x77 } );

    // Shrink keeps the base; re-expansion within the reservation still works.
    view->shrink( reserve_granularity );
    ASSERT_EQ( view->size(), reserve_granularity );
    ASSERT_TRUE( view->expand( reservation, mapping )() );
    ASSERT_EQ( view->data(), base );
}

// The end that a view gives up belongs to the file: other views, and whoever
// opens the file later, still see what was stored there.
TEST( mapped_view, shrinking_leaves_the_file_as_it_is )
{
    auto        constexpr file_name{ "shrunk_view.bin" };
    std::size_t constexpr size     { 4 * granule };
    test_file cleanup{ file_name };
    for ( std::size_t const target : { std::size_t{ 0 }, std::size_t{ 1 }, granule, granule + 1, 3 * granule } )
    {
        {
            auto mapping{ make_rw_mapping( file_name, size ) };
            ASSERT_TRUE( mapping );
            auto view { mapped_view::map( mapping, 0, size )() };
            auto other{ mapped_view::map( mapping, 0, size )() };
            ASSERT_TRUE( view  );
            ASSERT_TRUE( other );
            std::memset( view->data(), std::to_integer<int>( stored ), size );

            view->shrink( target );
            EXPECT_EQ  ( view->size(), target );
            EXPECT_TRUE( holds_only( *view , stored ) ) << target;
            EXPECT_TRUE( holds_only( *other, stored ) ) << target;
        }
        auto       mapping { make_rw_mapping( file_name, size ) };
        auto const reopened{ mapped_view::map( mapping, 0, size )() };
        ASSERT_TRUE( reopened );
        EXPECT_TRUE( holds_only( *reopened, stored ) ) << target;
    }
}

#ifdef _WIN32 // (elsewhere each view of a mapping without a file has memory of its own)
TEST( mapped_view, shrinking_leaves_shared_memory_as_it_is )
{
    using ap = flags::access_privileges;
    std::size_t constexpr size{ 2 * reserve_granularity };
    auto mapping{ create_mapping( file_handle{}, ap::object{ ap::readwrite }, ap::child_process::does_not_inherit, flags::mapping::share_mode::shared, size ) };
    ASSERT_TRUE( mapping );
    auto view { mapped_view::map( mapping, 0, size )() };
    auto other{ mapped_view::map( mapping, 0, size )() };
    ASSERT_TRUE( view  );
    ASSERT_TRUE( other );
    std::memset( view->data(), std::to_integer<int>( stored ), size );
    view->shrink( 1 );
    EXPECT_TRUE( holds_only( *other, stored ) );
}
#endif // _WIN32

TEST( mapped_view, a_shrunk_view_unmaps_everything_it_mapped )
{
    auto constexpr file_name{ "shrunk_and_unmapped_view.bin" };
    test_file cleanup{ file_name };
    auto mapping{ make_rw_mapping( file_name, three_granules ) };
    ASSERT_TRUE( mapping );
    for ( auto const wanted : layouts )
    for ( std::size_t const target : { std::size_t{ 0 }, std::size_t{ 1 }, granule, granule + 1, 2 * granule, 2 * granule + 1 } )
    {
        auto         view       { make_view( mapping, wanted ) };
        auto * const begin      { view.data() };
        auto   const mapped_size{ extent( wanted ) };
        view.shrink( 2 * granule + 2 );
        view.shrink( target );
        view.unmap();
        for ( std::size_t offset{ 0 }; offset < mapped_size; offset += granule )
            EXPECT_FALSE( is_mapped( begin + offset ) ) << "layout " << std::to_underlying( wanted ) << ", target " << target << ", offset " << offset;
    }
}

#ifdef _WIN32 // (elsewhere the system unmaps the range it is given and nothing else)
// The address space that a shrunk view gives back can be taken by somebody else,
// also for a view of the same file, which the system does not tell from ours.
TEST( mapped_view, a_shrunk_view_leaves_alone_what_is_mapped_behind_it_later )
{
    auto constexpr file_name{ "shrunk_view_with_a_neighbour.bin" };
    test_file cleanup{ file_name };
    auto mapping{ make_rw_mapping( file_name, three_granules ) };
    ASSERT_TRUE( mapping );
    auto         view     { make_view( mapping, layout::two_views_and_reserve ) };
    auto * const begin    { view.data() };
    auto * const given_up { begin + 2 * granule };
    view.shrink( 1 );
    auto * const neighbour{ ::MapViewOfFileEx( mapping.get(), FILE_MAP_WRITE, 0, static_cast<DWORD>( 2 * granule ), granule, given_up ) };
    ASSERT_EQ   ( neighbour, given_up );
    view.unmap();
    EXPECT_FALSE( is_mapped( begin    ) );
    EXPECT_TRUE ( is_mapped( given_up ) );
    EXPECT_TRUE ( ::UnmapViewOfFile( neighbour ) );
}
#endif // _WIN32

#ifdef _WIN32 // (elsewhere nothing is reserved)
TEST( mapped_view, a_released_view_keeps_no_reserved_address_space )
{
    auto constexpr file_name{ "released_view.bin" };
    test_file cleanup{ file_name };
    auto mapping{ make_rw_mapping( file_name, three_granules ) };
    ASSERT_TRUE( mapping );
    for ( auto const wanted : layouts )
    {
        auto       view    { make_view( mapping, wanted ) };
        auto const released{ view.release() };
        EXPECT_TRUE( view.empty() );
        EXPECT_TRUE( is_mapped_whole( released ) );
        if ( wanted != layout::one_view )
            EXPECT_FALSE( is_mapped( released.data() + three_granules ) );
        extendable_mapped_view::adopt( released, 0 ).unmap();
        EXPECT_FALSE( is_mapped( released.data() ) );
    }
}
#endif // _WIN32

#ifdef _WIN32 // (only there a view is taken over)
// The reserved address space begins where the Windows view ends, which can be far
// behind the end of the part that is taken over.
TEST( mapped_view, an_adopted_view_frees_all_that_is_mapped_and_the_reserve )
{
    auto constexpr file_name{ "adopted_view.bin" };
    test_file cleanup{ file_name };
    auto mapping{ make_rw_mapping( file_name, three_granules ) };
    ASSERT_TRUE( mapping );
    auto * const begin{ static_cast<std::byte *>( ::VirtualAlloc2( ::GetCurrentProcess(), nullptr, 4 * granule, MEM_RESERVE | MEM_RESERVE_PLACEHOLDER, PAGE_NOACCESS, nullptr, 0 ) ) };
    ASSERT_TRUE( begin );
    ASSERT_TRUE( ::VirtualFree( begin, three_granules, MEM_RELEASE | MEM_PRESERVE_PLACEHOLDER ) );
    ASSERT_EQ  ( ::MapViewOfFile3( mapping.get(), ::GetCurrentProcess(), begin, 0, three_granules, MEM_REPLACE_PLACEHOLDER, PAGE_READWRITE, nullptr, 0 ), begin );
    extendable_mapped_view::adopt( { begin, 1 }, granule ).unmap();
    for ( std::size_t offset{ 0 }; offset < 4 * granule; offset += granule )
        EXPECT_FALSE( is_mapped( begin + offset ) ) << offset;
}
#endif // _WIN32

// On Windows the view that was cut short is still in the place to grow into.
TEST( mapped_view, a_shrunk_view_grows_again )
{
    auto constexpr file_name{ "shrunk_and_grown_view.bin" };
    test_file cleanup{ file_name };
    auto mapping{ make_rw_mapping( file_name, three_granules ) };
    ASSERT_TRUE( mapping );
    for ( auto const wanted : layouts )
    for ( std::size_t const target : { std::size_t{ 1 }, granule, granule + 1, 2 * granule, 2 * granule + 1 } )
    {
        auto view{ make_view( mapping, wanted ) };
        std::memset( view.data(), std::to_integer<int>( stored ), three_granules );
        auto * const old_begin{ view.data() };
        auto   const old_size { extent( wanted ) };
        view.shrink( target );
        for ( auto const grown : { std::min( target + granule, three_granules ), three_granules } )
        {
            ASSERT_TRUE( view.expand( grown, mapping )() ) << "layout " << std::to_underlying( wanted ) << ", target " << target;
            ASSERT_EQ  ( view.size(), grown );
            EXPECT_TRUE( holds_only( view, stored ) ) << "layout " << std::to_underlying( wanted ) << ", target " << target << ", grown " << grown;
        }
        auto * const new_begin{ view.data() };
        view.unmap();
        for ( std::size_t offset{ 0 }; offset < old_size; offset += granule )
            EXPECT_FALSE( is_mapped( old_begin + offset ) ) << "layout " << std::to_underlying( wanted ) << ", target " << target << ", offset " << offset;
        for ( std::size_t offset{ 0 }; offset < three_granules; offset += granule )
            EXPECT_FALSE( is_mapped( new_begin + offset ) ) << "layout " << std::to_underlying( wanted ) << ", target " << target << ", offset " << offset;
    }
}

#ifdef _WIN32 // (only there a view grows with private memory)
TEST( mapped_view, a_shrunk_private_view_grows_with_memory_of_its_own )
{
    auto constexpr file_name{ "shrunk_private_view.bin" };
    test_file cleanup{ file_name };
    auto mapping{ make_rw_mapping( file_name, three_granules ) };
    ASSERT_TRUE( mapping );
    mapping.view_mapping_flags.page_protection = PAGE_WRITECOPY;
    auto         view { make_view( mapping, layout::one_view_and_reserve ) };
    auto * const begin{ view.data() };
    view.shrink( 1 );
    EXPECT_TRUE( view.expand_privately( 2 * granule ) ) << "as far as it is still mapped";
    EXPECT_TRUE( view.expand_privately( 4 * granule ) ) << "into the reserve";
    EXPECT_EQ  ( view.data(), begin );
    std::memset( view.data(), std::to_integer<int>( stored ), 4 * granule );
    EXPECT_FALSE( view.expand_privately( 7 * granule ) ) << "past the reserve";
    EXPECT_EQ   ( view.size(), 4 * granule );
    view.unmap();
    for ( std::size_t offset{ 0 }; offset < 6 * granule; offset += granule )
        EXPECT_FALSE( is_mapped( begin + offset ) ) << offset;
}
#endif // _WIN32

// Windows maps a view that cannot be written in whole pages, not in whole
// allocation granules: what follows its last page is not mapped yet.
TEST( read_only_view_growth, every_byte_of_the_grown_view_can_be_read )
{
    auto        constexpr file_name{ "grown_read_only_view.bin" };
    std::size_t constexpr size     { three_granules };
    test_file cleanup{ file_name };
    {
        auto mapping{ make_rw_mapping( file_name, size ) };
        auto view   { mapped_view::map( mapping, 0, size )() };
        ASSERT_TRUE( view );
        for ( std::size_t page_begin{ 0 }; page_begin < size; page_begin += commit_granularity )
            std::memset( view->data() + page_begin, static_cast<int>( page_begin / commit_granularity + 1 ), commit_granularity );
    }
    auto mapping{ make_read_only_mapping( file_name, size ) };
    ASSERT_TRUE( mapping );
    auto const holds_the_file
    {
        []( std::span<std::byte const> const bytes )
        {
            for ( std::size_t i{ 0 }; i < bytes.size(); ++i )
                if ( bytes[ i ] != static_cast<std::byte>( i / commit_granularity + 1 ) )
                    return false;
            return true;
        }
    };
    std::size_t constexpr page{ commit_granularity };
    for ( auto const first : { std::size_t{ 1 }, page, granule, granule + page } )
    for ( auto const grown : { first, first + 1, first + page, granule, granule + 1, 2 * granule + page, size } )
    {
        if ( grown < first )
            continue;
        SCOPED_TRACE( testing::Message{} << "from " << first << " to " << grown );
        read_only_mapped_view view{ mapping, 0, first };
        ASSERT_TRUE( view.expand( grown, mapping )() );
        ASSERT_EQ  ( view.size(), grown );
        ASSERT_TRUE( is_mapped_whole( view ) );
        EXPECT_TRUE( holds_the_file( view ) );

        // It shrinks and grows as every other view does.
        view.shrink( 1 );
        ASSERT_TRUE( view.expand( size, mapping )() );
        ASSERT_TRUE( is_mapped_whole( view ) );
        EXPECT_TRUE( holds_the_file( view ) );
        view.shrink( first );
        auto const * const begin{ view.data() };
        view.unmap();
        for ( std::size_t offset{ 0 }; offset < size; offset += granule )
            EXPECT_FALSE( is_mapped( const_cast<std::byte *>( begin ) + offset ) ) << offset;
    }
}

#ifdef _WIN32 // (elsewhere a view can be longer than the file)
TEST( read_only_view_growth, past_the_end_of_the_mapped_object_is_an_error )
{
    auto constexpr file_name{ "read_only_view_past_the_end.bin" };
    test_file cleanup{ file_name };
    for ( auto const size : { std::size_t{ commit_granularity }, granule, granule + 1 } )
    for ( auto const grown : { size + commit_granularity, size + granule } )
    {
        SCOPED_TRACE( testing::Message{} << "from " << size << " to " << grown );
        auto mapping{ make_read_only_mapping( file_name, size ) };
        ASSERT_TRUE( mapping );
        read_only_mapped_view view{ mapping, 0, size };
        auto const * const begin{ view.data() };
        EXPECT_FALSE( view.expand( grown, mapping )() );
        EXPECT_EQ   ( view.data(), begin );
        EXPECT_EQ   ( view.size(), size  );
        EXPECT_TRUE ( holds_only( view, std::byte{ 0 } ) );
    }
}
#endif // _WIN32

#if defined( __linux__ ) && !defined( __ANDROID__ )
// A plain (non-reserving) file view of at least a PMD span (2 MiB with 4 KiB
// pages) is placed where its address and its file offset agree modulo a PMD
// span - the kernel maps a huge folio of a file only there - whatever its
// offset, and moving it there keeps what it maps. (Smaller views hold no
// whole span to put a huge folio in, and are left where the kernel put them.)
TEST( mapped_view, file_view_address_is_pmd_congruent_to_its_offset )
{
    std::size_t constexpr pmd_span { std::size_t{ page_size } * ( page_size / sizeof( std::uint64_t ) ) };
    std::size_t constexpr view_size{ pmd_span };
    auto        constexpr file_name{ "pmd_phase_view.bin" };
    test_file cleanup{ file_name };

    auto mapping{ make_rw_mapping( file_name, 3 * pmd_span ) };
    ASSERT_TRUE( mapping );

    auto whole{ mapped_view::map( mapping, 0, 3 * pmd_span )() };
    ASSERT_TRUE( whole );
    EXPECT_EQ( reinterpret_cast<std::uintptr_t>( whole->data() ) % pmd_span, 0U );

    for ( std::size_t const offset : { std::size_t{ 0 }, std::size_t{ 16 * page_size }, pmd_span + page_size } )
    {
        auto view{ mapped_view::map( mapping, offset, view_size )() };
        ASSERT_TRUE( view ) << "offset " << offset;
        EXPECT_EQ( reinterpret_cast<std::uintptr_t>( view->data() ) % pmd_span, offset % pmd_span ) << "offset " << offset;
        // Both views map the same file bytes.
        view->data()[ 1 ] = std::byte( 0x5a + offset / page_size );
        EXPECT_EQ( whole->data()[ offset + 1 ], view->data()[ 1 ] ) << "offset " << offset;
    }
}
#endif // server Linux

#ifndef NDEBUG
namespace
{
    struct seen
    {
        view_event        event;
        std::byte const * begin;
        std::size_t       size;

        bool operator==( seen const & ) const = default;
    };

    // Records the events, and follows the one view that changes: every page of
    // it is read-only, and what the events say about it is all that is known.
    struct view_guard
    {
        static inline std::vector<seen>     events;
        static inline read_only_mapped_span guarded;

        explicit view_guard( std::span<std::byte const> const view )
        {
            guarded = read_only_mapped_span{ view };
            EXPECT_TRUE( allow( read_only ) );
            view_observer = observe;
        }
       ~view_guard()
        {
            view_observer = nullptr;
            events.clear();
            EXPECT_TRUE( guarded.empty() || allow( read_write ) );
            guarded = {};
        }

        static bool allow( std::uint32_t const access ) { return static_cast<bool>( protect( const_cast<std::byte *>( guarded.data() ), guarded.size(), access ) ); }

        // What a fault handler would do for a store.
        static void store( std::byte * const address, std::byte const value )
        {
            ASSERT_TRUE( protect( align_down( address, commit_granularity ), commit_granularity, read_write ) );
            *address = value;
        }

        static void observe( view_event const event, read_only_mapped_span const range ) noexcept
        {
            events.push_back( { event, range.data(), range.size() } );
            auto const same_pages
            {
                align_up( range.size(), commit_granularity ) == align_up( guarded.size(), commit_granularity )
            };
            switch ( event )
            {
                case view_event::growing:
                    EXPECT_TRUE( same_pages );
                    EXPECT_TRUE( range.empty() || ( ( range.data() == guarded.data() ) && allow( read_write ) ) );
                    break;
                case view_event::grew:
                    guarded = range;
                    EXPECT_TRUE( range.empty() || allow( read_only ) );
                    break;
                case view_event::unmapped:
                    EXPECT_GE( range.data(), guarded.data() );
                    EXPECT_EQ( align_up( range.data() + range.size(), commit_granularity ), align_up( guarded.data() + guarded.size(), commit_granularity ) );
                    guarded = read_only_mapped_span{ guarded.data(), static_cast<std::size_t>( range.data() - guarded.data() ) };
                    break;
            }
        }

        // Nothing moved, came or went without an event.
        static bool knows( std::span<std::byte const> const view )
        {
            return
                ( view.empty() || ( view.data() == guarded.data() ) ) &&
                ( align_up( view.size(), commit_granularity ) == align_up( guarded.size(), commit_granularity ) );
        }
    };

    std::size_t constexpr page{ commit_granularity };
} // anonymous namespace

TEST( mapped_view, observer_sees_a_protected_view_grow_and_end )
{
    std::size_t constexpr step     { reserve_granularity };
    auto        constexpr file_name{ "observed_view.bin" };
    test_file cleanup{ file_name };
    auto mapping{ make_rw_mapping( file_name, 1024 * step ) };
    ASSERT_TRUE( mapping );
    auto view{ mapped_view::map( mapping, 0, 4 * step )() };
    ASSERT_TRUE( view );
    view_guard const guard{ *view };
    auto const & events{ view_guard::events };

    auto const before{ view->data() };
    view_guard::store( before + step, std::byte{ 0x5a } );
    ASSERT_TRUE( view->expand( 1024 * step, mapping )() );
    auto const after{ view->data() };
    EXPECT_EQ( after[ step ], std::byte{ 0x5a } );
    ASSERT_GE( events.size(), 2U );
    EXPECT_EQ( events.front(), ( seen{ view_event::growing, before,    4 * step } ) );
    EXPECT_EQ( events.back (), ( seen{ view_event::grew   , after , 1024 * step } ) );
    if ( events.size() > 2 ) // it moved by a new mapping
    {
        EXPECT_EQ( events.size(), 3U );
        EXPECT_EQ( events[ 1 ], ( seen{ view_event::unmapped, before, 4 * step } ) );
    }

    view_guard::events.clear();
    view->unmap();
    EXPECT_EQ( events, ( std::vector<seen>{ { view_event::unmapped, after, 1024 * step } } ) );
}

TEST( mapped_view, observer_sees_the_pages_a_shrunk_view_loses_and_gets_back )
{
    using ap = flags::access_privileges;
    auto mapping
    {
        create_mapping
        (
            file_handle{},
            ap::object{ ap::readwrite },
            ap::child_process::does_not_inherit,
            flags::mapping::share_mode::shared,
            4 * page
        )
    };
    ASSERT_TRUE( mapping );
    static std::vector<seen> events;
    events.clear();
    struct reset { ~reset() { view_observer = nullptr; } } const at_end;
    {
        auto view{ mapped_view::map( mapping, 0, 4 * page )() };
        ASSERT_TRUE( view );
        view_observer = []( view_event const event, read_only_mapped_span const range ) noexcept { events.push_back( { event, range.data(), range.size() } ); };
        auto const begin{ view->data() };

        view->shrink( page + 1 );
        EXPECT_EQ( events, ( std::vector<seen>{ { view_event::unmapped, begin + 2 * page, 2 * page } } ) );

        events.clear();
        ASSERT_TRUE( view->expand( 2 * page, mapping )() );
        EXPECT_TRUE( events.empty() ) << "a view grows within its last page: nothing changes for the pages";

        ASSERT_TRUE( view->expand( 3 * page, mapping )() );
        auto const after{ view->data() };
        ASSERT_GE( events.size(), 2U );
        EXPECT_EQ( events.front(), ( seen{ view_event::growing, begin, 2 * page } ) );
        EXPECT_EQ( events.back (), ( seen{ view_event::grew   , after, 3 * page } ) );
        events.clear();
    }
    ASSERT_EQ( events.size(), 1U ) << "the destructor";
    EXPECT_EQ( events.front().event, view_event::unmapped );
}

TEST( mapped_view, observer_follows_a_file_that_grows_and_shrinks )
{
    auto constexpr file_name{ "observed_file.bin" };
    test_file cleanup{ file_name };
    resizable_mapping file;
    ASSERT_TRUE( file.open( file_name )() );
    auto const view{ [ & ] { return std::span<std::byte const>{ file.data(), file.mapped_size() }; } };
    {
        view_observer = view_guard::observe; // nothing is mapped yet
        struct reset { ~reset() { view_observer = nullptr; view_guard::events.clear(); view_guard::guarded = {}; } } const at_end;
        // within a Windows allocation granule, past it, far, and back
        for ( std::size_t const size : { page, 2 * page, 40 * page, 5000 * page, 5001 * page, 3 * page + 1, 3 * page, std::size_t{ 0 }, 2 * page } )
        {
            auto const old_size{ file.mapped_size() };
            if ( size > old_size )
            {
                ASSERT_TRUE( file.expand( size )() );
            }
            else
            {
                view_guard::events.clear();
                ASSERT_TRUE( file.shrink( size )() );
                // Windows maps a shorter view in place of the old one.
                bool const moves { !mapping::views_downsizeable && size };
                auto const events{ std::span{ view_guard::events } };
                ASSERT_EQ( events.size(), moves ? 3U : 1U ) << size;
                EXPECT_EQ( events[ moves ].event, view_event::unmapped );
                if ( moves )
                {
                    EXPECT_EQ( events.front().event, view_event::growing );
                    EXPECT_EQ( events.back ()      , ( seen{ view_event::grew, file.data(), size } ) );
                }
            }
            ASSERT_TRUE( view_guard::knows( view() ) ) << size;
            for ( auto offset{ old_size }; offset < size; offset += page )
                view_guard::store( file.data() + offset, std::byte{ 0x5a } );
            if ( size )
                EXPECT_EQ( file.data()[ 0 ], std::byte{ 0x5a } ) << size;
        }
        file.close();
        EXPECT_TRUE( view_guard::guarded.empty() );
    }
}

TEST( reserving_mapped_view, observer_follows_its_growth_and_end )
{
    auto constexpr file_name{ "observed_reserving_view.bin" };
    test_file cleanup{ file_name };
    std::size_t constexpr size{ 8 * reserve_granularity };
    auto mapping{ make_rw_mapping( file_name, size ) };
    ASSERT_TRUE( mapping );
    auto view{ reserving_mapped_view::map( mapping, size, page )() };
    ASSERT_TRUE( view );
    view_guard const guard{ *view };
    for ( auto const target : { 2 * page, std::size_t{ 3 * reserve_granularity }, size } )
    {
        ASSERT_TRUE( view->expand( target, mapping )() );
        EXPECT_TRUE( view_guard::knows( *view ) ) << target;
        view_guard::store( view->data() + target - 1, std::byte{ 0x5a } );
    }
    view->unmap();
    EXPECT_TRUE( view_guard::guarded.empty() );
}

// A clone grows with memory of its own beside the view of what it shares.
TEST( mapped_view, observer_follows_a_copy_on_write_clone )
{
    struct storage : vm_vector<std::byte>
    {
        using vm_vector<std::byte>::vm_vector;
        std::span<std::byte const> view() const { return { mapped_data(), mapped_size() }; }
    };
    storage source;
    source.map_cow_memory();
    source.resize( 3 * page, std::byte{ 0x11 } );
    storage clone{ source };
    view_guard const guard{ clone.view() };
    for ( auto const capacity : { 5 * page, 100 * page, 70'000 * page } )
    {
        clone.reserve( static_cast<storage::size_type>( capacity ) );
        ASSERT_TRUE( view_guard::knows( clone.view() ) ) << capacity;
        EXPECT_EQ  ( clone[ 2 * page ], std::byte{ 0x11 } );
    }
    clone.shrink_to_fit();
    EXPECT_TRUE( view_guard::knows( clone.view() ) );
    view_guard::store( &clone[ page ], std::byte{ 0x22 } );
    EXPECT_EQ( source[ page ], std::byte{ 0x11 } );
}
#endif // assertions

//------------------------------------------------------------------------------
} // namespace psi::vm
//------------------------------------------------------------------------------
