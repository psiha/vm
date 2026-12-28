////////////////////////////////////////////////////////////////////////////////
///
/// \file allocator_base.hpp
/// ------------------------
///
/// Base providing the N2045 "Version 2" allocator interface atop concrete
/// allocator primitives.
///
/// Derived allocators supply: allocate, deallocate, grow_to, shrink_to, size
/// and optionally try_expand. Methods can be static (stateless allocators)
/// or non-static (stateful allocators). This base provides:
///   - Shared typedefs (value_type, pointer, size_type, ...)
///   - version_type meta-function (the N2045 V2 tag)
///   - allocation_command (the signature that Boost.Container's containers call
///     and the one of the N2045 paper), with its flags (allocation_flags)
///   - allocate_one / deallocate_one (single-node allocation)
///   - max_size
///   - resize (generic grow_to / shrink_to dispatcher)
///   - allocate_at_least (C++23)
///
/// Dispatch uses C++23 deducing this -- methods are called on an allocator
/// instance, and the correct derived method is found via name lookup
/// regardless of whether it is static or non-static.
///
/// Ref: https://www.open-std.org/jtc1/sc22/wg21/docs/papers/2006/n2045.html
///
/// Copyright (c) Domagoj Saric 2026.
///
/// Use, modification and distribution is subject to the
/// Boost Software License, Version 1.0.
///
////////////////////////////////////////////////////////////////////////////////
//------------------------------------------------------------------------------
#pragma once

#include <psi/vm/allocators/guaranteed_alignment.hpp>

#include <psi/build/attributes.hpp>

#include <boost/assert.hpp>
#include <boost/config_ex.hpp> // BOOST_ASSUME

#include <algorithm> // std::max
#include <cstddef>
#include <cstdint>
#include <limits>
#include <memory>  // std::allocation_result
#include <type_traits>
#include <utility> // std::pair
//------------------------------------------------------------------------------
namespace psi::vm
{
//------------------------------------------------------------------------------

// The command flags of allocation_command. They have the values and the type of
// Boost.Container's flags (boost::container::allocation_type), so
// Boost.Container's containers can drive psi.vm's allocators. They are in their
// own namespace so that a program which imports both psi::vm and
// boost::container gets no ambiguous flag names.
namespace allocation_flags
{
    using type = unsigned int;

    inline type constexpr allocate_new       { 0x01 };
    inline type constexpr expand_fwd         { 0x02 };
    inline type constexpr expand_bwd         { 0x04 };
    inline type constexpr shrink_in_place    { 0x08 };
    inline type constexpr nothrow_allocation { 0x10 };
    inline type constexpr zero_memory        { 0x20 };
    inline type constexpr try_shrink_in_place{ 0x40 };
} // namespace allocation_flags

namespace detail
{
    // mimalloc, jemalloc and tcmalloc give guaranteed_alignment only to blocks
    // of at least that many bytes. Their smaller blocks have this alignment, and
    // so do malloc's when one of them replaces it.
    inline std::uint8_t constexpr small_block_alignment{ 8 };

    // The number of bytes to request from them for a block of byte_size bytes
    // with this alignment. Alignments above guaranteed_alignment need the
    // allocator's function for aligned blocks, which takes byte_size as it is.
    template <std::uint8_t alignment>
    [[ gnu::const ]] constexpr std::size_t aligned_block_size( std::size_t const byte_size ) noexcept
    {
        if constexpr ( ( alignment > small_block_alignment ) && ( alignment <= guaranteed_alignment ) )
            return std::max<std::size_t>( byte_size, alignment );
        else
            return byte_size;
    }

    // Alignment of T that is safe for incomplete types. Falls back to max_align_t
    // when T is incomplete (forward-declared). This allows allocator class templates
    // to be instantiated with forward-declared types (e.g. heap_storage<FwdDecl>).
    template <typename T>
    inline constexpr std::uint8_t safe_alignof_v{ alignof( std::conditional_t<( requires { sizeof( T ); } ), T, std::max_align_t> ) };

    // An index or a count past the bounds of a container.
    [[ noreturn ]] PSI_COLD void throw_out_of_range( char const * msg );

    // Reports a failed allocation. The Full overcommit policy lets callers be
    // noexcept, so there it ends the program with a message instead of throwing.
#if PSI_MALLOC_OVERCOMMIT != PSI_OVERCOMMIT_Full
    [[ noreturn ]] PSI_COLD void throw_bad_alloc();
#else
    [[ noreturn ]] PSI_COLD void throw_bad_alloc() noexcept;
#endif

    // An allocation_command without nothrow_allocation could not expand or
    // shrink a block in place. No allocation failed (allocate() reports that
    // itself), so, unlike throw_bad_alloc above, this throws under every
    // overcommit policy.
    [[ noreturn ]] PSI_COLD void throw_command_failure();

    // Requested size exceeds what the allocator's size_type can express in
    // bytes (see heap_storage::max_size()).
    //
    // NOT gated on the overcommit policy, unlike throw_bad_alloc above, and
    // the distinction is the whole point: this is a precondition violation on
    // the REQUEST - the caller asked for a size the type cannot address -
    // while the policy speaks to whether ALLOCATION can fail, which is a
    // different question about a different step. Deriving one from the other
    // made the report vanish in precisely the builds that needed it: with
    // assertions compiled out the noexcept arm fell through to its caller,
    // which went on to truncate the byte count, allocate short, and write the
    // full requested length into it.
    [[ noreturn ]] PSI_COLD void throw_length_error();

    // The same condition where no plausible size computation can reach it - a
    // 64-bit byte counter - and which is therefore a programming error to
    // assert on rather than a condition to report. Kept noexcept so a storage
    // that cannot overflow does not acquire a throwing resize for nothing.
    [[ noreturn ]] PSI_COLD inline void assert_length_error() noexcept
    {
        BOOST_ASSERT_MSG( false, "Requested size exceeds the allocator's addressable byte range" );
        std::unreachable();
    }

    // Which of the two a storage gets is the storage's own decision - see
    // heap_storage::length_error_is_reportable - and it must be visible in the
    // noexcept specification of whatever calls this, so it is a template
    // parameter rather than a runtime flag.
    template <bool reportable>
    [[ noreturn ]] PSI_COLD void length_error() noexcept( !reportable )
    {
        if constexpr ( reportable )
            throw_length_error();
        else
            assert_length_error();
    }

    //! Frees a block unless release() is called: for the time in which the
    //! construction of what goes into the block can throw.
    template <typename Allocator, std::uint8_t alignment>
    class [[ nodiscard ]] block_guard
    {
    public:
        using pointer   = typename Allocator::pointer;
        using size_type = typename Allocator::size_type;

        block_guard( Allocator & allocator, pointer const block, size_type const size ) noexcept : allocator_{ allocator }, block_{ block }, size_{ size } {}
        block_guard( block_guard const & ) = delete;
        ~block_guard() { if ( block_ ) allocator_.template deallocate<alignment>( block_, size_ ); }

        void release() noexcept { block_ = nullptr; }

    private:
        Allocator & allocator_;
        pointer     block_;
        size_type   size_;
    }; // class block_guard
} // namespace detail

// Concept: does the allocator provide try_expand(ptr, size) -> bool?
// Uses instance syntax which works for both static and non-static methods.
template <typename A>
concept has_try_expand = requires( A a, typename A::pointer p, typename A::size_type sz ) {
    { a.try_expand( p, sz ) } -> std::same_as<bool>;
};

// Concept: does the allocator provide try_shrink_in_place(ptr, cur_sz, tgt_sz) -> bool?
template <typename A>
concept has_try_shrink_in_place = requires( A a, typename A::pointer p, typename A::size_type sz ) {
    { a.try_shrink_in_place( p, sz, sz ) } -> std::same_as<bool>;
};

// The tag that an allocator with the N2045 "Version 2" interface declares as its
// member `version`. Boost.Container's containers read Allocator::version::value
// to decide which interface to call.
template <typename Allocator>
struct version_2_tag : std::integral_constant<unsigned, 2>
{
    using type = Allocator;
};

////////////////////////////////////////////////////////////////////////////////
/// \class allocator_base
///
/// Base for N2045 Version 2 allocators. Derived must provide at minimum:
///   pointer   allocate  ( size_type count, void const * hint = nullptr );
///   void      deallocate( pointer ptr, size_type size = 0 ) noexcept;
///   pointer   grow_to   ( pointer cur, size_type cur_sz, size_type tgt_sz );
///   pointer   shrink_to ( pointer cur, size_type cur_sz, size_type tgt_sz ) noexcept;
///   size_type size      ( const_pointer ptr, size_type requested = 0 ) noexcept;
///
/// cur_sz is the block's current capacity as the caller knows it: what it
/// allocated or what size() reported for the block (a caller that caches no
/// capacity passes the count of live elements, a lower bound). size()'s
/// `requested` is a lower bound of the block's capacity the caller knows (the
/// count it just allocated, grew or shrank the block to; 0 when it knows
/// none): an allocator may use it to bound its answer, or ignore it.
///
/// Optionally:
///   bool try_expand( pointer ptr, size_type target_size ) noexcept;
///
////////////////////////////////////////////////////////////////////////////////

template <typename T, typename sz_t = std::size_t>
struct allocator_base
{
    // --- shared typedefs ---
    using value_type      = T;
    using       pointer   = T *;
    using const_pointer   = T const *;
    using       reference = T &;
    using const_reference = T const &;
    using       size_type = sz_t;
    using difference_type = std::make_signed_t<size_type>;

    using allocation_commands = allocation_flags::type;

    // The V2 version tag. Concrete allocators should define:
    //   using version = version_type<my_allocator>;
    template <typename Derived>
    using version_type = version_2_tag<Derived>;

    // --- max_size ---
    [[ gnu::const ]] static constexpr size_type max_size() noexcept
    {
        return std::numeric_limits<size_type>::max() / sizeof( T );
    }

    // --- resize (generic direction dispatcher) ---
    [[ nodiscard ]] pointer resize( this auto & self, pointer const current_address, size_type const current_size, size_type const target_size )
    {
        if ( target_size >= current_size )
            return self.grow_to  ( current_address, current_size, target_size );
        else
            return self.shrink_to( current_address, current_size, target_size );
    }

    // --- allocate_one / deallocate_one (N2045 single-node allocation) ---
    [[ nodiscard ]] pointer allocate_one( this auto & self ) { return self.allocate( 1 ); }
    void deallocate_one( this auto & self, pointer const p ) noexcept { self.deallocate( p, 1 ); }

    // --- allocate_at_least (C++23 P0401) ---
#if __cpp_lib_allocate_at_least >= 202302L
    using allocation_result = std::allocation_result<pointer>;
#else
    struct allocation_result { pointer ptr; size_type count; };
#endif

    [[ nodiscard ]] allocation_result allocate_at_least( this auto & self, size_type const count )
    {
        auto const ptr{ self.allocate( count ) };
        return { ptr, self.size( ptr ) };
    }

    // -------------------------------------------------------------------
    // allocation_command -- the primary signature
    //
    // This is the interface used by sbo_hybrid and heap_storage (to expand a
    // block in place) and by Boost.Container's containers.
    //
    //   command:               bitwise OR of allocation_flags
    //   limit_size:            minimum/maximum acceptable size (expand/shrink)
    //   prefer_in_recvd_out:   input = preferred size, output = received size
    //   reuse:                 input  = existing block or nullptr
    //                          output = the same block if the command expanded
    //                          or shrunk it (it never moves), nullptr if the
    //                          command allocated a new block: the caller then
    //                          moves its elements and deallocates the old one
    //
    // Returns the pointer to the resulting block. A command that fails returns
    // nullptr when nothrow_allocation is set and throws std::bad_alloc
    // otherwise.
    // -------------------------------------------------------------------

    [[ nodiscard ]]
    pointer allocation_command
    (
        this auto &               self,
        allocation_commands const command,
        [[ maybe_unused ]]
        size_type           const limit_size,
        size_type &               prefer_in_recvd_out_size,
        pointer   &               reuse
    )
    {
        namespace af = allocation_flags;
        using Self = std::remove_reference_t<decltype( self )>;
        // An allocator may support its in place operations only for blocks of
        // the default alignment (MSVC's _expand).
        constexpr bool in_place_ops_usable
        {
            !requires { requires Self::in_place_ops_require_default_alignment; } ||
            ( detail::safe_alignof_v<T> <= detail::guaranteed_alignment )
        };

        BOOST_ASSERT_MSG( !( command & af::zero_memory ), "zero_memory not implemented" );
        BOOST_ASSERT_MSG
        (
            !!( command & af::shrink_in_place ) != !!( command & ( af::allocate_new | af::expand_fwd | af::expand_bwd ) ),
            "shrink_in_place conflicts with expand/allocate"
        );

        auto const preferred_size{ prefer_in_recvd_out_size };
        pointer result{ nullptr };

        // --- expand_fwd: try in-place expansion (if allocator supports it) ---
        if ( reuse && ( command & af::expand_fwd ) )
        {
            if constexpr ( has_try_expand<Self> && in_place_ops_usable )
            {
                if ( self.try_expand( reuse, preferred_size ) )
                    result = reuse;
            }
            // For allocators without try_expand: expand_fwd silently fails,
            // falls through to allocate_new if that flag is also set.
        }

        // --- shrink_in_place ---
        if ( !result && reuse && ( command & ( af::shrink_in_place | af::try_shrink_in_place ) ) )
        {
            // Without an in-place shrink the command fails: shrink_to() may
            // move the block.
            if constexpr ( has_try_shrink_in_place<Self> && in_place_ops_usable )
            {
                auto const current_size{ self.size( reuse ) };
                BOOST_ASSUME( preferred_size <= current_size );
                if ( self.try_shrink_in_place( reuse, current_size, preferred_size ) )
                    result = reuse;
            }
        }

        // --- allocate_new ---
        if ( !result && ( command & af::allocate_new ) )
        {
            result = self.allocate( preferred_size ); // allocate() throws on failure
            reuse  = nullptr;
        }

        if ( result ) [[ likely ]]
        {
            prefer_in_recvd_out_size = self.size( result );
            return result;
        }

        if ( !( command & af::nothrow_allocation ) )
            detail::throw_command_failure();

        return nullptr;
    }

    // -------------------------------------------------------------------
    // allocation_command -- pure N2045 paper variant (wrapper)
    //
    //   Returns: { pointer, was_expanded_in_place }
    //   pointer = nullptr on failure if nothrow_allocation is set.
    // -------------------------------------------------------------------

    [[ nodiscard ]]
    std::pair<pointer, bool> allocation_command
    (
        this auto &                 self,
        allocation_commands   const command,
        size_type             const limit_size,
        size_type             const preferred_size,
        size_type           &       received_size,
        pointer                     reuse_ptr = nullptr
    )
    {
        auto prefer_recv{ preferred_size };
        auto reuse      { reuse_ptr      };
        auto const result{ self.allocation_command( command, limit_size, prefer_recv, reuse ) };
        received_size = prefer_recv;
        // expanded in-place: result == original reuse_ptr and it's non-null
        bool const expanded_in_place{ result && result == reuse_ptr };
        return { result, expanded_in_place };
    }
}; // struct allocator_base

//------------------------------------------------------------------------------
} // namespace psi::vm
//------------------------------------------------------------------------------
