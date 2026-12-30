////////////////////////////////////////////////////////////////////////////////
///
/// \file expand_win32.hpp
/// ----------------------
///
/// Shared Windows placeholder-based expansion primitives.
/// Used by both remap.cpp::expand() and mapped_view::expand() to avoid
/// duplicating the NtAllocateVirtualMemoryEx / MEM_PRESERVE_PLACEHOLDER logic.
///
/// Copyright (c) Domagoj Saric 2023 - 2026.
///
/// Use, modification and distribution is subject to the
/// Boost Software License, Version 1.0.
///
////////////////////////////////////////////////////////////////////////////////
//------------------------------------------------------------------------------
#pragma once
#ifdef _WIN32

#include <psi/vm/align.hpp>
#include <psi/vm/detail/nt.hpp>
#include <psi/vm/allocation.hpp>

#include <psi/build/attributes.hpp>

#include <boost/assert.hpp>

#include <algorithm> // min
#include <cstddef>
//------------------------------------------------------------------------------
namespace psi::vm::detail
{
//------------------------------------------------------------------------------

// --- Low-level placeholder helpers ------------------------------------------

[[ nodiscard ]]
inline MEMORY_BASIC_INFORMATION query_vm( void const * const address ) noexcept
{
    MEMORY_BASIC_INFORMATION mbi;
    BOOST_VERIFY( nt::NtQueryVirtualMemory
    (
        nt::current_process,
        const_cast<void *>( address ),
        nt::MemoryBasicInformation,
        &mbi, sizeof( mbi ), nullptr
    ) == nt::STATUS_SUCCESS );
    return mbi;
}

/// The whole view or allocation that the address is in, however many runs of
/// differently protected pages it holds.
[[ nodiscard ]]
inline WIN32_MEMORY_REGION_INFORMATION mem_info( void const * const address ) noexcept
{
    WIN32_MEMORY_REGION_INFORMATION info;
    BOOST_VERIFY( nt::NtQueryVirtualMemory
    (
        nt::current_process,
        const_cast<void *>( address ),
        nt::MemoryRegionInformation,
        &info, sizeof( info ), nullptr
    ) == nt::STATUS_SUCCESS );
    return info;
}

/// How much is mapped from the address on, for a view of size bytes: up to the
/// end of the Windows view (or allocation) that it ends in. That is at least the
/// page it ends in, and can be more: a view that can be written is mapped in
/// whole allocation granules, one that cannot in whole pages, and one that was
/// shrunk keeps what Windows cannot unmap.
[[ nodiscard ]]
inline std::size_t mapped_extent( std::byte const * const address, std::size_t const size ) noexcept
{
    if ( !size ) // nothing is mapped (any more)
        return 0;
    auto const last{ mem_info( address + size - 1 ) };
    return static_cast<std::size_t>( static_cast<std::byte const *>( last.AllocationBase ) + last.RegionSize - address );
}

/// Calls `apply( address, size )`, a system call that returns whether it
/// succeeded, for a range that may consist of several adjacent views.
///
/// FlushViewOfFile() and VirtualProtect() only accept a range that lies within
/// a *single* view (or allocation): handed one that crosses into the next they
/// do nothing and fail with ERROR_INVALID_ADDRESS. A mapping grown in place is
/// exactly such a chain of views (try_placeholder_section_expand() maps the
/// extra pages as a separate one), although its span is perfectly contiguous to
/// read and write through.
///
/// A mapping that was never grown in place is a single view, so the whole range
/// is tried first: no queries at all in the common case. A chain rejects that
/// call up front (measured for chains of 2 to 8 views: never a partial success),
/// so the walk cannot miss a piece.
///
/// query_vm() never reports two views as one region, even where their state and
/// protection match, which makes it the boundary oracle for that walk.
[[ nodiscard ]]
inline bool for_each_view( std::byte * address, std::size_t size, auto const apply ) noexcept
{
    if ( apply( address, size ) ) [[ likely ]]
        return true;
    if ( ::GetLastError() != ERROR_INVALID_ADDRESS )
        return false; // a genuine failure on a single view, not a chain

    while ( size )
    {
        auto const info{ query_vm( address ) };
        auto const offset_into_region{ static_cast<std::size_t>( address - static_cast<std::byte const *>( info.BaseAddress ) ) };
        BOOST_ASSERT( info.RegionSize > offset_into_region );
        auto const in_this_view{ std::min<std::size_t>( size, info.RegionSize - offset_into_region ) };
        // query_vm() cannot fail for an address inside a live mapping (it
        // asserts) but it is not worth risking a non-terminating loop in a
        // durability primitive should that ever stop holding.
        if ( !in_this_view ) [[ unlikely ]]
            return false;
        if ( !apply( address, in_this_view ) ) [[ unlikely ]]
            return false;
        address += in_this_view;
        size    -= in_this_view;
    }
    return true;
}

/// Query the MEM_RESERVE placeholder (if any) at the given address.
/// Returns the placeholder size, or 0 if no suitable placeholder exists.
[[ nodiscard ]]
inline std::size_t query_placeholder( void const * const address ) noexcept
{
    auto const mbi{ query_vm( address ) };
    if ( mbi.State == MEM_RESERVE )
    {
        return mbi.RegionSize;
    }
    return 0;
}

/// Query whether the address is a standalone MEM_RESERVE placeholder
/// (AllocationBase == address). Used to detect trailing placeholders from
/// overreserve operations without accidentally freeing unrelated reservations.
[[ nodiscard ]]
inline bool is_standalone_placeholder( void const * const address ) noexcept
{
    auto const mbi{ query_vm( address ) };
    return ( mbi.State == MEM_RESERVE ) && ( mbi.AllocationBase == address );
}

[[ nodiscard ]]
inline bool free_vm( void * const address, std::size_t const size, std::uint32_t const flags = 0 ) noexcept
{
    PVOID  addr{ address };
    SIZE_T sz  { size };
    return nt::NtFreeVirtualMemory
    (
        nt::current_process,
        &addr,
        &sz,
        MEM_RELEASE | flags
    ) == nt::STATUS_SUCCESS;
}

/// Free an entire placeholder at the given address (size=0 → release whole allocation).
inline void free_placeholder( void * const address ) noexcept { BOOST_VERIFY( free_vm( address, 0 ) ); }

/// Split a placeholder at [address, address+split_size) | [address+split_size, ...).
/// Returns true on success.
[[ nodiscard ]]
inline bool split_placeholder( void * const address, std::size_t const split_size ) noexcept
{
    return free_vm( address, split_size, MEM_PRESERVE_PLACEHOLDER );
}

/// Coalesce adjacent placeholders spanning [address, address+size).
[[ nodiscard ]]
inline bool coalesce_placeholders( void * const address, std::size_t const size ) noexcept
{
    return free_vm( address, size, MEM_COALESCE_PLACEHOLDERS );
}

/// Reserve a placeholder region of the given size.
/// Returns the base address on success, or nullptr on failure.
[[ nodiscard ]]
inline std::byte * reserve_placeholder( std::size_t const size ) noexcept
{
    PVOID  addr{ nullptr };
    SIZE_T sz  { size };
    if
    (
        nt::NtAllocateVirtualMemoryEx
        (
            nt::current_process,
            &addr,
            &sz,
            std::to_underlying( allocation_type::reserve ) | MEM_RESERVE_PLACEHOLDER,
            PAGE_NOACCESS,
            nullptr, 0
        ) != nt::STATUS_SUCCESS
    )
    {
        return nullptr;
    }
    return static_cast<std::byte *>( addr );
}

/// Replace a placeholder with committed memory (PAGE_READWRITE).
/// Returns true on success.
[[ nodiscard ]]
inline bool commit_placeholder( void * const address, std::size_t const size, allocation_type const alloc_type = allocation_type::commit ) noexcept
{
    PVOID  addr{ address };
    SIZE_T sz  { size };
    return nt::NtAllocateVirtualMemoryEx
    (
        nt::current_process,
        &addr,
        &sz,
        std::to_underlying( alloc_type ) | std::to_underlying( allocation_type::reserve ) | MEM_REPLACE_PLACEHOLDER,
        PAGE_READWRITE,
        nullptr, 0
    ) == nt::STATUS_SUCCESS;
}

/// Commit pages within a SEC_RESERVE section view.
/// NtMapViewOfSectionEx (unlike NtMapViewOfSection) has no CommitSize parameter,
/// so SEC_RESERVE section pages must be explicitly committed after mapping.
[[ nodiscard ]]
inline bool commit_view_pages( void * const address, std::size_t const size, ULONG const page_protection ) noexcept
{
    PVOID  addr{ address };
    SIZE_T sz  { size };
    if
    (
        nt::NtAllocateVirtualMemory
        (
            nt::current_process,
            &addr,
            0,
            &sz,
            MEM_COMMIT,
            page_protection
        ) == nt::STATUS_SUCCESS
    )
        return true;
    // SEC_COMMIT sections (e.g. regular file mappings) commit their pages as
    // part of the map operation itself and reject an explicit MEM_COMMIT -
    // treat an already-committed view as success.
    return query_vm( address ).State == MEM_COMMIT;
}

// ----------------------------------------------------------------------------

/// Try to expand in-place by splitting a trailing placeholder.
/// Returns true if the expansion succeeded (address range [addr, addr+current+additional) is now committed).
/// Returns false if no suitable placeholder exists or the operation failed.
[[ nodiscard ]] PSI_COLD
inline bool try_placeholder_expand(
    std::byte * const address,
    std::size_t const current_size,
    std::size_t const additional_size,
    allocation_type const alloc_type = allocation_type::commit
) noexcept
{
    auto * const adj{ address + current_size };
    auto const placeholder_size{ query_placeholder( adj ) };
    if ( placeholder_size < additional_size )
        return false;

    auto const was_split{ placeholder_size > additional_size };

    // Split the placeholder if larger than needed.
    if ( was_split && !split_placeholder( adj, additional_size ) )
        return false;

    // Replace the (now exactly-sized) placeholder with committed memory.
    if ( commit_placeholder( adj, additional_size, alloc_type ) )
        return true;

    // Roll back the split so tracked placeholder capacity remains consistent.
    if ( was_split )
        BOOST_VERIFY( coalesce_placeholders( adj, placeholder_size ) );
    return false;
}


/// Try to expand a section view in-place by mapping additional section data
/// into an explicitly tracked trailing placeholder. Uses
/// NtMapViewOfSectionEx(MEM_REPLACE_PLACEHOLDER).
/// Returns true on success (the section view now covers [address, address+target_size)).
[[ nodiscard ]] PSI_COLD
inline bool try_placeholder_section_expand(
    HANDLE        const section_handle,
    std::byte   * const address,
    std::size_t   const current_size,
    std::size_t   const additional_size,
    std::size_t   const trailing_placeholder_size,
    ULONG         const page_protection
) noexcept
{
    if ( trailing_placeholder_size < additional_size )
        return false;

    auto * const adj{ address + current_size };
    auto const was_split{ trailing_placeholder_size > additional_size };

    // Split the placeholder if larger than needed.
    if ( was_split && !split_placeholder( adj, additional_size ) )
        return false;

    // Map the section view into the placeholder via NtMapViewOfSectionEx.
    PVOID         view_base{ adj };
    LARGE_INTEGER offset   { .QuadPart = static_cast<LONGLONG>( current_size ) };
    SIZE_T        view_size{ additional_size };

    if
    (
        nt::NtMapViewOfSectionEx
        (
            section_handle,
            nt::current_process,
            &view_base,
            &offset,
            &view_size,
            MEM_REPLACE_PLACEHOLDER,
            page_protection,
            nullptr, 0
        ) != nt::STATUS_SUCCESS
    )
    {
        if ( was_split )
            BOOST_VERIFY( coalesce_placeholders( adj, trailing_placeholder_size ) );
        return false;
    }

    // NtMapViewOfSectionEx has no CommitSize — commit SEC_RESERVE pages explicitly.
    if ( !commit_view_pages( adj, additional_size, page_protection ) )
    {
        BOOST_VERIFY
        (
            nt::NtUnmapViewOfSectionEx
            (
                nt::current_process,
                adj,
                MEM_PRESERVE_PLACEHOLDER
            ) == nt::STATUS_SUCCESS
        );
        if ( was_split )
            BOOST_VERIFY( coalesce_placeholders( adj, trailing_placeholder_size ) );
        return false;
    }

    return true;
}


/// Allocate a new section view with 2x over-reservation (trailing placeholder).
/// Maps section data from [section_offset, section_offset + aligned_size) into
/// the first half; the second half remains as a placeholder for future
/// in-place expansion via try_placeholder_section_expand().
/// Returns the base address on success (caller must handle COW data transfer),
/// or nullptr on failure.
/// On success: [section view aligned_size | placeholder headroom].
[[ nodiscard ]] PSI_COLD
inline std::byte * overreserve_section_map(
    HANDLE        const section_handle,
    std::size_t   const desired_size,
    std::uint64_t const section_offset,
    ULONG         const page_protection
) noexcept
{
    auto const aligned_size { align_up( desired_size, reserve_granularity ) };
    auto const headroom_size{ align_up( aligned_size * std::size_t{ 2 }, reserve_granularity ) };

    // Step 1: reserve a full placeholder region.
    auto * const base{ reserve_placeholder( headroom_size ) };
    if ( !base )
        return nullptr;

    // Step 2: split [aligned_size placeholder | headroom placeholder].
    if ( !split_placeholder( base, aligned_size ) )
    {
        free_placeholder( base );
        return nullptr;
    }

    // Step 3: map section view into the first placeholder.
    PVOID         view_base{ base };
    LARGE_INTEGER nt_offset{ .QuadPart = static_cast<LONGLONG>( section_offset ) };
    SIZE_T        view_size{ aligned_size };
    if
    (
        nt::NtMapViewOfSectionEx
        (
            section_handle,
            nt::current_process,
            &view_base,
            &nt_offset,
            &view_size,
            MEM_REPLACE_PLACEHOLDER,
            page_protection,
            nullptr, 0
        ) != nt::STATUS_SUCCESS
    )
    {
        // Map failed — free both placeholders.
        free_placeholder( base );
        free_placeholder( base + aligned_size );
        return nullptr;
    }

    // NtMapViewOfSectionEx has no CommitSize — commit SEC_RESERVE pages explicitly.
    if ( !commit_view_pages( base, aligned_size, page_protection ) )
    {
        BOOST_VERIFY
        (
            nt::NtUnmapViewOfSectionEx
            (
                nt::current_process,
                base,
                MEM_PRESERVE_PLACEHOLDER
            ) == nt::STATUS_SUCCESS
        );
        BOOST_VERIFY( coalesce_placeholders( base, headroom_size ) );
        free_placeholder( base );
        return nullptr;
    }

    // Trailing placeholder at base + aligned_size remains for future expansion.
    return base;
}


/// Map a section view into the head of a caller-provided placeholder
/// reservation. The placeholder at [base, base+reservation_size) is split into
/// [aligned_view_size | rest] and the section's [0, aligned_view_size) range is
/// mapped (and committed) into the head. On failure the whole reservation is
/// released. Returns true on success.
/// Pages below already_committed are known to be committed in the section
/// already (e.g. they are what another view of it is using) and are not
/// committed again: committing a range walks every page in it.
[[ nodiscard ]] PSI_COLD
inline bool reserved_section_map(
    HANDLE      const section_handle,
    std::byte * const base,
    std::size_t const reservation_size,
    std::size_t const aligned_view_size,
    ULONG       const page_protection,
    std::size_t const already_committed = 0
) noexcept
{
    BOOST_ASSUME( is_aligned( aligned_view_size, reserve_granularity ) );
    BOOST_ASSUME( aligned_view_size <= reservation_size );

    auto const was_split{ aligned_view_size < reservation_size };
    if ( was_split && !split_placeholder( base, aligned_view_size ) )
    {
        free_placeholder( base );
        return false;
    }

    PVOID         view_base{ base };
    LARGE_INTEGER nt_offset{ .QuadPart = 0 };
    SIZE_T        view_size{ aligned_view_size };
    auto const map_status
    {
        nt::NtMapViewOfSectionEx
        (
            section_handle,
            nt::current_process,
            &view_base,
            &nt_offset,
            &view_size,
            MEM_REPLACE_PLACEHOLDER,
            page_protection,
            nullptr, 0
        )
    };
    if ( map_status != nt::STATUS_SUCCESS )
    {
        free_placeholder( base );
        if ( was_split )
            free_placeholder( base + aligned_view_size );
        return false;
    }

    // NtMapViewOfSectionEx has no CommitSize — commit SEC_RESERVE pages explicitly.
    auto const commit_from{ std::min( align_down( already_committed, std::size_t{ commit_granularity } ), aligned_view_size ) };
    if ( ( commit_from != aligned_view_size ) && !commit_view_pages( base + commit_from, aligned_view_size - commit_from, page_protection ) )
    {
        BOOST_VERIFY
        (
            nt::NtUnmapViewOfSectionEx
            (
                nt::current_process,
                base,
                MEM_PRESERVE_PLACEHOLDER
            ) == nt::STATUS_SUCCESS
        );
        if ( was_split )
            BOOST_VERIFY( coalesce_placeholders( base, reservation_size ) );
        free_placeholder( base );
        return false;
    }

    return true;
}


/// Allocate a new region with 2x over-reservation (trailing placeholder).
/// Returns the new base address on success (caller must memcpy used data),
/// or nullptr on failure.
/// On success, the region layout is: [committed target_size | placeholder headroom].
[[ nodiscard ]] PSI_COLD
inline std::byte * overreserve_expand(
    std::size_t     const target_size,
    allocation_type const alloc_type = allocation_type::commit
) noexcept
{
    auto const headroom_size{ align_up( target_size * std::size_t{ 2 }, reserve_granularity ) };
    auto * const base{ reserve_placeholder( headroom_size ) };
    if ( !base )
        return nullptr;

    // Split: [target_size placeholder | headroom placeholder]
    if ( !split_placeholder( base, target_size ) )
    {
        // Split failed — free the entire placeholder
        free_placeholder( base );
        return nullptr;
    }

    // Replace the first placeholder with committed memory
    if ( !commit_placeholder( base, target_size, alloc_type ) )
    {
        // Replace failed — free both placeholders
        free_placeholder( base );
        free_placeholder( base + target_size );
        return nullptr;
    }

    // Success: trailing headroom placeholder at base+target_size remains
    // for future in-place expansion via try_placeholder_expand.
    return base;
}

//------------------------------------------------------------------------------
} // namespace psi::vm::detail
//------------------------------------------------------------------------------
#endif // _WIN32
