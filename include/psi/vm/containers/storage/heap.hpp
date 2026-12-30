////////////////////////////////////////////////////////////////////////////////
///
/// \file heap.hpp
/// --------------
///
/// Storage backend for heap-allocated vectors. Parameterized by allocator type.
/// When Allocator is void (default), uses default_allocator, with the correct
/// alignment from options.
///
/// The allocator is stored via EBO (private inheritance from allocator_type).
/// Stateless allocators (all-static methods, empty type) add zero overhead.
/// Stateful allocators (holding per-instance state) add their sizeof.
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
#include <psi/vm/allocators/default_allocator.hpp>
#include <psi/vm/containers/complete.hpp>
#include <psi/vm/containers/growth_policy.hpp>
#include <psi/vm/containers/is_trivially_moveable.hpp>
#include <psi/vm/containers/ordered_pointer.hpp>
#include <psi/vm/containers/trivially_destructible_after_move.hpp>

#include <psi/build/attributes.hpp>
#include <psi/build/disable_warnings.hpp>

#include <boost/assert.hpp>

#include <algorithm>
#include <atomic> // std::memory_order
#include <cstddef>
#include <cstdint>
#include <cstring> // memcpy
#include <exception>
#include <limits>
#include <memory>
#include <utility>
//------------------------------------------------------------------------------
namespace psi::vm
{
//------------------------------------------------------------------------------

PSI_WARNING_DISABLE_PUSH()
PSI_WARNING_MSVC_DISABLE( 5030 ) // unrecognized attribute

struct heap_options
{
    std::uint8_t alignment     { 0    }; // 0 -> default
    bool         cache_capacity{ true }; // false if you never want a cached capacity field
    // When the value_type is an incomplete/recursive strong-typedef (the vector's
    // support_incomplete_types mode), the class-scope alignment constant must not
    // probe complete<T>/alignof(T): that probe is an ODR hazard that can flip to
    // `true` on a late instantiation and pull the (still-incomplete) value_type's
    // full layout in — a hard recursion for e.g. a std::variant alternative whose
    // own completion is what triggered the query. Fall back to max_align_t instead.
    bool         defer_alignment{ false };
}; // struct heap_options


////////////////////////////////////////////////////////////////////////////////
// \class heap_storage
//
// The Allocator must provide: allocate, deallocate, grow_to, shrink_to, size
// and optionally try_expand (for in-place expansion) and allocation_command.
// Methods can be static (stateless) or non-static (stateful allocators).
//
// The allocator is stored via EBO (private inheritance). For empty/stateless
// allocators this adds zero bytes. For stateful allocators the instance state
// is carried inline.
////////////////////////////////////////////////////////////////////////////////

namespace detail
{
    // Byte-oriented backing allocator for the default (Allocator=void) heap_storage
    // path.  heap_storage owns a typed T* but allocates through std::byte so
    // the storage class can instantiate while T is still incomplete (recursive
    // strong-typedefs); shell_* below bridge element counts/pointers ↔ bytes.
    // if constexpr — a ternary with alignof(T) is ill-formed for incomplete T even
    // on the discarded branch (both operands are checked at class-template scope).
    template <typename U>
    consteval std::uint8_t heap_default_alignment() noexcept
    {
        if constexpr ( complete<U> )
            return std::uint8_t{ alignof( U ) };
        else
            return std::uint8_t{ alignof( std::max_align_t ) };
    }

    // Resolve the storage alignment with `if constexpr` (NOT a ternary): the
    // heap_default_alignment<U>() branch must not even be *instantiated* when the
    // caller opts out of alignof(U) via options.defer_alignment, because that
    // instantiation evaluates complete<U> — an ODR-hazardous probe that flips to
    // `true` on a late instantiation and drags U's full layout in (a hard
    // recursion for a recursive strong-typedef whose completion is what asked).
    // A ternary operand is always instantiated; `if constexpr` genuinely discards.
    template <typename U, heap_options options>
    consteval std::uint8_t heap_alignment() noexcept
    {
        if constexpr ( options.alignment )
            return options.alignment;
        else if constexpr ( options.defer_alignment )
            return std::uint8_t{ alignof( std::max_align_t ) };
        else
            return heap_default_alignment<U>();
    }

    // Whether a heap_storage counts its block in BYTES through a byte shell
    // allocator (the shell_* members) rather than in elements through the
    // Allocator itself, and which allocator that is: the default one (void)
    // or any byte typed Allocator. Counting bytes is what lets T be
    // incomplete, and what lets one allocator serve every element type.
    template <typename Allocator>
    bool constexpr heap_shell_path{ [] {
        if constexpr ( std::is_void_v<Allocator> )
            return true;
        else
            return std::is_same_v<typename Allocator::value_type, std::byte>;
    }() };
    template <typename Allocator, typename sz_t>
    using heap_shell_t = std::conditional_t<std::is_void_v<Allocator>, default_allocator<std::byte, sz_t>, Allocator>;

    //! The usable size of a block that was allocated with `alignment`. An
    //! allocator whose answer depends on the alignment (MSVC's CRT keeps its
    //! aligned blocks apart) takes it as a template parameter of size().
    template <std::uint8_t alignment, typename Allocator>
    inline auto usable_size( Allocator const & allocator, typename Allocator::const_pointer const address, typename Allocator::size_type const requested ) noexcept
    {
        if constexpr ( requires { allocator.template size<alignment>( address, requested ); } )
            return allocator.template size<alignment>( address, requested );
        else
            return allocator.size( address, requested );
    }

    //! The largest element count that size_type can hold and whose bytes, behind
    //! elements_offset others, byte_count_type can count.
    template <std::unsigned_integral size_type, std::unsigned_integral byte_count_type, typename T, std::size_t elements_offset = 0>
    [[ nodiscard ]] consteval size_type max_element_count() noexcept
    {
        return static_cast<size_type>( std::min<std::uintmax_t>
        (
            std::numeric_limits<size_type>::max(),
            ( std::numeric_limits<byte_count_type>::max() - elements_offset ) / sizeof( T )
        ));
    }

    //! Refuses a count past max (see length_error). The test vanishes where
    //! size_type cannot hold such a count, and only the failure is a call, so a
    //! constant count folds the test away.
    template <auto max, bool reportable>
    [[ nodiscard ]] constexpr auto checked_element_count( decltype( max ) const count ) noexcept( !reportable )
    {
        if constexpr ( max < std::numeric_limits<decltype( max )>::max() )
        {
            if ( count > max ) [[ unlikely ]]
                length_error<reportable>();
        }
        return count;
    }

    //! A block of an allocator, with how much of it can be used (the allocator's
    //! own count, which can exceed the request).
    template <typename Shell>
    struct heap_block
    {
        typename Shell::pointer   address;
        typename Shell::size_type usable;
    };

    //! The allocator calls of the cold paths (growth, relocation, shrinking) of
    //! the storages that own one block, with sizes in the unit that the
    //! allocator counts in: bytes for all but heap_storage with an element
    //! typed Allocator. Nothing in the calls depends on the element
    //! type, so a program holds one copy of each for every (allocator, size
    //! counter, alignment) it uses instead of one for every element type -
    //! the allocator's inlined fast paths (malloc, realloc, free, usable
    //! size) are what made every element type's copy of the growth function
    //! large. They are cold because a caller reaches them only past its
    //! capacity check. They are preserve_most, like their callers, so that a
    //! caller does not save registers around them: only these shared copies
    //! do. grow() and the functions for one element type are the exceptions
    //! (see there).
    //!
    //! `alignment` is what the allocator is asked for: callers pass
    //! small_block_alignment for every smaller alignment, because every block
    //! has it, however small, so those need not each get their own copy.
    //! `report_usable` is whether the usable size is wanted at all (a
    //! container that does not cache its capacity has no use for it).
    template <typename Shell, std::uint8_t alignment, bool report_usable>
    struct heap_block_ops
    {
        using block     = heap_block<Shell>;
        using pointer   = typename Shell::pointer;
        using size_type = typename Shell::size_type;

        // Allocates a fresh block of new_bytes when there is no old_block,
        // otherwise resizes old_block (of old_bytes) by copying it bit by bit,
        // which is only valid for trivially relocatable elements.
        // Forced inline: Clang and GCC then need fewer instructions to grow small vectors.
        [[ nodiscard, gnu::always_inline ]]
        static block grow( Shell & shell, pointer const old_block, size_type const old_bytes, size_type const new_bytes )
        {
            auto const address{ old_block
                ? shell.template grow_to <alignment>( old_block, old_bytes, new_bytes )
                : shell.template allocate<alignment>( new_bytes ) };
            return { address, usable( shell, address, new_bytes ) };
        }

        // CRT's _expand only works on regular malloc allocations.
        static consteval bool in_place_ops_usable() noexcept { return !Shell::in_place_ops_require_default_alignment || ( alignment <= guaranteed_alignment ); }

        // For elements that are moved one by one: expands old_block in place
        // if the allocator can, otherwise allocates a fresh block. A result
        // address that differs from old_block is a block to move the elements
        // into.
        [[ nodiscard, gnu::cold, clang::preserve_most ]]
        static block expand_or_allocate( Shell & shell, pointer const old_block, size_type const new_bytes )
        {
            if constexpr ( has_try_expand<Shell> && in_place_ops_usable() )
            {
                if ( shell.try_expand( old_block, new_bytes ) )
                    return { old_block, usable( shell, old_block, new_bytes ) };
            }
            auto const address{ shell.template allocate<alignment>( new_bytes ) };
            return { address, usable( shell, address, new_bytes ) };
        }

        [[ gnu::cold, clang::preserve_most ]]
        static void release( Shell & shell, pointer const address, size_type const bytes ) noexcept
        {
            shell.template deallocate<alignment>( address, bytes );
        }

        // Moves `count` elements of a T that cannot be moved bitwise out of
        // old_block into new_block, and releases old_block. The elements start
        // elements_offset bytes into either block, and what is in front of them
        // moves with them, bit by bit. If a move throws, new_block is released
        // and old_block stays the owner, with the elements moved until then in
        // their moved-from state. The moves are the only part that depends on
        // the element type.
        // Cold, like its callers: otherwise Clang -O2 and -O3 build larger programs.
        template <typename T, std::size_t elements_offset = 0>
        [[ gnu::cold ]]
        static void relocate( Shell & shell, pointer const old_block, size_type const old_size, pointer const new_block, size_type const new_size, std::size_t const count )
        {
            block_guard<Shell, alignment> guard{ shell, new_block, new_size };
            auto * const elements{ elements_in<T, elements_offset>( old_block ) };
            std::uninitialized_move_n( elements, count, elements_in<T, elements_offset>( new_block ) );
            guard.release(); // move succeeded, take ownership
            if constexpr ( elements_offset != 0 )
                std::memcpy( new_block, old_block, elements_offset );
            if constexpr ( !trivially_destructible_after_move_assignment<T> )
                std::destroy_n( elements, count );
            release( shell, old_block, old_size );
        }

        // Makes room for new_size: the first block when there is no old_block,
        // otherwise old_block enlarged, or replaced by a block that its `count`
        // elements were moved into. See relocate() for elements_offset and for a
        // move that throws.
        // Forced inline: Clang, and GCC with LTO, then need fewer instructions to grow small vectors, and Clang builds smaller programs.
        template <typename T, std::size_t elements_offset = 0>
        [[ nodiscard, gnu::always_inline ]]
        static block grow_elements( Shell & shell, pointer const old_block, size_type const old_size, size_type const new_size, std::size_t const count )
        {
            if constexpr ( is_trivially_moveable<T> )
                return grow( shell, old_block, old_size, new_size );
            else
            {
                if ( !old_block ) [[ unlikely ]]
                    return grow( shell, nullptr, 0, new_size );
                auto const grown{ expand_or_allocate( shell, old_block, new_size ) };
                if ( grown.address != old_block )
                    relocate<T, elements_offset>( shell, old_block, old_size, grown.address, new_size, count );
                return grown;
            }
        }

        // Releases what old_block, of the usable size old_size, has past
        // new_size: in place where the allocator can, otherwise by moving the
        // `count` elements that are left into a block of the new size. It cannot
        // report a failure: old_block is kept if there is no memory, if a move
        // throws, or if the new block is not smaller by more than two blocks of
        // the same requested size can differ.
        // Cold, like its callers: otherwise Clang -O2 and -O3 build larger programs.
        template <typename T, std::size_t elements_offset = 0>
        [[ nodiscard, gnu::cold ]]
        static block shrink_elements( Shell & shell, pointer const old_block, size_type const old_size, size_type const new_size, std::size_t const count ) noexcept
        {
            block const kept{ old_block, old_size };
            if ( new_size == old_size )
                return kept;
            if constexpr ( is_trivially_moveable<T> )
            {
                auto const address{ shell.template shrink_to<alignment>( old_block, old_size, new_size ) };
                return { address, usable( shell, address, new_size ) };
            }
            else
            {
                // try_expand() never moves a block, and to a smaller size it is an
                // in place shrink. Its success can release nothing (mi_expand).
                if constexpr ( in_place_ops_usable() && ( has_try_shrink_in_place<Shell> || has_try_expand<Shell> ) )
                {
                    bool shrunk;
                    if constexpr ( has_try_shrink_in_place<Shell> )
                        shrunk = shell.try_shrink_in_place( old_block, old_size, new_size );
                    else
                        shrunk = shell.try_expand( old_block, new_size );
                    if ( shrunk )
                    {
                        auto const left{ usable_size<alignment>( shell, old_block, new_size ) };
                        if ( left < old_size )
                            return { old_block, left };
                    }
                }
                try
                {
                    auto const smaller{ grow( shell, nullptr, 0, new_size ) };
                    if ( std::size_t{ usable_size<alignment>( shell, smaller.address, new_size ) } + usable_size_difference >= old_size )
                    {
                        release( shell, smaller.address, new_size );
                        return kept;
                    }
                    relocate<T, elements_offset>( shell, old_block, old_size, smaller.address, new_size, count );
                    return smaller;
                }
                catch ( ... ) { return kept; }
            }
        }

    private:
        // See malloc_usable_size_difference. It is 0 for an allocator that does not have the constant.
        static std::size_t constexpr usable_size_difference
        {
            []() consteval -> std::size_t
            {
                if constexpr ( requires { Shell::usable_size_difference; } )
                    return Shell::usable_size_difference;
                else
                    return 0;
            }()
        };

        template <typename T, std::size_t elements_offset>
        static T * elements_in( pointer const address ) noexcept { return reinterpret_cast<T *>( reinterpret_cast<std::byte *>( address ) + elements_offset ); }

        static size_type usable( [[ maybe_unused ]] Shell const & shell, [[ maybe_unused ]] pointer const address, size_type const requested_bytes ) noexcept
        {
            if constexpr ( report_usable )
                return usable_size<alignment>( shell, address, requested_bytes );
            else
                return requested_bytes;
        }
    }; // struct heap_block_ops
} // namespace detail

template <typename T, typename sz_t = std::size_t, typename Allocator = void, heap_options options = {}>
class [[ nodiscard, clang::trivial_abi ]] heap_storage
    : private detail::heap_shell_t<Allocator, sz_t>
{
    static bool constexpr shell_path{ detail::heap_shell_path<Allocator> };
    using shell_t = detail::heap_shell_t<Allocator, sz_t>;

public:
    // Use alignof(T) when T is complete; fall back to max_align_t for incomplete
    // recursive strong-typedefs so heap_storage<> never touches alignof(T) at class scope.
    // With options.defer_alignment (support_incomplete_types), skip the complete<T>
    // probe entirely — even a discarded `if constexpr (complete<T>)` can flip late
    // and recurse into the value_type's still-forming layout (see heap_options).
    static std::uint8_t constexpr alignment{ detail::heap_alignment<T, options>() };

    static bool constexpr storage_zero_initialized{ false };
    static bool constexpr fixed_sized_copy        { false }; // only true for small fixed_storage (MSVC workaround having to define this everywhere)

    using size_type      = sz_t;
    using value_type     = T;
    using pointer        = value_type *;
    using const_pointer  = value_type const *;
    using allocator_type = shell_t;

private:
    using al = shell_t; // trait checks (has_try_expand, guaranteed_in_place_shrink, ...)

    // Whether the allocator's usable size is cached as the capacity (see
    // update_capacity). if constexpr (not ?:): the false branch must not
    // instantiate a missing size_reports_usable_capacity member (mi_heap /
    // scoped / ...).
    static bool constexpr cache_usable{ []{
        if constexpr ( requires { al::size_reports_usable_capacity; } )
            return al::size_reports_usable_capacity;
        else
            return true;
    }() };
    // The cold paths' allocator calls (see heap_block_ops). A block may be
    // allocated with one alignment and released with another, as long as
    // neither exceeds small_block_alignment, because the allocators treat those
    // alike.
    using block_ops = detail::heap_block_ops<shell_t, std::max( alignment, detail::small_block_alignment ), options.cache_capacity && cache_usable>;

    [[nodiscard]] static constexpr std::size_t byte_count( size_type const element_count ) noexcept
    {
        return static_cast<std::size_t>( element_count ) * sizeof( value_type );
    }

    // The container counts ELEMENTS while the byte shell counts BYTES, so the
    // two ceilings are not the same one: a 32-bit size_type paired with a
    // 4-byte value_type runs out of addressable bytes four times sooner than
    // it runs out of representable element counts. Converting a byte count
    // that no longer fits the shell's size_type used to truncate silently and
    // hand back a drastically undersized block - the caller then wrote past
    // its end, i.e. a size overflow degenerating into heap corruption rather
    // than a diagnosable failure.
public:
    //! Largest element count this storage can actually address - `min` of what
    //! the container's `size_type` can count and what the shell allocator's
    //! `size_type` can express in bytes.
    [[ nodiscard ]] static constexpr size_type max_size() noexcept
    {
        return detail::max_element_count<size_type, typename shell_t::size_type, value_type>();
    }

public:
    //! Whether crossing max_size() is a condition this storage reports, as
    //! opposed to a programming error it asserts on.
    //!
    //! This storage allocates, so the only open question is whether an
    //! ordinary element count can reach the ceiling at all. The ceiling is set
    //! by the shell's BYTE counter, so that is the width which decides: below
    //! 64 bits a plain count of ordinary elements reaches it (a 4-byte element
    //! over a 32-bit byte counter runs out of addressable bytes four times
    //! sooner than of representable counts), while at 64 bits no size
    //! computation plausibly gets there. Reported as `length_error`, the way
    //! the standard containers report the same thing.
    //!
    //! Deliberately independent of the overcommit policy: that governs whether
    //! ALLOCATION can fail, and this is a precondition on the REQUEST.
    static bool constexpr length_error_is_reportable{ sizeof( typename shell_t::size_type ) < sizeof( std::uint64_t ) };

private:
    [[nodiscard]] static constexpr typename shell_t::size_type shell_byte_count( size_type const element_count )
        noexcept( !length_error_is_reportable )
    {
        return static_cast<typename shell_t::size_type>( byte_count( detail::checked_element_count<max_size(), length_error_is_reportable>( element_count ) ) );
    }
    //! An element count in the unit that the allocator counts in.
    [[nodiscard]] static constexpr typename shell_t::size_type shell_size( size_type const element_count )
        noexcept( !length_error_is_reportable )
    {
        if constexpr ( shell_path )
            return shell_byte_count( element_count );
        else
            return static_cast<typename shell_t::size_type>( detail::checked_element_count<max_size(), length_error_is_reportable>( element_count ) );
    }

    constexpr shell_t       & shell()       noexcept { return static_cast<shell_t       &>( *this ); }
    constexpr shell_t const & shell() const noexcept { return static_cast<shell_t const &>( *this ); }

    // Custom Allocator path: delegate to user allocator (element-count semantics).
    constexpr allocator_type       & alloc()       noexcept requires ( !shell_path ) { return static_cast<allocator_type       &>( *this ); }
    constexpr allocator_type const & alloc() const noexcept requires ( !shell_path ) { return static_cast<allocator_type const &>( *this ); }

    // Void-Allocator path: shell_* forward typed element ops to the byte shell (see above).
    [[ nodiscard ]] pointer shell_allocate( size_type const element_count ) { return reinterpret_cast<pointer>( shell().template allocate<alignment>( shell_byte_count( element_count ) ) ); }
    void shell_deallocate( pointer const ptr, size_type const element_capacity ) noexcept { shell().template deallocate<alignment>( reinterpret_cast<typename shell_t::pointer>( ptr ), shell_byte_count( element_capacity ) ); }
    // The block as the allocator's own pointer type.
    [[ nodiscard ]] typename shell_t::pointer shell_address() const noexcept { return reinterpret_cast<typename shell_t::pointer>( p_array_ ); }
    //! How many elements the allocator says the block can hold.
    [[ nodiscard ]] size_type usable_capacity( size_type const requested ) const noexcept
    {
        if constexpr ( shell_path )
            return static_cast<size_type>( detail::usable_size<alignment>( shell(), reinterpret_cast<typename shell_t::const_pointer>( p_array_ ), static_cast<typename shell_t::size_type>( byte_count( requested ) ) ) / sizeof( value_type ) );
        else
            return static_cast<size_type>( detail::usable_size<alignment>( alloc(), p_array_, requested ) );
    }
    // A query, so it never throws: a length past max_size() is an expansion
    // this storage cannot get, answered with `false` before the byte conversion
    // would refuse it by throwing. A caller that must have the length then
    // reaches that refusal on its allocating fallback.
    bool shell_try_expand( pointer const ptr, size_type const target_capacity ) noexcept
    {
        if constexpr ( max_size() < std::numeric_limits<size_type>::max() )
        {
            if ( target_capacity > max_size() ) [[ unlikely ]]
                return false;
        }
        return shell().try_expand( reinterpret_cast<typename shell_t::pointer>( ptr ), shell_byte_count( target_capacity ) );
    }

public:
    constexpr heap_storage() noexcept : shell_t{}, p_array_{ nullptr }, size_{ 0 }, capacity_{} {}

    // Construct with an explicit allocator (for stateful allocators).
    constexpr explicit heap_storage( allocator_type alloc_init ) noexcept requires ( !std::is_void_v<Allocator> )
        : shell_t{ std::move( alloc_init ) }, p_array_{ nullptr }, size_{ 0 }, capacity_{} {}

    constexpr ~heap_storage() noexcept
    {
        if ( p_array_ )
            storage_free();
    }

    // Storages manage raw memory -- element-level copy belongs to vector<Storage>.
    heap_storage( heap_storage const & ) = delete;
    heap_storage & operator=( heap_storage const & ) = delete;

    constexpr heap_storage( heap_storage && other ) noexcept
        : shell_t{ static_cast<shell_t &&>( other ) }
    { p_array_ = take_block( other ); }

    constexpr heap_storage & operator=( heap_storage && other ) noexcept
    {
        if ( p_array_ )
            storage_free();
        shell() = std::move( other.shell() );
        p_array_ = take_block( other );
        return *this;
    }

    [[ nodiscard, gnu::pure ]] size_type size    () const noexcept { return size_; }
    [[ nodiscard, gnu::pure ]] size_type capacity() const noexcept
    {
        if constexpr ( options.cache_capacity )
        {
            BOOST_ASSUME( capacity_ >= size_ );
            return capacity_;
        }
        else
        {
            // The block's, not the elements': a block without elements (after
            // reserve() or clear()) has its capacity too.
            return p_array_ ? usable_capacity( size_ ) : size_type{};
        }
    }

    [[ nodiscard, gnu::pure ]] bool empty() const noexcept { return !size_; }

    [[ nodiscard, gnu::pure, gnu::assume_aligned( alignment ) ]] value_type       * data()       noexcept { return std::assume_aligned<alignment>( p_array_ ); }
    [[ nodiscard, gnu::pure, gnu::assume_aligned( alignment ) ]] value_type const * data() const noexcept { return std::assume_aligned<alignment>( p_array_ ); }
    [[ nodiscard                                              ]] value_type const * data( std::memory_order const order ) const noexcept { return detail::ordered_load( p_array_, order ); }

    void reserve( size_type const new_capacity )
    {
        auto const current_cap{ capacity() };
        if ( new_capacity > current_cap ) {
            do_grow( new_capacity, current_cap );
        }
    }
    void reserve( narrowing_size<size_type> auto ) = delete; // see narrowing_size

    constexpr allocator_type get_allocator() const noexcept { return shell(); }

    auto release() noexcept { auto d{ p_array_ }; mark_freed(); return d; }

    void swap( heap_storage & other ) noexcept
    {
        using std::swap;
        swap( static_cast<shell_t &>( *this ), static_cast<shell_t &>( other ) );
        swap( p_array_ , other.p_array_  );
        swap( size_    , other.size_     );
        swap( capacity_, other.capacity_ );
    }

    // Raw element-count allocate/deallocate for external owners (backing stores, etc.).
    // The shell path counts bytes; an element typed Allocator counts elements.
    // Static, so they cannot know an instance's allocator state: they exist
    // only for a stateless (empty) allocator, which every instance shares.
    [[nodiscard]] static pointer allocate_external( size_type const element_count ) requires std::is_empty_v<shell_t>
    {
        if constexpr ( shell_path )
            // shell_byte_count (not a raw narrowing cast): same size-ceiling
            // guard as every other allocating path.
            return reinterpret_cast<pointer>( shell_t{}.template allocate<alignment>( shell_byte_count( element_count ) ) );
        else
            return shell_t{}.template allocate<alignment>( element_count );
    }

    static void deallocate_external( pointer const ptr, size_type const element_count ) noexcept requires std::is_empty_v<shell_t>
    {
        if constexpr ( shell_path )
            shell_t{}.template deallocate<alignment>(
                reinterpret_cast<typename shell_t::pointer>( ptr ),
                static_cast<typename shell_t::size_type>( byte_count( element_count ) ) );
        else
            shell_t{}.template deallocate<alignment>( ptr, element_count );
    }

    // --- storage_* interface for vector<> ---
    PSI_COLD [[ using gnu: assume_aligned( alignment ) ]]
    constexpr value_type * storage_init( size_type const initial_size )
    {
        if ( initial_size )
        {
            if constexpr ( shell_path )
                p_array_ = shell_allocate( initial_size );
            else
                p_array_ = alloc().template allocate<alignment>( initial_size );
            size_    = initial_size;
            update_capacity( initial_size );
        }
        else
        {
            mark_freed();
        }
        return data();
    }
    template <geometric_growth G = {1, 1}>
    // no returns_nonnull: grow_to( 0 ) on an empty container never allocates
    // and legitimately returns data() == nullptr (UBSan-verified reachable).
    [[ using gnu: assume_aligned( alignment ) ]]
    constexpr value_type * storage_grow_to( size_type const target_size )
    {
        auto const current_capacity{ capacity() };
        BOOST_ASSUME( current_capacity >= size_ );
        BOOST_ASSUME( target_size      >= size_ );
        if ( target_size > current_capacity ) [[ unlikely ]] {
            // A target past max_size() goes through unchanged and is refused by
            // the byte-count conversion, like on every other allocating path.
            do_grow( G ? G( target_size, current_capacity, max_size() ) : target_size, current_capacity );
        }
        size_ = target_size;
        return data();
    }

    // no returns_nonnull: shrink_to( 0 ) frees (mark_freed) and returns
    // data() == nullptr.
    [[ using gnu: assume_aligned( alignment ) ]] PSI_COLD
    constexpr value_type * storage_shrink_to( size_type const target_size ) noexcept
    {
        BOOST_ASSUME( target_size <= size_ );
        // Nothing was ever allocated (the storage_init( 0 ) / mark_freed state): there
        // is no block to shrink or free, and the allocators' in-place shrink does not
        // accept a null pointer (MSVC's _expand invokes the invalid-parameter handler
        // on one, i.e. it does not merely fail). shrink_to_fit() on a default-
        // constructed container reaches exactly this state.
        if ( !p_array_ ) [[ unlikely ]]
        {
            BOOST_ASSUME( !size_       );
            BOOST_ASSUME( !target_size );
            return data();
        }
        // Not left to the allocators: a resize to zero bytes frees the block in
        // some of them (realloc), keeps one in others and is undefined in
        // jemalloc.
        if ( !target_size )
        {
            storage_free();
            return data();
        }
        // Gate in-place shrink on alignment: CRT's _expand only works on regular malloc allocations.
        constexpr bool effective_guaranteed_in_place_shrink{
            al::guaranteed_in_place_shrink &&
            ( !al::in_place_ops_require_default_alignment || alignment <= detail::guaranteed_alignment )
        };
        if constexpr ( effective_guaranteed_in_place_shrink )
        {
            // Allocator guarantees shrink stays in-place (dlmalloc, MSVC _expand):
            // skip realloc, just update metadata. The allocator may release
            // trailing pages but the pointer is stable.
            if constexpr ( has_try_shrink_in_place<al> )
                BOOST_VERIFY( shell().try_shrink_in_place( shell_address(), shell_size( known_capacity() ), shell_size( target_size ) ) );
        }
        else
        {
            // (the real capacity: with the size alone a tight block could not
            // be told from one with room)
            auto const block{ block_ops::template shrink_elements<T>( shell(), shell_address(), shell_size( capacity() ), shell_size( target_size ), target_size ) };
            storage_shrink_size_to( target_size );
            adopt( block, target_size );
            return data();
        }
        BOOST_ASSUME( p_array_ );
        BOOST_ASSUME( is_aligned( p_array_, alignment ) );
        storage_shrink_size_to( target_size );
        update_capacity       ( target_size );
        return data();
    }
    constexpr void storage_shrink_size_to( size_type const target_size ) noexcept
    {
        BOOST_ASSUME( size_ >= target_size );
        size_ = target_size;
    }
    void storage_dec_size() noexcept { BOOST_ASSUME( size_ >= 1 ); --size_; }
    void storage_inc_size() noexcept { BOOST_ASSUME( size_ < capacity() ); ++size_; }

#ifdef _MSC_VER
    bool storage_try_expand_capacity( size_type const target_capacity ) noexcept
    requires( options.cache_capacity && ( !shell_path || has_try_expand<al> ) && ( !al::in_place_ops_require_default_alignment || alignment <= detail::guaranteed_alignment ) )
    {
        if constexpr ( shell_path )
        {
            if ( shell_try_expand( p_array_, target_capacity ) )
            {
                update_capacity( target_capacity );
                return true;
            }
            return false;
        }
        else
        {
            namespace af = allocation_flags;
            auto recv_size{ target_capacity };
            auto reuse    { p_array_ };
            auto const result{ alloc().allocation_command(
                af::expand_fwd | af::nothrow_allocation,
                target_capacity, recv_size, reuse
            ) };
            if ( result )
            {
                update_capacity( recv_size );
                return true;
            }
            return false;
        }
    }
#endif

    //! See vector::assign( vector &&, std::memory_order ).
    void storage_assign( heap_storage && source, std::memory_order const order ) noexcept
    {
        shell() = std::move( source.shell() );
        detail::ordered_store( p_array_, take_block( source ), order );
    }

    void storage_free() noexcept
    {
        if constexpr ( shell_path )
            shell_deallocate( data(), options.cache_capacity ? capacity() : size_type{} );
        else
            alloc().template deallocate<alignment>( data(), options.cache_capacity ? capacity() : 0 );
        mark_freed();
    }

private:
    // Takes source's size and capacity, leaves source without a block and returns
    // the block, for the caller to put in p_array_: last, so that an ordered
    // store of it makes the rest visible. The allocator is the caller's to take,
    // before this.
    [[ nodiscard ]]
    constexpr pointer take_block( heap_storage & source ) noexcept
    {
        size_     = source.size_;
        capacity_ = source.capacity_;
        auto const block{ source.p_array_ };
        source.mark_freed();
        return block;
    }

    // Makes a block of the allocator this storage's memory: sets the pointer and,
    // when the capacity is cached, the capacity: the request or, when the
    // allocator reports a larger usable size, that.
    void adopt( typename block_ops::block const block, [[ maybe_unused ]] size_type const requested_capacity ) noexcept
    {
        p_array_ = reinterpret_cast<pointer>( block.address );
        if constexpr ( options.cache_capacity )
        {
            // See update_capacity for why the request is a floor.
            capacity_ = std::max<size_type>( requested_capacity, static_cast<size_type>( block.usable / ( shell_path ? sizeof( value_type ) : 1 ) ) );
            BOOST_ASSERT( cache_usable || usable_capacity( requested_capacity ) >= requested_capacity );
        }
    }

    // block_ops holds everything the element type does not influence (one copy per
    // allocator and alignment). What this function adds is the unit conversion
    // and the moves of elements that cannot be moved bitwise.
    [[ gnu::cold, clang::preserve_most ]]
    void do_grow( size_type const new_capacity, size_type const current_capacity )
    {
        BOOST_ASSUME( p_array_ || !size_ );
        BOOST_ASSUME( !p_array_ || ( current_capacity == capacity() ) );
        adopt( block_ops::template grow_elements<T>( shell(), shell_address(), shell_size( current_capacity ), shell_size( new_capacity ), size_ ), new_capacity );
    }

    void update_capacity( [[ maybe_unused ]] size_type const requested_capacity ) noexcept
    {
        BOOST_ASSUME( p_array_ || !requested_capacity );
        if constexpr ( options.cache_capacity ) {
            // Cache the allocator's real usable size when that query is cheap and
            // reports slack (mimalloc, non-MSVC CRT, …). MSVC's CRT _msize is
            // both slow and reports the requested size — for that allocator only,
            // assert usable≥requested then store the request (same as the historic
            // MSVC branch, but gated on the allocator trait rather than _MSC_VER).
            if constexpr ( cache_usable ) {
                // What was just allocated is a floor for the readback, and it
                // is applied rather than assumed: the allocators report the
                // usable size in their own size_type, so a block whose slack
                // carries it past that type's range (a request at max_size()
                // over a narrow counter) reads back WRAPPED, i.e. smaller than
                // the request. Caching that would break capacity() >= size().
                capacity_ = std::max<size_type>( requested_capacity, usable_capacity( requested_capacity ) );
            } else {
                BOOST_ASSERT( !requested_capacity || ( usable_capacity( requested_capacity ) >= requested_capacity ) );
                capacity_ = requested_capacity;
            }
        }
    }

    // The block's current capacity as far as it is known without asking the
    // allocator: the cached one, else the live length (a lower bound). This
    // is what the allocator calls take as the block's current size.
    size_type known_capacity() const noexcept { return options.cache_capacity ? capacity() : size_; }

    // Zero only the data members, preserving the allocator subobject (EBO).
    void mark_freed() noexcept
    {
        p_array_ = nullptr;
        size_    = {};
        if constexpr ( options.cache_capacity )
            capacity_ = {};
    }

    struct not_cached {};

    T * __restrict p_array_;
    size_type      size_;
#ifdef _MSC_VER
    [[ msvc::no_unique_address ]]
#else
    [[ no_unique_address ]]
#endif
    std::conditional_t<options.cache_capacity, sz_t, not_cached> capacity_;
}; // class heap_storage

// heap_storage is trivially moveable when the EBO shell allocator is.
template <typename T, typename sz_t, typename Allocator, heap_options options>
bool constexpr is_trivially_moveable<heap_storage<T, sz_t, Allocator, options>>{ is_trivially_moveable<detail::heap_shell_t<Allocator, sz_t>> };

PSI_WARNING_DISABLE_POP()

//------------------------------------------------------------------------------
} // namespace psi::vm
//------------------------------------------------------------------------------
