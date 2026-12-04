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
///       - for elements larger than 8 bytes, galloping only from a higher
///         ratio and below it a block step merge, which compares the last
///         element of the next block of 256 bytes of the long run and moves
///         the whole block when that element goes first;
///       - a plain merge for moderately unequal runs (for elements larger than
///         8 bytes with an inner loop over the elements of the run in place);
///       - a merge without data dependent branches for similar runs of small
///         elements (on AArch64 of all elements), and a plain merge for similar
///         runs of larger elements;
///       - for similar runs that both fit, a merge without data dependent
///         branches that runs from both ends at once.
///     The plain and the branchless merges notice runs of either side in the
///     input and then gallop over them, both sides in turn, as long as the
///     runs stay long.
///   * Elements of one run that go after (or before) the whole other run pass
///     it in one rotation when there are many of them.
///   * A shorter run of up to twice as many elements as the scratch storage
///     holds (four times for elements larger than 8 bytes) is merged with a
///     floating run. The merge runs as if the shorter run were in the scratch
///     storage: the scratch storage holds, in a ring, the elements of the
///     shorter run that the output needs out of the way, the others wait in
///     place and move along in one piece when the ring is full. Each element
///     of the longer run moves once.
///   * Longer runs use a block merge. Both runs are cut into blocks as long as
///     the scratch storage, the blocks take their places in the order of their
///     first elements, and each block is merged on the way with the elements
///     in front of it that are not in place yet, through the scratch storage,
///     by single steps and by galloping over runs. Each element moves two to
///     three times. An array on the stack records the order of the blocks that
///     wait for their place, so the merge needs no comparisons to find the
///     next block and borrows no elements from the runs.
///   * Other larger runs are split by binary search and rotated into two
///     independent smaller merges until each fits one of the cases above. A
///     rotation moves its shorter side through the scratch storage when that
///     fits and swaps equal blocks otherwise.
/// For a short run of m elements merged into a long run of n elements the merge
/// makes O(m log(n/m + 1)) comparisons. It moves O(n + m) elements when the
/// shorter run fits the scratch storage of s elements, the floating run or the
/// block merge applies (to a left run of up to 4096 s elements), and
/// O((n + m) log(m / s)) elements otherwise.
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
///     (https://github.com/scandum/quadsort, The Unlicense). The merge from
///     both ends at once follows the bidirectional (parity) merge of quadsort.
///   * The interface (raw scratch storage of any size) and the small stack
///     buffer for callers with little scratch storage: Boost.Move's
///     adaptive_merge by Ion Gaztanaga (https://github.com/boostorg/move, Boost
///     Software License 1.0), which psi.vm used before and which served as the
///     baseline of the measurements behind the constants below. The plain
///     loop for similar runs of larger elements checks the end of the run in
///     one branch only, as the merge loops of Boost.Move do.
///   * The block merge combines three published designs:
///       - blocks placed in the order of their first elements, each merged
///         with the rest of the previous blocks that is not in place yet:
///         P.-S. Kim and A. Kutzner, "Ratio based stable in-place merging",
///         TAMC 2008, LNCS 4978, and Boost.Move's adaptive_merge (above);
///       - the left blocks as a group that rolls through the right run: a
///         right block takes the place of the first block of the group, which
///         moves to the end of the group, and the smallest left block leaves
///         the group: WikiSort by Mike McFadden
///         (https://github.com/BonzaiThePenguin/WikiSort, public domain);
///       - the merge through external scratch storage in one pass that also
///         moves the displaced block into the place of the merged block, and
///         block tags held in a small array of integers instead of elements
///         borrowed from the runs: Boost.Move's adaptive_merge (the develop
///         branch, 2026).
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
#include <cstdint>
#include <memory>
#include <type_traits>
#include <utility>

#if defined( _MSC_VER ) && !defined( __clang__ )
#   include <intrin.h>
#   define PSI_VM_DETAIL_MERGE_NOINLINE __declspec( noinline )
#   define PSI_VM_DETAIL_MERGE_INLINE   __forceinline
#elif defined( __clang__ )
#   define PSI_VM_DETAIL_MERGE_NOINLINE [[ gnu::noinline ]]
#   define PSI_VM_DETAIL_MERGE_INLINE   inline
#else
    // GCC stopped inlining the buffered merges into merge() when merge() grew,
    // which made small merges 15% slower. Clang inlines them on its own.
#   define PSI_VM_DETAIL_MERGE_NOINLINE [[ gnu::noinline ]]
#   define PSI_VM_DETAIL_MERGE_INLINE   [[ gnu::always_inline ]] inline
#endif
// Marks the condition of a select in a merge loop without data dependent
// branches as unpredictable. Clang otherwise turns a select of the source
// element into a branch in some contexts (its conversion of conditional moves
// that feed a load), which mispredicted every second element of a random
// merge and made it 2.5 times slower.
#if defined( __clang__ )
#   define PSI_VM_DETAIL_MERGE_UNPREDICTABLE( condition ) __builtin_unpredictable( condition )
#else
#   define PSI_VM_DETAIL_MERGE_UNPREDICTABLE( condition ) ( condition )
#endif
//------------------------------------------------------------------------------
namespace psi::vm::detail::stable_merge
{
//------------------------------------------------------------------------------

// The run length ratio (long to short) from which a buffered merge of
// elements of up to branchless_size gallops; merges with a comparator that
// calls (see calls_to_compare) gallop from call_gallop_ratio. Below
// branchless_ratio the merge uses the loop without data dependent branches,
// and between the two the plain loop. A gallop saves comparisons but
// mispredicts several branches, which costs more than the comparisons of an
// inlined comparator of small keys. Galloping from a ratio of 16, merges of
// 1e6 random 4 byte keys with new runs of 2% to 5% (ratios 19 to 49) took up
// to 1.9 times the time of Boost.Move with GCC and MSVC, and with a buffer of
// half the new run also with Clang (Zen 5, Emerald Rapids, Neoverse V2, Arrow
// Lake); with the plain loop they took 0.4 to 1.0 times. Up to a ratio of 96
// the plain loop was faster with GCC, MSVC and Clang on Intel, by up to 1.5
// times. Clang on Zen 5 and Neoverse V2 galloped faster from a ratio of about
// 48, but there both loops took well below the time of Boost.Move, except
// with a buffer of half the new run on Neoverse V2 (1.14 times with the plain
// loop at a ratio of 66, 0.86 galloping). The branch free loop stopped winning
// near a ratio of 3, and it lost to the plain loop for elements of 16 bytes
// and more.
inline constexpr std::size_t gallop_ratio     { 96 };
inline constexpr std::size_t call_gallop_ratio{ 48 };
inline constexpr std::size_t branchless_ratio {  3 };
inline constexpr std::size_t branchless_size {  8 };
// On AArch64 the loop without data dependent branches also merges runs of
// similar lengths of larger elements: with the plain loops, merges of 1e4 to
// 1e6 random 16 and 64 byte keys with a 50% new run took 1.05 to 1.15 times the
// time of Boost.Move on Neoverse V2 with Clang, and 0.87 to 1.02 with the loop
// without branches, whose selects are cheap there. On x86 that loop lost to
// the plain loop for elements of 16 bytes and more.
#if defined( __aarch64__ ) || defined( _M_ARM64 )
inline constexpr bool branchless_similar_large_elements{ true };
#else
inline constexpr bool branchless_similar_large_elements{ false };
#endif
// Runs that together fit the scratch storage (or the stack buffer) and whose
// lengths differ by less than this ratio are merged from both ends at once.
inline constexpr std::size_t both_ends_ratio {  3 };
// Elements larger than branchless_size gallop from a higher ratio: from
// medium_gallop_ratio up to 32 bytes and from large_gallop_ratio above. Each
// element of such a merge costs a copy of many bytes, so a comparison that
// galloping saves is worth little, while each gallop costs about three more
// branch mispredictions than the plain loop and reads the long run out of
// order. Galloping from a ratio of 16, merges of 64 byte elements took up to
// 1.45 times the time of the plain loop at ratios from 32 to 512 in the
// caches (Arrow Lake) and up to 1.8 times the time of Boost.Move out of them
// (Zen 5), and merges of 16 byte elements up to 1.7 times the time of the
// plain loop at ratios from 32 to 64.
// From block_step_ratio up to the gallop ratio they use the block step loop:
// it compares the last element of the next block of block_step_bytes of the
// long run and moves the whole block when that element goes first, and takes
// single steps otherwise. It reads the long run in order, as the plain loop
// does, and makes one comparison per block over runs of the long side.
inline constexpr std::size_t medium_size        {   32 };
inline constexpr std::size_t medium_gallop_ratio{  128 };
inline constexpr std::size_t large_gallop_ratio { 1024 };
inline constexpr std::size_t block_step_ratio   {   64 };
inline constexpr std::size_t block_step_bytes   {  256 };
// When the long run has at least block_step_prefetch_run_bytes, the block step
// loop prefetches the block block_step_prefetch_bytes ahead of the block that
// it compares. Merges of 64 byte elements in runs of 64 MiB took 1.14 to 1.16
// times the time of Boost.Move on Zen 5 with GCC without the prefetch, and
// 0.95 to 0.97 with it. Shorter runs do without: with the prefetch, merges of
// runs that fit the caches went from 0.89 to up to 1.24 times the time of
// Boost.Move on the P cores of Arrow Lake, and merges of runs of a few MiB
// from 0.88 to up to 1.14 times on its E cores.
inline constexpr std::size_t block_step_prefetch_bytes    { 4096 };
inline constexpr std::size_t block_step_prefetch_run_bytes{ std::size_t{ 8 } << 20 };

template <typename T>
inline constexpr std::size_t gallop_ratio_of
{
    sizeof( T ) <= branchless_size ? gallop_ratio        :
    sizeof( T ) <= medium_size     ? medium_gallop_ratio :
                                     large_gallop_ratio
};
// A comparator that compares through a call the compiler cannot inline: a
// pointer to a function, or a class that says so with a static member
// compares_through_a_call (psi::vm::erased_ref_predicate does). A comparison
// then costs more than the moves that galloping saves, so such merges gallop
// from call_gallop_ratio for elements of every size. Through a function
// pointer, merges of 1e6 16 byte elements with a 1% new run and a buffer of
// half of it took 1.3 times the time of Boost.Move on Zen 5 with the plain
// loop, and 0.4 galloping. With a 5% new run they took up to 1.4 times
// galloping from a ratio of 16 (Emerald Rapids, Arrow Lake), and 0.86 to 1.0
// from 48. (The loops without data dependent branches stay: for runs of
// similar lengths they were still up to twice as fast as the plain loop
// through a call.) Other comparators with state, such as the lambda that holds
// a reference to a comparator that is too large to pass by value, are
// inlined: taking them for calls made merges of 16 and 64 byte elements with
// new runs of 0.5% to 2% take 1.1 to 1.7 times the time of Boost.Move (Zen 5,
// Emerald Rapids, and Neoverse V2 with GCC), and 0.75 to 1.04 times with the
// loops of an inlined comparator.
template <typename Comparator>
inline constexpr bool calls_to_compare{ std::is_pointer_v<Comparator> || requires { requires Comparator::compares_through_a_call; } };
template <typename T, typename Comparator>
inline constexpr std::size_t gallop_ratio_for{ calls_to_compare<Comparator> ? call_gallop_ratio : gallop_ratio_of<T> };
template <typename T>
inline constexpr std::size_t block_step_size{ std::max<std::size_t>( 2, block_step_bytes / sizeof( T ) ) };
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
// A shorter run of up to floating_ratio times as many elements as the buffer
// holds (floating_ratio_large for elements larger than branchless_size) is
// merged with a floating run (see merge_right_floating) when the buffer holds
// at least floating_min_buffer elements. Against the block merge and the
// merge by rotations that it replaced, it took 0.6 to 0.75 of the time with a
// buffer of half the shorter run (64 byte elements, 1e5 and 1e6 random keys,
// 1% to 50% new runs; Zen 5 and Emerald Rapids), where those took up to 1.45
// times the time of Boost.Move. It moves each element of the longer run once
// and some elements of the shorter run many times, more of them the shorter
// the buffer: with a shorter run of 3 to 4 buffers, the floating run took 0.7
// to 0.8 of the time of the block merge for 16 and 64 byte elements, while
// for 4 byte elements it made a merge of 1e7 elements with a 0.1% new run 1.25
// times slower on Zen 5. Elements of up to branchless_size also keep the block
// merge for runs skewed enough to gallop: with a 1% new run in 1e7 elements
// and a buffer of half of it, the floating run took 1.46 times the time of the
// block merge on Zen 5 with Clang.
inline constexpr std::size_t floating_ratio      { 2 };
inline constexpr std::size_t floating_ratio_large{ 4 };
inline constexpr std::size_t floating_min_buffer { 16 };
// With fewer free places than this, the floating run takes single steps
// instead of a round of the merge loops (see merge_right_floating).
inline constexpr std::size_t floating_single_steps{ 16 };
// Longer runs use the block merge when the buffer holds at least
// block_merge_min_buffer elements and the left run makes at most max_blocks
// blocks. With still less buffer it was up to 4 times faster than the merge
// by rotations. The block order takes 4 bytes of stack per block, 16 KiB for
// 4096 blocks, which cover a left run of up to 1M elements of 64 bytes with
// the stack buffer alone.
inline constexpr std::size_t block_merge_min_buffer    {   16 };
inline constexpr std::size_t max_blocks                { 4096 };
// The block merge gallops after at most this many single steps of a merge
// loop. Runs of equal keys then move at once: with 64 distinct keys the merge
// became 5 times faster; on random keys the gallops cost nothing measurable at
// 256 steps and up to 10% at 64 steps.
inline constexpr std::size_t block_merge_round     {  256 };

// The merge loops gallop over runs in the input: the galloping mode of
// CPython's list sort. The loop without data dependent branches takes its
// steps in chunks, and a chunk that took all of its elements from one run
// starts the galloping. The plain loop starts it when a run of at least a
// chunk of elements of the run in place has ended. Neither loop counts wins
// in its single steps. The galloping goes on, both runs in turn, while each
// pair of gallops moves at least a chunk of elements. The chunk is four times
// as long as the expected run of the longer side on random keys (the run
// length ratio plus one), and at least run_chunk_min steps, so that on random
// keys a run of the longer side reaches a chunk with a probability of about
// 2% (e^-4). The plain loop of elements larger than branchless_size has an
// inner loop over the elements of the run in place (see merge_forwards) and
// checks the length of the run after it, once per element of the buffered
// run; the single loop of smaller elements checks it in the same place. The
// block merge (see merge_into_free_space) checks the runs of both sides.
inline constexpr std::size_t run_chunk_min{ 8 };
constexpr std::ptrdiff_t run_chunk( std::size_t const ratio ) noexcept
{
    return static_cast<std::ptrdiff_t>( std::max( run_chunk_min, 4 * ( ratio + 1 ) ) );
}

// The block length of the block merge: the buffer length, shorter by one
// cache line (64 bytes, at least one element) when the blocks would span a
// multiple of 512 bytes. Blocks move between slots at distances of whole
// blocks. With blocks of 16 KiB (the stack buffer) every such distance is a
// multiple of 4 KiB, and glibc's memmove then copies backwards (it does so
// whenever the distance modulo 4 KiB is below 256 bytes, against 4K
// aliasing); its backward loop ran 1.1 to 1.3 times slower on AMD Zen 5 for
// blocks that are not in the cache. With one cache line less, one block
// distance in sixteen falls into that range, and the blocks keep the cache
// line alignment of the buffer: with one element less, merges of 1e6 16 byte
// elements with many equal keys and the stack buffer took 1.15 to 1.2 times
// as long, as they move most of their data as whole blocks.
template <typename T>
std::size_t block_length( std::size_t const bufferSize ) noexcept
{
    constexpr std::size_t line{ std::max<std::size_t>( 1, 64 / sizeof( T ) ) };
    return bufferSize - ( ( bufferSize * sizeof( T ) ) % 512 == 0 ? line : 0 );
}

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

// The binary search that ends a gallop: the first position p in [first, last)
// for which comp( *p, key ) does not hold or, when upper, for which
// comp( key, *p ) holds. Ranges of up to bisect_select_size elements are
// halved with a select instead of a branch. The branches of a binary search
// mispredict about half of its steps on keys in runs or clusters, where
// galloping is frequent: there merges of 4 byte keys took 0.83 to 0.95 times
// as long with the selects (Zen 5, GCC and Clang). Longer ranges keep the
// search with branches, whose dependent loads overlap. The select loses where
// the branches predict well: with selects up to 64 elements, merges of keys
// in runs took 0.61 to 0.75 times as long, but merges of 4 byte keys with a 1%
// new run that overlaps only the end of the other run took 1.02 to 1.04 times
// as long with GCC, and of random 4 byte keys with a 1% new run 1.03 times as
// long with Clang.
inline constexpr std::size_t bisect_select_size{ 32 };
template <bool upper, typename T, typename Comparator>
T * bisect( T * first, T * const last, T const & key, Comparator & comp ) noexcept
{
    auto size{ static_cast<std::size_t>( last - first ) };
    if ( size > bisect_select_size ) {
        if constexpr ( upper ) return std::upper_bound( first, last, key, comp );
        else                   return std::lower_bound( first, last, key, comp );
    }
    if ( !size )
        return first;
    while ( size > 1 ) {
        std::size_t const half{ size / 2 };
        bool const before{ upper ? !comp( key, first[ half ] ) : comp( first[ half ], key ) };
        first += PSI_VM_DETAIL_MERGE_UNPREDICTABLE( before ) ? half : 0;
        size  -= half;
    }
    return first + ( upper ? !comp( key, *first ) : comp( *first, key ) );
}

// The first position p in [first, last) for which comp( *p, key ) does not
// hold or, when upper, for which comp( key, *p ) holds, searched from first.
template <bool upper, typename T, typename Comparator>
T * gallop( T * const first, T * const last, T const & key, Comparator & comp ) noexcept
{
    auto const size{ static_cast<std::size_t>( last - first ) };
    std::size_t lo    { 0 };
    std::size_t hi    { 1 };
    std::size_t stride{ 1 };
    while ( hi < size && ( upper ? !comp( key, first[ hi - 1 ] ) : comp( first[ hi - 1 ], key ) ) ) {
        lo      = hi;
        stride  = std::min( 2 * stride, gallop_max_stride<T> );
        hi     += stride;
    }
    // The element whose comparison ended the doubling is not searched again:
    // the position is in front of it.
    hi = hi < size ? hi - 1 : size;
    prefetch_range( first + lo, first + hi );
    if constexpr ( upper ) return bisect<true >( first + lo, first + hi, key, comp );
    else                   return bisect<false>( first + lo, first + hi, key, comp );
}

// The first position p in [first, last) for which comp( key, *p ) holds or,
// when not upper, for which comp( *p, key ) does not hold, searched backwards
// from last.
template <bool upper, typename T, typename Comparator>
T * gallop_back( T * const first, T * const last, T const & key, Comparator & comp ) noexcept
{
    auto const size{ static_cast<std::size_t>( last - first ) };
    std::size_t lo    { 0 };
    std::size_t hi    { 1 };
    std::size_t stride{ 1 };
    while ( hi < size && ( upper ? comp( key, last[ -static_cast<std::ptrdiff_t>( hi ) ] ) : !comp( last[ -static_cast<std::ptrdiff_t>( hi ) ], key ) ) ) {
        lo      = hi;
        stride  = std::min( 2 * stride, gallop_max_stride<T> );
        hi     += stride;
    }
    // The element whose comparison ended the doubling is not searched again:
    // the position is behind it.
    hi = hi < size ? hi - 1 : size;
    prefetch_range( last - hi, last - lo );
    if constexpr ( upper ) return bisect<true >( last - hi, last - lo, key, comp );
    else                   return bisect<false>( last - hi, last - lo, key, comp );
}

// Swaps [first, last) with the range at other. Trivially copyable elements
// are swapped as bytes: Clang copied each element of 64 bytes through a slot
// on the stack, and depending on the code layout that made the rotations
// below up to 4 times slower.
template <typename T>
void swap_ranges( T * const first, T * const last, T * const other ) noexcept
{
    if constexpr ( std::is_trivially_copyable_v<T> ) {
        auto * const bytes{ reinterpret_cast<unsigned char *>( first ) };
        std::swap_ranges( bytes, bytes + static_cast<std::size_t>( last - first ) * sizeof( T ), reinterpret_cast<unsigned char *>( other ) );
    } else {
        std::swap_ranges( first, last, other );
    }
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
            swap_ranges( first, middle, middle );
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
            swap_ranges( middle - right, middle, middle );
            last    = middle;
            middle -= right;
            left   -= right;
        }
    }
    return result;
}

// Moves the size elements at first to out, the first element first, or the
// last element first when backwards (the order that is safe when out is
// behind first, or in front of it). The copies are spelled out one by one,
// so that no block becomes a call to memmove: with a library call per block
// the block step loop was up to 1.4 times slower on the E cores of Arrow Lake.
template <std::size_t size, bool backwards, typename T>
PSI_VM_DETAIL_MERGE_INLINE void move_block( T * const first, T * const out ) noexcept
{
    [ & ]<std::size_t... index>( std::index_sequence<index...> ) noexcept {
        ( ( out[ backwards ? size - 1 - index : index ] = std::move( first[ backwards ? size - 1 - index : index ] ) ), ... );
    }( std::make_index_sequence<size>{} );
}

// Moves [first, last) to the range that ends at out, behind it, and returns
// the start of that range. On Windows, elements larger than medium_size move
// in blocks of block_step_size elements when the ranges overlap: the
// Microsoft C runtime copies overlapping ranges backwards with 16 byte SSE
// moves only, while it copies forwards with 32 byte AVX moves or rep movsb.
// Merges of 64 byte elements with a right run of 0.01 % galloped in 1.01 to
// 1.10 times the time of Boost.Move with that copy, and in 0.82 to 0.89 times
// with the blocks (P cores of Arrow Lake, Clang and MSVC). Elements of 16
// bytes keep the library copy: MSVC's code for their blocks made such merges
// of 1e3 to 1e4 elements twice as slow.
template <typename T>
T * move_backward_bulk( T * const first, T * last, T * out ) noexcept
{
#if defined( _WIN32 )
    if constexpr ( std::is_trivially_copyable_v<T> && sizeof( T ) > medium_size ) {
        if ( out - last < last - first ) {
            constexpr std::size_t block{ block_step_size<T> };
            while ( static_cast<std::size_t>( last - first ) >= block ) {
                last -= block;
                out  -= block;
                move_block<block, true>( last, out );
            }
            while ( last != first )
                *--out = std::move( *--last );
            return out;
        }
    }
#endif
    return std::move_backward( first, last, out );
}

// The loop of a merge, chosen by the run length ratio (see gallop_ratio):
// galloping, the block step loop of elements larger than branchless_size (see
// block_step_ratio), the plain loop, the loop without data dependent branches,
// and for elements larger than branchless_size with runs of similar lengths a
// plain loop whose two branches differ (see merge_forwards).
enum class merge_loop { gallop, block_step, plain, branchless, similar };

template <typename T>
inline constexpr bool gallops_over_runs{ sizeof( T ) <= branchless_size };
// Whether a merge of elements of type T can use the loop without data
// dependent branches. The loops that a type cannot use are not compiled for it.
template <typename T>
inline constexpr bool uses_branchless{ sizeof( T ) <= branchless_size || branchless_similar_large_elements };

template <typename T, typename Comparator>
constexpr merge_loop loop_of( std::size_t const ratio ) noexcept
{
    return
        ratio >= gallop_ratio_for<T, Comparator>                ? merge_loop::gallop     :
        !gallops_over_runs<T> && ratio >= block_step_ratio      ? merge_loop::block_step :
        ratio >= branchless_ratio                               ? merge_loop::plain      :
        uses_branchless<T>                                      ? merge_loop::branchless :
                                                                  merge_loop::similar;
}

// With Clang, the floating run of elements larger than branchless_size uses
// the loop of similar runs where the buffered merges use the plain loop. The
// floating run does not gallop over runs, and the plain loop still counts the
// length of runs: merges of 16 byte keys with 64 distinct keys, a 10% new run
// and a buffer of half of it took 1.06 to 1.08 times as long with the plain
// loop as with the loop of similar runs (Zen 5; on Zen 4 the plain loop took
// 12% more instructions and left 12 times as many dispatch slots empty in the
// frontend). At the ratios of the block step loop the
// floating run keeps the plain loop: there the loop of similar runs made
// merges of 64 byte elements with a 99% new run 1.03 to 1.06 times slower.
// So does a comparator that calls (see calls_to_compare): through a pointer
// to a function, the merge of 16 byte keys with a 10% new run and a buffer of
// half of it took 1.18 times as long with the loop of similar runs. GCC keeps
// the plain loop: its shape of the loop of similar runs (see forwards_loop)
// made merges of 16 byte keys with a 10% new run 1.12 to 1.14 times slower at
// the ratios of the floating run.
#if defined( __clang__ )
template <typename T, typename Comparator>
inline constexpr bool floating_similar{ !gallops_over_runs<T> && !calls_to_compare<Comparator> };
#else
template <typename T, typename Comparator>
inline constexpr bool floating_similar{ false };
#endif

// The loop of the floating run: no block steps (see merge_right_floating).
template <typename T, typename Comparator>
constexpr merge_loop floating_loop_of( std::size_t const ratio ) noexcept
{
    merge_loop const loop{ loop_of<T, Comparator>( ratio ) };
    if ( loop == merge_loop::block_step )
        return merge_loop::plain;
    if ( loop == merge_loop::plain && floating_similar<T, Comparator> )
        return merge_loop::similar;
    return loop;
}

// The shape of the loop of similar runs (see forwards_loop): an inner loop
// over the run that does not run out (Clang, and GCC with a comparator that
// calls), or an inner loop over each run (GCC).
#if defined( __clang__ )
template <typename Comparator>
inline constexpr bool similar_inner_loop_over_one_run{ true };
#else
template <typename Comparator>
inline constexpr bool similar_inner_loop_over_one_run{ calls_to_compare<Comparator> };
#endif

// The positions of a merge loop. The loops keep their positions in local
// variables and the galloping returns them by value: a lambda that captured
// the positions by reference made Clang load and store them through memory in
// every step.
template <typename T>
struct positions { T * left; T * right; T * out; };

// The merge loops of the buffered merges and of the floating run, and their
// galloping mode (see run_chunk). Forwards: the left run, [left, leftEnd), and
// the right run, [right, last), into out, equal elements of the left run
// first, until the right run runs out. The left run does not run out before
// (the caller makes sure that an element of it is greater than every right
// element), so only the steps that take a right element check for the end.
template <typename T, typename Comparator>
positions<T> gallop_forwards( T * left, T * const leftEnd, T * right, T * const last, T * out, Comparator & comp, std::ptrdiff_t const chunk ) noexcept
{
    for ( ;; ) {
        T * const rightEnd{ gallop<false>( right, last, *left, comp ) };
        out = std::move( right, rightEnd, out );
        auto moved{ rightEnd - right };
        right = rightEnd;
        if ( right == last )
            break;
        T * const runEnd{ gallop<true>( left, leftEnd, *right, comp ) };
        out    = std::move( left, runEnd, out );
        moved += runEnd - left;
        left   = runEnd;
        if ( moved < chunk )
            break;
    }
    return { left, right, out };
}

// The loop without data dependent branches takes its steps in chunks and
// gallops after a chunk that took all of its elements from one run. The plain
// loop gallops when a run of at least a chunk of elements of the right run has
// ended, expecting more such runs: only the steps that take a left element
// look at the length of the run, so the steps of the right run cost nothing
// more, while chunks would cost a mispredicted loop exit per chunk.
// The buffered merges and the floating run share one copy of each loop per
// direction: inlined into each of them, GCC compiled the loops four times.
// For elements larger than branchless_size each loop is a function of its
// own: in one function with all of them, GCC made the floating run of 64 byte
// elements up to 2 times slower and of 16 byte keys with runs or clusters 1.14
// to 1.2 times slower. Smaller elements have one function with their three
// loops, which is less code and as fast.
template <merge_loop loop, typename T, typename Comparator>
PSI_VM_DETAIL_MERGE_INLINE positions<T> forwards_loop( T * left, T * const leftEnd, T * right, T * const last, T * out, Comparator & comp, std::ptrdiff_t const chunk ) noexcept
{
    if constexpr ( loop == merge_loop::gallop ) {
        for ( ;; ) {
            // the right elements that are less than the next left element
            T * const rightEnd{ gallop<false>( right, last, *left, comp ) };
            out   = std::move( right, rightEnd, out );
            right = rightEnd;
            if ( right == last )
                break;
            *out++ = std::move( *left++ );
        }
    } else if constexpr ( loop == merge_loop::branchless ) {
        while ( right != last ) {
            T * const chunkRight{ right };
            auto steps{ std::min( chunk, last - right ) };
            for ( ; steps; --steps ) {
                bool const takeRight{ comp( *right, *left ) };
                T * const source{ PSI_VM_DETAIL_MERGE_UNPREDICTABLE( takeRight ) ? right : left };
                right += takeRight;
                left  += !takeRight;
                *out++ = std::move( *source );
            }
            if ( right - chunkRight == chunk || right == chunkRight ) {
                auto const p{ gallop_forwards( left, leftEnd, right, last, out, comp, chunk ) };
                left = p.left; right = p.right; out = p.out;
            }
        }
    } else if constexpr ( loop == merge_loop::block_step ) {
        // Compares the last element of the next block of the right run and
        // moves the whole block when that element goes first, and takes single
        // steps otherwise. It reads the right run in order, as the plain loop
        // does, and makes one comparison per block over runs of the right run.
        constexpr std::size_t block   { block_step_size<T> };
        constexpr std::size_t distance{ block_step_prefetch_bytes / sizeof( T ) };
        bool const prefetching{ static_cast<std::size_t>( last - right ) * sizeof( T ) >= block_step_prefetch_run_bytes };
        for ( ;; ) {
            if ( prefetching && static_cast<std::size_t>( last - right ) >= distance + block )
                prefetch_range( right + distance, right + distance + block );
            if ( static_cast<std::size_t>( last - right ) >= block && comp( right[ block - 1 ], *left ) ) {
                move_block<block, false>( right, out );
                right += block;
                out   += block;
                continue;
            }
            while ( right != last && comp( *right, *left ) )
                *out++ = std::move( *right++ );
            if ( right == last )
                break;
            *out++ = std::move( *left++ );
        }
    } else if constexpr ( loop == merge_loop::similar ) {
        // Runs of similar lengths of elements larger than branchless_size: a
        // loop with branches that checks the end of only the run that runs
        // out. On random keys it took 0.9 to 0.95 of the time of the plain
        // loop below, which also counts the length of runs (Zen 5, Clang and
        // GCC). Each path through the loop should end in a single taken
        // branch, as the processor fetches fewer instructions per cycle
        // across taken branches. Written as one loop with an if, GCC gave one
        // of the two paths a jump forwards and a jump back per element, and
        // merges of 16 byte keys with many equal keys or with runs took 1.06
        // to 1.13 times as long (Zen 5; on Zen 4 the frontend left 20 times
        // as many dispatch slots empty). GCC needs an inner loop over each
        // run for one taken branch per element. Clang gets it with an inner
        // loop over the run that does not run out, and with an inner loop
        // over each run it merged random keys 1.03 to 1.04 times slower.
        // Through a comparator that calls, GCC also gets the inner loop over
        // the run that does not run out: with an inner loop over each run,
        // merges of 16 byte keys with a 50% new run through a pointer to a
        // function took 1.03 to 1.06 times as long as with one loop with an
        // if, and 0.97 to 0.99 times with the inner loop over one run.
        if constexpr ( similar_inner_loop_over_one_run<Comparator> ) {
            for ( ;; ) {
                while ( !comp( *right, *left ) )
                    *out++ = std::move( *left++ );
                *out++ = std::move( *right++ );
                if ( right == last )
                    break;
            }
        } else {
            for ( ;; ) {
                while ( comp( *right, *left ) ) {
                    *out++ = std::move( *right++ );
                    if ( right == last )
                        return { left, right, out };
                }
                do
                    *out++ = std::move( *left++ );
                while ( !comp( *right, *left ) );
            }
        }
    } else if constexpr ( gallops_over_runs<T> ) {
        T * runStart{ right };
        while ( right != last ) {
            if ( comp( *right, *left ) ) [[ likely ]] {
                *out++ = std::move( *right++ );
            } else if ( right - runStart < chunk ) [[ likely ]] {
                *out++ = std::move( *left++ );
                runStart = right;
            } else {
                auto const p{ gallop_forwards( left, leftEnd, right, last, out, comp, chunk ) };
                left = p.left; right = p.right; out = p.out;
                runStart = right;
            }
        }
    } else {
        // Elements larger than branchless_size: an inner loop over the
        // elements of the run in place that go first, which cannot become a
        // loop of selects. Clang turned the single loop above into one without
        // branches on AArch64, which waits for each comparison: merges of run
        // structured, clustered and duplicate heavy 16 and 64 byte keys took
        // 1.2 to 2.6 times the time of Boost.Move on Neoverse V2 with Clang,
        // and 0.7 to 1.0 times with the inner loop. The loop gallops after a
        // run of a chunk of elements of the run in place.
        T * runStart{ right };
        while ( right != last ) {
            while ( comp( *right, *left ) ) {
                *out++ = std::move( *right++ );
                if ( right == last )
                    break;
            }
            if ( right == last )
                break;
            if ( right - runStart >= chunk ) {
                auto const p{ gallop_forwards( left, leftEnd, right, last, out, comp, chunk ) };
                left = p.left; right = p.right; out = p.out;
                runStart = right;
                continue;
            }
            *out++ = std::move( *left++ );
            runStart = right;
        }
    }
    return { left, right, out };
}
template <merge_loop loop, typename T, typename Comparator>
PSI_VM_DETAIL_MERGE_NOINLINE positions<T> merge_forwards_of( T * left, T * const leftEnd, T * right, T * const last, T * out, Comparator & comp, std::ptrdiff_t const chunk ) noexcept
{
    return forwards_loop<loop>( left, leftEnd, right, last, out, comp, chunk );
}
template <typename T, typename Comparator>
PSI_VM_DETAIL_MERGE_NOINLINE positions<T> merge_forwards_small( T * left, T * const leftEnd, T * right, T * const last, T * out, Comparator & comp, merge_loop const loop, std::ptrdiff_t const chunk ) noexcept
{
    switch ( loop ) {
        case merge_loop::gallop    : return forwards_loop<merge_loop::gallop    >( left, leftEnd, right, last, out, comp, chunk );
        case merge_loop::branchless: return forwards_loop<merge_loop::branchless>( left, leftEnd, right, last, out, comp, chunk );
        default                    : return forwards_loop<merge_loop::plain     >( left, leftEnd, right, last, out, comp, chunk );
    }
}
template <typename T, typename Comparator>
PSI_VM_DETAIL_MERGE_INLINE positions<T> merge_forwards( T * left, T * const leftEnd, T * right, T * const last, T * out, Comparator & comp, merge_loop const loop, std::ptrdiff_t const chunk ) noexcept
{
    if constexpr ( gallops_over_runs<T> ) {
        return merge_forwards_small( left, leftEnd, right, last, out, comp, loop, chunk );
    } else {
        switch ( loop ) {
            case merge_loop::gallop    : return merge_forwards_of<merge_loop::gallop    >( left, leftEnd, right, last, out, comp, chunk );
            case merge_loop::block_step: return merge_forwards_of<merge_loop::block_step>( left, leftEnd, right, last, out, comp, chunk );
            case merge_loop::branchless: if constexpr (  uses_branchless<T>                                     ) return merge_forwards_of<merge_loop::branchless>( left, leftEnd, right, last, out, comp, chunk ); break;
            case merge_loop::similar   : if constexpr ( !uses_branchless<T> || floating_similar<T, Comparator> ) return merge_forwards_of<merge_loop::similar   >( left, leftEnd, right, last, out, comp, chunk ); break;
            default: break;
        }
        return merge_forwards_of<merge_loop::plain>( left, leftEnd, right, last, out, comp, chunk );
    }
}

// Backwards, the mirror image: the left run, [first, left), and the right run,
// [rightBegin, right), into the range that ends at out, until the left run
// runs out. The right run does not run out before.
template <typename T, typename Comparator>
positions<T> gallop_backwards( T * const first, T * left, T * const rightBegin, T * right, T * out, Comparator & comp, std::ptrdiff_t const chunk ) noexcept
{
    for ( ;; ) {
        T * const leftBegin{ gallop_back<true>( first, left, right[ -1 ], comp ) };
        out = move_backward_bulk( leftBegin, left, out );
        auto moved{ left - leftBegin };
        left = leftBegin;
        if ( left == first )
            break;
        T * const runBegin{ gallop_back<false>( rightBegin, right, left[ -1 ], comp ) };
        out    = std::move_backward( runBegin, right, out );
        moved += right - runBegin;
        right  = runBegin;
        if ( moved < chunk )
            break;
    }
    return { left, right, out };
}

template <merge_loop loop, typename T, typename Comparator>
PSI_VM_DETAIL_MERGE_INLINE positions<T> backwards_loop( T * const first, T * left, T * const rightBegin, T * right, T * out, Comparator & comp, std::ptrdiff_t const chunk ) noexcept
{
    if constexpr ( loop == merge_loop::gallop ) {
        for ( ;; ) {
            // the left elements that are greater than the last right element
            T * const leftBegin{ gallop_back<true>( first, left, right[ -1 ], comp ) };
            out  = move_backward_bulk( leftBegin, left, out );
            left = leftBegin;
            if ( left == first )
                break;
            *--out = std::move( *--right );
        }
    } else if constexpr ( loop == merge_loop::branchless ) {
        while ( left != first ) {
            T * const chunkLeft{ left };
            auto steps{ std::min( chunk, left - first ) };
            for ( ; steps; --steps ) {
                bool const takeLeft{ comp( right[ -1 ], left[ -1 ] ) };
                T * const source{ PSI_VM_DETAIL_MERGE_UNPREDICTABLE( takeLeft ) ? left - 1 : right - 1 };
                left  -= takeLeft;
                right -= !takeLeft;
                *--out = std::move( *source );
            }
            if ( chunkLeft - left == chunk || left == chunkLeft ) {
                auto const p{ gallop_backwards( first, left, rightBegin, right, out, comp, chunk ) };
                left = p.left; right = p.right; out = p.out;
            }
        }
    } else if constexpr ( loop == merge_loop::block_step ) {
        constexpr std::size_t block   { block_step_size<T> };
        constexpr std::size_t distance{ block_step_prefetch_bytes / sizeof( T ) };
        bool const prefetching{ static_cast<std::size_t>( left - first ) * sizeof( T ) >= block_step_prefetch_run_bytes };
        for ( ;; ) {
            if ( prefetching && static_cast<std::size_t>( left - first ) >= distance + block )
                prefetch_range( left - distance - block, left - distance );
            if ( static_cast<std::size_t>( left - first ) >= block && comp( right[ -1 ], left[ -static_cast<std::ptrdiff_t>( block ) ] ) ) {
                left -= block;
                out  -= block;
                move_block<block, true>( left, out );
                continue;
            }
            while ( left != first && comp( right[ -1 ], left[ -1 ] ) )
                *--out = std::move( *--left );
            if ( left == first )
                break;
            *--out = std::move( *--right );
        }
    } else if constexpr ( loop == merge_loop::similar ) {
        if constexpr ( similar_inner_loop_over_one_run<Comparator> ) {
            for ( ;; ) {
                while ( !comp( right[ -1 ], left[ -1 ] ) )
                    *--out = std::move( *--right );
                *--out = std::move( *--left );
                if ( left == first )
                    break;
            }
        } else {
            for ( ;; ) {
                while ( comp( right[ -1 ], left[ -1 ] ) ) {
                    *--out = std::move( *--left );
                    if ( left == first )
                        return { left, right, out };
                }
                do
                    *--out = std::move( *--right );
                while ( !comp( right[ -1 ], left[ -1 ] ) );
            }
        }
    } else if constexpr ( gallops_over_runs<T> ) {
        T * runStart{ left };
        while ( left != first ) {
            if ( comp( right[ -1 ], left[ -1 ] ) ) [[ likely ]] {
                *--out = std::move( *--left );
            } else if ( runStart - left < chunk ) [[ likely ]] {
                *--out = std::move( *--right );
                runStart = left;
            } else {
                auto const p{ gallop_backwards( first, left, rightBegin, right, out, comp, chunk ) };
                left = p.left; right = p.right; out = p.out;
                runStart = left;
            }
        }
    } else {
        T * runStart{ left };
        while ( left != first ) {
            while ( comp( right[ -1 ], left[ -1 ] ) ) {
                *--out = std::move( *--left );
                if ( left == first )
                    break;
            }
            if ( left == first )
                break;
            if ( runStart - left >= chunk ) {
                auto const p{ gallop_backwards( first, left, rightBegin, right, out, comp, chunk ) };
                left = p.left; right = p.right; out = p.out;
                runStart = left;
                continue;
            }
            *--out = std::move( *--right );
            runStart = left;
        }
    }
    return { left, right, out };
}
template <merge_loop loop, typename T, typename Comparator>
PSI_VM_DETAIL_MERGE_NOINLINE positions<T> merge_backwards_of( T * const first, T * left, T * const rightBegin, T * right, T * out, Comparator & comp, std::ptrdiff_t const chunk ) noexcept
{
    return backwards_loop<loop>( first, left, rightBegin, right, out, comp, chunk );
}
template <typename T, typename Comparator>
PSI_VM_DETAIL_MERGE_NOINLINE positions<T> merge_backwards_small( T * const first, T * left, T * const rightBegin, T * right, T * out, Comparator & comp, merge_loop const loop, std::ptrdiff_t const chunk ) noexcept
{
    switch ( loop ) {
        case merge_loop::gallop    : return backwards_loop<merge_loop::gallop    >( first, left, rightBegin, right, out, comp, chunk );
        case merge_loop::branchless: return backwards_loop<merge_loop::branchless>( first, left, rightBegin, right, out, comp, chunk );
        default                    : return backwards_loop<merge_loop::plain     >( first, left, rightBegin, right, out, comp, chunk );
    }
}
template <typename T, typename Comparator>
PSI_VM_DETAIL_MERGE_INLINE positions<T> merge_backwards( T * const first, T * left, T * const rightBegin, T * right, T * out, Comparator & comp, merge_loop const loop, std::ptrdiff_t const chunk ) noexcept
{
    if constexpr ( gallops_over_runs<T> ) {
        return merge_backwards_small( first, left, rightBegin, right, out, comp, loop, chunk );
    } else {
        switch ( loop ) {
            case merge_loop::gallop    : return merge_backwards_of<merge_loop::gallop    >( first, left, rightBegin, right, out, comp, chunk );
            case merge_loop::block_step: return merge_backwards_of<merge_loop::block_step>( first, left, rightBegin, right, out, comp, chunk );
            case merge_loop::branchless: if constexpr (  uses_branchless<T>                                     ) return merge_backwards_of<merge_loop::branchless>( first, left, rightBegin, right, out, comp, chunk ); break;
            case merge_loop::similar   : if constexpr ( !uses_branchless<T> || floating_similar<T, Comparator> ) return merge_backwards_of<merge_loop::similar   >( first, left, rightBegin, right, out, comp, chunk ); break;
            default: break;
        }
        return merge_backwards_of<merge_loop::plain>( first, left, rightBegin, right, out, comp, chunk );
    }
}

// Merges a left run that fits the buffer: the left run moves to the buffer and
// the merge runs forwards. The caller trimmed the runs, so the last element of
// the left run is greater than every element of the right run, and the right
// run always runs out first.
template <typename T, typename Comparator>
PSI_VM_DETAIL_MERGE_INLINE void merge_left_buffered( T * const first, T * const middle, T * const last, Comparator & comp, T * const buffer ) noexcept
{
    auto const ratio{ static_cast<std::size_t>( last - middle ) / static_cast<std::size_t>( middle - first ) };
    T * const bufferEnd{ std::uninitialized_move( first, middle, buffer ) };
    auto const p{ merge_forwards( buffer, bufferEnd, middle, last, first, comp, loop_of<T, Comparator>( ratio ), run_chunk( ratio ) ) };
    std::move( p.left, bufferEnd, p.out );
    std::destroy( buffer, bufferEnd );
}

// Merges a right run that fits the buffer: the right run moves to the buffer
// and the merge runs backwards. The caller trimmed the runs, so the first
// element of the right run is less than every element of the left run, and the
// left run always runs out first.
template <typename T, typename Comparator>
PSI_VM_DETAIL_MERGE_INLINE void merge_right_buffered( T * const first, T * const middle, T * const last, Comparator & comp, T * const buffer ) noexcept
{
    auto const ratio{ static_cast<std::size_t>( middle - first ) / static_cast<std::size_t>( last - middle ) };
    T * const bufferEnd{ std::uninitialized_move( middle, last, buffer ) };
    auto const p{ merge_backwards( first, middle, buffer, bufferEnd, last, comp, loop_of<T, Comparator>( ratio ), run_chunk( ratio ) ) };
    std::move_backward( buffer, p.right, p.out );
    std::destroy( buffer, bufferEnd );
}

// The merges with a floating run, for a shorter run that is longer than the
// buffer but not much longer. Backwards (the right run is the shorter one):
// the merge fills [o, last) from the back as the buffered merge does, and the
// buffer holds the greatest elements of the right run that are not merged
// yet, in a ring. The other elements of the right run wait in place, in
// [p, p + x), anywhere between the rest of the left run, [first, l), and o.
// Before a step that takes an element from the left run or from the ring
// needs a free place in front of o, the greatest elements in place move to the
// front of the ring; when the ring is full, the elements in place move down to
// the rest of the left run, which frees as many places as the ring holds. Each
// left element thus moves once, as in a merge with a buffer as long as the
// right run, and each right element at most twice, plus the moves down. With
// runs of similar lengths and a buffer of half the shorter run, the ring
// holds what is needed and almost nothing moves down.
// The merge runs in rounds of the loops of the buffered merges, which check
// only the end of the run that runs out first. A round takes a part of the
// other run and a piece of the ring whose sizes together fit the free places,
// so that the output stays in front of the elements that wait in place. The
// part of the other run gets the share of the free places that the run length
// ratio gives it, and the piece of the ring twice the share the ratio expects
// it to use. One comparison checks that the ring piece cannot run out: its
// least element goes in front of the least element of the part. When it does
// not (equal keys, or more ring elements than expected), a search of the ring
// finds where the part begins in it, and the part is halved until the round
// fits. With fewer than floating_single_steps free places, the floating run
// takes single steps instead: a round costs a call and a check of the ring,
// and merges of 64 byte elements with little scratch space made most of
// their rounds with one or two free places. The floating run of elements
// larger than branchless_size neither gallops over runs nor uses the block
// step loop: with them, merges of run structured 16 byte keys with a 10% new
// run and a buffer of half of it took 1.15 to 1.2 times as long.
template <typename T, typename Comparator>
PSI_VM_DETAIL_MERGE_NOINLINE void merge_right_floating( T * const first, T * const middle, T * const last, Comparator & comp, T * const buffer, std::size_t const capacity ) noexcept
{
    auto const ratio{ static_cast<std::size_t>( middle - first ) / static_cast<std::size_t>( last - middle ) };
    merge_loop     const loop { floating_loop_of<T, Comparator>( ratio ) };
    std::ptrdiff_t const chunk{ gallops_over_runs<T> ? run_chunk( ratio ) : PTRDIFF_MAX };
    // The ring holds the slots [head, head + count) modulo capacity. Slots
    // fill downwards from the end of the buffer, so [capacity - built,
    // capacity) hold objects and the slots below are raw storage.
    std::size_t head { 0 };
    std::size_t count{ 0 };
    std::size_t built{ 0 };
    T * l{ middle };
    T * p{ middle };
    auto x{ static_cast<std::size_t>( last - middle ) };
    T * o{ last };
    auto const push{ [ & ]( std::size_t n ) noexcept {
        x -= n;
        T * source{ p + x + n };
        while ( n ) {
            std::size_t const end  { head ? head : capacity };
            std::size_t const piece{ std::min( n, end ) };
            std::size_t const begin{ end - piece };
            std::size_t const raw  { capacity - built };
            if ( begin < raw ) {
                std::size_t const rawEnd{ std::min( end, raw ) };
                std::uninitialized_move( source - piece, source - piece + ( rawEnd - begin ), buffer + begin );
                std::move( source - piece + ( rawEnd - begin ), source, buffer + rawEnd );
                built = capacity - begin;
            } else {
                std::move( source - piece, source, buffer + begin );
            }
            source -= piece;
            n      -= piece;
            count  += piece;
            head    = begin;
        }
    } };
    for ( ;; ) {
        if ( x && ( !count || o == p + x ) ) {
            if ( count < capacity ) {
                push( std::min( capacity - count, x ) );
            } else {
                std::move( p, p + x, l );
                p = l;
            }
        }
        if ( !count )
            break;
        // the back of the ring: the greatest elements, contiguous
        std::size_t end{ head + count };
        if ( end > capacity )
            end -= capacity;
        T * const ringBegin{ buffer + ( end - std::min( end, count ) ) };
        T * const ringEnd  { buffer + end };
        T *       r        { ringEnd };
        auto steps{ x ? static_cast<std::size_t>( o - ( p + x ) ) : static_cast<std::size_t>( -1 ) };
        while ( steps && l != first && r != ringBegin ) {
            T * const before{ o };
            if ( steps < floating_single_steps ) {
                if ( comp( r[ -1 ], l[ -1 ] ) ) *--o = std::move( *--l );
                else                            *--o = std::move( *--r );
                --steps;
                continue;
            }
            auto const ring{ static_cast<std::size_t>( r - ringBegin ) };
            auto budget{ std::max<std::size_t>( 1, std::min( static_cast<std::size_t>( l - first ), steps - std::min( steps - 1, 2 * ( steps / ( ratio + 2 ) ) + 1 ) ) ) };
            for ( ;; ) {
                // A round takes budget left elements and at most k ring
                // elements: the ring piece does not run out when its least
                // element goes in front of the least left element of the round.
                T * const  cap     { l - budget };
                auto const k       { std::min( steps - budget, ring ) };
                T *        piece   { r - k };
                T *        ringStop{ nullptr };
                if ( !k || !comp( *piece, *cap ) ) {
                    // A search finds the ring elements that go behind the
                    // least left element of the round.
                    ringStop = std::lower_bound( ringBegin, r, *cap, comp );
                    piece    = ringStop != ringBegin && budget + static_cast<std::size_t>( r - ringStop ) + 1 <= steps ? ringStop - 1 : nullptr;
                }
                if ( piece ) {
                    auto const q{ merge_backwards( cap, l, piece, r, o, comp, loop, chunk ) };
                    l = q.left; r = q.right; o = q.out;
                    break;
                }
                if ( budget == 1 ) {
                    // The greatest ring elements go behind the greatest left element.
                    auto const n{ std::min( static_cast<std::size_t>( r - ringStop ), steps ) };
                    if ( n ) {
                        o  = move_backward_bulk( r - n, r, o );
                        r -= n;
                    } else {
                        *--o = std::move( *--l );
                    }
                    break;
                }
                budget /= 2;
            }
            steps -= static_cast<std::size_t>( before - o );
        }
        count -= static_cast<std::size_t>( ringEnd - r );
        if ( l == first ) {
            // The rest of the right run goes in front: the elements in place,
            // then the ring.
            T * out{ p == first ? first + x : std::move( p, p + x, first ) };
            while ( count ) {
                std::size_t const piece{ std::min( count, capacity - head ) };
                out    = std::move( buffer + head, buffer + head + piece, out );
                count -= piece;
                head   = head + piece == capacity ? 0 : head + piece;
            }
            break;
        }
    }
    std::destroy( buffer + ( capacity - built ), buffer + capacity );
}

// Forwards (the left run is the shorter one), the mirror image: the merge
// fills [first, o) from the front, the ring holds the least elements of the
// left run that are not merged yet, the other ones wait in place in [p, p + x)
// between o and the rest of the right run, [r, last), and move up to the
// right run when the ring is full.
template <typename T, typename Comparator>
PSI_VM_DETAIL_MERGE_NOINLINE void merge_left_floating( T * const first, T * const middle, T * const last, Comparator & comp, T * const buffer, std::size_t const capacity ) noexcept
{
    auto const ratio{ static_cast<std::size_t>( last - middle ) / static_cast<std::size_t>( middle - first ) };
    merge_loop     const loop { floating_loop_of<T, Comparator>( ratio ) };
    std::ptrdiff_t const chunk{ gallops_over_runs<T> ? run_chunk( ratio ) : PTRDIFF_MAX };
    // The ring holds the slots [head, head + count) modulo capacity. Slots
    // fill upwards from the start of the buffer, so [0, built) hold objects.
    std::size_t head { 0 };
    std::size_t count{ 0 };
    std::size_t built{ 0 };
    T * r{ middle };
    T * p{ first };
    auto x{ static_cast<std::size_t>( middle - first ) };
    T * o{ first };
    auto const push{ [ & ]( std::size_t n ) noexcept {
        T * source{ p };
        p += n;
        x -= n;
        while ( n ) {
            std::size_t begin{ head + count };
            if ( begin >= capacity )
                begin -= capacity;
            std::size_t const piece{ std::min( n, capacity - begin ) };
            if ( begin + piece > built ) {
                std::size_t const rawBegin{ std::max( begin, built ) };
                std::move( source, source + ( rawBegin - begin ), buffer + begin );
                std::uninitialized_move( source + ( rawBegin - begin ), source + piece, buffer + rawBegin );
                built = begin + piece;
            } else {
                std::move( source, source + piece, buffer + begin );
            }
            source += piece;
            n      -= piece;
            count  += piece;
        }
    } };
    for ( ;; ) {
        if ( x && ( !count || o == p ) ) {
            if ( count < capacity ) {
                push( std::min( capacity - count, x ) );
            } else {
                std::move_backward( p, p + x, r );
                p = r - x;
            }
        }
        if ( !count )
            break;
        // the front of the ring: the least elements, contiguous
        T * const ringEnd{ buffer + head + std::min( count, capacity - head ) };
        T *       left   { buffer + head };
        auto steps{ x ? static_cast<std::size_t>( p - o ) : static_cast<std::size_t>( -1 ) };
        while ( steps && r != last && left != ringEnd ) {
            T * const before{ o };
            if ( steps < floating_single_steps ) {
                if ( comp( *r, *left ) ) *o++ = std::move( *r++ );
                else                     *o++ = std::move( *left++ );
                --steps;
                continue;
            }
            auto const ring{ static_cast<std::size_t>( ringEnd - left ) };
            auto budget{ std::max<std::size_t>( 1, std::min( static_cast<std::size_t>( last - r ), steps - std::min( steps - 1, 2 * ( steps / ( ratio + 2 ) ) + 1 ) ) ) };
            for ( ;; ) {
                // A round takes budget right elements and at most k ring
                // elements: the ring piece does not run out when its greatest
                // element goes behind the greatest right element of the round.
                T * const  cap     { r + budget };
                auto const k       { std::min( steps - budget, ring ) };
                T *        pieceEnd{ left + k };
                T *        ringStop{ nullptr };
                if ( !k || !comp( cap[ -1 ], pieceEnd[ -1 ] ) ) {
                    // A search finds the ring elements that go in front of
                    // the greatest right element of the round.
                    ringStop = std::upper_bound( left, ringEnd, cap[ -1 ], comp );
                    pieceEnd = ringStop != ringEnd && budget + static_cast<std::size_t>( ringStop - left ) + 1 <= steps ? ringStop + 1 : nullptr;
                }
                if ( pieceEnd ) {
                    auto const q{ merge_forwards( left, pieceEnd, r, cap, o, comp, loop, chunk ) };
                    left = q.left; r = q.right; o = q.out;
                    break;
                }
                if ( budget == 1 ) {
                    // The least ring elements go before the least right element.
                    auto const n{ std::min( static_cast<std::size_t>( ringStop - left ), steps ) };
                    if ( n ) {
                        o     = std::move( left, left + n, o );
                        left += n;
                    } else {
                        *o++ = std::move( *r++ );
                    }
                    break;
                }
                budget /= 2;
            }
            steps -= static_cast<std::size_t>( o - before );
        }
        auto const taken{ static_cast<std::size_t>( left - ( buffer + head ) ) };
        count -= taken;
        head  += taken;
        if ( head == capacity )
            head = 0;
        if ( r == last ) {
            // The rest of the left run goes behind: the ring, then the
            // elements in place.
            if ( p + x != last )
                std::move_backward( p, p + x, last );
            while ( count ) {
                std::size_t const piece{ std::min( count, capacity - head ) };
                o      = std::move( buffer + head, buffer + head + piece, o );
                count -= piece;
                head   = head + piece == capacity ? 0 : head + piece;
            }
            break;
        }
    }
    std::destroy( buffer, buffer + built );
}

inline bool similar_runs( std::size_t const a, std::size_t const b ) noexcept
{
    return std::max( a, b ) < std::min( a, b ) * both_ends_ratio;
}

// Merges two runs that both fit the buffer: both runs move to the buffer and
// the merge runs from both ends at once, into [first, last). Each step of the
// merge loop without data dependent branches waits for the comparison of the
// previous step, so a single loop runs at the latency of a load and a compare
// per element; the two ends are independent and overlap. A round makes n
// steps from each end, where n is half the length of the shorter remaining
// run: then neither end runs past its runs, so the loop needs no bounds
// checks, and neither end reads an element that the other end has already
// moved out. Equal elements of the left run go first at both ends.
template <typename T, typename Comparator>
PSI_VM_DETAIL_MERGE_INLINE void merge_both_buffered( T * const first, T * const middle, T * const last, Comparator & comp, T * const buffer ) noexcept
{
    T * const bufferEnd{ std::uninitialized_move( first, last, buffer ) };
    T * left     { buffer                };
    T * leftEnd  { buffer + ( middle - first ) };
    T * right    { leftEnd               };
    T * rightEnd { bufferEnd             };
    T * out      { first                 };
    T * outEnd   { last                  };
    for ( ;; ) {
        auto steps{ std::min( leftEnd - left, rightEnd - right ) / 2 };
        if ( !steps )
            break;
        for ( ; steps; --steps ) {
            bool const takeRight{ comp( *right, *left ) };
            T * const source{ PSI_VM_DETAIL_MERGE_UNPREDICTABLE( takeRight ) ? right : left };
            right += takeRight;
            left  += !takeRight;
            *out++ = std::move( *source );

            bool const takeLeft{ comp( rightEnd[ -1 ], leftEnd[ -1 ] ) };
            T * const sourceEnd{ PSI_VM_DETAIL_MERGE_UNPREDICTABLE( takeLeft ) ? leftEnd - 1 : rightEnd - 1 };
            leftEnd  -= takeLeft;
            rightEnd -= !takeLeft;
            *--outEnd = std::move( *sourceEnd );
        }
    }
    // At most one of the runs has one element left.
    if ( left != leftEnd && right != rightEnd ) {
        if ( leftEnd - left == 1 ) {
            T * const rightRun{ std::lower_bound( right, rightEnd, *left, comp ) };
            out    = std::move( right, rightRun, out );
            *out++ = std::move( *left++ );
            right  = rightRun;
        } else {
            T * const leftRun{ std::upper_bound( left, leftEnd, *right, comp ) };
            out    = std::move( left, leftRun, out );
            *out++ = std::move( *right++ );
            left   = leftRun;
        }
    }
    out = std::move( left , leftEnd , out );
    std::move( right, rightEnd, out );
    std::destroy( buffer, bufferEnd );
}

template <typename T, typename Comparator>
void merge( T * first, T * middle, T * last, Comparator & comp, T * buffer, std::size_t bufferSize ) noexcept;

// Merges the pending elements in the buffer with a block into the free space
// at out, which ends where the slot of the block that is being placed begins.
// Equal elements of the left run go first. When the block lies elsewhere than
// in that slot, each block element that leaves its place is replaced by the
// element of the slot at the same offset, so the block that held the slot
// moves into the place of the merged block. Stops when either side runs out
// and returns the first element of the block that is left.
template <bool blockFromLeft, typename T, typename Comparator>
T * merge_into_free_space( T * & pendingRef, T * const pendingEnd, T * block, T * const blockEnd, T * slot, T * out, Comparator & comp, merge_loop const loop, std::ptrdiff_t const chunk ) noexcept
{
    // A local copy: Clang kept the referenced pointer in memory when it did not
    // inline this function, and the store and reload of it in each step of the
    // merge loop made the block merge of 64 byte elements 1.2 times slower.
    T * pending{ pendingRef };
    auto const takeBlock{ [ & ]( T const & b, T const & p ) noexcept { return blockFromLeft ? !comp( p, b ) : comp( b, p ); } };
    bool const elsewhere{ block != slot };
    // Moves the block elements up to run to the output. The free space in
    // front of the slot is as large as the rest of the pending elements, so
    // the run moves in pieces of that size, each of which leaves the slot
    // before the output reaches it.
    auto const moveBlockRun{ [ & ]( T * const run ) noexcept {
        if ( !elsewhere ) {
            out   = std::move( block, run, out );
            block = run;
        }
        while ( block != run ) {
            auto const piece{ std::min( run - block, slot - out ) };
            out = std::move( block, block + piece, out );
            std::move( slot, slot + piece, block );
            slot  += piece;
            block += piece;
        }
    } };
    // Galloping finds the runs of either side that go before the next element
    // of the other side, and those runs move at once. Unless the run lengths
    // are skewed, single steps follow each pair of runs. For elements up to
    // branchless_size they come in rounds of at most as many steps as there
    // are pending elements, so the output stays in front of the slot elements
    // that the consumed block elements make room for, and those move after the
    // round. A pair of gallops that moved at least a chunk of elements skips
    // the single steps, and they end early on a run as the loops of the
    // buffered merges notice it (see run_chunk).
    while ( pending != pendingEnd && block != blockEnd ) {
        T * const blockBefore{ block };
        moveBlockRun( gallop<blockFromLeft>( block, blockEnd, *pending, comp ) );
        if ( block == blockEnd )
            break;
        T * const pendingRun{ gallop<!blockFromLeft>( pending, pendingEnd, *block, comp ) };
        out     = std::move( pending, pendingRun, out );
        auto const moved{ ( block - blockBefore ) + ( pendingRun - pending ) };
        pending = pendingRun;
        if ( loop == merge_loop::gallop || pending == pendingEnd || moved >= chunk )
            continue;
        if constexpr ( !gallops_over_runs<T> ) {
            // Elements larger than branchless_size: single steps without
            // rounds. Each block element that leaves its place is replaced at
            // once by the element of the slot at the same offset, so the free
            // space stays as large as the rest of the pending elements. The
            // steps stop at a run of a chunk of elements of either side, and
            // galloping takes over. With rounds, the gallops that began each
            // round, and the moves of the slot elements and of the runs that
            // they found, were about one library call per 16 elements in
            // merges of 1e5 64 byte elements with a 10% new run and a buffer of
            // sqrt(n) elements.
            auto const steps{ [ & ]<bool away>() noexcept {
                std::ptrdiff_t pendingSteps{ 0 };
                for ( ;; ) {
                    T * const runStart{ block };
                    while ( takeBlock( *block, *pending ) ) {
                        *out++ = std::move( *block );
                        if constexpr ( away )
                            *block = std::move( *slot++ );
                        if ( ++block == blockEnd )
                            return;
                    }
                    if ( block - runStart >= chunk )
                        return;
                    pendingSteps = block == runStart ? pendingSteps + 1 : 1;
                    *out++ = std::move( *pending++ );
                    if ( pending == pendingEnd || pendingSteps >= chunk )
                        return;
                }
            } };
            if ( elsewhere ) steps.template operator()<true >();
            else             steps.template operator()<false>();
            continue;
        }
        T * const start{ block };
        auto steps{ std::min( { pendingEnd - pending, blockEnd - block, static_cast<std::ptrdiff_t>( block_merge_round ) } ) };
        if ( loop == merge_loop::branchless ) {
            while ( steps ) {
                auto const n{ std::min( steps, chunk ) };
                T * const chunkBlock{ block };
                for ( auto i{ n }; i; --i ) {
                    bool const take{ takeBlock( *block, *pending ) };
                    T * const source{ PSI_VM_DETAIL_MERGE_UNPREDICTABLE( take ) ? block : pending };
                    block   += take;
                    pending += !take;
                    *out++ = std::move( *source );
                }
                steps -= n;
                if ( n == chunk && ( block - chunkBlock == chunk || block == chunkBlock ) )
                    break;
            }
        } else {
            // A single loop, whose steps that take a pending element look for
            // runs to gallop over (see run_chunk); the hint keeps it branchy
            // on x86. (Larger elements use an inner loop over the block
            // elements that go first, above, which cannot be turned into
            // selects. With both pointers in registers Clang turned a single
            // loop into one without branches, which waits for each
            // comparison; on AArch64 the hint did not prevent it, and merges of
            // 1e6 16 byte elements with a 10% new run took 1.35 to 1.75 times
            // as long (Neoverse V2, Apple M4 Pro). The inner loop made GCC's
            // merges of 4 byte elements 1.25 to 1.5 times slower on Zen 5, so
            // those keep the single loop.)
            T * runStart{ block };
            for ( ; steps; --steps ) {
                if ( takeBlock( *block, *pending ) ) [[ likely ]] {
                    *out++ = std::move( *block++ );
                } else {
                    if ( block - runStart >= chunk )
                        break;
                    *out++ = std::move( *pending++ );
                    runStart = block;
                }
            }
        }
        if ( elsewhere ) {
            std::move( slot, slot + ( block - start ), start );
            slot += block - start;
        }
    }
    pendingRef = pending;
    return block;
}

// Block merge of two runs that are both longer than the buffer, with blocks of
// as many elements as the buffer holds. The left run is cut into blocks behind
// an irregular first block, the right run into blocks before an irregular last
// part. The blocks of both runs are placed in the order of their first
// elements (a left block first when they are equal), one slot after the other
// from the start of the regular left blocks. The left blocks that are not
// placed yet form a group in the slots in front of the next right block: a
// right block takes the slot of the first block of the group, which moves to
// the place of the right block; the smallest left block takes the slot of the
// first block of the group, which moves to the place of the smallest block.
// Two arrays on the stack record the order of the group, so the smallest block
// is found without comparisons and without borrowing elements from the runs.
// The placement merges each block on the way: the elements that are not in
// place yet all come from one run (they are pending); a block from the same
// run puts them in place, and a block from the other run is merged with them,
// with the pending elements in the buffer, into the free space in front of the
// slot. The irregular last part of the right run is merged last.
template <typename T, typename Comparator>
PSI_VM_DETAIL_MERGE_NOINLINE void block_merge( T * const first, T * const middle, T * const last, Comparator & comp, T * const buffer, std::size_t const blockSize ) noexcept
{
    using index = std::uint16_t;
    static_assert( max_blocks <= std::size_t{ 1 } << 16, "block numbers must fit an index" );
    auto const leftSize { static_cast<std::size_t>( middle - first ) };
    auto const rightSize{ static_cast<std::size_t>( last - middle ) };
    std::size_t const blocks{ leftSize / blockSize };
    std::size_t const ratio { std::max( leftSize, rightSize ) / std::min( leftSize, rightSize ) };
    std::ptrdiff_t const chunk{ run_chunk( ratio ) };
    // Larger elements gallop from a higher ratio here too (see
    // medium_gallop_ratio): galloping from a ratio of 16, merges of 1e6 64 byte
    // elements with a 1% new run and a buffer of sqrt(n) took 1.4 times the
    // time of Boost.Move on Neoverse V2 and 1.2 on Zen 5, against 1.05 and
    // 1.1 with the single steps.
    merge_loop  const loop  {
        ratio >= gallop_ratio_for<T, Comparator> ? merge_loop::gallop :
        ratio >= branchless_ratio || sizeof( T ) > branchless_size ? merge_loop::plain : merge_loop::branchless
    };
    T * const rightEnd{ last - rightSize % blockSize };
    // order[ ( head + i ) % blocks ] is the i-th block of the group, numbered
    // in the input order, and orderOf[ block ] its index in order. The left
    // blocks leave the group in the input order, so next is the smallest one.
    index order  [ max_blocks ];
    index orderOf[ max_blocks ];
    for ( std::size_t i{ 0 }; i < blocks; ++i )
        order[ i ] = orderOf[ i ] = static_cast<index>( i );
    std::size_t head { 0      };
    std::size_t count{ blocks };
    std::size_t next { 0      };
    auto const wrap{ [ blocks ]( std::size_t const i ) noexcept { return i < blocks ? i : i - blocks; } };

    T *  out        { first                         }; // [first, out) is in place
    T *  slot       { first + leftSize % blockSize  }; // the slot of the next block
    T *  pending    { buffer                        }; // the pending elements are [out, slot)
    T *  pendingEnd { buffer                        }; // or, when buffered, [pending, pendingEnd)
    bool buffered   { false                         };
    bool pendingLeft{ true                          };
    while ( count ) {
        T * const nextRight{ slot + count * blockSize };
        T * const smallest { slot + wrap( orderOf[ next ] + blocks - head ) * blockSize };
        bool const fromLeft{ nextRight == rightEnd || !comp( *nextRight, *smallest ) };
        T * const block   { fromLeft ? smallest : nextRight };
        T * const blockEnd{ block + blockSize };
        // The first block of the group moves to the place of the block.
        if ( fromLeft ) {
            order  [ orderOf[ next ] ] = order[ head ];
            orderOf[ order[ head ] ]   = orderOf[ next ];
            ++next;
            --count;
        } else {
            std::size_t const tail{ wrap( head + count ) };
            order  [ tail ]          = order[ head ];
            orderOf[ order[ tail ] ] = static_cast<index>( tail );
        }
        head = wrap( head + 1 );

        T * rest{ block };
        if ( ( buffered ? pending == pendingEnd : out == slot ) || pendingLeft == fromLeft ) {
            // The pending elements are in place.
            if ( buffered ) {
                std::move( pending, pendingEnd, out );
                std::destroy( buffer, pendingEnd );
                buffered = false;
            }
            out = slot;
        } else {
            if ( !buffered ) {
                // The pending elements that go before the first element of
                // the block are in place, the others move to the buffer.
                out        = pendingLeft ? std::upper_bound( out, slot, *block, comp ) : std::lower_bound( out, slot, *block, comp );
                pending    = buffer;
                pendingEnd = std::uninitialized_move( out, slot, buffer );
                buffered   = true;
            }
            T * const pendingBegin{ pending };
            rest = fromLeft
                ? merge_into_free_space<true >( pending, pendingEnd, block, blockEnd, slot, out, comp, loop, chunk )
                : merge_into_free_space<false>( pending, pendingEnd, block, blockEnd, slot, out, comp, loop, chunk );
            out += ( pending - pendingBegin ) + ( rest - block );
            if ( rest != blockEnd ) {
                std::destroy( buffer, pendingEnd );
                buffered = false;
            }
        }
        if ( rest != blockEnd ) {
            // The rest of the block becomes pending: it stays in its slot or,
            // when the block lies elsewhere, moves to the buffer and makes
            // room for the rest of the block that held the slot.
            pendingLeft = fromLeft;
            if ( block != slot ) {
                pending    = buffer;
                pendingEnd = std::uninitialized_move( rest, blockEnd, buffer );
                std::move( slot + ( rest - block ), slot + blockSize, rest );
                buffered   = true;
            }
        }
        slot += blockSize;
    }
    // The caller trimmed the runs, so the last left block holds the greatest
    // element: the pending elements are the rest of that block, in its slot.
    // They are merged with the right blocks that follow, and the irregular
    // last part of the right run with everything in front of it.
    merge( out, slot, rightEnd, comp, buffer, blockSize );
    merge( first, rightEnd, last, comp, buffer, blockSize );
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
        // A single element: the search above found its place.
        if ( left == 1 || right == 1 ) {
            rotate( first, middle, last, buffer, bufferSize );
            return;
        }
        if ( left + right <= bufferSize && similar_runs( left, right ) ) { merge_both_buffered( first, middle, last, comp, buffer ); return; }
        if ( right <= left && right <= bufferSize ) { merge_right_buffered( first, middle, last, comp, buffer ); return; }
        if ( left  <= bufferSize                  ) { merge_left_buffered ( first, middle, last, comp, buffer ); return; }
        // Left elements greater than the whole right run, and right elements
        // less than the whole left run, pass the other run in one rotation
        // when they are at least half as many as the other run has. The block
        // merge would move each of them two to three times, and the splits
        // below once per halving of the other run; the rotation moves each
        // element of the other run once more.
        {
            T * const leftTail { std::upper_bound( first, middle, last[ -1 ], comp ) };
            T * const rightHead{ std::lower_bound( middle, last, *first, comp ) };
            if ( 2 * static_cast<std::size_t>( middle - leftTail ) >= right ) {
                last   = rotate( leftTail, middle, last, buffer, bufferSize );
                middle = leftTail;
                continue;
            }
            if ( 2 * static_cast<std::size_t>( rightHead - middle ) >= left ) {
                first  = rotate( first, middle, rightHead, buffer, bufferSize );
                middle = rightHead;
                continue;
            }
        }
        auto const shorter{ std::min( left, right ) };
        bool const floating{ sizeof( T ) <= branchless_size
            ? shorter <= bufferSize * floating_ratio && std::max( left, right ) < shorter * gallop_ratio_for<T, Comparator>
            : shorter <= bufferSize * floating_ratio_large };
        if ( bufferSize >= floating_min_buffer && floating ) {
            if ( right <= left ) merge_right_floating( first, middle, last, comp, buffer, bufferSize );
            else                 merge_left_floating ( first, middle, last, comp, buffer, bufferSize );
            return;
        }
        std::size_t const blockSize{ block_length<T>( bufferSize ) };
        if ( bufferSize >= block_merge_min_buffer && left <= blockSize * max_blocks ) {
            block_merge( first, middle, last, comp, buffer, blockSize );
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
// and the caller's storage does not hold the shorter run or, for similar runs
// that together fit the stack buffer, both runs.
template <typename T, typename Comparator>
void adaptive_merge( T * const first, T * const middle, T * const last, Comparator comp, T * const buffer, std::size_t const bufferSize ) noexcept
{
    if constexpr ( stack_buffer_size<T> >= 8 ) {
        auto const leftSize { static_cast<std::size_t>( middle - first ) };
        auto const rightSize{ static_cast<std::size_t>( last - middle  ) };
        auto const shorter  { std::min( leftSize, rightSize ) };
        auto const needed   { leftSize + rightSize <= stack_buffer_size<T> && similar_runs( leftSize, rightSize ) ? leftSize + rightSize : shorter };
        if ( bufferSize < stack_buffer_size<T> && bufferSize < needed ) {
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
#undef PSI_VM_DETAIL_MERGE_INLINE
#undef PSI_VM_DETAIL_MERGE_UNPREDICTABLE
