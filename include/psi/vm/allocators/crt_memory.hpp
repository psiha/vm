////////////////////////////////////////////////////////////////////////////////
///
/// \file crt_memory.hpp
/// --------------------
///
/// The C library's functions for memory with one interface on all platforms, for
/// ordinary and for over-aligned blocks. A block has to be passed to all of them
/// with the alignment it was allocated with, because some platforms keep the two
/// kinds apart.
///
/// Includes only headers of the standard and the C library, so that a source file
/// that includes only this one compiles without psi.vm's dependencies.
///
/// Copyright (c) Domagoj Saric.
///
/// Use, modification and distribution is subject to the
/// Boost Software License, Version 1.0.
///
////////////////////////////////////////////////////////////////////////////////
//------------------------------------------------------------------------------
#pragma once

#include <psi/vm/allocators/guaranteed_alignment.hpp>

#include <algorithm> // min
#include <bit>
#include <cstddef>
#include <cstdint> // SIZE_MAX
#include <cstdlib>
#include <cstring> // memcpy

#if defined( _MSC_VER ) || defined( __linux__ )
#include <malloc.h>
#elif defined( __APPLE__ )
#include <malloc/malloc.h>
#endif
//------------------------------------------------------------------------------
namespace psi::vm::detail
{
//------------------------------------------------------------------------------

//! Null if there is no memory.
[[ nodiscard, gnu::malloc ]] inline void * crt_allocate( std::size_t const size, std::size_t const alignment ) noexcept
{
    if ( alignment <= guaranteed_alignment )
        return std::malloc( size );
#if defined( _MSC_VER )
    return ::_aligned_malloc( size, alignment );
#else
    void * block{ nullptr };
    return ( ::posix_memalign( &block, alignment, size ) == 0 ) ? block : nullptr;
#endif
}

inline void crt_deallocate( void * const block, [[ maybe_unused ]] std::size_t const alignment ) noexcept
{
#if defined( _MSC_VER )
    if ( alignment > guaranteed_alignment )
        return ::_aligned_free( block );
#endif
    std::free( block );
}

[[ nodiscard, gnu::pure ]] inline std::size_t crt_usable_size( void const * const block, [[ maybe_unused ]] std::size_t const alignment ) noexcept
{
    // https://lemire.me/blog/2017/09/15/how-fast-are-malloc_size-and-malloc_usable_size-in-c
#if defined( _MSC_VER )
    // https://masm32.com/board/index.php?topic=7018.0 HeapAlloc vs HeapReAlloc
    // Very slow, and it returns the requested size, not the capacity of the block.
    return ( alignment > guaranteed_alignment )
        ? ::_aligned_msize( const_cast<void *>( block ), alignment, 0 )
        : ::_msize        ( const_cast<void *>( block ) );
#elif defined( __linux__ )
    return ::malloc_usable_size( const_cast<void *>( block ) ); // fast
#elif defined( __APPLE__ )
    return ::malloc_size( block ); // not so fast
#else
    static_assert( false, "no malloc size implementation" );
#endif
}

#if !defined( _MSC_VER )
//! Copies a block of old_size bytes into a new one of new_size bytes and frees
//! it. Null, with the old block left as it was, if there is no memory.
[[ nodiscard ]] inline void * crt_move_into_new_block( void * const block, std::size_t const old_size, std::size_t const new_size, std::size_t const alignment ) noexcept
{
    auto * const moved{ crt_allocate( new_size, alignment ) };
    if ( moved )
    {
        std::memcpy( moved, block, std::min( old_size, new_size ) );
        crt_deallocate( block, alignment );
    }
    return moved;
}
#endif

#if defined( __APPLE__ )
// macOS's malloc (xzone malloc) gives a block larger than this an address range
// of its own (XZM_LARGE_BLOCK_SIZE_MAX in libmalloc). Its realloc() grows such a
// block in place, and free() can keep the block, at its grown size, for a later
// allocation of more than half that size. A block that grows again starts much
// smaller and does not take the kept one, so a program that grows and frees a
// large block again and again collects such blocks, and their memory counts
// against the process. Seen on macOS 27.2.1 and 27.3.1.
//
// So such a block is not grown with realloc(). When it has to grow it moves into
// a new block with room up to the next power of two, which is filled by copying.
// The blocks a program uses then have a few fixed sizes, whatever it asked for
// before, and the kept ones are used again. Growth into the room, and a shrink to
// more than half of the block, leave it where it is.
//
// The price is the copying, and the blocks that one growth leaves behind, which
// are kept too: with them it takes about twice the final size, where realloc()
// takes little more than that size.
inline std::size_t constexpr xzone_large_block_size_max{ 2 * 1024 * 1024 };
#endif

//! Resizes a block, or allocates one if it is null. The size cannot be 0. Returns
//! null, and leaves the block as it was, if there is no memory for a larger one.
[[ nodiscard ]] inline void * crt_reallocate( void * const block, std::size_t const size, std::size_t const alignment ) noexcept
{
#if defined( __APPLE__ )
    // The new size first: asking for the size of a block is not free.
    if ( block && ( size > xzone_large_block_size_max ) )
    {
        auto const old_size{ crt_usable_size( block, alignment ) };
        if ( old_size > xzone_large_block_size_max )
        {
            if ( size > old_size )
            {
                // bit_ceil() has no result for a size above the largest power of two.
                auto const room{ ( size > SIZE_MAX / 2 ) ? size : std::bit_ceil( size ) };
                auto * const moved{ crt_move_into_new_block( block, old_size, room, alignment ) };
                // Without memory for the room, one of the size asked for.
                return moved ? moved : crt_move_into_new_block( block, old_size, size, alignment );
            }
            // Nothing is done, on purpose: giving the tail back would bring back
            // blocks of odd sizes, which are the ones that pile up.
            if ( size > old_size / 2 )
                return block;
        }
    }
#endif
    void * resized;
    if ( alignment <= guaranteed_alignment )
        resized = std::realloc( block, size );
    else
    {
#   if defined( _MSC_VER )
        resized = ::_aligned_realloc( block, size, alignment );
#   else
        // The new block is allocated first, so that without memory for it the
        // old one stays. realloc() cannot do that for an over-aligned block: it
        // can move the block to an address that is not aligned enough, and the
        // old block is then gone.
        if ( !block )
            return crt_allocate( size, alignment );
        auto const old_size{ crt_usable_size( block, alignment ) };
        if ( ( size <= old_size ) && ( old_size - size < alignment ) )
            return block; // a new block would hardly be smaller
        resized = crt_move_into_new_block( block, old_size, size, alignment );
#   endif
    }
    if ( !resized && block && ( size <= crt_usable_size( block, alignment ) ) ) [[ unlikely ]]
        return block;
    return resized;
}

//! Gives free memory back to the system, where there is a function for that.
inline void crt_trim() noexcept
{
#if defined( __linux__ )
    ::malloc_trim( 0 );
#endif
    // Windows: HeapCompact is per-heap and not useful for the CRT.
    // macOS:   no public function.
}

//------------------------------------------------------------------------------
} // namespace psi::vm::detail
//------------------------------------------------------------------------------
