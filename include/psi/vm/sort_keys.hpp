////////////////////////////////////////////////////////////////////////////////
/// psi::vm::sort_keys -- sorting of keys that order as unsigned integers,
/// through one out-of-line worker per (algorithm, key width).
///
/// Every call of pdqsort or spreadsort stamps the whole algorithm for its
/// iterator and comparator types. The result of sorting keys that order as
/// the unsigned integer their bytes spell does not depend on the type that
/// spells them, so here every such key type of a width is sorted by one worker
/// over that width's unsigned integer: a program gets at most one worker per
/// (algorithm, width) pair, whatever key types it sorts. argsort_keys and
/// argsort_by_key reuse the 64-bit workers for keys of up to 4 bytes with
/// 32-bit indices, and add one pdqsort worker per (key width, index width)
/// pair for the keys that leave no room to pack their index beside them.
/// sort_by_key sorts a range of indices by a computed key of up to 64 bits in
/// bounded memory, through the same 64-bit workers, making no pass over the
/// items that is not part of the sort.
///
/// The radix algorithm lives in psi/vm/sort_keys_radix.hpp, so that only a
/// program that asks for it includes spreadsort.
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

#include "sort.hpp" // PSI_VM_PDQSORT_BRANCHLESS
#include "containers/small_vector.hpp"

#include <psi/build/attributes.hpp>
#include <psi/build/disable_warnings.hpp>

#include <boost/assert.hpp>

#include <algorithm>
#include <array>
#include <bit>
#include <concepts>
#include <iterator>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <functional>
#include <limits>
#include <memory>
#include <ranges>
#include <span>
#include <stdexcept>
#include <type_traits>
#include <utility>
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
///    is where that layout is known, so it is the key that states it (with
///    whatever static_asserts it needs about its layout and byte order).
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

/// The key of a number: the unsigned integer of its size that orders as the number does, so that numbers of every kind
/// are sorted (sort_key) and compared as unsigned integers. An unsigned integer is its own key, a signed one is the key
/// with its sign bit flipped, an IEEE float the key with all of its bits flipped when its sign bit is set and only its
/// sign bit flipped when it is not: which orders the floats as std::strong_order does, -0.0 before +0.0 and NaNs at
/// either end. A NaN has no place among the numbers, so data that may hold one is not ordered by its keys.
template <typename T>
    requires( ( std::integral<T> && !std::same_as<T, bool> ) || std::floating_point<T> )
[[ nodiscard ]] constexpr key_sort_detail::key_uint_t<T> sortable_key( T const value ) noexcept
{
    using key_t = key_sort_detail::key_uint_t<T>;
    constexpr auto sign{ static_cast<key_t>( key_t( 1 ) << ( std::numeric_limits<key_t>::digits - 1 ) ) };
    if constexpr ( std::unsigned_integral<T> )
    {
        return value;
    }
    else if constexpr ( std::signed_integral<T> )
    {
        return static_cast<key_t>( std::bit_cast<key_t>( value ) ^ sign );
    }
    else
    {
        static_assert( std::numeric_limits<T>::is_iec559 );
        auto const bits{ std::bit_cast<key_t>( value ) };
        return static_cast<key_t>( ( bits & sign ) ? ~bits : ( bits | sign ) );
    }
}

/// The number that a key (sortable_key) stands for.
template <typename T>
    requires( ( std::integral<T> && !std::same_as<T, bool> ) || std::floating_point<T> )
[[ nodiscard ]] constexpr T value_of_sortable_key( key_sort_detail::key_uint_t<T> const key ) noexcept
{
    using key_t = key_sort_detail::key_uint_t<T>;
    constexpr auto sign{ static_cast<key_t>( key_t( 1 ) << ( std::numeric_limits<key_t>::digits - 1 ) ) };
    if constexpr ( std::unsigned_integral<T> )
    {
        return key;
    }
    else if constexpr ( std::signed_integral<T> )
    {
        return std::bit_cast<T>( static_cast<key_t>( key ^ sign ) );
    }
    else
    {
        return std::bit_cast<T>( static_cast<key_t>( ( key & sign ) ? ( key ^ sign ) : ~key ) );
    }
}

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

    // What a key's unsigned reading is xor-ed with to sort it in the Order:
    // nothing ascending, every bit descending.
    template <key_order Order, std::unsigned_integral U>
    U constexpr order_mask{ is_descending<Order> ? static_cast<U>( ~U{ 0 } ) : U{ 0 } };

    // radix allocates its bins, so a radix sort cannot fail only where an
    // allocation cannot, which is what PSI_NOEXCEPT_EXCEPT_BADALLOC states
    // for the build; the pdq path allocates nothing and is always noexcept.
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
    // What the hand-over costs is the implementation's. start_lifetime_as_array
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

    // A key that leaves no room to pack its index beside it, and that index.
    template <std::unsigned_integral Key, std::unsigned_integral Index>
    struct key_index
    {
        Key   key;
        Index index;
    };

    // The argsort worker for such keys: sorts ( key, index ) pairs by key and
    // then by index, and writes out the indices.
    template <std::unsigned_integral Key, std::unsigned_integral Index>
    [[ gnu::noinline, gnu::sysv_abi ]]
    void argsort_pairs( std::span<key_index<Key, Index>> const pairs, std::span<Index> const perm ) noexcept
    {
        BOOST_ASSERT( perm.size() == pairs.size() );
        PSI_VM_PDQSORT_BRANCHLESS
        (
            pairs.data(), pairs.data() + pairs.size(),
            []( key_index<Key, Index> const & left, key_index<Key, Index> const & right ) noexcept -> bool
            {
                return ( left.key < right.key ) | ( ( left.key == right.key ) & ( left.index < right.index ) );
            }
        );
        for ( std::size_t i{ 0 }; i < pairs.size(); ++i )
            perm[ i ] = pairs[ i ].index;
    }

    // The size type of the scratch storage: wide enough for any count of
    // Index, and never narrower than 32 bits, the inline capacity's.
    template <typename Index>
    using scratch_size_t = std::common_type_t<Index, std::uint32_t>;

    // Whether a range can hold more keys than an index of type Index counts.
    template <typename Keys, typename Index>
    bool constexpr may_exceed_index{ std::numeric_limits<std::ranges::range_size_t<Keys>>::max() > std::numeric_limits<Index>::max() };

    // Whether such a count is a condition to report rather than a programming
    // error to assert on - the rule heap_storage::length_error_is_reportable
    // applies to its byte counter: below 64 bits an ordinary count of keys
    // reaches the limit, at 64 bits none plausibly does.
    template <typename Keys, typename Index>
    bool constexpr index_overflow_is_reportable{ may_exceed_index<Keys, Index> && sizeof( Index ) < sizeof( std::uint64_t ) };

    // Reports such a count as detail::length_error reports a size a container
    // cannot hold: by std::length_error where it is reportable, by an
    // assertion where it is not. It is detail::length_error itself once
    // psi::vm::detail names a single namespace again (see the note on
    // key_sort_detail above).
    template <bool Reportable>
    [[ noreturn, gnu::noinline ]] PSI_COLD void length_error() noexcept( !Reportable )
    {
        if constexpr ( Reportable )
        {
            throw std::length_error{ "psi::vm::argsort_keys: more keys than the index type counts" };
        }
        else
        {
            BOOST_ASSERT_MSG( false, "more keys than the index type counts" );
            std::unreachable();
        }
    }
} // namespace key_sort_detail

/// Sorts the keys in the order of their unsigned reading, ascending unless
/// std::greater<> is passed (see key_order), by pdqsort unless radix is asked
/// for. Not stable - which is not observable: keys that compare equal have
/// the same object representation.
/// noexcept for pdq; for radix only where allocation cannot fail
/// (PSI_NOEXCEPT_EXCEPT_BADALLOC).
template <key_sort_algo Algo = key_sort_algo::pdq, sort_key T, key_order Order = std::less<>>
void sort_keys( std::span<T> const keys, Order = {} ) noexcept( key_sort_detail::key_sort_nothrow<Algo> )
{
    std::ignore = key_sort_detail::sort_as_uints<Algo, Order>( keys, false );
}

/// Sorts the keys as sort_keys does, in the given order, and moves the first
/// of each run of equal keys to the front, in that order, as std::unique
/// does; returns how many keys that is. The keys past that count are left
/// with unspecified values.
template <key_sort_algo Algo = key_sort_algo::pdq, sort_key T, key_order Order = std::less<>>
[[ nodiscard ]] std::size_t sort_unique_keys( std::span<T> const keys, Order = {} ) noexcept( key_sort_detail::key_sort_nothrow<Algo> )
{
    return key_sort_detail::sort_as_uints<Algo, Order>( keys, true );
}

/// Sorts and deduplicates a contiguous container of keys and truncates it to
/// the unique keys. noexcept on the same terms as the span overload, which
/// takes it that resize() to a smaller size does not throw: true of the
/// standard and psi::vm containers, whose shrinking resize neither allocates
/// nor constructs, but a property of the container rather than one checked
/// here - resize() is noexcept for none of them, as growing allocates.
template <key_sort_algo Algo = key_sort_algo::pdq, std::ranges::contiguous_range Keys, key_order Order = std::less<>>
requires( sort_key<std::ranges::range_value_t<Keys>> && requires( Keys & keys ) { keys.resize( std::ranges::size( keys ) ); } )
void sort_unique_keys( Keys & keys, Order const order = {} ) noexcept( key_sort_detail::key_sort_nothrow<Algo> )
{
    auto const kept{ sort_unique_keys<Algo>( std::span<std::ranges::range_value_t<Keys>>{ keys }, order ) };
    keys.resize( static_cast<std::ranges::range_size_t<Keys>>( kept ) );
}

/// Writes to perm the permutation that sorts the n keys key_of( 0 ), ...,
/// key_of( n - 1 ) in the given order (see key_order): perm[ k ] is the index
/// of the k-th smallest key, or of the k-th largest with std::greater<>. The
/// index breaks ties, ascending in either order, so equal keys keep the order
/// of their indices - the result is that of std::stable_sort of the indices
/// by key in that order. (Descending, only the key is complemented, never the
/// index beside it.) Index is the type of the indices (and of n), 32 bits
/// unless a wider one is asked for.
///  * a key of at most 4 bytes with an index of at most 32 bits is packed with
///    it into one 64-bit integer, key << 32 | index, which the sort_keys
///    worker sorts - with Algo;
///  * any other key is sorted as a ( key, index ) pair by pdqsort, the only
///    algorithm offered for them.
/// The keys are gathered, with their indices, into scratch storage whose
/// first 4 KiB are on the stack - every call takes that much stack, whatever
/// n is - and the rest on the heap, so the call is noexcept only where
/// allocation cannot fail (and key_of does not throw).
template <key_sort_algo Algo = key_sort_algo::pdq, std::unsigned_integral Index = std::uint32_t, typename KeyOf, key_order Order = std::less<>>
requires sort_key<std::remove_cvref_t<std::invoke_result_t<KeyOf &, Index>>>
void argsort_by_key( std::type_identity_t<Index> const n, KeyOf && key_of, std::span<std::type_identity_t<Index>> const perm, Order = {} )
    noexcept( key_sort_detail::allocation_nothrow && std::is_nothrow_invocable_v<KeyOf &, Index> )
{
    using key_t = std::remove_cvref_t<std::invoke_result_t<KeyOf &, Index>>;
    BOOST_ASSERT( perm.size() == n );
    if constexpr ( sizeof( key_t ) <= sizeof( std::uint32_t ) && sizeof( Index ) <= sizeof( std::uint32_t ) )
    {
        using key_uint = key_sort_detail::key_uint_t<key_t>;
        small_vector<std::uint64_t, 512, key_sort_detail::scratch_size_t<Index>> packed( n, no_init );
        for ( Index i{ 0 }; i < n; ++i )
            packed[ i ] = ( std::uint64_t{ static_cast<key_uint>( std::bit_cast<key_uint>( key_t{ key_of( i ) } ) ^ key_sort_detail::order_mask<Order, key_uint> ) } << 32 ) | i;
        std::ignore = key_sort_detail::sort_uints<Algo>( std::span<std::uint64_t>{ packed }, false );
        for ( Index i{ 0 }; i < n; ++i )
            perm[ i ] = static_cast<Index>( packed[ i ] );
    }
    else
    {
        static_assert( Algo == key_sort_algo::pdq, "keys that leave no room for their index are argsorted by pdqsort only" );
        using key_uint = key_sort_detail::key_uint_t<key_t>;
        using pair     = key_sort_detail::key_index<key_uint, Index>;
        small_vector<pair, 4096 / sizeof( pair ), key_sort_detail::scratch_size_t<Index>> pairs( n, no_init );
        for ( Index i{ 0 }; i < n; ++i )
            pairs[ i ] = { static_cast<key_uint>( std::bit_cast<key_uint>( key_t{ key_of( i ) } ) ^ key_sort_detail::order_mask<Order, key_uint> ), i };
        key_sort_detail::argsort_pairs<key_uint, Index>( pairs, perm );
    }
}

/// The permutation that sorts a contiguous range of keys in the given order
/// (see argsort_by_key).
/// A range of more keys than an Index counts is refused with
/// std::length_error, in every build - counting it in an Index would sort only
/// some of the keys and leave the rest of perm unwritten - by the rule the
/// containers apply to a size they cannot hold: reported where an ordinary
/// count of keys can reach it (Index below 64 bits), asserted on where none
/// plausibly can. A range whose size type an Index covers needs no check, so
/// with a 64-bit Index the call is noexcept wherever allocation cannot fail.
template <key_sort_algo Algo = key_sort_algo::pdq, std::unsigned_integral Index = std::uint32_t, std::ranges::contiguous_range Keys, key_order Order = std::less<>>
requires sort_key<std::ranges::range_value_t<Keys>>
void argsort_keys( Keys const & keys, std::span<std::type_identity_t<Index>> const perm, Order const order = {} )
    noexcept( key_sort_detail::allocation_nothrow && !key_sort_detail::index_overflow_is_reportable<Keys const, Index> )
{
    auto const size{ std::ranges::size( keys ) };
    if constexpr ( key_sort_detail::may_exceed_index<Keys const, Index> )
    {
        if ( size > std::numeric_limits<Index>::max() ) [[ unlikely ]]
            key_sort_detail::length_error<key_sort_detail::index_overflow_is_reportable<Keys const, Index>>();
    }
    auto const * const data{ std::ranges::data( keys ) };
    argsort_by_key<Algo, Index>
    (
        static_cast<Index>( size ),
        [ data ]( Index const i ) noexcept { return data[ i ]; },
        perm,
        order
    );
}

namespace key_sort_detail
{
    // The range as the iterator the bodies below are instantiated for: a
    // contiguous range as the pointer to its elements, so that a vector, an
    // array, a span and a C array of one element type share them.
    template <std::ranges::random_access_range Range>
    [[ nodiscard ]] auto range_iterator( Range & range ) noexcept
    {
        if constexpr ( std::ranges::contiguous_range<Range> )
            return std::ranges::data( range );
        else
            return std::ranges::begin( range );
    }

    // What the in-place bodies do with an element: move it out of the range
    // (iter_move), construct a value from that and assign the value back
    // through the reference - the standard concept for exactly that, which
    // also holds for proxy-reference iterators.
    template <typename Range>
    concept movable_in_place = std::indirectly_movable_storable<decltype( range_iterator( std::declval<Range &>() ) ), decltype( range_iterator( std::declval<Range &>() ) )>;

    template <typename It>
    bool constexpr nothrow_moves{ std::is_nothrow_move_constructible_v<std::iter_value_t<It>> && std::is_nothrow_move_assignable_v<std::iter_value_t<It>> };

    // The in-place gather behind apply_permutation. Out of line and
    // independent of the range, the key and the order: one body per
    // (iterator, index) pair.
    template <std::random_access_iterator It, std::unsigned_integral Index>
    [[ gnu::noinline, gnu::sysv_abi ]]
    void permute_in_place( It const first, std::span<Index> const perm ) noexcept( nothrow_moves<It> )
    {
        auto const at{ [ first ]( std::size_t const i ) noexcept -> decltype( auto ) { return first[ static_cast<std::iter_difference_t<It>>( i ) ]; } };
        // What moving out of element i yields (the element as an rvalue, or what a proxy iterator defines): never a move of a prvalue proxy.
        auto const take{ [ first ]( std::size_t const i ) -> decltype( auto ) { return std::ranges::iter_move( first + static_cast<std::iter_difference_t<It>>( i ) ); } };
        for ( std::size_t start{ 0 }; start < perm.size(); ++start )
        {
            if ( perm[ start ] == start )
                continue;
            // The value, not what the iterator dereferences to: for a proxy-reference range a copy of the proxy names the same slot.
            std::iter_value_t<It> held( take( start ) );
            auto hole{ start };
            for ( auto from{ static_cast<std::size_t>( perm[ hole ] ) }; from != start; from = static_cast<std::size_t>( perm[ hole ] ) )
            {
                at  ( hole ) = take( from );
                perm[ hole ] = static_cast<Index>( hole );
                hole = from;
            }
            at  ( hole ) = std::move( held );
            perm[ hole ] = static_cast<Index>( hole );
        }
    }

    // Up to this many elements stable_sort_by_key insertion sorts: the cost
    // of the quadratic shifts stays below that of gathering the keys and
    // permuting the elements.
    std::size_t constexpr stable_insertion_sort_limit{ 20 };

    // stable_sort_by_key on the iterator the range came down to, the key
    // function and the order: the one body per (iterator, key function, algo,
    // order) that every range of the same iterator shares.
    template <key_sort_algo Algo, key_order Order, std::random_access_iterator It, typename KeyOf>
    void stable_sort_by_key_n( It const first, std::size_t const n, KeyOf & key_of )
        noexcept( allocation_nothrow && std::is_nothrow_invocable_v<KeyOf &, std::iter_reference_t<It>> && nothrow_moves<It> )
    {
        using key_t    = std::remove_cvref_t<std::invoke_result_t<KeyOf &, std::iter_reference_t<It>>>;
        using key_uint = key_uint_t<key_t>;
        using Index    = std::uint32_t;
        auto const at{ [ first ]( std::size_t const i ) noexcept -> decltype( auto ) { return first[ static_cast<std::iter_difference_t<It>>( i ) ]; } };
        // What moving out of element i yields (the element as an rvalue, or what a proxy iterator defines): never a move of a prvalue proxy.
        auto const take{ [ first ]( std::size_t const i ) -> decltype( auto ) { return std::ranges::iter_move( first + static_cast<std::iter_difference_t<It>>( i ) ); } };
        BOOST_ASSERT( n <= std::numeric_limits<Index>::max() );
        if ( n <= stable_insertion_sort_limit )
        {
            auto const unsigned_key{ [ & ]( auto && element ) noexcept( std::is_nothrow_invocable_v<KeyOf &, decltype( element )> )
            {
                return static_cast<key_uint>( std::bit_cast<key_uint>( key_t{ key_of( element ) } ) ^ order_mask<Order, key_uint> );
            } };
            for ( std::size_t i{ 1 }; i < n; ++i )
            {
                auto const key{ unsigned_key( at( i ) ) };
                if ( !( key < unsigned_key( at( i - 1 ) ) ) )
                    continue;
                std::iter_value_t<It> held( take( i ) );
                auto hole{ i };
                do
                {
                    at( hole ) = take( hole - 1 );
                    --hole;
                } while ( hole != 0 && key < unsigned_key( at( hole - 1 ) ) );
                at( hole ) = std::move( held );
            }
        }
        else
        {
            small_vector<Index, 4096 / sizeof( Index ), scratch_size_t<Index>> perm( static_cast<Index>( n ), no_init );
            argsort_by_key<Algo, Index>
            (
                static_cast<Index>( n ),
                [ & ]( Index const i ) noexcept( std::is_nothrow_invocable_v<KeyOf &, std::iter_reference_t<It>> ) { return key_of( at( i ) ); },
                std::span{ perm },
                Order{}
            );
            permute_in_place( first, std::span{ perm } );
        }
    }
} // namespace key_sort_detail

/// Rearranges the elements of a range in place so that afterwards element k is
/// what element perm[ k ] was - the effect of the permutation argsort_by_key
/// writes. Each element is moved once, and one more is held aside per cycle of
/// the permutation: nothing is allocated, and the elements need only be
/// movable (a move-only or container-owning element is not copied).
/// perm is consumed: it is left the identity permutation.
template <std::ranges::random_access_range Range, std::unsigned_integral Index>
requires( key_sort_detail::movable_in_place<Range> )
void apply_permutation( Range && range, std::span<Index> const perm )
    noexcept( key_sort_detail::nothrow_moves<std::ranges::iterator_t<Range>> )
{
    BOOST_ASSERT( std::ranges::size( range ) == perm.size() );
    key_sort_detail::permute_in_place( key_sort_detail::range_iterator( range ), perm );
}

/// Sorts a range stably - equal keys keep their order, as std::stable_sort
/// leaves them - by the key key_of( element ) computes, in the order of the
/// keys' unsigned reading, ascending unless std::greater<> is passed (see
/// sort_key and key_order). For a range of elements that are costly or
/// impossible to copy (move-only, or owning a container): they are only ever
/// moved, and the sort allocates no buffer of them, which std::stable_sort
/// does.
///  * a short range (up to 20 elements) is insertion sorted, key_of being
///    called a few times per element;
///  * a longer one is argsorted by argsort_by_key, with Algo and on its
///    scratch, and permuted in place by apply_permutation: key_of is called
///    once per element, and a further 4 KiB of the permutation is on the stack
///    (the rest on the heap, so the call is noexcept only where allocation
///    cannot fail, key_of does not throw and the elements move without
///    throwing).
/// A range of more than 2^32 - 1 elements is not supported.
/// A thin forwarder: the work is instantiated per iterator (a contiguous
/// range being the pointer to its elements), not per range, so that a vector,
/// an array, a span and a C array of one element type, sorted by the same key
/// function, share it. The permutation is out of line and further independent
/// of the key function, algorithm and order.
template <key_sort_algo Algo = key_sort_algo::pdq, std::ranges::random_access_range Range, typename KeyOf, key_order Order = std::less<>>
requires( key_sort_detail::movable_in_place<Range> && sort_key<std::remove_cvref_t<std::invoke_result_t<KeyOf &, std::ranges::range_reference_t<Range>>>> )
void stable_sort_by_key( Range && range, KeyOf && key_of, Order = {} )
    noexcept
    (
        key_sort_detail::allocation_nothrow &&
        std::is_nothrow_invocable_v<KeyOf &, std::ranges::range_reference_t<Range>> &&
        key_sort_detail::nothrow_moves<std::ranges::iterator_t<Range>>
    )
{
    key_sort_detail::stable_sort_by_key_n<Algo, Order>( key_sort_detail::range_iterator( range ), std::ranges::size( range ), key_of );
}
namespace key_sort_detail
{
    [[ nodiscard ]] constexpr std::uint64_t low_bits( unsigned const bits ) noexcept { return ( bits >= 64 ) ? ~std::uint64_t{ 0 } : ( ( std::uint64_t{ 1 } << bits ) - 1 ); }

    template <std::random_access_iterator It, typename KeyOf, typename SortBucket>
    void sort_by_key( It const first, It const last, KeyOf & key_of, unsigned const key_bits, unsigned const item_bits, SortBucket & sort_bucket, std::uint32_t const bucket_limit )
    {
        using item_t = std::iter_value_t<It>;
        using diff_t = std::iter_difference_t<It>;
        auto const n{ static_cast<std::size_t>( last - first ) };
        if ( n < 2 )
            return;
        BOOST_ASSERT( key_bits <= 64 );
        BOOST_ASSERT( item_bits <= std::numeric_limits<item_t>::digits );
        BOOST_ASSERT( bucket_limit >= 2 );
        auto const at { [ first ]( std::size_t const i ) noexcept -> decltype( auto ) { return first[ static_cast<diff_t>( i ) ]; } };
        auto const key{ [ &key_of ]( item_t const item ) -> std::uint64_t { return static_cast<std::uint64_t>( key_of( item ) ); } };

        auto const item_mask{ low_bits( item_bits ) };

        // A range of items whose keys agree above their lowest `shift` bits.
        struct range { std::size_t begin, end; unsigned shift; };
        // A depth-first stack: a partition pops one range and pushes at most
        // 256, over at most 8 digits - a couple of thousand entries at most.
        small_vector<range, 64> pending;
        pending.push_back( range{ 0, n, key_bits } );
        small_vector<std::uint64_t, 512> keys; // at most bucket_limit
        while ( !pending.empty() )
        {
            auto const [ begin, end, shift ]{ pending.back() };
            pending.pop_back();
            auto const count{ end - begin };
            if ( ( count <= bucket_limit ) && ( shift + item_bits <= 64 ) )
            {
                auto const key_mask{ low_bits( shift ) };
                auto const size    { static_cast<std::uint32_t>( count ) }; // count <= bucket_limit
                keys.resize( size, no_init );
                for ( std::uint32_t k{ 0 }; k < size; ++k )
                {
                    item_t const item{ at( begin + k ) };
                    BOOST_ASSERT( ( static_cast<std::uint64_t>( item ) & ~item_mask ) == 0 );
                    // With 64-bit items the keys are decided (shift 0) and
                    // nothing is shifted: a shift by 64 is undefined.
                    auto const high{ ( item_bits < 64 ) ? ( ( key( item ) & key_mask ) << item_bits ) : std::uint64_t{ 0 } };
                    keys[ k ] = high | static_cast<std::uint64_t>( item );
                }
                sort_bucket( std::span<std::uint64_t>{ keys } );
                for ( std::uint32_t k{ 0 }; k < size; ++k )
                    at( begin + k ) = static_cast<item_t>( keys[ k ] & item_mask );
                continue;
            }
            if ( shift == 0 )
            {
                // equal keys, too many to gather: order the items themselves
                vm::sort( first + static_cast<diff_t>( begin ), first + static_cast<diff_t>( end ), std::less<>{} );
                continue;
            }
            // Partition in place on the next digit (American flag sort).
            constexpr unsigned digit_bits{ 8 };
            auto const bits      { std::min( digit_bits, shift ) };
            auto const below     { shift - bits };
            auto const digits    { std::uint32_t{ 1 } << bits };
            auto const digit_mask{ digits - 1 };
            auto const digit_of  { [ & ]( item_t const item ) { return static_cast<std::uint32_t>( key( item ) >> below ) & digit_mask; } };
            std::array<std::size_t, ( 1U << digit_bits ) + 1> starts{};
            for ( std::size_t k{ begin }; k < end; ++k )
                ++starts[ digit_of( at( k ) ) + 1 ];
            for ( std::uint32_t d{ 0 }; d < digits; ++d )
                starts[ d + 1 ] += starts[ d ];
            std::array<std::size_t, 1U << digit_bits> heads;
            std::copy_n( starts.begin(), digits, heads.begin() );
            for ( std::uint32_t d{ 0 }; d < digits; ++d )
            {
                while ( heads[ d ] < starts[ d + 1 ] )
                {
                    item_t item{ at( begin + heads[ d ] ) };
                    for ( auto digit{ digit_of( item ) }; digit != d; digit = digit_of( item ) )
                        std::swap( item, at( begin + heads[ digit ]++ ) );
                    at( begin + heads[ d ]++ ) = item;
                }
            }
            for ( std::uint32_t d{ 0 }; d < digits; ++d )
            {
                if ( starts[ d + 1 ] - starts[ d ] > 1 )
                    pending.push_back( range{ begin + starts[ d ], begin + starts[ d + 1 ], below } );
            }
        }
    }
} // namespace key_sort_detail

/// The most items sort_by_key gathers keys for at once: 32 MiB of them.
inline constexpr std::uint32_t sort_by_key_bucket_limit{ std::uint32_t{ 1 } << 22 };

/// Sorts the unsigned integers in [first, last) - typically indices of rows or
/// elements kept elsewhere - in place, by the unsigned integer key_of( item ),
/// ascending, equal keys by ascending item, with scratch memory bounded
/// however many items there are. Every key must be below 2^key_bits (key_bits
/// at most 64) and every item below 2^item_bits: the caller knows both bounds
/// (for indices, the size of what they index) more cheaply than a pass over
/// the items would find them. Every pass is part of the sort: none only
/// measures the items, and none checks whether they are in order already -
/// a caller that expects sorted input checks it first, as cheaply as its data
/// allows.
///  * A range of at most bucket_limit items, whose keys (the bits of them not
///    yet decided) and items fit together in 64 bits, is gathered as the
///    integers key << item_bits | item and those are sorted - by the sort_keys
///    worker of Algo, or by sort_bucket in the second overload.
///  * A larger range is first partitioned in place on the next 8 bits of its
///    keys, most significant first (American flag sort), and each part is
///    then sorted the same way; so is a range whose keys and items do not fit
///    together yet.
/// The scratch storage holds at most bucket_limit keys (a 32-bit count: a
/// bucket of 2^32 keys would take 32 GiB), its first 4 KiB on the stack. key_of is called a few times per item and pass, so it should be
/// cheap. Unlike argsort_by_key, which sorts the indices 0..n-1 and gathers a
/// key for every one of them, this sorts any range of items and never more
/// than a bucket at a time.
template <key_sort_algo Algo = key_sort_algo::pdq, std::random_access_iterator It, typename KeyOf>
requires( std::unsigned_integral<std::iter_value_t<It>> && std::unsigned_integral<std::remove_cvref_t<std::invoke_result_t<KeyOf &, std::iter_value_t<It>>>> )
void sort_by_key( It const first, It const last, KeyOf && key_of, unsigned const key_bits, unsigned const item_bits, std::uint32_t const bucket_limit = sort_by_key_bucket_limit )
    noexcept( key_sort_detail::allocation_nothrow && key_sort_detail::key_sort_nothrow<Algo> && std::is_nothrow_invocable_v<KeyOf &, std::iter_value_t<It>> )
{
    auto sort_bucket{ []( std::span<std::uint64_t> const keys ) noexcept( key_sort_detail::key_sort_nothrow<Algo> ) { std::ignore = key_sort_detail::sort_uints<Algo>( keys, false ); } };
    key_sort_detail::sort_by_key( first, last, key_of, key_bits, item_bits, sort_bucket, bucket_limit );
}

/// sort_by_key with the gathered 64-bit integers sorted by sort_bucket, a
/// callable taking a std::span<std::uint64_t> - for a worker the caller keeps
/// out of line, e.g. to keep the radix algorithm's headers out of its own.
template <std::random_access_iterator It, typename KeyOf, typename SortBucket>
requires( std::unsigned_integral<std::iter_value_t<It>> && std::unsigned_integral<std::remove_cvref_t<std::invoke_result_t<KeyOf &, std::iter_value_t<It>>>> && std::invocable<SortBucket &, std::span<std::uint64_t>> )
void sort_by_key( It const first, It const last, KeyOf && key_of, unsigned const key_bits, unsigned const item_bits, SortBucket && sort_bucket, std::uint32_t const bucket_limit = sort_by_key_bucket_limit )
    noexcept( key_sort_detail::allocation_nothrow && std::is_nothrow_invocable_v<KeyOf &, std::iter_value_t<It>> && std::is_nothrow_invocable_v<SortBucket &, std::span<std::uint64_t>> )
{
    key_sort_detail::sort_by_key( first, last, key_of, key_bits, item_bits, sort_bucket, bucket_limit );
}

PSI_WARNING_DISABLE_POP()

//------------------------------------------------------------------------------
} // namespace psi::vm
//------------------------------------------------------------------------------
