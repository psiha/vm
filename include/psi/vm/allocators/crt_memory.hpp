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
#include <cstddef>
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

//! Resizes a block, or allocates one if it is null. The size cannot be 0. Returns
//! null, and leaves the block as it was, if there is no memory for a larger one.
[[ nodiscard ]] inline void * crt_reallocate( void * const block, std::size_t const size, std::size_t const alignment ) noexcept
{
    void * resized;
    if ( alignment <= guaranteed_alignment )
        resized = std::realloc( block, size );
    else
    {
#   if defined( _MSC_VER )
        resized = ::_aligned_realloc( block, size, alignment );
#   else
        // realloc() can move the block to an address that is not aligned enough.
        // The old block is then gone, and with no memory for an aligned one the
        // elements would be too. So the aligned one is allocated first.
        if ( !block )
            return crt_allocate( size, alignment );
        auto const old_size{ crt_usable_size( block, alignment ) };
        if ( ( size <= old_size ) && ( old_size - size < alignment ) )
            return block; // a new block would hardly be smaller
        resized = crt_allocate( size, alignment );
        if ( resized )
        {
            std::memcpy( resized, block, std::min( old_size, size ) );
            crt_deallocate( block, alignment );
        }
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
