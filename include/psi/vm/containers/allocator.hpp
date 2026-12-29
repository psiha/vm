////////////////////////////////////////////////////////////////////////////////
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

#include "../mapped_view/resizable_mapping.hpp"
#include "../allocators/allocator_base.hpp" // detail::throw_bad_alloc

#include <cstdint>
#include <climits>
#include <type_traits>
//------------------------------------------------------------------------------
namespace psi::vm
{
//------------------------------------------------------------------------------

// The storage of an allocator<>: a resizable_mapping whose resizing reports only
// whether it succeeded, which is all the allocator needs.
class allocator_backing_mapping : public resizable_mapping
{
public:
    err::fallible_result<std::size_t, error> open( auto const * const file_name, storage_allocation const allocation = storage_allocation::on_write ) noexcept
    {
        if ( auto const opened{ resizable_mapping::open( file_name, allocation )() }; !opened )
            return opened.error();
        return std::size_t{ mapped_size() };
    }

    [[ gnu::pure ]] auto size() const noexcept { return storage_size(); }

    mapped_span::pointer initial_allocation( std::size_t const sz ) noexcept
    {
        BOOST_ASSERT_MSG( view_.empty(), "First allocation already performed" );
        return expand( sz ) ? data() : nullptr;
    }

    bool expand( std::size_t const target_size ) noexcept { return resizable_mapping::expand( target_size )().succeeded(); }

    void shrink( std::size_t const target_size ) noexcept { resizable_mapping::shrink( target_size )().assume_succeeded(); }
}; // allocator_backing_mapping

// WiP/toy attempt to provide an "extended STL-compatible allocator that
// offers advanced allocation mechanisms (in-place expansion, shrinking..)"
// that would work specifically with Boost.Container contiguous/'flat'
// containers (i.e. expect only a single allocation that is later only resized).
// So far the attempt fails because Boost.Container expect that a successful
// expand_bwd allocation command implies that the start/base address of the
// allocation has not moved yet this need not hold (is not necessary) for a VM
// based allocator - as memory can be remapped to a new location without any
// copying actually taking place (a safe operation for trivial_abi types).
// Similarily the expand_fwd allocation has a similar expectation which again
// need not hold.
// https://github.com/boostorg/container/issues/260
//
// https://arxiv.org/pdf/2108.07223.pdf Metall: A Persistent Memory Allocator For Data-Centric Analytics
// https://my.eng.utah.edu/~cs4400/malloc.pdf
// https://github.com/templeblock/mmap_allocator

template < typename T, typename sz_t = std::size_t >
class allocator
{
private:
    using allocation_commands = allocation_flags::type;

    allocator_backing_mapping * p_storage_{ nullptr };

    static T *  to_t_ptr( extendable_mapped_view::value_type * const ptr ) noexcept { return reinterpret_cast<T *>( ptr ); }
    static sz_t  to_t_sz( auto                                 const sz  ) noexcept { return static_cast<sz_t>( sz / sizeof( T ) ); }

public:
    using value_type      = T;
    using       pointer   = T *;
    using const_pointer   = T const *;
    using       reference = T &;
    using const_reference = T const &;
    using       size_type = sz_t;
    using difference_type = std::make_signed_t<size_type>;

    using version = version_2_tag<allocator>;

    //!Obtains an allocator that allocates
    //!objects of type T2
    template<class T2>
    struct rebind
    {
        typedef allocator<T2, sz_t/*, Version, AllocationDisableMask*/> other;
    };

    //!Default constructor
    //!Never throws
    constexpr allocator( allocator_backing_mapping * const p_storage = nullptr ) noexcept : p_storage_{ p_storage } {}

    constexpr allocator( allocator       && other ) noexcept { swap( other ); }
    constexpr allocator( allocator const &  other ) noexcept : p_storage_{ other.p_storage_ } {}

    //!Allocates memory for an array of count elements.
    //!Throws bad_alloc if there is no enough memory
    //!If Version is 2, this allocated memory can only be deallocated
    //!with deallocate() or (for Version == 2) deallocate_many()
    [[ nodiscard ]] pointer allocate( size_type const count, [[ maybe_unused ]] void const * const hint = nullptr )
    {
        BOOST_ASSERT_MSG( p_storage_, "No attached storage." );

        if ( count > max_size() )
            detail::throw_bad_alloc();
        auto const result{ p_storage_->initial_allocation( count * sizeof( T ) ) };
        if ( !result ) [[ unlikely ]]
            detail::throw_bad_alloc();
        return to_t_ptr( result );
    }

    //!Deallocates previously allocated memory.
    //!Never throws
    void deallocate( pointer const ptr, size_type const size ) noexcept
    {
        BOOST_VERIFY( to_t_ptr( p_storage_->data() ) == ptr && p_storage_->mapped_size() == size );
        p_storage_->unmap();
    }

    //!Returns the maximum number of elements that could be allocated.
    //!Never throws
    static constexpr size_type max_size() noexcept { return std::numeric_limits<size_type>::max() / sizeof( T ); }

    //!Swaps two allocators, does nothing
    //!because this allocator is stateless
    friend void swap( allocator & left, allocator & right ) noexcept
    {
        using namespace std;
        swap( left.p_storage_, right.p_storage_ );
    }

    //!An allocator always compares to true, as memory allocated with one
    //!instance can be deallocated by another instance
    friend bool operator==( allocator const & left, allocator const & right ) noexcept
    {
        return left.p_storage_ == right.p_storage_;
    }

    //!An advanced function that offers in-place expansion shrink to fit and new allocation
    //!capabilities. Memory allocated with this function can only be deallocated with deallocate()
    //!or deallocate_many().
    // https://www.open-std.org/jtc1/sc22/wg21/docs/papers/2006/n2045.html
    [[ nodiscard ]] pointer allocation_command
    (
        allocation_commands const command,
        size_type           const limit_size,
        size_type & prefer_in_recvd_out_size,
        pointer   & reuse
    )
    {
        BOOST_ASSERT_MSG( p_storage_, "No assigned storage" );

        namespace af = allocation_flags;

        BOOST_ASSERT_MSG( !( command & af::expand_bwd  ) || ( command & af::expand_fwd ), "Unimplemented command" );
        BOOST_ASSERT_MSG( !( command & af::zero_memory )                                , "Unimplemented command" );
        BOOST_ASSERT_MSG( !!( command & af::shrink_in_place ) != !!( command & ( af::allocate_new | af::expand_fwd | af::expand_bwd ) ), "Conflicting commands" );

        BOOST_ASSERT( !reuse || reuse == to_t_ptr( p_storage_->data() ) );
        auto const preferred_size     { prefer_in_recvd_out_size };
        auto const preferred_byte_size{ static_cast<size_type>( preferred_size * sizeof( T ) ) };
        auto const current_size       { to_t_sz( p_storage_->mapped_size() ) };
        bool success{ false };
        if ( reuse && ( command & af::expand_fwd ) )
        {
            BOOST_ASSUME( preferred_size >= current_size );
            success = p_storage_->expand( preferred_byte_size );
            BOOST_ASSUME( to_t_sz( p_storage_->mapped_size() ) <= limit_size );
        }
        else
        if ( reuse && ( command & ( af::shrink_in_place | af::try_shrink_in_place ) ) )
        {
            BOOST_ASSUME( preferred_size <= current_size );
            p_storage_->shrink( preferred_byte_size );
            BOOST_ASSUME( to_t_sz( p_storage_->mapped_size() ) >= limit_size );
            BOOST_ASSERT( reuse == to_t_ptr( p_storage_->data() ) );
            success = true;
        }
        else
        if ( command & af::allocate_new )
        {
            auto ptr{ p_storage_->initial_allocation( preferred_byte_size ) };
            if ( ptr ) [[ likely ]]
            {
                BOOST_ASSERT( ptr == p_storage_->data() );
                reuse   = nullptr;
                success = true;
            }
        }
        else
        {
            BOOST_UNREACHABLE();
        }

        if ( success ) [[ likely ]]
        {
            reuse                    = reuse ? to_t_ptr( p_storage_->data       () ) : nullptr;
            prefer_in_recvd_out_size =         to_t_sz ( p_storage_->mapped_size() )          ;
            return to_t_ptr( p_storage_->data() );
        }

        if ( !( command & af::nothrow_allocation ) )
            detail::throw_bad_alloc();

        return nullptr;
    }

    //!Returns maximum the number of objects the previously allocated memory
    //!pointed by p can hold.
    //!Memory must not have been allocated with
    //!allocate_one or allocate_individual.
    //!This function is available only with Version == 2
    [[ nodiscard ]] size_type size( pointer const p ) const noexcept
    {
        BOOST_VERIFY( p == p_storage_->data() );
        return p_storage_->mapped_size();
    }

#if 0 // not implemented/supported/needed yet
    //!Allocates just one object. Memory allocated with this function
    //!must be deallocated only with deallocate_one().
    //!Throws bad_alloc if there is no enough memory
    [[ nodiscard ]] pointer allocate_one() = delete;

    //!Allocates many elements of size == 1.
    //!Elements must be individually deallocated with deallocate_one()
    void allocate_individual( std::size_t num_elements, multiallocation_chain & chain ) = delete;

    //!Deallocates memory previously allocated with allocate_one().
    //!You should never use deallocate_one to deallocate memory allocated
    //!with other functions different from allocate_one() or allocate_individual.
    //Never throws
    void deallocate_one( pointer p ) noexcept = delete;

    //!Deallocates memory allocated with allocate_one() or allocate_individual().
    //!This function is available only with Version == 2
    void deallocate_individual( multiallocation_chain & chain ) noexcept = delete;

    //!Allocates many elements of size elem_size.
    //!Elements must be individually deallocated with deallocate()
    void allocate_many( size_type elem_size, std::size_t n_elements, multiallocation_chain & chain ) = delete;

    //!Allocates n_elements elements, each one of size elem_sizes[i]
    //!Elements must be individually deallocated with deallocate()
    void allocate_many( const size_type * elem_sizes, size_type n_elements, multiallocation_chain & chain ) = delete;

    //!Deallocates several elements allocated by
    //!allocate_many(), allocate(), or allocation_command().
    void deallocate_many( multiallocation_chain & chain ) noexcept = delete;
#endif
}; // class allocator

//------------------------------------------------------------------------------
} // namespace namespace psi::vm
//------------------------------------------------------------------------------
