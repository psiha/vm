////////////////////////////////////////////////////////////////////////////////
///
/// Copyright (c) Domagoj Saric 2026.
///
/// Use, modification and distribution is subject to the
/// Boost Software License, Version 1.0.
/// (See accompanying file LICENSE_1_0.txt or copy at
/// http://www.boost.org/LICENSE_1_0.txt)
///
/// For more information, see http://www.boost.org
///
////////////////////////////////////////////////////////////////////////////////
#include <psi/vm/allocation.hpp>
#include <psi/vm/mappable_objects/file/file.hpp>
#include <psi/vm/mappable_objects/file/utility.hpp>
#include <psi/vm/mapped_view/mapped_view.hpp>
#include <psi/vm/mapped_view/ops.hpp>
#include <psi/vm/span.hpp>

#include "resident_pages.hpp"

#include <gtest/gtest.h>

#include <algorithm>
#include <cstddef>
#include <cstring>
#include <filesystem>
#include <utility>
//------------------------------------------------------------------------------
namespace psi::vm
{
//------------------------------------------------------------------------------

// Regression test: discard() must not treat a *successful* call as a failure.
// On Windows, DiscardVirtualMemory() returns a DWORD error code (ERROR_SUCCESS
// == 0 on success), not a BOOL - a plain truthiness check on its result is
// therefore inverted and fires precisely when the call succeeds.
TEST( discard, on_a_committed_private_region_does_not_report_failure )
{
    std::size_t size{ commit_granularity };
    auto * const memory{ static_cast<std::byte *>( allocate( size ) ) };
    ASSERT_NE( memory, nullptr );
    ASSERT_GE( size, commit_granularity );

    std::memset( memory, 0x5a, size );

    // Must complete without asserting/crashing (the bug fired a debug
    // assertion failure - and silently swallowed a real failure in
    // release - on every successful call).
    discard( mapped_span{ std::span{ memory, size } } );

    // The region remains committed and writable after the discard.
    memory[ 0 ]        = std::byte{ 0x11 };
    memory[ size - 1 ] = std::byte{ 0x22 };
    EXPECT_EQ( memory[ 0 ]       , std::byte{ 0x11 } );
    EXPECT_EQ( memory[ size - 1 ], std::byte{ 0x22 } );

    free( memory, size );
}

#ifdef _WIN32 // (elsewhere it is one range of pages)
// Memory that grew in place can consist of several allocations, and Windows takes
// pages back only from one of them at a time.
TEST( discard, of_private_memory_that_grew_in_place )
{
    std::size_t constexpr granule{ reserve_granularity };
    std::size_t size{ 2 * granule };
    auto * const memory{ static_cast<std::byte *>( reserve( size ) ) }; // finds a place for both
    ASSERT_NE( memory, nullptr );
    free( memory, size );
    ASSERT_TRUE( allocate_fixed( memory          , granule, allocation_type::commit ) );
    ASSERT_TRUE( allocate_fixed( memory + granule, granule, allocation_type::commit ) );

    std::memset( memory, 0x5a, size );
    discard( mapped_span{ std::span{ memory, size - 1 } } ); // ends inside of the last page
    EXPECT_EQ( resident_pages( mapped_span{ std::span{ memory, size } } ), 0U );
    std::memset( memory, 0x11, size );
    EXPECT_TRUE( std::ranges::all_of( std::span{ memory, size }, []( std::byte const byte ) { return byte == std::byte{ 0x11 }; } ) );

    free( memory, size );
}
#endif // _WIN32

// What a view of a file shows belongs to the file: discard() may only take the
// pages from the process.
TEST( discard, of_a_view_leaves_the_file_as_it_is )
{
    using ap = flags::access_privileges;
    auto        constexpr file_name{ "discarded_view.bin" };
    std::size_t constexpr size     { 4 * reserve_granularity };
    // (on Windows a reserving view that grows gets a second view)
    for ( std::size_t const first : { size, std::size_t{ reserve_granularity } } )
    {
        auto file{ create_file( file_name, create_rw_file_flags( flags::named_object_construction_policy::create_new_or_truncate_existing ) ) };
        ASSERT_TRUE( set_size( file, size )() );
        auto mapping{ create_mapping( std::move( file ), ap::object{ ap::readwrite }, ap::child_process::does_not_inherit, flags::mapping::share_mode::shared, size ) };
        ASSERT_TRUE( mapping );
        auto view{ reserving_mapped_view::map( mapping, size, first )() };
        ASSERT_TRUE( view );
        ASSERT_TRUE( view->expand( size, mapping )() );
        std::memset( view->data(), 0x5a, size );
        discard( *view );
#   ifdef _WIN32 // (mincore() on Linux counts the pages that the system holds of the file)
        EXPECT_EQ( resident_pages( *view ), 0U ) << first;
#   endif
        EXPECT_TRUE( std::ranges::all_of( *view, []( std::byte const byte ) { return byte == std::byte{ 0x5a }; } ) ) << first;
    }
    std::filesystem::remove( file_name );
}

//------------------------------------------------------------------------------
} // namespace psi::vm
//------------------------------------------------------------------------------
