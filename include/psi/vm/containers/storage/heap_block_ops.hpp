////////////////////////////////////////////////////////////////////////////////
///
/// \file heap_block_ops.hpp
/// -------------------------
///
/// The allocator calls of the vectors' cold growth paths, counted in bytes, so
/// that one copy of each serves every element type (see heap_block_ops).
/// Shared by heap_storage and sbo_hybrid.
///
/// Copyright (c) Domagoj Saric.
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
#pragma once

#include <psi/vm/allocators/allocator_base.hpp>

#include <psi/build/attributes.hpp>

#include <cstddef>
#include <cstdint>
//------------------------------------------------------------------------------
namespace psi::vm
{
//------------------------------------------------------------------------------
namespace detail
{
    //! The alignment to ask a byte allocator for, for storage that needs
    //! `storage_alignment`: the default one unless the storage is over-aligned.
    template <std::size_t storage_alignment>
    std::uint8_t constexpr block_alignment{ ( storage_alignment > alignof( std::max_align_t ) ) ? storage_alignment : alignof( std::max_align_t ) };

    //! A block just obtained from a byte counting allocator, with how many
    //! bytes of it can be used (the allocator's own count, which can exceed
    //! the request).
    template <typename Shell>
    struct heap_block
    {
        typename Shell::pointer   address;
        typename Shell::size_type usable_bytes;
    };

    //! The allocator calls of the cold paths (growth and relocation) of
    //! heap_storage and sbo_hybrid, counted in BYTES. Nothing in them depends on the element
    //! type, so a program holds one copy of each for every (allocator, size
    //! counter, alignment) it uses instead of one for every element type -
    //! the allocator's inlined fast paths (malloc, realloc, free, usable
    //! size) are what made every element type's copy of the growth function
    //! large. Not inlined, and cold, for that reason: a caller reaches them
    //! only past its capacity check. preserve_most, like their callers, so
    //! that a caller does not save registers around them: only these shared
    //! copies do.
    //!
    //! `alignment` is what the allocator is asked for: callers pass
    //! block_alignment<their alignment>, i.e. the default alignment
    //! (alignof( std::max_align_t )) for anything that is not over-aligned,
    //! because no allocator tells apart the alignments up to it (they only
    //! tell whether it is exceeded) so those need not each get their own copy.
    //! `report_usable` is whether the usable size is wanted at all (a
    //! container that does not cache its capacity has no use for it).
    template <typename Shell, std::uint8_t alignment, bool report_usable>
    struct heap_block_ops
    {
        using block     = heap_block<Shell>;
        using pointer   = typename Shell::pointer;
        using size_type = typename Shell::size_type;

        // A fresh block of new_bytes when there is no old_block, else
        // old_block (of old_bytes) resized bit by bit, i.e. only for
        // trivially relocatable elements.
        [[ nodiscard, gnu::noinline, clang::preserve_most ]] PSI_COLD
        static block grow( Shell & shell, pointer const old_block, size_type const old_bytes, size_type const new_bytes )
        {
            auto const address{ old_block
                ? shell.template grow_to <alignment>( old_block, old_bytes, new_bytes )
                : shell.template allocate<alignment>( new_bytes ) };
            return { address, usable( shell, address, new_bytes ) };
        }

        // For elements that are moved one by one: old_block expanded in place
        // if the allocator can, else a fresh block (so a result address that
        // differs from old_block is a block to move the elements into).
        [[ nodiscard, gnu::noinline, clang::preserve_most ]] PSI_COLD
        static block expand_or_allocate( Shell & shell, pointer const old_block, size_type const new_bytes )
        {
            // CRT's _expand only works on regular malloc allocations.
            if constexpr ( has_try_expand<Shell> && ( !Shell::in_place_ops_require_default_alignment || alignment <= detail::guaranteed_alignment ) )
            {
                if ( shell.try_expand( old_block, new_bytes ) )
                    return { old_block, usable( shell, old_block, new_bytes ) };
            }
            auto const address{ shell.template allocate<alignment>( new_bytes ) };
            return { address, usable( shell, address, new_bytes ) };
        }

        [[ gnu::noinline, clang::preserve_most ]] PSI_COLD
        static void release( Shell & shell, pointer const address, size_type const bytes ) noexcept
        {
            shell.template deallocate<alignment>( address, bytes );
        }

    private:
        [[ gnu::always_inline ]]
        static size_type usable( [[ maybe_unused ]] Shell const & shell, [[ maybe_unused ]] pointer const address, size_type const requested_bytes ) noexcept
        {
            if constexpr ( report_usable )
                return shell.size( address, requested_bytes );
            else
                return requested_bytes;
        }
    }; // struct heap_block_ops
} // namespace detail
//------------------------------------------------------------------------------
} // namespace psi::vm
//------------------------------------------------------------------------------
