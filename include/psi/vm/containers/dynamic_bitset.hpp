////////////////////////////////////////////////////////////////////////////////
///
/// \file dynamic_bitset.hpp
/// ------------------------
///
/// A bit set whose number of bits is chosen at run time and whose words the
/// user can read:
///
///     dynamic_bitset seen( ids );               // `ids` clear bits
///     if ( !seen.test_and_set( id ) ) { ... }   // the first time `id` comes
///     for ( auto const id : seen.set_bits() ) { ... }
///     seen.from_block_range( words ); // fills the set a word at a time
///
/// `words()` shows the storage, for whoever works on whole words (popcounts per
/// word, vector instructions, serialization), which boost::dynamic_bitset does
/// not (https://github.com/boostorg/dynamic_bitset/issues/110).
///
/// The names are those of std::bitset where it has the operation. Unlike there
/// a position past the end is a precondition violation (an assertion), not an
/// exception.
///
/// Bit i is bit `i % word_bits` of word `i / word_bits`. The unused bits, those
/// of the last word past size(), are always clear: whoever reads the words need
/// not mask them.
///
/// Two threads may change bits of different words at the same time.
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

#include <psi/vm/containers/growth_policy.hpp>
#include <psi/vm/containers/is_trivially_moveable.hpp>

#include <psi/build/attributes.hpp>
#include <psi/build/disable_warnings.hpp>

#include <boost/config_ex.hpp>
#include <boost/assert.hpp>

#include <bit>
#include <concepts>
#include <cstddef>
#include <cstdint>
#include <iterator>
#include <limits>
#include <ranges>
#include <span>
#include <type_traits>
#include <utility>
//------------------------------------------------------------------------------
namespace psi::vm
{
//------------------------------------------------------------------------------

PSI_WARNING_DISABLE_PUSH()
PSI_WARNING_MSVC_DISABLE( 5030 ) // unrecognized attribute

namespace detail
{
    /// The positions of the set bits, ascending. The iterator keeps the bits of
    /// the current word it has not passed yet, so a step clears the lowest one
    /// and memory is read only for the next word.
    class set_bit_iterator
    {
        using word_t    = std::size_t;
        using size_type = std::uint32_t;

    public:
        using iterator_concept  = std::forward_iterator_tag;
        using iterator_category = std::input_iterator_tag; // operator* returns a value
        using value_type        = size_type;
        using difference_type   = std::ptrdiff_t;

        set_bit_iterator() noexcept = default;
        /// At the first set bit at or after `from`, which may be any position.
        explicit set_bit_iterator( std::span<word_t const> const words, size_type const from = 0 ) noexcept
            : p_word_{ words.data() + words.size() }, p_end_{ words.data() + words.size() }
        {
            auto const word{ from / word_bits };
            if ( word >= words.size() )
                return;
            p_word_     = words.data() + word;
            word_begin_ = from - from % word_bits;
            rest_       = *p_word_ & ( ~word_t{ 0 } << ( from % word_bits ) );
            skip_empty_words();
        }

        [[ nodiscard ]] size_type operator*() const noexcept
        {
            BOOST_ASSERT_MSG( rest_, "Dereferencing the end iterator" );
            return word_begin_ + static_cast<size_type>( std::countr_zero( rest_ ) );
        }

        set_bit_iterator & operator++(     ) noexcept { BOOST_ASSERT_MSG( rest_, "Moving iterator out of bounds" ); rest_ &= rest_ - 1; skip_empty_words(); return *this; }
        set_bit_iterator   operator++( int ) noexcept { auto const current{ *this }; ++*this; return current; }

        [[ nodiscard ]] friend bool operator==( set_bit_iterator const & left, set_bit_iterator const & right ) noexcept { return ( left.p_word_ == right.p_word_ ) && ( left.rest_ == right.rest_ ); }
        [[ nodiscard ]] friend bool operator==( set_bit_iterator const & it  , std::default_sentinel_t        ) noexcept { return it.rest_ == 0; }

        static constexpr size_type word_bits{ std::numeric_limits<word_t>::digits };

    private:
        void skip_empty_words() noexcept
        {
            while ( !rest_ )
            {
                if ( ++p_word_ == p_end_ )
                    return;
                word_begin_ += word_bits;
                rest_        = *p_word_;
            }
        }

        word_t const * p_word_    {};
        word_t const * p_end_     {};
        word_t         rest_      {}; // the bits of the current word not passed yet, zero only at the end
        size_type      word_begin_{}; // the position of the current word's first bit
    }; // class set_bit_iterator
} // namespace detail

////////////////////////////////////////////////////////////////////////////////
/// \class dynamic_bitset
///
/// The object is a pointer to the words, the number of bits and the number of
/// words there is memory for, both in 32 bits: 16 bytes in all where a pointer has
/// 64 bits. Positions have 32 bits too: a set holds up to 2^32 - 1 bits. The
/// memory comes from default_allocator.
///
/// Only the access to single bits and the walks over the set ones are inlined;
/// what runs over all words or changes their number is compiled once, in
/// src/containers/dynamic_bitset.cpp. Everything that allocates, resizes or
/// frees the memory is in the storage_ functions, named as in the storages of
/// the vectors; the rest sees only the words and the number of bits.
////////////////////////////////////////////////////////////////////////////////

class [[ nodiscard, clang::trivial_abi ]] dynamic_bitset
{
public:
    using word_t    = std::size_t;
    using size_type = std::uint32_t;

    using set_bit_iterator = detail::set_bit_iterator; // see set_bits()

    static constexpr size_type word_bits{ set_bit_iterator::word_bits };

    /// The number of words that hold `bits` bits.
    [[ nodiscard ]] static constexpr size_type words_for( size_type const bits ) noexcept
    {
        return static_cast<size_type>( ( std::uint64_t{ bits } + word_bits - 1 ) / word_bits ); // (64 bits: the sum can exceed 32)
    }

    dynamic_bitset() noexcept = default;
    /// `bits` bits, all of them clear or all of them set
    explicit dynamic_bitset( size_type bits, bool value = false ) PSI_NOEXCEPT_EXCEPT_BADALLOC;

    // As the vectors do: no silent narrowing of a number of bits (see narrowing_size).
    explicit dynamic_bitset( narrowing_size<size_type> auto, auto && ... ) = delete;
    void resize( narrowing_size<size_type> auto ) = delete;

    /// The copy has no memory in reserve, a moved from set is empty.
    dynamic_bitset( dynamic_bitset const & ) PSI_NOEXCEPT_EXCEPT_BADALLOC;
    dynamic_bitset( dynamic_bitset && other ) noexcept
        : p_words_{ std::exchange( other.p_words_, nullptr ) }, size_{ std::exchange( other.size_, 0U ) }, capacity_{ std::exchange( other.capacity_, 0U ) } {}
    /// Copies or moves: `other` is made by the constructor that fits.
    dynamic_bitset & operator=( dynamic_bitset other ) noexcept
    {
        std::swap( p_words_ , other.p_words_  );
        std::swap( size_    , other.size_     );
        std::swap( capacity_, other.capacity_ );
        return *this;
    }

    ~dynamic_bitset() noexcept
    {
        if ( p_words_ )
            storage_free();
    }

    /// The number of bits, set or not.
    [[ nodiscard, gnu::pure ]] size_type size() const noexcept { return size_; }

    /// The bits below both sizes keep their value, added ones are clear. Growth
    /// is geometric, so that adding a few bits at a time is cheap. The memory of
    /// removed bits is kept. If there is no memory the set stays as it was.
    void resize( size_type bits ) PSI_NOEXCEPT_EXCEPT_BADALLOC;

    void set  ( size_type const position ) noexcept { word_of( position ) |=  bit( position ); }
    void reset( size_type const position ) noexcept { word_of( position ) &= ~bit( position ); }
    /// Clears every bit, the size stays.
    void reset() noexcept;

    /// Overwrites whole words: word `first_word + i` of the set becomes
    /// `words[ i ]`, the others and the size stay. As with
    /// boost::from_block_range the words must fit in the set. Bits of the last
    /// word past size() are cleared. A set can so be filled a part at a time,
    /// with no buffer for all of its words. `words` must not be a part of this
    /// set's own.
    void from_block_range( std::span<word_t const> words, size_type first_word = 0 ) noexcept;

    // (test() is not gnu::pure: the optimizer could then move the call ahead of
    // the caller's own check of the position)
    [[ nodiscard ]] bool test( size_type const position ) const noexcept { return ( word_of( position ) & bit( position ) ) != 0; }
    /// Sets the bit and returns what it was before: false if it is newly set.
    bool test_and_set( size_type const position ) noexcept
    {
        auto &     word{ word_of( position ) };
        auto const mask{ bit    ( position ) };
        auto const before{ ( word & mask ) != 0 };
        word |= mask;
        return before;
    }

    /// The number of set bits. Counts them, it is not stored.
    [[ nodiscard, gnu::pure ]] size_type count() const noexcept;
    [[ nodiscard, gnu::pure ]] bool      any  () const noexcept;
    [[ nodiscard, gnu::pure ]] bool      none () const noexcept { return !any(); }

    /// The first set bit at or after `from`, size() if there is none. `from`
    /// may be anything, so the next set bit after `position` is
    /// `find_first( position + 1 )`. To visit all of them set_bits() and
    /// for_each_set_bit() are cheaper.
    [[ nodiscard, gnu::pure ]] size_type find_first( size_type from = 0 ) const noexcept;

    /// The positions of the set bits at or after `from` (all of them by
    /// default), ascending, as a forward range. Bits may change during the walk,
    /// with the effect that for_each_set_bit() describes. The range holds
    /// pointers to the words: resizing, moving or destroying the set ends it.
    [[ nodiscard ]] auto set_bits( size_type const from = 0 ) const noexcept PSI_LIFETIMEBOUND
    {
        return std::ranges::subrange{ set_bit_iterator{ words(), from }, std::default_sentinel };
    }

    /// Calls `f( position )` for every set bit, ascending. `f` may change bits
    /// of this set, but not its size: a change at or below its position has no
    /// effect on the walk, a change of a higher bit may or may not be seen.
    template <typename F>
    requires std::invocable<F &, size_type>
    void for_each_set_bit( F && f ) const noexcept( std::is_nothrow_invocable_v<F &, size_type> )
    {
        size_type word_begin{ 0 };
        for ( auto rest : words() )
        {
            for ( ; rest; rest &= rest - 1 )
                f( word_begin + static_cast<size_type>( std::countr_zero( rest ) ) );
            word_begin += word_bits;
        }
    }

    /// The storage, read only so that the unused bits stay clear.
    [[ nodiscard, gnu::pure ]] std::span<word_t const> words() const noexcept PSI_LIFETIMEBOUND { return { p_words_, words_for( size_ ) }; }

    /// The memory of the words, including any held in reserve.
    [[ nodiscard ]] std::size_t allocated_bytes() const noexcept { return std::size_t{ capacity_ } * sizeof( word_t ); }

    /// The same number of bits with the same values.
    [[ nodiscard ]] bool operator==( dynamic_bitset const & ) const noexcept;

private:
    friend class ranked_bitset; // keeps its counts in the memory behind the words

    [[ gnu::const ]] static constexpr word_t bit( size_type const position ) noexcept { return word_t{ 1 } << ( position % word_bits ); }

    [[ nodiscard ]] word_t & word_of( size_type const position ) const noexcept // (const for test(); private, so no const set is changed)
    {
        BOOST_ASSERT_MSG( position < size_, "Bit position out of bounds" );
        return p_words_[ position / word_bits ];
    }

    void clear_unused_bits() noexcept;

    /// Makes room for that many words, the size stays.
    void storage_reserve( size_type words ) PSI_NOEXCEPT_EXCEPT_BADALLOC;
    void storage_free   (                 ) noexcept;

    word_t *  p_words_ { nullptr };
    size_type size_    { 0 }; // in bits
    size_type capacity_{ 0 }; // in words
}; // class dynamic_bitset

static_assert( sizeof( void * ) != 8 || sizeof( dynamic_bitset ) == 16 );

template <>
inline bool constexpr is_trivially_moveable<dynamic_bitset>{ true };

PSI_WARNING_DISABLE_POP()

//------------------------------------------------------------------------------
} // namespace psi::vm
//------------------------------------------------------------------------------
