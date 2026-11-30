////////////////////////////////////////////////////////////////////////////////
/// psi::vm::inplace_merge -- a stable merge of two adjacent sorted runs that
/// allocates nothing (psi/vm/detail/stable_merge.hpp), with OPT-IN
/// comparator/iterator type erasure.
///
/// The merge uses the spare capacity of the container as scratch storage when
/// the container exposes it and works with any amount of it, including none.
///
/// Erasure follows the policy of psi/vm/sort.hpp: it collapses the
/// per-comparator merge instantiation family to one [[gnu::noinline]] worker
/// per key type (iterators stripped to naked pointers) but adds an indirect
/// comparator call, so it is strictly opt-in via the Erasure parameter (or,
/// through the containers, the comparator's allow_comparator_erasure trait).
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

#include "detail/stable_merge.hpp"
#include "sort.hpp" // comparator_erasure, erases, erased_ref_predicate

#include <algorithm>
#include <cstddef>
#include <iterator>
#include <memory>
#include <type_traits>
#include <utility>

#if defined( __SANITIZE_ADDRESS__ )
#   define PSI_VM_DETAIL_MERGE_ASAN 1
#elif defined( __has_feature )
#   if __has_feature( address_sanitizer )
#       define PSI_VM_DETAIL_MERGE_ASAN 1
#   endif
#endif
#if defined( PSI_VM_DETAIL_MERGE_ASAN ) && __has_include( <sanitizer/asan_interface.h> )
#   include <sanitizer/asan_interface.h>
#   include <sanitizer/common_interface_defs.h>
#else
#   undef PSI_VM_DETAIL_MERGE_ASAN
#endif
//------------------------------------------------------------------------------
namespace psi::vm
{
//------------------------------------------------------------------------------

namespace detail
{
#ifdef PSI_VM_DETAIL_MERGE_ASAN
    // A container may mark its spare capacity as inaccessible to
    // AddressSanitizer (libc++ and the Microsoft STL do so for std::vector).
    // The guard makes the spare capacity accessible for the merge when it is
    // marked and restores the marking afterwards.
    class spare_capacity_access
    {
    public:
        spare_capacity_access( void const * const data, void const * const end, void const * const capacityEnd ) noexcept
            :
            data_       { data        },
            end_        { end         },
            capacityEnd_{ capacityEnd },
            marked_     { end != capacityEnd && __asan_region_is_poisoned( const_cast<void *>( end ), static_cast<std::size_t>( static_cast<char const *>( capacityEnd ) - static_cast<char const *>( end ) ) ) != nullptr }
        {
            if ( marked_ )
                __sanitizer_annotate_contiguous_container( data_, capacityEnd_, end_, capacityEnd_ );
        }
        ~spare_capacity_access() noexcept
        {
            if ( marked_ )
                __sanitizer_annotate_contiguous_container( data_, capacityEnd_, capacityEnd_, end_ );
        }
        spare_capacity_access( spare_capacity_access const & ) = delete;
        spare_capacity_access & operator=( spare_capacity_access const & ) = delete;

    private:
        void const * data_;
        void const * end_;
        void const * capacityEnd_;
        bool         marked_;
    }; // class spare_capacity_access
#endif // PSI_VM_DETAIL_MERGE_ASAN

    // Out-of-line merge behind a type-erased comparator over naked pointers:
    // one instantiation per key type serves every caller. COLD path (bulk
    // insert / index build, never a hot per-element loop), so the erased
    // indirect comparator call carries no hot-loop cost. [[gnu::noinline]]
    // keeps the out-of-line boundary so LTO cannot constant-fold the thunk
    // address and re-duplicate the merge body per caller (the
    // erased-fn-pointer devirtualization trap).
    template <typename T>
    [[ gnu::noinline ]] void erased_adaptive_merge(
        T * const first, T * const middle, T * const last,
        erased_ref_predicate<T> const comp, T * const buffer, std::size_t const bufLen
    ) noexcept {
        stable_merge::adaptive_merge( first, middle, last, comp, buffer, bufLen );
    }

    // Non-contiguous iterators use std::inplace_merge. The noinline boundary
    // and the comparator erasure do not depend on the merge implementation, so
    // the erased callers still collapse to one instantiation per (iterator,
    // key).
    template <std::random_access_iterator It>
    [[ gnu::noinline ]] void erased_iter_std_inplace_merge(
        It const first, It const middle, It const last,
        erased_ref_predicate<std::iter_value_t<It>> const comp
    ) noexcept {
        std::inplace_merge( first, middle, last, comp );
    }
} // namespace detail

/// In-place stable merge of [first, middle) and [middle, last), optionally
/// using uninitialized scratch `buffer` of `bufLen` elements (spare container
/// capacity). Contiguous ranges use the merge above, which never allocates.
/// Non-contiguous iterators and constant evaluation use std::inplace_merge.
/// The erasure policy applies on both routes.
template <comparator_erasure Erasure = comparator_erasure::never, std::random_access_iterator It, typename Comparator>
constexpr void inplace_merge(
    It const first, It const middle, It const last,
    Comparator const & __restrict comp,
    std::iter_value_t<It> * const buffer = nullptr, std::size_t const bufLen = 0
) noexcept
{
    using key_t = std::iter_value_t<It>;
    if !consteval
    {
        if constexpr ( std::contiguous_iterator<It> )
        {
            if constexpr ( detail::erases<Erasure, Comparator, key_t> )
            {
                detail::erased_adaptive_merge<key_t>(
                    std::to_address( first ), std::to_address( middle ), std::to_address( last ),
                    erased_ref_predicate<key_t>::bind( comp ), buffer, bufLen );
            }
            else
            {
                detail::stable_merge::adaptive_merge(
                    std::to_address( first ), std::to_address( middle ), std::to_address( last ),
                    make_trivially_copyable_predicate( comp ), buffer, bufLen );
            }
            return;
        }
        else if constexpr ( detail::erases<Erasure, Comparator, key_t> )
        {
            detail::erased_iter_std_inplace_merge( first, middle, last, erased_ref_predicate<key_t>::bind( comp ) );
            return;
        }
    }
    std::inplace_merge( first, middle, last, make_trivially_copyable_predicate( comp ) );
}

/// Container-level overload: merge the sorted [first, middle) and
/// [middle, size()) parts of `keys` in place, feeding the container's spare
/// capacity past size() to the merge as uninitialized scratch when the
/// container exposes it (data() + capacity()); plain in-place merge otherwise.
/// Under AddressSanitizer the spare capacity is made accessible for the merge
/// when the container marks it inaccessible.
template <comparator_erasure Erasure = comparator_erasure::never, typename KC, typename Comparator>
constexpr void inplace_merge( KC & keys, typename KC::size_type const first, typename KC::size_type const middle, Comparator const & __restrict comp ) noexcept
{
    auto const firstIt { keys.begin() + static_cast<std::ptrdiff_t>( first  ) };
    auto const middleIt{ keys.begin() + static_cast<std::ptrdiff_t>( middle ) };
    if constexpr ( requires { keys.data(); keys.capacity(); } ) {
        auto * const spare    { keys.data() + keys.size() };
        auto   const spareSize{ static_cast<std::size_t>( keys.capacity() - keys.size() ) };
#ifdef PSI_VM_DETAIL_MERGE_ASAN
        if !consteval {
            detail::spare_capacity_access const access{ keys.data(), spare, spare + spareSize };
            vm::inplace_merge<Erasure>( firstIt, middleIt, keys.end(), comp, spare, spareSize );
            return;
        }
#endif
        vm::inplace_merge<Erasure>( firstIt, middleIt, keys.end(), comp, spare, spareSize );
    } else {
        vm::inplace_merge<Erasure>( firstIt, middleIt, keys.end(), comp );
    }
}

/// Container-level overload: merge the sorted [0, oldSize) prefix with the
/// sorted [oldSize, size()) tail of `keys` in place.
template <comparator_erasure Erasure = comparator_erasure::never, typename KC, typename Comparator>
constexpr void inplace_merge( KC & keys, typename KC::size_type const oldSize, Comparator const & __restrict comp ) noexcept
{
    vm::inplace_merge<Erasure>( keys, typename KC::size_type{}, oldSize, comp );
}

//------------------------------------------------------------------------------
} // namespace psi::vm
//------------------------------------------------------------------------------
