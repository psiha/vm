////////////////////////////////////////////////////////////////////////////////
/// containers/fwd.hpp alone is enough to name box and thin_vector, of types that
/// are only declared. Compiled without the precompiled header, which could
/// otherwise supply what fwd.hpp lacks.
////////////////////////////////////////////////////////////////////////////////
//------------------------------------------------------------------------------
#include <psi/vm/containers/fwd.hpp>

namespace
{
    struct element;
    struct header;

    using elements          = psi::vm::thin_vector<element>;
    using headed_elements   = psi::vm::thin_vector<element, std::uint16_t, header>;

    // names in declarations
    elements                      make_elements( int count );
    int                           sum( elements const & );
    int                           sum( psi::vm::box<element> const * );
    extern headed_elements      * p_headed;
} // anonymous namespace

#include <psi/vm/containers/box.hpp>
#include <psi/vm/containers/thin_vector.hpp>

namespace
{
    // members and functions that touch no element
    struct holder
    {
        elements              many;
        headed_elements       headed;
        psi::vm::box<element> one;

        holder() noexcept;
        holder( holder && ) noexcept;
        ~holder() noexcept;
    };
    static_assert( sizeof( holder ) == 3 * sizeof( void * ) );

    auto count( elements const & v ) { return v.size(); }
    bool none ( elements const & v ) { return v.empty() && !v.data(); }
    bool built( psi::vm::box<element> const & b ) { return !b.empty( std::memory_order_acquire ); }
    bool built( elements const & v ) { return v.data( std::memory_order_acquire ) != nullptr; }
} // anonymous namespace

#include <gtest/gtest.h>

#include <string>
#include <utility>

namespace
{
    struct element { int value; std::string text; };
    struct header  { int value; };

    holder:: holder() noexcept = default;
    holder:: holder( holder && ) noexcept = default;
    holder::~holder() noexcept = default;

    headed_elements   headed;
    headed_elements * p_headed{ &headed };

    elements make_elements( int const count )
    {
        elements v;
        for ( int i{ 0 }; i < count; ++i )
            v.push_back( { i, "text" } );
        return v;
    }
    int sum( elements const & v )
    {
        int total{ 0 };
        for ( auto const & e : v )
            total += e.value;
        return total;
    }
    int sum( psi::vm::box<element> const * const b ) { return ( *b )->value; }
} // anonymous namespace

TEST( containers_fwd, elements_can_be_incomplete_until_they_are_used )
{
    holder source;
    EXPECT_TRUE( none( source.many ) );
    source.many = make_elements( 5 );
    source.one  = psi::vm::box<element>{ element{ 3, "text" } };
    source.headed.push_back( { 7, "text" } );
    source.headed.header().value = 9;

    EXPECT_TRUE( built( source.one  ) );
    EXPECT_TRUE( built( source.many ) );

    holder const target{ std::move( source ) };
    EXPECT_FALSE( built( source.one  ) );
    EXPECT_FALSE( built( source.many ) );
    EXPECT_EQ( count( source.many ), 0U );
    EXPECT_EQ( count( target.many ), 5U );
    EXPECT_EQ( sum( target.many ), 10 );
    EXPECT_EQ( sum( &target.one ), 3 );
    EXPECT_EQ( target.headed.header().value, 9 );
    EXPECT_TRUE( p_headed->empty() );
}
