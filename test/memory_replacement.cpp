////////////////////////////////////////////////////////////////////////////////
///
/// \file memory_replacement.cpp
/// ----------------------------
///
/// A program that defines the functions of allocators/memory.hpp itself: every
/// container without an allocator of its own uses them, and keeps its elements
/// when they refuse.
///
////////////////////////////////////////////////////////////////////////////////
//------------------------------------------------------------------------------
#include <psi/vm/align.hpp>
#include <psi/vm/allocators/crt_memory.hpp>
#include <psi/vm/allocators/memory.hpp>
#include <psi/vm/containers/box.hpp>
#include <psi/vm/containers/dynamic_bitset.hpp>
#include <psi/vm/containers/flat_set.hpp>
#include <psi/vm/containers/heap_vector.hpp>
#include <psi/vm/containers/ranked_bitset.hpp>
#include <psi/vm/containers/small_vector.hpp>
#include <psi/vm/containers/thin_vector.hpp>

#include <gtest/gtest.h>

#include <cstddef>
#include <cstdint>
#include <cstring>
#include <map>
#include <new>
#include <string>
//------------------------------------------------------------------------------
namespace
{
    std::map<void const *, std::size_t> blocks; // the alignment of every block
    bool                                refuse       { false };
    int                                 allocations  { 0 };
    int                                 reallocations{ 0 };
    int                                 trims        { 0 };

    // What allocators/memory.hpp says the functions are asked for.
    void expect_allowed( std::size_t const size, std::size_t const alignment )
    {
        if ( ( alignment > 8 ) && ( alignment <= 16 ) )
            EXPECT_GE( size, 16U ) << "alignment " << alignment;
    }

    // An over-aligned block has one alignment, an ordinary one any up to 16.
    void expect_known( void const * const block, std::size_t const alignment )
    {
        auto const known{ blocks.find( block ) };
        ASSERT_NE( known, blocks.end() );
        if ( ( known->second > 16 ) || ( alignment > 16 ) )
            EXPECT_EQ( known->second, alignment );
    }

    // What a new block and the new part of an enlarged one hold is unspecified:
    // here it is never zero, so that nobody relies on it.
    void fill_new_part( void * const block, std::size_t const old_size, std::size_t const alignment )
    {
        auto const size{ psi::vm::detail::crt_usable_size( block, alignment ) };
        if ( size > old_size )
            std::memset( static_cast<std::byte *>( block ) + old_size, 0xA5, size - old_size );
    }
} // anonymous namespace

namespace psi::vm::memory
{
    void * allocate( std::size_t const size, std::size_t const alignment ) noexcept
    {
        expect_allowed( size, alignment );
        if ( refuse )
            return nullptr;
        ++allocations;
        auto * const block{ detail::crt_allocate( size, alignment ) };
        fill_new_part( block, 0, alignment );
        blocks[ block ] = alignment;
        return block;
    }
    void * reallocate( void * const block, std::size_t const size, std::size_t const alignment ) noexcept
    {
        expect_known( block, alignment );
        expect_allowed( size, alignment );
        EXPECT_NE( size, 0U );
        if ( refuse )
            return ( size <= detail::crt_usable_size( block, alignment ) ) ? block : nullptr;
        ++reallocations;
        blocks.erase( block );
        auto const old_size{ detail::crt_usable_size( block, alignment ) };
        auto * const resized{ detail::crt_reallocate( block, size, alignment ) };
        fill_new_part( resized, old_size, alignment );
        blocks[ resized ] = alignment;
        return resized;
    }
    void deallocate( void * const block, std::size_t const alignment ) noexcept
    {
        expect_known( block, alignment );
        blocks.erase( block );
        detail::crt_deallocate( block, alignment );
    }
    std::size_t usable_size( void const * const block, std::size_t const alignment ) noexcept
    {
        expect_known( block, alignment );
        return detail::crt_usable_size( block, alignment );
    }
    void trim() noexcept { ++trims; }
} // namespace psi::vm::memory

namespace psi::vm
{
//------------------------------------------------------------------------------

namespace
{
    struct alignas( 64 ) over_aligned
    {
        over_aligned( int const v = 0 ) : value{ v } {}
        bool operator==( over_aligned const & ) const = default;
        int value;
    };

    template <typename T>
    T make( int const i )
    {
        if constexpr ( std::is_same_v<T, std::string> )
            return std::string( 40, 'x' ) + std::to_string( i );
        else
            return T( i );
    }

    template <typename Vector>
    void expect_elements( Vector const & vec, int const count )
    {
        ASSERT_EQ( vec.size(), static_cast<std::size_t>( count ) );
        for ( int i{ 0 }; i < count; ++i )
            EXPECT_EQ( vec.data()[ i ], make<typename Vector::value_type>( i ) );
    }
} // anonymous namespace

template <typename Vector>
class memory_replacement : public testing::Test {};

using tested_vectors = testing::Types<
    heap_vector <int             >,
    heap_vector <std::string     >,
    heap_vector <over_aligned    >,
    small_vector<int         , 2 >,
    small_vector<std::string , 2 >,
    small_vector<over_aligned, 2 >,
    thin_vector <int             >,
    thin_vector <std::string     >,
    thin_vector <over_aligned    >
>;
TYPED_TEST_SUITE( memory_replacement, tested_vectors );

TYPED_TEST( memory_replacement, is_what_a_vector_uses )
{
    using T = typename TypeParam::value_type;
    {
        auto const calls_before{ allocations + reallocations };
        TypeParam vec;
        for ( int i{ 0 }; i < 1000; ++i )
            vec.push_back( make<T>( i ) );
        EXPECT_EQ( blocks.size(), 1U );
        EXPECT_GT( allocations + reallocations, calls_before + 1 );
        while ( vec.size() > 10 )
            vec.pop_back();
        vec.shrink_to_fit();
        EXPECT_LT( vec.capacity(), 1000U );
        expect_elements( vec, 10 );
        EXPECT_EQ( blocks.size(), 1U );
    }
    EXPECT_TRUE( blocks.empty() );
}

#if PSI_MALLOC_OVERCOMMIT != PSI_OVERCOMMIT_Full // under it they may not refuse
TYPED_TEST( memory_replacement, can_refuse )
{
    using T = typename TypeParam::value_type;
    TypeParam vec;
    for ( int i{ 0 }; i < 100; ++i )
        vec.push_back( make<T>( i ) );
    refuse = true;
    EXPECT_THROW( vec.reserve( 100'000 ), std::bad_alloc );
    expect_elements( vec, 100 );
    while ( vec.size() > 10 )
        vec.pop_back();
    vec.shrink_to_fit();
    expect_elements( vec, 10 );
    refuse = false;
    vec.reserve( 100'000 );
    expect_elements( vec, 10 );
}
#endif

// Fewer than 16 bytes with a 16 byte alignment, and emptied blocks, on every
// way to the functions. These check what they are given.
TEST( memory_replacement_of, small_blocks_with_a_16_byte_alignment )
{
    {
        default_allocator<std::byte> allocator;
        auto * block{ allocator.allocate<16>( 1 ) };
        block = allocator.grow_to  <16>( block, 1, 8 );
        block = allocator.shrink_to<16>( block, 8, 1 );
        EXPECT_EQ( allocator.shrink_to<16>( block, 1, 0 ), nullptr );
        // (with a smaller alignment no rule about 16 bytes hides a size of 0)
        block = allocator.allocate <4>( 4 );
        EXPECT_EQ( allocator.shrink_to<4>( block, 4, 0 ), nullptr );
        EXPECT_TRUE( blocks.empty() );
    }
    auto const grow_and_empty{ []<typename Vector>( Vector vec )
    {
        for ( int i{ 0 }; i < 3; ++i )
            vec.push_back( i );
        vec.pop_back();
        vec.shrink_to_fit();
        vec.clear();
        vec.shrink_to_fit();
        EXPECT_TRUE( blocks.empty() );
    } };
    using aligned_heap_vector = vector<heap_storage<int, std::size_t, void, heap_options{ .alignment = 16 }>>;
    using aligned_small_vector = small_vector<int, 1, std::uint32_t, sbo_options{ .alignment = 16 }>;
    grow_and_empty( aligned_heap_vector {} );
    grow_and_empty( aligned_heap_vector ( 1 ) );
    grow_and_empty( aligned_small_vector{} );
    grow_and_empty( aligned_small_vector( 2 ) );
}

TEST( memory_replacement_of, a_dynamic_bitset )
{
    {
        auto const bits{ 100U * dynamic_bitset::word_bits };
        dynamic_bitset set( bits );
        EXPECT_EQ( blocks.size(), 1U );
        EXPECT_TRUE( set.none() );
        set.set( 3 );
        set.resize( 2 * bits );
        EXPECT_EQ( set.count(), 1U ) << "added bits are clear";
        set.resize( 5 );
        set.resize( 2 * bits );
        EXPECT_EQ( set.count(), 1U ) << "those in memory that was kept too";

#   if PSI_MALLOC_OVERCOMMIT != PSI_OVERCOMMIT_Full // under it they may not refuse
        auto const same{ set };
        refuse = true;
        EXPECT_THROW( set.resize( 100 * bits )   , std::bad_alloc );
        EXPECT_EQ( set, same );
        EXPECT_THROW( dynamic_bitset other( bits ), std::bad_alloc );
        EXPECT_THROW( dynamic_bitset other( set  ), std::bad_alloc );
        dynamic_bitset target( std::move( set ) ); // needs none
        EXPECT_THROW( set = same, std::bad_alloc );
        EXPECT_EQ( set   , dynamic_bitset{} );
        EXPECT_EQ( target, same             );
        refuse = false;
        set = target;
        EXPECT_EQ( set, same );
#   endif
    }
    EXPECT_TRUE( blocks.empty() );
}

TEST( memory_replacement_of, a_ranked_bitset )
{
    {
        auto const bits{ 100U * dynamic_bitset::word_bits };
        dynamic_bitset set( bits, true );
        auto const same{ set };
#   if PSI_MALLOC_OVERCOMMIT != PSI_OVERCOMMIT_Full // under it they may not refuse
        refuse = true;
        EXPECT_THROW( ranked_bitset other( std::move( set ) ), std::bad_alloc );
        EXPECT_EQ( set, same );
        refuse = false;
#   endif
        ranked_bitset const ranked{ std::move( set ) };
        EXPECT_EQ( blocks.size(), 2U ) << "one for the words and the counts";
        EXPECT_EQ( ranked.rank( bits - 1 ), bits - 1 );
        ranked_bitset copy{ ranked };
        EXPECT_EQ( copy.rank( bits - 1 ), bits - 1 );
#   if PSI_MALLOC_OVERCOMMIT != PSI_OVERCOMMIT_Full
        copy = ranked_bitset{ dynamic_bitset( 7 ) };
        refuse = true;
        EXPECT_THROW( copy = ranked, std::bad_alloc );
        refuse = false;
        EXPECT_EQ( copy.size(), 7U );
#   endif
    }
    EXPECT_TRUE( blocks.empty() );
}

TEST( memory_replacement_of, other_users )
{
    {
        box<int> const value{ 42 };
        EXPECT_EQ( blocks.size(), 1U );
        flat_set<int> set;
        set.insert( 1 );
        EXPECT_EQ( blocks.size(), 2U );
    }
    EXPECT_TRUE( blocks.empty() );
    default_allocator<int>::trim();
    EXPECT_EQ( trims, 1 );
}

//------------------------------------------------------------------------------
} // namespace psi::vm
//------------------------------------------------------------------------------
