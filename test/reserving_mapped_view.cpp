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

#include <cstddef>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <span>
#include <vector>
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

    mapping make_rw_mapping( char const * const file_name, std::size_t const file_size )
    {
        auto file{ create_file( file_name, create_rw_file_flags( flags::named_object_construction_policy::open_or_create ) ) };
        EXPECT_TRUE( set_size( file, file_size )() );
        using ap = flags::access_privileges;
        return create_mapping
        (
            std::move( file ),
            ap::object{ ap::readwrite },
            ap::child_process::does_not_inherit,
            flags::mapping::share_mode::shared,
            file_size
        );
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
    // (all in one Windows allocation granule: a view that was cut shorter than
    // that cannot be unmapped there)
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
