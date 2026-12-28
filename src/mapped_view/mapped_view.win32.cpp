////////////////////////////////////////////////////////////////////////////////
///
/// \file mapped_view.win32.cpp
/// ---------------------------
///
/// Copyright (c) Domagoj Saric 2010 - 2025.
///
/// Use, modification and distribution is subject to the
/// Boost Software License, Version 1.0.
/// (See accompanying file LICENSE_1_0.txt or copy at
/// http://www.boost.org/LICENSE_1_0.txt)
///
/// For more information, see http://www.boost.org
///
////////////////////////////////////////////////////////////////////////////////
//------------------------------------------------------------------------------
#include "mapped_view.win32.hpp"
#include "../allocation/allocation.impl.hpp"
#include "../allocation/expand_win32.hpp"

#include <psi/vm/align.hpp>
#include <psi/vm/mapped_view/mapped_view.hpp>
#include <psi/vm/mapped_view/ops.hpp>

#include <boost/assert.hpp>

#include <algorithm>

#ifndef NDEBUG
#include <cstdio> // for fputs
#endif

#pragma comment( lib, "onecore.lib" ) // for MapViewOfFile2
//------------------------------------------------------------------------------
namespace psi::vm
{
//------------------------------------------------------------------------------

[[ using gnu: nothrow, sysv_abi ]] PSI_COLD BOOST_ATTRIBUTES( BOOST_MINSIZE )
mapped_span
windows_mmap
(
    mapping::handle     const source_mapping  ,
    void *              const desired_position,
    std    ::size_t     const desired_size    ,
    std    ::uint64_t   const offset          ,
    flags  ::viewing    const flags           ,
    mapping_object_type const allocation_type
) noexcept
{
    // Windows accepts zero as a valid argument indicating "map the entire file/
    // section" while POSIX mmap does not support this: for the time being treat
    // our API/this wrapper as also not supporting it (have the user/calling
    // code decide what behaviour it wants).
    BOOST_ASSUME( desired_size );

    BOOST_ASSUME( is_aligned( offset          , reserve_granularity ) );
    BOOST_ASSUME( is_aligned( desired_position, reserve_granularity ) );

    // Implementation note:
    // Mapped views hold internal references to the mapping handles so we do
    // not need to hold/store them ourselves:
    // http://msdn.microsoft.com/en-us/library/aa366537(VS.85).aspx
    //                                    (26.03.2010.) (Domagoj Saric)
#if 0
    auto const view_start
    {
        static_cast<mapped_span::value_type *>
        (
            ::MapViewOfFile2
            (
                source_mapping,
                nt::current_process,
                offset,
                desired_position,
                desired_size,
                std::to_underlying( allocation_type ),
                flags.page_protection
            )
        )
    };
    return
    {
        view_start,
        view_start ? desired_size : 0
    };
#else
    auto const writable{ ( flags.page_protection & ( PAGE_READWRITE | PAGE_EXECUTE_READWRITE | PAGE_WRITECOPY | PAGE_EXECUTE_WRITECOPY ) ) != 0 }; // WRITECOPY views are writable (writes go to private copies) and need the same MEM_RESERVE allocation type as READWRITE views
    auto const allocation_aligned_size{ align_up( desired_size, reserve_granularity ) };
    auto const actual_size{ writable ? allocation_aligned_size : align_up( desired_size, commit_granularity ) };
    auto          sz         { writable ? allocation_aligned_size : desired_size };
    void *        view_startv{ desired_position };
    LARGE_INTEGER nt_offset  { .QuadPart = static_cast<LONGLONG>( offset ) };
    auto const success
    {
        nt::NtMapViewOfSection
        (
            source_mapping,
            nt::current_process,
            &view_startv,
            0,
            sz,
            &nt_offset,
            &sz,
            nt::SECTION_INHERIT::ViewUnmap,
            writable ? std::to_underlying( allocation_type ) : 0,
            flags.page_protection
        )
    };
    if ( success == nt::STATUS_SUCCESS ) [[ likely ]]
    {
        BOOST_ASSUME( sz          == actual_size );
        BOOST_ASSUME( view_startv != nullptr     );
        // Return the requested desired_size rather than the actual (page
        // aligned size) as calling code can rely on this size e.g. to track the
        // size of a mapped file.
        return { static_cast<std::byte *>( view_startv ), desired_size };
    }
    else
    {
        ::SetLastError( ::RtlNtStatusToDosError( success ) );
        BOOST_ASSUME( view_startv == desired_position );
        // A placement at a fixed address fails with CONFLICTING_ADDRESSES when
        // that address is taken. A map with no preferred address can fail for
        // other reasons (a section larger than the process can hold among
        // them) and those are ordinary errors, not broken assumptions.
        BOOST_ASSUME( !desired_position || ( success == nt::STATUS_CONFLICTING_ADDRESSES ) );
        return {};
    }
#endif
} // windows_mmap

mapped_span
map
(
    mapping::handle     const source_mapping,
    flags  ::viewing    const flags         ,
    std    ::uint64_t   const offset        , // ERROR_MAPPED_ALIGNMENT
    std    ::size_t     const desired_size  ,
    bool                const file_backed
) noexcept
{
    return windows_mmap( source_mapping, nullptr, desired_size, offset, flags, file_backed ? mapping_object_type::file : mapping_object_type::memory );
}

// defined in allocation.win32.cpp
std::size_t mem_region_size( void * const address ) noexcept;

namespace
{
    BOOST_ATTRIBUTES( BOOST_MINSIZE, BOOST_EXCEPTIONLESS, BOOST_RESTRICTED_FUNCTION_L1 ) BOOST_NOINLINE
    void unmap_concatenated( void * address, std::size_t size, std::size_t const trailing_placeholder_size ) noexcept
    {
        // emulate support for adjacent/concatenated regions (as supported by mmap)
        // (duplicated logic from free() in allocation.win32.cpp)
        // A region is one view - or, past the view of a copy-on-write
        // (private) view grown with memory of its own, one private allocation.
        void * tail{ nullptr };
        for ( ;; )
        {
            // (MemoryRegionInformation reports a whole allocation, however
            // many runs of differently protected pages it holds)
            WIN32_MEMORY_REGION_INFORMATION info;
            BOOST_VERIFY( nt::NtQueryVirtualMemory( nt::current_process, address, nt::MemoryRegionInformation, &info, sizeof( info ), nullptr ) == nt::STATUS_SUCCESS );
            BOOST_ASSUME( info.AllocationBase == address );
            auto const region_size{ static_cast<std::size_t>( info.RegionSize ) };
            BOOST_ASSUME( region_size <= align_up( size, reserve_granularity ) );
            tail = static_cast<std::byte *>( address ) + region_size;
            if ( detail::query_vm( address ).Type == MEM_PRIVATE )
                BOOST_VERIFY( detail::free_vm( address, 0 ) );
            else
                BOOST_VERIFY( ::UnmapViewOfFile( address ) );
            if ( region_size >= size )
                break;
            add( address, region_size );
            sub( size   , region_size );
        }

        // Trailing placeholder cleanup for overreserve_section_map.
        // Placeholder ownership is tracked explicitly by mapped_view, so no
        // heuristic VM inspection is needed (or allowed) here.
        if ( trailing_placeholder_size )
        {
#       ifndef NDEBUG
            auto const trailing_region_size{ detail::query_placeholder( tail ) };
            BOOST_ASSERT( trailing_region_size >= trailing_placeholder_size );
#       endif
            detail::free_placeholder( tail );
        }
    }
} // anonymous namespace

BOOST_ATTRIBUTES( BOOST_EXCEPTIONLESS, BOOST_RESTRICTED_FUNCTION_L1 )
void unmap( mapped_span const view, std::size_t const trailing_placeholder_size ) noexcept
{
    if ( !view.empty() )
        unmap_concatenated( view.data(), view.size(), trailing_placeholder_size );
}

void unmap_partial( mapped_span const range ) noexcept
{
    // Windows does not offer this functionality (altering VMAs), the best
    // we can do is:
    discard( range );
    // TODO add a mem_info query to see if there maybe is a (sub)range we can
    // actually fully unmap here (connected to the todo in umap and expand)
}

void discard( mapped_span const range ) noexcept
{
    // A survey of the various ways of declaring pages of memory to be uninteresting
    // https://devblogs.microsoft.com/oldnewthing/20170113-00/?p=95185
    // https://chromium.googlesource.com/chromium/src.git/+/refs/heads/main/docs/memory/key_concepts.md https://issues.chromium.org/issues/40522456
    // VirtualFree (wrapped by decommit) does not work for mapped views (only for VirtualAlloced memory)
    // DiscardVirtualMemory() returns a DWORD *error code*, not a BOOL - ERROR_SUCCESS (0) on success.
    BOOST_VERIFY( ::DiscardVirtualMemory( range.data(), range.size() ) == ERROR_SUCCESS );
}

namespace
{
    /// FlushViewOfFile() only accepts a range lying within a *single* mapped
    /// view: handed a range that crosses into the next one it does nothing and
    /// fails with ERROR_INVALID_ADDRESS. A mapping grown in place is exactly
    /// such a chain of adjacent views (expand_win32.hpp's
    /// try_placeholder_expand() maps the extra pages over the trailing
    /// placeholder, i.e. as a separate view), and the resulting span - although
    /// perfectly contiguous to read and write through - then spans several.
    ///
    /// A mapping that was never grown in place is a single view, so try the
    /// whole range first: that costs no boundary queries at all and is the only
    /// call the common case ever makes. The chained case rejects the whole-range
    /// call up front - measured for chains of 2 to 8 views, all failing with
    /// ERROR_INVALID_ADDRESS and never a partial success - so the fallback walk
    /// below cannot miss a piece (and flushing an already clean piece is a
    /// no-op regardless).
    ///
    /// query_vm() reports one region per view (regions are never coalesced
    /// across distinct views, even where state/protection match), which makes
    /// it the boundary oracle for that walk.
    [[ nodiscard ]] bool flush_per_view( mapped_span const range, auto const flush_view ) noexcept
    {
        if ( flush_view( range.data(), range.size() ) ) [[ likely ]]
            return true;
        if ( ::GetLastError() != ERROR_INVALID_ADDRESS )
            return false; // a genuine failure on a single view, not a chain

        auto *   p        { range.data() };
        auto     remaining{ range.size() };
        while ( remaining )
        {
            auto const info{ detail::query_vm( p ) };
            auto const offset_into_region{ static_cast<std::size_t>( p - static_cast<std::byte const *>( info.BaseAddress ) ) };
            BOOST_ASSERT( info.RegionSize > offset_into_region );
            auto const in_this_view{ std::min<std::size_t>( remaining, info.RegionSize - offset_into_region ) };
            // query_vm() cannot fail for an address inside a live mapping (it
            // asserts) but it is not worth risking a non-terminating loop in a
            // durability primitive should that ever stop holding.
            if ( !in_this_view ) [[ unlikely ]]
                return false;
            if ( !flush_view( p, in_this_view ) ) [[ unlikely ]]
                return false;
            p         += in_this_view;
            remaining -= in_this_view;
        }
        return true;
    }

    [[ nodiscard ]] bool flush_view_of_file( std::byte * const address, std::size_t const size ) noexcept
    {
        // https://learn.microsoft.com/en-us/windows-hardware/drivers/ddi/ntifs/nf-ntifs-zwflushvirtualmemory
        return ::FlushViewOfFile( address, size ) != false;
    }
} // anonymous namespace

void flush_async( mapped_span const range ) noexcept
{
    if ( !flush_per_view( range, &flush_view_of_file ) ) [[ unlikely ]]
    {
#   ifndef NDEBUG //...mrmlj...catching ghosts
        //std::fputs( err::make_exception( err::last_win32_error{} ).what(), stderr );
#   endif
    }
}

fallible_result<void> flush_blocking( mapped_span const range, file_handle::const_reference const source_file ) noexcept
{
#ifndef NDEBUG
    if ( flush_observer ) [[ unlikely ]] flush_observer( range, source_file );
    if ( flush_force_failure ) [[ unlikely ]] { ::SetLastError( ERROR_DISK_FULL ); return error{}; }
#endif
    // Per-view (see flush_per_view() above): a single FlushViewOfFile() call
    // cannot span a mapping that has been grown in place.
    if ( !flush_per_view( range, &flush_view_of_file ) ) [[ unlikely ]]
        return error{};
    return flush_blocking( source_file );
}

fallible_result<void> flush_blocking( file_handle::const_reference const file ) noexcept
{
    // https://devblogs.microsoft.com/oldnewthing/20100909-00/?p=12913 Flushing your performance down the drain, that is
    // FLUSH_FLAGS_FILE_DATA_SYNC_ONLY is the exact analogue of what the POSIX
    // side of this function already asks for: the data plus only the metadata
    // required to retrieve it (i.e. the size of a file that has just been
    // extended), which is fdatasync()'s contract - msync( MS_SYNC ) on Linux,
    // fcntl( F_FULLFSYNC ) on macOS. Unlike FLUSH_FLAGS_FILE_DATA_ONLY, and
    // unlike FLUSH_FLAGS_NO_SYNC, it still issues the device-global hardware
    // write cache flush, so it is durable on its own: measured at 460.3 us per
    // call against FlushFileBuffers()'s 460.4 (and FILE_DATA_ONLY's 20.0, which
    // is what skipping that flush actually looks like).
    // The FLUSH_FLAGS_* macros must be spelled unqualified - see nt.hpp.
    ::IO_STATUS_BLOCK iosb;
    auto const status{ nt::NtFlushBuffersFileEx( file.value, FLUSH_FLAGS_FILE_DATA_SYNC_ONLY, nullptr, 0, &iosb ) };
    if ( status != nt::STATUS_SUCCESS ) [[ unlikely ]]
    {
        ::SetLastError( ::RtlNtStatusToDosError( status ) );
        return error{};
    }
    return err::success;
}

//------------------------------------------------------------------------------
} // psi::vm
//------------------------------------------------------------------------------
