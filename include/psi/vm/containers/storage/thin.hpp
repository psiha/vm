////////////////////////////////////////////////////////////////////////////////
///
/// \file thin.hpp
/// --------------
///
/// Storage backend for vectors that are one pointer wide: the size, and
/// optionally a user's header, are in the allocated block, in front of the
/// elements, and the capacity is what the allocator says fits in the block.
///
/// The name is the established one for such a vector (Rust's thin-vec; Mozilla's
/// nsTArray has the same layout).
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

#include <psi/vm/align.hpp>
#include <psi/vm/containers/fwd.hpp>
#include <psi/vm/containers/growth_policy.hpp>
#include <psi/vm/containers/is_trivially_moveable.hpp>
#include <psi/vm/containers/ordered_pointer.hpp>
#include <psi/vm/containers/storage/heap.hpp> // heap_block_ops

#include <psi/build/attributes.hpp>
#include <psi/build/disable_warnings.hpp>

#include <boost/assert.hpp>

#include <algorithm>
#include <atomic> // std::memory_order
#include <concepts>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <new>
#include <type_traits>
#include <utility>
//------------------------------------------------------------------------------
namespace psi::vm
{
//------------------------------------------------------------------------------

PSI_WARNING_DISABLE_PUSH()
PSI_WARNING_MSVC_DISABLE( 5030 ) // unrecognized attribute

////////////////////////////////////////////////////////////////////////////////
/// \class thin_storage
///
/// One pointer to one block:
///
///     [ Header | padding | size | elements... ]
///                                ^ the pointer
///
/// It points to the elements, so data() is a plain load and is null when there
/// is no block. The size is right in front of the elements, so finding it takes
/// neither T nor Header. The elements start at the first offset past the header
/// and the size that suits both T and the size: a header of 4 bytes and a 32-bit
/// size put elements aligned to 4 or 8 bytes at offset 8. An empty Header (the
/// default) takes no bytes.
///
/// For vectors of which there are many, most of them empty, short or seldom
/// grown, where the bytes of the owner count. The price is that size() reads the
/// block, and that every append asks the allocator for the capacity, which is
/// slow with some allocators (MSVC's CRT). heap_storage has neither cost.
///
/// The header lives exactly as long as the block:
///  - without a block there is no header: a default constructed or moved-from
///    vector holds a null pointer (a move cannot allocate, so that state exists
///    with any Header), and calling header() on it is a programming error;
///  - every block holds a header: the one given to the constructor, a copy of
///    the source's in a copy, a value-initialized one when a vector without a
///    block gets its first element or reserves;
///  - growing, shrinking, shrink_to_fit() and clear() keep the block and so the
///    header, also at size 0. A vector whose Header is empty has nothing to
///    keep and releases its block when it is shrunk to 0.
/// Assigning a vector (=, and assign() from an rvalue of the same type) replaces
/// the header, or removes it with the block, along with the elements. Assigning
/// elements (assign() from any other range or from a count, and = { ... }) keeps
/// the header. The header is moved bitwise with its block, so it has to be
/// trivially moveable.
///
/// To make a vector with a header and fill it in one allocation:
///
///     thin_vector<T, sz_t, Header> v{ thin_storage<T, sz_t, Header>{ header, count } };
///     fill( v.grow_to( count, no_init ) );
///
/// The Allocator (void: default_allocator) counts bytes and has no state: there
/// is no room for it in one pointer.
///
/// The pointer also tells other threads whether the vector is filled: see
/// vector::assign( vector &&, std::memory_order ).
///
/// T and Header can be incomplete where the class is instantiated.
////////////////////////////////////////////////////////////////////////////////

template <typename T, typename sz_t, typename Header, typename Allocator>
class [[ nodiscard, clang::trivial_abi ]] thin_storage
{
    using shell_t = detail::heap_shell_t<Allocator, std::size_t>;

    static_assert( std::unsigned_integral<sz_t> );
    static_assert( std::is_same_v<typename shell_t::value_type, std::byte> && std::is_same_v<typename shell_t::size_type, std::size_t>, "the allocator has to count bytes, in std::size_t" );
    static_assert( std::is_empty_v<shell_t>, "the allocator cannot have state" );

public:
    static bool constexpr storage_zero_initialized{ false };
    static bool constexpr fixed_sized_copy        { false };

    //! See heap_storage: whether an ordinary element count can pass max_size().
    //! The block's bytes are counted in std::size_t, so only the size can run out.
    static bool constexpr length_error_is_reportable{ sizeof( sz_t ) < sizeof( std::uint64_t ) };

    using size_type      = sz_t;
    using value_type     = T;
    using header_type    = Header;
    using pointer        = value_type *;
    using const_pointer  = value_type const *;
    using allocator_type = shell_t;

private:
    // A member class, because it needs T and Header to be complete: it is
    // instantiated only by the member functions that use it.
    struct layout
    {
        static_assert( is_trivially_moveable<Header>, "the header is moved bitwise with its block" );

        static bool         constexpr has_header     { !std::is_empty_v<Header> };
        static std::size_t  constexpr header_size    { has_header ? sizeof( Header ) : 0 };
        static std::size_t  constexpr elements_offset{ align_up( header_size + sizeof( sz_t ), std::max( alignof( T ), alignof( sz_t ) ) ) };
        // (see heap_block_ops for why it is never less)
        static std::size_t  constexpr block_alignment{ std::max( std::max( alignof( T ), alignof( Header ) ), std::size_t{ detail::small_block_alignment } ) };
        static std::uint8_t constexpr alignment      { block_alignment };

        using block_ops = detail::heap_block_ops<shell_t, alignment, false>;
    }; // struct layout

public:
    constexpr thin_storage() noexcept = default;

    //! A block that holds `header` and has room for `capacity` elements, but
    //! none yet.
    explicit thin_storage( Header header, size_type const capacity = 0 ) { create_block( capacity, std::move( header ) ); }

    constexpr thin_storage( thin_storage && other ) noexcept : p_elements_{ std::exchange( other.p_elements_, nullptr ) } {}
    constexpr thin_storage & operator=( thin_storage && other ) noexcept
    {
        auto * const p_elements{ std::exchange( other.p_elements_, nullptr ) };
        storage_free();
        p_elements_ = p_elements;
        return *this;
    }
    // Storages manage raw memory -- element-level copy belongs to vector<Storage>.
    thin_storage( thin_storage const & ) = delete;
    thin_storage & operator=( thin_storage const & ) = delete;

    constexpr ~thin_storage() noexcept { storage_free(); }

    [[ nodiscard, gnu::pure ]] size_type size () const noexcept { return p_elements_ ? size_in_block() : size_type{}; }
    [[ nodiscard, gnu::pure ]] bool      empty() const noexcept { return !size(); }

    //! Asks the allocator for the usable size of the block.
    [[ nodiscard, gnu::pure ]] size_type capacity() const noexcept
    {
        if ( !p_elements_ )
            return 0;
        auto const size        { size_in_block() };
        auto const usable_bytes{ detail::usable_size<layout::alignment>( shell_t{}, block(), block_bytes_unchecked( size ) ) };
        auto const count       { std::min<std::size_t>( ( usable_bytes - layout::elements_offset ) / sizeof( T ), max_size() ) };
        BOOST_ASSUME( count >= size );
        return static_cast<size_type>( count );
    }

    //! The smaller of what size_type can count and what std::size_t can count
    //! in bytes.
    [[ nodiscard ]] static constexpr size_type max_size() noexcept
    {
        return detail::max_element_count<size_type, std::size_t, T, layout::elements_offset>();
    }

    [[ nodiscard, gnu::pure ]] value_type       * data()       noexcept { return p_elements_; }
    [[ nodiscard, gnu::pure ]] value_type const * data() const noexcept { return p_elements_; }
    [[ nodiscard            ]] value_type const * data( std::memory_order const order ) const noexcept { return detail::ordered_load( p_elements_, order ); }

    [[ nodiscard ]] Header       & header()       noexcept PSI_LIFETIMEBOUND { return *header_in_block(); }
    [[ nodiscard ]] Header const & header() const noexcept PSI_LIFETIMEBOUND { return *header_in_block(); }

    void reserve( size_type const new_capacity )
    {
        auto const current_capacity{ capacity() };
        if ( new_capacity > current_capacity )
            do_grow( new_capacity, current_capacity );
    }
    void reserve( narrowing_size<size_type> auto ) = delete; // see narrowing_size

    // --- storage_* interface for vector<> ---
    PSI_COLD
    value_type * storage_init( size_type const initial_size )
    {
        if ( initial_size )
        {
            create_block( initial_size );
            size_in_block() = initial_size;
        }
        return data();
    }
    //! storage_init( other.size() ) that also copies the header.
    PSI_COLD
    value_type * storage_init_like( thin_storage const & other )
    {
        if constexpr ( layout::has_header )
        {
            if ( other.p_elements_ )
            {
                create_block( other.size(), other.header() );
                size_in_block() = other.size();
            }
            return data();
        }
        else
            return storage_init( other.size() );
    }

    template <geometric_growth G = {1, 1}>
    value_type * storage_grow_to( size_type const target_size )
    {
        BOOST_ASSUME( target_size >= size() );
        auto const current_capacity{ capacity() };
        if ( target_size > current_capacity ) [[ unlikely ]]
            do_grow( G ? G( target_size, current_capacity, max_size() ) : target_size, current_capacity );
        set_size( target_size );
        return data();
    }

    PSI_COLD
    value_type * storage_shrink_to( size_type const target_size ) noexcept
    {
        BOOST_ASSUME( target_size <= size() );
        if ( !p_elements_ )
            return nullptr;
        if ( !target_size && !layout::has_header )
        {
            storage_free();
            return nullptr;
        }
        shell_t shell;
        adopt( layout::block_ops::template shrink_elements<T, layout::elements_offset>( shell, block(), block_bytes_unchecked( capacity() ), block_bytes_unchecked( target_size ), target_size ).address );
        size_in_block() = target_size;
        return data();
    }
    void storage_shrink_size_to( size_type const target_size ) noexcept
    {
        BOOST_ASSUME( size() >= target_size );
        set_size( target_size );
    }
    void storage_dec_size() noexcept { BOOST_ASSUME( size() >= 1          ); --size_in_block(); }
    void storage_inc_size() noexcept { BOOST_ASSERT( size() <  capacity() ); ++size_in_block(); } // not assumed: capacity() calls the allocator

    //! See vector::assign( vector &&, std::memory_order ).
    void storage_assign( thin_storage && source, std::memory_order const order ) noexcept
    {
        detail::ordered_store( p_elements_, std::exchange( source.p_elements_, nullptr ), order );
    }

    void storage_free() noexcept
    {
        if ( !p_elements_ )
            return;
        if constexpr ( layout::has_header )
            std::destroy_at( header_in_block() );
        shell_t{}.template deallocate<layout::alignment>( block(), 0 ); // 0: asking for the capacity costs more than it can save
        p_elements_ = nullptr;
    }

private:
    [[ nodiscard ]] static constexpr std::size_t block_bytes_unchecked( size_type const capacity ) noexcept
    {
        return layout::elements_offset + std::size_t{ capacity } * sizeof( T );
    }
    [[ nodiscard ]] static constexpr std::size_t block_bytes( size_type const capacity ) noexcept( !length_error_is_reportable )
    {
        return block_bytes_unchecked( detail::checked_element_count<max_size(), length_error_is_reportable>( capacity ) );
    }

    [[ nodiscard ]] std::byte * block() const noexcept { return reinterpret_cast<std::byte *>( p_elements_ ) - layout::elements_offset; }

    [[ nodiscard ]] Header * header_in_block() const noexcept
    {
        static_assert( layout::has_header, "an empty Header is not stored" );
        BOOST_ASSERT_MSG( p_elements_, "a vector without a block has no header" );
        return reinterpret_cast<Header *>( block() );
    }
    [[ nodiscard ]] size_type & size_in_block() const noexcept
    {
        BOOST_ASSUME( p_elements_ );
        return reinterpret_cast<size_type *>( p_elements_ )[ -1 ];
    }

    // The size of a vector without a block is 0 and cannot be written.
    void set_size( size_type const new_size ) noexcept
    {
        BOOST_ASSUME( p_elements_ || !new_size );
        if ( p_elements_ )
            size_in_block() = new_size;
    }

    void adopt( std::byte * const block ) noexcept { p_elements_ = reinterpret_cast<pointer>( block + layout::elements_offset ); }

    template <typename ... HeaderArgs>
    void create_block( size_type const capacity, HeaderArgs && ... header_args )
    {
        BOOST_ASSUME( !p_elements_ );
        shell_t    shell;
        auto const bytes    { block_bytes( capacity ) };
        auto const new_block{ layout::block_ops::grow( shell, nullptr, 0, bytes ).address };
        if constexpr ( layout::has_header )
        {
            detail::block_guard<shell_t, layout::alignment> guard{ shell, new_block, bytes };
            ::new ( static_cast<void *>( new_block ) ) Header( std::forward<HeaderArgs>( header_args )... );
            guard.release();
        }
        adopt( new_block );
        size_in_block() = 0;
    }

    [[ gnu::cold, clang::preserve_most ]]
    void do_grow( size_type const new_capacity, size_type const current_capacity )
    {
        if ( !p_elements_ )
            return create_block( new_capacity );

        shell_t shell;
        adopt( layout::block_ops::template grow_elements<T, layout::elements_offset>( shell, block(), block_bytes_unchecked( current_capacity ), block_bytes( new_capacity ), size_in_block() ).address );
    }

    T * __restrict p_elements_{ nullptr };
}; // class thin_storage

template <typename T, typename sz_t, typename Header, typename Allocator>
bool constexpr is_trivially_moveable<thin_storage<T, sz_t, Header, Allocator>>{ true };

PSI_WARNING_DISABLE_POP()

//------------------------------------------------------------------------------
} // namespace psi::vm
//------------------------------------------------------------------------------
