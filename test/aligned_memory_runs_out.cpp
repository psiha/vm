////////////////////////////////////////////////////////////////////////////////
///
/// \file aligned_memory_runs_out.cpp
/// ---------------------------------
///
/// crt_allocator when posix_memalign() has no memory while realloc() has. The
/// program has a posix_memalign() of its own that can be told to fail.
///
////////////////////////////////////////////////////////////////////////////////
//------------------------------------------------------------------------------
#include <psi/vm/align.hpp>
#include <psi/vm/allocators/crt.hpp>

#include <gtest/gtest.h>

#include <algorithm>
#include <cerrno>
#include <cstdlib>
#include <new>
//------------------------------------------------------------------------------
namespace
{
    bool no_aligned_memory{ false };
    int  refusals         { 0     };
} // anonymous namespace

// With the exception specification of the C library's own declaration, which is
// noexcept in some libraries and not in others.
extern "C" int posix_memalign( void ** const block, std::size_t const alignment, std::size_t const size ) noexcept( noexcept( ::posix_memalign( nullptr, 0, 0 ) ) )
{
    if ( no_aligned_memory )
    {
        ++refusals;
        return ENOMEM;
    }
    *block = std::aligned_alloc( alignment, ( size + alignment - 1 ) / alignment * alignment );
    return *block ? 0 : ENOMEM;
}

namespace psi::vm
{
//------------------------------------------------------------------------------

namespace
{
    using bytes = crt_allocator<std::byte>;

    constexpr std::size_t  small    { 640         };
    constexpr std::size_t  large    { 1024 * 1024 }; // glibc's realloc() returns it aligned to 16 only
    constexpr std::uint8_t alignment{ 64          };
    constexpr std::byte    content  { 0x5A        };

    std::byte * filled_block( std::size_t const size )
    {
        auto * const block{ bytes::allocate<alignment>( size ) };
        std::fill_n( block, size, content );
        return block;
    }
    bool has_content( std::byte const * const block, std::size_t const size )
    {
        return std::all_of( block, block + size, []( std::byte const b ) { return b == content; } );
    }
} // anonymous namespace

TEST( aligned_memory_runs_out, a_failed_growth_keeps_the_block )
{
    auto * const block{ filled_block( small ) };
    std::byte * volatile grown;
    no_aligned_memory = true;
#if PSI_MALLOC_OVERCOMMIT == PSI_OVERCOMMIT_Full
    EXPECT_DEATH( grown = bytes::grow_to<alignment>( block, small, large ), "out of memory" );
#else
    refusals = 0;
    EXPECT_THROW( grown = bytes::grow_to<alignment>( block, small, large ), std::bad_alloc );
    EXPECT_GT( refusals, 0 );
#endif
    no_aligned_memory = false;

    EXPECT_TRUE( has_content( block, small ) );
    grown = bytes::grow_to<alignment>( block, small, large );
    EXPECT_TRUE( is_aligned( grown, alignment ) );
    EXPECT_TRUE( has_content( grown, small ) );
    bytes::deallocate<alignment>( grown );
}

TEST( aligned_memory_runs_out, a_shrink_keeps_the_elements )
{
    for ( bool const no_memory : { false, true } )
    {
        auto * const block{ filled_block( large ) };
        no_aligned_memory = no_memory;
        std::byte * volatile const shrunk{ bytes::shrink_to<alignment>( block, large, small ) };
        no_aligned_memory = false;
        ASSERT_NE( shrunk, nullptr );
        EXPECT_TRUE( is_aligned( shrunk, alignment ) );
        EXPECT_TRUE( has_content( shrunk, small ) );
        bytes::deallocate<alignment>( shrunk );
    }
}

//------------------------------------------------------------------------------
} // namespace psi::vm
//------------------------------------------------------------------------------
