////////////////////////////////////////////////////////////////////////////////
///
/// \file box.hpp
/// -------------
///
/// box<T>: one value on the heap, owned by a handle that is one pointer wide.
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

#include <psi/vm/allocators/default_allocator.hpp>
#include <psi/vm/containers/fwd.hpp>
#include <psi/vm/containers/ordered_pointer.hpp>

#include <boost/assert.hpp>

#include <atomic> // std::memory_order
#include <cstddef>
#include <memory>
#include <new>
#include <utility>
//------------------------------------------------------------------------------
namespace psi::vm
{
//------------------------------------------------------------------------------

////////////////////////////////////////////////////////////////////////////////
/// \class box
///
/// A value of type T held on the heap, owned by one box: the box is one pointer
/// wide whatever T's size, and T need be complete only where the box's members
/// are instantiated. Uses:
///  - a recursive variant (an alternative holding the variant itself) - the
///    role of boost::recursive_wrapper and boost::spirit::x3::forward_ast,
///    without their Boost.Variant/MPL headers;
///    https://github.com/boostorg/parser/issues/227 Mutually recursive attribute types
///    https://www.foonathan.net/2022/05/recursive-variant-box
///  - a large, rare alternative, which inline would size every value of its
///    variant to its own footprint;
///  - a member of a forward-declared type.
///
/// Whatever the options, the box is trivially relocatable: moving its bytes
/// moves the one pointer that owns the value. An empty box may only be
/// destroyed, copied, moved, assigned to, or asked `empty()`; reading it is a
/// programming error.
///
/// Threads can read a box while one thread fills it, once: see publish()
/// and the ordered empty().
///
/// The value comes from default_allocator, with T's alignment.
////////////////////////////////////////////////////////////////////////////////
template <typename T, box_options options>
class [[ clang::trivial_abi ]] box
{
public:
    using value_type = T;
    static constexpr bool is_trivially_moveable{ true };

    box() noexcept requires(  options.empty_by_default ) = default;
    box()          requires( !options.empty_by_default ) : p_{ construct() } {}

    box( T const & v ) : p_{ construct( v              ) } {}
    box( T &&      v ) : p_{ construct( std::move( v ) ) } {}
    template <typename ... Args>
    explicit box( std::in_place_t, Args && ... args ) : p_{ construct( std::forward<Args>( args )... ) } {}

    box( box const & other )          requires(  options.copyable      ) : p_{ other.p_ ? construct( *other.p_ ) : nullptr } {}
    box( box &&      other ) noexcept requires(  options.shallow_moves ) : p_{ std::exchange( other.p_, nullptr ) } {}
    box( box &&      other )          requires( !options.shallow_moves ) : p_{ other.p_ ? construct( std::move( *other.p_ ) ) : nullptr } {}
   ~box() noexcept
    {
        if ( p_ )
        {
            std::destroy_at( p_ );
            memory::template deallocate<alignof( T )>( reinterpret_cast<std::byte *>( p_ ), sizeof( T ) );
        }
    }

    // By value, so one operator serves both copy and move assignment (where
    // copyable): Boost.Parser 1.90's rule_parser::call assigns an attribute
    // from an lvalue where it means to move it.
    box & operator=( box other ) noexcept requires( options.copyable ) { std::swap( p_, other.p_ ); return *this; }
    box & operator=( box && other ) noexcept( options.shallow_moves ) requires( !options.copyable )
    {
        box moved{ std::move( other ) };
        std::swap( p_, moved.p_ );
        return *this;
    }

    [[ nodiscard ]] bool empty() const noexcept { return p_ == nullptr; }
    //! The same question from a thread that may race the one that fills the box
    //! with the ordered assign(). After `false` with std::memory_order_acquire
    //! the value can be read; std::memory_order_relaxed only answers. The order
    //! is relaxed, acquire or seq_cst.
    [[ nodiscard ]] bool empty( std::memory_order const order ) const noexcept { return detail::ordered_load( p_, order ) == nullptr; }

    //! Fills an empty box that other threads may be asking empty( order ), with
    //! std::memory_order_release (or seq_cst). One thread at a time may do it,
    //! and as long as there are readers nothing may change the box or its value
    //! afterwards.
    //! That the box is empty is a precondition: it is asserted, and without
    //! assertions breaking it is undefined behaviour. There is no such operation
    //! for a full box: a reader could still be using the old value, and no
    //! memory order says when it can be freed.
    void assign( box && source, std::memory_order const order ) noexcept
    requires( options.empty_by_default && options.shallow_moves )
    {
        BOOST_ASSERT_MSG(  empty()       , "the ordered assign only fills an empty box" );
        BOOST_ASSERT_MSG( !source.empty(), "there is no value to fill the box with" );
        detail::ordered_store( p_, std::exchange( source.p_, nullptr ), order );
    }
    //! The ordered assign() with std::memory_order_release.
    void publish( box && source ) noexcept
    requires( options.empty_by_default && options.shallow_moves )
    {
        assign( std::move( source ), std::memory_order_release );
    }

    [[ nodiscard ]] T       & get       ()       noexcept { BOOST_ASSERT( p_ ); return *p_; }
    [[ nodiscard ]] T const & get       () const noexcept { BOOST_ASSERT( p_ ); return *p_; }
    [[ nodiscard ]] T       & operator* ()       noexcept { return  get(); }
    [[ nodiscard ]] T const & operator* () const noexcept { return  get(); }
    [[ nodiscard ]] T       * operator->()       noexcept { return &get(); }
    [[ nodiscard ]] T const * operator->() const noexcept { return &get(); }

private:
    using memory = default_allocator<std::byte>;

    template <typename ... Args>
    [[ nodiscard ]] static T * construct( Args && ... args )
    {
        memory allocator;
        auto * const block{ allocator.template allocate<alignof( T )>( sizeof( T ) ) };
        detail::block_guard<memory, alignof( T )> guard{ allocator, block, sizeof( T ) };
        auto * const p{ ::new ( static_cast<void *>( block ) ) T( std::forward<Args>( args )... ) };
        guard.release();
        return p;
    }

    T * __restrict p_{ nullptr };
}; // class box

//------------------------------------------------------------------------------
} // namespace psi::vm
//------------------------------------------------------------------------------
