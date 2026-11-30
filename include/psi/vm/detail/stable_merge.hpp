////////////////////////////////////////////////////////////////////////////////
/// psi::vm::detail::stable_merge -- a stable merge of two adjacent sorted runs
/// that allocates nothing (the implementation behind psi/vm/inplace_merge.hpp).
///
/// The merge takes uninitialized scratch storage of any size (the spare
/// capacity of a container, typically) and also works without any:
///   * A binary search first trims the elements that are already in place. A
///     run that then fits the scratch storage (or a 16 KiB stack buffer) moves
///     there and is merged back. The ratio of the run lengths selects the loop:
///       - a galloping merge for skewed runs: each element of the short run
///         finds its place in the long run by an exponential search (with a
///         capped stride) and a binary search, and the long run moves in
///         blocks;
///       - a plain merge for moderately unequal runs;
///       - a merge without data dependent branches for similar runs of small
///         elements.
///   * Larger runs are split by binary search and rotated into two independent
///     smaller merges until each fits. A rotation moves its shorter side through
///     the scratch storage when that fits and swaps equal blocks otherwise.
/// For a short run of m elements merged into a long run of n elements the merge
/// makes O(m log(n/m + 1)) comparisons. It moves O(n + m) elements when the
/// shorter run fits the scratch storage and O((n + m) log(m / s)) elements
/// with s elements of scratch storage otherwise.
///
/// Sources of the techniques. Only ideas and published descriptions were used;
/// no code was copied from any of them:
///   * Galloping: F. K. Hwang and S. Lin, "A simple algorithm for merging two
///     disjoint linearly ordered sets", SIAM Journal on Computing 1(1), 1972;
///     and Tim Peters, the merge of CPython's list sort, described in
///     https://github.com/python/cpython/blob/main/Objects/listsort.txt
///     (PSF License 2.0).
///   * Divide and conquer by rotation: K. Dudzinski and A. Dydek, "On a stable
///     minimum storage merging algorithm", Information Processing Letters
///     12(1), 1981, in the form that the libc++ and Microsoft STL
///     std::inplace_merge use with a partial buffer
///     (https://github.com/llvm/llvm-project, https://github.com/microsoft/STL,
///     both Apache License 2.0 with LLVM exception).
///   * Rotation by block swaps: D. Gries and H. Mills, "Swapping sections",
///     Cornell University technical report TR 81-452, 1981.
///   * The merge loop without data dependent branches: a common technique,
///     used for example by the merges of Igor van den Hoven's quadsort
///     (https://github.com/scandum/quadsort).
///   * The interface (raw scratch storage of any size) and the small stack
///     buffer for callers with little scratch storage: Boost.Move's
///     adaptive_merge by Ion Gaztanaga (https://github.com/boostorg/move, Boost
///     Software License 1.0), which psi.vm used before and which served as the
///     baseline of the measurements behind the constants below.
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

#include <algorithm>
#include <cstddef>
#include <memory>
#include <utility>

#if defined( _MSC_VER ) && !defined( __clang__ )
#   include <intrin.h>
#   define PSI_VM_DETAIL_MERGE_NOINLINE __declspec( noinline )
#else
#   define PSI_VM_DETAIL_MERGE_NOINLINE [[ gnu::noinline ]]
#endif
//------------------------------------------------------------------------------
namespace psi::vm::detail::stable_merge
{
//------------------------------------------------------------------------------

// The run length ratio (long to short) from which a buffered merge gallops
// and below which it uses the loop without data dependent branches. On random
// keys galloping started to win between ratios of 8 and 24, depending on the
// key size and on whether the comparator was inlined. The branch free loop
// stopped winning near a ratio of 3, and it lost to the plain loop for
// elements of 16 bytes and more.
inline constexpr std::size_t gallop_ratio    { 16 };
inline constexpr std::size_t branchless_ratio{  3 };
inline constexpr std::size_t branchless_size {  8 };
// The exponential search of a gallop doubles its stride up to this many bytes
// and then keeps it, and the binary search that follows prefetches its range.
// An uncapped search through an array that is not in the cache waits for one
// cache miss after the other. With the cap, a gallop makes at most one
// comparison per 4 KiB of the elements that it moves.
inline constexpr std::size_t gallop_stride_bytes{ 4096 };
// The size of the stack buffer that the merge uses when the caller's scratch
// storage is smaller and the shorter run does not fit it. Without enough
// scratch storage the merge moves each element once per halving of the
// shorter run until the pieces fit, so a larger buffer saves passes over the
// data: 16 KiB instead of 4 KiB made such merges 15 to 50% faster.
inline constexpr std::size_t stack_buffer_bytes{ 16384 };

inline void prefetch( void const * const address ) noexcept
{
#if defined( __GNUC__ ) || defined( __clang__ )
    __builtin_prefetch( address );
#elif defined( _M_X64 ) || defined( _M_IX86 )
    _mm_prefetch( static_cast<char const *>( address ), _MM_HINT_T0 );
#elif defined( _M_ARM64 )
    __prefetch( address );
#else
    static_cast<void>( address );
#endif
}

// The loop advances an offset rather than a pointer, so that no pointer goes
// past the end of the range.
template <typename T>
void prefetch_range( T const * const first, T const * const last ) noexcept
{
    auto const begin{ reinterpret_cast<char const *>( first ) };
    auto const bytes{ static_cast<std::size_t>( last - first ) * sizeof( T ) };
    for ( std::size_t offset{ 0 }; offset < bytes; offset += 64 )
        prefetch( begin + offset );
}

template <typename T>
inline constexpr std::size_t gallop_max_stride{ std::max<std::size_t>( 1, gallop_stride_bytes / sizeof( T ) ) };

// The first position p in [first, last) for which comp( *p, key ) does not
// hold, searched from first.
template <typename T, typename Comparator>
T * gallop_lower( T * const first, T * const last, T const & key, Comparator & comp ) noexcept
{
    auto const size{ static_cast<std::size_t>( last - first ) };
    std::size_t lo    { 0 };
    std::size_t hi    { 1 };
    std::size_t stride{ 1 };
    while ( hi < size && comp( first[ hi - 1 ], key ) ) {
        lo      = hi;
        stride  = std::min( 2 * stride, gallop_max_stride<T> );
        hi     += stride;
    }
    hi = std::min( hi, size );
    prefetch_range( first + lo, first + hi );
    return std::lower_bound( first + lo, first + hi, key, comp );
}

// The first position p in [first, last) for which comp( key, *p ) holds,
// searched backwards from last.
template <typename T, typename Comparator>
T * gallop_upper_back( T * const first, T * const last, T const & key, Comparator & comp ) noexcept
{
    auto const size{ static_cast<std::size_t>( last - first ) };
    std::size_t lo    { 0 };
    std::size_t hi    { 1 };
    std::size_t stride{ 1 };
    while ( hi < size && comp( key, last[ -static_cast<std::ptrdiff_t>( hi ) ] ) ) {
        lo      = hi;
        stride  = std::min( 2 * stride, gallop_max_stride<T> );
        hi     += stride;
    }
    hi = std::min( hi, size );
    prefetch_range( last - hi, last - lo );
    return std::upper_bound( last - hi, last - lo, key, comp );
}

// Rotates [first, middle) behind [middle, last) and returns the new position
// of *first. The shorter side goes through the buffer when it fits. Otherwise
// the shorter side is swapped with the end of the longer side where it
// belongs (Gries and Mills), which leaves a smaller rotation of the remainder,
// until the shorter side fits or nothing is left.
template <typename T>
T * rotate( T * first, T * middle, T * last, T * const buffer, std::size_t const bufferSize ) noexcept
{
    T * const result{ first + ( last - middle ) };
    auto left { static_cast<std::size_t>( middle - first ) };
    auto right{ static_cast<std::size_t>( last - middle ) };
    while ( left && right ) {
        if ( left <= right ) {
            if ( left <= bufferSize ) {
                T * const bufferEnd{ std::uninitialized_move( first, middle, buffer ) };
                std::move( middle, last, first );
                std::move( buffer, bufferEnd, last - left );
                std::destroy( buffer, bufferEnd );
                break;
            }
            std::swap_ranges( first, middle, middle );
            first   = middle;
            middle += left;
            right  -= left;
        } else {
            if ( right <= bufferSize ) {
                T * const bufferEnd{ std::uninitialized_move( middle, last, buffer ) };
                std::move_backward( first, middle, last );
                std::move( buffer, bufferEnd, first );
                std::destroy( buffer, bufferEnd );
                break;
            }
            std::swap_ranges( middle - right, middle, middle );
            last    = middle;
            middle -= right;
            left   -= right;
        }
    }
    return result;
}

// Merges a left run that fits the buffer: the left run moves to the buffer and
// the merge runs forwards. The caller trimmed the runs, so the last element of
// the left run is greater than every element of the right run, and the right
// run always runs out first.
template <typename T, typename Comparator>
void merge_left_buffered( T * const first, T * const middle, T * const last, Comparator & comp, T * const buffer ) noexcept
{
    auto const shortSize{ static_cast<std::size_t>( middle - first ) };
    auto const longSize { static_cast<std::size_t>( last - middle ) };
    T * const bufferEnd{ std::uninitialized_move( first, middle, buffer ) };
    T * left { buffer };
    T * right{ middle };
    T * out  { first  };
    if ( longSize >= shortSize * gallop_ratio ) {
        for ( ;; ) {
            // the right elements that are less than the next left element
            T * const rightEnd{ gallop_lower( right, last, *left, comp ) };
            out   = std::move( right, rightEnd, out );
            right = rightEnd;
            if ( right == last )
                break;
            *out++ = std::move( *left++ );
        }
    } else if ( sizeof( T ) > branchless_size || longSize >= shortSize * branchless_ratio ) {
        while ( right != last ) {
            if ( comp( *right, *left ) ) [[ likely ]] { *out++ = std::move( *right++ ); }
            else                                      { *out++ = std::move( *left ++ ); }
        }
    } else {
        while ( right != last ) {
            bool const takeRight{ comp( *right, *left ) };
            T * const source{ takeRight ? right : left };
            right += takeRight;
            left  += !takeRight;
            *out++ = std::move( *source );
        }
    }
    std::move( left, bufferEnd, out );
    std::destroy( buffer, bufferEnd );
}

// Merges a right run that fits the buffer: the right run moves to the buffer
// and the merge runs backwards. The caller trimmed the runs, so the first
// element of the right run is less than every element of the left run, and the
// left run always runs out first.
template <typename T, typename Comparator>
void merge_right_buffered( T * const first, T * const middle, T * const last, Comparator & comp, T * const buffer ) noexcept
{
    auto const longSize { static_cast<std::size_t>( middle - first ) };
    auto const shortSize{ static_cast<std::size_t>( last - middle ) };
    T * const bufferEnd{ std::uninitialized_move( middle, last, buffer ) };
    T * left { middle    };
    T * right{ bufferEnd };
    T * out  { last      };
    if ( longSize >= shortSize * gallop_ratio ) {
        for ( ;; ) {
            // the left elements that are greater than the last right element
            T * const leftBegin{ gallop_upper_back( first, left, right[ -1 ], comp ) };
            out  = std::move_backward( leftBegin, left, out );
            left = leftBegin;
            if ( left == first )
                break;
            *--out = std::move( *--right );
        }
    } else if ( sizeof( T ) > branchless_size || longSize >= shortSize * branchless_ratio ) {
        while ( left != first ) {
            if ( comp( right[ -1 ], left[ -1 ] ) ) [[ likely ]] { *--out = std::move( *--left  ); }
            else                                                { *--out = std::move( *--right ); }
        }
    } else {
        while ( left != first ) {
            bool const takeLeft{ comp( right[ -1 ], left[ -1 ] ) };
            T * const source{ takeLeft ? left - 1 : right - 1 };
            left  -= takeLeft;
            right -= !takeLeft;
            *--out = std::move( *source );
        }
    }
    std::move_backward( buffer, right, out );
    std::destroy( buffer, bufferEnd );
}

template <typename T, typename Comparator>
void merge( T * first, T * middle, T * last, Comparator & comp, T * const buffer, std::size_t const bufferSize ) noexcept
{
    for ( ;; ) {
        if ( first == middle || middle == last || !comp( *middle, middle[ -1 ] ) )
            return;
        // Left elements not greater than the first right element and right
        // elements not less than the last left element are in place.
        first = std::upper_bound( first, middle, *middle, comp );
        last  = std::lower_bound( middle, last, middle[ -1 ], comp );
        auto const left { static_cast<std::size_t>( middle - first ) };
        auto const right{ static_cast<std::size_t>( last - middle ) };
        if ( right <= left && right <= bufferSize ) { merge_right_buffered( first, middle, last, comp, buffer ); return; }
        if ( left  <= bufferSize                  ) { merge_left_buffered ( first, middle, last, comp, buffer ); return; }
        if ( left == 1 || right == 1 ) {
            rotate( first, middle, last, buffer, bufferSize );
            return;
        }
        // Splits the longer run in half and the other run where the middle
        // element of the longer run belongs, then rotates the two inner parts
        // past each other. Equal elements keep their order: the left part gets
        // the right elements that are less than the cut element of the left
        // run, or the left elements that are not greater than the cut element
        // of the right run.
        // When the cut leaves one of the two merges empty, the cut moves to
        // the end of the elements that only have to pass the whole other run:
        // the left elements that are greater than the last right element, or
        // the right elements that are less than the first left element. One
        // rotation then moves all of them, where cuts in the middle would
        // rotate the other run past them again in each halving step.
        T * leftCut;
        T * rightCut;
        if ( left > right ) {
            leftCut  = first + left / 2;
            rightCut = std::lower_bound( middle, last, *leftCut, comp );
            if ( rightCut == last )
                leftCut = std::upper_bound( first, leftCut, last[ -1 ], comp );
        } else {
            rightCut = middle + right / 2;
            leftCut  = std::upper_bound( first, middle, *rightCut, comp );
            if ( leftCut == first )
                rightCut = std::lower_bound( rightCut, last, *first, comp );
        }
        T * const newMiddle{ rotate( leftCut, middle, rightCut, buffer, bufferSize ) };
        // Recursing into the smaller part and looping on the larger one keeps
        // the recursion depth logarithmic.
        if ( newMiddle - first < last - newMiddle ) {
            merge( first, leftCut, newMiddle, comp, buffer, bufferSize );
            first  = newMiddle;
            middle = rightCut;
        } else {
            merge( newMiddle, rightCut, last, comp, buffer, bufferSize );
            last   = newMiddle;
            middle = leftCut;
        }
    }
}

template <typename T>
inline constexpr std::size_t stack_buffer_size{ stack_buffer_bytes / sizeof( T ) };

// The merge with the stack buffer lives in its own function, so that only a
// merge that needs the buffer takes the stack space.
template <typename T, typename Comparator>
PSI_VM_DETAIL_MERGE_NOINLINE void merge_with_stack_buffer( T * const first, T * const middle, T * const last, Comparator & comp ) noexcept
{
    alignas( T ) unsigned char stack[ stack_buffer_size<T> * sizeof( T ) ];
    merge( first, middle, last, comp, reinterpret_cast<T *>( stack ), stack_buffer_size<T> );
}

// Stable merge of the sorted runs [first, middle) and [middle, last) with
// `bufferSize` elements of uninitialized scratch storage at `buffer`. A stack
// buffer replaces the caller's scratch storage when the stack buffer is larger
// and the shorter run does not fit the caller's storage.
template <typename T, typename Comparator>
void adaptive_merge( T * const first, T * const middle, T * const last, Comparator comp, T * const buffer, std::size_t const bufferSize ) noexcept
{
    if constexpr ( stack_buffer_size<T> >= 8 ) {
        auto const shorter{ static_cast<std::size_t>( std::min( middle - first, last - middle ) ) };
        if ( bufferSize < stack_buffer_size<T> && bufferSize < shorter ) {
            merge_with_stack_buffer( first, middle, last, comp );
            return;
        }
    }
    merge( first, middle, last, comp, buffer, bufferSize );
}

//------------------------------------------------------------------------------
} // namespace psi::vm::detail::stable_merge
//------------------------------------------------------------------------------

#undef PSI_VM_DETAIL_MERGE_NOINLINE
