////////////////////////////////////////////////////////////////////////////////
///
/// Copyright (c) Domagoj Saric 2010 - 2026.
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
#include "../allocation/expand_darwin.hpp"
#include "../allocation/expand_linux.hpp"
#include "../allocation/expand_win32.hpp"

#include <psi/vm/align.hpp>
#include <psi/vm/mapped_view/mapped_view.hpp>

#ifndef _WIN32
#include <psi/vm/detail/posix.hpp>
#include <sys/mman.h>
#endif

#include <algorithm> // max
#include <cstring> // memcpy, memcmp
#include <utility> // exchange

//------------------------------------------------------------------------------
namespace psi::vm
{
//------------------------------------------------------------------------------

//------------------------------------------------------------------------------
// implemented in impl cpps
BOOST_ATTRIBUTES( BOOST_EXCEPTIONLESS )
mapped_span
map
(
    mapping::handle  source_mapping,
    flags ::viewing  flags         ,
    std   ::uint64_t offset        ,
    std   ::size_t   desired_size  ,
    bool             file_backed
) noexcept;

BOOST_ATTRIBUTES( BOOST_EXCEPTIONLESS, BOOST_RESTRICTED_FUNCTION_L1 )
#ifdef _WIN32
void unmap( mapped_span view, std::size_t extent ) noexcept;
#else
void unmap( mapped_span view );
#endif
//------------------------------------------------------------------------------


template <bool read_only>
BOOST_ATTRIBUTES( BOOST_MINSIZE, BOOST_EXCEPTIONLESS )
err::fallible_result<basic_mapped_view<read_only>, error>
basic_mapped_view<read_only>::map
(
    mapping        &       source_mapping,
    flags::viewing   const flags,
    std::uint64_t    const offset,
    std::size_t      const desired_size
) noexcept
{
    auto const mapped_span{ vm::map( source_mapping, flags, offset, desired_size, source_mapping.is_file_based() ) };
    if ( mapped_span.size() != desired_size ) [[ unlikely ]]
    {
        BOOST_ASSERT( mapped_span.empty() );
        return error_t{};
    }
    return basic_mapped_view( mapped_span );
}


template <bool read_only>
void basic_mapped_view<read_only>::do_unmap() noexcept
{
#ifdef _WIN32
    vm::unmap( reinterpret_cast<mapped_span const &>( static_cast<span const &>( *this ) ), std::exchange( extent_, 0 ) );
#else
    vm::unmap( reinterpret_cast<mapped_span const &>( static_cast<span const &>( *this ) ) );
#endif
}


template <bool read_only>
void basic_mapped_view<read_only>::shrink( std::size_t const target_size ) noexcept
{
    // avoid syscalls
    // TODO:
    //  - check&document userland wrapper (munmap, UnmapViewOfFile...) behaviours WRT this on all targets
    //  - reconsider where to put this check
    // Every whole page past the new end: the page the view ends in goes
    // too when the new end lies in an earlier one.
    auto * const address { const_cast<std::byte *>( this->data() ) };
    auto   const new_size{ align_up( target_size , commit_granularity ) };
    auto   const old_size{ align_up( this->size(), commit_granularity ) };
    static_cast<span &>( *this ) = { address, target_size };
    if ( new_size != old_size )
    {
        mapped_span const lost{ address + new_size, old_size - new_size };
#   ifdef _WIN32
        detail::report_unmapped( lost );
        free_behind( old_size );
#   else
        vm::unmap( lost );
#   endif
    }
}

#ifdef _WIN32
template <bool read_only> BOOST_NOINLINE
fallible_result<void>
basic_mapped_view<read_only>::expand( std::size_t const target_size, mapping & original_mapping ) noexcept
{
    auto const current_address{ const_cast<std::byte *>( this->data() ) };
    auto const current_size   {                          this->size()   };

    detail::growth_report const report{ *this, target_size };

    // Fast path: what the view needs is already mapped. (Its last page is,
    // without a question to the system.)
    std::size_t mapped_size{ align_up( current_size, commit_granularity ) };
    if ( mapped_size < target_size )
        mapped_size = detail::mapped_extent( current_address, current_size );
    if ( mapped_size >= target_size ) [[ likely ]]
    {
        static_cast<span &>( *this ) = { current_address, target_size };
        return err::success;
    }

    // Another view can begin only at an allocation granule. Behind a view that
    // ends inside of one (it cannot be written, see windows_mmap()) it would
    // leave a hole: such a view has to be mapped anew.
    if ( is_aligned( mapped_size, reserve_granularity ) ) [[ likely ]]
    {
        auto const additional_size{ target_size - mapped_size };
        // Step 1a: into the address space reserved behind the view.
        if
        (
            ( extent_ > mapped_size ) &&
            detail::try_placeholder_section_expand
            (
                original_mapping.get(),
                current_address,
                mapped_size,
                align_up( additional_size, reserve_granularity ),
                extent_ - mapped_size,
                original_mapping.view_mapping_flags.page_protection
            )
        )
        {
            static_cast<span &>( *this ) = { current_address, target_size };
            return err::success;
        }

        // Step 1b: behind the view, where that is free.
        auto const added
        {
            windows_mmap
            (
                original_mapping,
                current_address + mapped_size,
                additional_size,
                mapped_size,
                original_mapping.view_mapping_flags,
                original_mapping.is_file_based() ? mapping_object_type::file : mapping_object_type::memory
            )
        };
        if ( added.data() ) [[ likely ]]
        {
            static_cast<span &>( *this ) = { current_address ? current_address : added.data(), target_size };
            extent_ = target_size;
            return err::success;
        }
    }

    // Step 2: map all of it elsewhere, with as much address space again reserved
    // behind it where that is possible.
    basic_mapped_view moved;
    if ( auto * const base{ detail::overreserve_section_map( original_mapping.get(), target_size, 0, original_mapping.view_mapping_flags.page_protection ) } )
    {
        moved = adopt( { base, target_size }, align_up( target_size, reserve_granularity ) );
    }
    else
    {
        auto remapped{ map( original_mapping, 0, target_size )() };
        if ( !remapped )
            return remapped.error();
        moved = std::move( *remapped );
    }
    if ( original_mapping.view_mapping_flags.is_cow() )
        std::memcpy( const_cast<std::byte *>( moved.data() ), current_address, current_size );
    else
        BOOST_ASSERT_MSG( std::memcmp( moved.data(), current_address, current_size ) == 0, "View expansion garbled data." );
    *this = std::move( moved );
    return err::success;
}
#else // POSIX
template <bool read_only> BOOST_NOINLINE
fallible_result<void>
basic_mapped_view<read_only>::expand( std::size_t const target_size, mapping & original_mapping ) noexcept
{
    auto const current_address    { const_cast<std::byte *>( this->data() ) };
    auto const current_size       {                          this->size()   };
    auto const kernel_current_size{ align_up( current_size, reserve_granularity ) };

    detail::growth_report const report{ *this, target_size };

    // Fast path: requested size fits within the already-reserved region.
    if ( kernel_current_size >= target_size ) [[ likely ]]
    {
        static_cast<span &>( *this ) = { current_address, target_size };
        return err::success;
    }

    //--------------------------------------------------------------------------
    // Platform-specific growth.
    // Each platform has its own optimal strategy:
    //   Linux:  mremap (atomic, relocating, COW-safe)
    //   macOS:  adjacent mmap hint → mach_vm_remap fallback
    //   Windows: has a function of its own (above)
    //--------------------------------------------------------------------------

#if defined( __linux__ )
    // unlike realloc mremap does not support functioning (also) as 'malloc'
    // i.e. it does not support nullptr as the 'old address'
    if ( !current_address ) [[ unlikely ]] // initial mapping
    {
        BOOST_ASSUME( !current_size );
        auto initial_address
        {
            posix::mmap
            (
                nullptr,
                target_size,
                original_mapping.view_mapping_flags.protection,
                original_mapping.view_mapping_flags.flags,
                original_mapping.get(),
                0
            )
        };
        if ( initial_address ) [[ likely ]]
        {
            initial_address = detail::place_file_view_at_offset_phase( initial_address, target_size, original_mapping.get(), 0 );
            static_cast<span &>( *this ) = { static_cast<typename span::pointer>( initial_address ), target_size };
            return err::success;
        }
        return error_t{};
    }

    // A file view reaching its first PMD span moves to the phase its file
    // offset (0) needs for huge folios, once; otherwise mremap handles
    // in-place extension, relocation, and COW preservation.
    if ( auto const moved{ detail::grow_file_view_into_pmd_phase( current_address, current_size, target_size, original_mapping.get() ) } )
    {
        static_cast<span &>( *this ) = { static_cast<typename span::pointer>( moved.address ), target_size };
        return err::success;
    }
    if ( auto const r{ detail::linux_mremap( current_address, current_size, target_size ) } ) [[ likely ]]
    {
        static_cast<span &>( *this ) = { static_cast<typename span::pointer>( r.address ), target_size };
        return err::success;
    }
    return error_t{};

#else // macOS: try adjacent mapping, then fallback

    auto const additional_tail_size{ target_size - kernel_current_size };
    auto const tail_target_address { current_address + kernel_current_size };

    auto new_address
    {
        posix::mmap
        (
            tail_target_address,
            additional_tail_size,
            original_mapping.view_mapping_flags.protection,
            original_mapping.view_mapping_flags.flags,
            original_mapping.get(),
            kernel_current_size
        )
    };
    if ( ( new_address != tail_target_address ) && ( current_address != nullptr ) )
    {
        BOOST_VERIFY( ::munmap( new_address, additional_tail_size ) == 0 );
        new_address = nullptr;
    }

    if ( new_address ) [[ likely ]]
    {
        if ( current_address != nullptr ) [[ likely ]]
        {
            BOOST_ASSUME( new_address == current_address + kernel_current_size );
            static_cast<span &>( *this ) = { current_address, target_size };
        }
        else
        {
            static_cast<span &>( *this ) = { static_cast<std::byte *>( new_address ), target_size };
        }
        return err::success;
    }

    // Step 2b: plain fallback — no over-reservation.
    auto remapped_span{ this->map( original_mapping, 0, target_size )() };
    if ( !remapped_span )
        return remapped_span.error();

    // The fresh view shows what the mapped object holds, which is this view's
    // content only for a shared view of a file. Anonymous memory maps fresh
    // zero pages, and a private (COW) view keeps its writes in private copies
    // the object never received - both must carry the old pages over.
    if ( !original_mapping.is_file_based() || original_mapping.view_mapping_flags.is_cow() )
    {
        // mach_vm_remap: zero-copy page transfer from old to new mapping.
        auto new_addr{ reinterpret_cast<mach_vm_address_t>( const_cast<std::byte *>( remapped_span->data() ) ) };
        auto const kr
        {
            mach::vm_remap_overwrite
            (
                &new_addr,
                current_size,
                current_address,
                FALSE,
                VM_INHERIT_NONE
            )
        };
        if ( kr != KERN_SUCCESS ) [[ unlikely ]]
        {
            std::memcpy( const_cast<std::byte *>( remapped_span->data() ), this->data(), this->size() );
        }
    }
    else
    {
        BOOST_ASSERT_MSG( std::memcmp( remapped_span->data(), this->data(), this->size() ) == 0, "View expansion garbled data." );
    }

    *this = std::move( *remapped_span );
    return err::success;
#endif // __linux__
}
#endif // platform

#ifdef _WIN32
template <bool read_only>
basic_mapped_view<read_only> basic_mapped_view<read_only>::adopt( span const view, std::size_t const trailing_placeholder_size ) noexcept
{
    basic_mapped_view result{ view };
    result.extent_ = detail::mapped_extent( view.data(), view.size() ) + trailing_placeholder_size;
    return result;
}

template <bool read_only>
void basic_mapped_view<read_only>::free_behind( std::size_t const old_size ) noexcept
{
    auto * const address    { const_cast<std::byte *>( this->data() ) };
    auto   const mapped_size{ detail::mapped_extent( address, this->size() ) };
    if ( mapped_size < old_size )
    {
        vm::unmap( { address + mapped_size, std::size_t{ 0 } }, extent_ - mapped_size );
        extent_ = mapped_size;
    }
}

template <bool read_only>
bool basic_mapped_view<read_only>::expand_privately( std::size_t const target_size ) noexcept
{
    auto * const address    { const_cast<std::byte *>( this->data() ) };
    auto   const mapped_size{ detail::mapped_extent( address, this->size() ) };
    if ( mapped_size < target_size )
    {
        auto const additional{ align_up( target_size, reserve_granularity ) - mapped_size };
        if ( ( extent_ < mapped_size + additional ) || !detail::try_placeholder_expand( address, mapped_size, additional ) )
            return false;
    }
    static_cast<span &>( *this ) = { address, target_size };
    return true;
}
#endif // _WIN32

template class basic_mapped_view<false>;
template class basic_mapped_view<true >;


////////////////////////////////////////////////////////////////////////////////
// reserving_basic_mapped_view
////////////////////////////////////////////////////////////////////////////////

template <bool read_only>
err::fallible_result<reserving_basic_mapped_view<read_only>, error>
reserving_basic_mapped_view<read_only>::map
(
    mapping     &       source_mapping,
    std::size_t   const reservation_size,
    std::size_t   const desired_size
) noexcept
{
    auto const aligned_reservation{ align_up( reservation_size, reserve_granularity ) };
    auto const aligned_desired    { align_up( desired_size    , reserve_granularity ) };
    if ( !aligned_reservation || ( aligned_desired > aligned_reservation ) ) [[ unlikely ]]
    {
        return error_t{};
    }

#ifdef _WIN32
    auto * const base{ detail::reserve_placeholder( aligned_reservation ) };
    if ( !base ) [[ unlikely ]]
    {
        return error_t{};
    }

    if ( aligned_desired )
    {
        if
        (
            !detail::reserved_section_map
            (
                source_mapping.get(),
                base,
                aligned_reservation,
                aligned_desired,
                source_mapping.view_mapping_flags.page_protection
            )
        ) [[ unlikely ]]
            return error_t{}; // reserved_section_map released the reservation
    }
#else // POSIX
    auto * const base
    {
        static_cast<std::byte *>
        (
            posix::mmap
            (
                nullptr,
                aligned_reservation,
                PROT_NONE,
#           ifdef MAP_NORESERVE
                MAP_NORESERVE |
#           endif
                MAP_PRIVATE | MAP_ANONYMOUS,
                -1,
                0
            )
        )
    };
    if ( !base ) [[ unlikely ]]
        return error_t{};

    if ( aligned_desired )
    {
        auto const & flags{ source_mapping.view_mapping_flags };
        if
        (
            posix::mmap
            (
                base,
                aligned_desired,
                flags.protection,
                flags.flags | MAP_FIXED,
                source_mapping.get(),
                0
            ) != base
        ) [[ unlikely ]]
        {
            BOOST_VERIFY( ::munmap( base, aligned_reservation ) == 0 );
            return error_t{};
        }
    }
#endif // platform

    return reserving_basic_mapped_view
    {
        span{ static_cast<value_type *>( static_cast<void *>( base ) ), desired_size },
        aligned_reservation,
        aligned_desired
    };
}


template <bool read_only> BOOST_NOINLINE
fallible_result<void>
reserving_basic_mapped_view<read_only>::expand( std::size_t const target_size, mapping & original_mapping ) noexcept
{
    BOOST_ASSERT_MSG( reservation_size_, "expand() on an unmapped reserving view" );

    detail::growth_report const report{ *this, target_size };

    // Fast path: already backed by mapping pages - just widen the span.
    if ( target_size <= kernel_mapped_size_ ) [[ likely ]]
    {
        static_cast<span &>( *this ) = { this->data(), std::max( target_size, this->size() ) };
        return err::success;
    }

    auto const aligned_target{ align_up( target_size, reserve_granularity ) };
    if ( aligned_target > reservation_size_ ) [[ unlikely ]]
        return error_t{}; // reservation exhausted - by contract no relocating fallback

    auto const additional_size{ aligned_target - kernel_mapped_size_ };

#ifdef _WIN32
    if
    (
        !detail::try_placeholder_section_expand
        (
            original_mapping.get(),
            base(),
            kernel_mapped_size_,
            additional_size,
            reservation_size_ - kernel_mapped_size_,
            original_mapping.view_mapping_flags.page_protection
        )
    ) [[ unlikely ]]
        return error_t{};
#else // POSIX
    auto const & flags{ original_mapping.view_mapping_flags };
    auto * const tail_target_address{ base() + kernel_mapped_size_ };
    if
    (
        posix::mmap
        (
            tail_target_address,
            additional_size,
            flags.protection,
            flags.flags | MAP_FIXED,
            original_mapping.get(),
            kernel_mapped_size_
        ) != tail_target_address
    ) [[ unlikely ]]
        return error_t{}; // MAP_FIXED failure leaves the existing mappings untouched
#endif // platform

    kernel_mapped_size_ = aligned_target;
    static_cast<span &>( *this ) = { this->data(), target_size };
    return err::success;
}


template <bool read_only>
void reserving_basic_mapped_view<read_only>::do_unmap() noexcept
{
    if ( !reservation_size_ )
        return;
#ifdef _WIN32
    vm::unmap( { base(), kernel_mapped_size_ }, reservation_size_ );
#else // POSIX
    if ( kernel_mapped_size_ )
        detail::report_unmapped( { base(), kernel_mapped_size_ } );
    BOOST_VERIFY( ::munmap( base(), reservation_size_ ) == 0 );
#endif // platform
}

template class reserving_basic_mapped_view<false>;
template class reserving_basic_mapped_view<true >;

//------------------------------------------------------------------------------
} // namespace psi::vm
//------------------------------------------------------------------------------
