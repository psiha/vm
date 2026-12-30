////////////////////////////////////////////////////////////////////////////////
///
/// \file ranked_bitset.hpp
/// -----------------------
///
/// A dynamic_bitset that does not change any more, with the number of set bits
/// before each of its words, so that `rank( i )`, the number of set bits below
/// position i, takes one popcount wherever i is.
///
/// It numbers the members of a set of integers 0, 1, 2... in ascending order,
/// which is how data that exists for the members only is found in a dense array:
///
///     dynamic_bitset members( ids );
///     ...                                       // set the bits of the members
///     ranked_bitset const ranked{ std::move( members ) };
///     if ( auto const i{ ranked.rank_if_set( id ) }; i != ranked.npos )
///         use( data[ i ] );
///
/// The counts take 32 bits per word: half the memory of the bits where a word has
/// 64 bits. They lie behind the words, in the same block.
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

#include <psi/vm/containers/dynamic_bitset.hpp>
#include <psi/vm/containers/is_trivially_moveable.hpp>

#include <psi/build/attributes.hpp>
#include <psi/build/disable_warnings.hpp>

#include <boost/config_ex.hpp>
#include <boost/assert.hpp>

#include <bit>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <span>
#include <utility>
//------------------------------------------------------------------------------
namespace psi::vm
{
//------------------------------------------------------------------------------

PSI_WARNING_DISABLE_PUSH()
PSI_WARNING_MSVC_DISABLE( 5030 ) // unrecognized attribute

class [[ nodiscard, clang::trivial_abi ]] ranked_bitset
{
public:
    using bitset    = dynamic_bitset;
    using size_type = bitset::size_type;

    /// The rank that rank_if_set() returns for a clear bit. No set bit has it:
    /// the largest set has npos bits, npos - 1 of them below the last.
    static constexpr size_type npos{ std::numeric_limits<size_type>::max() };

    ranked_bitset() noexcept = default;
    /// Takes over the memory of `bits` and enlarges it by the counts. If there
    /// is no memory for them `bits` stays as it was.
    explicit ranked_bitset( bitset && bits ) PSI_NOEXCEPT_EXCEPT_BADALLOC;

    ranked_bitset( ranked_bitset const & other ) PSI_NOEXCEPT_EXCEPT_BADALLOC : ranked_bitset{ bitset{ other.bits_ } } {} // (counts again)
    ranked_bitset( ranked_bitset && ) noexcept = default;
    /// Copies or moves: `other` is made by the constructor that fits.
    ranked_bitset & operator=( ranked_bitset other ) noexcept { bits_ = std::move( other.bits_ ); return *this; }

    /// The number of bits, set or not.
    [[ nodiscard ]] size_type size() const noexcept { return bits_.size(); }

    /// The number of set bits. Computed, from the last word: a loop that needs
    /// it keeps it in a variable.
    [[ nodiscard ]] size_type count() const noexcept
    {
        auto const words{ bits_.words() };
        return words.empty() ? size_type{ 0 } : before( words, words.size() - 1 ) + static_cast<size_type>( std::popcount( words.back() ) );
    }

    [[ nodiscard ]] bool test( size_type const position ) const noexcept { return bits_.test( position ); }

    /// The number of set bits below `position`, a position of the set.
    [[ nodiscard ]] size_type rank( size_type const position ) const noexcept
    {
        BOOST_ASSERT_MSG( position < size(), "Bit position out of bounds" );
        auto const words{ bits_.words() };
        auto const word { position / bitset::word_bits };
        auto const mask { ( word_t{ 1 } << ( position % bitset::word_bits ) ) - 1 };
        return before( words, word ) + static_cast<size_type>( std::popcount( words[ word ] & mask ) );
    }

    /// The same if the bit at `position` is set, npos if it is clear.
    [[ nodiscard ]] size_type rank_if_set( size_type const position ) const noexcept { return test( position ) ? rank( position ) : npos; }

    /// The set itself, for example to visit its set bits.
    [[ nodiscard ]] bitset const & bits() const noexcept PSI_LIFETIMEBOUND { return bits_; }

    /// The memory of the words and the counts, including any held in reserve.
    [[ nodiscard ]] std::size_t allocated_bytes() const noexcept { return bits_.allocated_bytes(); }

    [[ nodiscard ]] bool operator==( ranked_bitset const & ) const noexcept = default;

private:
    using word_t = bitset::word_t;

    /// The number of set bits in the words before `word`.
    [[ nodiscard ]] static size_type before( std::span<word_t const> const words, std::size_t const word ) noexcept
    {
        return reinterpret_cast<size_type const *>( words.data() + words.size() )[ word ];
    }

    bitset bits_; // its capacity includes the counts
}; // class ranked_bitset

template <>
inline bool constexpr is_trivially_moveable<ranked_bitset>{ is_trivially_moveable<dynamic_bitset> };

PSI_WARNING_DISABLE_POP()

//------------------------------------------------------------------------------
} // namespace psi::vm
//------------------------------------------------------------------------------
