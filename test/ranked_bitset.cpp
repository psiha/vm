#include <psi/vm/containers/ranked_bitset.hpp>

#include <gtest/gtest.h>

#include <cstdint>
#include <random>
#include <type_traits>
#include <utility>
//------------------------------------------------------------------------------
namespace psi::vm
{
//------------------------------------------------------------------------------

TEST( ranked_bitset, an_empty_one_has_no_bits )
{
    ranked_bitset const none;
    EXPECT_EQ( none.size (), 0U );
    EXPECT_EQ( none.count(), 0U );
    EXPECT_EQ( none.allocated_bytes(), 0U );
    EXPECT_EQ( none, ranked_bitset{ dynamic_bitset{} } );
}

TEST( ranked_bitset, the_rank_is_the_number_of_set_bits_below )
{
    std::mt19937 rng{ 20261228 };
    for ( auto const bits : { 1U, 31U, 32U, 33U, 63U, 64U, 65U, 640U, 1000U } )
    {
        // all bits, about one in 2, 8 and 100 (the last leaves whole words empty), then none
        for ( auto const one_in : { 1U, 2U, 8U, 100U, ~0U } )
        {
            dynamic_bitset set( bits );
            for ( auto i{ 0U }; i < bits; ++i )
            {
                if ( rng() % one_in == 0 && one_in != ~0U )
                    set.set( i );
            }
            auto          const same{ set };
            ranked_bitset const ranked{ std::move( set ) };
            EXPECT_EQ( ranked.size (), bits         );
            EXPECT_EQ( ranked.count(), same.count() );
            EXPECT_EQ( ranked.bits (), same         );
            auto below{ 0U };
            for ( auto i{ 0U }; i < bits; ++i )
            {
                ASSERT_EQ( ranked.test       ( i ), same.test( i )                              ) << i;
                ASSERT_EQ( ranked.rank       ( i ), below                                       ) << i;
                ASSERT_EQ( ranked.rank_if_set( i ), same.test( i ) ? below : ranked_bitset::npos ) << i;
                below += same.test( i );
            }
            EXPECT_LE( bits / 8 + bits / 16, ranked.allocated_bytes() );
        }
    }
}

TEST( ranked_bitset, equal_means_the_same_bits )
{
    auto const with_bit{ []( std::uint32_t const position )
    {
        dynamic_bitset set( 70 );
        set.set( position );
        return ranked_bitset{ std::move( set ) };
    } };
    EXPECT_EQ( with_bit( 3 ), with_bit( 3  ) );
    EXPECT_NE( with_bit( 3 ), with_bit( 69 ) );
}

TEST( ranked_bitset, a_copy_has_the_same_bits_and_ranks )
{
    ranked_bitset const source{ dynamic_bitset( 130, true ) };
    ranked_bitset       target{ dynamic_bitset( 7         ) };
    target = source;
    EXPECT_EQ( target, source );
    EXPECT_EQ( target.rank( 129 ), 129U );
    target = static_cast<ranked_bitset const &>( target );
    EXPECT_EQ( target, source );
    static_assert( std::is_nothrow_move_constructible_v<ranked_bitset> && std::is_nothrow_move_assignable_v<ranked_bitset> );
}

TEST( ranked_bitset, a_moved_from_one_is_empty )
{
    ranked_bitset       source{ dynamic_bitset( 130, true ) };
    ranked_bitset const target{ std::move( source ) };
    EXPECT_EQ( target.count(), 130U );
    EXPECT_EQ( source, ranked_bitset{} );
    EXPECT_EQ( source.count(), 0U );
}

TEST( ranked_bitset, takes_over_a_set_with_memory_in_reserve )
{
    dynamic_bitset set( 10'000, true );
    set.resize( 130 );
    auto const * const words{ set.words().data() };
    ranked_bitset const ranked{ std::move( set ) };
    EXPECT_EQ( ranked.bits().words().data(), words ) << "the counts fit into it";
    EXPECT_EQ( ranked.count(), 130U );
    EXPECT_EQ( ranked.rank ( 129 ), 129U );
    EXPECT_EQ( set, dynamic_bitset{} );
}

static_assert( sizeof( ranked_bitset ) == sizeof( dynamic_bitset ) );
static_assert( is_trivially_moveable<ranked_bitset> );

//------------------------------------------------------------------------------
} // namespace psi::vm
//------------------------------------------------------------------------------
