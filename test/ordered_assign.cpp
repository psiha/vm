////////////////////////////////////////////////////////////////////////////////
/// publish(), the ordered assign() that it calls, and the check that goes with
/// them: threads read a value that the first of them builds.
///
/// The tests with several threads prove little without ThreadSanitizer: build
/// with -fsanitize=thread to have a wrong order of the writes reported. The
/// workflow's ThreadSanitizer job selects them by `ordered_assign` in their
/// names.
////////////////////////////////////////////////////////////////////////////////
//------------------------------------------------------------------------------
#include <psi/vm/allocators/crt.hpp>
#include <psi/vm/containers/box.hpp>
#include <psi/vm/containers/fc_vector.hpp>
#include <psi/vm/containers/heap_vector.hpp>
#include <psi/vm/containers/small_vector.hpp>
#include <psi/vm/containers/storage/mmap_threshold.hpp>
#include <psi/vm/containers/thin_vector.hpp>
#include <psi/vm/containers/vm_vector.hpp>

#include <gtest/gtest.h>

#include <atomic>
#include <cstdint>
#include <exception>
#include <forward_list>
#include <memory>
#include <mutex>
#include <stdexcept>
#include <string>
#include <thread>
#include <utility>
#include <vector>
//------------------------------------------------------------------------------
namespace psi::vm
{
//------------------------------------------------------------------------------
namespace
{
    template <typename T>
    concept has_ordered_assign = requires( T target, T source ) { target.assign( std::move( source ), std::memory_order_release ); };
    template <typename T>
    concept has_publish = requires( T target, T source ) { target.publish( std::move( source ) ); };

    template <typename T>
    constexpr bool fillable{ has_ordered_assign<T> && has_publish<T> };
    template <typename T>
    constexpr bool not_fillable{ !has_ordered_assign<T> && !has_publish<T> };

    static_assert( fillable<box<std::string>> );
    static_assert( fillable<box<std::unique_ptr<int>, box_options{ .copyable = false }>> );
    // never empty
    static_assert( not_fillable<box<std::string, box_options{ .empty_by_default = false }>> );
    static_assert( not_fillable<box<std::string, box_options{ .empty_by_default = false, .shallow_moves = true }>> );
    // the source keeps its value
    static_assert( not_fillable<box<std::string, box_options{ .shallow_moves = false }>> );

    template <typename T>
    concept has_ordered_data = requires( T const v ) { v.data( std::memory_order_acquire ); };

    using ints = std::uint32_t;
    static_assert(     fillable<thin_vector<ints>>           &&  has_ordered_data<thin_vector<ints>> );
    static_assert(     fillable<heap_vector<ints>>           &&  has_ordered_data<heap_vector<ints>> );
    static_assert( not_fillable<fc_vector<ints, 4>>          && !has_ordered_data<fc_vector<ints, 4>> );
    static_assert( not_fillable<small_vector<ints, 4>>       && !has_ordered_data<small_vector<ints, 4>> );
    static_assert( not_fillable<mmap_threshold_vector<ints>> && !has_ordered_data<mmap_threshold_vector<ints>> );
    static_assert( not_fillable<vm_vector<ints>>             && !has_ordered_data<vm_vector<ints>> );

    // An allocator with state: it moves with the block.
    struct numbered_allocator : crt_allocator<std::byte, std::uint32_t>
    {
        std::uint32_t number{ 0 };
    };

    struct header { std::uint32_t value{ 5 }; };

    using uncached_vector = heap_vector<std::uint32_t, std::size_t, heap_options{ .cache_capacity = false }>;

    struct throwing_header
    {
        static constexpr bool is_trivially_moveable{ true };
        static inline    bool armed{ false }; // the next constructor throws

        throwing_header() { if ( std::exchange( armed, false ) ) throw std::runtime_error{ "header" }; }

        int value{ 4 };
    };

    struct alignas( 64 ) over_aligned
    {
        over_aligned( std::uint32_t const v ) : value{ v }, copy{ v } {}
        bool operator==( std::uint32_t const v ) const { return ( value == v ) && ( copy == v ); }
        std::uint64_t value;
        std::uint64_t copy;
    };

    // How the test with several threads checks, makes and reads each type.
    template <typename Value>
    struct access;

    template <typename T>
    struct access<box<T>>
    {
        static bool   filled( box<T> const & b, std::memory_order const order ) { return !b.empty( order ); }
        static box<T> make  ( std::uint32_t const n ) { return box<T>{ T( n ) }; }
        static bool   holds ( box<T> const & b, std::uint32_t const n ) { return *b == n; }
    };

    template <typename Storage, geometric_growth growth, bool incomplete>
    struct access<vector<Storage, growth, incomplete>>
    {
        using V = vector<Storage, growth, incomplete>;

        static bool filled( V const & v, std::memory_order const order ) { return v.data( order ) != nullptr; }
        static V    make  ( std::uint32_t const n ) // n elements: none is a value too
        {
            V v;
            for ( std::uint32_t i{ 0 }; i < n; ++i )
                v.push_back( typename V::value_type( n + i ) );
            if constexpr ( requires { v.header().value; } )
                if ( n )
                    v.header().value = n;
            return v;
        }
        static bool holds( V const & v, std::uint32_t const n )
        {
            if ( v.size() != n || v.capacity() < n )
                return false;
            if constexpr ( requires { v.header().value; } )
                if ( v.header().value != ( n ? n : header{}.value ) )
                    return false;
            for ( std::uint32_t i{ 0 }; i < n; ++i )
                if ( !( v[ i ] == n + i ) )
                    return false;
            return true;
        }
    };
} // anonymous namespace


template <typename Value>
class ordered_assign : public testing::Test {};

using shared_values = testing::Types<
    box<std::uint32_t>,
    box<over_aligned>,
    thin_vector<std::uint32_t>,
    thin_vector<over_aligned>,
    thin_vector<std::uint32_t, std::uint32_t, header>,
    heap_vector<std::uint32_t>,
    heap_vector<over_aligned>,
    uncached_vector
>;
TYPED_TEST_SUITE( ordered_assign, shared_values );

TYPED_TEST( ordered_assign, readers_find_nothing_or_the_whole_value )
{
    using value = access<TypeParam>;

    std::uint32_t constexpr rounds { 300 };
    std::uint32_t constexpr threads{ 4 };

    std::uint32_t                builds{ 0 };
    std::atomic  <std::uint32_t> wrong { 0 };
    for ( std::uint32_t round{ 0 }; round < rounds; ++round )
    {
        auto const        n{ round % 5 };
        TypeParam         shared;
        std::mutex        building;
        std::atomic<bool> start{ false };

        auto const get
        {
            [ & ]() -> TypeParam const &
            {
                if ( !value::filled( shared, std::memory_order_acquire ) )
                {
                    std::lock_guard const lock{ building };
                    if ( !value::filled( shared, std::memory_order_relaxed ) )
                    {
                        shared.assign( value::make( n ), std::memory_order_release );
                        ++builds;
                    }
                }
                return shared;
            }
        };

        std::vector<std::thread> readers;
        for ( std::uint32_t t{ 0 }; t < threads; ++t )
        {
            readers.emplace_back( [ & ]
            {
                while ( !start.load( std::memory_order_acquire ) ) {}
                for ( std::uint32_t i{ 0 }; i < 20; ++i )
                    if ( !value::holds( get(), n ) )
                        ++wrong;
            } );
        }
        start.store( true, std::memory_order_release );
        for ( auto & reader : readers )
            reader.join();
    }
    EXPECT_EQ( builds, rounds );
    EXPECT_EQ( wrong , 0U     );
}

// In the test above, a reader that finds nothing takes the mutex, which by itself
// orders it after the fill. These readers never take it: the pointer is all they
// have.
TYPED_TEST( ordered_assign, a_reader_that_only_checks_sees_the_whole_value )
{
    using value = access<TypeParam>;

    std::uint32_t constexpr rounds { 300 };
    std::uint32_t constexpr threads{ 4 };

    std::atomic<std::uint32_t> wrong{ 0 };
    for ( std::uint32_t round{ 0 }; round < rounds; ++round )
    {
        auto const                 n{ round % 5 };
        TypeParam                  shared;
        std::atomic<std::uint32_t> started{ 0 }; // relaxed: it orders nothing
        std::atomic<bool>          give_up{ false }; // relaxed too

        std::vector<std::thread> readers;
        for ( std::uint32_t t{ 0 }; t < threads; ++t )
        {
            readers.emplace_back( [ & ]
            {
                started.fetch_add( 1, std::memory_order_relaxed );
                while ( !value::filled( shared, std::memory_order_acquire ) )
                {
                    if ( give_up.load( std::memory_order_relaxed ) )
                        return;
                    std::this_thread::yield();
                }
                if ( !value::holds( shared, n ) )
                    ++wrong;
            } );
        }
        while ( started.load( std::memory_order_relaxed ) != threads )
            std::this_thread::yield();
        // The readers poll until the value is there: if it does not get there,
        // tell them to stop, so that the test fails instead of hanging.
        try { shared.publish( value::make( n ) ); }
        catch ( std::exception const & failure ) { ADD_FAILURE() << failure.what(); }
        if ( !value::filled( shared, std::memory_order_relaxed ) )
        {
            give_up.store( true, std::memory_order_relaxed );
            ++wrong;
        }
        for ( auto & reader : readers )
            reader.join();
    }
    EXPECT_EQ( wrong, 0U );
}

TEST( ordered_assign_box, hands_over_the_value )
{
    box<over_aligned> source{ over_aligned{ 7 } };
    auto const * const value{ &*source };
    box<over_aligned> target;
    EXPECT_TRUE( target.empty( std::memory_order_acquire ) );
    target.publish( std::move( source ) );
    EXPECT_TRUE ( source.empty( std::memory_order_acquire ) );
    EXPECT_FALSE( target.empty( std::memory_order_acquire ) );
    EXPECT_EQ   ( &*target, value );
}

template <typename Vector>
class ordered_assign_vector : public testing::Test {};

using filled_vectors = testing::Types<
    thin_vector<std::uint32_t>,
    thin_vector<over_aligned>,
    thin_vector<std::uint32_t, std::uint32_t, header>,
    heap_vector<std::uint32_t>,
    heap_vector<over_aligned>,
    uncached_vector
>;
TYPED_TEST_SUITE( ordered_assign_vector, filled_vectors );

TYPED_TEST( ordered_assign_vector, hands_over_the_block )
{
    using value = access<TypeParam>;
    auto source{ value::make( 9 ) };
    source.reserve( 50 );
    auto const * const elements{ source.data() };
    auto         const capacity{ source.capacity() };
    TypeParam target;
    EXPECT_EQ( target.data( std::memory_order_acquire ), nullptr );
    target.publish( std::move( source ) );
    EXPECT_EQ  ( target.data( std::memory_order_acquire ), elements );
    EXPECT_EQ  ( target.capacity(), capacity );
    EXPECT_TRUE( value::holds( target, 9 ) );
    EXPECT_EQ  ( source.data( std::memory_order_acquire ), nullptr );
    EXPECT_EQ  ( source.size    (), 0U );
    EXPECT_EQ  ( source.capacity(), 0U );
}

TYPED_TEST( ordered_assign_vector, filled_with_no_elements_is_filled )
{
    using value = access<TypeParam>;

    TypeParam never_allocated;
    TypeParam shrunk;
    shrunk.reserve( 1 );
    shrunk.shrink_to_fit(); // may free the block
    for ( auto * const source : { &never_allocated, &shrunk } )
    {
        TypeParam target;
        target.publish( std::move( *source ) );
        EXPECT_NE  ( target.data( std::memory_order_acquire ), nullptr );
        EXPECT_TRUE( value::holds( target, 0 ) );

        TypeParam const plain_copy{ target };
        TypeParam       copy;
        copy.assign( TypeParam{ plain_copy }, std::memory_order_release );
        EXPECT_NE  ( copy.data( std::memory_order_acquire ), nullptr );
        EXPECT_TRUE( value::holds( copy, 0 ) );

        target.clear();
        EXPECT_NE( target.data( std::memory_order_acquire ), nullptr );
        target = {}; // assigns no elements
        EXPECT_NE( target.data( std::memory_order_acquire ), nullptr );
        target = TypeParam{};
        EXPECT_EQ( target.data( std::memory_order_acquire ), nullptr );
    }
}

// Whether shrink_to_fit() gives up the block of a vector without elements is up
// to the storage. Either way the vector stays usable, and without one it can be
// filled again.
TYPED_TEST( ordered_assign_vector, shrink_to_fit_on_a_filled_empty_vector )
{
    using value = access<TypeParam>;

    TypeParam target;
    target.assign( TypeParam{}, std::memory_order_release );
    target.shrink_to_fit();
    EXPECT_TRUE( value::holds( target, 0 ) );
    if ( !target.data( std::memory_order_acquire ) )
    {
        target.assign( value::make( 3 ), std::memory_order_release );
        EXPECT_TRUE( value::holds( target, 3 ) );
    }
}

TEST( ordered_assign_block, releasing_the_memory_of_an_empty_vector_makes_it_not_filled )
{
    using plain  = thin_vector<std::uint32_t>;
    using headed = thin_vector<std::uint32_t, std::uint32_t, header>;

    plain shrunk;
    shrunk.assign( plain{}, std::memory_order_release );
    shrunk.shrink_to_fit();
    EXPECT_EQ( shrunk.data( std::memory_order_acquire ), nullptr );

    // the header keeps its block
    headed kept;
    kept.assign( headed{}, std::memory_order_release );
    kept.shrink_to_fit();
    EXPECT_NE( kept.data( std::memory_order_acquire ), nullptr );

    // assign() from iterators releases as shrink_to_fit() does
    std::forward_list<std::uint32_t> const nothing;
    plain assigned;
    assigned.assign( plain{}, std::memory_order_release );
    assigned.assign( nothing.begin(), nothing.end() );
    EXPECT_EQ( assigned.data( std::memory_order_acquire ), nullptr );

    // as does taking over a copy that has no block
    plain target;
    target.assign( plain{}, std::memory_order_release );
    target = plain{ target };
    EXPECT_EQ( target.data( std::memory_order_acquire ), nullptr );
}

TEST( ordered_assign_block, takes_over_the_state_of_the_allocator )
{
    using storage = heap_storage<std::uint32_t, std::uint32_t, numbered_allocator>;
    numbered_allocator allocator;
    allocator.number = 7;
    vector<storage> source{ storage{ allocator } };
    source.push_back( 3 );
    vector<storage> target;
    target.assign( std::move( source ), std::memory_order_release );
    EXPECT_EQ( target.get_allocator().number, 7U );
    EXPECT_EQ( target.front(), 3U );
}

// The block that a source without one gets is made inside assign().
TEST( ordered_assign_block, a_throw_leaves_the_target_not_filled )
{
    using vec_t = thin_vector<std::uint32_t, std::uint32_t, throwing_header>;
    vec_t target;
    throwing_header::armed = true;
    EXPECT_THROW( target.assign( vec_t{}, std::memory_order_release ), std::runtime_error );
    EXPECT_EQ( target.data( std::memory_order_acquire ), nullptr );

    target.assign( vec_t{}, std::memory_order_release );
    EXPECT_NE( target.data( std::memory_order_acquire ), nullptr );
    EXPECT_EQ( target.header().value, 4 );
}

#ifndef NDEBUG
TEST( ordered_assign_box, refuses_a_full_target_and_an_empty_source )
{
    box<int> full{ 1 };
    box<int> empty;
    EXPECT_DEATH( full .assign( box<int>{ 2 }, std::memory_order_release ), "" );
    EXPECT_DEATH( empty.assign( box<int>{}   , std::memory_order_release ), "" );
}

TEST( ordered_assign_box, refuses_an_order_that_does_not_fit_the_operation )
{
    box<int> target;
    EXPECT_DEATH( target.assign( box<int>{ 1 }, std::memory_order_relaxed ), "" );
    EXPECT_DEATH( target.assign( box<int>{ 1 }, std::memory_order_acquire ), "" );
    EXPECT_DEATH( target.assign( box<int>{ 1 }, std::memory_order_acq_rel ), "" );
    EXPECT_DEATH( static_cast<void>( target.empty( std::memory_order_release ) ), "" );
    EXPECT_DEATH( static_cast<void>( target.empty( std::memory_order_acq_rel ) ), "" );

    EXPECT_TRUE ( target.empty( std::memory_order_relaxed ) );
    target.assign( box<int>{ 1 }, std::memory_order_seq_cst );
    EXPECT_FALSE( target.empty( std::memory_order_seq_cst ) );
}

TYPED_TEST( ordered_assign_vector, refuses_a_target_that_has_a_block )
{
    using value = access<TypeParam>;
    auto      full { value::make( 2 ) };
    TypeParam empty;
    empty.assign( TypeParam{}, std::memory_order_release );
    EXPECT_DEATH( full .assign( value::make( 3 ), std::memory_order_release ), "" );
    EXPECT_DEATH( empty.assign( value::make( 3 ), std::memory_order_release ), "" );
}

TYPED_TEST( ordered_assign_vector, refuses_an_order_that_does_not_fit_the_operation )
{
    TypeParam target;
    EXPECT_DEATH( target.assign( TypeParam{}, std::memory_order_relaxed ), "" );
    EXPECT_DEATH( target.assign( TypeParam{}, std::memory_order_acquire ), "" );
    EXPECT_DEATH( static_cast<void>( target.data( std::memory_order_release ) ), "" );
    EXPECT_DEATH( static_cast<void>( target.data( std::memory_order_acq_rel ) ), "" );
}
#endif

//------------------------------------------------------------------------------
} // namespace psi::vm
//------------------------------------------------------------------------------
