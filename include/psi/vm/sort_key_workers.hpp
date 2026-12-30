////////////////////////////////////////////////////////////////////////////////
/// The one out-of-line worker per (algorithm, order, key width) that sorts keys
/// which order as unsigned integers, and the concepts that say which keys and
/// orders those are (sort_key, key_order). Shared by sort() (sort.hpp), which
/// hands such keys to it whatever their type, and the sort_keys family
/// (sort_keys.hpp).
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

#include <psi/build/attributes.hpp>
#include <psi/build/disable_warnings.hpp>

#include <boost/assert.hpp>
#include <boost/sort/pdqsort/pdqsort.hpp>

#include <algorithm>
#include <bit>
#include <concepts>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <functional>
#include <memory>
#include <span>
#include <tuple>
#include <type_traits>
#include <utility>
//------------------------------------------------------------------------------
#define PSI_VM_PDQSORT(            first, last, comp ) boost::sort::pdqsort           ( first, last, comp )
#define PSI_VM_PDQSORT_BRANCHLESS( first, last, comp ) boost::sort::pdqsort_branchless( first, last, comp )
//------------------------------------------------------------------------------
namespace psi::vm
{
//------------------------------------------------------------------------------

PSI_WARNING_DISABLE_PUSH()
PSI_WARNING_MSVC_DISABLE( 5030 ) // unrecognized attribute

/// The algorithm that sorts the keys.
///  * pdq   -- pdqsort_branchless: in place, allocates nothing, and adapts to
///             runs that are already sorted; its worst case is bounded.
///  * radix -- spreadsort::integer_sort, from psi/vm/sort_keys_radix.hpp:
///             allocates its bins on every call (see key_sort_nothrow below);
///             below its size threshold it runs pdqsort itself. Only ever used
///             when asked for by name.
enum struct key_sort_algo : std::uint8_t { pdq, radix };

/// Compile-time erasure policy for the sort/merge utilities and, through the
/// comparator opt-in trait, the sorted containers.
enum struct comparator_erasure : std::uint8_t
{
    never,    ///< fully typed, monomorphic codegen at every call site
    allowed,  ///< attempt type erasure when the internal heuristics deem it a win
    preferred,///< the least code: type-erase every comparator of the caller's own
              ///< over a key that permits it (see always), and sort anything
              ///< else as never does, but keys that order as unsigned integers
              ///< (sort_key) with one sort for both orders. The standard
              ///< comparators keep their typed sorts: there are at most two of
              ///< them per key type, and they are several times faster. With a
              ///< projection they count as comparators of the caller's own. One
              ///< that states allow_comparator_erasure{ false } is not erased
    always    ///< type-erase unconditionally, regardless of the comparator's size:
              ///< for callers that want no per-comparator-type instantiation of
              ///< the algorithm. The comparator's size says nothing about whether
              ///< erasure pays: the typical case is a cold call site sorting a very
              ///< common key type (e.g. a span of integers) with a custom
              ///< comparator, where the one shared erased-comparator instantiation
              ///< for that key type beats a new pdqsort instantiation per
              ///< comparator, whatever the comparator's size. Requires a scalar,
              ///< register-passable key (the erased predicate takes keys by
              ///< value) - anything else is a compile error, never a silent
              ///< fallback to the typed instantiation.
}; // enum struct comparator_erasure

/// The erasure policy of a sort that is not given one: preferred in a translation
/// unit compiled for size, never in any other. GCC and Clang (clang-cl too) say
/// so with __OPTIMIZE_SIZE__, for -Os and -Oz (/O1 and /Os). MSVC says nothing, so
/// there it is never. A function that is compiled for size by an attribute, in a
/// translation unit that is not, names comparator_erasure::preferred itself. A sort
/// that has to be fast in a translation unit compiled for size names never. For code
/// that imports the library as a module, the flags of the module's build count.
///
/// The value can differ between the translation units of one program, so it is
/// only ever the default template argument of the functions that the user calls,
/// and they hand it on as a template argument. A function whose code depends on
/// it is then a different function, with a name of its own, for each value. Any
/// other use would give one function two definitions, of which the linker keeps
/// one. (The one definition rule asks for equal default arguments too, but a
/// default argument leaves nothing in the object code. An inline function of the
/// user's own that relies on the default in both kinds of translation unit has
/// two definitions; the linker keeps either, and both sort alike.)
static constexpr comparator_erasure default_comparator_erasure
{
#ifdef __OPTIMIZE_SIZE__
    comparator_erasure::preferred
#else
    comparator_erasure::never
#endif
};

// The internals have a namespace of their own rather than detail: each
// platform's implementation namespace (psi::vm::win32, psi::vm::posix, both
// inline) has a detail too, so wherever one of those has been declared - a
// translation unit that includes the shared memory headers first - detail
// names no single namespace from within psi::vm, however it is qualified.
namespace key_sort_detail
{
    // The unsigned integer of a key's size, which the worker sorts in the
    // key's place.
    template <std::size_t Size> struct uint_of_size;
    template <> struct uint_of_size<sizeof( std::uint8_t  )> { using type = std::uint8_t ; };
    template <> struct uint_of_size<sizeof( std::uint16_t )> { using type = std::uint16_t; };
    template <> struct uint_of_size<sizeof( std::uint32_t )> { using type = std::uint32_t; };
    template <> struct uint_of_size<sizeof( std::uint64_t )> { using type = std::uint64_t; };

    template <typename T>
    using key_uint_t = typename uint_of_size<sizeof( T )>::type;
} // namespace key_sort_detail

/// A key that sorts as the unsigned integer of its own size, 1, 2, 4 or 8
/// bytes:
///  * an unsigned integral type, or
///  * a trivially copyable type without padding bits that states
///        static constexpr bool orders_as_unsigned{ true };
///    which is the promise that its object representation, read as the
///    unsigned integer of its size (in the target's byte order), orders
///    exactly as the key does - e.g. a strong typedef around an unsigned
///    integer, or two unsigned fields laid out so that the more significant
///    one occupies the high half of that integer on the target. The key type
///    knows its own layout, so the key states the promise (with whatever
///    static_asserts it needs about its layout and byte order).
/// The sort creates that integer in each key's own storage, so the key must
/// be at least as aligned as the integer. A key made of narrower fields gets
/// only their alignment from them, so it has to declare the integer's -
/// alignas( std::uint64_t ) for two 32-bit fields - or it is not a sort_key.
///
/// A signed integer or a floating-point value does not order as its bits read
/// unsigned, but a key can hold it biased so that it does: a signed integer
/// with its sign bit flipped (x ^ 0x8000'0000 for 32 bits), an IEEE float with
/// all of its bits flipped when its sign bit is set and only the sign bit
/// flipped when it is not - which orders the values as std::strong_order does
/// the floats, -0.0 before +0.0 and NaNs at either end. Sorted descending
/// (see key_order), such keys come out in exactly the reverse of that order:
/// the NaNs with a clear sign bit first (the larger payload first), then +inf,
/// the positive values, +0.0 before -0.0, the negative values, -inf, and the
/// NaNs with a set sign bit last. Nothing can check the
/// promise at compile time, so a debug build checks each sort's result
/// against the key's own operator<, where it has one.
template <typename T>
concept sort_key =
    requires { typename key_sort_detail::key_uint_t<T>; } &&
    alignof( T ) >= alignof( key_sort_detail::key_uint_t<T> ) &&
    !std::is_const_v<T> && !std::is_volatile_v<T> &&
    (
        std::unsigned_integral<T> ||
        (
            requires { requires( T::orders_as_unsigned ); } &&
            std::is_trivially_copyable_v<T> && std::has_unique_object_representations_v<T>
        )
    );

/// The order to sort the keys in, passed as std::sort takes its comparator:
/// std::less<> (or std::ranges::less) - ascending, the default - or
/// std::greater<> (or std::ranges::greater) - descending, the exact reverse.
/// No other comparator is accepted: the keys are sorted by their unsigned
/// reading, and these two orderings are the ones it describes. The order is a
/// trailing argument rather than a template parameter so that a call names it
/// where it names the comparator of std::sort, without spelling out the
/// algorithm (and argsort's index type) ahead of it.
///
/// Each order has its own worker per (algorithm, key width), so a program
/// carries only the code of the orders it uses. With
/// comparator_erasure::preferred, the default of a build for size, or always, a
/// descending sort is an ascending one and a reversal of the result: a program
/// that uses both orders then has about half the code.
///
/// Keys that are in the order already are only read, whatever their type, width
/// and number: other threads may read them during the sort, and read-only memory
/// may hold them. For a sort that also removes repeated keys (sort_unique_keys)
/// this holds when there are none to remove.
template <typename Order>
concept key_order =
    std::same_as<Order, std::less<>> || std::same_as<Order, std::ranges::less> ||
    std::same_as<Order, std::greater<>> || std::same_as<Order, std::ranges::greater>;

namespace key_sort_detail
{
    template <key_order Order>
    bool constexpr is_descending{ std::same_as<Order, std::greater<>> || std::same_as<Order, std::ranges::greater> };

    // The comparator of the workers in the Order: one type per order, however
    // the caller spelled it, so that both spellings share a worker.
    template <key_order Order>
    using worker_order = std::conditional_t<is_descending<Order>, std::greater<>, std::less<>>;

    // The mask that, xor-ed into a copy of a key's unsigned reading, makes the
    // copy order ascending as the key does in the Order: no bits ascending, all
    // bits descending. For copies only (argsort's scratch storage, a radix
    // digit), never for the caller's keys.
    template <key_order Order, std::unsigned_integral U>
    U constexpr order_mask{ is_descending<Order> ? static_cast<U>( ~U{ 0 } ) : U{ 0 } };

    // radix allocates its bins, so a radix sort can fail only where an
    // allocation can, which PSI_NOEXCEPT_EXCEPT_BADALLOC states for the
    // build. The pdq path allocates nothing and is always noexcept.
    using may_fail_to_allocate = void() PSI_NOEXCEPT_EXCEPT_BADALLOC;
    bool constexpr allocation_nothrow{ noexcept( std::declval<may_fail_to_allocate &>()() ) };

    template <key_sort_algo Algo>
    bool constexpr key_sort_nothrow{ Algo == key_sort_algo::pdq || allocation_nothrow };

    // How an algorithm sorts a range of unsigned integers in the Order. pdq is
    // defined here and radix in psi/vm/sort_keys_radix.hpp; an algorithm whose
    // definition has not been included stops the build here. Each sort() is
    // inlined into the worker that calls it, which stays the one out-of-line
    // body per (algorithm, order, key width), and leaves noexcept to that
    // worker.
    template <key_sort_algo Algo>
    struct algorithm
    {
        static_assert( Algo != key_sort_algo::radix, "key_sort_algo::radix needs psi/vm/sort_keys_radix.hpp, and Boost.Sort's spreadsort headers" );
    };

    template <>
    struct algorithm<key_sort_algo::pdq>
    {
        template <key_order Order, std::unsigned_integral U>
        [[ gnu::always_inline ]] static void sort( U * const first, U * const last ) { PSI_VM_PDQSORT_BRANCHLESS( first, last, Order{} ); }
    };

    // Ends the lifetime of the n objects at p and starts that of n objects of
    // type To in the same storage, holding the same bytes - exactly what
    // std::start_lifetime_as_array does. Where the standard library does not
    // provide it - libc++, and MSVC's library under clang-cl and under a cl
    // older than 19.51 - memmove stands in for it: it implicitly creates
    // objects in its destination, of whatever types give the program defined
    // behaviour, and returns a pointer to them ([cstring.syn]). So a key's
    // storage is handed to the worker as integers, and handed back as keys,
    // without an access through a type the object does not have.
    //
    // The cost of the hand-over depends on the implementation. start_lifetime_as_array
    // emits no instruction in libstdc++ 16 or in MSVC's library under cl 19.51.
    // A memmove onto itself changes no byte; GCC 16 deletes the call even
    // without optimisation and clang 22 whenever it optimises, but cl 19.51
    // keeps it, so where cl takes the memmove path, and in an unoptimised
    // clang build, each sort that is not done after the check for order (see
    // sort_as_uints) copies the keys in place on the way to the worker and again
    // on the way back.
    template <typename To>
    [[ nodiscard ]] To * reuse_storage_as( void * const p, std::size_t const n ) noexcept
    {
#ifdef __cpp_lib_start_lifetime_as
        return std::start_lifetime_as_array<To>( p, n );
#else
        return static_cast<To *>( std::memmove( p, p, n * sizeof( To ) ) );
#endif
    }

    // Whether the size (at least one) integers of type U whose bytes are at keys
    // are in the Order, and with unique also without equal neighbours. The
    // storage may hold keys of another type: their bytes are copied out, so
    // nothing is written and no object is created in it. One out-of-line body
    // per (order, key width).
    template <key_order Order, std::unsigned_integral U>
    [[ nodiscard, gnu::noinline, gnu::sysv_abi, gnu::pure ]]
    bool are_in_order( void const * const keys, std::size_t const size, bool const unique ) noexcept
    {
        auto const key_at{ [ keys ]( std::size_t const i ) noexcept
        {
            U key;
            std::memcpy( &key, static_cast<std::byte const *>( keys ) + i * sizeof( U ), sizeof( key ) );
            return key;
        } };
        auto previous{ key_at( 0 ) };
        for ( std::size_t i{ 1 }; i < size; ++i )
        {
            auto const key{ key_at( i ) };
            if ( Order{}( key, previous ) || ( unique && key == previous ) )
                return false;
            previous = key;
        }
        return true;
    }

    // The one out-of-line body per (algorithm, order, key width): sorts, and
    // with unique also moves the first of each run of equal keys to the front,
    // returning how many keys it keeps. Deduplication is a runtime argument
    // rather than a template one so that it costs no second instantiation of
    // the sort. It may write to keys that are in order already: pdqsort moves
    // its pivots also then, from 24 keys on.
    template <key_sort_algo Algo, key_order Order = std::less<>, std::unsigned_integral U>
    [[ gnu::noinline, gnu::sysv_abi ]]
    std::size_t sort_uints( std::span<U> const keys, bool const unique ) noexcept( key_sort_nothrow<Algo> )
    {
        auto * const first{ keys.data() };
        auto * const last { keys.data() + keys.size() };
        algorithm<Algo>::template sort<Order>( first, last );
        if ( !unique )
            return keys.size();
        return static_cast<std::size_t>( std::unique( first, last ) - first );
    }

    // Whether both orders are to share one sort.
    template <comparator_erasure Erasure>
    bool constexpr one_sort_for_both_orders{ Erasure == comparator_erasure::preferred || Erasure == comparator_erasure::always };

    // The descending sort_uints that shares the sort of the ascending one.
    template <key_sort_algo Algo, std::unsigned_integral U>
    [[ gnu::noinline, gnu::sysv_abi ]]
    std::size_t sort_uints_and_reverse( std::span<U> const keys, bool const unique ) noexcept( key_sort_nothrow<Algo> )
    {
        auto const kept{ sort_uints<Algo>( keys, unique ) };
        std::reverse( keys.data(), keys.data() + kept );
        return kept;
    }

    struct sort_result
    {
        std::size_t kept;    // how many keys are left: fewer than there were only if repeated ones were to be removed
        bool        written; // whether the keys were not in order already and were written to
    };

    // Sorts the keys as the unsigned integers of their size. Whether there is
    // anything to do is found out before the storage is handed to the worker:
    // the hand-over can write to it too (see reuse_storage_as). On keys that are
    // not in order the check ends at the first one out of place.
    template <key_sort_algo Algo, key_order Order, comparator_erasure Erasure, sort_key T>
    sort_result sort_as_uints( std::span<T> const keys, bool const unique ) noexcept( key_sort_nothrow<Algo> )
    {
        using uint_t = key_uint_t<T>;
        using order  = worker_order<Order>;
        if ( keys.size() < 2 )
            return { keys.size(), false };
        auto const worker{ []( std::span<uint_t> const uints, bool const uniq ) noexcept( key_sort_nothrow<Algo> )
        {
            if constexpr ( is_descending<Order> && one_sort_for_both_orders<Erasure> )
                return sort_uints_and_reverse<Algo>( uints, uniq );
            else
                return sort_uints<Algo, order>( uints, uniq );
        } };
        auto const in_order{ are_in_order<order, uint_t>( keys.data(), keys.size(), unique ) };
        if constexpr ( std::is_same_v<T, uint_t> )
        {
            return { in_order ? keys.size() : worker( keys, unique ), !in_order };
        }
        else
        {
            auto const kept
            {
                [ keys, unique, in_order, worker ]() noexcept( key_sort_nothrow<Algo> )
                {
                    if ( in_order )
                        return keys.size();
                    // From here on the storage holds integers, and it has to
                    // hold the caller's keys again however the sort ends -
                    // radix can also end it by throwing, where allocation can
                    // fail - so a destructor hands it back. Where the sort
                    // cannot throw, that is the same code as a hand-back after
                    // the call.
                    struct keys_restorer
                    {
                        uint_t      * const uints;
                        std::size_t   const size;

                        ~keys_restorer() noexcept { std::ignore = reuse_storage_as<T>( uints, size ); }
                    } const restorer{ reuse_storage_as<uint_t>( keys.data(), keys.size() ), keys.size() };
                    return worker( std::span<uint_t>{ restorer.uints, restorer.size }, unique );
                }()
            };
            // The key's promise to order as its unsigned reading (see
            // sort_key) is checked here, where it can be: a debug build
            // compares the result with the key's own ordering (its operator<,
            // either way round).
            if constexpr ( requires( T const & key ) { { key < key } -> std::convertible_to<bool>; } )
            {
                BOOST_ASSERT_MSG
                (
                    std::is_sorted( keys.data(), keys.data() + kept, []( T const & left, T const & right ) { return is_descending<Order> ? bool( right < left ) : bool( left < right ); } ),
                    "a key that states orders_as_unsigned does not order as its unsigned reading"
                );
            }
            return { kept, !in_order };
        }
    }
} // namespace key_sort_detail

PSI_WARNING_DISABLE_POP()

//------------------------------------------------------------------------------
} // namespace psi::vm
//------------------------------------------------------------------------------
