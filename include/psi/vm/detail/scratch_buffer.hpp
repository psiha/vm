////////////////////////////////////////////////////////////////////////////////
/// The scratch memory of the key sorts: room for a number of elements that is
/// known when the buffer is made, inside the object if they fit and on the heap
/// if they do not.
///
/// Copyright (c) Domagoj Saric 2026.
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

#include "../containers/noninitialized_array.hpp"

#include <boost/assert.hpp>

#include <cstddef>
#include <cstdint>
#include <memory>
#include <span>
#include <type_traits>
//------------------------------------------------------------------------------
namespace psi::vm::key_sort_detail
{
//------------------------------------------------------------------------------

/// The elements start uninitialised. The buffer does not grow and keeps no count
/// of the elements in use. The heap memory comes from operator new, so a failure
/// is reported as std::bad_alloc, or ends the program inside a noexcept function.
template <typename T, std::uint32_t inline_capacity>
class scratch_buffer
{
    static_assert( std::is_trivially_copyable_v<T> && std::is_trivially_destructible_v<T> );

public:
    explicit scratch_buffer( std::size_t const size )
        : size_{ size }, data_{ ( size <= inline_capacity ) ? inline_.data : std::allocator<T>{}.allocate( size ) } {}

    ~scratch_buffer() noexcept
    {
        if ( data_ != inline_.data )
            std::allocator<T>{}.deallocate( data_, size_ );
    }

    scratch_buffer( scratch_buffer const & ) = delete;
    scratch_buffer & operator=( scratch_buffer const & ) = delete;

    [[ nodiscard ]] T & operator[]( std::size_t const index ) noexcept { BOOST_ASSERT( index < size_ ); return data_[ index ]; }

    [[ nodiscard ]] std::span<T> span() noexcept { return { data_, size_ }; }

private:
    noninitialized_array<T, inline_capacity> inline_; // first: data_ may point into it
    std::size_t const size_;
    T *         const data_;
}; // class scratch_buffer

//------------------------------------------------------------------------------
} // namespace psi::vm::key_sort_detail
//------------------------------------------------------------------------------
