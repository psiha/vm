////////////////////////////////////////////////////////////////////////////////
/// box<T, options>: what each combination of options allows, what a move
/// leaves, and what happens to the memory.
////////////////////////////////////////////////////////////////////////////////
//------------------------------------------------------------------------------
#include <psi/vm/containers/box.hpp>
#include <psi/vm/containers/is_trivially_moveable.hpp>

#include <gtest/gtest.h>

#include <array>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <set>
#include <stdexcept>
#include <string>
#include <type_traits>
#include <utility>
#include <variant>
//------------------------------------------------------------------------------
namespace psi::vm
{
//------------------------------------------------------------------------------
namespace
{
    using copyable_box         = box<std::string>;
    using move_only_box        = box<std::unique_ptr<int>, box_options{ .copyable = false }>;
    using valued_box           = box<std::string, box_options{ .empty_by_default = false }>;
    using move_only_valued_box = box<std::string, box_options{ .copyable = false, .empty_by_default = false }>;
    using indirect_box         = box<std::string, box_options{ .empty_by_default = false, .shallow_moves = true }>;

    static_assert(  std::is_copy_constructible_v<copyable_box>         &&  std::is_copy_assignable_v<copyable_box> );
    static_assert( !std::is_copy_constructible_v<move_only_box>        && !std::is_copy_assignable_v<move_only_box> );
    static_assert( !std::is_copy_constructible_v<move_only_valued_box> && !std::is_copy_assignable_v<move_only_valued_box> );
    static_assert(  std::is_nothrow_move_constructible_v<move_only_box> && std::is_nothrow_move_assignable_v<move_only_box> );
    static_assert(  std::is_nothrow_move_constructible_v<copyable_box>  && std::is_nothrow_move_assignable_v<copyable_box> );
    static_assert(  std::is_nothrow_move_constructible_v<indirect_box>  && std::is_nothrow_move_assignable_v<indirect_box> );
    static_assert( !std::is_nothrow_move_constructible_v<valued_box>    && !std::is_nothrow_move_assignable_v<move_only_valued_box> );
    static_assert(  std::is_nothrow_default_constructible_v<copyable_box> );
    static_assert(  sizeof( copyable_box ) == sizeof( void * ) && sizeof( move_only_valued_box ) == sizeof( void * ) );
    static_assert(  is_trivially_moveable<copyable_box> && is_trivially_moveable<move_only_box> &&
                    is_trivially_moveable<valued_box>   && is_trivially_moveable<move_only_valued_box> &&
                    is_trivially_moveable<indirect_box> );

    struct alignas( 64 ) over_aligned { std::uint64_t value; };

    struct throws_on_construction
    {
        static inline std::set<void const *> addresses;

        explicit throws_on_construction( bool const do_throw )
        {
            addresses.insert( this );
            if ( do_throw )
                throw std::runtime_error{ "constructor" };
        }
        std::array<char, 32 * 1024> held;
    };

    struct tree;
    using tree_node = std::variant<int, box<tree>>;
    struct tree { tree_node left, right; };

    int sum( tree_node const & node )
    {
        if ( auto const * const leaf{ std::get_if<int>( &node ) } )
            return *leaf;
        auto const & children{ *std::get<box<tree>>( node ) };
        return sum( children.left ) + sum( children.right );
    }
} // anonymous namespace

TEST( box, empty_by_default_holds_nothing_until_assigned )
{
    copyable_box b;
    EXPECT_TRUE( b.empty() );
    b = copyable_box{ std::string{ "brand" } };
    ASSERT_FALSE( b.empty() );
    EXPECT_EQ( *b, "brand" );
}

TEST( box, valued_by_default_holds_a_value_initialized_value )
{
    valued_box const b;
    ASSERT_FALSE( b.empty() );
    EXPECT_EQ( *b, std::string{} );
    box<int, box_options{ .empty_by_default = false }> const zero;
    EXPECT_EQ( *zero, 0 );
}

TEST( box, a_copy_owns_its_own_value )
{
    copyable_box const original{ std::string{ "brand" } };
    copyable_box       copy    { original };
    copy->append( "s" );
    EXPECT_EQ( *original, "brand"  );
    EXPECT_EQ( *copy    , "brands" );
    copyable_box const empty;
    EXPECT_TRUE( copyable_box{ empty }.empty() );
}

TEST( box, assigning_a_box_to_itself_keeps_its_value )
{
    copyable_box b{ std::string{ "brand" } };
    auto const & same{ b };
    b = same;
    EXPECT_EQ( *b, "brand" );

    move_only_box moved{ std::in_place, std::make_unique<int>( 7 ) };
    auto & same_moved{ moved };
    moved = std::move( same_moved );
    ASSERT_FALSE( moved.empty() );
    EXPECT_EQ( **moved, 7 );
}

TEST( box, a_shallow_move_hands_over_the_value_and_leaves_the_source_empty )
{
    move_only_box source{ std::in_place, std::make_unique<int>( 7 ) };
    auto const * const value{ &*source };
    move_only_box target{ std::move( source ) };
    EXPECT_TRUE( source.empty() );
    EXPECT_EQ( &*target, value );
    EXPECT_EQ( **target, 7 );

    copyable_box assigned;
    copyable_box other{ std::string{ "shelf" } };
    assigned = std::move( other );
    EXPECT_TRUE( other.empty() );
    EXPECT_EQ( *assigned, "shelf" );

    indirect_box indirect{ std::string{ "bin" } };
    indirect_box const taken{ std::move( indirect ) };
    EXPECT_TRUE( indirect.empty() );
    EXPECT_EQ( *taken, "bin" );
}

TEST( box, without_shallow_moves_a_box_is_never_empty )
{
    valued_box source{ std::string{ "brand" } };
    auto const * const held{ &*source };
    valued_box const target{ std::move( source ) };
    ASSERT_FALSE( source.empty() );
    EXPECT_EQ( &*source, held );
    EXPECT_EQ( *target, "brand" );

    move_only_valued_box valued;
    move_only_valued_box other{ std::in_place, "shelf" };
    valued = std::move( other );
    EXPECT_EQ( *valued, "shelf" );
    EXPECT_FALSE( other.empty() );
}

TEST( box, the_value_has_the_alignment_of_its_type )
{
    for ( std::uint64_t i{ 0 }; i < 16; ++i )
    {
        box<over_aligned> const b{ over_aligned{ i } };
        EXPECT_EQ( reinterpret_cast<std::uintptr_t>( &*b ) % alignof( over_aligned ), 0U );
        EXPECT_EQ( b->value, i );
    }
}

TEST( box, a_throwing_constructor_reaches_the_caller_and_frees_the_memory )
{
    using throwing_box = box<throws_on_construction>;
    EXPECT_FALSE( ( throwing_box{ std::in_place, false }.empty() ) );

    // Memory that is not freed is never handed out again, so each attempt would
    // get an address of its own.
    throws_on_construction::addresses.clear();
    int constexpr attempts{ 20'000 };
    for ( int i{ 0 }; i < attempts; ++i )
        EXPECT_THROW( ( throwing_box{ std::in_place, true } ), std::runtime_error );
    EXPECT_LT( throws_on_construction::addresses.size(), std::size_t{ attempts } );
}

TEST( box, a_variant_can_hold_itself )
{
    tree_node const leaves{ box<tree>{ tree{ 1, 2 } } };
    tree_node const root  { box<tree>{ tree{ leaves, 4 } } };
    auto const copy{ root };
    EXPECT_EQ( sum( root ), 7 );
    EXPECT_EQ( sum( copy ), 7 );
}

//------------------------------------------------------------------------------
} // namespace psi::vm
//------------------------------------------------------------------------------
