////////////////////////////////////////////////////////////////////////////////
/// The one out-of-line worker per (algorithm, key width) that sorts keys which
/// order as unsigned integers, and the concepts that say which keys those are
/// (sort_key, key_order). Shared by sort() (sort.hpp), which hands such keys to
/// it whatever their type, and the sort_keys family (sort_keys.hpp).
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
/// Descending, the complement of each key's unsigned reading is sorted
/// ascending: the keys are complemented on the way to the worker and back on
/// the way out - one xor per key each way - so both orders share the one
/// worker per (algorithm, key width), and a program that sorts only ascending
/// carries no trace of the descending order.
template <typename Order>
concept key_order =
    std::same_as<Order, std::less<>> || std::same_as<Order, std::ranges::less> ||
    std::same_as<Order, std::greater<>> || std::same_as<Order, std::ranges::greater>;

namespace key_sort_detail
{
    template <key_order Order>
    bool constexpr is_descending{ std::same_as<Order, std::greater<>> || std::same_as<Order, std::ranges::greater> };

    // The mask xor-ed into a key's unsigned reading to sort it in the Order:
    // no bits ascending, all bits descending.
    template <key_order Order, std::unsigned_integral U>
    U constexpr order_mask{ is_descending<Order> ? static_cast<U>( ~U{ 0 } ) : U{ 0 } };

    // radix allocates its bins, so a radix sort can fail only where an
    // allocation can, which PSI_NOEXCEPT_EXCEPT_BADALLOC states for the
    // build. The pdq path allocates nothing and is always noexcept.
    using may_fail_to_allocate = void() PSI_NOEXCEPT_EXCEPT_BADALLOC;
    bool constexpr allocation_nothrow{ noexcept( std::declval<may_fail_to_allocate &>()() ) };

    template <key_sort_algo Algo>
    bool constexpr key_sort_nothrow{ Algo == key_sort_algo::pdq || allocation_nothrow };

    // How an algorithm sorts a range of unsigned integers. pdq is defined
    // here and radix in psi/vm/sort_keys_radix.hpp; an algorithm whose
    // definition has not been included stops the build here. Each sort() is
    // inlined into the worker that calls it, which stays the one out-of-line
    // body per (algorithm, key width), and leaves noexcept to that worker.
    template <key_sort_algo Algo>
    struct algorithm
    {
        static_assert( Algo != key_sort_algo::radix, "key_sort_algo::radix needs psi/vm/sort_keys_radix.hpp, and Boost.Sort's spreadsort headers" );
    };

    template <>
    struct algorithm<key_sort_algo::pdq>
    {
        // U is the order-preserving image of the key, so U's natural order is
        // the key order (the complemented image, for a descending sort).
        template <std::unsigned_integral U>
        [[ gnu::always_inline ]] static void sort( U * const first, U * const last ) { PSI_VM_PDQSORT_BRANCHLESS( first, last, std::less<U>{} ); }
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
    // clang build, each sort copies the keys in place on the way to the worker
    // and again on the way back.
    template <typename To>
    [[ nodiscard ]] To * reuse_storage_as( void * const p, std::size_t const n ) noexcept
    {
#ifdef __cpp_lib_start_lifetime_as
        return std::start_lifetime_as_array<To>( p, n );
#else
        return static_cast<To *>( std::memmove( p, p, n * sizeof( To ) ) );
#endif
    }

    // The one out-of-line body per (algorithm, key width): sorts, and with
    // unique also moves the first of each run of equal keys to the front,
    // returning how many keys it keeps. Deduplication is a runtime argument
    // rather than a template one so that it costs no second instantiation of
    // the sort.
    template <key_sort_algo Algo, std::unsigned_integral U>
    [[ gnu::noinline, gnu::sysv_abi ]]
    std::size_t sort_uints( std::span<U> const keys, bool const unique ) noexcept( key_sort_nothrow<Algo> )
    {
        auto * const first{ keys.data() };
        auto * const last { keys.data() + keys.size() };
        algorithm<Algo>::sort( first, last );
        if ( !unique )
            return keys.size();
        return static_cast<std::size_t>( std::unique( first, last ) - first );
    }

    // Complements the integers when it is made and again when it is
    // destroyed: all of them, the ones past the kept count too, and however
    // the sort ends (radix can end it by throwing).
    template <std::unsigned_integral U>
    struct complementer
    {
        std::span<U> const uints;

        explicit complementer( std::span<U> const uints_ ) noexcept : uints{ uints_ } { complement(); }
        ~complementer() noexcept { complement(); }
        complementer( complementer const & ) = delete;

        void complement() const noexcept { std::ranges::transform( uints, uints.begin(), std::bit_not<U>{} ); }
    };

    // The worker in the Order: descending, it sorts the complemented integers
    // (see key_order).
    template <key_sort_algo Algo, key_order Order, std::unsigned_integral U>
    std::size_t sort_uints_in( std::span<U> const uints, bool const unique ) noexcept( key_sort_nothrow<Algo> )
    {
        if constexpr ( is_descending<Order> )
        {
            complementer<U> const complemented{ uints };
            return sort_uints<Algo>( uints, unique );
        }
        else
        {
            return sort_uints<Algo>( uints, unique );
        }
    }

    template <key_sort_algo Algo, key_order Order, sort_key T>
    std::size_t sort_as_uints( std::span<T> const keys, bool const unique ) noexcept( key_sort_nothrow<Algo> )
    {
        using uint_t = key_uint_t<T>;
        if ( keys.size() < 2 )
            return keys.size();
        if constexpr ( std::is_same_v<T, uint_t> )
        {
            return sort_uints_in<Algo, Order>( keys, unique );
        }
        else
        {
            auto const kept
            {
                [ keys, unique ]() noexcept( key_sort_nothrow<Algo> )
                {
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
                    return sort_uints_in<Algo, Order>( std::span<uint_t>{ restorer.uints, restorer.size }, unique );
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
            return kept;
        }
    }
} // namespace key_sort_detail

PSI_WARNING_DISABLE_POP()

//------------------------------------------------------------------------------
} // namespace psi::vm
//------------------------------------------------------------------------------
