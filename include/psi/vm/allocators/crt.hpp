////////////////////////////////////////////////////////////////////////////////
///
/// \file crt.hpp
/// --------------
///
/// CRT-based allocator using malloc/realloc/free (or their aligned variants).
///
/// Copyright (c) Domagoj Saric.
///
/// Use, modification and distribution is subject to the
/// Boost Software License, Version 1.0.
///
////////////////////////////////////////////////////////////////////////////////
//------------------------------------------------------------------------------
#pragma once

#include <psi/vm/allocators/allocator_base.hpp>
#include <psi/vm/allocators/crt_memory.hpp>

#include <boost/assert.hpp>

#include <algorithm> // min
#include <cstdint>
#include <limits>
#include <memory>  // assume_aligned
//------------------------------------------------------------------------------
namespace psi::vm
{
//------------------------------------------------------------------------------

template <typename T, typename sz_t = std::size_t>
struct crt_allocator
    : allocator_base<T, sz_t>
{
    using base = allocator_base<T, sz_t>;
    using version = base::template version_type<crt_allocator>;
    // Redeclare directly (not 'using typename base::') so MSVC sees raw pointer
    // types for __declspec(restrict) validation.
    using value_type    = T;
    using pointer       = T *;
    using const_pointer = T const *;
    using size_type     = sz_t;

    template <class U> struct rebind { using other = crt_allocator<U, sz_t>; };

    // On functions that can throw, noalias (BOOST_RESTRICTED_FUNCTION_L1) reaches cl only: clang derives nounwind from it.
    // With the body of such a function in another file, cl 19.52 /O2 dropped a store that its caller made before the call,
    // and the handler of the exception that the call threw saw the old value. Microsoft's documentation of noalias says
    // nothing about exceptions, so the bodies stay in this header.
    //!Allocates memory for an array of count elements.
    //!Throws bad_alloc if there is no enough memory
    template <std::uint8_t alignment = detail::safe_alignof_v<T>>
    [[ nodiscard ]]
    PSI_COLD [[ using gnu: assume_aligned( alignment ), malloc, returns_nonnull ]]
#ifdef _MSC_VER
    __declspec( restrict ) BOOST_ATTRIBUTES( BOOST_RESTRICTED_FUNCTION_L1 )
#endif
    static pointer allocate( size_type const count, [[ maybe_unused ]] void const * const hint = nullptr )
    {
        BOOST_ASSUME( count <= base::max_size() );
        auto * const new_allocation{ detail::crt_allocate( detail::aligned_block_size<alignment>( count * sizeof( T ) ), alignment ) };
        if ( !new_allocation ) [[ unlikely ]]
            detail::throw_bad_alloc();
        return std::assume_aligned<alignment>( static_cast<pointer>( new_allocation ) );
    }

    //!Deallocates previously allocated memory.
    //!Never throws
    template <std::uint8_t alignment = detail::safe_alignof_v<T>>
    static void deallocate( pointer const ptr, [[ maybe_unused ]] size_type const size = 0 ) noexcept
    {
#   if __has_builtin( __builtin_constant_p )
        if ( __builtin_constant_p( ptr ) && !ptr )
            return;
#   endif
        detail::crt_deallocate( ptr, alignment );
    }

    template <std::uint8_t alignment = detail::safe_alignof_v<T>>
    [[ nodiscard ]] static pointer grow_to( pointer const current_address, size_type const current_size, size_type const target_size )
    {
        BOOST_ASSUME( target_size >= current_size );
        return do_resize<alignment>( current_address, target_size );
    }
    template <std::uint8_t alignment = detail::safe_alignof_v<T>>
    [[ nodiscard ]] static pointer shrink_to( pointer const current_address, size_type const current_size, size_type const target_size ) noexcept
    {
        BOOST_ASSUME( target_size <= current_size );
        return do_resize<alignment>( current_address, target_size );
    }

    //!Returns the maximum number of objects the previously allocated memory
    //!pointed by p can hold.
    template <std::uint8_t alignment = detail::safe_alignof_v<T>>
    [[ nodiscard, gnu::pure ]] static size_type size( const_pointer const p, size_type /*requested*/ = 0 ) noexcept
    {
        return static_cast<size_type>( std::min<std::size_t>( detail::crt_usable_size( p, alignment ) / sizeof( T ), std::numeric_limits<size_type>::max() ) );
    }

    /// Release unused memory back to the OS.
    static void trim() noexcept
    {
        detail::crt_trim();
    }

    // --- allocator traits ---
    static constexpr bool try_expand_supports_null  { false }; // _expand(nullptr) is UB
#if defined( _MSC_VER )
    // _msize is abnormally slow and reports the requested size, not the usable
    // block capacity (see crt_usable_size). heap_storage must not call size() on
    // the capacity-cache path under MSVC CRT — cache the request instead.
    // Mimalloc / other allocators with a fast usable-size query set this true.
    static constexpr bool size_reports_usable_capacity{ false };
#else
    static constexpr bool size_reports_usable_capacity{ true };
#endif
    static constexpr std::size_t usable_size_difference{ detail::malloc_usable_size_difference };
    // _expand works in-place for shrink, but only on non-aligned (regular malloc)
    // allocations. Callers with alignment > guaranteed_alignment must use shrink_to.
// __has_feature is a Clang builtin; MSVC's (cl.exe) preprocessor errors on a bare
// __has_feature(...) token inside #if even when guarded by defined(__has_feature)
// (it does not short-circuit the parse). Funnel it through a macro so cl.exe never
// sees the call; clang-cl (which also defines _MSC_VER) still resolves it.
#if defined( __has_feature )
#   define PSI_VM_DETAIL_ASAN_ENABLED __has_feature( address_sanitizer )
#else
#   define PSI_VM_DETAIL_ASAN_ENABLED 0
#endif
#ifdef _MSC_VER
#   if defined( __SANITIZE_ADDRESS__ ) || PSI_VM_DETAIL_ASAN_ENABLED || defined( PSI_VM_NO_INPLACE_SHRINK )
    // AddressSanitizer intercepts the CRT _expand and does NOT honor in-place
    // shrink (its interceptor reports failure), which trips the BOOST_VERIFY in
    // heap_storage::storage_shrink_to. Report shrink as non-guaranteed under ASan
    // so the container falls back to the realloc shrink path. (The GROW path via
    // try_expand already tolerates failure -> relocate_to, so only the shrink
    // guarantee needs the carve-out; in_place_ops_require_default_alignment stays
    // true because _expand is UB on _aligned_malloc'd blocks regardless of ASan.)
    // PSI_VM_NO_INPLACE_SHRINK: opt-in carve-out for consumers running the plain
    // system CRT (no mi/je override) under full PageHeap / Application Verifier —
    // there _expand(ptr, 0) (which heap_storage does not ask for, but a direct call
    // of try_shrink_in_place can) is routed through
    // _aligned_offset_malloc(0) -> _invalid_parameter -> abort; the realloc shrink
    // path (realloc(ptr,0) == free) is instrumentation-safe.
    static constexpr bool guaranteed_in_place_shrink{ false };
#   else
    static constexpr bool guaranteed_in_place_shrink{ true };
#   endif
    // True: _expand only works on regular malloc allocations (not _aligned_malloc).
    // Callers must not call try_expand / try_shrink_in_place when alignment > guaranteed.
    static constexpr bool in_place_ops_require_default_alignment{ true };
#else
    static constexpr bool guaranteed_in_place_shrink            { false };
    static constexpr bool in_place_ops_require_default_alignment{ false };
#endif

    // CRT-specific: MSVC ::_expand for in-place expansion AND shrink.
    // IMPORTANT: Only valid for allocations made via regular malloc (not _aligned_malloc).
    // Callers must check alignment <= guaranteed_alignment before calling.
    // https://learn.microsoft.com/en-us/cpp/c-runtime-library/reference/expand
#ifdef _MSC_VER
    [[ nodiscard ]]
    static bool try_expand( pointer const ptr, size_type const target_size ) noexcept
    {
        auto const byte_size{ target_size * sizeof( T ) };
        return ::_expand( ptr, byte_size ) != nullptr;
    }

    [[ nodiscard ]]
    static bool try_shrink_in_place( pointer const ptr, size_type const /*current_size*/, size_type const target_size ) noexcept
    {
        auto const byte_size{ target_size * sizeof( T ) };
        return ::_expand( ptr, byte_size ) != nullptr;
    }
#endif

private:
    template <std::uint8_t alignment = detail::safe_alignof_v<T>>
    PSI_COLD [[ gnu::assume_aligned( alignment ) ]]
    [[ nodiscard ]] static pointer do_resize( pointer const block, size_type const new_size )
    {
        if ( !new_size ) [[ unlikely ]]
        {
            detail::crt_deallocate( block, alignment );
            return nullptr;
        }
        auto * const resized{ detail::crt_reallocate( block, detail::aligned_block_size<alignment>( new_size * sizeof( T ) ), alignment ) };
        if ( !resized ) [[ unlikely ]]
            detail::throw_bad_alloc();
        return std::assume_aligned<alignment>( static_cast<pointer>( resized ) );
    }
}; // struct crt_allocator

//------------------------------------------------------------------------------
} // namespace psi::vm
//------------------------------------------------------------------------------
