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
#include "view_report.hpp"
#include "../allocation/allocation.impl.hpp"
#include "../allocation/expand_win32.hpp"

#include <psi/vm/align.hpp>
#include <psi/vm/mapped_view/mapped_view.hpp>
#include <psi/vm/mapped_view/ops.hpp>

#include <boost/assert.hpp>

#ifndef NDEBUG
#include <cstdio> // for fputs
#endif
#include <algorithm> // min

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
        // All failures are ordinary errors, also at a fixed address: it can be
        // taken, the mapped object can end before the view would (which only a
        // view that can be written may do), or memory can run out.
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

// Frees everything from the beginning of the view on up to extent: views, private
// memory that a private view grew with, and address space reserved for growth.
// The view itself is only what is reported as unmapped: nothing, if it is empty.
// (duplicated logic from free() in allocation.win32.cpp)
BOOST_ATTRIBUTES( BOOST_MINSIZE, BOOST_EXCEPTIONLESS, BOOST_RESTRICTED_FUNCTION_L1 ) BOOST_NOINLINE
void unmap( mapped_span const view, std::size_t extent ) noexcept
{
    if ( !view.empty() )
        detail::report_unmapped( view );
    for ( auto * address{ view.data() }; extent; )
    {
        auto const region{ detail::mem_info( address ) };
        BOOST_ASSUME( region.AllocationBase == address );
        if ( detail::query_vm( address ).Type == MEM_PRIVATE )
            BOOST_VERIFY( detail::free_vm( address, 0 ) );
        else
            BOOST_VERIFY( ::UnmapViewOfFile( address ) );
        auto const freed{ std::min<std::size_t>( extent, region.RegionSize ) }; // (extent can end inside of the last granule)
        address += freed;
        extent  -= freed;
    }
}

void discard( mapped_span const range ) noexcept
{
    // A survey of the various ways of declaring pages of memory to be uninteresting
    // https://devblogs.microsoft.com/oldnewthing/20170113-00/?p=95185
    // https://chromium.googlesource.com/chromium/src.git/+/refs/heads/main/docs/memory/key_concepts.md https://issues.chromium.org/issues/40522456
    // VirtualFree (wrapped by decommit) does not work for mapped views (only for VirtualAlloced memory)
    // DiscardVirtualMemory() is for private memory only. In a view it zeroes the
    // bytes of the mapped object itself, also those of a file (for which it then
    // returns ERROR_USER_MAPPED_FILE). A view's pages are only taken out of the
    // working set, as MADV_DONTNEED does with those of a shared mapping.
    // Memory that grew in place is a chain of views and private allocations, and
    // each call takes only one of them. It takes whole pages, as madvise() does.
    auto * address  { range.data() };
    auto   remaining{ align_up( range.size(), commit_granularity ) };
    while ( remaining )
    {
        auto const info{ detail::query_vm( address ) }; // (never more than one of them, see for_each_view())
        auto const size{ std::min<std::size_t>( remaining, info.RegionSize ) };
        if ( info.Type == MEM_PRIVATE )
            // returns a DWORD *error code*, not a BOOL - ERROR_SUCCESS (0) on success.
            BOOST_VERIFY( ::DiscardVirtualMemory( address, size ) == ERROR_SUCCESS );
        else
            (void)::VirtualUnlock( address, size ); // fails with ERROR_NOT_LOCKED for pages that are not locked, having done its job
        address   += size;
        remaining -= size;
    }
}

namespace
{
    [[ nodiscard ]] bool flush_view_of_file( std::byte * const address, std::size_t const size ) noexcept
    {
        // https://learn.microsoft.com/en-us/windows-hardware/drivers/ddi/ntifs/nf-ntifs-zwflushvirtualmemory
        return ::FlushViewOfFile( address, size ) != false;
    }
} // anonymous namespace

void flush_async( mapped_span const range ) noexcept
{
    if ( !detail::for_each_view( range.data(), range.size(), &flush_view_of_file ) ) [[ unlikely ]]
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
    // Per view (see detail::for_each_view()): a single FlushViewOfFile() call
    // cannot span a mapping that has been grown in place.
    if ( !detail::for_each_view( range.data(), range.size(), &flush_view_of_file ) ) [[ unlikely ]]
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
