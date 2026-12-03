////////////////////////////////////////////////////////////////////////////////
/// psi::vm::inplace_merge test suite
///
/// Every merge is checked for exact agreement with std::stable_sort of the
/// concatenated runs, so the tests also check stability: each element carries
/// its input position, and equal keys must keep their input order. The inputs
/// cover every path of the merge: run length ratios on both sides of each
/// loop's threshold, scratch storage from none to more than both runs, a key
/// too large for the stack buffer (so no scratch storage at all), and key
/// patterns from random to all equal. The block merge (both runs much longer
/// than the scratch storage) is also called directly with small scratch
/// storage, which reaches each of its paths with short runs.
////////////////////////////////////////////////////////////////////////////////

#include <psi/vm/inplace_merge.hpp>

#include <gtest/gtest.h>

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <functional>
#include <memory>
#include <numeric>
#include <random>
#include <string>
#include <type_traits>
#include <utility>
#include <vector>
//------------------------------------------------------------------------------
namespace psi::vm
{
//------------------------------------------------------------------------------

namespace
{
    // 8 bytes: small enough for the merge loop without data dependent branches
    struct small_key { std::uint32_t key; std::uint32_t index; };
    // 64 bytes: the plain merge loop
    struct wide_key  { std::uint32_t key; std::uint32_t index; std::uint64_t padding[ 7 ]; };
    // 4 KiB: too large for the stack buffer, so a merge without scratch storage
    // rotates all the way down
    struct huge_key  { std::uint32_t key; std::uint32_t index; std::uint8_t padding[ 4088 ]; };

    // Not trivially copyable: the text lives on the heap, and the live count
    // catches objects that the merge leaks or destroys twice.
    struct tracked_key
    {
        static inline int live{ 0 };

        std::uint32_t key;
        std::uint32_t index;
        std::string   text;

        tracked_key( std::uint32_t const k, std::uint32_t const i ) : key{ k }, index{ i }, text( 40, static_cast<char>( 'a' + k % 26 ) ) { ++live; }
        tracked_key( tracked_key const & other ) : key{ other.key }, index{ other.index }, text{ other.text } { ++live; }
        tracked_key( tracked_key && other ) noexcept : key{ other.key }, index{ other.index }, text{ std::move( other.text ) } { ++live; }
        tracked_key & operator=( tracked_key const & ) = default;
        tracked_key & operator=( tracked_key && ) noexcept = default;
        ~tracked_key() { --live; }
    };

    // Move only: the key itself lives on the heap.
    struct move_only_key
    {
        std::unique_ptr<std::uint32_t> key;
        std::uint32_t                  index;
    };

    // A scalar key for comparator erasure (which requires one): the key sits in
    // the upper half and the input position in the lower half.
    using packed_key = std::uint64_t;

    template <typename T> T make( std::uint32_t const key, std::uint32_t const index )
    {
        if constexpr ( std::is_same_v<T, packed_key> ) return ( packed_key{ key } << 32 ) | index;
        else if constexpr ( std::is_same_v<T, move_only_key> ) return { std::make_unique<std::uint32_t>( key ), index };
        else if constexpr ( std::is_same_v<T, tracked_key> ) return { key, index };
        else { T value{}; value.key = key; value.index = index; return value; }
    }
    template <typename T> std::uint32_t key_of( T const & value ) noexcept
    {
        if constexpr ( std::is_same_v<T, packed_key> ) return static_cast<std::uint32_t>( value >> 32 );
        else if constexpr ( std::is_same_v<T, move_only_key> ) return *value.key;
        else return value.key;
    }
    template <typename T> std::uint32_t index_of( T const & value ) noexcept
    {
        if constexpr ( std::is_same_v<T, packed_key> ) return static_cast<std::uint32_t>( value );
        else return value.index;
    }

    struct key_less
    {
        template <typename T>
        bool operator()( T const & a, T const & b ) const noexcept { return key_of( a ) < key_of( b ); }
    };

    enum class pattern { random, few_keys, all_equal, right_after_left, right_before_left, clustered, alternating };

    // The keys of a left run of leftSize and a right run of rightSize, each sorted.
    std::vector<std::uint32_t> make_keys( pattern const shape, std::size_t const leftSize, std::size_t const rightSize, std::mt19937 & rng )
    {
        std::vector<std::uint32_t> keys( leftSize + rightSize );
        auto const uniform{ [ & ]( std::uint32_t const lo, std::uint32_t const hi ) { return std::uniform_int_distribution<std::uint32_t>{ lo, hi }( rng ); } };
        for ( std::size_t i{ 0 }; i < keys.size(); ++i ) {
            bool const right{ i >= leftSize };
            switch ( shape ) {
                case pattern::random           : keys[ i ] = uniform( 0, 1'000'000 ); break;
                case pattern::few_keys         : keys[ i ] = uniform( 0, 7 ); break;
                case pattern::all_equal        : keys[ i ] = 42; break;
                case pattern::right_after_left : keys[ i ] = right ? uniform( 1000, 2000 ) : uniform( 0, 1000 ); break;
                case pattern::right_before_left: keys[ i ] = right ? uniform( 0, 1000 ) : uniform( 1000, 2000 ); break;
                case pattern::clustered        : keys[ i ] = right ? uniform( 500'000, 510'000 ) : uniform( 0, 1'000'000 ); break;
                case pattern::alternating      : keys[ i ] = static_cast<std::uint32_t>( right ? 2 * ( i - leftSize ) + 1 : 2 * i ); break;
            }
        }
        std::sort( keys.begin(), keys.begin() + static_cast<std::ptrdiff_t>( leftSize ) );
        std::sort( keys.begin() + static_cast<std::ptrdiff_t>( leftSize ), keys.end() );
        return keys;
    }

    // The merge through the public interface, or (direct) the merge behind it
    // with exactly the given scratch storage, without the stack buffer that
    // replaces small scratch storage.
    template <typename T, comparator_erasure Erasure, bool direct = false>
    void check_merge( std::vector<std::uint32_t> const & keys, std::size_t const leftSize, std::size_t const bufferSize )
    {
        std::vector<T> values;
        values.reserve( keys.size() );
        for ( std::size_t i{ 0 }; i < keys.size(); ++i )
            values.push_back( make<T>( keys[ i ], static_cast<std::uint32_t>( i ) ) );

        // The left run comes first, so a stable sort of the concatenation is
        // the stable merge.
        std::vector<std::uint32_t> expected( keys.size() );
        std::iota( expected.begin(), expected.end(), 0u );
        std::ranges::stable_sort( expected, [ & ]( std::uint32_t const a, std::uint32_t const b ) { return keys[ a ] < keys[ b ]; } );

        std::allocator<T> allocator;
        T * const buffer{ bufferSize ? allocator.allocate( bufferSize ) : nullptr };
        if constexpr ( direct ) {
            key_less comp;
            detail::stable_merge::merge( values.data(), values.data() + leftSize, values.data() + values.size(), comp, buffer, bufferSize );
        } else {
            vm::inplace_merge<Erasure>( values.begin(), values.begin() + static_cast<std::ptrdiff_t>( leftSize ), values.end(), key_less{}, buffer, bufferSize );
        }
        if ( buffer )
            allocator.deallocate( buffer, bufferSize );

        for ( std::size_t i{ 0 }; i < values.size(); ++i ) {
            if ( index_of( values[ i ] ) != expected[ i ] ) {
                ADD_FAILURE() << "left " << leftSize << ", right " << keys.size() - leftSize << ", buffer " << bufferSize
                              << ": position " << i << " holds input " << index_of( values[ i ] ) << ", expected " << expected[ i ];
                return;
            }
        }
    }

    // Run lengths that cross the thresholds of each merge loop (ratios 1, 2,
    // 3, 15, 16, 64, 128, 1024 and more, in both directions) and the edge
    // cases of empty and single element runs.
    constexpr std::pair<std::size_t, std::size_t> run_sizes[]
    {
        {     0,     0 }, {     0,     5 }, {     5,     0 }, {     1,     1 }, {     1,    40 }, {    40,     1 },
        {     2,     2 }, {     3,    50 }, {    50,     3 }, {   100,   100 }, {   200,   100 }, {   100,   200 },
        {   300,   100 }, {   100,   300 }, {  1500,   100 }, {  1600,   100 }, {   100,  1600 }, {  1000,  1000 },
        {   700,    10 }, {    10,   700 }, {  1400,    10 }, {    10,  1400 }, { 30000,    12 }, {    12, 30000 },
        {  5000,   997 }, {  3000,     7 }, {     7,  3000 }, { 20000,    40 }, {    40, 20000 }, { 12000,  4000 },
        // Both runs longer than four times the stack buffer of keys up to 8
        // bytes, or of 16 bytes: the block merge.
        { 50000, 20000 }, { 20000, 50000 }, { 40000, 40000 }, { 70000,  9000 },
    };

    // No scratch storage, one element, a little, about the square root of the
    // total, half of the shorter run, exactly the shorter run and more than both.
    std::vector<std::size_t> buffer_sizes( std::size_t const leftSize, std::size_t const rightSize )
    {
        std::size_t const shorter{ std::min( leftSize, rightSize ) };
        std::vector<std::size_t> sizes{ 0, 1, 16, static_cast<std::size_t>( std::sqrt( double( leftSize + rightSize ) ) ), shorter / 2, shorter, leftSize + rightSize + 1 };
        std::ranges::sort( sizes );
        auto const [ first, last ]{ std::ranges::unique( sizes ) };
        sizes.erase( first, last );
        return sizes;
    }

    template <typename T, comparator_erasure Erasure = comparator_erasure::never>
    void check_all( std::size_t const maxTotal )
    {
        std::mt19937 rng{ 20261130 };
        for ( auto const shape : { pattern::random, pattern::few_keys, pattern::all_equal, pattern::right_after_left, pattern::right_before_left, pattern::clustered, pattern::alternating } ) {
            for ( auto const [ leftSize, rightSize ] : run_sizes ) {
                if ( leftSize + rightSize > maxTotal )
                    continue;
                auto const keys{ make_keys( shape, leftSize, rightSize, rng ) };
                for ( auto const bufferSize : buffer_sizes( leftSize, rightSize ) )
                    check_merge<T, Erasure>( keys, leftSize, bufferSize );
            }
        }
    }
} // anonymous namespace

TEST( inplace_merge, small_keys          ) { check_all<small_key    >( 100'000 ); }
TEST( inplace_merge, wide_keys           ) { check_all<wide_key     >( 100'000 ); }
TEST( inplace_merge, huge_keys           ) { check_all<huge_key     >(   2'000 ); }
TEST( inplace_merge, move_only_keys      ) { check_all<move_only_key>( 100'000 ); }
TEST( inplace_merge, scalar_keys         ) { check_all<packed_key   >( 100'000 ); }
TEST( inplace_merge, erased_comparator   ) { check_all<packed_key, comparator_erasure::always>( 100'000 ); }

TEST( inplace_merge, non_trivially_copyable_keys )
{
    check_all<tracked_key>( 100'000 );
    EXPECT_EQ( tracked_key::live, 0 );
}

// The block merge with small scratch storage, called directly so that the
// stack buffer does not replace the scratch storage. The run lengths cover
// left runs shorter and longer than the right run, both irregular end blocks
// present and absent, and a left run of more blocks than the block merge
// tracks with 16 elements of scratch storage (which splits the merge first).
template <typename T>
void check_block_merge()
{
    std::mt19937 rng{ 5 };
    constexpr std::pair<std::size_t, std::size_t> sizes[]{ { 64, 64 }, { 100, 300 }, { 300, 100 }, { 1000, 1000 }, { 1024, 512 }, { 2000, 64 }, { 64, 2000 }, { 5000, 4000 }, { 40000, 3000 }, { 70000, 2000 } };
    for ( auto const shape : { pattern::random, pattern::few_keys, pattern::all_equal, pattern::right_after_left, pattern::right_before_left, pattern::clustered, pattern::alternating } )
        for ( auto const [ leftSize, rightSize ] : sizes )
            for ( std::size_t const bufferSize : { std::size_t{ 16 }, std::size_t{ 17 }, std::size_t{ 32 } } )
                check_merge<T, comparator_erasure::never, true>( make_keys( shape, leftSize, rightSize, rng ), leftSize, bufferSize );
}

TEST( inplace_merge, block_merge_small_keys     ) { check_block_merge<small_key    >(); }
TEST( inplace_merge, block_merge_move_only_keys ) { check_block_merge<move_only_key>(); }
TEST( inplace_merge, block_merge_non_trivially_copyable_keys )
{
    check_block_merge<tracked_key>();
    EXPECT_EQ( tracked_key::live, 0 );
}

// The merges with a floating run: the shorter run one to four times as long as
// the scratch storage, called directly. The ring of the scratch storage wraps
// around, and the elements in place move down to the other run (or up), many
// times with the smaller buffers.
template <typename T>
void check_floating_merge()
{
    std::mt19937 rng{ 7 };
    constexpr std::pair<std::size_t, std::size_t> sizes[]{ { 1000, 1000 }, { 3000, 500 }, { 500, 3000 }, { 20000, 400 }, { 400, 20000 }, { 2000, 1900 } };
    for ( auto const shape : { pattern::random, pattern::few_keys, pattern::all_equal, pattern::right_after_left, pattern::right_before_left, pattern::clustered, pattern::alternating } ) {
        for ( auto const [ leftSize, rightSize ] : sizes ) {
            std::size_t const shorter{ std::min( leftSize, rightSize ) };
            for ( std::size_t const bufferSize : { shorter / 4 + 1, shorter / 3, shorter / 2, shorter / 2 + 1, shorter - 1 } )
                check_merge<T, comparator_erasure::never, true>( make_keys( shape, leftSize, rightSize, rng ), leftSize, bufferSize );
        }
    }
}

TEST( inplace_merge, floating_merge_small_keys     ) { check_floating_merge<small_key    >(); }
TEST( inplace_merge, floating_merge_wide_keys      ) { check_floating_merge<wide_key     >(); }
TEST( inplace_merge, floating_merge_move_only_keys ) { check_floating_merge<move_only_key>(); }
TEST( inplace_merge, floating_merge_non_trivially_copyable_keys )
{
    check_floating_merge<tracked_key>();
    EXPECT_EQ( tracked_key::live, 0 );
}

// Random block merges with every density of equal keys, from all keys equal
// to all keys distinct.
TEST( inplace_merge, block_merge_random_differential )
{
    std::mt19937 rng{ 13 };
    for ( int round{ 0 }; round < 2000; ++round ) {
        std::size_t const total     { std::uniform_int_distribution<std::size_t>{ 0, round < 1900 ? 3'000u : 60'000u }( rng ) };
        std::size_t const leftSize  { std::uniform_int_distribution<std::size_t>{ 0, total }( rng ) };
        std::size_t const bufferSize{ std::uniform_int_distribution<std::size_t>{ 0, 64 }( rng ) };
        std::uint32_t const distinct{ 1u << std::uniform_int_distribution<int>{ 0, 20 }( rng ) };
        std::vector<std::uint32_t> keys( total );
        for ( auto & key : keys )
            key = std::uniform_int_distribution<std::uint32_t>{ 0, distinct - 1 }( rng );
        std::sort( keys.begin(), keys.begin() + static_cast<std::ptrdiff_t>( leftSize ) );
        std::sort( keys.begin() + static_cast<std::ptrdiff_t>( leftSize ), keys.end() );
        check_merge<small_key, comparator_erasure::never, true>( keys, leftSize, bufferSize );
    }
}

// Larger random merges than the path tests, against std::merge.
TEST( inplace_merge, random_differential )
{
    std::mt19937 rng{ 7 };
    for ( int round{ 0 }; round < 300; ++round ) {
        std::size_t const total    { std::uniform_int_distribution<std::size_t>{ 0, round < 250 ? 2'000u : 200'000u }( rng ) };
        std::size_t const leftSize { std::uniform_int_distribution<std::size_t>{ 0, total }( rng ) };
        std::size_t const shorter  { std::min( leftSize, total - leftSize ) };
        std::size_t const bufferMax{ round % 3 == 0 ? std::size_t{ 0 } : shorter + 2 };
        std::size_t const bufferSize{ std::uniform_int_distribution<std::size_t>{ 0, bufferMax }( rng ) };
        auto const keys{ make_keys( round % 2 ? pattern::random : pattern::few_keys, leftSize, total - leftSize, rng ) };
        check_merge<small_key, comparator_erasure::never>( keys, leftSize, bufferSize );
    }
}

// A short run merged into a long one takes far fewer comparisons than a linear
// merge.
TEST( inplace_merge, galloping_comparison_count )
{
    std::mt19937 rng{ 3 };
    std::size_t const leftSize{ 100'000 };
    std::size_t const rightSize{ 8 };
    auto const keys{ make_keys( pattern::random, leftSize, rightSize, rng ) };
    std::vector<small_key> values;
    for ( std::size_t i{ 0 }; i < keys.size(); ++i )
        values.push_back( make<small_key>( keys[ i ], static_cast<std::uint32_t>( i ) ) );
    std::size_t comparisons{ 0 };
    auto const counting{ [ & ]( small_key const & a, small_key const & b ) noexcept { ++comparisons; return a.key < b.key; } };
    small_key buffer[ rightSize ];
    vm::inplace_merge( values.begin(), values.begin() + static_cast<std::ptrdiff_t>( leftSize ), values.end(), counting, buffer, rightSize );
    EXPECT_TRUE( std::ranges::is_sorted( values, key_less{} ) );
    EXPECT_LT( comparisons, std::size_t{ 1'000 } ) << "a linear merge would take about " << leftSize;
}

// The merge gallops from a lower run length ratio when each comparison is a
// call: through a function pointer, or through the erased comparator, which
// says so. Other comparators with state are inlined like stateless ones.
TEST( inplace_merge, comparators_that_call )
{
    namespace sm = detail::stable_merge;
    static_assert(  sm::calls_to_compare<erased_ref_predicate<wide_key>> );
    static_assert(  sm::calls_to_compare<bool ( * )( wide_key const &, wide_key const & ) noexcept> );
    static_assert( !sm::calls_to_compare<key_less> );
    std::uint32_t offset{ 0 };
    auto const withState{ [ &offset ]( wide_key const & a, wide_key const & b ) noexcept { return a.key + offset < b.key + offset; } };
    static_assert( !sm::calls_to_compare<decltype( withState )> );
    EXPECT_TRUE( withState( make<wide_key>( 1, 0 ), make<wide_key>( 2, 1 ) ) );
}

// The container overload uses the spare capacity as scratch storage. Under
// AddressSanitizer std::vector may mark that capacity as inaccessible, and the
// merge must neither trip over that marking nor lose it.
TEST( inplace_merge, container_spare_capacity )
{
    std::mt19937 rng{ 11 };
    for ( std::size_t const spare : { std::size_t{ 0 }, std::size_t{ 3 }, std::size_t{ 500 }, std::size_t{ 5000 } } ) {
        for ( auto const [ leftSize, rightSize ] : { std::pair<std::size_t, std::size_t>{ 4000, 1000 }, { 1000, 4000 }, { 3000, 3000 }, { 4000, 20 } } ) {
            auto const keys{ make_keys( pattern::random, leftSize, rightSize, rng ) };
            std::vector<std::uint32_t> values;
            values.reserve( keys.size() + spare );
            values.assign( keys.begin(), keys.end() );
            std::vector<std::uint32_t> expected( keys.size() );
            std::merge( keys.begin(), keys.begin() + static_cast<std::ptrdiff_t>( leftSize ), keys.begin() + static_cast<std::ptrdiff_t>( leftSize ), keys.end(), expected.begin() );

            vm::inplace_merge( values, leftSize, std::less<>{} );
            EXPECT_EQ( values, expected );
            // The vector still works normally afterwards, including its spare capacity.
            values.push_back( 1 );
            values.pop_back();
            EXPECT_EQ( values, expected );
        }
    }
}

// Constant evaluation takes std::inplace_merge, which is constexpr since C++26.
#if __cpp_lib_constexpr_algorithms >= 202306L
constexpr bool merges_at_compile_time() noexcept
{
    int values[]{ 1, 4, 9, 2, 3, 10 };
    vm::inplace_merge( std::begin( values ), std::begin( values ) + 3, std::end( values ), std::less<>{} );
    return std::is_sorted( std::begin( values ), std::end( values ) );
}
static_assert( merges_at_compile_time() );
#endif

//------------------------------------------------------------------------------
} // namespace psi::vm
//------------------------------------------------------------------------------
