////////////////////////////////////////////////////////////////////////////////
///
/// \file ordered_pointer.hpp
/// -------------------------
///
/// The two operations that let threads read an owner of heap memory while one
/// thread fills it, once: a load and a store, with a memory order, of the
/// owner's pointer. The member stays a plain pointer, so every other access to
/// it is a plain one.
///
/// The pointer decides: null means not filled. The fill writes everything else
/// first and the pointer last, with std::memory_order_release; a thread that
/// loads it with std::memory_order_acquire and gets a value that is not null can
/// then read all the rest with plain accesses, for as long as nobody changes it.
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

#include <boost/assert.hpp>

#include <atomic>
//------------------------------------------------------------------------------
namespace psi::vm::detail
{
//------------------------------------------------------------------------------

// std::atomic_ref binds neither to a const nor to a __restrict member, hence the
// casts: both qualifiers are about the pointee or about access through this
// name, not about how the pointer itself is stored.
//
// Never gnu::pure: the compiler could then merge two loads into one.

template <typename T>
[[ nodiscard ]] T * ordered_load( T * __restrict const & member, std::memory_order const order ) noexcept
{
    BOOST_ASSERT_MSG
    (
        order == std::memory_order_relaxed || order == std::memory_order_acquire || order == std::memory_order_seq_cst,
        "a check takes a relaxed, acquire or seq_cst order"
    );
    return std::atomic_ref{ const_cast<T * &>( member ) }.load( order );
}

template <typename T>
void ordered_store( T * __restrict & member, T * const value, std::memory_order const order ) noexcept
{
    // Any other order leaves what was written before unpublished, or is not one
    // that a store can have.
    BOOST_ASSERT_MSG( order == std::memory_order_release || order == std::memory_order_seq_cst, "a fill takes a release or seq_cst order" );
    std::atomic_ref{ const_cast<T * &>( member ) }.store( value, order );
}

//------------------------------------------------------------------------------
} // namespace psi::vm::detail
//------------------------------------------------------------------------------
