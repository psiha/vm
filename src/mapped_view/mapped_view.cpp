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
void unmap( mapped_span view, std::size_t trailing_placeholder_size ) noexcept;
#else
void unmap( mapped_span view );
#endif

void unmap_partial( mapped_span range ) noexcept;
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
    vm::unmap( reinterpret_cast<mapped_span const &>( static_cast<span const &>( *this ) ), 0 );
#else
    vm::unmap( reinterpret_cast<mapped_span const &>( static_cast<span const &>( *this ) ) );
#endif
}


namespace
{
    void do_shrink( mapped_span const view, std::size_t const target_size ) noexcept
    {
        // avoid syscalls
        // TODO:
        //  - check&document userland wrapper (munmap, UnmapViewOfFile...) behaviours WRT this on all targets
        //  - reconsider where to put this check
        // Every whole page past the new end: the page the view ends in goes
        // too when the new end lies in an earlier one.
        auto const begin{ align_up( view.data() + target_size, commit_granularity ) };
        auto const end  { align_up( view.data() + view.size(), commit_granularity ) };
        if ( begin != end )
            unmap_partial({ begin, end });
    }

#ifdef _WIN32
    template <typename View>
    BOOST_NOINLINE
    fallible_result<void>
    expand_windows_adjacent_or_remap
    (
        View        &       view,
        std::size_t   const target_size,
        mapping     &       original_mapping,
        std::size_t * const trailing_placeholder_size
    ) noexcept
    {
        using span = typename View::span;

        auto const current_address    { const_cast<std::byte *>( view.data() ) };
        auto const current_size       {                          view.size()   };
        auto const kernel_current_size{ align_up( current_size, reserve_granularity ) };

        if ( kernel_current_size >= target_size ) [[ likely ]]
        {
            static_cast<span &>( view ) = { current_address, target_size };
            return err::success;
        }

        auto const additional_tail_size{ target_size - kernel_current_size };
        auto const tail_target_address { current_address + kernel_current_size };

        // Step 1b: try to extend in-place by mapping additional pages adjacent.
        auto const new_address
        {
            windows_mmap
            (
                original_mapping,
                tail_target_address,
                additional_tail_size,
                kernel_current_size,
                original_mapping.view_mapping_flags,
                original_mapping.is_file_based() ? mapping_object_type::file : mapping_object_type::memory
            ).data()
        };

        if ( new_address ) [[ likely ]]
        {
            if ( current_address != nullptr ) [[ likely ]]
            {
                BOOST_ASSUME( new_address == current_address + kernel_current_size );
                static_cast<span &>( view ) = { current_address, target_size };
            }
            else
            {
                static_cast<span &>( view ) = { static_cast<std::byte *>( new_address ), target_size };
            }
            return err::success;
        }

        // Step 2a: overreserve section map and track trailing placeholder (extendable view only).
        if ( trailing_placeholder_size )
        {
            if ( auto * const base{ detail::overreserve_section_map(
                original_mapping.get(),
                target_size,
                0,
                original_mapping.view_mapping_flags.page_protection
            ) } )
            {
                if ( current_address )
                {
                    if ( original_mapping.view_mapping_flags.is_cow() )
                        std::memcpy( base, current_address, current_size );
                    else
                        BOOST_ASSERT_MSG( std::memcmp( base, current_address, current_size ) == 0, "View expansion garbled data." );
                    vm::unmap( { current_address, current_size }, *trailing_placeholder_size );
                }
                static_cast<span &>( view ) = { base, target_size };
                *trailing_placeholder_size  = align_up( target_size, reserve_granularity );
                return err::success;
            }
        }

        // Step 2b: plain remap fallback.
        auto remapped_span{ view.map( original_mapping, 0, target_size )() };
        if ( !remapped_span )
            return remapped_span.error();

        if ( original_mapping.view_mapping_flags.is_cow() )
        {
            std::memcpy( const_cast<std::byte *>( remapped_span->data() ), view.data(), view.size() );
        }
        else
        {
            BOOST_ASSERT_MSG( std::memcmp( remapped_span->data(), view.data(), view.size() ) == 0, "View expansion garbled data." );
        }

        view = std::move( *remapped_span );
        return err::success;
    }
#endif
} // anonymous namespace

template <bool read_only>
void basic_mapped_view<read_only>::shrink( std::size_t const target_size ) noexcept
{
    do_shrink( reinterpret_cast<mapped_span const &>( static_cast<span const &>( *this ) ), target_size );
    static_cast<span &>( *this ) = { this->data(), target_size };
}

#ifdef _WIN32
std::size_t mem_region_size( void * const address ) noexcept;
#endif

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
    //   Windows: adjacent section view → new section view fallback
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

#else // Windows + macOS: try adjacent mapping, then fallback

#   ifdef _WIN32
    return expand_windows_adjacent_or_remap( *this, target_size, original_mapping, nullptr );
#   else // macOS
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
#   endif
#endif // platform
}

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
    if ( kernel_mapped_size_ == 0 )
    {
        detail::free_placeholder( base() );
    }
    else
    {
        vm::unmap( { base(), kernel_mapped_size_ }, reservation_size_ - kernel_mapped_size_ );
    }
#else // POSIX
    if ( kernel_mapped_size_ )
        detail::report_unmapped( { base(), kernel_mapped_size_ } );
    BOOST_VERIFY( ::munmap( base(), reservation_size_ ) == 0 );
#endif // platform
}

template class reserving_basic_mapped_view<false>;
template class reserving_basic_mapped_view<true >;

#ifdef _WIN32
template <bool read_only>
void extendable_basic_mapped_view<read_only>::do_unmap() noexcept
{
    vm::unmap( reinterpret_cast<mapped_span const &>( static_cast<span const &>( *this ) ), trailing_placeholder_size_ );
    trailing_placeholder_size_ = 0;
}

template <bool read_only> BOOST_NOINLINE
fallible_result<void>
extendable_basic_mapped_view<read_only>::expand( std::size_t const target_size, mapping & original_mapping ) noexcept
{
    auto const current_address    { const_cast<std::byte *>( this->data() ) };
    auto const current_size       {                          this->size()   };
    auto const kernel_current_size{ align_up( current_size, reserve_granularity ) };

    detail::growth_report const report{ *this, target_size };

    if ( kernel_current_size >= target_size ) [[ likely ]]
    {
        static_cast<span &>( *this ) = { current_address, target_size };
        return err::success;
    }

    auto const additional_tail_size{ target_size - kernel_current_size };

    // Step 1a: placeholder-based section expansion.
    if ( current_address )
    {
        auto const aligned_additional{ align_up( additional_tail_size, reserve_granularity ) };
        std::size_t remaining_placeholder_size{ trailing_placeholder_size_ };
        if
        (
            trailing_placeholder_size_ &&
            detail::try_placeholder_section_expand
            (
                original_mapping.get(),
                current_address,
                kernel_current_size,
                aligned_additional,
                trailing_placeholder_size_,
                original_mapping.view_mapping_flags.page_protection,
                &remaining_placeholder_size
            )
        )
        {
            trailing_placeholder_size_ = remaining_placeholder_size;
            static_cast<span &>( *this ) = { current_address, target_size };
            return err::success;
        }
    }

    return expand_windows_adjacent_or_remap( *this, target_size, original_mapping, &trailing_placeholder_size_ );
}

template <bool read_only>
bool extendable_basic_mapped_view<read_only>::expand_privately( std::size_t const target_size ) noexcept
{
    auto * const address            { const_cast<std::byte *>( this->data() ) };
    auto   const kernel_current_size{ align_up( this->size(), reserve_granularity ) };
    if ( kernel_current_size < target_size )
    {
        auto const additional{ align_up( target_size, reserve_granularity ) - kernel_current_size };
        if ( ( trailing_placeholder_size_ < additional ) || !detail::try_placeholder_expand( address, kernel_current_size, additional ) )
            return false;
        trailing_placeholder_size_ -= additional;
    }
    static_cast<span &>( *this ) = { address, target_size };
    return true;
}

template class extendable_basic_mapped_view<false>;
template class extendable_basic_mapped_view<true >;

#endif // _WIN32

//------------------------------------------------------------------------------
} // namespace psi::vm
//------------------------------------------------------------------------------
