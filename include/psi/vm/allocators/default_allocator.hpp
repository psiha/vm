////////////////////////////////////////////////////////////////////////////////
///
/// \file default_allocator.hpp
/// ---------------------------
///
/// The allocator that the heap allocating containers use unless told otherwise.
/// It calls the functions of memory.hpp, which a program can define itself.
///
/// Copyright (c) Domagoj Saric.
///
/// Use, modification and distribution is subject to the
/// Boost Software License, Version 1.0.
/// (See accompanying file LICENSE_1_0.txt or copy at
/// http://www.boost.org/LICENSE_1_0.txt)
///
/// For more information, see http://www.boost.org
///
////////////////////////////////////////////////////////////////////////////////
//------------------------------------------------------------------------------
#pragma once

#include <psi/vm/allocators/allocator_base.hpp>
#include <psi/vm/allocators/memory.hpp>

#include <boost/assert.hpp>

#include <algorithm> // min
#include <cstddef>
#include <cstdint>
#include <limits>
//------------------------------------------------------------------------------
namespace psi::vm
{
//------------------------------------------------------------------------------

template <typename T, typename sz_t = std::size_t>
struct default_allocator
    : allocator_base<T, sz_t>
{
    using base          = allocator_base<T, sz_t>;
    using version       = base::template version_type<default_allocator>;
    using value_type    = T;
    using pointer       = T *;
    using const_pointer = T const *;
    using size_type     = sz_t;

    template <class U> struct rebind { using other = default_allocator<U, sz_t>; };

    template <std::uint8_t alignment = detail::safe_alignof_v<T>>
    [[ nodiscard ]] PSI_COLD [[ using gnu: assume_aligned( alignment ), malloc, returns_nonnull ]]
    static pointer allocate( size_type const count, void const * const /*hint*/ = nullptr )
    {
        BOOST_ASSUME( count <= base::max_size() );
        return checked( memory::allocate( detail::aligned_block_size<alignment>( count * sizeof( T ) ), alignment ) );
    }

    template <std::uint8_t alignment = detail::safe_alignof_v<T>>
    static void deallocate( pointer const ptr, size_type const /*size*/ = 0 ) noexcept
    {
        memory::deallocate( ptr, alignment );
    }

    template <std::uint8_t alignment = detail::safe_alignof_v<T>>
    [[ nodiscard ]]
    static pointer grow_to( pointer const current_address, size_type const current_size, size_type const target_size )
    {
        BOOST_ASSUME( target_size >= current_size );
        BOOST_ASSUME( target_size );
        return checked( memory::reallocate( current_address, detail::aligned_block_size<alignment>( target_size * sizeof( T ) ), alignment ) );
    }

    //! Releases the block and returns null if target_size is 0.
    template <std::uint8_t alignment = detail::safe_alignof_v<T>>
    [[ nodiscard ]]
    static pointer shrink_to( pointer const current_address, size_type const current_size, size_type const target_size ) noexcept
    {
        BOOST_ASSUME( target_size <= current_size );
        if ( !target_size ) [[ unlikely ]]
        {
            deallocate<alignment>( current_address );
            return nullptr;
        }
        auto * const block{ memory::reallocate( current_address, detail::aligned_block_size<alignment>( target_size * sizeof( T ) ), alignment ) };
        BOOST_ASSUME( block );
        return static_cast<pointer>( block );
    }

    template <std::uint8_t alignment = detail::safe_alignof_v<T>>
    [[ nodiscard, gnu::pure ]]
    static size_type size( const_pointer const ptr, size_type /*requested*/ = 0 ) noexcept
    {
        // A block can hold more than size_type can count: the answer then is the
        // largest count.
        return static_cast<size_type>( std::min<std::size_t>( memory::usable_size( ptr, alignment ) / sizeof( T ), std::numeric_limits<size_type>::max() ) );
    }

    /// Release unused memory back to the OS.
    static void trim() noexcept { memory::trim(); }

    // --- allocator traits ---
    static constexpr bool guaranteed_in_place_shrink            { false };
    static constexpr bool in_place_ops_require_default_alignment{ false }; // there are none
    static constexpr bool size_reports_usable_capacity          { true  };
    // malloc's, also in a program that replaces the memory functions: this is a compile time constant.
    static constexpr std::size_t usable_size_difference{ detail::malloc_usable_size_difference };

private:
    [[ nodiscard ]] static pointer checked( void * const block )
    {
#   if PSI_MALLOC_OVERCOMMIT == PSI_OVERCOMMIT_Full
        BOOST_ASSUME( block ); // the functions themselves report a failure
#   else
        if ( !block ) [[ unlikely ]]
            detail::throw_bad_alloc();
#   endif
        return static_cast<pointer>( block );
    }
}; // struct default_allocator

//------------------------------------------------------------------------------
} // namespace psi::vm
//------------------------------------------------------------------------------
