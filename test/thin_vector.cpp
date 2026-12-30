////////////////////////////////////////////////////////////////////////////////
/// thin_vector: a vector whose size, and a user's header, are in its block.
///
/// The behaviour of the elements is tested against std::vector, for each kind of
/// element (moved bitwise or one by one, aligned less or more than the size) and
/// each allocator.
////////////////////////////////////////////////////////////////////////////////
//------------------------------------------------------------------------------
#include <psi/vm/allocators/crt.hpp>
#include <psi/vm/containers/heap_vector.hpp>
#include <psi/vm/containers/thin_vector.hpp>

#include <gtest/gtest.h>

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <initializer_list>
#include <limits>
#include <memory>
#include <numeric>
#include <ranges>
#include <stdexcept>
#include <string>
#include <type_traits>
#include <utility>
#include <variant>
#include <vector>
//------------------------------------------------------------------------------
namespace psi::vm
{
//------------------------------------------------------------------------------
namespace
{
    // Not trivially moveable (it holds its own address), so its moves are seen
    // to be made one by one.
    struct self_referencing
    {
        self_referencing( std::uint32_t const v ) : value{ v }, self{ this } {}
        self_referencing( self_referencing const & other ) : value{ other.value }, self{ this } { EXPECT_EQ( other.self, &other ); }
        self_referencing & operator=( self_referencing const & other ) { EXPECT_EQ( self, this ); value = other.value; return *this; }
        ~self_referencing() { EXPECT_EQ( self, this ); }
        bool operator==( self_referencing const & other ) const { return value == other.value; }

        std::uint32_t            value;
        self_referencing const * self;
    };
    struct alignas( 16 ) aligned_16
    {
        aligned_16( std::uint32_t const v = 0 ) : value{ v } {}
        bool operator==( aligned_16 const & ) const = default;
        std::uint64_t value;
    };
    struct alignas( 64 ) aligned_64
    {
        aligned_64( std::uint32_t const v = 0 ) : value{ v } {}
        bool operator==( aligned_64 const & ) const = default;
        std::uint64_t value;
    };
    static_assert( !is_trivially_moveable<self_referencing> );

    struct header_16_bits { std::uint16_t value{ 11 }; };
    struct header_64_bits { std::uint64_t value{ 12 }; };
    struct owning_header
    {
        static constexpr bool is_trivially_moveable{ true };
        std::shared_ptr<int> shared;
    };

    using crt_bytes = crt_allocator<std::byte, std::size_t>;

    // Counts the blocks that are allocated and not freed yet.
    struct counting_bytes : crt_bytes
    {
        static inline int blocks{ 0 };

        template <std::uint8_t alignment>
        [[ nodiscard ]] static pointer allocate( size_type const size )
        {
            auto * const block{ crt_bytes::allocate<alignment>( size ) };
            ++blocks;
            return block;
        }
        template <std::uint8_t alignment>
        static void deallocate( pointer const block, size_type const size ) noexcept
        {
            crt_bytes::deallocate<alignment>( block, size );
            --blocks;
        }
    };

    // The test sets by how much a block is larger than requested. The next block
    // is exactly as large as requested.
    struct uneven_bytes : crt_bytes
    {
        static constexpr std::size_t usable_size_difference{ 16 };
        static inline    size_type   spare{ 0 };

        template <std::uint8_t alignment>
        [[ nodiscard ]] static pointer allocate( size_type const size )
        {
            spare = 0;
            return crt_bytes::allocate<alignment>( size + 2 * usable_size_difference );
        }
        template <std::uint8_t alignment>
        [[ nodiscard ]] static size_type size( const_pointer, size_type const requested ) noexcept { return requested + spare; }
    };

    template <typename T, typename Header = no_header, typename Allocator = void, typename sz_t = std::uint32_t>
    using tested = vector<thin_storage<T, sz_t, Header, Allocator>, geometric_growth{}, true>;

    template <typename T>
    T make( std::uint32_t const i )
    {
        if constexpr ( std::is_same_v<T, std::string> )
            return std::string( 32, 'x' ) + std::to_string( i ); // long enough to own memory
        else
            return T( i );
    }

    template <typename Vector>
    constexpr bool has_header{ !std::is_empty_v<typename Vector::header_type> };
} // anonymous namespace

static_assert( sizeof( thin_vector<std::uint8_t> ) == sizeof( void * ) );
static_assert( sizeof( thin_vector<aligned_64, std::uint64_t, header_64_bits> ) == sizeof( void * ) );
static_assert( is_trivially_moveable<thin_vector<self_referencing>> );
static_assert( std::is_nothrow_move_constructible_v<thin_vector<std::string>> && std::is_nothrow_move_assignable_v<thin_vector<std::string>> );
static_assert( std::is_nothrow_default_constructible_v<thin_vector<std::string>> );


template <typename Vector>
class thin_vector_elements : public testing::Test {};

using tested_vectors = testing::Types<
    tested<std::uint8_t                                      >,
    tested<std::uint32_t                                     >,
    tested<std::uint64_t                                     >,
    tested<std::string                                       >,
    tested<self_referencing                                  >,
    tested<aligned_16                                        >,
    tested<aligned_64                                        >,
    tested<std::uint32_t   , no_header     , crt_bytes       >,
    tested<std::string     , no_header     , crt_bytes       >,
    tested<self_referencing, no_header     , crt_bytes       >,
    tested<aligned_16      , no_header     , crt_bytes       >,
    tested<aligned_64      , no_header     , crt_bytes       >,
    tested<std::uint8_t    , header_16_bits                  >,
    tested<std::uint32_t   , header_16_bits, void     , std::uint16_t>,
    tested<std::uint32_t   , header_64_bits                  >,
    tested<std::string     , header_16_bits                  >,
    tested<self_referencing, header_64_bits                  >,
    tested<aligned_64      , header_16_bits                  >,
    tested<std::uint32_t   , header_64_bits, crt_bytes, std::uint64_t>,
    tested<self_referencing, header_64_bits, crt_bytes       >,
    tested<aligned_64      , header_64_bits, crt_bytes       >
>;
TYPED_TEST_SUITE( thin_vector_elements, tested_vectors );

TYPED_TEST( thin_vector_elements, are_those_of_a_std_vector )
{
    using T = typename TypeParam::value_type;
    TypeParam      vec;
    std::vector<T> expected;
    auto const check{ [&]
    {
        ASSERT_EQ( vec.size(), expected.size() );
        ASSERT_GE( vec.capacity(), vec.size() );
        ASSERT_EQ( reinterpret_cast<std::uintptr_t>( vec.data() ) % alignof( T ), 0U );
        ASSERT_TRUE( std::ranges::equal( vec, expected ) );
        if constexpr ( has_header<TypeParam> )
        {
            if ( vec.data() )
            {
                auto const address{ reinterpret_cast<std::uintptr_t>( &vec.header() ) };
                ASSERT_EQ( address % alignof( typename TypeParam::header_type ), 0U );
                ASSERT_EQ( vec.header().value, 99U );
            }
        }
    } };

    EXPECT_EQ( vec.data(), nullptr );
    EXPECT_EQ( vec.capacity(), 0U );
    check();

    for ( std::uint32_t i{ 0 }; i < 200; ++i )
    {
        vec     .push_back( make<T>( i ) );
        expected.push_back( make<T>( i ) );
        if constexpr ( has_header<TypeParam> )
        {
            if ( i == 0 )
            {
                EXPECT_EQ( vec.header().value, typename TypeParam::header_type{}.value );
                vec.header().value = 99;
            }
        }
        check();
    }

    vec     .insert( vec     .begin() + 7, 40, make<T>( 5 ) );
    expected.insert( expected.begin() + 7, 40, make<T>( 5 ) );
    check();

    vec     .erase( vec     .begin() + 3, vec     .begin() + 60 );
    expected.erase( expected.begin() + 3, expected.begin() + 60 );
    check();

    // sizing up, with room for it and without
    vec.reserve( 1000 );
    EXPECT_GE( vec.capacity(), 1000U );
    check();
    auto const * const reserved{ vec.data() };
    while ( vec.size() < 1000 )
    {
        vec     .push_back( make<T>( 1 ) );
        expected.push_back( make<T>( 1 ) );
    }
    EXPECT_EQ( vec.data(), reserved );
    check();
    vec     .resize( 3000, make<T>( 6 ) );
    expected.resize( 3000, make<T>( 6 ) );
    check();

    // copies
    {
        auto copy{ vec };
        EXPECT_NE( copy.data(), vec.data() );
        EXPECT_EQ( copy, vec );
        if constexpr ( has_header<TypeParam> )
            EXPECT_EQ( copy.header().value, 99U );
        copy.pop_back();
        check();
        auto const & same{ copy };
        copy = same;
        EXPECT_EQ( copy.size(), 2999U );
        vec = copy;
        expected.pop_back();
        check();
    }

    // moves
    {
        auto const * const data{ vec.data() };
        TypeParam target{ std::move( vec ) };
        EXPECT_EQ( target.data(), data );
        EXPECT_EQ( vec.data(), nullptr );
        EXPECT_EQ( vec.size(), 0U );
        vec = std::move( target );
        EXPECT_EQ( vec.data(), data );
        TypeParam other;
        other.swap( vec );
        EXPECT_TRUE( vec.empty() );
        vec.swap( other );
        check();
    }

    // shrinking
    vec     .erase( vec     .begin() + 5, vec     .end() );
    expected.erase( expected.begin() + 5, expected.end() );
    EXPECT_GE( vec.capacity(), 1000U );
    vec.shrink_to_fit();
    EXPECT_LE( vec.capacity(), 5U + 64U ); // 64: what an allocator can round such a block up by, in the smallest elements
    check();
    // An allocator can give a block with some bytes to spare. Shrinking again then
    // moves the elements, but only into a block with less room.
    auto const * const tight         { vec.data    () };
    auto         const tight_capacity{ vec.capacity() };
    vec.shrink_to_fit();
    EXPECT_TRUE( ( vec.data() == tight ) || ( vec.capacity() < tight_capacity ) );
    check();

    vec     .assign( std::vector<T>( 30, make<T>( 8 ) ) );
    expected.assign( 30, make<T>( 8 ) );
    check();

    vec     .clear();
    expected.clear();
    check();
    EXPECT_NE( vec.data(), nullptr );
    vec.shrink_to_fit();
    check();
    EXPECT_EQ( vec.data() != nullptr, has_header<TypeParam> );
}

TYPED_TEST( thin_vector_elements, can_be_arguments_of_their_own_vector )
{
    using T    = typename TypeParam::value_type;
    using sz_t = typename TypeParam::size_type;
    for ( bool const full : { false, true } )
    {
        auto const check{ [ full ]( auto const & change )
        {
            TypeParam      vec;
            std::vector<T> expected;
            expected.reserve( 200 );
            if ( !full )
                vec.reserve( 200 );
            for ( std::uint32_t i{ 0 }; ( i < 4 ) || ( full && ( vec.size() < vec.capacity() ) ); ++i )
            {
                vec     .push_back( make<T>( i ) );
                expected.push_back( make<T>( i ) );
            }
            change( vec      );
            change( expected );
            EXPECT_TRUE( std::ranges::equal( vec, expected ) ) << "full: " << full;
        } };
        check( []( auto & v ) { v.push_back( v[ 0 ] ); } );
        check( []( auto & v ) { v.insert( v.begin(), v[ 2 ] ); } );
        check( []( auto & v ) { v.insert( v.begin(), sz_t{ 2 }, v[ 2 ] ); } );
        check( []( auto & v ) { v.resize( static_cast<sz_t>( v.size() + 50 ), v[ 1 ] ); } );
    }
}

TYPED_TEST( thin_vector_elements, a_vector_without_a_block_takes_every_operation )
{
    using T = typename TypeParam::value_type;
    TypeParam vec;
    vec.clear();
    vec.shrink_to_fit();
    vec.reserve( 0 );
    vec.resize( 0, make<T>( 1 ) );
    vec.assign( std::vector<T>{} );
    vec.erase( vec.begin(), vec.end() );
    vec.append_range( std::vector<T>{} );
    std::ignore = vec.grow_to( 0, no_init );
    TypeParam const copy{ vec };
    TypeParam const moved{ std::move( vec ) };
    vec = copy;
    EXPECT_EQ( vec  .data(), nullptr );
    EXPECT_EQ( copy .data(), nullptr );
    EXPECT_EQ( moved.data(), nullptr );
    EXPECT_EQ( copy, moved );
    EXPECT_TRUE( TypeParam( 0, no_init ).empty() );

    vec.reserve( 3 ); // a block without elements
    EXPECT_NE( vec.data(), nullptr );
    EXPECT_TRUE( vec.empty() );
    EXPECT_GE( vec.capacity(), 3U );
}


TEST( thin_vector, elements_start_right_behind_the_size_and_the_header )
{
    auto const offset{ []( auto const & vec ) { return reinterpret_cast<std::byte const *>( vec.data() ) - reinterpret_cast<std::byte const *>( &vec.header() ); } };
    struct header_32_bits { std::uint32_t value; };

    thin_vector<std::uint32_t, std::uint32_t, header_32_bits> four_byte_elements;
    four_byte_elements.push_back( 1 );
    EXPECT_EQ( offset( four_byte_elements ), 8 );

    thin_vector<std::uint64_t, std::uint32_t, header_32_bits> eight_byte_elements;
    eight_byte_elements.push_back( 1 );
    EXPECT_EQ( offset( eight_byte_elements ), 8 );

    thin_vector<std::uint32_t, std::uint32_t, header_64_bits> wide_header;
    wide_header.push_back( 1 );
    EXPECT_EQ( offset( wide_header ), 12 );

    thin_vector<std::uint16_t, std::uint16_t, header_16_bits> narrow;
    narrow.push_back( 1 );
    EXPECT_EQ( offset( narrow ), 4 );
}

TEST( thin_vector, is_filled_in_the_block_it_was_made_with )
{
    using vec_t = thin_vector<std::uint32_t, std::uint32_t, header_16_bits>;
    vec_t vec{ vec_t::storage_type{ { 7 }, 100 } };
    EXPECT_TRUE( vec.empty() );
    EXPECT_GE( vec.capacity(), 100U );
    auto const * const block{ vec.data() };
    auto * const out{ vec.grow_to( 100, no_init ) };
    EXPECT_EQ( out, block );
    std::iota( out, out + 100, 0U );
    EXPECT_EQ( vec.back(), 99U );
    EXPECT_EQ( vec.header().value, 7U );

    thin_vector<std::uint32_t> no_header_vec( 3, no_init );
    std::iota( no_header_vec.data(), no_header_vec.data() + 3, 0U );
    EXPECT_EQ( no_header_vec, ( std::vector<std::uint32_t>{ 0, 1, 2 } ) );
}

// A header that owns memory: a leak checker sees one that is not destroyed, or is
// destroyed twice.
TEST( thin_vector, the_header_lives_as_long_as_the_block )
{
    using vec_t = thin_vector<self_referencing, std::uint32_t, owning_header>;

    auto const shared{ std::make_shared<int>( 5 ) };
    {
        vec_t vec{ vec_t::storage_type{ { shared } } }; // no elements, but a header
        EXPECT_EQ( shared.use_count(), 2 );
        {
            vec_t const copy{ vec };
            EXPECT_TRUE( copy.empty() );
            EXPECT_EQ( copy.header().shared, shared );
            EXPECT_EQ( shared.use_count(), 3 );
        }
        for ( std::uint32_t i{ 0 }; i < 1000; ++i )
            vec.push_back( i );
        vec.clear();
        vec.shrink_to_fit();
        EXPECT_EQ( vec.header().shared, shared );
        EXPECT_EQ( shared.use_count(), 2 );

        vec_t other;
        other.push_back( 1 );
        EXPECT_EQ( other.header().shared, nullptr );
        other = vec;
        EXPECT_EQ( other.header().shared, shared );
        EXPECT_EQ( shared.use_count(), 3 );
        other = std::move( vec );
        EXPECT_EQ( vec.data(), nullptr );
        EXPECT_EQ( shared.use_count(), 2 );
    }
    EXPECT_EQ( shared.use_count(), 1 );
}

TEST( thin_vector, assigning_a_vector_replaces_the_header_and_assigning_elements_keeps_it )
{
    using vec_t = thin_vector<std::uint32_t, std::uint32_t, header_16_bits>;
    auto const make_vec{ []( std::uint16_t const header, std::initializer_list<std::uint32_t> const elements )
    {
        vec_t vec{ vec_t::storage_type{ { header } } };
        vec.append_range( elements );
        return vec;
    } };
    auto const check{ [ & ]( std::uint16_t const header, auto const & assign )
    {
        auto vec{ make_vec( 1, { 7, 8, 9 } ) };
        assign( vec );
        EXPECT_EQ( vec, ( std::vector<std::uint32_t>{ 5, 6 } ) );
        EXPECT_EQ( vec.header().value, header );
    } };
    auto const other{ make_vec( 2, { 5, 6 } ) };

    check( 2, [ & ]( vec_t & vec ) { vec = other; } );
    check( 2, [ & ]( vec_t & vec ) { vec = vec_t{ other }; } );
    check( 2, [ & ]( vec_t & vec ) { vec.assign      ( vec_t{ other } ); } );
    check( 2, [ & ]( vec_t & vec ) { vec.assign_range( vec_t{ other } ); } );

    check( 1, [ & ]( vec_t & vec ) { vec = { 5, 6 }; } );
    check( 1, [ & ]( vec_t & vec ) { vec.assign      ( other ); } );
    check( 1, [ & ]( vec_t & vec ) { vec.assign_range( other ); } );
    check( 1, [ & ]( vec_t & vec ) { vec.assign      ( other.begin(), other.end() ); } );
    check( 1, [ & ]( vec_t & vec ) { vec.assign      ( std::vector<std::uint32_t>{ 5, 6 } ); } );
    check( 1, [ & ]( vec_t & vec ) { vec.assign      ( 2, 5 ); vec[ 1 ] = 6; } );

    auto emptied{ make_vec( 1, { 7 } ) };
    emptied.assign( vec_t{} );
    EXPECT_EQ( emptied.data(), nullptr );
}

TEST( thin_vector, holds_move_only_elements )
{
    thin_vector<std::unique_ptr<int>> vec;
    for ( int i{ 0 }; i < 100; ++i )
        vec.push_back( std::make_unique<int>( i ) );
    vec.erase( vec.begin() );
    vec.shrink_to_fit();
    auto const moved{ std::move( vec ) };
    ASSERT_EQ( moved.size(), 99U );
    EXPECT_EQ( *moved.front(), 1 );
    EXPECT_EQ( *moved.back (), 99 );
}


namespace
{
    // Throws from the constructor that uses up the budget. It holds its address,
    // so that a growth moves (copies) it one by one.
    struct throwing
    {
        static inline int budget{ 0 };
        static inline int alive { 0 };

        explicit throwing( int const v ) : value{ v }, self{ this } { count(); }
        throwing( throwing const & other ) : value{ other.value }, self{ this } { count(); }
        throwing & operator=( throwing const & other ) { value = other.value; return *this; }
        ~throwing() { EXPECT_EQ( self, this ); --alive; }

        void count() { if ( budget-- == 0 ) throw std::runtime_error{ "budget" }; ++alive; }

        int              value;
        throwing const * self;
    };
    // Its move throws when the budget is used up, and is seen in its source.
    struct throwing_move : throwing
    {
        using throwing::throwing;
        throwing_move( throwing_move && other ) : throwing{ other } { other.value = -1; }
    };
    struct throwing_header
    {
        throwing_header() = default;
        throwing_header( throwing_header && ) = default;
        throwing_header( throwing_header const & ) { throw std::runtime_error{ "header" }; }
        static constexpr bool is_trivially_moveable{ true };
        int value{ 0 };
    };
} // anonymous namespace

TEST( thin_vector, a_throwing_element_leaves_the_vector_as_it_was )
{
    using vec_t = tested<throwing, header_16_bits, counting_bytes>;
    throwing::budget = 1000;
    {
        vec_t vec;
        for ( int i{ 0 }; i < 50; ++i )
            vec.emplace_back( i );
        vec.header().value = 3;
        auto const holds_all{ [&]
        {
            return ( vec.size() == 50 ) && ( throwing::alive == 50 ) && ( counting_bytes::blocks == 1 ) && ( vec.header().value == 3 ) &&
                std::ranges::equal( vec, std::views::iota( 0, 50 ), {}, &throwing::value );
        } };

        throwing::budget = 0;
        EXPECT_THROW( vec.emplace_back( 1 ), std::runtime_error );
        EXPECT_TRUE( holds_all() );

        throwing::budget = 20;
        EXPECT_THROW( auto const copy{ vec }, std::runtime_error );
        EXPECT_TRUE( holds_all() );

        // (an allocator that expands the block in place moves nothing, so
        // nothing throws)
        throwing::budget = 20;
        auto const * const block{ vec.data() };
        try { vec.reserve( 1'000'000 ); } catch ( std::runtime_error const & ) {}
        EXPECT_EQ( vec.data(), block );
        EXPECT_TRUE( holds_all() );

        // shrink_to_fit() cannot report the failure
        throwing::budget = 20;
        vec.shrink_to_fit();
        EXPECT_TRUE( holds_all() );
    }
    EXPECT_EQ( throwing::alive, 0 );
    EXPECT_EQ( counting_bytes::blocks, 0 );
}

TEST( thin_vector, a_throwing_move_leaves_the_elements_before_it_moved_from )
{
    throwing::budget = 1000;
    {
        tested<throwing_move, header_16_bits, counting_bytes> vec;
        vec.reserve( 50 );
        for ( int i{ 0 }; i < 50; ++i )
            vec.emplace_back( i );
        vec.header().value = 3;

        throwing::budget = 20;
        auto const * const block{ vec.data() };
        bool thrown{ false }; // not by an allocator that expands the block in place
        try { vec.reserve( 1'000'000 ); } catch ( std::runtime_error const & ) { thrown = true; }
        EXPECT_EQ( vec.data(), block );
        EXPECT_EQ( vec.size(), 50U );
        EXPECT_EQ( vec.header().value, 3U );
        EXPECT_EQ( throwing::alive, 50 );
        EXPECT_EQ( counting_bytes::blocks, 1 );
        for ( int i{ 0 }; i < 50; ++i )
            EXPECT_EQ( vec[ static_cast<std::uint32_t>( i ) ].value, ( thrown && ( i < 20 ) ) ? -1 : i );
    }
    EXPECT_EQ( throwing::alive, 0 );
    EXPECT_EQ( counting_bytes::blocks, 0 );
}

TEST( thin_vector, a_throwing_header_copy_reaches_the_caller )
{
    {
        tested<std::uint32_t, throwing_header, counting_bytes> vec;
        vec.push_back( 1 );
        EXPECT_THROW( auto const copy{ vec }, std::runtime_error );
        EXPECT_EQ( vec.size(), 1U );
        EXPECT_EQ( counting_bytes::blocks, 1 );
    }
    EXPECT_EQ( counting_bytes::blocks, 0 );
}

// Shrinking to the size makes no moves when there is nothing to release.
TEST( thin_vector, a_tight_vector_keeps_its_block )
{
    auto const check{ []( auto vec )
    {
        throwing::budget = 100'000;
        vec.reserve( 500 );
        for ( int i{ 0 }; i < 100; ++i )
            vec.emplace_back( i );
        vec.shrink_to_fit();
        EXPECT_LT( vec.capacity(), 200U );
        auto const * const block{ vec.data() };

        throwing::budget = 100'000;
        vec.shrink_to_fit();
        EXPECT_EQ( vec.data(), block );
        EXPECT_EQ( throwing::budget, 100'000 );
    } };
    check( tested<throwing, no_header     , crt_bytes>{} );
    check( tested<throwing, header_64_bits, crt_bytes>{} );
    check( tested<throwing>{} );
    check( heap_vector<throwing>{} );
    EXPECT_EQ( throwing::alive, 0 );
}

TEST( thin_vector, elements_move_only_for_more_than_blocks_of_one_size_differ_by )
{
    {
        tested<throwing, no_header, uneven_bytes> vec;
        throwing::budget = 100'000;
        for ( int i{ 0 }; i < 100; ++i )
            vec.emplace_back( i );
        auto const * const block{ vec.data() };

        uneven_bytes::spare = uneven_bytes::usable_size_difference;
        throwing::budget    = 100'000;
        vec.shrink_to_fit();
        EXPECT_EQ( vec.data(), block );
        EXPECT_EQ( throwing::budget, 100'000 );

        uneven_bytes::spare = 2 * uneven_bytes::usable_size_difference;
        vec.shrink_to_fit();
        EXPECT_NE( vec.data(), block );
        EXPECT_EQ( throwing::budget, 100'000 - 100 );
    }
    EXPECT_EQ( throwing::alive, 0 );
}

TEST( thin_vector, a_length_past_the_size_type_is_reported )
{
    thin_vector<std::uint8_t, std::uint8_t> vec;
    for ( int i{ 0 }; i < 255; ++i )
        vec.push_back( static_cast<std::uint8_t>( i ) );
    EXPECT_EQ( vec.size(), 255U );
    EXPECT_EQ( vec.capacity(), 255U ); // what the block could hold beyond that cannot be counted
    EXPECT_EQ( vec.max_size(), 255U );
    EXPECT_THROW( vec.push_back( 0 ), std::length_error );
    EXPECT_EQ( vec.size(), 255U );
}

namespace
{
    struct expression;
    struct sum_of : thin_vector<expression> { using thin_vector<expression>::vector; };
    struct expression : std::variant<int, sum_of> { using variant::variant; };

    int evaluate( expression const & e )
    {
        if ( auto const * const value{ std::get_if<int>( &e ) } )
            return *value;
        int total{ 0 };
        for ( auto const & term : std::get<sum_of>( e ) )
            total += evaluate( term );
        return total;
    }
} // anonymous namespace

TEST( thin_vector, a_variant_can_hold_a_vector_of_itself )
{
    sum_of inner;
    inner.push_back( expression{ 1 } );
    inner.push_back( expression{ 2 } );
    sum_of outer;
    outer.push_back( expression{ inner } );
    outer.push_back( expression{ 4 } );
    expression const root{ std::move( outer ) };
    expression const copy{ root };
    EXPECT_EQ( evaluate( copy ), 7 );
}

//------------------------------------------------------------------------------
} // namespace psi::vm
//------------------------------------------------------------------------------
