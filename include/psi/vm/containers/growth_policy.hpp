////////////////////////////////////////////////////////////////////////////////
///
/// \file growth_policy.hpp
/// -----------------------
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

#include <concepts>
#include <cstdint>
#include <limits>
#include <type_traits>
//------------------------------------------------------------------------------
namespace psi::vm
{
//------------------------------------------------------------------------------

struct geometric_growth
{
    std::uint8_t num{ 3 }; // numerator   (3/2 = 1.5x default)
    std::uint8_t den{ 2 }; // denominator (num == den -> no geometric growth)

    /// Returns max(target_size, current_capacity * num / den), evaluated in a
    /// wide enough type and saturated at T's maximum.
    /// The intermediate product must not be computed in T: for a 32-bit
    /// size_type it overflows once the capacity passes max/num, after which the
    /// wrapped (small) result loses to target_size and growth silently
    /// degenerates to exact fit - turning append-heavy use quadratic exactly
    /// where the buffers, and so the reallocation copies, are largest.
    template <std::unsigned_integral T>
    [[ nodiscard ]] constexpr T operator()( T const target_size, T const current_capacity ) const noexcept
    {
        return (*this)( target_size, current_capacity, std::numeric_limits<T>::max() );
    }

    /// The same, with the geometric overshoot clamped to `ceiling` (a
    /// container's max_size()): the ceiling is itself a reachable size, so
    /// growth that would pass it stops at it rather than being refused. Only
    /// the overshoot is clamped - a target_size that is itself past the ceiling
    /// is returned unchanged, for the allocating path to refuse.
    template <std::unsigned_integral T>
    [[ nodiscard ]] constexpr T operator()( T const target_size, T const current_capacity, T const ceiling ) const noexcept
    {
        using wide_t = std::common_type_t<T, std::uint64_t>;
        auto const grown{ static_cast<wide_t>( current_capacity ) * num / den };
        auto const clamped{ static_cast<T>( grown < ceiling ? grown : ceiling ) };
        return clamped > target_size ? clamped : target_size;
    }

    [[ nodiscard ]] explicit constexpr operator bool() const noexcept { return num != den; }
};

//! An unsigned integer type wider than a container's `size_type`. A sizing
//! verb (a counted constructor, resize(), reserve(), grow_to()...) takes
//! `size_type`, so such an argument would be narrowed at the call - before
//! the container could see, let alone refuse, the value. The containers
//! declare an overload for it as deleted, which turns that silent narrowing
//! into a compile error: the caller narrows explicitly (with a check where the
//! value can exceed size_type) or counts in size_type to begin with. Signed
//! arguments (and so plain integer literals) are not matched.
template <typename N, typename size_type>
concept narrowing_size = std::unsigned_integral<N> && ( sizeof( N ) > sizeof( size_type ) );

//------------------------------------------------------------------------------
} // namespace psi::vm
//------------------------------------------------------------------------------
