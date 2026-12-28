////////////////////////////////////////////////////////////////////////////////
///
/// \file memory.cpp
/// ----------------
///
/// The functions of allocators/memory.hpp as psi.vm itself defines them.
///
////////////////////////////////////////////////////////////////////////////////
//------------------------------------------------------------------------------
#include <psi/vm/align.hpp>
#include <psi/vm/allocators/crt.hpp>
#include <psi/vm/allocators/crt_memory.hpp>
#include <psi/vm/allocators/default_allocator.hpp>
#include <psi/vm/allocators/memory.hpp>

#include <gtest/gtest.h>

#if defined( __APPLE__ )
#   include <mach/mach.h> // task_info
#endif

#include <algorithm>
#include <cstddef>
#include <cstring>
#include <limits>
//------------------------------------------------------------------------------
namespace psi::vm
{
//------------------------------------------------------------------------------

namespace
{
    std::byte pattern( std::size_t const index ) { return static_cast<std::byte>( index * 7 + 1 ); }

    void fill( std::byte * const block, std::size_t const size )
    {
        for ( std::size_t i{ 0 }; i < size; ++i )
            block[ i ] = pattern( i );
    }
    bool is_filled( std::byte const * const block, std::size_t const size )
    {
        for ( std::size_t i{ 0 }; i < size; ++i )
        {
            if ( block[ i ] != pattern( i ) )
                return false;
        }
        return true;
    }

#if defined( __APPLE__ )
    //! The memory that the system counts against the process.
    std::size_t footprint()
    {
        task_vm_info_data_t    info;
        mach_msg_type_number_t count{ TASK_VM_INFO_COUNT };
        auto const             result{ ::task_info( ::mach_task_self(), TASK_VM_INFO, reinterpret_cast<task_info_t>( &info ), &count ) };
        EXPECT_EQ( result, KERN_SUCCESS );
        return static_cast<std::size_t>( info.phys_footprint );
    }
#endif
} // anonymous namespace

TEST( memory, a_block_keeps_its_content_and_alignment_when_it_is_resized )
{
    for ( std::size_t const alignment : { 1, 8, 16, 32, 64, 128 } )
    {
        std::size_t size{ 0 };
        void *      block{ nullptr }; // reallocate() allocates the first one
        for ( std::size_t const new_size : { 1, 8, 100, 640, 1'000'000, 3'000'000, 5'000'000, 999'999, 700, 70, 1 } )
        {
            // (see memory.hpp)
            auto const asked{ ( ( alignment > 8 ) && ( alignment <= 16 ) ) ? std::max( new_size, alignment ) : new_size };
            block = memory::reallocate( block, asked, alignment );
            ASSERT_NE( block, nullptr );
            auto * const bytes{ static_cast<std::byte *>( block ) };
            EXPECT_TRUE( is_filled( bytes, std::min( size, new_size ) ) ) << alignment << ' ' << size << ' ' << new_size;
            EXPECT_TRUE( is_aligned( block, alignment ) );
            ASSERT_GE( memory::usable_size( block, alignment ), new_size );
            size = new_size;
            fill( bytes, size );
        }
        memory::deallocate( block, alignment );
    }
    memory::trim();
}

#if defined( __APPLE__ )
namespace
{
    //! Grows a block far above the size from which macOS's realloc() grows one in
    //! place, frees it, and does that again and again. next() gives the size that
    //! follows one.
    template <typename Next>
    void grow_and_free_again_and_again( Next const next )
    {
#   if __has_feature( address_sanitizer )
        GTEST_SKIP() << "AddressSanitizer keeps freed blocks for a while.";
#   endif
        std::size_t constexpr final_size{ 4 * detail::xzone_large_block_size_max };
        int         constexpr rounds    { 40 };

        auto const before{ footprint() };
        for ( int round{ 0 }; round < rounds; ++round )
        {
            std::size_t size { 0 };
            void *      block{ nullptr };
            while ( size < final_size )
            {
                auto const new_size{ std::min( next( size ), final_size ) };
                block = memory::reallocate( block, new_size, 16 );
                ASSERT_NE( block, nullptr );
                std::memset( static_cast<std::byte *>( block ) + size, 1, new_size - size );
                size = new_size;
            }
            asm volatile( "" : : "r"( block ) : "memory" ); // the writes stay
            memory::deallocate( block, 16 );
        }
        // The blocks that free() keeps for later allocations are a few times one
        // block. With one more of them in each round it would be 'rounds' blocks.
        EXPECT_LT( footprint(), before + 8 * final_size );
    }
} // anonymous namespace

TEST( memory, growing_and_freeing_a_large_block_again_and_again_does_not_collect_memory )
{
    grow_and_free_again_and_again( []( std::size_t const size ) { return std::max( size + size / 2, std::size_t{ 1024 } ); } );
}

TEST( memory, growing_a_large_block_in_small_steps_again_and_again_does_not_collect_memory )
{
    grow_and_free_again_and_again( []( std::size_t const size ) { return size + 64 * 1024; } );
}

// Asked of the C library's functions themselves: under the Full policy the
// functions of memory.hpp end the program instead.
TEST( memory, a_failed_growth_of_a_large_block_keeps_it )
{
    std::size_t const size{ 2 * detail::xzone_large_block_size_max };
    std::size_t volatile const too_much{ std::numeric_limits<std::size_t>::max() / 2 };
    auto * const block{ static_cast<std::byte *>( detail::crt_allocate( size, 16 ) ) };
    ASSERT_NE( block, nullptr );
    fill( block, size );
    EXPECT_EQ( detail::crt_reallocate( block, too_much, 16 ), nullptr );
    EXPECT_TRUE( is_filled( block, size ) );
    detail::crt_deallocate( block, 16 );
}
#endif

// A block can be larger than asked for, on macOS up to twice as large above 2 MiB.
TEST( memory, a_size_past_what_the_size_type_counts_is_its_largest_count )
{
    auto * const block{ static_cast<std::byte *>( memory::allocate( 1000, 1 ) ) };
    ASSERT_NE( block, nullptr );
    EXPECT_EQ( (default_allocator<std::byte, std::uint8_t>::size( block )), 255 );
    EXPECT_EQ( (crt_allocator    <std::byte, std::uint8_t>::size( block )), 255 );
    memory::deallocate( block, 1 );
}

TEST( memory, null_can_be_deallocated )
{
    memory::deallocate( nullptr, 8  );
    memory::deallocate( nullptr, 64 );
}

TEST( memory, a_failure_keeps_the_block )
{
    std::size_t volatile const too_much{ std::numeric_limits<std::size_t>::max() / 2 };
    for ( std::size_t const alignment : { 8, 64 } )
    {
        auto * const block{ static_cast<std::byte *>( memory::allocate( 100, alignment ) ) };
        ASSERT_NE( block, nullptr );
        fill( block, 100 );
#   if PSI_MALLOC_OVERCOMMIT == PSI_OVERCOMMIT_Full
        void * volatile result;
        EXPECT_DEATH( result = memory::allocate  (        too_much, alignment ), "out of memory" );
        EXPECT_DEATH( result = memory::reallocate( block, too_much, alignment ), "out of memory" );
#   else
        EXPECT_EQ( memory::allocate  (        too_much, alignment ), nullptr );
        EXPECT_EQ( memory::reallocate( block, too_much, alignment ), nullptr );
#   endif
        EXPECT_TRUE( is_filled( block, 100 ) );
        memory::deallocate( block, alignment );
    }
}

//------------------------------------------------------------------------------
} // namespace psi::vm
//------------------------------------------------------------------------------
