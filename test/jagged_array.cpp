#include <psi/vm/containers/heap_vector.hpp>
#include <psi/vm/containers/jagged_array.hpp>

#include <gtest/gtest.h>

#include <algorithm>
#include <cstdint>
#include <random>
#include <ranges>
#include <stdexcept>
#include <string>
#include <tuple>
#include <type_traits>
#include <utility>
#include <vector>
//------------------------------------------------------------------------------
namespace psi::vm
{
//------------------------------------------------------------------------------

namespace
{
    using value_t   = std::uint32_t;
    using reference = std::vector<std::vector<value_t>>;
    using values_t  = heap_vector<value_t      , std::uint32_t>;
    using offsets_t = heap_vector<std::uint32_t, std::uint32_t>;

    template <typename RowSize>
    class jagged_array_typed : public testing::Test
    {
    protected:
        using array_t  =        jagged_array<value_t, RowSize>;
        using sorted_t = sorted_jagged_array<value_t, RowSize>;

        static array_t built( reference const & rows )
        {
            typename array_t::builder builder;
            for ( auto const & row : rows )
            {
                builder.append_range( row );
                builder.end_row();
            }
            return std::move( builder ).build();
        }
        static sorted_t built_sorted( reference const & rows ) { return sorted_t{ built( rows ) }; }
    };

    using row_sizes = testing::Types<std::uint32_t, std::uint16_t>;

    /// Rows of 0 to 11 ascending values.
    reference random_ascending_rows( std::mt19937 & rng, std::uint32_t const rows )
    {
        reference result( rows );
        for ( auto & row : result )
        {
            auto value{ static_cast<value_t>( rng() % 5 ) };
            for ( auto count{ rng() % 12 }; count; --count )
            {
                row.push_back( value );
                value += static_cast<value_t>( 1 + rng() % 4 );
            }
        }
        return result;
    }
} // anonymous namespace

TYPED_TEST_SUITE( jagged_array_typed, row_sizes );

TYPED_TEST( jagged_array_typed, no_rows_is_one_state_without_memory )
{
    using array_t = typename TestFixture::array_t;
    array_t const none;
    EXPECT_TRUE( none.empty() );
    EXPECT_EQ  ( none.size(), 0U );
    EXPECT_TRUE( none.values().empty() );
    EXPECT_EQ  ( none.allocated_bytes(), 0U );
    EXPECT_EQ  ( typename array_t::builder{}.build(), none );
    EXPECT_EQ  ( array_t( values_t{}, offsets_t{}     ), none );
    EXPECT_EQ  ( array_t( values_t{}, offsets_t{ 0U } ), none );
}

TYPED_TEST( jagged_array_typed, rows_in_any_order_read_as_they_were_written )
{
    using array_t = typename TestFixture::array_t;
    reference const rows{ { 9, 4, 1 }, {}, { 5, 5, 5 }, { 3, 7, 3, 2 }, { 0 }, {} };

    typename array_t::builder by_value;
    by_value.reserve( 6, 11 );
    values_t  values ;
    offsets_t offsets;
    for ( auto const & row : rows )
    {
        for ( auto const value : row )
            by_value.push_back( value );
        by_value.end_row();
        offsets.push_back( values.size() );
        values .append_range( row );
    }
    offsets.push_back( values.size() );

    auto const array{ this->built( rows ) };
    EXPECT_EQ( std::move( by_value ).build(), array );
    EXPECT_EQ( array_t( std::move( values ), std::move( offsets ) ), array );
    ASSERT_EQ( array.size(), rows.size() );
    EXPECT_EQ( array.values().size(), 11U );
    EXPECT_EQ( array.values()[ 5 ], 5U );
    for ( auto row{ 0U }; row < array.size(); ++row )
        EXPECT_TRUE( std::ranges::equal( array[ row ], rows[ row ] ) ) << row;
}

TYPED_TEST( jagged_array_typed, one_row_can_be_appended_in_pieces )
{
    typename TestFixture::array_t::builder builder;
    builder.push_back   ( 1 );
    builder.append_range( std::vector<value_t>{ 4, 6 } );
    builder.push_back   ( 8 );
    builder.end_row();
    EXPECT_EQ( std::move( builder ).build(), this->built( { { 1, 4, 6, 8 } } ) );
}

TYPED_TEST( jagged_array_typed, equal_means_the_same_values_in_the_same_rows )
{
    auto const array{ this->built( { { 1, 2 }, { 5 } } ) };
    auto const copy { array };
    EXPECT_EQ( copy, array );
    EXPECT_NE( copy, this->built( { { 1, 2 }, { 6 }     } ) );
    EXPECT_NE( copy, this->built( { { 1 }   , { 2, 5 }  } ) );
    EXPECT_NE( copy, this->built( { { 1, 2 }, { 5 }, {} } ) );
}

TYPED_TEST( jagged_array_typed, moving_keeps_the_values_in_place_and_leaves_no_rows )
{
    using array_t = typename TestFixture::array_t;
    auto       source{ this->built( { { 1, 2 }, {}, { 5 } } ) };
    auto const row   { source[ 0 ] };
    array_t    target{ std::move( source ) };
    EXPECT_EQ( target[ 0 ].data(), row.data() );
    EXPECT_EQ( target.size(), 3U );
    EXPECT_EQ( source, array_t{} );
    source = std::move( target );
    EXPECT_EQ( source[ 0 ].data(), row.data() );
    EXPECT_EQ( target, array_t{} );

    auto & itself{ source };
    source = std::move( itself );
    EXPECT_EQ( source, this->built( { { 1, 2 }, {}, { 5 } } ) );
}

// Rows of 0 to 5 values at every place of a group of four rows, and groups of
// empty rows: std::uint16_t row sizes are stored in groups of four.
TYPED_TEST( jagged_array_typed, positions_follow_from_the_lengths_of_the_rows )
{
    reference rows( 61 );
    value_t   next{ 0 };
    for ( auto row{ 0U }; row < rows.size(); ++row )
    {
        auto const count{ ( row / 4 ) % 3 == 1 ? 0U : ( row * 7 ) % 6 };
        for ( auto i{ 0U }; i < count; ++i )
            rows[ row ].push_back( next++ );
    }
    auto const array{ this->built( rows ) };
    ASSERT_EQ( array.size(), rows.size() );
    auto position{ 0U };
    for ( auto row{ 0U }; row < array.size(); ++row )
    {
        auto const size{ static_cast<std::uint32_t>( rows[ row ].size() ) };
        EXPECT_EQ( array.row_begin( row ), position        ) << row;
        EXPECT_EQ( array.row_size ( row ), size            ) << row;
        EXPECT_EQ( array.row_end  ( row ), position + size ) << row;
        EXPECT_TRUE( std::ranges::equal( array[ row ], rows[ row ] ) ) << row;
        for ( auto const end{ position + size }; position < end; ++position )
            EXPECT_EQ( array.row_of( position ), row ) << position;
    }
    EXPECT_EQ( array.values().size(), position );
}

TYPED_TEST( jagged_array_typed, searches_in_a_sorted_row_match_the_standard_ones )
{
    using sorted_t = typename TestFixture::sorted_t;
    std::mt19937 rng{ 7 };
    for ( auto round{ 0U }; round < 20; ++round )
    {
        auto const rows { random_ascending_rows( rng, static_cast<std::uint32_t>( 1 + rng() % 30 ) ) };
        auto const array{ this->built_sorted( rows ) };
        ASSERT_EQ( array.size(), rows.size() );
        for ( auto row{ 0U }; row < array.size(); ++row )
        {
            EXPECT_TRUE( array[ row ].is_sorted() && array[ row ].is_unique() );
            EXPECT_TRUE( std::ranges::equal( array[ row ], rows[ row ] ) );
            for ( value_t value{ 0 }; value < 70; ++value )
            {
                auto const expected{ array.row_begin( row ) + static_cast<std::uint32_t>( std::ranges::lower_bound( rows[ row ], value ) - rows[ row ].begin() ) };
                auto const held    { std::ranges::binary_search( rows[ row ], value ) };
                ASSERT_EQ( array.lower_bound( row, value ), expected                         ) << row << ' ' << value;
                EXPECT_EQ( array.find       ( row, value ), held ? expected : sorted_t::npos ) << row << ' ' << value;
                EXPECT_EQ( array.contains   ( row, value ), held                             ) << row << ' ' << value;
            }
        }
    }
}

TYPED_TEST( jagged_array_typed, a_sorted_one_takes_the_rows_over_and_reads_as_a_jagged_array )
{
    using sorted_t = typename TestFixture::sorted_t;
    auto           array  { this->built( { { 7 }, {}, { 2, 3 } } ) }; // a row may start below the end of the one before it
    auto const     same   { array };
    auto const *   p_first{ array.values().data() };
    sorted_t const sorted { std::move( array ) };
    EXPECT_EQ( sorted.values().data(), p_first );
    EXPECT_EQ( static_cast<typename TestFixture::array_t const &>( sorted ), same );
    static_assert( sizeof( sorted ) == sizeof( array ) );
}

#ifndef NDEBUG
TYPED_TEST( jagged_array_typed, a_sorted_one_asserts_that_the_rows_are_sorted_and_unique )
{
    GTEST_FLAG_SET( death_test_style, "threadsafe" );
    EXPECT_DEATH( std::ignore = this->built_sorted( { { 1 }, { 1, 3, 2 } } ), "sorted and unique" );
    EXPECT_DEATH( std::ignore = this->built_sorted( { { 1 }, { 1, 3, 3 } } ), "sorted and unique" );
}
#endif

TEST( jagged_array, a_row_too_long_for_its_size_type_is_a_length_error )
{
    auto const build{ []<typename RowSize>( std::type_identity<RowSize>, value_t const length )
    {
        typename jagged_array<value_t, RowSize>::builder builder;
        builder.push_back( 3 );
        builder.end_row();
        for ( value_t i{ 0 }; i < length; ++i )
            builder.push_back( i );
        builder.end_row();
        builder.end_row();
        return std::move( builder ).build();
    } };
    std::type_identity<std::uint16_t> constexpr narrow{};
    std::type_identity<std::uint32_t> constexpr wide  {};

    static_assert( jagged_array<value_t, std::uint16_t>::max_row_size == 65535U );
    static_assert( !std::is_nothrow_constructible_v<jagged_array<value_t, std::uint16_t>, values_t, offsets_t> );
    static_assert(  std::is_nothrow_constructible_v<jagged_array<value_t, std::uint32_t>, values_t, offsets_t> );

    auto const longest{ build( narrow, 65535 ) };
    EXPECT_EQ( longest.row_size ( 1     ), 65535U );
    EXPECT_EQ( longest.row_begin( 2     ), 65536U );
    EXPECT_EQ( longest.row_of   ( 65535 ), 1U     );
    EXPECT_THROW( std::ignore = build( narrow, 65536 ), std::length_error );
    EXPECT_EQ( build( wide, 70000 ).row_size( 1 ), 70000U );
}

TEST( jagged_array, holds_values_that_are_not_trivial )
{
    jagged_array<std::string>::builder builder;
    builder.push_back( "a string that is too long to be stored in place" );
    builder.push_back( "b" );
    builder.end_row();
    auto const array{ std::move( builder ).build() };
    auto const copy { array };
    EXPECT_EQ( copy, array );
    EXPECT_EQ( sorted_jagged_array{ jagged_array{ copy } }.find( 0, "b" ), 1U );
}

TYPED_TEST( jagged_array_typed, an_assignment_that_throws_leaves_the_array_as_it_was )
{
    struct limited_copies
    {
        limited_copies( int const initial, int & copies ) noexcept : value{ initial }, p_copies{ &copies } {}
        limited_copies( limited_copies const & other ) : value{ other.value }, p_copies{ other.p_copies }
        {
            if ( ( *p_copies )-- == 0 )
                throw std::runtime_error{ "no copy left" };
        }
        limited_copies( limited_copies && ) noexcept = default;
        limited_copies & operator=( limited_copies const & ) = default;
        limited_copies & operator=( limited_copies && ) noexcept = default;

        int   value;
        int * p_copies;
    };
    using array_t = jagged_array<limited_copies, TypeParam>;
    static_assert( std::is_nothrow_move_constructible_v<array_t> && std::is_nothrow_move_assignable_v<array_t> );

    auto copies{ 100 };
    auto const with_rows{ [ & ]( int const rows )
    {
        typename array_t::builder builder;
        for ( auto row{ 0 }; row < rows; ++row )
        {
            builder.push_back( { row, copies } );
            builder.end_row();
        }
        return std::move( builder ).build();
    } };
    auto       target{ with_rows( 1 ) };
    auto const source{ with_rows( 9 ) };
    copies = 5;
    EXPECT_THROW( target = source, std::runtime_error );
    ASSERT_EQ( target.size(), 1U );
    ASSERT_EQ( target.values().size(), 1U );
    EXPECT_EQ( target[ 0 ].size(), 1U );
    copies = 100;
    target = source;
    ASSERT_EQ( target.size(), 9U );
    EXPECT_EQ( target[ 8 ][ 0 ].value, 8 );
    target = static_cast<array_t const &>( target );
    EXPECT_EQ( target.size(), 9U );
}

TEST( jagged_array, moves_as_plain_bytes )
{
    static_assert( is_trivially_moveable<       jagged_array<std::string               >> );
    static_assert( is_trivially_moveable<sorted_jagged_array<value_t    , std::uint16_t>> );
}

//------------------------------------------------------------------------------
} // namespace psi::vm
//------------------------------------------------------------------------------
