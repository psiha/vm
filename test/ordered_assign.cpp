////////////////////////////////////////////////////////////////////////////////
/// publish(), the ordered assign() that it calls, and the check that goes with
/// them: threads read a value that the first of them builds.
///
/// The tests with several threads prove little without ThreadSanitizer: build
/// with -fsanitize=thread to have a wrong order of the writes reported.
////////////////////////////////////////////////////////////////////////////////
//------------------------------------------------------------------------------
#include <psi/vm/containers/box.hpp>

#include <gtest/gtest.h>

#include <atomic>
#include <cstdint>
#include <exception>
#include <memory>
#include <mutex>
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
} // anonymous namespace


template <typename Value>
class ordered_assign : public testing::Test {};

using shared_values = testing::Types<
    box<std::uint32_t>,
    box<over_aligned>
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
#endif

//------------------------------------------------------------------------------
} // namespace psi::vm
//------------------------------------------------------------------------------
