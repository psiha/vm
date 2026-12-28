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
#include <psi/vm/containers/trivially_destructible_after_move.hpp>

#include <psi/build/attributes.hpp>
#include <psi/build/disable_warnings.hpp>

#include <boost/assert.hpp>

#include <algorithm>
#include <cstddef>
#include <cstdint>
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
    // MSVC CRT's size() (_msize) is slow and does not report usable slack — see
    // crt_allocator::size_reports_usable_capacity. Mimalloc (default shell when
    // PSI_VM_HAS_MIMALLOC) caches usable capacity like other platforms.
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

    //! A block just obtained from a byte counting allocator, with how many
    //! bytes of it can be used (the allocator's own count, which can exceed
    //! the request).
    template <typename Shell>
    struct heap_block
    {
        typename Shell::pointer   address;
        typename Shell::size_type usable_bytes;
    };

    //! The allocator calls of heap_storage's cold paths (growth and
    //! relocation), counted in BYTES. Nothing in them depends on the element
    //! type, so a program holds one copy of each for every (allocator, size
    //! counter, alignment) it uses instead of one for every element type -
    //! the allocator's inlined fast paths (malloc, realloc, free, usable
    //! size) are what made every element type's copy of the growth function
    //! large. They are cold because a caller reaches them only past its
    //! capacity check. They are preserve_most, like their callers, so that a
    //! caller does not save registers around them: only these shared copies
    //! do. grow() is the exception (see there).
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

        // For elements that are moved one by one: expands old_block in place
        // if the allocator can, otherwise allocates a fresh block. A result
        // address that differs from old_block is a block to move the elements
        // into.
        [[ nodiscard, gnu::cold, clang::preserve_most ]]
        static block expand_or_allocate( Shell & shell, pointer const old_block, size_type const new_bytes )
        {
            // CRT's _expand only works on regular malloc allocations.
            if constexpr ( has_try_expand<Shell> && ( !Shell::in_place_ops_require_default_alignment || alignment <= detail::guaranteed_alignment ) )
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

    private:
        [[ gnu::always_inline ]]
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
        auto constexpr shell_max{ static_cast<std::uintmax_t>( std::numeric_limits<typename shell_t::size_type>::max() ) };
        auto constexpr count_max{ static_cast<std::uintmax_t>( std::numeric_limits<                  size_type>::max() ) };
        auto constexpr by_bytes { shell_max / sizeof( value_type ) };
        return static_cast<size_type>( ( by_bytes < count_max ) ? by_bytes : count_max );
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
        // The test itself vanishes whenever the ceiling provably cannot be
        // reached (the usual `size_type == std::size_t` case), which is why
        // guarding here costs nothing on the common instantiations - the
        // original reason it was left out. It also stays in this inlinable
        // function while only the failure path is outlined+cold, so a
        // compile-time-constant `element_count` still folds the branch away.
        if constexpr ( max_size() < std::numeric_limits<size_type>::max() )
        {
            if ( element_count > max_size() ) [[ unlikely ]]
                detail::length_error<length_error_is_reportable>();
        }
        return static_cast<typename shell_t::size_type>( byte_count( element_count ) );
    }

    constexpr shell_t       & shell()       noexcept { return static_cast<shell_t       &>( *this ); }
    constexpr shell_t const & shell() const noexcept { return static_cast<shell_t const &>( *this ); }

    // Custom Allocator path: delegate to user allocator (element-count semantics).
    constexpr allocator_type       & alloc()       noexcept requires ( !shell_path ) { return static_cast<allocator_type       &>( *this ); }
    constexpr allocator_type const & alloc() const noexcept requires ( !shell_path ) { return static_cast<allocator_type const &>( *this ); }

    // Void-Allocator path: shell_* forward typed element ops to the byte shell (see above).
    [[ nodiscard ]] pointer shell_allocate( size_type const element_count ) { return reinterpret_cast<pointer>( shell().template allocate<alignment>( shell_byte_count( element_count ) ) ); }
    void shell_deallocate( pointer const ptr, size_type const element_capacity ) noexcept { shell().template deallocate<alignment>( reinterpret_cast<typename shell_t::pointer>( ptr ), shell_byte_count( element_capacity ) ); }
    [[ nodiscard ]] pointer shell_grow_to( pointer const ptr, size_type const current_capacity, size_type const target_capacity ) { return reinterpret_cast<pointer>( shell().template grow_to<alignment>( reinterpret_cast<typename shell_t::pointer>( ptr ), shell_byte_count( current_capacity ), shell_byte_count( target_capacity ) ) ); }
    [[ nodiscard ]] pointer shell_shrink_to( pointer const ptr, size_type const current_size, size_type const target_size ) noexcept { return reinterpret_cast<pointer>( shell().template shrink_to<alignment>( reinterpret_cast<typename shell_t::pointer>( ptr ), shell_byte_count( current_size ), shell_byte_count( target_size ) ) ); }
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
        , p_array_ { other.p_array_  }
        , size_    { other.size_     }
        , capacity_{ other.capacity_ }
    { other.mark_freed(); }

    constexpr heap_storage & operator=( heap_storage && other ) noexcept
    {
        if ( p_array_ )
            storage_free();
        static_cast<shell_t &>( *this ) = static_cast<shell_t &&>( other );
        p_array_  = other.p_array_;
        size_     = other.size_;
        if constexpr ( options.cache_capacity )
            capacity_ = other.capacity_;
        other.mark_freed();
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
            return empty() ? size_type{} : usable_capacity( size_ );
        }
    }

    [[ nodiscard, gnu::pure ]] bool empty() const noexcept { return !size_; }

    [[ nodiscard, gnu::pure, gnu::assume_aligned( alignment ) ]] value_type       * data()       noexcept { return std::assume_aligned<alignment>( p_array_ ); }
    [[ nodiscard, gnu::pure, gnu::assume_aligned( alignment ) ]] value_type const * data() const noexcept { return std::assume_aligned<alignment>( p_array_ ); }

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
            {
                if constexpr ( shell_path )
                    BOOST_VERIFY( shell().try_shrink_in_place( reinterpret_cast<typename shell_t::pointer>( p_array_ ), shell_byte_count( known_capacity() ), shell_byte_count( target_size ) ) );
                else
                    BOOST_VERIFY( alloc().try_shrink_in_place( p_array_, known_capacity(), target_size ) );
            }
        }
        else
        if constexpr ( is_trivially_moveable<T> )
        {
            // May move the block (realloc): a bitwise relocation is fine here.
            if constexpr ( shell_path )
                p_array_ = shell_shrink_to( p_array_, known_capacity(), target_size );
            else
                p_array_ = alloc().template shrink_to<alignment>( p_array_, known_capacity(), target_size );
        }
        else
        {
            // A realloc may move the block on a shrink too (mimalloc does when
            // more than half of it would be left unused), and moves it bitwise,
            // which a T that is not trivially moveable does not survive. So,
            // as growth does: in place where the allocator can release the
            // tail there, else the elements are moved into a block of the
            // target size.
            auto const old_capacity{ capacity() };
            if ( shrink_block_in_place( target_size ) )
            {
                storage_shrink_size_to( target_size );
                update_capacity       ( target_size );
                if ( capacity() < old_capacity ) // (an in-place "success" may release nothing - mi_expand)
                    return data();
            }
            // Non-binding (this cannot report a failure): if the allocation or
            // a move throws, the block is kept as it is.
            try { relocate_to( target_size, capacity(), target_size ); }
            catch ( ... ) { storage_shrink_size_to( target_size ); return data(); }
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

    void storage_free() noexcept
    {
        if constexpr ( shell_path )
            shell_deallocate( data(), options.cache_capacity ? capacity() : size_type{} );
        else
            alloc().template deallocate<alignment>( data(), options.cache_capacity ? capacity() : 0 );
        mark_freed();
    }

private:
    // Makes a block the allocator just provided (counted in bytes) this
    // storage's memory: sets the pointer and, when the capacity is cached, the
    // capacity: the request or, when the allocator reports a larger usable
    // size, that. This is the one typed step of a growth.
    void adopt( typename block_ops::block const block, [[ maybe_unused ]] size_type const requested_capacity ) noexcept
    {
        p_array_ = reinterpret_cast<pointer>( block.address );
        if constexpr ( options.cache_capacity )
        {
            // See update_capacity for why the request is a floor.
            capacity_ = std::max<size_type>( requested_capacity, static_cast<size_type>( block.usable_bytes / sizeof( value_type ) ) );
            BOOST_ASSERT( cache_usable || usable_capacity( requested_capacity ) >= requested_capacity );
        }
    }

    // block_ops holds everything the element type does not influence (one
    // copy per allocator and alignment). What this function holds is the unit
    // conversion and, for elements that cannot be moved bitwise, relocate_into.
    [[ gnu::cold, clang::preserve_most ]]
    void do_grow( size_type const new_capacity, size_type const cached_current_capacity )
    {
        if constexpr ( shell_path )
        {
            BOOST_ASSUME( p_array_ || !size_ );
            BOOST_ASSUME( !p_array_ || ( cached_current_capacity == capacity() ) );
            if constexpr ( is_trivially_moveable<T> )
            {
                // Safe to use realloc (bitwise relocation); with no block yet that is the initial allocation.
                adopt(
                    block_ops::grow(
                        shell(),
                        reinterpret_cast<typename shell_t::pointer>( p_array_ ),
                        p_array_ ? shell_byte_count( cached_current_capacity ) : typename shell_t::size_type{},
                        shell_byte_count( new_capacity )
                    ),
                    new_capacity
                );
            }
            else
            {
                if ( !p_array_ ) [[ unlikely ]] // initial allocation: no elements to relocate
                {
                    adopt( block_ops::grow( shell(), nullptr, 0, shell_byte_count( new_capacity ) ), new_capacity );
                    return;
                }
                auto const old_block{ reinterpret_cast<typename shell_t::pointer>( p_array_ ) };
                auto const block    { block_ops::expand_or_allocate( shell(), old_block, shell_byte_count( new_capacity ) ) };
                if ( block.address == old_block ) // expanded in place
                    adopt( block, new_capacity );
                else
                    relocate_into( block, new_capacity, cached_current_capacity, size_ );
            }
        }
        else
        {
            // Initial allocation (empty vector) -- no existing elements to relocate.
            if ( !p_array_ ) [[ unlikely ]]
            {
                BOOST_ASSUME( !size_ );
                p_array_ = alloc().template allocate<alignment>( new_capacity );
                update_capacity( new_capacity );
                return;
            }

            BOOST_ASSUME( cached_current_capacity == capacity() );
            // Gate try_expand on alignment: CRT's _expand only works on regular malloc allocations.
            constexpr bool can_try_expand{
                has_try_expand<al> &&
                ( !al::in_place_ops_require_default_alignment || alignment <= detail::guaranteed_alignment )
            };
            if constexpr ( is_trivially_moveable<T> )
            {
                // Safe to use realloc (bitwise relocation)
                p_array_ = alloc().template grow_to<alignment>( p_array_, cached_current_capacity, new_capacity );
            }
            else
            {
                if constexpr ( can_try_expand )
                {
                    if ( !alloc().try_expand( p_array_, new_capacity ) )
                        relocate_to( new_capacity, cached_current_capacity );
                }
                else
                {
                    relocate_to( new_capacity, cached_current_capacity );
                }
            }
            update_capacity( new_capacity );
        }
    }

    // Relocate all elements to a fresh allocation of new_cap.
    // Only called for non-trivially-moveable T (realloc is unsafe for them).
    // Exception-safe: uninitialized_move_n destroys partially-constructed
    // destination elements on exception; unique_ptr frees the new allocation.
    void relocate_to( size_type const new_cap, size_type const old_cap ) { relocate_to( new_cap, old_cap, size_ ); }
    // ...moving the first `count` elements (the rest, if any, already
    // destroyed by the caller - a shrink).
    void relocate_to( size_type const new_cap, [[ maybe_unused ]] size_type const old_cap, size_type const count )
    {
        if constexpr ( shell_path )
            relocate_into( block_ops::grow( shell(), nullptr, 0, shell_byte_count( new_cap ) ), new_cap, old_cap, count );
        else
        {
            auto * const new_ptr{ alloc().template allocate<alignment>( new_cap ) };
            auto const free_new{ [ this, new_cap ]( value_type * p ) noexcept {
                alloc().template deallocate<alignment>( p, new_cap );
            } };
            std::unique_ptr<value_type, decltype( free_new )> guard{ new_ptr, free_new };
            std::uninitialized_move_n( p_array_, count, guard.get() );
            auto * const relocated{ guard.release() }; // move succeeded, take ownership
            if constexpr ( !trivially_destructible_after_move_assignment<T> )
                std::destroy_n( p_array_, count );
            alloc().template deallocate<alignment>( p_array_, options.cache_capacity ? old_cap : size_type{} );
            p_array_ = relocated;
        }
    }
    // The same relocation through the byte allocator calls, into a block the
    // caller obtained; that block is released if a move throws. The moves are
    // the only part that depends on the element type, so they are all that a
    // growth, which this is inlined into, holds of its own per element type.
    [[ gnu::always_inline ]]
    void relocate_into( typename block_ops::block const block, size_type const new_cap, size_type const old_cap, size_type const count ) requires shell_path
    {
        using byte_pointer = typename shell_t::pointer;
        auto const new_bytes{ shell_byte_count( new_cap ) };
        auto const free_new{ [ this, new_bytes ]( value_type * const p ) noexcept {
            block_ops::release( shell(), reinterpret_cast<byte_pointer>( p ), new_bytes );
        } };
        std::unique_ptr<value_type, decltype( free_new )> guard{ reinterpret_cast<pointer>( block.address ), free_new };
        std::uninitialized_move_n( p_array_, count, guard.get() );
        guard.release(); // move succeeded, take ownership
        if constexpr ( !trivially_destructible_after_move_assignment<T> )
            std::destroy_n( p_array_, count );
        block_ops::release( shell(), reinterpret_cast<byte_pointer>( p_array_ ), shell_byte_count( options.cache_capacity ? old_cap : size_type{} ) );
        adopt( block, new_cap );
    }

    // Shrinks the block without moving it, through the allocator's in-place
    // shrink, or its in-place expansion (try_expand never moves a block, and
    // to a smaller size it is an in-place shrink); false if it has neither or
    // it refused.
    bool shrink_block_in_place( [[ maybe_unused ]] size_type const target_size ) noexcept
    {
        if constexpr ( al::in_place_ops_require_default_alignment && ( alignment > detail::guaranteed_alignment ) )
            return false;
        else if constexpr ( has_try_shrink_in_place<al> )
        {
            if constexpr ( shell_path )
                return shell().try_shrink_in_place( reinterpret_cast<typename shell_t::pointer>( p_array_ ), shell_byte_count( known_capacity() ), shell_byte_count( target_size ) );
            else
                return alloc().try_shrink_in_place( p_array_, known_capacity(), target_size );
        }
        else if constexpr ( has_try_expand<al> )
        {
            if constexpr ( shell_path )
                return shell_try_expand( p_array_, target_size );
            else
                return alloc().try_expand( p_array_, target_size );
        }
        else
            return false;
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
