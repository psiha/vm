////////////////////////////////////////////////////////////////////////////////
///
/// \file vector.hpp
/// ----------------
///
/// Unified vector header: provides the vector<Storage, Growth> template that
/// combines any storage backend with the standard container interface
/// (push_back, iterators, etc.) directly in one class.
///
/// Usage:
///   vector<vm_storage<T>>                      → vm_vector<T>
///   vector<heap_storage<T, crt_allocator<T>>>  → heap_vector<T>
///   vector<thin_storage<T>>                    → thin_vector<T>
///   vector<fixed_storage<T, N>>                → fc_vector<T, N>
///   vector<sbo_hybrid<T, N>>                   → small_vector<T, N>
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
#include <psi/vm/checked_iterator.hpp>
#include <psi/vm/allocators/allocator_base.hpp> // detail::length_error
#include <psi/vm/containers/abi.hpp>
#include <psi/vm/containers/complete.hpp>
#include <psi/vm/containers/growth_policy.hpp>
#include <psi/vm/containers/is_trivially_moveable.hpp>
#include <psi/vm/containers/trivially_destructible_after_move.hpp>
#include <psi/vm/populate.hpp>

#include <psi/build/attributes.hpp>
#include <psi/build/disable_warnings.hpp>

#include <boost/assert.hpp>
#include <boost/config_ex.hpp>

#include <algorithm>
#include <atomic> // std::memory_order
#include <compare>
#include <concepts>
#include <climits>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <iterator>
#include <memory>
#include <ranges>
#include <span>
#include <type_traits>
#include <std_fix/const_iterator.hpp>
//------------------------------------------------------------------------------
#include <initializer_list>
#include <utility>
namespace boost::container { struct try_emplace_t; }
//------------------------------------------------------------------------------
namespace psi::vm
{
//------------------------------------------------------------------------------

PSI_WARNING_DISABLE_PUSH()
PSI_WARNING_MSVC_DISABLE( 5030 ) // unrecognized attribute

namespace detail
{
    // throw_out_of_range declared in abi.hpp, defined in src/containers/errors.cpp

    template <bool support_incomplete_types, typename value_type>
    struct vector_value_types
    {
        // Default path: pass_in_reg (works for complete T).
        using param_const_ref = pass_in_reg<value_type>;
        using       iterator         = checked_iterator      <value_type>;
        using const_iterator         = checked_const_iterator<value_type>;
    };

    template <typename value_type>
    struct vector_value_types<true, value_type>
    {
        // Incomplete / recursive strong-typedef value_type: avoid complete<T>
        // and checked iterators at class scope.
        using param_const_ref        = value_type const &;
        using       iterator         = value_type *;
        using const_iterator         = value_type const *;
    };

    struct init_policy_tag{};

    // --- Storage-independent element movement algorithms ---
    // Parameterized only on T, not on Storage. Avoids per-storage-type
    // template instantiation for identical element-shifting logic.

    /// Shift elements right by n positions to make room for insertion.
    /// Operates on raw T* pointers — caller is responsible for
    /// size bookkeeping and ensuring sufficient capacity.
    template <typename T>
    void shift_elements_right( T * const data, std::size_t const current_size, std::size_t const position, std::size_t const n ) noexcept( std::is_nothrow_move_constructible_v<T> )
    {
        auto const elements_to_move{ current_size - position };
        if constexpr ( is_trivially_moveable<T> )
        {
            PSI_WARNING_DISABLE_PUSH()
            PSI_WARNING_CLANG_DISABLE( -Wnontrivial-memcall ) // e.g. for trivial_abi std::string
            // Clang does not use is_trivially_moveable/trivial_abi and is incorrect
            // (i.e. an uninitialized_move_backwards is required)
            // guard the degenerate call: with nothing to move on an empty
            // container data is null and memmove's nonnull attribute makes
            // even a zero-count call UB (flagged by UBSan)
            if ( elements_to_move ) [[ likely ]]
                std::memmove( &data[ position + n ], &data[ position ], elements_to_move * sizeof( T ) );
            PSI_WARNING_DISABLE_POP()
        }
        else
        {
            // Phase 1: move the last min(n, elements_to_move) elements into
            // truly uninitialized space past the old end. No overlap possible.
            auto const uninit_count{ std::min( n, elements_to_move ) };
            std::uninitialized_move
            (
                &data[ current_size - uninit_count ],
                &data[ current_size ],
                &data[ current_size - uninit_count + n ] // each element lands n slots up (== current_size only when n <= elements_to_move)
            );
            // Phase 2: shift remaining elements backward within initialized
            // space (source and destination may overlap but move_backward
            // handles right-to-left correctly).
            if ( elements_to_move > n )
            {
                std::move_backward
                (
                    &data[ position ],
                    &data[ position + elements_to_move - n ],
                    &data[ current_size ]
                );
            }
        }
    }

    /// Overwrite existing elements from an input range. Returns the number
    /// of elements written (i.e. min(dest_count, source_count)).
    /// Updates `first` to point past the consumed source elements.
    template <typename T, typename It>
    std::size_t overwrite_from_range( T * __restrict const dest, std::size_t const dest_count, It & first, It const last ) noexcept( std::is_nothrow_assignable_v<T &, decltype( *first )> )
    {
        if constexpr ( std::random_access_iterator<It> )
        {
            auto const n{ std::min( dest_count, static_cast<std::size_t>( std::distance( first, last ) ) ) };
            auto const result{ std::ranges::copy_n( first, n, dest ) };
            first = result.in;
            return n;
        }
        else
        {
            std::size_t count{ 0 };
            while ( ( first != last ) && ( count < dest_count ) )
            {
                dest[ count ] = *first;
                ++first;
                ++count;
            }
            return count;
        }
    }
} // namespace detail

template <std::unsigned_integral Target>
[[ gnu::const ]] constexpr Target verified_cast( std::unsigned_integral auto const source ) noexcept
{
    auto constexpr target_max{ std::numeric_limits<Target>::max() };
    BOOST_ASSUME( source <= target_max );
    auto const result{ static_cast<Target>( source ) };
    BOOST_ASSUME( result == source );
    return result;
}

struct no_init_t      : detail::init_policy_tag{}; inline constexpr no_init_t      no_init     ;
struct default_init_t : detail::init_policy_tag{}; inline constexpr default_init_t default_init;
struct value_init_t   : detail::init_policy_tag{}; inline constexpr value_init_t   value_init  ;

template <typename T>
concept init_policy = std::is_base_of_v<detail::init_policy_tag, T>;


/// Concept matching types that carry the psi_vm_vector_tag.
template <typename T>
concept psi_vm_vector = requires { typename std::remove_cvref_t<T>::psi_vm_vector_tag; };


// Destroys elements only when they are not trivial. The destroying destructor
// is constrained to that case and the other is defaulted, so a vector of a
// trivial element stays trivially destructible. Incomplete element types skip
// the trait (it requires a complete type) and always destroy. The body runs
// before Storage frees the buffer.
template <typename T, bool support_incomplete_types>
consteval bool vector_destroys_elements() noexcept {
    // The trait needs a complete T. An incomplete element (the class is
    // instantiated before the type is finished) always destroys, which is
    // what a user-provided destructor did. A later complete trivial T in a
    // different instantiation still gets the trivial destructor.
    if constexpr ( support_incomplete_types ) { return true; }
    else if constexpr ( requires { sizeof( T ); } ) { return !std::is_trivially_destructible_v<T>; }
    else { return true; }
}

////////////////////////////////////////////////////////////////////////////////
/// \class vector
///
/// \brief Storage-parameterized vector. The Storage class provides the
///        backing memory (allocation, growth, shrinkage) while vector<>
///        provides the standard container interface (push_back, iterators,
///        copy/move, etc.) directly.
///
/// The Storage class must satisfy the VectorStorage contract:
///   Required types: value_type, size_type
///   Required static: storage_zero_initialized (bool constexpr)
///   Required methods:
///     T* data() noexcept / T const* data() const noexcept
///     size_type size() const noexcept
///     size_type capacity() const noexcept
///     bool empty() const noexcept
///     T* storage_init(size_type)
///     T* storage_grow_to(size_type)
///     T* storage_grow_to_zeroed(size_type) (only with storage_zero_initialized:
///         exact growth, the new elements all zero bytes)
///     T* storage_shrink_to(size_type) noexcept
///     void storage_shrink_size_to(size_type) noexcept
///     void storage_dec_size() noexcept
///     void storage_inc_size() noexcept
///     void storage_free() noexcept
///   Optional methods:
///     bool storage_try_expand_capacity(size_type) noexcept
///     void storage_shrink_to_fit() noexcept
///     void swap(Storage &) noexcept
///     T* storage_init_like(Storage const &) (for a storage that holds more than
///         the elements: storage_init() for the size of the other storage, with
///         the rest copied from it)
///     T const* data(std::memory_order) const noexcept and
///     void storage_assign(Storage &&, std::memory_order) noexcept (for a
///         storage whose data() is null exactly while it has no block: a load of
///         that pointer, and a move into a storage without a block that writes
///         the pointer last, both with the given order)
///
/// A gsl::Owner (it owns the elements it views), so clang warns, as it does for
/// the standard containers, when a gsl::Pointer (a std::span, an
/// attributed_span, ...) made from a temporary one outlives it; and the members
/// that hand out a pointer, a reference, an iterator or a span into the
/// elements are lifetimebound, so the same holds for what they return.
///
////////////////////////////////////////////////////////////////////////////////
template <typename Storage, geometric_growth Growth = geometric_growth{}, bool support_incomplete_types = false>
class [[ nodiscard, clang::trivial_abi, gsl::Owner( typename Storage::value_type ) ]] vector
    :
    public Storage
{
    using storage_t   = Storage;
    using value_types = detail::vector_value_types<support_incomplete_types, typename storage_t::value_type>;

public:
    using psi_vm_vector_tag      = void; // tag for constraining free comparison operators
    using storage_type           = storage_t; // what the converting constructor takes
    using value_type             = typename storage_t::value_type;
    using size_type              = typename storage_t::size_type;
    using       pointer          = value_type       *;
    using const_pointer          = value_type const *;
    using       reference        = value_type       &;
    using const_reference        = value_type const &;
    using param_const_ref        = typename value_types::param_const_ref;
    using difference_type        = std::ptrdiff_t; // the iterators' own: a signed size_type cannot hold the upper half of the indices
    using       iterator         = typename value_types::iterator;
    using const_iterator         = typename value_types::const_iterator;
    using       reverse_iterator = std::reverse_iterator<      iterator>;
    using const_reverse_iterator = std::reverse_iterator<const_iterator>;

    //! How a length past what size_type can count is reported. A storage that
    //! has its own rule for lengths past its ceiling (heap_storage) decides;
    //! otherwise it follows the storage's growth: a `length_error` where
    //! growing can throw anyway, an assertion where growing is noexcept (e.g.
    //! a fixed-capacity container with an asserting overflow policy), so no
    //! noexcept growth acquires a throw.
    static bool consteval length_error_is_reportable() noexcept
    {
        if constexpr ( requires { { storage_t::length_error_is_reportable } -> std::convertible_to<bool>; } )
            return storage_t::length_error_is_reportable;
        else
            return !noexcept( std::declval<storage_t &>().template storage_grow_to<Growth>( size_type{} ) );
    }

private:
    // Intermediate lengths - a `size() + delta` sum, a range's std::size_t
    // extent - are formed in this type, wider than a narrow size_type, so one
    // past what size_type can count is seen and refused instead of wrapping
    // into a small, valid-looking length. With size_type == std::size_t it is
    // size_type itself and nothing changes.
    using wide_size_type = std::conditional_t<( sizeof( size_type ) < sizeof( std::size_t ) ), std::size_t, size_type>;
    static bool constexpr lengths_can_overflow{ sizeof( wide_size_type ) > sizeof( size_type ) };

    static bool consteval noexcept_sizing() noexcept
    {
        if constexpr ( lengths_can_overflow )
            return !length_error_is_reportable();
        else
            return true;
    }

    //! Narrows an intermediate length to size_type, refusing one size_type
    //! cannot count. Only representability is judged here: a representable
    //! length past what the storage can hold is the storage's to refuse,
    //! under its own policy.
    [[ nodiscard ]] static constexpr size_type checked_size( wide_size_type const length ) noexcept( noexcept_sizing() )
    {
        if constexpr ( lengths_can_overflow )
        {
            if ( length > std::numeric_limits<size_type>::max() ) [[ unlikely ]]
                detail::length_error<length_error_is_reportable()>();
        }
        return static_cast<size_type>( length );
    }
    //! A range's extent, whatever integer type the range counts it in.
    [[ nodiscard ]] static constexpr size_type checked_size( std::integral auto const extent ) noexcept( noexcept_sizing() )
    requires( !std::same_as<decltype( extent ), wide_size_type> )
    {
        return checked_size( static_cast<wide_size_type>( extent ) );
    }

    //! `base + delta`, formed without wrapping.
    [[ nodiscard ]] static constexpr size_type checked_sum( size_type const base, size_type const delta ) noexcept( noexcept_sizing() )
    {
        return checked_size( static_cast<wide_size_type>( static_cast<wide_size_type>( base ) + delta ) );
    }

    constexpr auto begin_ptr( this auto & self ) noexcept { return self.data(); }
    constexpr auto   end_ptr( this auto & self ) noexcept { return self.data() + self.size(); }
    constexpr iterator make_iterator( value_type * const ptr ) noexcept
    {
        if constexpr ( support_incomplete_types )
            return ptr;
        else
            return detail::make_checked_iterator( ptr, begin_ptr(), end_ptr() );
    }
    constexpr iterator make_iterator( size_type const offset ) noexcept
    {
        auto const begin{ data() };
        return make_iterator( begin + offset );
    }
    constexpr const_iterator make_iterator( size_type const offset ) const noexcept
    {
        return { const_cast<vector &>( *this ).make_iterator( offset ) };
    }

    // Permanent debug poison (MSVC-debug-heap style). Fills freshly-acquired
    // `no_init` element storage with 0xCD so a read-before-write surfaces as an
    // obviously-wild value (0xCDCDCDCD as an index ~= 3.45e9 -> wild store; as a
    // pointer -> unmapped) AT the misuse site, instead of silently inheriting
    // heap garbage that only intermittently corrupts a neighbour allocation.
    // Guards:
    //   - !storage_zero_initialized: zero-init (VM/mmap) storage carries no
    //     garbage AND value_init relies on its zero-promise -> never poison it.
    //   - is_trivially_copyable: only raw POD element storage; non-trivial types
    //     get proper construction over this region anyway.
    //   - runtime only (skipped during constant evaluation).
    // 0xCD (not 0xFF) deliberately avoids colliding with the -1 / SIZE_MAX /
    // calc_na-style sentinels that are frequently valid values.
    static constexpr void poison_no_init( [[ maybe_unused ]] value_type * const first, [[ maybe_unused ]] size_type const count ) noexcept
    {
#   ifndef NDEBUG
        if constexpr ( std::is_trivially_copyable_v<value_type> && !storage_t::storage_zero_initialized )
        {
            if ( count && !std::is_constant_evaluated() )
            {
                std::memset( static_cast<void *>( first ), 0xCD, static_cast<std::size_t>( count ) * sizeof( value_type ) );
            }
        }
#   endif
    }

    // Constructor helpers. Potentially throwing: storage_init() allocates, and
    // rejects sizes the storage cannot represent. The constructors' own
    // noexcept-specifiers are what state the contract to callers.
    constexpr void initialized_impl( size_type const initial_size, no_init_t )
    {
        storage_t::storage_init( initial_size );
        BOOST_ASSUME( this->size() == initial_size );
        poison_no_init( this->data(), initial_size );
    }

    // GCC 15.2.1 bug: when a base-class constructor inherited via
    // `using base::base` writes through a CRTP static_cast<Impl&>(*this)
    // downcast to a union member in the derived class, the optimizer's dead
    // store elimination incorrectly treats those writes as dead after
    // inlining (Release/LTO). Clobbering the data pointer prevents this.
#if defined( __GNUC__ ) && !defined( __clang__ )
    constexpr value_type * gcc_dse_workaround( value_type * p ) noexcept
    {
        if !consteval { asm volatile( "" : "+r"( p ) :: "memory" ); }
        return p;
    }
#else
    static constexpr value_type * gcc_dse_workaround( value_type * p ) noexcept { return p; }
#endif

    constexpr void initialized_impl( size_type const initial_size, default_init_t )
    {
        initialized_impl( initial_size, no_init );
        std::uninitialized_default_construct_n( gcc_dse_workaround( this->data() ), this->size() );
    }
    constexpr void initialized_impl( size_type const initial_size, value_init_t )
    {
        initialized_impl( initial_size, no_init );
        if constexpr ( std::is_trivially_constructible_v<value_type> && storage_t::storage_zero_initialized )
        {
            BOOST_ASSERT_MSG
            (
                !initial_size || ( *std::max_element( this->data(), this->size() ) == 0 ),
                "Broken storage promise to zero-init"
            );
        }
        else
        {
            std::uninitialized_value_construct_n( gcc_dse_workaround( this->data() ), this->size() );
        }
    }

    // The copy constructor's: copies other's elements to dst, this vector's
    // still uninitialized elements.
    constexpr void copy_construct_elements( vector const & other, value_type * const dst )
    {
        try { std::uninitialized_copy_n( other.data(), other.size(), dst ); }
        catch( ... ) { storage_t::storage_free(); throw; }
    }

public:
    // MSVC (19.52) fails compilation if this is a variable (C2027: vector is still incomplete there)
    static bool consteval noexcept_storage() { return noexcept( std::declval<vector &>().storage_grow_to( size_type( 123 ) ) ); };

    // non standard default: default-initialization
    constexpr explicit vector( size_type const initial_size ) noexcept( noexcept_storage() && std::is_nothrow_default_constructible_v<value_type> ) : vector( initial_size, default_init ) {}
    constexpr vector( size_type const initial_size, init_policy auto const policy ) noexcept( noexcept_storage() && std::is_nothrow_default_constructible_v<value_type> )
        : storage_t{}
    {
        initialized_impl( initial_size, policy );
    }

    constexpr vector( size_type const count, param_const_ref const value ) noexcept( noexcept_storage() && std::is_nothrow_copy_constructible_v<value_type> )
        : storage_t{}
    {
        initialized_impl( count, no_init );
        std::uninitialized_fill_n( gcc_dse_workaround( this->data() ), count, value );
        BOOST_ASSUME( this->size() == count );
    }

    // The sizing verbs refuse, at compile time, an unsigned count wider than
    // size_type (see narrowing_size): the narrowing would happen at the call,
    // where nothing could check it. The storage's reserve() does the same.
    explicit vector( narrowing_size<size_type> auto, auto && ... ) = delete;
    void assign( narrowing_size<size_type> auto, param_const_ref ) = delete;
    void resize( narrowing_size<size_type> auto, auto && ... ) = delete;
    iterator insert( const_iterator, narrowing_size<size_type> auto, param_const_ref ) = delete;
    bool stable_reserve( narrowing_size<size_type> auto ) = delete;
    value_type * grow_to          ( narrowing_size<size_type> auto, auto && ) = delete;
    value_type * grow_by          ( narrowing_size<size_type> auto, auto && ) = delete;
    value_type * grow_by_amortized( narrowing_size<size_type> auto, auto && ) = delete;
    void shrink_to( narrowing_size<size_type> auto ) = delete;
    void shrink_by( narrowing_size<size_type> auto ) = delete;

    template <std::input_iterator It>
    constexpr vector( It const first, It const last ) noexcept( noexcept_storage() && noexcept_sizing() && std::is_nothrow_copy_constructible_v<value_type> )
        : storage_t{}
    {
        if constexpr ( std::random_access_iterator<It> )
        {
            auto const sz{ checked_size( std::distance( first, last ) ) };
            initialized_impl( sz, no_init );
            std::uninitialized_copy_n( first, sz, gcc_dse_workaround( this->data() ) );
        }
        else
        {
            initialized_impl( 0, no_init );
            std::copy( first, last, std::back_inserter( *this ) );
        }
    }

    constexpr vector( std::initializer_list<value_type> const initial_values ) noexcept( noexcept_storage() && noexcept_sizing() && std::is_nothrow_copy_constructible_v<value_type> )
        : vector( initial_values.begin(), initial_values.end() )
    {}

    //! <b>Effects</b>: Assigns the the range [first, last) to *this.
    //!
    //! <b>Throws</b>: If memory allocation throws or T's copy/move constructor/assignment or
    //!   T's constructor/assignment from dereferencing InpIt throws.
    //!
    //! <b>Complexity</b>: Linear to n.
    //!
    //! A shorter range releases the capacity past the new size, as
    //! shrink_to_fit() does, so an empty one can leave the vector without a
    //! block: not filled, as the ordered assign() calls it.
    template <std::input_iterator It, typename Sentinel = It>
    requires std::sentinel_for<Sentinel, It>
    void assign( It first, Sentinel const last )
    {
        // Overwrite all elements we can from [first, last)
        auto const overwritten{ detail::overwrite_from_range( data(), this->size(), first, last ) };

        if ( first == last )
        {
            // There are no more elements in the sequence, erase remaining
            auto const target_size{ static_cast<size_type>( overwritten ) };
            std::destroy( data() + target_size, data() + this->size() );
            this->storage_shrink_to( target_size );
        }
        else
        {
            // There are more elements in the range, insert the remaining ones
            append_range( std::ranges::subrange( first, last ) );
        }
    }

    template <std::random_access_iterator It>
    void assign( It const first, It const last )
    requires( std::is_trivially_destructible_v<value_type> )
    {
        auto const input_size{ checked_size( std::distance( first, last ) ) };
        resize( input_size, no_init );
        std::uninitialized_copy_n( first, input_size, begin() );
    }
    template <std::ranges::range Rng>
    void assign( Rng && data )
    {
        if constexpr ( std::ranges::sized_range<Rng> )
        {
            auto const input_size{ checked_size( std::size( data ) ) };
            if constexpr ( std::is_trivially_destructible_v<value_type> )
            {
                // Pedantic exception-safety for weirdos which may throw on copy
                // or move yet are trivially destructible (!?). Reserve first,
                // construct all elements, then commit the new size.
                // Uses construction (not assignment) to handle type conversions.
                this->reserve( input_size );
                this->storage_shrink_size_to( 0 ); // basic guarantee
                // NB: use `std::ranges::uninitialized_move_n` rather than
                // `std::uninitialized_move_n` — the non-ranges version of
                // libc++ materializes the source dereference into a temporary
                // inside the iter_move lambda (`return std::move(*it);`),
                // leaving the caller with a dangling rvalue reference when
                // `*it` is a prvalue (e.g. `std::views::iota`). The ranges
                // variant routes through `std::ranges::iter_move`, which
                // correctly returns prvalue-yielding dereferences by value.
                if constexpr ( std::is_rvalue_reference_v<Rng &&> )
                    std::ranges::uninitialized_move_n( std::ranges::begin( data ), input_size, this->data(), std::unreachable_sentinel );
                else
                    std::uninitialized_copy_n( std::ranges::begin( data ), input_size, this->data() );
                this->storage_grow_to( input_size );
                return;
            }
            else
            {
                auto       first   { std::ranges::begin( data ) };
                auto const last    { std::ranges::end  ( data ) };
                auto const old_size{ this->size() };
                // Phase 1: overwrite existing elements in-place.
                auto const overwritten{ detail::overwrite_from_range( this->data(), old_size, first, last ) };
                if ( input_size <= old_size )
                {
                    std::destroy( this->data() + overwritten, this->data() + old_size );
                    this->storage_shrink_size_to( input_size );
                }
                else
                {
                    // Phase 2: reserve capacity (size stays at old_size for exception
                    // safety — if construction throws, the dtor sees the correct size).
                    this->reserve( input_size );
                    // See the sized/trivial branch above: the non-ranges
                    // std::uninitialized_move has a dangling-reference bug
                    // for iterators whose operator* returns a prvalue.
                    if constexpr ( std::is_rvalue_reference_v<Rng &&> )
                        std::ranges::uninitialized_move( first, last, this->data() + overwritten, std::unreachable_sentinel );
                    else
                        std::uninitialized_copy( first, last, this->data() + overwritten );
                    // Commit: capacity already reserved, just update size_.
                    this->storage_grow_to( input_size );
                }
                return;
            }
        }
        else
        {
            auto const begin{ std::begin( data ) };
            auto const end  { std::end  ( data ) };
            if constexpr ( std::is_rvalue_reference_v<Rng> )
                assign( std::make_move_iterator( begin ), std::make_move_iterator( end ) );
            else
                assign( begin, end );
        }
    }
    void assign( vector && other ) noexcept( std::is_nothrow_move_assignable_v<vector> )
    {
        *this = std::move( other );
    }

    //! <b>Effects</b>: Fills a vector that has no block, and that other threads
    //!   may be asking data( order ), from source, which is another vector. The
    //!   order is std::memory_order_release (or seq_cst). One thread at a time
    //!   may do it, and as long as there are readers nothing may change the
    //!   vector afterwards.
    //!
    //! A vector is filled while it has a block, and a source without one gets
    //! one first, also when it has no elements. An empty vector keeps its block
    //! through whatever only changes the size or adds room: clear(), resize(),
    //! erase(), pop_back(), reserve() and v = {}. It can lose it, and then reads
    //! as not filled, to whatever hands memory back or exchanges blocks:
    //! shrink_to_fit(), assign() from iterators or from a range of unknown size,
    //! an assignment from another vector, swap(), moving from it and, where the
    //! storage has it, release(). (A copy of an empty vector need not have a
    //! block; fill it with this function too.)
    //!
    //! That *this has no block and that source is another vector are
    //! preconditions: they are asserted, and without assertions breaking them is
    //! undefined behaviour. There is no such operation for a vector that has a
    //! block: a reader could still be using it, and no memory order says when it
    //! can be freed.
    //!
    //! <b>Throws</b>: If allocating that block throws. *this is then unchanged.
    void assign( vector && source, std::memory_order const order )
    requires requires( storage_t & s ) { s.storage_assign( std::move( s ), order ); }
    {
        BOOST_ASSERT_MSG( !storage_t::data(), "the ordered assign only fills a vector without a block" );
        BOOST_ASSERT_MSG( this != &source   , "the ordered assign takes the block of another vector" );
        // The pointer tells the readers that the vector is filled, so an empty result
        // needs a block too: without one it would read as not filled and be computed again.
        if ( !source.storage_t::data() )
            source.reserve( 1 );
        storage_t::storage_assign( std::move( source ), order );
    }
    //! The ordered assign() with std::memory_order_release. It has no order that
    //! could be left out, while assign() without its order compiles and is not
    //! safe under readers.
    void publish( vector && source )
    requires requires( storage_t & s ) { s.storage_assign( std::move( s ), std::memory_order_release ); }
    {
        assign( std::move( source ), std::memory_order_release );
    }
    template <std::ranges::range Rng>
    void assign_range( Rng && data ) { assign( std::forward<Rng>( data ) ); }

    //! <b>Effects</b>: Assigns the n copies of val to *this.
    //!
    //! <b>Throws</b>: If memory allocation throws or
    //!   T's copy/move constructor/assignment throws.
    //!
    //! <b>Complexity</b>: Linear to n.
    void assign( size_type const n, param_const_ref val )
    {
        if constexpr ( std::is_trivially_destructible_v<value_type> )
        {
            resize( n, no_init );
            std::uninitialized_fill_n( data(), n, val );
        }
        else
        {
            auto const current_size{ this->size() };
            auto const overwrite_count{ std::min( n, current_size ) };
            std::fill_n( begin(), overwrite_count, val );
            if ( n > current_size )
            {
                auto const data{ grow_to( n, no_init ) };
                std::uninitialized_fill_n( &data[ current_size ], n - current_size, val );
            }
            else
            {
                std::destroy( nth( n ), end() );
                this->storage_shrink_size_to( n );
            }
        }
    }

    //////////////////////////////////////////////
    //
    //                iterators
    //
    //////////////////////////////////////////////

    //! <b>Effects</b>: Returns an iterator to the first element contained in the vector.
    //! <b>Throws</b>: Nothing.
    //! <b>Complexity</b>: Constant.
    [[ nodiscard ]]       iterator  begin()       noexcept PSI_LIFETIMEBOUND { return make_iterator( size_type{ 0 } ); }
    [[ nodiscard ]] const_iterator  begin() const noexcept PSI_LIFETIMEBOUND { return const_cast<vector &>( *this ).begin(); }
    [[ nodiscard ]] const_iterator cbegin() const noexcept PSI_LIFETIMEBOUND { return begin(); }

    //! <b>Effects</b>: Returns an iterator to the end of the vector.
    //!
    //! <b>Throws</b>: Nothing.
    //!
    //! <b>Complexity</b>: Constant.
    [[ nodiscard ]]       iterator  end()       noexcept PSI_LIFETIMEBOUND { return make_iterator( this->size() ); }
    [[ nodiscard ]] const_iterator  end() const noexcept PSI_LIFETIMEBOUND { return const_cast<vector &>( *this ).end(); }
    [[ nodiscard ]] const_iterator cend() const noexcept PSI_LIFETIMEBOUND { return end(); }

    //! <b>Effects</b>: Returns a reverse_iterator pointing to the beginning
    //! of the reversed vector.
    //! <b>Throws</b>: Nothing.
    //! <b>Complexity</b>: Constant.
    [[ nodiscard ]] reverse_iterator        rbegin()       noexcept PSI_LIFETIMEBOUND { return std::make_reverse_iterator( end() ); }
    [[ nodiscard ]] const_reverse_iterator  rbegin() const noexcept PSI_LIFETIMEBOUND { return std::make_reverse_iterator( end() ); }
    [[ nodiscard ]] const_reverse_iterator crbegin() const noexcept PSI_LIFETIMEBOUND { return rbegin(); }

    //! <b>Effects</b>: Returns a reverse_iterator pointing to the end
    //! of the reversed vector.
    //! <b>Throws</b>: Nothing.
    //! <b>Complexity</b>: Constant.
    [[ nodiscard ]] reverse_iterator        rend()       noexcept PSI_LIFETIMEBOUND { return std::make_reverse_iterator( begin() ); }
    [[ nodiscard ]] const_reverse_iterator  rend() const noexcept PSI_LIFETIMEBOUND { return std::make_reverse_iterator( begin() ); }
    [[ nodiscard ]] const_reverse_iterator crend() const noexcept PSI_LIFETIMEBOUND { return rend(); }

    //////////////////////////////////////////////
    //
    //                capacity
    //
    //////////////////////////////////////////////

    //! <b>Effects</b>: Returns true if the vector contains no elements.
    //! <b>Throws</b>: Nothing.
    //! <b>Complexity</b>: Constant.
    //! Defers to the storage when it knows better: a layout whose size() is an
    //! arm-dependent decode can answer this without decoding.
    [[ nodiscard, gnu::pure ]] bool empty() const noexcept
    {
        if constexpr ( requires ( storage_t const & s ) { { s.storage_empty() } -> std::same_as<bool>; } )
            return BOOST_UNLIKELY( storage_t::storage_empty() );
        else
            return BOOST_UNLIKELY( this->size() == 0 );
    }

    //! <b>Effects</b>: Returns the largest possible size of the vector.
    //!
    //! <b>Throws</b>: Nothing.
    //!
    //! <b>Complexity</b>: Constant.
    //! \note Defers to the storage when it knows better: a byte-counting
    //! allocator's own size_type can be narrower than what the element count
    //! suggests, and only the storage sees that (heap_storage::max_size()).
    //! The fallback below assumes the storage counts in this container's
    //! size_type, which is what storages without their own max_size() do.
    [[ nodiscard ]] static constexpr size_type max_size() noexcept
    {
        if constexpr ( requires { storage_t::max_size(); } )
            return storage_t::max_size();
        else
            return static_cast<size_type>( std::numeric_limits<size_type>::max() / sizeof( value_type ) );
    }

    // intentional non-standard behaviour: default_init by default
    void resize( size_type const new_size ) { resize( new_size, default_init ); }

    //! <b>Effects</b>: Inserts or erases elements at the end such that
    //!   the size becomes n. New elements are copy constructed from x.
    //!
    //! <b>Throws</b>: If memory allocation throws, or T's copy/move constructor throws.
    //!
    //! <b>Complexity</b>: Linear to the difference between this->size() and new_size.
    void resize( size_type const new_size, init_policy auto const initializer )
    {
        if ( new_size > this->size() )   grow_to( new_size, initializer );
        else                           shrink_to( new_size              );
    }

    // Value-fill overload: new entries get constructed from `default_value`.
    // Kept as a separate overload — constrained on `constructible_from` —
    // so the init-policy tag path is the privileged resolution (a bare
    // tag can't accidentally bind to this value-fill form).
    template <typename U>
    requires( !init_policy<std::remove_cvref_t<U>> && std::constructible_from<value_type, U> )
    void resize( size_type const new_size, U && default_value )
    {
        if ( new_size > this->size() )   grow_to( new_size, std::forward<U>( default_value ) );
        else                           shrink_to( new_size                                   );
    }

    //! <b>Effects</b>: Releases capacity beyond size() back to the storage.
    //! A vector without elements can lose its whole block here, and is then not
    //! filled, as the ordered assign() calls it.
    //!
    //! Of the verbs that reduce size() this is the one that promises to
    //! release memory (with assign() from a shorter range, which also hands
    //! the block back to the storage at the new size); resize() down,
    //! shrink_to()/shrink_by(), erase(), pop_back() and clear() keep the
    //! capacity, as std::vector's do. A storage honours the request as growth
    //! does: in place where it can, otherwise by moving the elements into a
    //! block of the new size (bitwise only for trivially moveable types). It
    //! cannot report a failure, so if that move cannot be made (no memory, a
    //! throwing move) the capacity is kept.
    //!
    //! Storages whose spare capacity is a resource in its own right - a
    //! file-backed mapping, whose capacity is file length - opt in with an
    //! explicit storage_shrink_to_fit(): for those a plain shrink-to-the-
    //! current-size is by construction a no-op (the size is already the
    //! target), so the whole high-water allocation would silently be retained.
    //! The generic fallback stays shrink-to-size, which is what a storage that
    //! reaches its capacity through reallocation needs.
    void shrink_to_fit( ) noexcept
    {
        if constexpr ( requires { this->storage_shrink_to_fit(); } )
            this->storage_shrink_to_fit();
        else
            this->storage_shrink_to( this->size() );
    }

    //! Faults in the pages of the memory of the elements [ first, first + count )
    //! now, before they are written: see psi::vm::populate() for what that buys
    //! (a bulk fill of memory that is about to be written whole), what it costs
    //! (a populated page is resident, used or not) and where it does anything.
    //! The range has to lie within the capacity, not the size: it is for
    //! memory the container has reserved or grown into and is going to fill.
    //! Works on any storage, being memory like any other; for a mapping of a
    //! file it reads (and, to write, dirties) the file's pages, and for a
    //! copy-on-write clone it copies them. Returns whether the pages are
    //! populated, false where nothing was done (can_populate()).
    bool populate( size_type const first, size_type const count, populate_access const access = populate_access::write ) noexcept
    {
        BOOST_ASSERT( std::size_t{ first } + count <= std::size_t{ this->capacity() } );
        return ::psi::vm::populate( this->data() + first, std::size_t{ count } * sizeof( value_type ), access );
    }
    //! populate() of the spare capacity: the elements past size(), up to capacity().
    bool populate_spare_capacity( populate_access const access = populate_access::write ) noexcept
    {
        return populate( this->size(), static_cast<size_type>( this->capacity() - this->size() ), access );
    }

    //////////////////////////////////////////////
    //
    //               element access
    //
    //////////////////////////////////////////////

    //! <b>Requires</b>: !this->empty()
    //!
    //! <b>Effects</b>: Returns a reference to the first
    //!   element of the container.
    //!
    //! <b>Throws</b>: Nothing.
    //!
    //! <b>Complexity</b>: Constant.
    [[ nodiscard ]] auto & front( this auto && self PSI_LIFETIMEBOUND ) noexcept { return self.span().front(); }

    //! <b>Requires</b>: !this->empty()
    //!
    //! <b>Effects</b>: Returns a reference to the last
    //!   element of the container.
    //!
    //! <b>Throws</b>: Nothing.
    //!
    //! <b>Complexity</b>: Constant.
    [[ nodiscard ]] auto & back( this auto && self PSI_LIFETIMEBOUND ) noexcept { return self.span().back(); }

    //! <b>Requires</b>: this->size() > n.
    //!
    //! <b>Effects</b>: Returns a reference to the nth element
    //!   from the beginning of the container.
    //!
    //! <b>Throws</b>: Nothing.
    //!
    //! <b>Complexity</b>: Constant.
    //! (Not with an explicit object parameter: clang ignores lifetimebound on
    //! one in the operator syntax.)
    [[ nodiscard ]]       reference operator[]( size_type const n )       noexcept PSI_LIFETIMEBOUND { return span()[ n ]; }
    [[ nodiscard ]] const_reference operator[]( size_type const n ) const noexcept PSI_LIFETIMEBOUND { return span()[ n ]; }

    //! <b>Requires</b>: this->size() >= n.
    //!
    //! <b>Effects</b>: Returns an iterator to the nth element
    //!   from the beginning of the container. Returns end()
    //!   if n == this->size().
    //!
    //! <b>Throws</b>: Nothing.
    //!
    //! <b>Complexity</b>: Constant.
    //!
    //! <b>Note</b>: Non-standard extension
    [[ nodiscard ]] auto nth( this auto && self PSI_LIFETIMEBOUND, size_type const n ) noexcept
    {
        BOOST_ASSUME( n <= self.size() );
        return self.begin() + static_cast<difference_type>( n );
    }

    //! <b>Requires</b>: begin() <= p <= end().
    //!
    //! <b>Effects</b>: Returns the index of the element pointed by p
    //!   and this->size() if p == end().
    //!
    //! <b>Throws</b>: Nothing.
    //!
    //! <b>Complexity</b>: Constant.
    //!
    //! <b>Note</b>: Non-standard extension
    [[ nodiscard ]] size_type index_of( const_iterator const p ) noexcept
    {
        verify_iterator( p );
        return static_cast<size_type>( p - begin() );
    }

    //! <b>Requires</b>: this->size() > n.
    //!
    //! <b>Effects</b>: Returns a reference to the nth element
    //!   from the beginning of the container.
    //!
    //! <b>Throws</b>: range_error if n >= this->size()
    //!
    //! <b>Complexity</b>: Constant.
    [[ nodiscard ]] auto & at( this auto && self PSI_LIFETIMEBOUND, size_type const n )
    {
#   if __cpp_lib_span >= 202311L
        return self.span().at( n );
#   else
        if ( n >= self.size() )
            detail::throw_out_of_range( "psi::vm::vector::at" );
        return self[ n ];
#   endif
    }

    //////////////////////////////////////////////
    //
    //                 data access
    //
    //////////////////////////////////////////////

    [[ nodiscard, gnu::pure ]]       pointer data()       noexcept PSI_LIFETIMEBOUND { return storage_t::data(); }
    [[ nodiscard, gnu::pure ]] const_pointer data() const noexcept PSI_LIFETIMEBOUND { return storage_t::data(); }

    //! data() for a thread that may race the one that fills the vector with the
    //! ordered assign(). Null: not filled, and nothing else of the vector, not
    //! even size(), may be read. Not null with std::memory_order_acquire: all of
    //! it can be read. std::memory_order_relaxed only tells whether it is filled.
    [[ nodiscard ]] const_pointer data( std::memory_order const order ) const noexcept PSI_LIFETIMEBOUND
    requires requires( storage_t const & s ) { s.data( order ); }
    {
        return storage_t::data( order );
    }

    [[ nodiscard, gnu::pure ]] auto span( this auto && self PSI_LIFETIMEBOUND ) noexcept { return std::span( self.data(), self.size() ); }

    //////////////////////////////////////////////
    //
    //                modifiers
    //
    //////////////////////////////////////////////

    //! <b>Effects</b>: Inserts an object of type T constructed with
    //!   std::forward<Args>(args)... at the end of the vector.
    //!
    //! <b>Returns</b>: A reference to the created object.
    //!
    //! <b>Throws</b>: If memory allocation throws or the in-place constructor throws or
    //!   T's copy/move constructor throws.
    //!
    //! <b>Complexity</b>: Amortized constant time.

    template <class ...Args>
    static reference construct_at( value_type & placeholder, Args &&...args ) noexcept( std::is_nothrow_constructible_v<value_type, Args...> )
    {
        // For aggregate types with default member initializers on trailing
        // fields, std::construct_at(ptr, args...) fails because direct-init
        // doesn't activate aggregate init rules. Fall back to placement new
        // with braced-init-list which does.
        if constexpr ( !std::is_constructible_v<value_type, Args...> && std::is_aggregate_v<value_type> )
            return *::new ( std::addressof( placeholder ) ) value_type{ std::forward<Args>( args )... };
        else
            return *std::construct_at( &placeholder, std::forward<Args>( args )... );
    }
    template <typename Key, typename...Args> // support for boost::container::flat_tree implementation(s)
    static reference construct_at( value_type & placeholder, boost::container::try_emplace_t &&, Key && key, Args &&...args )
    noexcept( std::is_nothrow_constructible_v<value_type, std::piecewise_construct_t, std::tuple<Key>, std::tuple<Args...>> )
    {
              std::construct_at( &placeholder.first , std::forward<Key>( key ) );
        try { std::construct_at( &placeholder.second, std::forward<Args>( args )... ); }
        catch( ... ) { std::destroy_at( &placeholder.first ); throw; }
        return placeholder;
    }
    static reference construct_at( value_type & placeholder ) noexcept( std::is_nothrow_default_constructible_v<value_type> )
    {
        return *(new (&placeholder) value_type); // default to default init
    }

    template <class ...Args>
    reference emplace_back( Args &&...args )
    {
        auto const current_size{ this->size() };
        value_type * data;
        if constexpr ( arguments_can_be_elements<Args...>() )
        {
            if constexpr ( can_be_passed_in_reg<value_type> )
            {
                detached_element element{ std::forward<Args>( args )... };
                return emplace_back( std::move( element.value ) );
            }
            else
            if ( current_size == this->capacity() ) [[ unlikely ]]
            {
                if ( current_size )
                    return emplace_back_to_full( std::forward<Args>( args )... );
                data = this->storage_grow_to( size_type{ 1 } );
            }
            else
            {
                // (storage_grow_to() would ask for the capacity again)
                this->storage_inc_size();
                data = this->data();
            }
        }
        else
        {
            // Use storage_grow_to (with Growth policy) directly — this is the
            // amortized-O(1) append path that gets geometric headroom.
            data = this->storage_grow_to( checked_sum( current_size, 1 ) );
        }
        auto & placeholder{ data[ current_size ] };
        try {
            return construct_at( placeholder, std::forward<Args>( args )... );
        } catch( ... ) {
            this->storage_shrink_size_to( current_size ); // just adjust size, element was never constructed
            throw;
        }
    }

    //! <b>Effects</b>: Inserts an object of type T constructed with
    //!   std::forward<Args>(args)... in the end of the vector, but only
    //!   if doing so does not require buffer reallocation.
    //!
    //! <b>Returns</b>: true if the element was emplaced, false if it would
    //!   require reallocation (invalidating pointers/iterators).
    //!
    //! <b>Complexity</b>: Amortized constant time.
    //!
    //! <b>Note</b>: Non-standard extension.
    template <typename... Args>
    bool stable_emplace_back( Args &&... args )
    {
        if constexpr ( lengths_can_overflow )
        {
            // A query, so it never throws: past the counter no capacity helps.
            if ( this->size() == std::numeric_limits<size_type>::max() ) [[ unlikely ]]
                return false;
        }
        if ( !stable_reserve( static_cast<size_type>( this->size() + 1 ) ) )
            return false;
        emplace_back( std::forward<Args>( args )... );
        return true;
    }

    //! <b>Requires</b>: position must be a valid iterator of *this.
    //!
    //! <b>Effects</b>: Inserts an object of type T constructed with
    //!   std::forward<Args>(args)... before position
    //!
    //! <b>Throws</b>: If memory allocation throws or the in-place constructor throws or
    //!   T's copy/move constructor/assignment throws.
    //!
    //! <b>Complexity</b>: If position is end(), amortized constant time
    //!   Linear time otherwise.
    template <typename... Args>
    iterator emplace( const_iterator const position, Args &&... args )
    {
        if constexpr ( static_cast<bool>( Growth ) ) // amortized O(1) end-insert only matters with geometric growth
        {
            if ( position == cend() ) [[ unlikely ]]
            {
                emplace_back( std::forward<Args>( args )... );
                return make_iterator( this->size() - 1 );
            }
        }
        if constexpr ( arguments_can_be_elements<Args...>() )
        {
            detached_element element{ std::forward<Args>( args )... };
            return emplace( position, std::move( element.value ) );
        }
        auto const iter{ make_space_for_insert( position, 1 ) };
        // Placement-construct vs assign into the made-room slot, matching the
        // state shift_elements_right left it in:
        //   * is_trivially_moveable        => memmove => RAW byte-duplicate slot
        //     => MUST construct (assign would run the moved-out type's destructor
        //     on the duplicate and free the relocated element's resources — a UAF;
        //     e.g. a std::variant with a std::vector alternative that is
        //     is_trivially_moveable yet whose move-assign is not noexcept, so it is
        //     NOT trivially_destructible_after_move).
        //   * else (element-move)          => moved-from HUSK slot => constructing
        //     over it (skipping its dtor) is safe iff that dtor is elidable, i.e.
        //     trivially_destructible_after_move; otherwise assign.
        //   * the slot is raw storage (not a husk) if nothing was shifted over it,
        //     i.e. when inserting at the end (reachable here without Growth).
        // (the assign branch is only instantiated for types that need it: a
        // trivially moveable element need not be assignable from the args)
        if constexpr ( construct_whole_gap<value_type>() )
            construct_at( *iter, std::forward<Args>( args )... );
        else if ( is_raw_gap_slot( iter ) )
            construct_at( *iter, std::forward<Args>( args )... );
        else
            *iter = value_type( std::forward<Args>( args )... );
        return iter;
    }

    //! <b>Effects</b>: Inserts a copy of x at the end of the vector.
    //!
    //! <b>Throws</b>: If memory allocation throws or
    //!   T's copy/move constructor throws.
    //!
    //! <b>Complexity</b>: Amortized constant time.
    void push_back( param_const_ref x ) noexcept( noexcept_storage() && noexcept_sizing() && std::is_nothrow_copy_constructible_v<value_type> )
    requires( !can_be_passed_in_reg<value_type> )
    {
        emplace_back( x );
    }

    //! Same thing by value, for the types pass_in_reg would hold by value
    //! anyway: for those `pass_in_reg<T>::stored_type` IS `T`, so this costs
    //! nothing (the ABI passes it in registers either way) and it restores
    //! every spelling a class template cannot be initialized from - above all
    //!     v.push_back( { .field = 1, .other = 2 } );
    //! which deduces nothing and, being designated, can only target an
    //! aggregate of the ELEMENT type, never a wrapper around it.
    //! The constraint is checked at CALL time, so an incomplete value_type
    //! (which can never be push_back'ed anyway) is not disturbed by it.
    //! ...and a TEMPLATE, with `V` defaulted rather than deduced from a
    //! braced-init-list (which is a non-deduced context, so the default is what
    //! a braced call gets). A non-template by-value parameter would be part of
    //! the declaration and so instantiated WITH THE CLASS - and MSVC then
    //! rejects an over-aligned value_type outright ("formal parameter with
    //! requested alignment of 256 won't be aligned"), before any requires-clause
    //! can exclude it. Dependent, it is only instantiated once a call selects it.
    template <typename V = value_type>
    void push_back( V x ) noexcept( noexcept_storage() && noexcept_sizing() && std::is_nothrow_copy_constructible_v<value_type> )
    requires( can_be_passed_in_reg<value_type> && can_be_passed_in_reg<V> && std::convertible_to<V const &, value_type> )
    {
        emplace_back( std::move( x ) );
    }

    //! The by-value overload above must not take an argument that is NOT itself
    //! passed in registers: the by-value parameter would be a temporary copy of
    //! it, and an element that merely refers to its source (a string_view
    //! element pushed from a std::string) would be left pointing into that
    //! dead copy. Such arguments bind by reference and convert straight into
    //! the element, so the element refers to the caller's object.
    template <typename V>
    void push_back( V const & x ) noexcept( noexcept_storage() && noexcept_sizing() && std::is_nothrow_copy_constructible_v<value_type> )
    requires( can_be_passed_in_reg<value_type> && !can_be_passed_in_reg<V> && std::convertible_to<V const &, value_type> )
    {
        emplace_back( x );
    }

    //! <b>Effects</b>: Constructs a new element in the end of the vector
    //!   and moves the resources of x to this new element.
    //!
    //! <b>Throws</b>: If memory allocation throws or
    //!   T's copy/move constructor throws.
    //!
    //! <b>Complexity</b>: Amortized constant time.
    void push_back( value_type && x ) noexcept( noexcept_storage() && noexcept_sizing() && std::is_nothrow_move_constructible_v<value_type> )
    requires( !can_be_passed_in_reg<value_type> ) // otherwise better to go through the pass-in-reg overload
    {
        emplace_back( std::move( x ) );
    }

    //! <b>Requires</b>: position must be a valid iterator of *this.
    //!
    //! <b>Effects</b>: Insert a copy of x before position.
    //!
    //! <b>Throws</b>: If memory allocation throws or T's copy/move constructor/assignment throws.
    //!
    //! <b>Complexity</b>: If position is end(), amortized constant time
    //!   Linear time otherwise.
    iterator insert( const_iterator const position, param_const_ref x ) { return emplace( position, x ); }

    //! <b>Requires</b>: position must be a valid iterator of *this.
    //!
    //! <b>Effects</b>: Insert a new element before position with x's resources.
    //!
    //! <b>Throws</b>: If memory allocation throws.
    //!
    //! <b>Complexity</b>: If position is end(), amortized constant time
    //!   Linear time otherwise.
    iterator insert( const_iterator const position, value_type && x ) requires( !std::is_trivially_move_constructible_v<value_type> ) { return emplace( position, std::move( x ) ); }

    //! <b>Requires</b>: position must be a valid iterator of *this.
    //!
    //! <b>Effects</b>: Insert n copies of x before pos.
    //!
    //! <b>Returns</b>: an iterator to the first inserted element or p if n is 0.
    //!
    //! <b>Throws</b>: If memory allocation throws or T's copy/move constructor throws.
    //!
    //! <b>Complexity</b>: Linear to n.
    iterator insert( const_iterator const position, size_type const n, param_const_ref x )
    {
        value_type const value( x ); // x can be an element
        auto const iter{ make_space_for_insert( position, n ) };
        if constexpr ( construct_whole_gap<value_type>() ) // see emplace()
            std::uninitialized_fill_n( iter, n, value );
        else
        {
            // the gap = moved-from (live) husks followed by raw storage past the old end
            auto const live{ live_gap_size( iter, n ) };
            std::fill_n( iter, live, value );
            std::uninitialized_fill_n( iter + live, n - live, value );
        }
        return iter;
    }

    //! <b>Requires</b>: position must be a valid iterator of *this.
    //!
    //! <b>Effects</b>: Insert a copy of the [first, last) range before pos.
    //!
    //! <b>Returns</b>: an iterator to the first inserted element or pos if first == last.
    //!
    //! <b>Throws</b>: If memory allocation throws, T's constructor from a
    //!   dereferenced InpIt throws or T's copy/move constructor/assignment throws.
    //!
    //! <b>Complexity</b>: Linear in the distance from first to last.
    template <std::input_iterator InIt>
    iterator insert( const_iterator const position, InIt const first, InIt const last )
    {
        // Counting a single-pass range would consume it.
        if constexpr ( !std::forward_iterator<InIt> )
        {
            // As an lvalue: insert_range() moves out of a temporary range.
            std::ranges::subrange source{ first, last };
            return insert_range( position, source );
        }
        else
        {
            auto const n{ checked_size( std::distance( first, last ) ) };
            auto const iter{ make_space_for_insert( position, n ) };
            if constexpr ( construct_whole_gap<value_type>() ) // see emplace()
                std::uninitialized_copy_n( first, n, iter );
            else
            {
                // the gap = moved-from (live) husks followed by raw storage past the old end
                auto const live{ live_gap_size( iter, n ) };
                auto const rest{ std::ranges::copy_n( first, static_cast<std::iter_difference_t<InIt>>( live ), iter ) };
                std::uninitialized_copy_n( rest.in, n - live, rest.out );
            }
            return iter;
        }
    }

    //! <b>Requires</b>: position must be a valid iterator of *this.
    //!
    //! <b>Effects</b>: Insert a copy of the [il.begin(), il.end()) range before position.
    //!
    //! <b>Returns</b>: an iterator to the first inserted element or position if first == last.
    //!
    //! <b>Complexity</b>: Linear to the range [il.begin(), il.end()).
    iterator insert( const_iterator const position, std::initializer_list<value_type> const il )
    {
        return insert( position, il.begin(), il.end() );
    }

    template <std::ranges::input_range Rng>
    iterator insert_range( const_iterator const position, Rng && rng )
    {
        if constexpr ( std::ranges::sized_range<Rng> )
        {
            auto const n{ checked_size( std::ranges::size( rng ) ) };
            auto const iter{ make_space_for_insert( position, n ) };
            if constexpr ( std::is_rvalue_reference_v<Rng &&> )
            {
                if constexpr ( construct_whole_gap<value_type>() ) // see emplace()
                    std::ranges::uninitialized_move( std::ranges::begin( rng ), std::ranges::end( rng ), iter, std::unreachable_sentinel );
                else
                {
                    auto const live{ live_gap_size( iter, n ) };
                    auto in { std::ranges::begin( rng ) };
                    auto out{ iter };
                    for ( auto i{ live }; i; --i, ++in, ++out )
                        *out = std::move( *in );
                    std::ranges::uninitialized_move( std::move( in ), std::ranges::end( rng ), out, std::unreachable_sentinel );
                }
            }
            else
            {
                if constexpr ( construct_whole_gap<value_type>() ) // see emplace()
                    std::uninitialized_copy( std::ranges::begin( rng ), std::ranges::end( rng ), iter );
                else
                {
                    auto const live{ live_gap_size( iter, n ) };
                    auto in { std::ranges::begin( rng ) };
                    auto out{ iter };
                    for ( auto i{ live }; i; --i, ++in, ++out )
                        *out = *in;
                    std::uninitialized_copy( std::move( in ), std::ranges::end( rng ), out );
                }
            }
            return iter;
        }
        else
        {
            // Non-sized input ranges: append at end, then rotate into position.
            // This avoids materializing into a temporary vector (a la libc++).
            auto const pos_index{ index_of( position ) };
            auto const old_size { this->size() };
            for ( auto it{ std::ranges::begin( rng ) }; it != std::ranges::end( rng ); ++it )
                emplace_back( *it );
            std::rotate( nth( pos_index ), nth( old_size ), end() );
            return nth( pos_index );
        }
    }

    //! <b>Effects</b>: Appends a range. Exact-fit growth by default (like
    //! insert_range / make_space_for_insert). Pass amortized_growth=true to
    //! apply the container Growth policy (same as emplace_back) when the
    //! final size cannot be reserved up front — e.g. a loop of small appends.
    template <bool amortized_growth = false, std::ranges::range Rng>
    void append_range( Rng && __restrict rng )
    {
        auto const current_size{ this->size() };
        if constexpr ( requires{ std::size( rng ); } )
        {
            auto const additional_size{ checked_size( std::size( rng ) ) };
            auto const input_begin    {                           std::begin( rng )   };
            value_type * target_position;
            if constexpr ( amortized_growth )
                target_position = grow_by_amortized( additional_size, no_init ) + current_size;
            else
                target_position = grow_by          ( additional_size, no_init ) + current_size;
            try
            {
                // No rvalue-vs-lvalue branch on `Rng`: the prior
                // `is_rvalue_reference_v<Rng>` check was dead code (for a
                // forwarding-reference template parameter, `Rng` deduces as
                // the bare (non-reference) type for rvalue args, so the
                // trait is always false), and fixing the trait to `Rng &&`
                // would wrongly move from range adaptors over lvalue data
                // — e.g. a prvalue `std::ranges::subrange{lvalue_it,
                // lvalue_it}` produced by the iterator-range ctor
                // delegation path.  Callers that want move semantics pipe
                // the source through `std::views::as_rvalue` (see
                // flat_common.hpp: storage_append_move_range); `*iter`
                // then yields an rvalue reference and uninitialized_copy_n's
                // placement `T(*iter)` binds to T's move constructor.
                std::uninitialized_copy_n( input_begin, additional_size, target_position );
            }
            catch (...)
            {
                this->storage_shrink_size_to( current_size );
                throw;
            }
        }
        else
        {
            static_assert( !amortized_growth, "amortized_growth requires a sized range" );
            try
            {
                std::copy( std::begin( rng ), std::end( rng ), std::back_inserter( *this ) );
            }
            catch (...)
            {
                shrink_to( current_size ); // destroy successfully push_back'd elements
                throw;
            }
        }
    }
    // Unconditional: a braced-init-list cannot deduce the Rng of the template
    // above, whether or not std::span can be built from an initializer_list.
    void append_range( std::initializer_list<value_type> const rng ) { append_range( std::span{ rng.begin(), rng.end() } ); }

    //! <b>Effects</b>: append_range() with the container's geometric Growth
    //! policy (as emplace_back) instead of exact fit: for a loop of appends
    //! whose final size cannot be reserved up front.
    //! <b>Requires</b>: rng does not alias this vector's elements (growth
    //! happens before the copy, as with append_range()).
    template <std::ranges::sized_range Rng>
    void append_range_amortized( Rng && __restrict rng ) { append_range<true>( std::forward<Rng>( rng ) ); }

    //! <b>Effects</b>: Removes the last element from the container.
    //!
    //! <b>Throws</b>: Nothing.
    //!
    //! <b>Complexity</b>: Constant time.
    void pop_back( ) noexcept
    {
        BOOST_ASSUME( !this->empty() );
        std::destroy_at( &back() );
        this->storage_dec_size();
    }

    //! <b>Effects</b>: Erases the element at position pos.
    //!
    //! <b>Throws</b>: Nothing.
    //!
    //! <b>Complexity</b>: Linear to the elements between pos and the
    //!   last element. Constant if pos is the last element.
    iterator erase( const_iterator const position ) noexcept
    {
        verify_iterator( position );
        auto const pos_index{ index_of( position ) };
        auto const mutable_pos{ nth( pos_index ) };
        std::shift_left( mutable_pos, end(), 1 );
        if constexpr ( trivially_destructible_after_move_assignment<value_type> )
        {
            // The last element is moved-from only if the shift actually moved
            // something over it; erasing the back element leaves it live.
            if ( mutable_pos == end() - 1 )
                std::destroy_at( std::to_address( mutable_pos ) );
            this->storage_dec_size();
        }
        else
            pop_back();
        return nth( pos_index );
    }

    //! <b>Effects</b>: Erases the elements pointed by [first, last).
    //!
    //! <b>Throws</b>: Nothing.
    //!
    //! <b>Complexity</b>: Linear to the distance between first and last
    //!   plus linear to the elements between pos and the last element.
    iterator erase( const_iterator const first, const_iterator const last ) noexcept
    {
        verify_iterator( first );
        verify_iterator( last  );
        BOOST_ASSERT( first <= last );
        auto const first_index  { index_of( first ) };
        auto const mutable_start{ detail::mutable_iter( first ) };
        auto const mutable_end  { detail::mutable_iter( last  ) };
        auto const new_end      { std::move( mutable_end, end(), mutable_start ) };
        auto const new_size     { static_cast<size_type>( new_end - begin() ) };
        if constexpr ( trivially_destructible_after_move_assignment<value_type> )
        {
            // Elements in [new_end, last) were neither moved-from nor
            // move-assigned over (the erased range extends past what the tail
            // could refill) — they are live and must be destroyed.
            if ( mutable_end > new_end )
                std::destroy( new_end, mutable_end );
            this->storage_shrink_size_to( new_size );
        }
        else
            shrink_to( new_size );
        return nth( first_index );
    }
    //! <b>Effects</b>: Erases all the elements of the vector.
    //!
    //! <b>Throws</b>: Nothing.
    //!
    //! <b>Complexity</b>: Linear to the number of elements in the container.
    PSI_COLD
    void clear() noexcept
    {
        std::destroy( begin(), end() );
#   if 0 // default to STL behaviour (keep capacity) - TODO make this configurable?
        this->storage_shrink_to( 0 );
#   else
        this->storage_shrink_size_to( 0 );
#   endif
    }

    ///////////////////////////////////////////////////////////////////////////
    // Extensions
    ///////////////////////////////////////////////////////////////////////////

    //! <b>Effects</b>: If n is less than or equal to this->capacity(), this call has no
    //!   effect. Otherwise, it is a request for allocation of additional memory
    //!   (memory expansion) that will not invalidate iterators.
    //!   If the request is successful, then this->capacity() is greater than or equal to
    //!   n; otherwise, this->capacity() is unchanged. In either case, this->size() is unchanged.
    //!
    //! <b>Returns</b>: true if this->capacity() >= new_cap after the call (either
    //!   already was, or in-place expansion succeeded), false otherwise.
    //!
    //! <b>Note</b>: Non-standard extension.
    bool stable_reserve( size_type const new_cap )
    {
        if ( new_cap <= this->capacity() )
            return true;
        // Try in-place expansion if the storage backend supports it
        // (e.g. heap_vector on MSVC via ::_expand(), vm_vector via page mapping)
        if constexpr ( requires { this->storage_try_expand_capacity( new_cap ); } )
            return this->storage_try_expand_capacity( new_cap );
        else
            return false;
    }

    // Explicit sizing: always exact-fit (no geometric headroom).
    // Append operations (emplace_back) use storage_grow_to() with Growth instead.
    value_type * grow_to( size_type const target_size, no_init_t )
    {
        auto const old_size{ this->size() };
        auto const p{ storage_t::template storage_grow_to<geometric_growth{ 1, 1 }>( target_size ) };
        if ( target_size > old_size ) { poison_no_init( p + old_size, target_size - old_size ); }
        return p;
    }
    value_type * grow_to( size_type const target_size, default_init_t )
    {
        auto const current_size{ this->size() };
        if ( target_size <= current_size ) [[ unlikely ]] { // meh, already/also handled by this->storage_grow_to()
            return data();
        }
        auto const data{ grow_to( target_size, no_init ) };
        if constexpr ( !std::is_trivially_default_constructible_v<value_type> ) {
            try {
                std::uninitialized_default_construct( &data[ current_size ], &data[ target_size ] );
            } catch(...) {
                this->storage_shrink_size_to( current_size );
                throw;
            }
        }
        return data;
    }

    value_type * grow_to( size_type const target_size, value_init_t )
    {
        auto const current_size{ this->size() };
        if ( target_size <= current_size ) [[ unlikely ]] {
            return data();
        }
        if constexpr ( std::is_trivially_constructible_v<value_type> && storage_t::storage_zero_initialized )
        {
            // Only the storage knows which of the new bytes it has held before.
            return storage_t::storage_grow_to_zeroed( target_size );
        }
        else
        {
            auto const data{ grow_to( target_size, no_init ) };
            auto const uninitialized_space_begin{ &data[ current_size ] };
            auto const uninitialized_space_size { target_size - current_size };
            if constexpr ( std::is_trivially_constructible_v<value_type> )
            {
                std::memset( static_cast<void *>( uninitialized_space_begin ), 0, static_cast<std::size_t>( uninitialized_space_size ) * sizeof( value_type ) );
            }
            else
            {
                try {
                    std::uninitialized_value_construct_n( uninitialized_space_begin, uninitialized_space_size );
                } catch(...) {
                    this->storage_shrink_size_to( current_size );
                    throw;
                }
            }
            return data;
        }
    }
    template <typename U>
    value_type * grow_to( size_type const target_size, U && default_value )
    requires std::constructible_from<value_type, U>
    {
        auto const current_size{ this->size() };
        if ( target_size <= current_size ) [[ unlikely ]] {
            return data();
        }
        if constexpr ( std::is_lvalue_reference_v<U> && std::is_copy_constructible_v<value_type> ) // it can be an element
            return grow_to( target_size, value_type( default_value ) );
        auto const data{ grow_to( target_size, no_init ) };
        auto const uninitialized_space_begin{ &data[ current_size ] };
        auto const uninitialized_space_size { target_size - current_size };
        try {
            std::uninitialized_fill_n( uninitialized_space_begin, uninitialized_space_size, std::forward<U>( default_value ) );
        } catch(...) {
            this->storage_shrink_size_to( current_size );
            throw;
        }
        return data;
    }

    value_type * grow_by( size_type const delta, auto const init_policy )
    {
        return grow_to( checked_sum( this->size(), delta ), init_policy );
    }

    // Amortized-O(1) bulk append. Unlike grow_by/grow_to (exact-fit), this sizes
    // capacity with the container's geometric Growth policy — the same headroom
    // emplace_back gets — so callers that append in a loop and cannot pre-reserve
    // (e.g. a variable-length column whose element sizes are only known one cell at
    // a time) extend the backing store O(log n) times instead of once per call.
    // reserve()/grow_by() stay exact so one-shot sizing keeps file-backed data
    // compact; the geometric target is computed here and reserved explicitly,
    // leaving reserve()/expand_capacity() semantics untouched.
    value_type * grow_by_amortized( size_type const delta, auto const init_policy )
    {
        auto const target{ checked_sum( this->size(), delta ) };
        if constexpr ( static_cast<bool>( Growth ) ) {
            if ( target > this->capacity() ) {
                // A target past max_size() is left for reserve() to refuse.
                this->reserve( Growth( target, this->capacity(), max_size() ) );
            }
        }
        return grow_to( target, init_policy ); // capacity already sized -> no per-call extend
    }

    void shrink_to( size_type const target_size ) noexcept
    {
        BOOST_ASSUME( target_size <= this->size() );
        std::destroy( nth( target_size ), end() );
        this->storage_shrink_size_to( target_size ); // std::vector behaviour: never release/shrink capacity
    }
    void shrink_by( size_type const delta ) noexcept { shrink_to( this->size() - delta ); }

private:
    // Whether an argument for a new element can be, or be a part of, an element
    // of this vector: growing and shifting change it, so the new element has to
    // be made before them. An rvalue is the call's own ([res.on.arguments]).
    template <typename ... Args>
    static consteval bool arguments_can_be_elements() noexcept { return ( std::is_lvalue_reference_v<Args> || ... ) && std::is_move_constructible_v<value_type>; }

    // A new element that is not in the vector yet.
    struct detached_element
    {
        template <typename ... Args>
        explicit detached_element( Args && ... args ) { construct_at( value, std::forward<Args>( args )... ); }
        detached_element( detached_element const & ) = delete;
        ~detached_element() { std::destroy_at( &value ); }

        union { value_type value; };
    }; // struct detached_element

    // The growth moves the elements, so what is made from them is made first.
    template <typename ... Args>
    PSI_COLD [[ gnu::noinline ]]
    reference emplace_back_to_full( Args && ... args )
    {
        detached_element element{ std::forward<Args>( args )... };
        return emplace_back( std::move( element.value ) );
    }

    void verify_iterator( [[ maybe_unused ]] const_iterator const iter ) const noexcept
    {
        BOOST_ASSERT( iter >= begin() );
        BOOST_ASSERT( iter <= end  () );
    }

    iterator make_space_for_insert( const_iterator const position, size_type const n )
    {
        verify_iterator( position );
        auto const position_index{ index_of( position ) };
        auto const current_size  { this->size() };
        auto const new_size      { checked_sum( current_size, n ) };
        auto const data          { grow_to( new_size, no_init ) };
        // Storage-independent element shift (parameterized only on T, not Storage)
        detail::shift_elements_right( data, current_size, position_index, n );
        return make_iterator( &data[ position_index ] );
    }

    // What shift_elements_right leaves in the n-slot gap it opens:
    //   * is_trivially_moveable / trivially_destructible_after_move: raw or
    //     byte-duplicate slots => construct all of them (see emplace());
    //   * otherwise: min( n, elements shifted ) moved-from husks (live objects,
    //     assigned to) followed by raw storage past the old end (MUST be
    //     constructed - assigning there is UB for non-trivial types).
    template <typename T>
    static consteval bool construct_whole_gap() noexcept { return is_trivially_moveable<T> || trivially_destructible_after_move_assignment<T>; }

    size_type live_gap_size( const_iterator const gap_begin, size_type const n ) const noexcept
    {
        auto const shifted{ static_cast<std::size_t>( cend() - gap_begin ) - n };
        return static_cast<size_type>( std::min<std::size_t>( n, shifted ) );
    }
    bool is_raw_gap_slot( const_iterator const slot ) const noexcept { return live_gap_size( slot, 1 ) == 0; }

public:
    // --- append growth ---
    // Geometric-growth path for amortized-O(1) operations (emplace_back, etc.).
    // Explicit sizing (grow_to, grow_by, resize) bypasses this and uses exact-fit
    // to avoid wasting file-backed storage capacity.
    value_type * storage_grow_to( size_type const target_size )
    {
        return storage_t::template storage_grow_to<Growth>( target_size );
    }

    // --- default constructor ---
    constexpr vector() noexcept = default;

    // --- construct from pre-configured storage (for stateful allocators) ---
    constexpr explicit vector( storage_t && init ) noexcept( std::is_nothrow_move_constructible_v<storage_t> )
        : storage_t{ std::move( init ) }
    {}

    constexpr ~vector() noexcept
        requires ( vector_destroys_elements<value_type, support_incomplete_types>() )
    {
        if constexpr ( !support_incomplete_types )
            static_assert( complete<value_type>, "vector destructor requires a complete value_type" );
        std::destroy_n( this->data(), this->size() );
    }
    constexpr ~vector() noexcept = default;

    // --- copy constructor ---
    // Two overloads depending on whether the storage manages its own copy:
    //
    // (A) Copy-constructible storage (e.g. vm_storage COW clone): delegate
    //     entirely to storage's copy constructor — no element-level copy.
    constexpr vector( vector const & other ) noexcept( std::is_nothrow_copy_constructible_v<storage_t> )
        requires std::is_copy_constructible_v<storage_t>
        : storage_t{ static_cast<storage_t const &>( other ) }
    {}

    // (B) Non-copyable storage (heap_storage, fixed_storage, sbo_hybrid):
    //     element-level copy semantics live here at the vector level.
    constexpr vector( vector const & other ) requires ( !std::is_copy_constructible_v<storage_t> )
        : storage_t{} // empty: the copy below fills it
    {
        if constexpr ( !support_incomplete_types )
            static_assert( complete<value_type>, "vector copy requires a complete value_type" );
        // Optimization for small trivially-copyable fixed-capacity vectors:
        // memcpy the entire object (size + inline array) with a handful of
        // register-width instructions instead of a dynamic memcpy call.
        if constexpr ( storage_t::fixed_sized_copy )
        {
            std::memcpy( static_cast<void *>( this ), &other, sizeof( *this ) );
        }
        else if constexpr ( requires { storage_t::storage_init_like( other ); } )
        {
            copy_construct_elements( other, storage_t::storage_init_like( other ) );
        }
        else if ( other.size() )
        {
            copy_construct_elements( other, storage_t::storage_init( other.size() ) );
        }
    }

    // --- move constructor ---
    // Delegate to storage's move ctor (heap_storage: steal pointer;
    // fixed_storage: memcpy or element-wise move)
    constexpr vector( vector && other ) noexcept( std::is_nothrow_move_constructible_v<storage_t> )
        : storage_t{ std::move( static_cast<storage_t &>( other ) ) }
    {}

    // --- copy assignment (copy-and-swap) ---
    constexpr vector & operator=( vector const & other )
    {
        if ( this != &other )
        {
            auto tmp{ other }; // copy
            swap( tmp );       // swap
        } // tmp dtor frees old
        return *this;
    }

    // --- move assignment ---
    constexpr vector & operator=( vector && other ) noexcept( std::is_nothrow_move_constructible_v<storage_t> )
    {
        if ( this != &other )
        {
            if constexpr ( !support_incomplete_types )
                static_assert( complete<value_type>, "vector move assignment requires a complete value_type" );
            std::destroy_n( this->data(), this->size() );
            // Move storage from other
            static_cast<storage_t &>( *this ) = std::move( static_cast<storage_t &>( other ) );
        }
        return *this;
    }

    // --- initializer_list assignment ---
    constexpr vector & operator=( std::initializer_list<value_type> const data )
    {
        this->assign( data );
        return *this;
    }

    void swap( vector & other ) noexcept
    {
        if constexpr ( requires( storage_t & s ) { s.swap( s ); } )
            storage_t::swap( static_cast<storage_t &>( other ) );
        else
            std::swap( static_cast<storage_t &>( *this ), static_cast<storage_t &>( other ) );
    }
}; // class vector


//! <b>Effects</b>: Returns the result of std::lexicographical_compare_three_way
//!
//! <b>Complexity</b>: Linear to the number of elements in the container.
//! Both take any pair of ranges with one vector among them, so the element
//! requirement has to be spelled out: without it these are viable for ranges
//! whose elements do not compare at all (a string_view against a
//! vector<SomeStruct>, say), and the mismatch surfaces as an error inside
//! std::equal instead of a failed overload resolution - so a caller cannot
//! detect it with `requires{ a == b; }` either.
template <std::ranges::range L, std::ranges::range R>
requires( ( psi_vm_vector<L> || psi_vm_vector<R> ) && std::three_way_comparable_with<std::ranges::range_reference_t<L>, std::ranges::range_reference_t<R>> )
[[ nodiscard ]] constexpr auto operator<=>( L const & left, R const & right ) noexcept { return std::lexicographical_compare_three_way( left.begin(), left.end(), right.begin(), right.end() ); }
template <std::ranges::range L, std::ranges::range R>
requires( ( psi_vm_vector<L> || psi_vm_vector<R> ) && std::equality_comparable_with<std::ranges::range_reference_t<L>, std::ranges::range_reference_t<R>> )
[[ nodiscard ]] constexpr bool operator== ( L const & left, R const & right ) noexcept { return std::equal                            ( left.begin(), left.end(), right.begin(), right.end() ); }

PSI_WARNING_DISABLE_POP()

//------------------------------------------------------------------------------

// is_trivially_moveable: heap_storage is always trivially moveable (just pointer+sizes);
// fixed_storage delegates to element type.
template <typename Storage, geometric_growth Growth, bool support_incomplete_types>
requires( is_trivially_moveable<Storage> )
bool constexpr is_trivially_moveable<vector<Storage, Growth, support_incomplete_types>>{ true };

//------------------------------------------------------------------------------

// Generic erase_if / erase for any psi_vm_vector (heap_vector, vm_vector,
// small_vector, fc_vector, etc.).
template <psi_vm_vector Vec, typename Pred>
constexpr typename Vec::size_type erase_if( Vec & c, Pred pred )
{
    auto const it{ std::remove_if( c.begin(), c.end(), std::move( pred ) ) };
    auto const n { static_cast<typename Vec::size_type>( c.end() - it ) };
    c.shrink_by( n );
    return n;
}

template <psi_vm_vector Vec, typename U>
constexpr typename Vec::size_type erase( Vec & c, U const & value )
{
    return erase_if( c, [&value]( auto const & elem ) { return elem == value; } );
}

//------------------------------------------------------------------------------
} // namespace psi::vm
//------------------------------------------------------------------------------
