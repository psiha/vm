#include <psi/vm/containers/dynamic_bitset.hpp>

#include <gtest/gtest.h>

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <iterator>
#include <limits>
#include <new>
#include <random>
#include <ranges>
#include <type_traits>
#include <utility>
#include <vector>
//------------------------------------------------------------------------------
namespace psi::vm
{
//------------------------------------------------------------------------------

namespace
{
    using set_t  = dynamic_bitset;
    using word_t = set_t::word_t;
    using pos_t  = set_t::size_type;

    constexpr pos_t word_bits{ set_t::word_bits };

    // none, less than a word, whole words, and a bit around each of those
    constexpr pos_t sizes[]{ 0, 1, 5, word_bits - 1, word_bits, word_bits + 1, 2 * word_bits - 1, 2 * word_bits, 3 * word_bits + 7 };

    word_t unused_bits( set_t const & set )
    {
        auto const used{ set.size() % word_bits };
        return used ? set.words().back() >> used : word_t{ 0 };
    }

    template <typename Size>
    concept can_be_sized_with = requires( set_t set, Size const bits ) { set.resize( bits ); set_t( bits ); };
} // anonymous namespace

TEST( dynamic_bitset, a_new_set_has_all_bits_clear_or_all_set )
{
    set_t const empty;
    EXPECT_EQ  ( empty.size(), 0U );
    EXPECT_TRUE( empty.words().empty() );

    for ( auto const bits : sizes )
    {
        set_t const clear( bits );
        EXPECT_EQ  ( clear.size (), bits );
        EXPECT_EQ  ( clear.count(), 0U   );
        EXPECT_TRUE( clear.none ()       );
        EXPECT_FALSE( clear.any ()       );
        EXPECT_EQ  ( clear.words().size(), ( bits + word_bits - 1 ) / word_bits );
        EXPECT_EQ  ( clear.words().size(), set_t::words_for( bits ) );

        set_t const full( bits, true );
        EXPECT_EQ( full.size (), bits      );
        EXPECT_EQ( full.count(), bits      );
        EXPECT_EQ( full.any  (), bits != 0 );
        EXPECT_EQ( full.none (), bits == 0 );
        EXPECT_EQ( unused_bits( full ), 0U );
    }
}

TEST( dynamic_bitset, one_bit_at_a_time )
{
    for ( auto const bits : sizes )
    {
        set_t set( bits );
        for ( pos_t i{ 0 }; i < bits; ++i )
        {
            EXPECT_FALSE( set.test( i ) );
            set.set( i );
            EXPECT_TRUE ( set.test( i ) );
            EXPECT_EQ   ( set.count(), 1U );
            EXPECT_EQ   ( set.find_first(), i );
            EXPECT_EQ   ( set.words()[ i / word_bits ], word_t{ 1 } << ( i % word_bits ) );
            set.reset( i );
            EXPECT_TRUE ( set.none() );
            EXPECT_FALSE( set.test_and_set( i ) ) << "newly set";
            EXPECT_TRUE ( set.test_and_set( i ) ) << "set before";
            EXPECT_TRUE ( set.test( i ) );
            set.reset();
            EXPECT_TRUE ( set.none() );
            EXPECT_EQ   ( set.size(), bits );
        }
    }
}

TEST( dynamic_bitset, filled_from_whole_words )
{
    auto constexpr ones{ ~word_t{ 0 } };
    for ( auto const bits : sizes )
    {
        std::vector<word_t> words( set_t::words_for( bits ) );
        std::mt19937_64 rng{ bits };
        for ( auto & word : words )
            word = static_cast<word_t>( rng() );

        set_t expected( bits );
        for ( pos_t i{ 0 }; i < bits; ++i )
        {
            if ( ( words[ i / word_bits ] >> ( i % word_bits ) ) & 1 )
                expected.set( i );
        }

        // all at once, over what was there before, in the same memory
        set_t set( bits, true );
        auto const * const memory{ set.words().data() };
        set.from_block_range( words );
        EXPECT_EQ( set, expected ) << bits;
        EXPECT_EQ( set.size(), bits );
        EXPECT_EQ( set.words().data(), memory );
        EXPECT_EQ( unused_bits( set ), 0U );

        // a word at a time, the last one first
        set_t piecewise( bits );
        for ( auto i{ static_cast<pos_t>( words.size() ) }; i-- != 0; )
            piecewise.from_block_range( { &words[ i ], 1 }, i );
        EXPECT_EQ( piecewise, expected ) << bits;
    }

    // the words around those given stay, unused bits of the source do not get in
    set_t set( 2 * word_bits + 3, true );
    word_t const zero{ 0 };
    set.from_block_range( { &zero, 1 }, 1 );
    EXPECT_EQ( set.words()[ 0 ], ones );
    EXPECT_EQ( set.words()[ 1 ], 0U   );
    EXPECT_EQ( set.words()[ 2 ], 7U   );
    set.from_block_range( { &ones, 1 }, 2 );
    EXPECT_EQ( set.words()[ 2 ], 7U );
    set.from_block_range( {}, 3 );
    EXPECT_EQ( set.count(), word_bits + 3 );

    set_t empty;
    empty.from_block_range( {} );
    EXPECT_EQ( empty, set_t{} );
}

TEST( dynamic_bitset, resize_keeps_the_bits_below_and_adds_clear_ones )
{
    for ( auto const from : sizes )
    {
        for ( auto const to : sizes )
        {
            set_t set( from, true );
            set.resize( to );
            EXPECT_EQ( set.size        (), to                     );
            EXPECT_EQ( set.count       (), std::min( from, to )   );
            EXPECT_EQ( set.words().size(), set_t::words_for( to ) );
            EXPECT_EQ( unused_bits( set ), 0U );
            // what was cut off does not come back
            set.resize( from );
            EXPECT_EQ( set.count(), std::min( from, to ) );
        }
    }
}

TEST( dynamic_bitset, every_way_to_visit_the_set_bits_agrees )
{
    static_assert( std::ranges::forward_range<decltype( std::declval<set_t const &>().set_bits() )> );
    static_assert( std::ranges::view         <decltype( std::declval<set_t const &>().set_bits() )> );

    std::mt19937 rng{ 20261228 };
    for ( auto const bits : sizes )
    {
        // about one in 1, 2, 8 and 100 bits (the last leaves whole words empty), then none
        for ( auto const one_in : { 1U, 2U, 8U, 100U, ~0U } )
        {
            set_t              set( bits );
            std::vector<pos_t> expected;
            for ( pos_t i{ 0 }; i < bits; ++i )
            {
                if ( rng() % one_in == 0 && one_in != ~0U )
                {
                    set.set( i );
                    expected.push_back( i );
                }
            }
            EXPECT_EQ( set.count(), expected.size() );

            EXPECT_TRUE( std::ranges::equal( set.set_bits(), expected ) );

            std::vector<pos_t> visited;
            set.for_each_set_bit( [ & ]( pos_t const i ) { visited.push_back( i ); } );
            EXPECT_EQ( visited, expected );

            for ( pos_t from{ 0 }; from <= bits + 2 * word_bits; ++from )
            {
                auto const next{ std::ranges::lower_bound( expected, from ) };
                EXPECT_EQ( set.find_first( from ), next == expected.end() ? bits : *next );
                EXPECT_TRUE( std::ranges::equal( set.set_bits( from ), std::ranges::subrange( next, expected.end() ) ) ) << from;
            }
        }
    }
}

TEST( dynamic_bitset, the_set_bits_can_be_visited_again_from_a_copied_iterator )
{
    set_t set( 2 * word_bits + 1 );
    set.set( 3 );
    set.set( 2 * word_bits );

    auto it{ std::ranges::begin( set.set_bits() ) };
    auto const first{ it++ };
    EXPECT_EQ( *first, 3U );
    EXPECT_EQ( *it   , 2 * word_bits );
    EXPECT_NE( first, it );
    auto again{ first };
    EXPECT_EQ( ++again, it );
    EXPECT_NE( it, std::default_sentinel );
    EXPECT_EQ( ++it, std::default_sentinel );
    EXPECT_EQ( it, std::ranges::begin( set.set_bits( set.size() + word_bits ) ) ) << "there is one end";
}

TEST( dynamic_bitset, the_visitor_may_clear_the_bit_it_is_given )
{
    set_t set( 2 * word_bits + 5, true );
    std::uint32_t visited{ 0 };
    set.for_each_set_bit( [ & ]( pos_t const i ) { set.reset( i ); ++visited; } );
    EXPECT_EQ( visited, 2 * word_bits + 5 );
    EXPECT_TRUE( set.none() );
}

TEST( dynamic_bitset, bits_already_visited_may_change_during_a_walk )
{
    auto const bits{ static_cast<pos_t>( 2 * word_bits + 5 ) };
    set_t set( bits );
    for ( pos_t i{ 1 }; i < bits; i += 2 )
        set.set( i );
    auto const expected{ set.count() };
    std::uint32_t visited{ 0 };
    for ( auto const i : set.set_bits() )
    {
        set.reset( i     );
        set.set  ( i - 1 );
        ++visited;
    }
    EXPECT_EQ( visited, expected );
    EXPECT_EQ( set.count(), expected );
    EXPECT_EQ( set.find_first(), 0U );
    EXPECT_EQ( set.find_first( bits - 2 ), bits );
}

TEST( dynamic_bitset, equal_means_the_same_size_and_the_same_bits )
{
    set_t       left ( word_bits + 3 );
    set_t       right( word_bits + 3 );
    EXPECT_EQ( left, right );
    left.set( word_bits );
    EXPECT_NE( left, right );
    right.set( word_bits );
    EXPECT_EQ( left, right );
    right.resize( word_bits + 4 );
    EXPECT_NE( left, right ) << "the same words, another number of bits";
}

TEST( dynamic_bitset, a_copy_is_equal_and_independent )
{
    for ( auto const bits : sizes )
    {
        set_t       source( bits, true );
        set_t const copy( source );
        EXPECT_EQ( copy, source );
        if ( bits )
        {
            source.reset( bits - 1 );
            EXPECT_TRUE( copy.test( bits - 1 ) );
        }

        set_t assigned( 7 );
        assigned = copy;
        EXPECT_EQ( assigned, copy );
        assigned = static_cast<set_t const &>( assigned );
        EXPECT_EQ( assigned, copy ) << "assigned to itself";
    }
}

TEST( dynamic_bitset, a_set_without_bits_holds_no_memory )
{
    set_t const empty;
    set_t const copy( empty );
    EXPECT_EQ( empty      .allocated_bytes(), 0U );
    EXPECT_EQ( copy       .allocated_bytes(), 0U );
    EXPECT_EQ( set_t( 0 ) .allocated_bytes(), 0U );
    EXPECT_EQ( copy, empty );
    EXPECT_EQ( copy.find_first(), 0U );
    EXPECT_TRUE( copy.set_bits().empty() );

    set_t set;
    set.reset();
    set.resize( 0 );
    set = copy;
    EXPECT_EQ( set, empty );
}

TEST( dynamic_bitset, growth_a_bit_at_a_time_is_geometric )
{
    auto constexpr bits{ 10'000 * word_bits };
    set_t       set;
    auto        reallocations{ 0 };
    std::size_t capacity     { 0 };
    for ( pos_t i{ 0 }; i < bits; ++i )
    {
        set.resize( i + 1 );
        if ( i % 3 == 0 )
            set.set( i );
        if ( set.allocated_bytes() != capacity )
        {
            capacity = set.allocated_bytes();
            ++reallocations;
        }
    }
    EXPECT_LT( reallocations, 40 );
    EXPECT_EQ( set.count(), ( bits + 2 ) / 3 );

    // a copy takes only what it needs, removed bits keep their memory
    EXPECT_LE( set_t( set ).allocated_bytes(), capacity );
    set.resize( 1 );
    EXPECT_EQ( set.allocated_bytes(), capacity );
    EXPECT_EQ( set.count(), 1U );
}

TEST( dynamic_bitset, a_moved_from_set_is_empty_and_usable )
{
    set_t source( word_bits + 1, true );
    set_t target( std::move( source ) );
    EXPECT_EQ( target.count(), word_bits + 1 );
    EXPECT_EQ( source, set_t{} );
    source.resize( 7 );
    EXPECT_TRUE( source.none() );
    source = std::move( target );
    EXPECT_EQ( source.count(), word_bits + 1 );
    EXPECT_EQ( target, set_t{} );

    // (a move takes the memory along)
    auto const * const words{ source.words().data() };
    auto & itself{ source };
    source = std::move( itself );
    EXPECT_EQ( source.words().data(), words );
    EXPECT_EQ( source.count(), word_bits + 1 );
}

TEST( dynamic_bitset, a_number_of_bits_is_not_narrowed_silently )
{
    static_assert(  can_be_sized_with<std::uint32_t> );
    static_assert( !can_be_sized_with<std::uint64_t> );
}

TEST( dynamic_bitset, the_number_of_words_does_not_wrap_for_the_most_bits )
{
    auto constexpr most{ std::numeric_limits<pos_t>::max() };
    static_assert( set_t::words_for( 0                    ) == 0                    );
    static_assert( set_t::words_for( 1                    ) == 1                    );
    static_assert( set_t::words_for( word_bits            ) == 1                    );
    static_assert( set_t::words_for( word_bits + 1        ) == 2                    );
    static_assert( set_t::words_for( most - word_bits + 1 ) == most / word_bits     );
    static_assert( set_t::words_for( most - word_bits + 2 ) == most / word_bits + 1 );
    static_assert( set_t::words_for( most                 ) == most / word_bits + 1 );
}

TEST( dynamic_bitset, holds_the_most_bits )
{
    auto constexpr most{ std::numeric_limits<pos_t>::max() };
    set_t set( most - word_bits );
    set.resize( most ); // half as much again would be more words than any set can have
    EXPECT_EQ( set.words().size(), std::size_t{ most / word_bits } + 1 );
    EXPECT_LT( set.allocated_bytes(), std::size_t{ most / 8 } + 65536 );
    set.set( 0        );
    set.set( most - 1 );
    EXPECT_EQ( set.find_first( 1    ), most - 1 );
    EXPECT_EQ( set.find_first( most ), most     );
    EXPECT_TRUE( std::ranges::equal( set.set_bits(), std::vector<pos_t>{ 0, most - 1 } ) );
}

TEST( dynamic_bitset, moves_as_plain_bytes )
{
    static_assert( is_trivially_moveable<set_t> );
    static_assert( std::is_nothrow_move_constructible_v<set_t> && std::is_nothrow_move_assignable_v<set_t> && std::is_nothrow_swappable_v<set_t> );
    static_assert( sizeof( set_t ) == sizeof( void * ) + 2 * sizeof( pos_t ) );

    alignas( set_t ) std::byte from[ sizeof( set_t ) ], to[ sizeof( set_t ) ];
    ::new ( from ) set_t( word_bits + 1, true );
    std::memcpy( to, from, sizeof( to ) );
    auto & moved{ *std::launder( reinterpret_cast<set_t *>( to ) ) };
    EXPECT_EQ( moved.count(), word_bits + 1 );
    moved.~set_t();
}

//------------------------------------------------------------------------------
} // namespace psi::vm
//------------------------------------------------------------------------------
