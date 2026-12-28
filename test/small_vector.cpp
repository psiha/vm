// Small-vector-specific tests: inline storage, transitions, type erasure, etc.
#include <psi/vm/containers/small_vector.hpp>

#include <psi/vm/allocators/crt.hpp>
#include <psi/vm/containers/heap_vector.hpp>

#include <gtest/gtest.h>

#include <algorithm>
#include <cstdint>
#include <limits>
#include <numeric>
#include <stdexcept>
#include <utility>
//------------------------------------------------------------------------------
namespace psi::vm
{
//------------------------------------------------------------------------------

inline constexpr sbo_options msb_opts{ .layout = sbo_layout::compact       };
inline constexpr sbo_options lsb_opts{ .layout = sbo_layout::compact_lsb   };
inline constexpr sbo_options emb_opts{ .layout = sbo_layout::embedded      };
template <typename T, std::uint32_t N>
using msb_small_vector = small_vector<T, N, std::uint32_t, msb_opts>;
template <typename T, std::uint32_t N>
using lsb_small_vector = small_vector<T, N, std::size_t, lsb_opts>;
template <typename T, std::uint32_t N>
using emb_small_vector  = small_vector<T, N, std::size_t, emb_opts>;

////////////////////////////////////////////////////////////////////////////////
// The allocator parameter
////////////////////////////////////////////////////////////////////////////////

namespace
{
    // Counts the blocks that are allocated and not freed yet.
    template <typename T>
    struct counting_allocator : crt_allocator<T, std::uint32_t>
    {
        using base = crt_allocator<T, std::uint32_t>;
        [[ maybe_unused ]] static inline int blocks{ 0 };

        template <std::uint8_t alignment>
        [[ nodiscard ]] static T * allocate( std::uint32_t const count )
        {
            auto * const block{ base::template allocate<alignment>( count ) };
            ++blocks;
            return block;
        }
        template <std::uint8_t alignment>
        static void deallocate( T * const block, std::uint32_t const count ) noexcept
        {
            base::template deallocate<alignment>( block, count );
            --blocks;
        }
    };

    struct throws_when_moved
    {
        static constexpr bool is_trivially_moveable{ false };

        throws_when_moved() = default;
        throws_when_moved( throws_when_moved const & ) = default;
        throws_when_moved( throws_when_moved && ) { if ( armed ) throw std::runtime_error{ "moved" }; }
        throws_when_moved & operator=( throws_when_moved const & ) = default;

        static inline bool armed{ false };
        int value{ 0 };
    };
} // anonymous namespace

TEST( small_vector_allocator, supplies_the_heap_blocks )
{
    {
        small_vector<int, 4, std::uint32_t, sbo_options{}, counting_allocator<int>> v;
        v.resize( 4 );
        EXPECT_EQ( counting_allocator<int>::blocks, 0 );
        v.push_back( 5 );
        EXPECT_EQ( counting_allocator<int>::blocks, 1 );
        v.clear();
        v.shrink_to_fit();
        EXPECT_EQ( counting_allocator<int>::blocks, 0 );
        EXPECT_EQ( v.capacity(), 4U );
        v.resize( 100 );
        EXPECT_EQ( counting_allocator<int>::blocks, 1 );
    }
    EXPECT_EQ( counting_allocator<int>::blocks, 0 );
}

TEST( small_vector_allocator, a_move_that_throws_releases_the_new_block )
{
    using allocator_t = counting_allocator<throws_when_moved>;
    small_vector<throws_when_moved, 2, std::uint32_t, sbo_options{}, allocator_t> v;
    v.resize( 2 );
    throws_when_moved::armed = true;
    EXPECT_THROW( v.reserve( 100 ), std::runtime_error );
    throws_when_moved::armed = false;
    EXPECT_EQ( allocator_t::blocks, 0 );
    EXPECT_EQ( v.size()           , 2U );
}

////////////////////////////////////////////////////////////////////////////////
// Compact layout tests (MSB flag -- must use explicit compact opts, not default)
////////////////////////////////////////////////////////////////////////////////

TEST( small_vector_compact, inline_storage )
{
    msb_small_vector<int, 4> v;
    v.push_back( 1 );
    v.push_back( 2 );
    v.push_back( 3 );

    // Data should be within the object (inline buffer)
    auto const obj_begin{ reinterpret_cast<std::uintptr_t>( &v ) };
    auto const obj_end  { obj_begin + sizeof( v ) };
    auto const data_addr{ reinterpret_cast<std::uintptr_t>( v.data() ) };
    EXPECT_GE( data_addr, obj_begin );
    EXPECT_LT( data_addr, obj_end   );
}

TEST( small_vector_compact, inline_to_heap_transition )
{
    msb_small_vector<int, 4> v;
    for ( int i{ 0 }; i < 4; ++i )
        v.push_back( i );

    // Still inline
    auto const obj_begin{ reinterpret_cast<std::uintptr_t>( &v ) };
    auto const obj_end  { obj_begin + sizeof( v ) };
    auto data_addr{ reinterpret_cast<std::uintptr_t>( v.data() ) };
    EXPECT_GE( data_addr, obj_begin );
    EXPECT_LT( data_addr, obj_end   );

    // Push one more -- triggers heap transition
    v.push_back( 4 );
    data_addr = reinterpret_cast<std::uintptr_t>( v.data() );
    EXPECT_TRUE( data_addr < obj_begin || data_addr >= obj_end );

    // Verify all values survived
    for ( int i{ 0 }; i < 5; ++i )
        EXPECT_EQ( v[ i ], i );
}

TEST( small_vector_compact, move_from_inline )
{
    msb_small_vector<int, 8> src;
    for ( int i{ 0 }; i < 4; ++i )
        src.push_back( i * 10 );

    msb_small_vector<int, 8> dst{ std::move( src ) };
    EXPECT_EQ( dst.size(), 4u );
    EXPECT_EQ( src.size(), 0u );
    for ( int i{ 0 }; i < 4; ++i )
        EXPECT_EQ( dst[ i ], i * 10 );
}

TEST( small_vector_compact, move_from_heap )
{
    msb_small_vector<int, 2> src;
    for ( int i{ 0 }; i < 10; ++i )
        src.push_back( i );

    auto const heap_ptr{ src.data() };
    msb_small_vector<int, 2> dst{ std::move( src ) };
    EXPECT_EQ( dst.size(), 10u );
    EXPECT_EQ( src.size(), 0u );
    // Should have stolen the pointer
    EXPECT_EQ( dst.data(), heap_ptr );
    for ( int i{ 0 }; i < 10; ++i )
        EXPECT_EQ( dst[ i ], i );
}

TEST( small_vector_compact, copy_from_inline )
{
    msb_small_vector<int, 8> src;
    for ( int i{ 0 }; i < 4; ++i )
        src.push_back( i );

    msb_small_vector<int, 8> dst{ src };
    EXPECT_EQ( dst.size(), 4u );
    EXPECT_EQ( src.size(), 4u );
    EXPECT_NE( dst.data(), src.data() );
    for ( int i{ 0 }; i < 4; ++i )
        EXPECT_EQ( dst[ i ], src[ i ] );
}

TEST( small_vector_compact, copy_from_heap )
{
    msb_small_vector<int, 2> src;
    for ( int i{ 0 }; i < 10; ++i )
        src.push_back( i );

    msb_small_vector<int, 2> dst{ src };
    EXPECT_EQ( dst.size(), 10u );
    EXPECT_NE( dst.data(), src.data() );
    for ( int i{ 0 }; i < 10; ++i )
        EXPECT_EQ( dst[ i ], src[ i ] );
}

TEST( small_vector_compact, move_assign_inline_to_inline )
{
    msb_small_vector<int, 8> a{ 1, 2, 3 };
    msb_small_vector<int, 8> b{ 10, 20 };
    b = std::move( a );
    EXPECT_EQ( b.size(), 3u );
    EXPECT_EQ( b[ 0 ], 1 );
    EXPECT_EQ( a.size(), 0u );
}

TEST( small_vector_compact, move_assign_heap_to_inline )
{
    msb_small_vector<int, 2> a;
    for ( int i{ 0 }; i < 10; ++i )
        a.push_back( i );

    msb_small_vector<int, 2> b{ 1 };
    b = std::move( a );
    EXPECT_EQ( b.size(), 10u );
    EXPECT_EQ( a.size(), 0u );
    for ( int i{ 0 }; i < 10; ++i )
        EXPECT_EQ( b[ i ], i );
}

TEST( small_vector_compact, move_assign_inline_to_heap )
{
    msb_small_vector<int, 4> a{ 1, 2 };
    msb_small_vector<int, 4> b;
    for ( int i{ 0 }; i < 10; ++i )
        b.push_back( i );

    b = std::move( a );
    EXPECT_EQ( b.size(), 2u );
    EXPECT_EQ( b[ 0 ], 1 );
    EXPECT_EQ( a.size(), 0u );
}

TEST( small_vector_compact, move_assign_heap_to_heap )
{
    msb_small_vector<int, 2> a;
    msb_small_vector<int, 2> b;
    for ( int i{ 0 }; i < 10; ++i )
        a.push_back( i );
    for ( int i{ 0 }; i < 5; ++i )
        b.push_back( i * 100 );

    b = std::move( a );
    EXPECT_EQ( b.size(), 10u );
    EXPECT_EQ( a.size(), 0u );
    for ( int i{ 0 }; i < 10; ++i )
        EXPECT_EQ( b[ i ], i );
}

TEST( small_vector_compact, erase_if_free_function )
{
    msb_small_vector<int, 8> v{ 1, 2, 3, 4, 5, 6 };
    auto const removed{ erase_if( v, []( int x ) { return x % 2 == 0; } ) };
    EXPECT_EQ( removed, 3u );
    EXPECT_EQ( v.size(), 3u );
    EXPECT_EQ( v[ 0 ], 1 );
    EXPECT_EQ( v[ 1 ], 3 );
    EXPECT_EQ( v[ 2 ], 5 );
}

TEST( small_vector_compact, erase_free_function )
{
    msb_small_vector<int, 8> v{ 1, 2, 3, 2, 4, 2 };
    auto const removed{ erase( v, 2 ) };
    EXPECT_EQ( removed, 3u );
    EXPECT_EQ( v.size(), 3u );
    EXPECT_EQ( v[ 0 ], 1 );
    EXPECT_EQ( v[ 1 ], 3 );
    EXPECT_EQ( v[ 2 ], 4 );
}

TEST( small_vector_compact, stress_push_clear_push )
{
    msb_small_vector<int, 4> v;
    for ( int i{ 0 }; i < 1000; ++i )
        v.push_back( i );
    EXPECT_EQ( v.size(), 1000u );

    v.clear();
    EXPECT_EQ( v.size(), 0u );

    for ( int i{ 0 }; i < 500; ++i )
        v.push_back( i * 2 );
    EXPECT_EQ( v.size(), 500u );
    EXPECT_EQ( v[ 0 ], 0 );
    EXPECT_EQ( v[ 499 ], 998 );
}

TEST( small_vector_compact, trivially_relocatable )
{
    static_assert( is_trivially_moveable<msb_small_vector<int, 4>> );
    static_assert( is_trivially_moveable<msb_small_vector<int, 16>> );
}

TEST( small_vector_compact, reserve_inline )
{
    msb_small_vector<int, 8> v;
    v.reserve( 4 ); // within inline capacity -- should stay inline
    EXPECT_GE( v.capacity(), 4u );

    auto const obj_begin{ reinterpret_cast<std::uintptr_t>( &v ) };
    auto const obj_end  { obj_begin + sizeof( v ) };
    auto const data_addr{ reinterpret_cast<std::uintptr_t>( v.data() ) };
    EXPECT_GE( data_addr, obj_begin );
    EXPECT_LT( data_addr, obj_end   );
}

TEST( small_vector_compact, reserve_heap )
{
    msb_small_vector<int, 4> v;
    v.reserve( 100 ); // exceeds inline -- should go to heap
    EXPECT_GE( v.capacity(), 100u );
    EXPECT_EQ( v.size(), 0u );

    for ( int i{ 0 }; i < 100; ++i )
        v.push_back( i );
    EXPECT_EQ( v.size(), 100u );
}

////////////////////////////////////////////////////////////////////////////////
// Compact LSB layout tests
////////////////////////////////////////////////////////////////////////////////

TEST( small_vector_compact_lsb, inline_storage )
{
    lsb_small_vector<int, 4> v;
    v.push_back( 1 );
    v.push_back( 2 );
    v.push_back( 3 );

    auto const obj_begin{ reinterpret_cast<std::uintptr_t>( &v ) };
    auto const obj_end  { obj_begin + sizeof( v ) };
    auto const data_addr{ reinterpret_cast<std::uintptr_t>( v.data() ) };
    EXPECT_GE( data_addr, obj_begin );
    EXPECT_LT( data_addr, obj_end   );
}

TEST( small_vector_compact_lsb, inline_to_heap_transition )
{
    lsb_small_vector<int, 4> v;
    for ( int i{ 0 }; i < 4; ++i )
        v.push_back( i );

    auto const obj_begin{ reinterpret_cast<std::uintptr_t>( &v ) };
    auto const obj_end  { obj_begin + sizeof( v ) };
    auto data_addr{ reinterpret_cast<std::uintptr_t>( v.data() ) };
    EXPECT_GE( data_addr, obj_begin );
    EXPECT_LT( data_addr, obj_end   );

    v.push_back( 4 );
    data_addr = reinterpret_cast<std::uintptr_t>( v.data() );
    EXPECT_TRUE( data_addr < obj_begin || data_addr >= obj_end );

    for ( int i{ 0 }; i < 5; ++i )
        EXPECT_EQ( v[ i ], i );
}

TEST( small_vector_compact_lsb, move_from_inline )
{
    lsb_small_vector<int, 8> src;
    for ( int i{ 0 }; i < 4; ++i )
        src.push_back( i * 10 );

    lsb_small_vector<int, 8> dst{ std::move( src ) };
    EXPECT_EQ( dst.size(), 4u );
    EXPECT_EQ( src.size(), 0u );
    for ( int i{ 0 }; i < 4; ++i )
        EXPECT_EQ( dst[ i ], i * 10 );
}

TEST( small_vector_compact_lsb, move_from_heap )
{
    lsb_small_vector<int, 2> src;
    for ( int i{ 0 }; i < 10; ++i )
        src.push_back( i );

    auto const heap_ptr{ src.data() };
    lsb_small_vector<int, 2> dst{ std::move( src ) };
    EXPECT_EQ( dst.size(), 10u );
    EXPECT_EQ( src.size(), 0u );
    EXPECT_EQ( dst.data(), heap_ptr );
    for ( int i{ 0 }; i < 10; ++i )
        EXPECT_EQ( dst[ i ], i );
}

TEST( small_vector_compact_lsb, copy_from_inline )
{
    lsb_small_vector<int, 8> src;
    for ( int i{ 0 }; i < 4; ++i )
        src.push_back( i );

    lsb_small_vector<int, 8> dst{ src };
    EXPECT_EQ( dst.size(), 4u );
    EXPECT_EQ( src.size(), 4u );
    EXPECT_NE( dst.data(), src.data() );
    for ( int i{ 0 }; i < 4; ++i )
        EXPECT_EQ( dst[ i ], src[ i ] );
}

TEST( small_vector_compact_lsb, copy_from_heap )
{
    lsb_small_vector<int, 2> src;
    for ( int i{ 0 }; i < 10; ++i )
        src.push_back( i );

    lsb_small_vector<int, 2> dst{ src };
    EXPECT_EQ( dst.size(), 10u );
    EXPECT_NE( dst.data(), src.data() );
    for ( int i{ 0 }; i < 10; ++i )
        EXPECT_EQ( dst[ i ], src[ i ] );
}

TEST( small_vector_compact_lsb, move_assign_inline_to_inline )
{
    lsb_small_vector<int, 8> a{ 1, 2, 3 };
    lsb_small_vector<int, 8> b{ 10, 20 };
    b = std::move( a );
    EXPECT_EQ( b.size(), 3u );
    EXPECT_EQ( b[ 0 ], 1 );
    EXPECT_EQ( a.size(), 0u );
}

TEST( small_vector_compact_lsb, move_assign_heap_to_inline )
{
    lsb_small_vector<int, 2> a;
    for ( int i{ 0 }; i < 10; ++i )
        a.push_back( i );

    lsb_small_vector<int, 2> b{ 1 };
    b = std::move( a );
    EXPECT_EQ( b.size(), 10u );
    EXPECT_EQ( a.size(), 0u );
    for ( int i{ 0 }; i < 10; ++i )
        EXPECT_EQ( b[ i ], i );
}

TEST( small_vector_compact_lsb, move_assign_inline_to_heap )
{
    lsb_small_vector<int, 4> a{ 1, 2 };
    lsb_small_vector<int, 4> b;
    for ( int i{ 0 }; i < 10; ++i )
        b.push_back( i );

    b = std::move( a );
    EXPECT_EQ( b.size(), 2u );
    EXPECT_EQ( b[ 0 ], 1 );
    EXPECT_EQ( a.size(), 0u );
}

TEST( small_vector_compact_lsb, move_assign_heap_to_heap )
{
    lsb_small_vector<int, 2> a;
    lsb_small_vector<int, 2> b;
    for ( int i{ 0 }; i < 10; ++i )
        a.push_back( i );
    for ( int i{ 0 }; i < 5; ++i )
        b.push_back( i * 100 );

    b = std::move( a );
    EXPECT_EQ( b.size(), 10u );
    EXPECT_EQ( a.size(), 0u );
    for ( int i{ 0 }; i < 10; ++i )
        EXPECT_EQ( b[ i ], i );
}

TEST( small_vector_compact_lsb, erase_if_free_function )
{
    lsb_small_vector<int, 8> v{ 1, 2, 3, 4, 5, 6 };
    auto const removed{ erase_if( v, []( int x ) { return x % 2 == 0; } ) };
    EXPECT_EQ( removed, 3u );
    EXPECT_EQ( v.size(), 3u );
    EXPECT_EQ( v[ 0 ], 1 );
    EXPECT_EQ( v[ 1 ], 3 );
    EXPECT_EQ( v[ 2 ], 5 );
}

TEST( small_vector_compact_lsb, erase_free_function )
{
    lsb_small_vector<int, 8> v{ 1, 2, 3, 2, 4, 2 };
    auto const removed{ erase( v, 2 ) };
    EXPECT_EQ( removed, 3u );
    EXPECT_EQ( v.size(), 3u );
    EXPECT_EQ( v[ 0 ], 1 );
    EXPECT_EQ( v[ 1 ], 3 );
    EXPECT_EQ( v[ 2 ], 4 );
}

TEST( small_vector_compact_lsb, stress_push_clear_push )
{
    lsb_small_vector<int, 4> v;
    for ( int i{ 0 }; i < 1000; ++i )
        v.push_back( i );
    EXPECT_EQ( v.size(), 1000u );

    v.clear();
    EXPECT_EQ( v.size(), 0u );

    for ( int i{ 0 }; i < 500; ++i )
        v.push_back( i * 2 );
    EXPECT_EQ( v.size(), 500u );
    EXPECT_EQ( v[ 0 ], 0 );
    EXPECT_EQ( v[ 499 ], 998 );
}

TEST( small_vector_compact_lsb, trivially_relocatable )
{
    static_assert(  is_trivially_moveable<lsb_small_vector<int, 4>> );
    static_assert(  is_trivially_moveable<lsb_small_vector<int, 16>> );
    static_assert(  is_trivially_moveable<small_vector<int, 4, std::uint32_t, lsb_opts>> );
}

TEST( small_vector_compact_lsb, reserve_inline )
{
    lsb_small_vector<int, 8> v;
    v.reserve( 4 );
    EXPECT_GE( v.capacity(), 4u );

    auto const obj_begin{ reinterpret_cast<std::uintptr_t>( &v ) };
    auto const obj_end  { obj_begin + sizeof( v ) };
    auto const data_addr{ reinterpret_cast<std::uintptr_t>( v.data() ) };
    EXPECT_GE( data_addr, obj_begin );
    EXPECT_LT( data_addr, obj_end   );
}

TEST( small_vector_compact_lsb, reserve_heap )
{
    lsb_small_vector<int, 4> v;
    v.reserve( 100 );
    EXPECT_GE( v.capacity(), 100u );
    EXPECT_EQ( v.size(), 0u );

    for ( int i{ 0 }; i < 100; ++i )
        v.push_back( i );
    EXPECT_EQ( v.size(), 100u );
}

////////////////////////////////////////////////////////////////////////////////
// Embedded layout tests
////////////////////////////////////////////////////////////////////////////////

TEST( small_vector_embedded, inline_storage )
{
    emb_small_vector<int, 4> v;
    v.push_back( 1 );
    v.push_back( 2 );
    v.push_back( 3 );

    auto const obj_begin{ reinterpret_cast<std::uintptr_t>( &v ) };
    auto const obj_end  { obj_begin + sizeof( v ) };
    auto const data_addr{ reinterpret_cast<std::uintptr_t>( v.data() ) };
    EXPECT_GE( data_addr, obj_begin );
    EXPECT_LT( data_addr, obj_end   );
}

TEST( small_vector_embedded, inline_to_heap_transition )
{
    emb_small_vector<int, 4> v;
    for ( int i{ 0 }; i < 4; ++i )
        v.push_back( i );

    auto const obj_begin{ reinterpret_cast<std::uintptr_t>( &v ) };
    auto const obj_end  { obj_begin + sizeof( v ) };
    auto data_addr{ reinterpret_cast<std::uintptr_t>( v.data() ) };
    EXPECT_GE( data_addr, obj_begin );
    EXPECT_LT( data_addr, obj_end   );

    v.push_back( 4 );
    data_addr = reinterpret_cast<std::uintptr_t>( v.data() );
    EXPECT_TRUE( data_addr < obj_begin || data_addr >= obj_end );

    for ( int i{ 0 }; i < 5; ++i )
        EXPECT_EQ( v[ i ], i );
}

TEST( small_vector_embedded, move_from_inline )
{
    emb_small_vector<int, 8> src;
    for ( int i{ 0 }; i < 4; ++i )
        src.push_back( i * 10 );

    emb_small_vector<int, 8> dst{ std::move( src ) };
    EXPECT_EQ( dst.size(), 4u );
    EXPECT_EQ( src.size(), 0u );
    for ( int i{ 0 }; i < 4; ++i )
        EXPECT_EQ( dst[ i ], i * 10 );
}

TEST( small_vector_embedded, move_from_heap )
{
    emb_small_vector<int, 2> src;
    for ( int i{ 0 }; i < 10; ++i )
        src.push_back( i );

    auto const heap_ptr{ src.data() };
    emb_small_vector<int, 2> dst{ std::move( src ) };
    EXPECT_EQ( dst.size(), 10u );
    EXPECT_EQ( src.size(), 0u );
    EXPECT_EQ( dst.data(), heap_ptr );
    for ( int i{ 0 }; i < 10; ++i )
        EXPECT_EQ( dst[ i ], i );
}

TEST( small_vector_embedded, copy_from_inline )
{
    emb_small_vector<int, 8> src;
    for ( int i{ 0 }; i < 4; ++i )
        src.push_back( i );

    emb_small_vector<int, 8> dst{ src };
    EXPECT_EQ( dst.size(), 4u );
    EXPECT_EQ( src.size(), 4u );
    EXPECT_NE( dst.data(), src.data() );
    for ( int i{ 0 }; i < 4; ++i )
        EXPECT_EQ( dst[ i ], src[ i ] );
}

TEST( small_vector_embedded, copy_from_heap )
{
    emb_small_vector<int, 2> src;
    for ( int i{ 0 }; i < 10; ++i )
        src.push_back( i );

    emb_small_vector<int, 2> dst{ src };
    EXPECT_EQ( dst.size(), 10u );
    EXPECT_NE( dst.data(), src.data() );
    for ( int i{ 0 }; i < 10; ++i )
        EXPECT_EQ( dst[ i ], src[ i ] );
}

TEST( small_vector_embedded, move_assign_inline_to_inline )
{
    emb_small_vector<int, 8> a{ 1, 2, 3 };
    emb_small_vector<int, 8> b{ 10, 20 };
    b = std::move( a );
    EXPECT_EQ( b.size(), 3u );
    EXPECT_EQ( b[ 0 ], 1 );
    EXPECT_EQ( a.size(), 0u );
}

TEST( small_vector_embedded, move_assign_heap_to_inline )
{
    emb_small_vector<int, 2> a;
    for ( int i{ 0 }; i < 10; ++i )
        a.push_back( i );

    emb_small_vector<int, 2> b{ 1 };
    b = std::move( a );
    EXPECT_EQ( b.size(), 10u );
    EXPECT_EQ( a.size(), 0u );
    for ( int i{ 0 }; i < 10; ++i )
        EXPECT_EQ( b[ i ], i );
}

TEST( small_vector_embedded, move_assign_inline_to_heap )
{
    emb_small_vector<int, 4> a{ 1, 2 };
    emb_small_vector<int, 4> b;
    for ( int i{ 0 }; i < 10; ++i )
        b.push_back( i );

    b = std::move( a );
    EXPECT_EQ( b.size(), 2u );
    EXPECT_EQ( b[ 0 ], 1 );
    EXPECT_EQ( a.size(), 0u );
}

TEST( small_vector_embedded, move_assign_heap_to_heap )
{
    emb_small_vector<int, 2> a;
    emb_small_vector<int, 2> b;
    for ( int i{ 0 }; i < 10; ++i )
        a.push_back( i );
    for ( int i{ 0 }; i < 5; ++i )
        b.push_back( i * 100 );

    b = std::move( a );
    EXPECT_EQ( b.size(), 10u );
    EXPECT_EQ( a.size(), 0u );
    for ( int i{ 0 }; i < 10; ++i )
        EXPECT_EQ( b[ i ], i );
}

TEST( small_vector_embedded, erase_if_free_function )
{
    emb_small_vector<int, 8> v{ 1, 2, 3, 4, 5, 6 };
    auto const removed{ erase_if( v, []( int x ) { return x % 2 == 0; } ) };
    EXPECT_EQ( removed, 3u );
    EXPECT_EQ( v.size(), 3u );
    EXPECT_EQ( v[ 0 ], 1 );
    EXPECT_EQ( v[ 1 ], 3 );
    EXPECT_EQ( v[ 2 ], 5 );
}

TEST( small_vector_embedded, erase_free_function )
{
    emb_small_vector<int, 8> v{ 1, 2, 3, 2, 4, 2 };
    auto const removed{ erase( v, 2 ) };
    EXPECT_EQ( removed, 3u );
    EXPECT_EQ( v.size(), 3u );
    EXPECT_EQ( v[ 0 ], 1 );
    EXPECT_EQ( v[ 1 ], 3 );
    EXPECT_EQ( v[ 2 ], 4 );
}

TEST( small_vector_embedded, stress_push_clear_push )
{
    emb_small_vector<int, 4> v;
    for ( int i{ 0 }; i < 1000; ++i )
        v.push_back( i );
    EXPECT_EQ( v.size(), 1000u );

    v.clear();
    EXPECT_EQ( v.size(), 0u );

    for ( int i{ 0 }; i < 500; ++i )
        v.push_back( i * 2 );
    EXPECT_EQ( v.size(), 500u );
    EXPECT_EQ( v[ 0 ], 0 );
    EXPECT_EQ( v[ 499 ], 998 );
}

TEST( small_vector_embedded, trivially_relocatable )
{
    static_assert(  is_trivially_moveable<emb_small_vector<int, 4>> );
    static_assert(  is_trivially_moveable<emb_small_vector<int, 16>> );
    static_assert(  is_trivially_moveable<small_vector<int, 4, std::uint32_t, emb_opts>> );
}

TEST( small_vector_embedded, reserve_inline )
{
    emb_small_vector<int, 8> v;
    v.reserve( 4 );
    EXPECT_GE( v.capacity(), 4u );

    auto const obj_begin{ reinterpret_cast<std::uintptr_t>( &v ) };
    auto const obj_end  { obj_begin + sizeof( v ) };
    auto const data_addr{ reinterpret_cast<std::uintptr_t>( v.data() ) };
    EXPECT_GE( data_addr, obj_begin );
    EXPECT_LT( data_addr, obj_end   );
}

TEST( small_vector_embedded, reserve_heap )
{
    emb_small_vector<int, 4> v;
    v.reserve( 100 );
    EXPECT_GE( v.capacity(), 100u );
    EXPECT_EQ( v.size(), 0u );

    for ( int i{ 0 }; i < 100; ++i )
        v.push_back( i );
    EXPECT_EQ( v.size(), 100u );
}

TEST( small_vector_embedded, sizeof_no_worse_than_compact_lsb )
{
    // embedded stores size inside the union (common initial sequence) ->
    // no external size_ field. Should never be larger than compact_lsb.
    using emb_sv = emb_small_vector<int, 4>;
    using lsb_sv = lsb_small_vector<int, 4>;
    EXPECT_LE( sizeof( emb_sv ), sizeof( lsb_sv ) );
}

////////////////////////////////////////////////////////////////////////////////
// Non-trivially-moveable type tests -- exercises the new generalized paths.
////////////////////////////////////////////////////////////////////////////////

static std::atomic<int> nontrivial_live_count{ 0 };

struct nontrivial
{
    int value;
    explicit nontrivial( int v = 0 ) noexcept : value{ v } { nontrivial_live_count.fetch_add( 1, std::memory_order_relaxed ); }
    nontrivial( nontrivial const & o ) noexcept : value{ o.value } { nontrivial_live_count.fetch_add( 1, std::memory_order_relaxed ); }
    nontrivial( nontrivial && o ) noexcept : value{ o.value } { o.value = -1; nontrivial_live_count.fetch_add( 1, std::memory_order_relaxed ); }
    ~nontrivial() noexcept { nontrivial_live_count.fetch_sub( 1, std::memory_order_relaxed ); }
    nontrivial & operator=( nontrivial const & o ) noexcept { value = o.value; return *this; }
    nontrivial & operator=( nontrivial && o ) noexcept { value = o.value; o.value = -1; return *this; }
};
// Destructor always decrements counter (even when moved-from), so skip-destroy is unsafe.
template <> constexpr bool trivially_destructible_after_move_assignment<nontrivial>{ false };

static_assert( !is_trivially_moveable<nontrivial> );
static_assert( !is_trivially_moveable<small_vector<nontrivial, 4>> );

// Use embedded layout (default for small sz_t) as the canonical non-trivial test
template <std::uint32_t N>
using nt_small_vector = small_vector<nontrivial, N>;

TEST( small_vector_nontrivial, push_back_inline )
{
    auto const baseline{ nontrivial_live_count.load() };
    {
        nt_small_vector<8> v;
        v.push_back( nontrivial{ 10 } );
        v.push_back( nontrivial{ 20 } );
        v.push_back( nontrivial{ 30 } );
        EXPECT_EQ( v.size(), 3u );
        EXPECT_EQ( v[ 0 ].value, 10 );
        EXPECT_EQ( v[ 1 ].value, 20 );
        EXPECT_EQ( v[ 2 ].value, 30 );
        EXPECT_EQ( nontrivial_live_count.load() - baseline, 3 );
    }
    EXPECT_EQ( nontrivial_live_count.load(), baseline );
}

TEST( small_vector_nontrivial, inline_to_heap_transition )
{
    auto const baseline{ nontrivial_live_count.load() };
    {
        nt_small_vector<2> v;
        v.push_back( nontrivial{ 1 } );
        v.push_back( nontrivial{ 2 } );
        EXPECT_EQ( nontrivial_live_count.load() - baseline, 2 );

        // This triggers inline->heap spill
        v.push_back( nontrivial{ 3 } );
        EXPECT_EQ( v.size(), 3u );
        EXPECT_EQ( v[ 0 ].value, 1 );
        EXPECT_EQ( v[ 1 ].value, 2 );
        EXPECT_EQ( v[ 2 ].value, 3 );
        EXPECT_EQ( nontrivial_live_count.load() - baseline, 3 );
    }
    EXPECT_EQ( nontrivial_live_count.load(), baseline );
}

TEST( small_vector_nontrivial, move_from_inline )
{
    auto const baseline{ nontrivial_live_count.load() };
    {
        nt_small_vector<8> src;
        src.push_back( nontrivial{ 10 } );
        src.push_back( nontrivial{ 20 } );
        EXPECT_EQ( nontrivial_live_count.load() - baseline, 2 );

        nt_small_vector<8> dst{ std::move( src ) };
        EXPECT_EQ( dst.size(), 2u );
        EXPECT_EQ( src.size(), 0u );
        EXPECT_EQ( dst[ 0 ].value, 10 );
        EXPECT_EQ( dst[ 1 ].value, 20 );
        EXPECT_EQ( nontrivial_live_count.load() - baseline, 2 );
    }
    EXPECT_EQ( nontrivial_live_count.load(), baseline );
}

TEST( small_vector_nontrivial, move_from_heap )
{
    auto const baseline{ nontrivial_live_count.load() };
    {
        nt_small_vector<2> src;
        for ( int i{ 0 }; i < 10; ++i )
            src.push_back( nontrivial{ i * 100 } );
        EXPECT_EQ( nontrivial_live_count.load() - baseline, 10 );

        auto const heap_ptr{ src.data() };
        nt_small_vector<2> dst{ std::move( src ) };
        EXPECT_EQ( dst.size(), 10u );
        EXPECT_EQ( src.size(), 0u );
        EXPECT_EQ( dst.data(), heap_ptr ); // pointer stolen, not elements moved
        EXPECT_EQ( nontrivial_live_count.load() - baseline, 10 );
    }
    EXPECT_EQ( nontrivial_live_count.load(), baseline );
}

TEST( small_vector_nontrivial, move_assign_inline_to_inline )
{
    auto const baseline{ nontrivial_live_count.load() };
    {
        nt_small_vector<8> a;
        a.push_back( nontrivial{ 1 } );
        a.push_back( nontrivial{ 2 } );
        a.push_back( nontrivial{ 3 } );

        nt_small_vector<8> b;
        b.push_back( nontrivial{ 10 } );
        EXPECT_EQ( nontrivial_live_count.load() - baseline, 4 );

        b = std::move( a );
        EXPECT_EQ( b.size(), 3u );
        EXPECT_EQ( a.size(), 0u );
        EXPECT_EQ( b[ 0 ].value, 1 );
        EXPECT_EQ( b[ 1 ].value, 2 );
        EXPECT_EQ( b[ 2 ].value, 3 );
        EXPECT_EQ( nontrivial_live_count.load() - baseline, 3 );
    }
    EXPECT_EQ( nontrivial_live_count.load(), baseline );
}

TEST( small_vector_nontrivial, move_assign_heap_to_heap )
{
    auto const baseline{ nontrivial_live_count.load() };
    {
        nt_small_vector<2> a;
        nt_small_vector<2> b;
        for ( int i{ 0 }; i < 10; ++i )
            a.push_back( nontrivial{ i } );
        for ( int i{ 0 }; i < 5; ++i )
            b.push_back( nontrivial{ i * 100 } );
        EXPECT_EQ( nontrivial_live_count.load() - baseline, 15 );

        b = std::move( a );
        EXPECT_EQ( b.size(), 10u );
        EXPECT_EQ( a.size(), 0u );
        EXPECT_EQ( nontrivial_live_count.load() - baseline, 10 );
    }
    EXPECT_EQ( nontrivial_live_count.load(), baseline );
}

TEST( small_vector_nontrivial, copy )
{
    auto const baseline{ nontrivial_live_count.load() };
    {
        nt_small_vector<4> src;
        src.push_back( nontrivial{ 1 } );
        src.push_back( nontrivial{ 2 } );
        src.push_back( nontrivial{ 3 } );

        nt_small_vector<4> dst{ src };
        EXPECT_EQ( dst.size(), 3u );
        EXPECT_EQ( src.size(), 3u );
        EXPECT_NE( dst.data(), src.data() );
        EXPECT_EQ( nontrivial_live_count.load() - baseline, 6 );
    }
    EXPECT_EQ( nontrivial_live_count.load(), baseline );
}

TEST( small_vector_nontrivial, heap_grow_relocates_properly )
{
    // Verifies that heap-to-heap growth uses move+destroy, not realloc/memcpy
    auto const baseline{ nontrivial_live_count.load() };
    {
        nt_small_vector<2> v;
        for ( int i{ 0 }; i < 100; ++i )
            v.push_back( nontrivial{ i } );
        EXPECT_EQ( v.size(), 100u );
        EXPECT_EQ( nontrivial_live_count.load() - baseline, 100 );
        for ( int i{ 0 }; i < 100; ++i )
            EXPECT_EQ( v[ i ].value, i );
    }
    EXPECT_EQ( nontrivial_live_count.load(), baseline );
}

TEST( small_vector_nontrivial, erase )
{
    nt_small_vector<8> v;
    for ( int i{ 0 }; i < 5; ++i )
        v.push_back( nontrivial{ i } );

    v.erase( v.begin() + 1, v.begin() + 3 ); // erase [1,3)
    EXPECT_EQ( v.size(), 3u );
    EXPECT_EQ( v[ 0 ].value, 0 );
    EXPECT_EQ( v[ 1 ].value, 3 );
    EXPECT_EQ( v[ 2 ].value, 4 );
    // Note: nontrivial is nothrow_move_assignable → trivially_destructible_after_move_assignment
    // optimization skips dtors on moved-from tail slots. Don't check live counts here.
}

TEST( small_vector_nontrivial, clear )
{
    auto const baseline{ nontrivial_live_count.load() };
    {
        nt_small_vector<4> v;
        for ( int i{ 0 }; i < 3; ++i )
            v.push_back( nontrivial{ i } );
        EXPECT_EQ( nontrivial_live_count.load() - baseline, 3 );

        v.clear();
        EXPECT_EQ( v.size(), 0u );
        EXPECT_EQ( nontrivial_live_count.load(), baseline );

        // Re-use after clear
        v.push_back( nontrivial{ 42 } );
        EXPECT_EQ( v[ 0 ].value, 42 );
    }
    EXPECT_EQ( nontrivial_live_count.load(), baseline );
}

//------------------------------------------------------------------------------
// Narrow size types
//------------------------------------------------------------------------------
// A size type no wider than the element alignment lets the size share the
// union with the inline buffer, which is what keeps the whole container down to
// the size of its heap-only representation.

template <typename T, std::uint32_t N, typename SzT>
using sized_small_vector = small_vector<T, N, SzT>;

TEST( SmallVectorNarrowSize, layoutMatchesTheHeapOnlyRepresentation )
{
    EXPECT_EQ( sizeof( sized_small_vector<std::uint16_t,  7, std::uint16_t> ),
               sizeof( heap_vector<std::uint16_t, std::uint16_t> ) );
    EXPECT_EQ( sizeof( sized_small_vector<std::uint8_t , 15, std::uint8_t > ),
               sizeof( heap_vector<std::uint8_t, std::uint8_t> ) );

    // One element past the fit grows it; that is the boundary the capacity
    // choice at a call site has to respect.
    EXPECT_GT( sizeof( sized_small_vector<std::uint16_t, 8, std::uint16_t> ),
               sizeof( sized_small_vector<std::uint16_t, 7, std::uint16_t> ) );
}

template <typename SV, std::uint32_t InlineCap>
void exerciseSizePath()
{
    SV v;
    EXPECT_TRUE( v.empty() );

    for ( std::uint32_t i{ 0 }; i < InlineCap; ++i ) {
        v.emplace_back( static_cast<typename SV::value_type>( i ) );
        EXPECT_EQ( v.size(), i + 1 );
    }
    for ( std::uint32_t i{ 0 }; i < InlineCap; ++i ) {
        EXPECT_EQ( v[ i ], static_cast<typename SV::value_type>( i ) );
    }

    // Spill to the heap and back: the size and the heap flag share one field,
    // so every transition has to preserve both.
    auto const spilled{ InlineCap + 5 };
    for ( std::uint32_t i{ InlineCap }; i < spilled; ++i ) {
        v.emplace_back( static_cast<typename SV::value_type>( i ) );
    }
    EXPECT_EQ( v.size(), spilled );
    for ( std::uint32_t i{ 0 }; i < spilled; ++i ) {
        EXPECT_EQ( v[ i ], static_cast<typename SV::value_type>( i ) );
    }

    while ( !v.empty() ) {
        v.pop_back();
    }
    EXPECT_TRUE( v.empty() );
    EXPECT_EQ( v.size(), 0 );
}

TEST( SmallVectorNarrowSize, sizeSurvivesEveryTransition )
{
    exerciseSizePath<sized_small_vector<std::uint16_t,  7, std::uint16_t>,  7>();
    exerciseSizePath<sized_small_vector<std::uint16_t,  4, std::uint16_t>,  4>();
    exerciseSizePath<sized_small_vector<std::uint8_t , 15, std::uint8_t >, 15>();
    exerciseSizePath<sized_small_vector<std::uint32_t,  3, std::uint32_t>,  3>();
}

TEST( SmallVectorNarrowSize, sizeReachesItsRepresentableMaximum )
{
    // The high bit of the size field carries the heap flag, so the largest
    // representable size is half the size type's range.
    using sv8 = sized_small_vector<std::uint8_t, 15, std::uint8_t>;
    EXPECT_EQ( sv8::max_size(), std::uint8_t{ std::numeric_limits<std::uint8_t>::max() >> 1 } );

    sv8 v;
    v.resize( sv8::max_size() );
    EXPECT_EQ( v.size(), sv8::max_size() );
    v.back() = 42;
    EXPECT_EQ( v.back(), 42 );
    v.clear();
    EXPECT_TRUE( v.empty() );
}

TEST( SmallVectorNarrowSize, everyLayoutInstantiatesWithANarrowSizeType )
{
    exerciseSizePath<small_vector<std::uint8_t, 4, std::uint8_t, msb_opts>, 4>();
    exerciseSizePath<small_vector<std::uint8_t, 4, std::uint8_t, lsb_opts>, 4>();
    exerciseSizePath<small_vector<std::uint8_t, 4, std::uint8_t, emb_opts>, 4>();

    using msb8 = small_vector<std::uint8_t, 4, std::uint8_t, msb_opts>;
    EXPECT_EQ( msb8::max_size(), std::uint8_t{ std::numeric_limits<std::uint8_t>::max() >> 1 } );
}

TEST( SmallVectorNarrowSize, geometricGrowthReachesTheRepresentableMaximum )
{
    // Geometric growth overshoots the ceiling on the last few steps; the
    // overshoot is clamped, so appending all the way up to max_size() is legal.
    using sv8 = sized_small_vector<std::uint8_t, 15, std::uint8_t>;
    sv8 v;
    for ( std::uint32_t i{ 0 }; i < sv8::max_size(); ++i )
        v.push_back( static_cast<std::uint8_t>( i ) );
    EXPECT_EQ( v.size    (), sv8::max_size() );
    EXPECT_GE( v.capacity(), sv8::max_size() );
    EXPECT_EQ( v[ 0 ], 0 );
    EXPECT_EQ( v.back(), static_cast<std::uint8_t>( sv8::max_size() - 1 ) );
}

#if PSI_MALLOC_OVERCOMMIT != PSI_OVERCOMMIT_Full
TEST( SmallVectorNarrowSize, sizingPastTheRepresentableMaximumIsRefused )
{
    // Where the library is allowed to report allocation limits at all, a size
    // the layout cannot encode is reported rather than silently truncated.
    using sv8 = sized_small_vector<std::uint8_t, 15, std::uint8_t>;
    auto constexpr past_it{ static_cast<std::uint8_t>( sv8::max_size() + 1 ) };

    sv8 v;
    EXPECT_THROW( v.resize ( past_it ), std::length_error );
    EXPECT_THROW( v.reserve( past_it ), std::length_error );
    EXPECT_THROW( (void)sv8( past_it ), std::length_error );
    EXPECT_EQ( v.size(), 0 );

    // A `size() + delta` sum past what the counter can express at all is
    // refused as well, rather than wrapped into a small length (4 + 255 is 3).
    v.resize( 4 );
    EXPECT_THROW( v.grow_by( std::uint8_t{ 255 }, value_init ), std::length_error );
    EXPECT_EQ( v.size(), 4 );
}

TEST( SmallVectorNarrowSize, appendingPastTheRepresentableMaximumIsRefused )
{
    using sv8 = sized_small_vector<std::uint8_t, 15, std::uint8_t>;
    sv8 v;
    v.resize( sv8::max_size() );
    EXPECT_THROW( v.push_back( 1 ), std::length_error );
    EXPECT_EQ( v.size(), sv8::max_size() );
}

TEST( SmallVectorNarrowSize, aWideElementIsCappedByWhatTheCounterExpressesInBytes )
{
    // The heap block has to be expressible in bytes in the counter's type, so a
    // 16-byte element over a uint8_t counter tops out at 15 elements - well
    // below what the size field itself can hold. Growing past that is reported
    // on every growth verb instead of overflowing the block.
    struct wide { void const * p; bool b; };
    static_assert( sizeof( wide ) == 16 );
    using sv = sized_small_vector<wide, 4, std::uint8_t>;
    auto constexpr bytes_max{ std::numeric_limits<std::uint8_t>::max() / sizeof( wide ) };
    static_assert( sv::max_size() == bytes_max );

    sv v;
    for ( auto i{ 0uz }; i < bytes_max; ++i )
        v.push_back( wide{ nullptr, true } );
    EXPECT_EQ( v.size(), bytes_max );
    EXPECT_THROW( v.push_back( wide{} )         , std::length_error );
    EXPECT_THROW( v.resize   ( static_cast<std::uint8_t>( bytes_max + 1 ) ), std::length_error );
    EXPECT_THROW( v.reserve  ( static_cast<std::uint8_t>( bytes_max + 1 ) ), std::length_error );
    EXPECT_EQ( v.size(), bytes_max );
    EXPECT_TRUE( v.back().b ); // the filled block is intact
}
#endif

//------------------------------------------------------------------------------
// Inline capacity that the heap-only representation already pays for
//------------------------------------------------------------------------------

inline constexpr sbo_options packed_opts{ .pack_inline_size = true };

template <typename T, typename SzT, std::uint32_t Expected, sbo_options Options = sbo_options{}>
void expectFreeCapacity()
{
    static_assert( free_inline_capacity<T, SzT, Options>() == Expected );
    static_assert( sizeof( free_small_vector<T, SzT, Options> ) == sizeof( heap_vector<T, SzT> ) );
    // Expected is the largest fit, not merely a fit.
    static_assert( sizeof( small_vector<T, Expected + 1, SzT, Options> ) > sizeof( heap_vector<T, SzT> ) );

    free_small_vector<T, SzT, Options> v;
    EXPECT_EQ( v.capacity(), Expected );
    EXPECT_EQ( sizeof( v ), sizeof( heap_vector<T, SzT> ) );
}

TEST( SmallVectorFreeCapacity, costsNothingOverTheHeapOnlyFootprint )
{
    expectFreeCapacity<std::uint8_t , std::uint8_t , 15>();
    expectFreeCapacity<std::uint8_t , std::uint16_t, 14>();
    expectFreeCapacity<std::uint8_t , std::uint32_t, 12>();
    expectFreeCapacity<std::uint8_t , std::uint64_t, 16>();
    expectFreeCapacity<std::uint16_t, std::uint16_t,  7>();
    expectFreeCapacity<std::uint16_t, std::uint32_t,  6>();
    expectFreeCapacity<std::uint16_t, std::uint64_t,  8>();
    expectFreeCapacity<std::uint32_t, std::uint32_t,  3>();
    expectFreeCapacity<std::uint32_t, std::uint64_t,  4>();
    expectFreeCapacity<std::uint64_t, std::uint32_t,  1>();
    expectFreeCapacity<std::uint64_t, std::uint64_t,  2>();
    expectFreeCapacity<double       , std::uint32_t,  1>();
}

TEST( SmallVectorFreeCapacity, packedInlineSizeBuysCapacityWhereAlignmentLeavesRoom )
{
    // The inline arm cannot count past N, so one byte covers every capacity a
    // pointer-sized budget can hold -- but alignof( T ) pads that byte straight
    // back out to the size type's width whenever T is at least as wide, which
    // is why the second half of this table is unmoved.
    expectFreeCapacity<std::uint8_t , std::uint16_t, 15, packed_opts>();
    expectFreeCapacity<std::uint8_t , std::uint32_t, 15, packed_opts>();
    expectFreeCapacity<std::uint8_t , std::uint64_t, 23, packed_opts>();
    expectFreeCapacity<std::uint16_t, std::uint32_t,  7, packed_opts>();
    expectFreeCapacity<std::uint16_t, std::uint64_t, 11, packed_opts>();
    expectFreeCapacity<std::uint32_t, std::uint64_t,  5, packed_opts>();

    expectFreeCapacity<std::uint8_t , std::uint8_t , 15, packed_opts>();
    expectFreeCapacity<std::uint16_t, std::uint16_t,  7, packed_opts>();
    expectFreeCapacity<std::uint32_t, std::uint32_t,  3, packed_opts>();
    expectFreeCapacity<std::uint64_t, std::uint32_t,  1, packed_opts>();
    expectFreeCapacity<std::uint64_t, std::uint64_t,  2, packed_opts>();
}

//! Distance from the object to its first inline element -- i.e. what the
//! inline arm spends on its size field, the whole subject of the narrowing.
template <typename T, typename SzT, std::size_t ExpectedOffset, sbo_options Options = packed_opts>
void expectInlineElementsOffset()
{
    free_small_vector<T, SzT, Options> v;
    auto const offset
    {
        static_cast<std::size_t>
        (
            reinterpret_cast<char const *>( v.data() ) - reinterpret_cast<char const *>( &v )
        )
    };
    EXPECT_EQ( offset, ExpectedOffset );
}

TEST( SmallVectorFreeCapacity, packedInlineSizeMovesTheElementsAndNothingElseDoes )
{
    expectInlineElementsOffset<std::uint8_t , std::uint16_t, 1>();
    expectInlineElementsOffset<std::uint8_t , std::uint32_t, 1>();
    expectInlineElementsOffset<std::uint8_t , std::uint64_t, 1>();
    expectInlineElementsOffset<std::uint16_t, std::uint32_t, 2>();
    expectInlineElementsOffset<std::uint16_t, std::uint64_t, 2>();
    expectInlineElementsOffset<std::uint32_t, std::uint64_t, 4>();

    // Packed but pinned by alignment: the elements already start at
    // sizeof( SzT ), so both arms keep the same size type and every accessor
    // stays a plain shift.
    expectInlineElementsOffset<std::uint8_t , std::uint8_t , sizeof( std::uint8_t  )>();
    expectInlineElementsOffset<std::uint16_t, std::uint16_t, sizeof( std::uint16_t )>();
    expectInlineElementsOffset<std::uint32_t, std::uint32_t, sizeof( std::uint32_t )>();
    expectInlineElementsOffset<std::uint64_t, std::uint32_t, sizeof( std::uint64_t )>();
    expectInlineElementsOffset<std::uint64_t, std::uint64_t, sizeof( std::uint64_t )>();

    // Unpacked: the size field keeps the heap arm's width everywhere.
    expectInlineElementsOffset<std::uint8_t , std::uint32_t, sizeof( std::uint32_t ), sbo_options{}>();
    expectInlineElementsOffset<std::uint16_t, std::uint64_t, sizeof( std::uint64_t ), sbo_options{}>();
    expectInlineElementsOffset<std::uint32_t, std::uint64_t, sizeof( std::uint64_t ), sbo_options{}>();
}

//! A narrowed inline size field abuts the elements, so a saturated buffer puts
//! the widest element bit pattern in the bytes a heap-width read picks up.
template <typename T, typename SzT, std::uint32_t InlineCap>
void expectElementBytesStayOutOfTheSize()
{
    using sv = free_small_vector<T, SzT, packed_opts>;
    static_assert( free_inline_capacity<T, SzT, packed_opts>() == InlineCap );

    sv v;
    for ( std::uint32_t i{ 0 }; i < InlineCap; ++i )
    {
        v.emplace_back( std::numeric_limits<T>::max() );
        EXPECT_EQ( v.size(), i + 1 );
        EXPECT_FALSE( v.empty() );
    }
    EXPECT_EQ( v.capacity(), InlineCap );

    v.emplace_back( std::numeric_limits<T>::max() );
    EXPECT_EQ( v.size(), InlineCap + 1 );
    EXPECT_GT( v.capacity(), InlineCap );

    // Back to the inline arm over a field the heap arm wrote at its own width.
    sv small;
    small.emplace_back( T{ 1 } );
    v = std::move( small );
    EXPECT_EQ( v.size    (), 1 );
    EXPECT_EQ( v.capacity(), InlineCap );
    EXPECT_EQ( v[ 0 ], T{ 1 } );

    while ( !v.empty() )
        v.pop_back();
    EXPECT_EQ( v.size(), 0 );
}

TEST( SmallVectorFreeCapacity, elementBytesDoNotLeakIntoTheSize )
{
    expectElementBytesStayOutOfTheSize<std::uint8_t , std::uint32_t, 15>();
    expectElementBytesStayOutOfTheSize<std::uint8_t , std::uint64_t, 23>();
    expectElementBytesStayOutOfTheSize<std::uint16_t, std::uint64_t, 11>();
    expectElementBytesStayOutOfTheSize<std::uint32_t, std::uint64_t,  5>();
}

template <typename T, typename SzT, std::uint32_t N>
void expectEmptyTracksBothArms()
{
    small_vector<T, N, SzT, packed_opts> v;
    EXPECT_TRUE( v.empty() );

    v.push_back( T{ 1 } );
    EXPECT_FALSE( v.empty() );
    // The element sits in the bytes a size read covers, so those bits stay set
    // after the clear: emptiness must come from the size field alone.
    v.clear();
    EXPECT_TRUE( v.empty() );

    auto const inlineCapacity{ v.capacity() };
    for ( std::uint32_t i{ 0 }; i <= inlineCapacity; ++i )
        v.push_back( static_cast<T>( i ) );
    EXPECT_GT( v.capacity(), inlineCapacity ); // spilled
    EXPECT_FALSE( v.empty() );
    // Emptied while still on the heap -- the arm keeps its buffer, so the whole
    // encoded word is the flag.
    v.clear();
    EXPECT_TRUE( v.empty() );
}

TEST( SmallVectorFreeCapacity, emptyAnswersFromTheLiveArmsOwnField )
{
    expectEmptyTracksBothArms<std::uint8_t , std::uint32_t, 15>();
    expectEmptyTracksBothArms<std::uint8_t , std::uint64_t, 23>();
    expectEmptyTracksBothArms<std::uint16_t, std::uint64_t, 11>();
}

TEST( SmallVectorFreeCapacity, doesNotCostHeapRange )
{
    // The inline capacity and the heap arm's counting range are independent:
    // the free capacity below comes with the size type's full range, not with
    // the range a narrower size type would leave.
    using wide = free_small_vector<std::uint16_t, std::uint32_t>;
    using narrow = free_small_vector<std::uint16_t, std::uint16_t>;
    static_assert( sizeof( wide ) == sizeof( narrow ) );
    static_assert( wide::max_size() == ( std::numeric_limits<std::uint32_t>::max() >> 1 ) );
    static_assert( narrow::max_size() == ( std::numeric_limits<std::uint16_t>::max() >> 1 ) );
    EXPECT_GT( wide::max_size(), narrow::max_size() );
}

template <typename T, typename SzT, std::uint32_t N>
void expectAutoSelectIsSmallest()
{
    using selected = small_vector<T, N, SzT>;
    static_assert( sizeof( selected ) <= sizeof( small_vector<T, N, SzT, msb_opts> ) );
    static_assert( sizeof( selected ) <= sizeof( small_vector<T, N, SzT, lsb_opts> ) );
    static_assert( sizeof( selected ) == sizeof( small_vector<T, N, SzT, emb_opts> ) );
}

TEST( SmallVectorFreeCapacity, autoSelectTakesTheSmallestLayout )
{
    expectAutoSelectIsSmallest<std::uint8_t , std::uint8_t , 15>();
    expectAutoSelectIsSmallest<std::uint8_t , std::uint32_t, 12>();
    expectAutoSelectIsSmallest<std::uint16_t, std::uint32_t,  6>();
    expectAutoSelectIsSmallest<std::uint32_t, std::uint32_t,  3>();
    expectAutoSelectIsSmallest<std::uint64_t, std::uint32_t,  1>();
    expectAutoSelectIsSmallest<std::uint64_t, std::uint64_t,  2>();
}

TEST( SmallVectorFreeCapacity, reportsZeroWhenNothingFits )
{
    // An element that alone overruns the whole budget.
    static_assert( free_inline_capacity<std::pair<std::uint8_t, void *>>() == 0 );

    // Asking for a layout that keeps the size outside the union: it costs a
    // word at every N, which is the whole slack for a heap-only footprint of
    // pointer + size + capacity.
    static_assert( free_inline_capacity<std::uint32_t, std::uint32_t, msb_opts>() == 0 );
    static_assert( free_inline_capacity<std::uint32_t, std::uint32_t, lsb_opts>() == 0 );
}

TEST( SmallVectorFreeCapacity, behavesLikeAnExplicitlySizedSmallVector )
{
    exerciseSizePath<free_small_vector<std::uint16_t, std::uint16_t>,  7>();
    exerciseSizePath<free_small_vector<std::uint8_t , std::uint8_t >, 15>();
    exerciseSizePath<free_small_vector<std::uint32_t, std::uint32_t>,  3>();
    exerciseSizePath<free_small_vector<std::uint8_t , std::uint32_t, packed_opts>, 15>();
    exerciseSizePath<free_small_vector<std::uint16_t, std::uint64_t, packed_opts>, 11>();
    exerciseSizePath<free_small_vector<std::uint32_t, std::uint64_t, packed_opts>,  5>();
}


//------------------------------------------------------------------------------
} // namespace psi::vm
//------------------------------------------------------------------------------
