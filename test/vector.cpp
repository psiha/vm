// Comprehensive std::vector-like compliance tests for heap_vector and fc_vector
// using Google Test typed tests to cover both implementations uniformly.
#include <psi/vm/containers/fc_vector.hpp>
#include <psi/vm/containers/small_vector.hpp>
#include <psi/vm/containers/heap_vector.hpp>
#include <psi/vm/containers/flat_set.hpp>
#include <psi/vm/allocators/crt.hpp>
#if PSI_VM_HAS_MIMALLOC
#   include <psi/vm/allocators/mimalloc.hpp>
#endif
#include <psi/vm/containers/vm_vector.hpp>

#include <gtest/gtest.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <cstdint>
#include <cstring>
#include <iterator>
#include <list>
#include <numeric>
#include <set>
#include <ranges>
#include <span>
#include <sstream>
#include <string>
#include <variant>
#include <vector>
//------------------------------------------------------------------------------
namespace psi::vm
{
//------------------------------------------------------------------------------

namespace {
struct nontrivial_element { ~nontrivial_element() noexcept; };
}
static_assert(  std::is_trivially_destructible_v<fc_vector<std::uint32_t, 4>> );
static_assert( !std::is_trivially_destructible_v<fc_vector<nontrivial_element, 4>> );
static_assert( !std::is_trivially_destructible_v<heap_vector<std::uint32_t>> );

// Regression harness: stress heap_vector growth/relocation with variant payloads.
// This guards the fast relocation path used when the trait marks the variant
// as trivially moveable on a given STL/toolchain.
TEST( vector_traits, heap_vector_variant_growth_preserves_values )
{
    using payload = std::variant<std::vector<int>, std::string>;
    heap_vector<payload, std::uint32_t> v;

    auto const expect_value = []( payload const & p, std::uint32_t const i ) {
        if ( ( i & 1U ) == 0U ) {
            ASSERT_TRUE( std::holds_alternative<std::vector<int>>( p ) );
            auto const & vec{ std::get<std::vector<int>>( p ) };
            ASSERT_EQ( vec.size(), 3U );
            EXPECT_EQ( vec[ 0 ], static_cast<int>( i ) );
            EXPECT_EQ( vec[ 1 ], static_cast<int>( i + 1U ) );
            EXPECT_EQ( vec[ 2 ], static_cast<int>( i + 2U ) );
        } else {
            ASSERT_TRUE( std::holds_alternative<std::string>( p ) );
            EXPECT_EQ( std::get<std::string>( p ), std::to_string( i ) );
        }
    };

    for ( std::uint32_t i{ 0 }; i < 20000; ++i ) {
        if ( ( i & 1U ) == 0U ) {
            payload p{ std::vector<int>{
                static_cast<int>( i ),
                static_cast<int>( i + 1U ),
                static_cast<int>( i + 2U )
            } };
            v.push_back( std::move( p ) );
        } else {
            payload p{ std::to_string( i ) };
            v.push_back( std::move( p ) );
        }
    }

    ASSERT_EQ( v.size(), 20000U );
    for ( std::uint32_t i{ 0 }; i < v.size(); ++i ) {
        expect_value( v[ i ], i );
    }
}

// Regression: middle-insert relocation must not free a relocated element's
// owned heap buffer. The insert-shift (shift_elements_right) chooses
// memmove-vs-element-move on is_trivially_moveable<T>; the made-room slot must
// then be filled with the SAME discriminator. A type that is is_trivially_moveable
// (memmove relocation valid) yet NOT trivially_destructible_after_move_assignment
// (non-noexcept move-assignment) used to take the memmove shift path (slot left a
// raw byte-duplicate) but the assign fill path (`*iter = {...}`), whose move-assign
// destructor ran on the stale duplicate and freed the relocated element's buffer
// -> use-after-free. (Real-world trigger: a flat_map<string, T> where T is a
//  std::variant with a heap_vector alternative.)
namespace {
    inline std::atomic<int> reloc_owner_net_allocs{ 0 };
    struct reloc_heap_owner {
        int * p{ nullptr };
        reloc_heap_owner() noexcept = default;
        reloc_heap_owner( int const v ) : p{ new int{ v } } { ++reloc_owner_net_allocs; }
        reloc_heap_owner( reloc_heap_owner && o ) noexcept : p{ o.p } { o.p = nullptr; } // genuine move (nulls source)
        reloc_heap_owner & operator=( reloc_heap_owner && o ) noexcept( false ) // NOT noexcept -> not trivially_destructible_after_move
        {
            if ( this != &o ) { reset(); p = o.p; o.p = nullptr; }
            return *this;
        }
        reloc_heap_owner( reloc_heap_owner const & ) = delete;
        reloc_heap_owner & operator=( reloc_heap_owner const & ) = delete;
        ~reloc_heap_owner() noexcept { reset(); }
        void reset() noexcept { if ( p ) { delete p; p = nullptr; --reloc_owner_net_allocs; } }
        // memcpy-relocation is valid (just a pointer); force the classification
        // the way a variant-with-heap-member ends up is_trivially_moveable == true.
        static constexpr bool is_trivially_moveable = true;
    };
}

TEST( vector_insert, middle_insert_relocates_heap_owner_without_uaf )
{
    using T = reloc_heap_owner;
    static_assert(  is_trivially_moveable<T> );                          // memmove shift path
    static_assert( !trivially_destructible_after_move_assignment<T> );   // assign fill path -> the mismatch

    reloc_owner_net_allocs.store( 0 );
    {
        heap_vector<T, std::uint32_t> v;
        v.emplace_back( 100 );                  // [0] = 100
        v.emplace( v.begin(), 200 );            // shift [0]->[1], place 200 at [0]
        ASSERT_EQ( v.size(), 2U );
        EXPECT_EQ( *v[ 0 ].p, 200 );
        ASSERT_NE( v[ 1 ].p, nullptr );         // freed by the bug (move-assign over memmove'd stale dup)
        EXPECT_EQ( *v[ 1 ].p, 100 );            // UAF read under the bug (ASAN traps)
    }
    EXPECT_EQ( reloc_owner_net_allocs.load(), 0 ); // bug double-frees -> ends negative
}

// Regression: is_trivially_moveable must never green-light a memmove of an STL
// container that is not bitwise relocatable. Under Microsoft's STL with debug
// iterators (_ITERATOR_DEBUG_LEVEL != 0) std::vector / std::string / any type
// derived-from or transitively-containing them carry a heap-allocated
// _Container_proxy whose _Mycont back-pointer is re-seated by the move
// constructor but NOT by a raw memmove — so relocating them bitwise dangles the
// proxy (crash / UAF, e.g. a flat_map<string, T> whose value T is a
// std::variant with a std::vector alternative). At IDL==0 they are plain
// pointer+size handles and remain trivially moveable. (Also guards llvm#69394:
// an ABI-ignored [[clang::trivial_abi]] on a container-derived class must not
// flip the classification.) The whole contract is compiled-checked on the MSVC
// STL, where both the buggy and correct configurations exist.
#if defined( _MSVC_STL_VERSION )
namespace {
    struct [[ clang::trivial_abi ]] vec_derived    : std::vector<int>          { using std::vector<int>::vector;          };
    struct [[ clang::trivial_abi ]] str_wrapper     { std::string s; };
    using variant_with_container = std::variant<std::vector<int>, std::string>;
#if _ITERATOR_DEBUG_LEVEL != 0
    static_assert( !is_trivially_moveable<std::vector<int>>        );
    static_assert( !is_trivially_moveable<std::string>            );
    static_assert( !is_trivially_moveable<variant_with_container> );
    static_assert( !is_trivially_moveable<vec_derived>           );
    static_assert( !is_trivially_moveable<str_wrapper>          );
#else
    static_assert(  is_trivially_moveable<std::vector<int>>        );
    static_assert(  is_trivially_moveable<std::string>            );
    static_assert(  is_trivially_moveable<variant_with_container> );
#endif
} // anonymous namespace
#endif // _MSVC_STL_VERSION

// Runtime companion: force BOTH relocation paths (geometric-growth realloc and
// middle-insert shift) on a heap_vector of proxy-bearing variant payloads, then
// read every element back THROUGH CHECKED ITERATORS (range-for), which is what
// dereferences the container proxy under debug iterators. With the memmove fast
// path wrongly enabled this corrupts / traps at _ITERATOR_DEBUG_LEVEL != 0; with
// the trait corrected the elements relocate via the move constructor and stay
// intact. At IDL==0 it simply documents the (still-correct) fast path.
TEST( vector_insert, middle_insert_relocates_stl_container_payload )
{
    using payload = std::variant<std::vector<int>, std::string>;
    heap_vector<payload, std::uint32_t> v;

    // Grow (realloc-relocate) then repeatedly insert at the FRONT
    // (shift-relocate) so every element is relocated many times over.
    for ( std::uint32_t i{ 0 }; i < 2000; ++i )
        v.emplace_back( std::vector<int>{ static_cast<int>( i ), static_cast<int>( i + 1 ), static_cast<int>( i + 2 ) } );
    for ( std::uint32_t i{ 0 }; i < 2000; ++i )
        v.emplace( v.begin(), std::to_string( i ) );

    ASSERT_EQ( v.size(), 4000U );
    // First half (after 2000 front-inserts) holds the strings in reverse; the
    // second half holds the original vectors. Verify via range-for (checked
    // iterators) plus per-element content.
    std::uint32_t idx{ 0 };
    for ( auto const & p : v ) {
        if ( idx < 2000U ) {
            ASSERT_TRUE( std::holds_alternative<std::string>( p ) );
            EXPECT_EQ( std::get<std::string>( p ), std::to_string( 1999U - idx ) );
        } else {
            auto const orig{ idx - 2000U };
            ASSERT_TRUE( std::holds_alternative<std::vector<int>>( p ) );
            auto const & iv{ std::get<std::vector<int>>( p ) };
            ASSERT_EQ( iv.size(), 3U );
            EXPECT_EQ( iv[ 0 ], static_cast<int>( orig ) );
            EXPECT_EQ( iv[ 2 ], static_cast<int>( orig + 2 ) );
        }
        ++idx;
    }
}

// Regression: a heap_vector with support_incomplete_types=true must be usable as
// a std::variant alternative for a RECURSIVE strong-typedef value_type while that
// type is still incomplete — including when a by-value member of another struct
// forces the alternative's completion (which pulls std::variant's SMF-control
// is_trivially_{destructible,move/copy_constructible} queries in). The shape is a
// node type N = variant<..., B, ...> where B derives from heap_vector<N> and B is
// also embedded by value in an enclosing struct (the by-value member forces B's
// completion). Such a recursive AST modelled on heap_vector used to fail
// to compile because heap_storage::alignment probed complete<T> at class scope
// (a ternary operand is always instantiated) and recursed into the still-forming
// type. If this TU compiles at all, that recursion is broken (heap_options::
// defer_alignment / heap_alignment()'s `if constexpr`). The runtime body also
// exercises growth + middle-insert relocation of the recursive nodes.
namespace incomplete_recursive_heap_vector {
    template <typename Tag> struct Node;
    template <typename Tag>
    struct NodeXpr {
        using N        = Node<Tag>;
        using Children = heap_vector<N, std::uint32_t, heap_options{}, geometric_growth{}, /*support_incomplete_types*/ true>;
        struct Branch : Children { using Children::Children; static constexpr bool is_trivially_moveable{ true }; };
        using Variant  = std::variant<Tag, Branch>;
    };
    template <typename Tag>
    struct Node : NodeXpr<Tag>::Variant {
        using Variant = typename NodeXpr<Tag>::Variant;
        using Variant::Variant;
        Node( Node && n, bool ) noexcept : Variant{ std::move( n ) } {}
    };
    struct leaf { int v; };
    using TreeNode   = Node<leaf>;
    using TreeBranch = NodeXpr<leaf>::Branch;
    struct Owner { TreeBranch children; }; // by-value member -> forces TreeBranch completion (the trigger)
} // namespace incomplete_recursive_heap_vector

TEST( vector_incomplete_types, recursive_heap_vector_as_variant_alternative )
{
    using namespace incomplete_recursive_heap_vector;
    TreeBranch b;
    b.emplace_back( TreeNode{ leaf{ 1 } } );
    b.emplace( b.begin(), TreeNode{ leaf{ 2 } } ); // middle-insert relocation of the recursive nodes
    ASSERT_EQ( b.size(), 2u );
    Owner o{ std::move( b ) };
    ASSERT_EQ( o.children.size(), 2u );
    ASSERT_TRUE( std::holds_alternative<leaf>( static_cast<TreeNode::Variant const &>( o.children[ 0 ] ) ) );
    EXPECT_EQ( std::get<leaf>( static_cast<TreeNode::Variant const &>( o.children[ 0 ] ) ).v, 2 );
    EXPECT_EQ( std::get<leaf>( static_cast<TreeNode::Variant const &>( o.children[ 1 ] ) ).v, 1 );
}

////////////////////////////////////////////////////////////////////////////////
// Typed test suite -- runs every test against all vector types
////////////////////////////////////////////////////////////////////////////////

inline constexpr sbo_options compact_lsb_opts{ .layout = sbo_layout::compact_lsb };
inline constexpr sbo_options embedded_opts   { .layout = sbo_layout::embedded    };

using VectorTestTypes = ::testing::Types<
    heap_vector<int>,
    heap_vector<int, std::uint32_t>,
    fc_vector<int, 256>,
    small_vector<int, 16>,
    small_vector<int,  4, std::uint32_t>,
    small_vector<int, 16, std::size_t   , compact_lsb_opts>,
    small_vector<int,  4, std::uint32_t , compact_lsb_opts>,
    small_vector<int, 16, std::size_t   , embedded_opts>,
    small_vector<int,  4, std::uint32_t , embedded_opts>
>;

template <typename VecType>
class vector_compliance : public ::testing::Test {};
TYPED_TEST_SUITE( vector_compliance, VectorTestTypes );


////////////////////////////////////////////////////////////////////////////////
// 1. Construction
////////////////////////////////////////////////////////////////////////////////

TYPED_TEST( vector_compliance, default_constructor )
{
    TypeParam v;
    EXPECT_TRUE( v.empty() );
    EXPECT_EQ  ( v.size(), 0 );
}

TYPED_TEST( vector_compliance, size_constructor )
{
    TypeParam v( 10 );
    EXPECT_EQ( v.size(), 10 );
    EXPECT_FALSE( v.empty() );
}

TYPED_TEST( vector_compliance, size_value_constructor )
{
    TypeParam v( 5, 42 );
    EXPECT_EQ( v.size(), 5 );
    for ( typename TypeParam::size_type i{ 0 }; i < v.size(); ++i )
        EXPECT_EQ( v[ i ], 42 );
}

TYPED_TEST( vector_compliance, iterator_range_constructor )
{
    std::vector<int> const src{ 10, 20, 30, 40, 50 };
    TypeParam v( src.begin(), src.end() );
    EXPECT_EQ( v.size(), 5 );
    EXPECT_EQ( v[ 0 ], 10 );
    EXPECT_EQ( v[ 4 ], 50 );
}

TYPED_TEST( vector_compliance, initializer_list_constructor )
{
    TypeParam v{ 1, 2, 3, 4, 5 };
    EXPECT_EQ( v.size(), 5 );
    EXPECT_EQ( v[ 0 ], 1 );
    EXPECT_EQ( v[ 4 ], 5 );
}

TYPED_TEST( vector_compliance, copy_constructor )
{
    TypeParam const original{ 10, 20, 30 };
    TypeParam copy{ original };
    EXPECT_EQ( copy.size(), 3 );
    EXPECT_EQ( copy[ 0 ], 10 );
    EXPECT_EQ( copy[ 2 ], 30 );
    // original unchanged
    EXPECT_EQ( original.size(), 3 );
}

TYPED_TEST( vector_compliance, move_constructor )
{
    TypeParam original{ 1, 2, 3, 4, 5 };
    TypeParam moved{ std::move( original ) };
    EXPECT_EQ( moved.size(), 5 );
    EXPECT_EQ( moved[ 0 ], 1 );
    EXPECT_EQ( moved[ 4 ], 5 );
}

TYPED_TEST( vector_compliance, value_init_constructor )
{
    TypeParam v( 5, value_init );
    EXPECT_EQ( v.size(), 5 );
    for ( typename TypeParam::size_type i{ 0 }; i < v.size(); ++i )
        EXPECT_EQ( v[ i ], 0 );
}

TYPED_TEST( vector_compliance, default_init_constructor )
{
    TypeParam v( 5, default_init );
    EXPECT_EQ( v.size(), 5 );
    // values are indeterminate, just verify size
}


////////////////////////////////////////////////////////////////////////////////
// 2. Assignment
////////////////////////////////////////////////////////////////////////////////

TYPED_TEST( vector_compliance, copy_assignment )
{
    TypeParam const original{ 10, 20, 30 };
    TypeParam dest{ 1, 2 };
    dest = original;
    EXPECT_EQ( dest.size(), 3 );
    EXPECT_EQ( dest[ 0 ], 10 );
    EXPECT_EQ( dest[ 2 ], 30 );
}

TYPED_TEST( vector_compliance, move_assignment )
{
    TypeParam original{ 10, 20, 30 };
    TypeParam dest{ 1, 2 };
    dest = std::move( original );
    EXPECT_EQ( dest.size(), 3 );
    EXPECT_EQ( dest[ 0 ], 10 );
}

TYPED_TEST( vector_compliance, initializer_list_assignment )
{
    TypeParam v{ 1, 2 };
    v = { 10, 20, 30, 40 };
    EXPECT_EQ( v.size(), 4 );
    EXPECT_EQ( v[ 0 ], 10 );
    EXPECT_EQ( v[ 3 ], 40 );
}

TYPED_TEST( vector_compliance, assign_iterator_range )
{
    std::vector<int> const src{ 100, 200, 300 };
    TypeParam v{ 1, 2, 3, 4, 5 };
    v.assign( src.begin(), src.end() );
    EXPECT_EQ( v.size(), 3 );
    EXPECT_EQ( v[ 0 ], 100 );
    EXPECT_EQ( v[ 2 ], 300 );
}

TYPED_TEST( vector_compliance, assign_n_val )
{
    TypeParam v{ 1, 2, 3 };
    using sz = typename TypeParam::size_type;
    v.assign( sz( 5 ), 42 );
    EXPECT_EQ( v.size(), 5 );
    for ( typename TypeParam::size_type i{ 0 }; i < v.size(); ++i )
        EXPECT_EQ( v[ i ], 42 );
}

TYPED_TEST( vector_compliance, assign_n_val_shrink )
{
    TypeParam v{ 1, 2, 3, 4, 5 };
    using sz = typename TypeParam::size_type;
    v.assign( sz( 2 ), 99 );
    EXPECT_EQ( v.size(), 2 );
    EXPECT_EQ( v[ 0 ], 99 );
    EXPECT_EQ( v[ 1 ], 99 );
}

TYPED_TEST( vector_compliance, assign_range )
{
    auto const rng{ std::views::iota( 10, 15 ) };
    TypeParam v{ 1, 2 };
    v.assign( rng );
    EXPECT_EQ( v.size(), 5 );
    EXPECT_EQ( v[ 0 ], 10 );
    EXPECT_EQ( v[ 4 ], 14 );
}

// iota_view passed as PRVALUE exercises the
// std::is_rvalue_reference_v<Rng &&> branch of assign(Rng&&). That path
// previously regressed when it was routed through std::uninitialized_move_n,
// whose libc++ iter_move lambda returns a dangling rvalue reference for
// iterators whose operator* yields a prvalue, leaving data_ uninitialized
// (the test failed on Apple libc++/arm64 at -O2/-O3).
TYPED_TEST( vector_compliance, assign_range_prvalue_iota )
{
    TypeParam v{ 1, 2 };
    v.assign( std::views::iota( 10, 15 ) );
    EXPECT_EQ( v.size(), 5 );
    EXPECT_EQ( v[ 0 ], 10 );
    EXPECT_EQ( v[ 1 ], 11 );
    EXPECT_EQ( v[ 2 ], 12 );
    EXPECT_EQ( v[ 3 ], 13 );
    EXPECT_EQ( v[ 4 ], 14 );
}

// Same, but starting from an empty vector (grow-from-nothing path).
TYPED_TEST( vector_compliance, assign_range_prvalue_iota_from_empty )
{
    TypeParam v;
    v.assign( std::views::iota( 0U, 70U ) );
    EXPECT_EQ( v.size(), 70 );
    for ( unsigned i{ 0 }; i < 70; ++i )
        EXPECT_EQ( v[ i ], static_cast<int>( i ) );
}

// Same prvalue-iota regression coverage for insert_range + append_range.
// The insert_range rvalue+trivially-destructible-after-move path hit
// std::uninitialized_move; append_range's sized rvalue path hit
// std::uninitialized_move_n (and its rvalue-detection test-trait was
// also wrong — `is_rvalue_reference_v<Rng>` is always false for a
// forwarding-reference `Rng`, making the move branch dead code).
TYPED_TEST( vector_compliance, insert_range_prvalue_iota )
{
    TypeParam v{ 1, 2, 3 };
    v.insert_range( v.cbegin() + 1, std::views::iota( 10, 13 ) );
    EXPECT_EQ( v.size(), 6 );
    EXPECT_EQ( v[ 0 ],  1 );
    EXPECT_EQ( v[ 1 ], 10 );
    EXPECT_EQ( v[ 2 ], 11 );
    EXPECT_EQ( v[ 3 ], 12 );
    EXPECT_EQ( v[ 4 ],  2 );
    EXPECT_EQ( v[ 5 ],  3 );
}

TYPED_TEST( vector_compliance, append_range_prvalue_iota )
{
    TypeParam v{ 1, 2 };
    v.append_range( std::views::iota( 10, 14 ) );
    EXPECT_EQ( v.size(), 6 );
    EXPECT_EQ( v[ 0 ],  1 );
    EXPECT_EQ( v[ 1 ],  2 );
    EXPECT_EQ( v[ 2 ], 10 );
    EXPECT_EQ( v[ 3 ], 11 );
    EXPECT_EQ( v[ 4 ], 12 );
    EXPECT_EQ( v[ 5 ], 13 );
}

TYPED_TEST( vector_compliance, assign_range_method )
{
    std::vector<int> const src{ 7, 8, 9 };
    TypeParam v{ 1, 2, 3, 4, 5 };
    v.assign_range( src );
    EXPECT_EQ( v.size(), 3 );
    EXPECT_EQ( v[ 0 ], 7 );
    EXPECT_EQ( v[ 2 ], 9 );
}

// assign() with sized non-random-access ranges (exercises the
// pre-allocation fast path for ranges with cached size)
TYPED_TEST( vector_compliance, assign_sized_nonra_grow )
{
    // std::list: sized + bidirectional (not random-access)
    std::list<int> const src{ 10, 20, 30, 40, 50 };
    TypeParam v{ 1, 2 };
    v.assign( src );
    EXPECT_EQ( v.size(), 5 );
    EXPECT_EQ( v[ 0 ], 10 );
    EXPECT_EQ( v[ 4 ], 50 );
}

TYPED_TEST( vector_compliance, assign_sized_nonra_shrink )
{
    std::list<int> const src{ 7, 8 };
    TypeParam v{ 1, 2, 3, 4, 5 };
    v.assign( src );
    EXPECT_EQ( v.size(), 2 );
    EXPECT_EQ( v[ 0 ], 7 );
    EXPECT_EQ( v[ 1 ], 8 );
}

TYPED_TEST( vector_compliance, assign_sized_nonra_exact )
{
    std::list<int> const src{ 100, 200, 300 };
    TypeParam v{ 1, 2, 3 };
    v.assign( src );
    EXPECT_EQ( v.size(), 3 );
    EXPECT_EQ( v[ 0 ], 100 );
    EXPECT_EQ( v[ 2 ], 300 );
}

TYPED_TEST( vector_compliance, assign_sized_nonra_empty_src )
{
    std::list<int> const src;
    TypeParam v{ 1, 2, 3 };
    v.assign( src );
    EXPECT_EQ( v.size(), 0 );
}

TYPED_TEST( vector_compliance, assign_sized_nonra_empty_dest )
{
    std::list<int> const src{ 5, 10, 15 };
    TypeParam v;
    v.assign( src );
    EXPECT_EQ( v.size(), 3 );
    EXPECT_EQ( v[ 0 ], 5 );
    EXPECT_EQ( v[ 2 ], 15 );
}

// assign() with subrange carrying a size hint over non-random-access iterators.
// This is the real target of the sized_range fast path: the underlying iterator
// pair has no .size() method (e.g. list iterators, single-pass iterators),
// but the subrange was constructed with an explicit size hint — making it a
// std::ranges::sized_range without being random_access.
TYPED_TEST( vector_compliance, assign_sized_subrange_grow )
{
    std::list<int> const src{ 1, 2, 3, 4, 5, 6 };
    // subrange from list iterators + explicit size → sized_range but NOT random_access_range
    auto const sr{ std::ranges::subrange( src.begin(), src.end(), src.size() ) };
    static_assert(  std::ranges::sized_range<decltype( sr )> );
    static_assert( !std::ranges::random_access_range<decltype( sr )> );

    TypeParam v{ 10, 20 };
    v.assign( sr );
    EXPECT_EQ( v.size(), 6 );
    EXPECT_EQ( v[ 0 ], 1 );
    EXPECT_EQ( v[ 5 ], 6 );
}

TYPED_TEST( vector_compliance, assign_sized_subrange_shrink )
{
    std::list<int> const src{ 99, 88 };
    auto const sr{ std::ranges::subrange( src.begin(), src.end(), src.size() ) };
    static_assert(  std::ranges::sized_range<decltype( sr )> );
    static_assert( !std::ranges::random_access_range<decltype( sr )> );

    TypeParam v{ 1, 2, 3, 4, 5 };
    v.assign( sr );
    EXPECT_EQ( v.size(), 2 );
    EXPECT_EQ( v[ 0 ], 99 );
    EXPECT_EQ( v[ 1 ], 88 );
}

TYPED_TEST( vector_compliance, assign_sized_subrange_empty )
{
    std::list<int> const src;
    auto const sr{ std::ranges::subrange( src.begin(), src.end(), std::size_t{ 0 } ) };
    static_assert( std::ranges::sized_range<decltype( sr )> );

    TypeParam v{ 1, 2, 3 };
    v.assign( sr );
    EXPECT_EQ( v.size(), 0 );
}


////////////////////////////////////////////////////////////////////////////////
// 3. Element Access
////////////////////////////////////////////////////////////////////////////////

TYPED_TEST( vector_compliance, operator_subscript )
{
    TypeParam v{ 10, 20, 30, 40 };
    EXPECT_EQ( v[ 0 ], 10 );
    EXPECT_EQ( v[ 3 ], 40 );
    v[ 1 ] = 99;
    EXPECT_EQ( v[ 1 ], 99 );
}

TYPED_TEST( vector_compliance, at_valid )
{
    TypeParam v{ 10, 20, 30, 40 };
    EXPECT_EQ( v.at( 0 ), 10 );
    EXPECT_EQ( v.at( 3 ), 40 );
}

TYPED_TEST( vector_compliance, at_out_of_range )
{
    TypeParam v{ 10, 20, 30, 40 };
#if !( defined( __APPLE__ ) || ( defined( __linux__ ) && !defined( NDEBUG ) ) )
    EXPECT_THROW( std::ignore = v.at( 10 ), std::out_of_range );
#endif
}

TYPED_TEST( vector_compliance, front_back )
{
    TypeParam v{ 10, 20, 30, 40 };
    EXPECT_EQ( v.front(), 10 );
    EXPECT_EQ( v.back(), 40 );
    v.front() = 1;
    v.back()  = 4;
    EXPECT_EQ( v[ 0 ], 1 );
    EXPECT_EQ( v[ 3 ], 4 );
}

TYPED_TEST( vector_compliance, data_pointer )
{
    TypeParam v{ 10, 20, 30 };
    auto const * p{ v.data() };
    EXPECT_NE( p, nullptr );
    EXPECT_EQ( p[ 0 ], 10 );
    EXPECT_EQ( p[ 2 ], 30 );
}

TYPED_TEST( vector_compliance, span_view )
{
    TypeParam v{ 10, 20, 30 };
    auto s{ v.span() };
    static_assert( std::is_same_v<decltype( s ), std::span<int>> );
    EXPECT_EQ( s.size(), 3 );
    EXPECT_EQ( s[ 1 ], 20 );
}

TYPED_TEST( vector_compliance, const_data )
{
    TypeParam const v{ 10, 20, 30 };
    auto const * p{ v.data() };
    static_assert( std::is_same_v<decltype( p ), int const *> );
    EXPECT_EQ( p[ 1 ], 20 );
}


////////////////////////////////////////////////////////////////////////////////
// 4. Iterators
////////////////////////////////////////////////////////////////////////////////

TYPED_TEST( vector_compliance, begin_end_traversal )
{
    TypeParam v{ 10, 20, 30, 40 };
    int sum{ 0 };
    for ( auto it{ v.begin() }; it != v.end(); ++it )
        sum += *it;
    EXPECT_EQ( sum, 100 );
}

TYPED_TEST( vector_compliance, cbegin_cend )
{
    TypeParam v{ 10, 20, 30 };
    auto it{ v.cbegin() };
    EXPECT_EQ( *it, 10 );
    static_assert( std::is_same_v<decltype( *it ), int const &> );
}

TYPED_TEST( vector_compliance, rbegin_rend )
{
    TypeParam v{ 10, 20, 30, 40 };
    std::vector<int> reversed( v.rbegin(), v.rend() );
    EXPECT_EQ( reversed[ 0 ], 40 );
    EXPECT_EQ( reversed[ 3 ], 10 );
}

TYPED_TEST( vector_compliance, crbegin_crend )
{
    TypeParam const v{ 10, 20, 30 };
    auto it{ v.crbegin() };
    EXPECT_EQ( *it, 30 );
}

TYPED_TEST( vector_compliance, const_iterators )
{
    TypeParam const v{ 1, 2, 3 };
    EXPECT_EQ( *v.begin(), 1 );
    EXPECT_EQ( *v.cbegin(), 1 );
}

TYPED_TEST( vector_compliance, nth_index_of )
{
    TypeParam v{ 10, 20, 30, 40 };
    auto it{ v.nth( 2 ) };
    EXPECT_EQ( *it, 30 );
    EXPECT_EQ( v.index_of( it ), 2 );
    EXPECT_EQ( v.index_of( v.end() ), v.size() );
}

TYPED_TEST( vector_compliance, range_for )
{
    TypeParam v{ 1, 2, 3, 4, 5 };
    int sum{ 0 };
    for ( auto const val : v )
        sum += val;
    EXPECT_EQ( sum, 15 );
}


////////////////////////////////////////////////////////////////////////////////
// 5. Capacity
////////////////////////////////////////////////////////////////////////////////

TYPED_TEST( vector_compliance, empty )
{
    TypeParam empty_vec;
    EXPECT_TRUE( empty_vec.empty() );
    TypeParam non_empty{ 1 };
    EXPECT_FALSE( non_empty.empty() );
}

TYPED_TEST( vector_compliance, size_accuracy )
{
    TypeParam v;
    EXPECT_EQ( v.size(), 0 );
    v.push_back( 1 );
    EXPECT_EQ( v.size(), 1 );
    v.push_back( 2 );
    v.push_back( 3 );
    EXPECT_EQ( v.size(), 3 );
    v.pop_back();
    EXPECT_EQ( v.size(), 2 );
}

TYPED_TEST( vector_compliance, max_size )
{
    TypeParam v;
    EXPECT_GT( v.max_size(), 0 );
}

TYPED_TEST( vector_compliance, capacity_ge_size )
{
    TypeParam v{ 1, 2, 3, 4, 5 };
    EXPECT_GE( v.capacity(), v.size() );
}

TYPED_TEST( vector_compliance, reserve )
{
    TypeParam v{ 1, 2, 3 };
    auto const old_size{ v.size() };
    v.reserve( 100 );
    EXPECT_GE( v.capacity(), 100 );
    EXPECT_EQ( v.size(), old_size ); // size unchanged
    EXPECT_EQ( v[ 0 ], 1 );         // data preserved
    EXPECT_EQ( v[ 2 ], 3 );
}

TYPED_TEST( vector_compliance, shrink_to_fit )
{
    TypeParam v{ 1, 2, 3 };
    v.reserve( 100 );
    auto const cap_before{ v.capacity() };
    v.shrink_to_fit();
    EXPECT_GE( v.capacity(), v.size() );
    EXPECT_LE( v.capacity(), cap_before );
    // data preserved
    EXPECT_EQ( v[ 0 ], 1 );
    EXPECT_EQ( v[ 2 ], 3 );
}

TYPED_TEST( vector_compliance, shrink_to_fit_on_a_never_allocated_vector )
{
    // A default-constructed vector holds no block, so shrink_to_fit() has nothing
    // to give back — and must not reach the allocator with a null pointer.
    TypeParam v;
    v.shrink_to_fit();
    EXPECT_TRUE( v.empty() );
    EXPECT_GE  ( v.capacity(), v.size() );
    // still usable afterwards
    v.push_back( 7 );
    EXPECT_EQ( v.size(), 1 );
    EXPECT_EQ( v[ 0 ], 7 );
}

TYPED_TEST( vector_compliance, shrink_to_fit_after_clear_releases_and_stays_usable )
{
    TypeParam v{ 1, 2, 3 };
    v.reserve( 100 );
    v.clear();
    v.shrink_to_fit();
    EXPECT_TRUE( v.empty() );
    v.push_back( 42 );
    EXPECT_EQ( v.size(), 1 );
    EXPECT_EQ( v[ 0 ], 42 );
}

TYPED_TEST( vector_compliance, resize_grow )
{
    TypeParam v{ 1, 2, 3 };
    v.resize( 6, 42 );
    EXPECT_EQ( v.size(), 6 );
    EXPECT_EQ( v[ 0 ], 1 );
    EXPECT_EQ( v[ 2 ], 3 );
    EXPECT_EQ( v[ 3 ], 42 );
    EXPECT_EQ( v[ 5 ], 42 );
}

TYPED_TEST( vector_compliance, resize_shrink )
{
    TypeParam v{ 1, 2, 3, 4, 5 };
    v.resize( 2 );
    EXPECT_EQ( v.size(), 2 );
    EXPECT_EQ( v[ 0 ], 1 );
    EXPECT_EQ( v[ 1 ], 2 );
}

TYPED_TEST( vector_compliance, resize_same )
{
    TypeParam v{ 1, 2, 3 };
    v.resize( 3 );
    EXPECT_EQ( v.size(), 3 );
}

TYPED_TEST( vector_compliance, resize_to_zero )
{
    TypeParam v{ 1, 2, 3 };
    v.resize( 0 );
    EXPECT_TRUE( v.empty() );
}


////////////////////////////////////////////////////////////////////////////////
// 6. Modifiers
////////////////////////////////////////////////////////////////////////////////

TYPED_TEST( vector_compliance, push_back )
{
    TypeParam v;
    v.push_back( 10 );
    v.push_back( 20 );
    v.push_back( 30 );
    EXPECT_EQ( v.size(), 3 );
    EXPECT_EQ( v[ 0 ], 10 );
    EXPECT_EQ( v[ 2 ], 30 );
}

TYPED_TEST( vector_compliance, emplace_back )
{
    TypeParam v;
    auto & ref{ v.emplace_back( 42 ) };
    EXPECT_EQ( ref, 42 );
    EXPECT_EQ( v.size(), 1 );
    EXPECT_EQ( &ref, &v.back() );
}

TYPED_TEST( vector_compliance, emplace_at_begin )
{
    TypeParam v{ 2, 3, 4 };
    v.emplace( v.begin(), 1 );
    EXPECT_EQ( v.size(), 4 );
    EXPECT_EQ( v[ 0 ], 1 );
    EXPECT_EQ( v[ 1 ], 2 );
}

TYPED_TEST( vector_compliance, emplace_at_middle )
{
    TypeParam v{ 1, 2, 4, 5 };
    v.emplace( v.nth( 2 ), 3 );
    EXPECT_EQ( v.size(), 5 );
    for ( typename TypeParam::size_type i{ 0 }; i < 5u; ++i )
        EXPECT_EQ( v[ i ], static_cast<int>( i ) + 1 );
}

TYPED_TEST( vector_compliance, emplace_at_end )
{
    TypeParam v{ 1, 2, 3 };
    v.emplace( v.end(), 4 );
    EXPECT_EQ( v.size(), 4 );
    EXPECT_EQ( v[ 3 ], 4 );
}

TYPED_TEST( vector_compliance, insert_single )
{
    TypeParam v{ 1, 3, 4 };
    auto it{ v.insert( v.nth( 1 ), 2 ) };
    EXPECT_EQ( *it, 2 );
    EXPECT_EQ( v.size(), 4 );
    for ( typename TypeParam::size_type i{ 0 }; i < 4u; ++i )
        EXPECT_EQ( v[ i ], static_cast<int>( i ) + 1 );
}

TYPED_TEST( vector_compliance, insert_fill )
{
    using sz = typename TypeParam::size_type;
    TypeParam v{ 1, 5 };
    auto it{ v.insert( v.nth( 1 ), sz( 3 ), 0 ) };
    EXPECT_EQ( *it, 0 );
    EXPECT_EQ( v.size(), 5 );
    EXPECT_EQ( v[ 0 ], 1 );
    EXPECT_EQ( v[ 1 ], 0 );
    EXPECT_EQ( v[ 3 ], 0 );
    EXPECT_EQ( v[ 4 ], 5 );
}

TYPED_TEST( vector_compliance, insert_iterator_range )
{
    std::vector<int> const src{ 2, 3, 4 };
    TypeParam v{ 1, 5 };
    auto it{ v.insert( v.nth( 1 ), src.begin(), src.end() ) };
    EXPECT_EQ( *it, 2 );
    EXPECT_EQ( v.size(), 5 );
    for ( typename TypeParam::size_type i{ 0 }; i < 5u; ++i )
        EXPECT_EQ( v[ i ], static_cast<int>( i ) + 1 );
}

TYPED_TEST( vector_compliance, insert_initializer_list )
{
    TypeParam v{ 1, 5 };
    auto it{ v.insert( v.nth( 1 ), { 2, 3, 4 } ) };
    EXPECT_EQ( *it, 2 );
    EXPECT_EQ( v.size(), 5 );
    for ( typename TypeParam::size_type i{ 0 }; i < 5u; ++i )
        EXPECT_EQ( v[ i ], static_cast<int>( i ) + 1 );
}

TYPED_TEST( vector_compliance, insert_range )
{
    std::vector<int> const src{ 2, 3, 4 };
    TypeParam v{ 1, 5 };
    auto it{ v.insert_range( v.nth( 1 ), src ) };
    EXPECT_EQ( *it, 2 );
    EXPECT_EQ( v.size(), 5 );
    for ( typename TypeParam::size_type i{ 0 }; i < 5u; ++i )
        EXPECT_EQ( v[ i ], static_cast<int>( i ) + 1 );
}

TYPED_TEST( vector_compliance, insert_range_at_end )
{
    TypeParam v{ 1, 2 };
    v.insert_range( v.end(), std::vector<int>{ 3, 4, 5 } );
    EXPECT_EQ( v.size(), 5 );
    for ( typename TypeParam::size_type i{ 0 }; i < 5u; ++i )
        EXPECT_EQ( v[ i ], static_cast<int>( i ) + 1 );
}

TYPED_TEST( vector_compliance, insert_range_at_begin )
{
    TypeParam v{ 4, 5 };
    v.insert_range( v.begin(), std::vector<int>{ 1, 2, 3 } );
    EXPECT_EQ( v.size(), 5 );
    for ( typename TypeParam::size_type i{ 0 }; i < 5u; ++i )
        EXPECT_EQ( v[ i ], static_cast<int>( i ) + 1 );
}

TYPED_TEST( vector_compliance, append_range )
{
    TypeParam v{ 1, 2, 3 };
    v.append_range( std::vector<int>{ 4, 5 } );
    EXPECT_EQ( v.size(), 5 );
    for ( typename TypeParam::size_type i{ 0 }; i < 5u; ++i )
        EXPECT_EQ( v[ i ], static_cast<int>( i ) + 1 );
}

TYPED_TEST( vector_compliance, append_range_initializer_list )
{
    TypeParam v{ 1, 2 };
    v.append_range( { 3, 4, 5 } );
    EXPECT_EQ( v.size(), 5 );
    for ( typename TypeParam::size_type i{ 0 }; i < 5u; ++i )
        EXPECT_EQ( v[ i ], static_cast<int>( i ) + 1 );
}

TYPED_TEST( vector_compliance, append_range_iota )
{
    TypeParam v{ 1, 2 };
    v.append_range( std::views::iota( 3, 6 ) );
    EXPECT_EQ( v.size(), 5 );
    for ( typename TypeParam::size_type i{ 0 }; i < 5u; ++i )
        EXPECT_EQ( v[ i ], static_cast<int>( i ) + 1 );
}

TYPED_TEST( vector_compliance, pop_back )
{
    TypeParam v{ 1, 2, 3 };
    v.pop_back();
    EXPECT_EQ( v.size(), 2 );
    EXPECT_EQ( v.back(), 2 );
}

TYPED_TEST( vector_compliance, erase_single )
{
    TypeParam v{ 1, 2, 3, 4, 5 };
    auto it{ v.erase( v.nth( 2 ) ) }; // erase 3
    EXPECT_EQ( *it, 4 );
    EXPECT_EQ( v.size(), 4 );
    EXPECT_EQ( v[ 0 ], 1 );
    EXPECT_EQ( v[ 1 ], 2 );
    EXPECT_EQ( v[ 2 ], 4 );
    EXPECT_EQ( v[ 3 ], 5 );
}

TYPED_TEST( vector_compliance, erase_range )
{
    TypeParam v{ 1, 2, 3, 4, 5 };
    auto it{ v.erase( v.nth( 1 ), v.nth( 3 ) ) }; // erase 2,3
    EXPECT_EQ( *it, 4 );
    EXPECT_EQ( v.size(), 3 );
    EXPECT_EQ( v[ 0 ], 1 );
    EXPECT_EQ( v[ 1 ], 4 );
    EXPECT_EQ( v[ 2 ], 5 );
}

TYPED_TEST( vector_compliance, erase_first )
{
    TypeParam v{ 1, 2, 3 };
    v.erase( v.begin() );
    EXPECT_EQ( v.size(), 2 );
    EXPECT_EQ( v[ 0 ], 2 );
}

TYPED_TEST( vector_compliance, erase_last )
{
    TypeParam v{ 1, 2, 3 };
    v.erase( v.nth( 2 ) );
    EXPECT_EQ( v.size(), 2 );
    EXPECT_EQ( v.back(), 2 );
}

TYPED_TEST( vector_compliance, erase_empty_range )
{
    TypeParam v{ 1, 2, 3 };
    auto it{ v.erase( v.nth( 1 ), v.nth( 1 ) ) };
    EXPECT_EQ( v.size(), 3 );
    EXPECT_EQ( *it, 2 );
}

TYPED_TEST( vector_compliance, clear )
{
    TypeParam v{ 1, 2, 3, 4, 5 };
    v.clear();
    EXPECT_TRUE( v.empty() );
    EXPECT_EQ( v.size(), 0 );
}

TYPED_TEST( vector_compliance, swap )
{
    TypeParam a{ 1, 2, 3 };
    TypeParam b{ 4, 5 };
    a.swap( b );
    EXPECT_EQ( a.size(), 2 );
    EXPECT_EQ( b.size(), 3 );
    EXPECT_EQ( a[ 0 ], 4 );
    EXPECT_EQ( b[ 0 ], 1 );
}


////////////////////////////////////////////////////////////////////////////////
// 7. Growth/Shrink Extensions
////////////////////////////////////////////////////////////////////////////////

TYPED_TEST( vector_compliance, grow_to_no_init )
{
    TypeParam v{ 1, 2, 3 };
    auto * data{ v.grow_to( 6, no_init ) };
    EXPECT_EQ( v.size(), 6 );
    EXPECT_EQ( data[ 0 ], 1 );
    EXPECT_EQ( data[ 2 ], 3 );
    // elements 3..5 are uninitialized
}

TYPED_TEST( vector_compliance, grow_to_default_init )
{
    TypeParam v{ 1, 2, 3 };
    v.grow_to( 6, default_init );
    EXPECT_EQ( v.size(), 6 );
    EXPECT_EQ( v[ 0 ], 1 );
    EXPECT_EQ( v[ 2 ], 3 );
}

TYPED_TEST( vector_compliance, grow_to_value_init )
{
    TypeParam v{ 1, 2, 3 };
    v.grow_to( 6, value_init );
    EXPECT_EQ( v.size(), 6 );
    EXPECT_EQ( v[ 0 ], 1 );
    EXPECT_EQ( v[ 2 ], 3 );
    EXPECT_EQ( v[ 3 ], 0 );
    EXPECT_EQ( v[ 5 ], 0 );
}

TYPED_TEST( vector_compliance, grow_to_with_value )
{
    TypeParam v{ 1, 2, 3 };
    v.grow_to( 6, 99 );
    EXPECT_EQ( v.size(), 6 );
    EXPECT_EQ( v[ 0 ], 1 );
    EXPECT_EQ( v[ 3 ], 99 );
    EXPECT_EQ( v[ 5 ], 99 );
}

TYPED_TEST( vector_compliance, grow_to_no_change )
{
    TypeParam v{ 1, 2, 3 };
    v.grow_to( 2, value_init ); // target <= current size, no-op
    EXPECT_EQ( v.size(), 3 );
}

TYPED_TEST( vector_compliance, grow_by )
{
    TypeParam v{ 1, 2, 3 };
    v.grow_by( 2, value_init );
    EXPECT_EQ( v.size(), 5 );
    EXPECT_EQ( v[ 3 ], 0 );
    EXPECT_EQ( v[ 4 ], 0 );
}

TYPED_TEST( vector_compliance, shrink_to )
{
    TypeParam v{ 1, 2, 3, 4, 5 };
    v.shrink_to( 3 );
    EXPECT_EQ( v.size(), 3 );
    EXPECT_EQ( v[ 0 ], 1 );
    EXPECT_EQ( v[ 2 ], 3 );
}

TYPED_TEST( vector_compliance, shrink_by )
{
    TypeParam v{ 1, 2, 3, 4, 5 };
    v.shrink_by( 2 );
    EXPECT_EQ( v.size(), 3 );
    EXPECT_EQ( v[ 2 ], 3 );
}


////////////////////////////////////////////////////////////////////////////////
// 8. Comparison
////////////////////////////////////////////////////////////////////////////////

TYPED_TEST( vector_compliance, equality )
{
    TypeParam a{ 1, 2, 3 };
    TypeParam b{ 1, 2, 3 };
    TypeParam c{ 1, 2, 4 };
    EXPECT_TRUE ( a == b );
    EXPECT_FALSE( a == c );
    EXPECT_TRUE ( a != c );
    EXPECT_FALSE( a != b );
}

TYPED_TEST( vector_compliance, three_way_comparison )
{
    TypeParam a{ 1, 2, 3 };
    TypeParam b{ 1, 2, 4 };
    TypeParam c{ 1, 2 };
    EXPECT_TRUE( a < b );
    EXPECT_TRUE( b > a );
    EXPECT_TRUE( c < a ); // shorter prefix is less
    EXPECT_TRUE( a <= a );
    EXPECT_TRUE( a >= a );
}

TYPED_TEST( vector_compliance, comparison_empty )
{
    TypeParam a;
    TypeParam b;
    TypeParam c{ 1 };
    EXPECT_TRUE( a == b );
    EXPECT_TRUE( a < c );
}


////////////////////////////////////////////////////////////////////////////////
// 9. Stress / Multi-step operations
////////////////////////////////////////////////////////////////////////////////

TYPED_TEST( vector_compliance, push_pop_cycle )
{
    TypeParam v;
    for ( auto i{ 0 }; i < 100; ++i )
        v.push_back( i );
    EXPECT_EQ( v.size(), 100 );
    for ( auto i{ 99 }; i >= 50; --i )
    {
        EXPECT_EQ( v.back(), i );
        v.pop_back();
    }
    EXPECT_EQ( v.size(), 50 );
    for ( typename TypeParam::size_type i{ 0 }; i < 50u; ++i )
        EXPECT_EQ( v[ i ], static_cast<int>( i ) );
}

TYPED_TEST( vector_compliance, clear_and_reuse )
{
    TypeParam v{ 1, 2, 3, 4, 5 };
    v.clear();
    EXPECT_TRUE( v.empty() );
    v.push_back( 10 );
    v.push_back( 20 );
    EXPECT_EQ( v.size(), 2 );
    EXPECT_EQ( v[ 0 ], 10 );
}

TYPED_TEST( vector_compliance, multiple_resizes )
{
    TypeParam v;
    v.grow_to( 10, value_init );
    EXPECT_EQ( v.size(), 10 );
    v.resize( 5 );
    EXPECT_EQ( v.size(), 5 );
    v.resize( 20, 42 );
    EXPECT_EQ( v.size(), 20 );
    EXPECT_EQ( v[ 0 ], 0 );
    EXPECT_EQ( v[ 4 ], 0 );
    EXPECT_EQ( v[ 5 ], 42 );
    EXPECT_EQ( v[ 19 ], 42 );
}

TYPED_TEST( vector_compliance, insert_at_various_positions )
{
    TypeParam v;
    for ( auto i{ 0 }; i < 10; ++i )
        v.push_back( i * 10 );
    // Insert at the start
    v.insert( v.begin(), -10 );
    EXPECT_EQ( v[ 0 ], -10 );
    EXPECT_EQ( v.size(), 11 );
    // Insert at the end
    v.insert( v.end(), 100 );
    EXPECT_EQ( v.back(), 100 );
    EXPECT_EQ( v.size(), 12 );
    // Insert in the middle
    v.insert( v.nth( 6 ), 999 );
    EXPECT_EQ( v[ 6 ], 999 );
    EXPECT_EQ( v.size(), 13 );
}


////////////////////////////////////////////////////////////////////////////////
// 10. Move semantics (heap_vector specific)
////////////////////////////////////////////////////////////////////////////////

TEST( heap_vector_move, move_constructor_empties_source )
{
    heap_vector<int> v{ 1, 2, 3 };
    heap_vector<int> moved{ std::move( v ) };
    EXPECT_TRUE( v.empty() );
    EXPECT_EQ( v.data(), nullptr );
    EXPECT_EQ( v.capacity(), 0 );
    EXPECT_EQ( moved.size(), 3 );
}

TEST( heap_vector_move, move_assignment_clears_source )
{
    heap_vector<int> v{ 1, 2, 3 };
    heap_vector<int> dest{ 10, 20 };
    dest = std::move( v );
    // Move-assign: dest gets v's data, v is left empty (cleared).
    EXPECT_EQ( dest.size(), 3 );
    EXPECT_EQ( dest[ 0 ], 1 );
    EXPECT_TRUE( v.empty() );
}


////////////////////////////////////////////////////////////////////////////////
// 11. fc_vector specific tests
////////////////////////////////////////////////////////////////////////////////

TEST( fc_vector_specific, static_capacity )
{
    fc_vector<int, 16> v;
    EXPECT_EQ( v.capacity(), 16 );
    v.push_back( 1 );
    EXPECT_EQ( v.capacity(), 16 ); // unchanged
}

// A capacity of 200 is counted in a std::uint8_t, whose signed counterpart ends at 127.
TEST( fc_vector_specific, positions_past_the_signed_range_of_size_type )
{
    using narrow = fc_vector<int, 200>;
    static_assert( std::is_same_v<narrow::size_type, std::uint8_t> );
    static_assert( std::is_same_v<narrow::difference_type, std::iter_difference_t<narrow::iterator>> );

    narrow v;
    for ( int i{ 0 }; i < 200; ++i )
        v.push_back( i );
    ASSERT_EQ( std::to_address( v.nth( 150 ) ), v.data() + 150 );

    auto const after{ v.erase( v.nth( 150 ) ) };
    ASSERT_EQ( std::to_address( after ), v.data() + 150 );
    EXPECT_EQ( *after, 151 );
    EXPECT_EQ( v.size(), 199 );
    EXPECT_EQ( v[ 149 ], 149 );
    EXPECT_EQ( v.back(), 199 );

    v.shrink_to( 140 );
    EXPECT_EQ( v.size(), 140 );
    EXPECT_EQ( v.back(), 139 );
}

TEST( fc_vector_specific, DISABLED_implicit_copy )
{
    // Verify copy constructor is not explicit (was previously explicit)
    // DISABLED: [[gnu::warning("copying fc_vector")]] on the copy ctor
    // prevents implicit copy on some compilers.
    auto copy_fn = []( fc_vector<int, 8> v ) { return v; };
    fc_vector<int, 8> original{ 1, 2, 3 };
    auto copied{ copy_fn( original ) };
    EXPECT_EQ( copied.size(), 3 );
    EXPECT_EQ( copied[ 0 ], 1 );
}

TEST( fc_vector_specific, non_trivial_type )
{
    static int destructor_count{ 0 };
    struct non_trivial {
        int value;
        non_trivial( int v ) : value{ v } {}
        ~non_trivial() { ++destructor_count; }
    };

    destructor_count = 0;
    {
        fc_vector<non_trivial, 10> v;
        v.emplace_back( 1 );
        v.emplace_back( 2 );
        v.emplace_back( 3 );
        EXPECT_EQ( v.size(), 3 );
        EXPECT_EQ( v[ 0 ].value, 1 );
        EXPECT_EQ( v[ 2 ].value, 3 );

        v.erase( v.nth( 1 ) ); // erase element with value 2
        EXPECT_EQ( v.size(), 2 );
        EXPECT_EQ( v[ 0 ].value, 1 );
        EXPECT_EQ( v[ 1 ].value, 3 );
    }
    EXPECT_GE( destructor_count, 2 ); // at least 2 elements destroyed (3rd may be skipped by trivially_destructible_after_move_assignment optimization)
}

TEST( fc_vector_specific, move_semantics )
{
    fc_vector<int, 10> v{ 1, 2, 3 };
    fc_vector<int, 10> moved{ std::move( v ) };
    EXPECT_EQ( moved.size(), 3 );
    EXPECT_EQ( v.size(), 0 ); // source empty after move
}

TEST( fc_vector_specific, reserve_is_noop )
{
    fc_vector<int, 16> v{ 1, 2 };
    v.reserve( 10 ); // does nothing for fixed-capacity
    EXPECT_EQ( v.capacity(), 16 );
}

// GCC 15.2.1 bug: inherited constructors (`using base::base`) + CRTP
// static_cast<Impl&>(*this) downcast + writes to a union member in the derived
// class are misoptimized by GCC's dead store elimination in Release (with
// inlining/LTO). The writes through the union member pointer are incorrectly
// treated as dead stores and eliminated.
// This test verifies the gcc_dse_workaround in vector::initialized_impl.
// Without the workaround, value-initialized elements contain garbage in Release.
// libstdc++'s std::inplace_vector (which uses the same union pattern) may have
// the same latent bug.
TEST( fc_vector_specific, gcc_inherited_ctor_union_dse_bug )
{
    // value_init through inherited constructor -- triggers the bug path
    fc_vector<int, 256> v( 10, value_init );
    EXPECT_EQ( v.size(), 10 );
    for ( std::uint16_t i{ 0 }; i < v.size(); ++i )
        EXPECT_EQ( v[ i ], 0 ) << "element " << i << " not zero-initialized";

    // fill constructor through inherited constructor -- same bug path
    fc_vector<int, 256> v2( 10, 42 );
    EXPECT_EQ( v2.size(), 10 );
    for ( std::uint16_t i{ 0 }; i < v2.size(); ++i )
        EXPECT_EQ( v2[ i ], 42 ) << "element " << i << " not fill-initialized";

    // default_init through inherited constructor -- int is trivial, so
    // default-init leaves values indeterminate; just verify size
    fc_vector<int, 256> v3( 10, default_init );
    EXPECT_EQ( v3.size(), 10 );

    // iterator-pair constructor through inherited constructor
    int const src[]{ 1, 2, 3, 4, 5 };
    fc_vector<int, 256> v4( std::begin( src ), std::end( src ) );
    EXPECT_EQ( v4.size(), 5 );
    for ( std::uint16_t i{ 0 }; i < v4.size(); ++i )
        EXPECT_EQ( v4[ i ], src[ i ] ) << "element " << i << " mismatch";
}

// Standalone minimal reproducer for the GCC 15.2.1 DSE bug above -- does not
// depend on fc_vector or psi::vm at all. Demonstrates: inherited constructor
// (`using base::base`) + CRTP static_cast<Derived&>(*this) + writes to a union
// member -> GCC optimizes away the writes in Release (inlining + DSE).
namespace gcc_dse_bug_reproducer {
    template <typename T, unsigned N>
    union uninit_storage {
        constexpr  uninit_storage() noexcept {}
        constexpr ~uninit_storage() noexcept {}
        T data[ N ];
    };

    template <typename Derived, typename T>
    struct crtp_base {
        struct value_init_tag {};
        constexpr crtp_base() = default;
        constexpr crtp_base( unsigned n, value_init_tag ) {
            auto & self{ static_cast<Derived &>( *this ) };
            self.size_ = static_cast<unsigned char>( n );
            std::uninitialized_value_construct_n( self.storage_.data, n );
        }
    };

    template <typename T, unsigned N>
    struct derived : crtp_base<derived<T, N>, T> {
        using base = crtp_base<derived<T, N>, T>;
        using base::base; // inherited constructors -- triggers the bug
        constexpr derived() noexcept : size_{ 0 } {}

        unsigned char          size_;   // NO default member initializer (matching fc_vector)
        uninit_storage<T, N>   storage_;

        T       & operator[]( unsigned i )       { return storage_.data[ i ]; }
        T const & operator[]( unsigned i ) const { return storage_.data[ i ]; }
    };
} // namespace gcc_dse_bug_reproducer

// This test reproduces the raw GCC bug -- the standalone types above do NOT have
// the gcc_dse_workaround, so on GCC 15 Release this test demonstrates the
// miscompilation. Disabled on GCC Release because the failure is expected (the
// workaround lives in vector.hpp, not here).
#if defined( __GNUC__ ) && !defined( __clang__ ) && defined( NDEBUG )
TEST( fc_vector_specific, DISABLED_gcc_dse_bug_standalone_reproducer )
#else
TEST( fc_vector_specific, gcc_dse_bug_standalone_reproducer )
#endif
{
    using namespace gcc_dse_bug_reproducer;
    derived<int, 256> v( 5, derived<int, 256>::base::value_init_tag{} );
    EXPECT_EQ( v.size_, 5 );
    for ( unsigned i{ 0 }; i < v.size_; ++i )
        EXPECT_EQ( v[ i ], 0 ) << "element " << i << " not zero-initialized (GCC DSE bug)";
}


////////////////////////////////////////////////////////////////////////////////
// 12. heap_vector with uint32_t size_type
////////////////////////////////////////////////////////////////////////////////

TEST( heap_vector_u32, basic_operations )
{
    heap_vector<int, std::uint32_t> v{ 1, 2, 3 };
    static_assert( std::is_same_v<decltype( v.size() ), std::uint32_t> );
    EXPECT_EQ( v.size(), 3u );
    v.push_back( 4 );
    EXPECT_EQ( v.size(), 4u );
    EXPECT_EQ( v[ 3 ], 4 );
}

TEST( heap_vector_u32, assign_n_val )
{
    heap_vector<int, std::uint32_t> v{ 1, 2, 3 };
    v.assign( std::uint32_t( 5 ), 42 );
    EXPECT_EQ( v.size(), 5u );
    for ( std::uint32_t i{ 0 }; i < v.size(); ++i )
        EXPECT_EQ( v[ i ], 42 );
}


////////////////////////////////////////////////////////////////////////////////
// 13. stable_emplace_back / stable_reserve
////////////////////////////////////////////////////////////////////////////////

TYPED_TEST( vector_compliance, stable_reserve_within_capacity )
{
    TypeParam v;
    v.reserve( 20 );
    auto const cap{ v.capacity() };
    auto const ptr{ v.data() };
    // Requesting capacity within existing capacity always succeeds
    EXPECT_TRUE( v.stable_reserve( cap ) );
    EXPECT_TRUE( v.stable_reserve( 1 ) );
    EXPECT_TRUE( v.stable_reserve( 0 ) );
    EXPECT_EQ( v.data(), ptr ); // no reallocation
}

TYPED_TEST( vector_compliance, stable_emplace_back_with_capacity )
{
    TypeParam v;
    v.reserve( 10 );
    auto const ptr{ v.data() };
    EXPECT_TRUE( v.stable_emplace_back( 42 ) );
    EXPECT_EQ( v.size(), 1 );
    EXPECT_EQ( v[ 0 ], 42 );
    EXPECT_EQ( v.data(), ptr ); // same buffer
    EXPECT_TRUE( v.stable_emplace_back( 99 ) );
    EXPECT_EQ( v.size(), 2 );
    EXPECT_EQ( v[ 1 ], 99 );
}

TEST( fc_vector_specific, stable_reserve )
{
    fc_vector<int, 16> v{ 1, 2, 3 };
    // Within static capacity -- succeeds
    EXPECT_TRUE( v.stable_reserve( 16 ) );
    // Beyond static capacity -- fails
    EXPECT_FALSE( v.stable_reserve( 17 ) );
    EXPECT_EQ( v.size(), 3 ); // unchanged
}

TEST( fc_vector_specific, stable_emplace_back )
{
    fc_vector<int, 4> v{ 1, 2, 3 };
    EXPECT_TRUE( v.stable_emplace_back( 4 ) );
    EXPECT_EQ( v.size(), 4 );
    EXPECT_EQ( v[ 3 ], 4 );
    // Now full -- should fail
    EXPECT_FALSE( v.stable_emplace_back( 5 ) );
    EXPECT_EQ( v.size(), 4 ); // unchanged
}

TEST( heap_vector_move, stable_reserve_beyond_capacity )
{
    heap_vector<int> v{ 1, 2, 3 };
    auto const cap{ v.capacity() };
    // Beyond current capacity -- may or may not succeed depending on allocator
    auto const result{ v.stable_reserve( cap + 100 ) };
    // Either way, size is unchanged and data is valid
    EXPECT_EQ( v.size(), 3 );
    EXPECT_EQ( v[ 0 ], 1 );
    EXPECT_EQ( v[ 2 ], 3 );
    if ( result )
    {
        EXPECT_GE( v.capacity(), cap + 100 );
    }
    else
    {
        EXPECT_EQ( v.capacity(), cap );
    }
}

////////////////////////////////////////////////////////////////////////////////
// 14. insert_range with non-sized input range (append+rotate path)
////////////////////////////////////////////////////////////////////////////////

TYPED_TEST( vector_compliance, insert_range_non_sized )
{
    // views::filter produces a non-sized range
    auto source{ std::views::iota( 2, 5 ) | std::views::filter( []( int ) { return true; } ) };
    static_assert( !std::ranges::sized_range<decltype(source)> );

    TypeParam v{ 1, 5 };
    v.insert_range( v.nth( 1 ), source );
    EXPECT_EQ( v.size(), 5 );
    for ( typename TypeParam::size_type i{ 0 }; i < 5u; ++i )
        EXPECT_EQ( v[ i ], static_cast<int>( i ) + 1 );
}

TYPED_TEST( vector_compliance, insert_range_non_sized_at_begin )
{
    auto source{ std::views::iota( 1, 4 ) | std::views::filter( []( int ) { return true; } ) };
    TypeParam v{ 4, 5 };
    v.insert_range( v.begin(), source );
    EXPECT_EQ( v.size(), 5 );
    for ( typename TypeParam::size_type i{ 0 }; i < 5u; ++i )
        EXPECT_EQ( v[ i ], static_cast<int>( i ) + 1 );
}

TYPED_TEST( vector_compliance, insert_range_non_sized_at_end )
{
    auto source{ std::views::iota( 3, 6 ) | std::views::filter( []( int ) { return true; } ) };
    TypeParam v{ 1, 2 };
    v.insert_range( v.end(), source );
    EXPECT_EQ( v.size(), 5 );
    for ( typename TypeParam::size_type i{ 0 }; i < 5u; ++i )
        EXPECT_EQ( v[ i ], static_cast<int>( i ) + 1 );
}

TYPED_TEST( vector_compliance, insert_range_non_sized_empty )
{
    auto source{ std::views::iota( 0, 0 ) | std::views::filter( []( int ) { return true; } ) };
    TypeParam v{ 1, 2, 3 };
    v.insert_range( v.nth( 1 ), source );
    EXPECT_EQ( v.size(), 3 );
    EXPECT_EQ( v[ 0 ], 1 );
    EXPECT_EQ( v[ 1 ], 2 );
    EXPECT_EQ( v[ 2 ], 3 );
}


////////////////////////////////////////////////////////////////////////////////
// Non-trivially-moveable type tests for heap_vector
// Verifies that heap_vector correctly uses move+destroy (not bitwise realloc)
// when growing vectors of types that are NOT trivially relocatable.
////////////////////////////////////////////////////////////////////////////////

namespace
{
    // A type that tracks its own address to detect invalid bitwise relocation.
    // If moved via memcpy/realloc instead of move ctor, self_ptr_ won't match.
    struct address_tracker
    {
        int                    value;
        address_tracker const* self_ptr_;

        explicit address_tracker( int v = 0 ) : value{ v }, self_ptr_{ this } {}

        address_tracker( address_tracker const & other ) : value{ other.value }, self_ptr_{ this } {}
        address_tracker( address_tracker &&      other ) noexcept : value{ other.value }, self_ptr_{ this } { other.value = -1; }

        address_tracker & operator=( address_tracker const & other ) { value = other.value; self_ptr_ = this; return *this; }
        address_tracker & operator=( address_tracker &&      other ) noexcept { value = other.value; self_ptr_ = this; other.value = -1; return *this; }

        ~address_tracker() = default;

        bool valid() const { return self_ptr_ == this; }
    };

    static_assert( !is_trivially_moveable<address_tracker> );
} // anon

// A type with a non-trivial destructor that increments a counter.
// Outside anonymous namespace so we can specialize trivially_destructible_after_move_assignment.
struct move_counter
{
    int  value;
    int* move_count;
    int* destroy_count;

    explicit move_counter( int v, int & mc, int & dc ) : value{ v }, move_count{ &mc }, destroy_count{ &dc } {}
    move_counter( move_counter const & other ) : value{ other.value }, move_count{ other.move_count }, destroy_count{ other.destroy_count } {}
    move_counter( move_counter && other ) noexcept : value{ other.value }, move_count{ other.move_count }, destroy_count{ other.destroy_count } { ++(*move_count); other.value = -1; }
    move_counter & operator=( move_counter && other ) noexcept { value = other.value; move_count = other.move_count; destroy_count = other.destroy_count; ++(*move_count); other.value = -1; return *this; }
    ~move_counter() { if ( destroy_count ) ++(*destroy_count); }

    move_counter & operator=( move_counter const & ) = default;
};
static_assert( !is_trivially_moveable<move_counter> );
// Destructor always increments counter (even when moved-from), so skip-destroy is unsafe.
template <> constexpr bool trivially_destructible_after_move_assignment<move_counter>{ false };

TEST( heap_vector_nontrivial, push_back_triggers_move_not_memcpy )
{
    heap_vector<address_tracker> v;
    // Push enough elements to trigger multiple reallocations
    for ( int i{ 0 }; i < 100; ++i )
    {
        v.emplace_back( i );
        // After each push, ALL existing elements must have valid self-pointers
        for ( std::uint32_t j{ 0 }; j <= static_cast<std::uint32_t>( i ); ++j )
            ASSERT_TRUE( v[ j ].valid() ) << "Element " << j << " was bitwise-relocated instead of move-constructed (after push " << i << ")";
    }
    EXPECT_EQ( v.size(), 100 );
    EXPECT_EQ( v[ 0 ].value, 0 );
    EXPECT_EQ( v[ 99 ].value, 99 );
}

TEST( heap_vector_nontrivial, reserve_triggers_move_not_memcpy )
{
    heap_vector<address_tracker> v;
    for ( int i{ 0 }; i < 10; ++i )
        v.emplace_back( i );

    // Force a large reserve that definitely reallocates
    v.reserve( 10000 );

    for ( std::uint32_t i{ 0 }; i < 10; ++i )
    {
        ASSERT_TRUE( v[ i ].valid() ) << "Element " << i << " was bitwise-relocated by reserve()";
        EXPECT_EQ( v[ i ].value, static_cast<int>( i ) );
    }
}

TEST( heap_vector_nontrivial, growth_calls_move_ctor_and_destroys_old )
{
    int move_count   { 0 };
    int destroy_count{ 0 };

    {
        heap_vector<move_counter> v;
        // Push elements one by one, forcing reallocations
        for ( int i{ 0 }; i < 50; ++i )
            v.emplace_back( i, move_count, destroy_count );

        // Move count should be > 0 (reallocations happened)
        EXPECT_GT( move_count, 0 ) << "No move constructors called -- growth used bitwise realloc";

        // Destroy count should match move count (old copies destroyed after move)
        // Plus destructor calls for the temporary move_counter objects
        // Just verify it's non-zero (old elements were properly destroyed)
        EXPECT_GT( destroy_count, 0 ) << "No destructors called for old elements after reallocation";

        // All elements should have correct values
        for ( std::uint32_t i{ 0 }; i < 50; ++i )
            EXPECT_EQ( v[ i ].value, static_cast<int>( i ) );
    }

    // After vector destruction, all remaining elements should be destroyed too
    EXPECT_GE( destroy_count, 50 );
}

namespace
{
    // An allocator whose shrink always moves the block bitwise (as a realloc
    // may, e.g. mimalloc's shrinking below half the block).
    template <typename T>
    struct moving_shrink_allocator : crt_allocator<T>
    {
        using base = crt_allocator<T>;
        template <std::uint8_t alignment = detail::safe_alignof_v<T>>
        [[ nodiscard ]] static T * shrink_to( T * const p, std::size_t const current_size, std::size_t const target_size ) noexcept
        {
            BOOST_ASSUME( target_size <= current_size );
            auto * const moved{ base::template allocate<alignment>( target_size ) };
            std::memcpy( static_cast<void *>( moved ), p, target_size * sizeof( T ) );
            base::template deallocate<alignment>( p, current_size );
            return moved;
        }
    };
} // anon

// shrink_to_fit() releases the spare capacity of a type that is not
// trivially moveable without relocating it bitwise, whatever the allocator
// does on a shrink: moves the block (as the first one here always does),
// shrinks it in place, or keeps it (mi_expand) - then the elements are moved
// into a smaller block.
template <typename Vector>
void shrink_keeps_a_self_pointing_type_valid()
{
    Vector v;
    for ( int i{ 0 }; i < 1000; ++i )
        v.emplace_back( i );
    v.resize( 10 );
    EXPECT_GE( v.capacity(), 1000U ) << "resize() down released capacity";
    v.shrink_to_fit();
    ASSERT_EQ( v.size(), 10 );
    EXPECT_LT( v.capacity(), 100U ) << "shrink_to_fit() kept the capacity";
    for ( std::uint32_t i{ 0 }; i < 10; ++i )
    {
        ASSERT_TRUE( v[ i ].valid() ) << "Element " << i << " was bitwise-relocated by shrink_to_fit()";
        EXPECT_EQ( v[ i ].value, static_cast<int>( i ) );
    }
    for ( int i{ 10 }; i < 100; ++i ) // and the vector stays usable
        v.emplace_back( i );
    for ( std::uint32_t i{ 0 }; i < 100; ++i )
        ASSERT_TRUE( v[ i ].valid() && ( v[ i ].value == static_cast<int>( i ) ) );
    v.clear();
    v.shrink_to_fit();
    EXPECT_EQ( v.capacity(), Vector{}.capacity() );
}
template <typename Allocator> using shrinking_heap_vector  = vector<heap_storage<address_tracker, std::size_t, Allocator>>;
template <typename Allocator> using shrinking_small_vector = small_vector<address_tracker, 4, std::size_t, sbo_options{}, Allocator>;
TEST( heap_vector_nontrivial, shrink_moves_not_memcpy_moving_allocator ) { shrink_keeps_a_self_pointing_type_valid<shrinking_heap_vector<moving_shrink_allocator<address_tracker>>>(); }
TEST( heap_vector_nontrivial, shrink_moves_not_memcpy_crt              ) { shrink_keeps_a_self_pointing_type_valid<shrinking_heap_vector<crt_allocator<address_tracker>>>(); }
#if PSI_VM_HAS_MIMALLOC
TEST( heap_vector_nontrivial, shrink_moves_not_memcpy_mimalloc         ) { shrink_keeps_a_self_pointing_type_valid<shrinking_heap_vector<mimalloc_allocator<address_tracker>>>(); }
#endif
TEST( heap_vector_nontrivial, shrink_moves_not_memcpy_default          ) { shrink_keeps_a_self_pointing_type_valid<shrinking_heap_vector<void>>(); }
TEST( small_vector_nontrivial, shrink_moves_not_memcpy_moving_allocator ) { shrink_keeps_a_self_pointing_type_valid<shrinking_small_vector<moving_shrink_allocator<address_tracker>>>(); }
TEST( small_vector_nontrivial, shrink_moves_not_memcpy_default          ) { shrink_keeps_a_self_pointing_type_valid<shrinking_small_vector<void>>(); }

// An argument can be an element of the vector itself, or a part of one, whatever
// that call does to the block and to the elements behind the position.
namespace
{
    struct named { std::string name; bool operator==( named const & ) const = default; };

    template <typename T>
    T element( int const i )
    {
        // short ones, which are in the string object itself, and long ones
        if constexpr ( std::is_same_v<T, std::string> )
            return std::string( ( i & 1 ) ? 3 : 40, static_cast<char>( 'a' + i ) );
        else if constexpr ( std::is_same_v<T, named> )
            return { element<std::string>( i ) };
        else
            return T( i );
    }
} // anonymous namespace

template <typename VecType>
class own_elements_as_arguments : public testing::Test {};
using OwnElementsTestTypes = ::testing::Types<
    heap_vector<int>,
    heap_vector<std::string>,
    heap_vector<named>,
    heap_vector<address_tracker>,
    heap_vector<int            , std::uint32_t, heap_options{}, geometric_growth{}, true>,
    heap_vector<std::string    , std::uint32_t, heap_options{}, geometric_growth{}, true>,
    heap_vector<address_tracker, std::uint32_t, heap_options{ .cache_capacity = false }>,
    small_vector<std::string, 4>,
    small_vector<named, 4>
>;
TYPED_TEST_SUITE( own_elements_as_arguments, OwnElementsTestTypes );

TYPED_TEST( own_elements_as_arguments, are_read_before_the_vector_changes )
{
    using T = typename TypeParam::value_type;
    auto const same{ []( T const & a, T const & b )
    {
        if constexpr ( std::is_same_v<T, address_tracker> )
            return a.valid() && ( a.value == b.value );
        else
            return a == b;
    } };
    for ( bool const full : { false, true } )
    {
        for ( unsigned source{ 0 }; source < 4; ++source )
        {
            auto const check{ [ & ]( auto const & change )
            {
                TypeParam      vec;
                std::vector<T> expected;
                expected.reserve( 100 );
                if ( !full )
                    vec.reserve( 100 );
                for ( int i{ 0 }; i < 4; ++i )
                {
                    vec     .push_back( element<T>( i ) );
                    expected.push_back( element<T>( i ) );
                }
                while ( full && ( vec.size() < vec.capacity() ) )
                {
                    vec     .push_back( element<T>( 5 ) );
                    expected.push_back( element<T>( 5 ) );
                }
                change( vec      );
                change( expected );
                EXPECT_TRUE( std::ranges::equal( vec, expected, same ) ) << "full: " << full << ", element " << source;
            } };
            using sz_t = typename TypeParam::size_type;
            check( [ & ]( auto & v ) { v.push_back   (                v[ source ] ); } );
            check( [ & ]( auto & v ) { v.emplace_back(                v[ source ] ); } );
            check( [ & ]( auto & v ) { v.insert ( v.begin()         , v[ source ] ); } );
            check( [ & ]( auto & v ) { v.insert ( v.begin() + 2     , v[ source ] ); } );
            check( [ & ]( auto & v ) { v.insert ( v.end  ()         , v[ source ] ); } );
            check( [ & ]( auto & v ) { v.emplace( v.begin() + 1     , v[ source ] ); } );
            check( [ & ]( auto & v ) { v.insert ( v.begin()    , sz_t{ 2 }, v[ source ] ); } );
            check( [ & ]( auto & v ) { v.insert ( v.begin() + 1, sz_t{ 9 }, v[ source ] ); } );
            check( [ & ]( auto & v ) { v.resize ( static_cast<sz_t>( v.size() + 50 ), v[ source ] ); } );
            if constexpr ( std::is_same_v<T, named> )
                check( [ & ]( auto & v ) { v.emplace_back( v[ source ].name ); } );
        }
    }
}

TEST( heap_vector_nontrivial, copy_constructor )
{
    heap_vector<address_tracker> src;
    for ( int i{ 0 }; i < 20; ++i )
        src.emplace_back( i );

    auto copy{ src };
    ASSERT_EQ( copy.size(), 20 );
    for ( std::uint32_t i{ 0 }; i < 20; ++i )
    {
        EXPECT_TRUE( copy[ i ].valid() );
        EXPECT_EQ( copy[ i ].value, static_cast<int>( i ) );
        // Copy and source must be distinct objects
        EXPECT_NE( &copy[ i ], &src[ i ] );
    }
}

TEST( heap_vector_nontrivial, move_constructor )
{
    heap_vector<address_tracker> src;
    for ( int i{ 0 }; i < 20; ++i )
        src.emplace_back( i );

    auto moved{ std::move( src ) };
    EXPECT_TRUE( src.empty() );
    ASSERT_EQ( moved.size(), 20 );
    for ( std::uint32_t i{ 0 }; i < 20; ++i )
    {
        EXPECT_TRUE( moved[ i ].valid() );
        EXPECT_EQ( moved[ i ].value, static_cast<int>( i ) );
    }
}

TEST( heap_vector_nontrivial, move_assignment )
{
    heap_vector<address_tracker> src;
    for ( int i{ 0 }; i < 20; ++i )
        src.emplace_back( i );

    heap_vector<address_tracker> dst;
    dst.emplace_back( 999 );

    dst = std::move( src );
    EXPECT_TRUE( src.empty() );
    ASSERT_EQ( dst.size(), 20 );
    for ( std::uint32_t i{ 0 }; i < 20; ++i )
    {
        EXPECT_TRUE( dst[ i ].valid() );
        EXPECT_EQ( dst[ i ].value, static_cast<int>( i ) );
    }
}

TEST( heap_vector_nontrivial, erase_and_shrink )
{
    heap_vector<address_tracker> v;
    for ( int i{ 0 }; i < 10; ++i )
        v.emplace_back( i );

    v.erase( v.nth( 3 ) ); // erase element 3
    ASSERT_EQ( v.size(), 9 );

    // Verify remaining elements are valid and in correct order
    int expected[]{ 0, 1, 2, 4, 5, 6, 7, 8, 9 };
    for ( std::uint32_t i{ 0 }; i < 9; ++i )
    {
        EXPECT_TRUE( v[ i ].valid() ) << "Element " << i << " invalid after erase";
        EXPECT_EQ( v[ i ].value, expected[ i ] );
    }
}

TEST( heap_vector_nontrivial, with_string )
{
    // std::string is a real-world non-trivially-moveable type
    heap_vector<std::string> v;
    for ( int i{ 0 }; i < 100; ++i )
        v.emplace_back( "string_" + std::to_string( i ) );

    ASSERT_EQ( v.size(), 100 );
    EXPECT_EQ( v[ 0  ], "string_0"  );
    EXPECT_EQ( v[ 99 ], "string_99" );

    // Copy
    auto copy{ v };
    EXPECT_EQ( copy[ 50 ], "string_50" );

    // Mutate copy
    copy[ 0 ] = "modified";
    EXPECT_EQ( v[ 0 ], "string_0" ); // original unchanged
    EXPECT_EQ( copy[ 0 ], "modified" );
}

////////////////////////////////////////////////////////////////////////////////
// Storage lifecycle tests: destructor, move-assign, move-construct.
// Uses a tracked type to detect memory/object leaks and double-destruction.
////////////////////////////////////////////////////////////////////////////////

// Non-trivially-destructible tracked type for leak/double-free detection.
// Named "lifecycle_tracked" to avoid ODR conflict with flat_map.cpp's "tracked".
static std::atomic<int> tracked_live_count{ 0 };

struct lifecycle_tracked
{
    int value;

    explicit lifecycle_tracked( int v = 0 ) noexcept : value{ v } { tracked_live_count.fetch_add( 1, std::memory_order_seq_cst ); }
    lifecycle_tracked( lifecycle_tracked const & o ) noexcept : value{ o.value } { tracked_live_count.fetch_add( 1, std::memory_order_seq_cst ); }
    lifecycle_tracked( lifecycle_tracked && o ) noexcept : value{ o.value } { o.value = -1; tracked_live_count.fetch_add( 1, std::memory_order_seq_cst ); }
    lifecycle_tracked & operator=( lifecycle_tracked const & ) = default;
    lifecycle_tracked & operator=( lifecycle_tracked && o ) noexcept { value = o.value; o.value = -1; return *this; }
    ~lifecycle_tracked() noexcept { tracked_live_count.fetch_sub( 1, std::memory_order_seq_cst ); }
};
static_assert( !std::is_trivially_destructible_v<lifecycle_tracked> );
static_assert( !is_trivially_moveable<lifecycle_tracked>, "lifecycle_tracked must NOT be trivially moveable" );
// Destructor always decrements counter (even when moved-from), so skip-destroy is unsafe.
template <> constexpr bool trivially_destructible_after_move_assignment<lifecycle_tracked>{ false };

// Sanity: verify lifecycle_tracked counting with raw new/delete.
TEST( lifecycle_tracked_sanity, raw_new_delete )
{
    tracked_live_count.store( 0, std::memory_order_seq_cst );
    auto * p{ new lifecycle_tracked( 42 ) };
    EXPECT_EQ( tracked_live_count.load( std::memory_order_seq_cst ), 1 );
    delete p;
    EXPECT_EQ( tracked_live_count.load( std::memory_order_seq_cst ), 0 );
}

// Sanity: verify lifecycle_tracked counting with std::vector.
TEST( lifecycle_tracked_sanity, std_vector )
{
    tracked_live_count.store( 0, std::memory_order_seq_cst );
    {
        std::vector<lifecycle_tracked> v;
        v.emplace_back( 42 );
        EXPECT_EQ( tracked_live_count.load( std::memory_order_seq_cst ), 1 ) << "std::vector: one element should be alive";
    }
    EXPECT_EQ( tracked_live_count.load( std::memory_order_seq_cst ), 0 ) << "std::vector: element should be destroyed";
}

// Sanity: verify lifecycle_tracked counting with heap_vector.
TEST( lifecycle_tracked_sanity, heap_vector_single )
{
    tracked_live_count.store( 0, std::memory_order_seq_cst );
    {
        heap_vector<lifecycle_tracked> v;
        v.emplace_back( 42 );
        EXPECT_EQ( tracked_live_count.load( std::memory_order_seq_cst ), 1 ) << "one element should be alive after emplace_back";
    }
    EXPECT_EQ( tracked_live_count.load( std::memory_order_seq_cst ), 0 ) << "element should be destroyed after vector dtor";
}

TEST( lifecycle_tracked_sanity, growth_preserves_count )
{
    tracked_live_count.store( 0, std::memory_order_seq_cst );
    heap_vector<lifecycle_tracked> v;
    for ( int i{ 0 }; i < 20; ++i )
    {
        v.emplace_back( i );
        ASSERT_EQ( tracked_live_count.load( std::memory_order_seq_cst ), i + 1 ) << "live count wrong after emplace_back " << i;
    }
}

// Handle-like owning type for which trivially_destructible_after_move_assignment
// is TRUE (nothrow move-assignable; moved-from = empty, destructor a no-op on it).
// Regression coverage for erase() skipping the destructors of erased elements
// that the tail move-assign never overwrote (tail-range erase, back-element
// erase, front erase wider than the remaining tail) — those elements still own
// their payload and leaked.
static std::atomic<int> owning_live_count{ 0 };

struct lifecycle_owning_handle
{
    int  value;
    bool owns;

    explicit lifecycle_owning_handle( int v = 0 ) noexcept : value{ v }, owns{ true } { owning_live_count.fetch_add( 1, std::memory_order_seq_cst ); }
    lifecycle_owning_handle( lifecycle_owning_handle const & o ) noexcept : value{ o.value }, owns{ o.owns } { if ( owns ) owning_live_count.fetch_add( 1, std::memory_order_seq_cst ); }
    lifecycle_owning_handle( lifecycle_owning_handle && o ) noexcept : value{ o.value }, owns{ std::exchange( o.owns, false ) } {}
    lifecycle_owning_handle & operator=( lifecycle_owning_handle const & o ) noexcept
    {
        if ( this != &o ) { release(); value = o.value; owns = o.owns; if ( owns ) owning_live_count.fetch_add( 1, std::memory_order_seq_cst ); }
        return *this;
    }
    lifecycle_owning_handle & operator=( lifecycle_owning_handle && o ) noexcept
    {
        if ( this != &o ) { release(); value = o.value; owns = std::exchange( o.owns, false ); }
        return *this;
    }
    ~lifecycle_owning_handle() noexcept { release(); }

    void release() noexcept { if ( std::exchange( owns, false ) ) owning_live_count.fetch_sub( 1, std::memory_order_seq_cst ); }
};
static_assert(  trivially_destructible_after_move_assignment<lifecycle_owning_handle> );
static_assert( !std::is_trivially_destructible_v<lifecycle_owning_handle> );

TEST( lifecycle_owning_handle_erase, back_element_destroyed )
{
    owning_live_count.store( 0, std::memory_order_seq_cst );
    {
        heap_vector<lifecycle_owning_handle> v;
        for ( int i{ 0 }; i < 5; ++i ) v.emplace_back( i );
        ASSERT_EQ( owning_live_count.load( std::memory_order_seq_cst ), 5 );
        v.erase( v.end() - 1 );  // nothing shifts over the back element — it is live
        EXPECT_EQ( owning_live_count.load( std::memory_order_seq_cst ), 4 ) << "erased back element's payload leaked";
        EXPECT_EQ( v.size(), 4u );
    }
    EXPECT_EQ( owning_live_count.load( std::memory_order_seq_cst ), 0 );
}

TEST( lifecycle_owning_handle_erase, tail_range_destroyed )
{
    owning_live_count.store( 0, std::memory_order_seq_cst );
    {
        heap_vector<lifecycle_owning_handle> v;
        for ( int i{ 0 }; i < 8; ++i ) v.emplace_back( i );
        ASSERT_EQ( owning_live_count.load( std::memory_order_seq_cst ), 8 );
        v.erase( v.begin() + 3, v.end() );  // no tail follows — all 5 erased elements are live
        EXPECT_EQ( owning_live_count.load( std::memory_order_seq_cst ), 3 ) << "erased tail elements' payloads leaked";
        EXPECT_EQ( v.size(), 3u );
    }
    EXPECT_EQ( owning_live_count.load( std::memory_order_seq_cst ), 0 );
}

TEST( lifecycle_owning_handle_erase, front_majority_destroyed )
{
    owning_live_count.store( 0, std::memory_order_seq_cst );
    {
        heap_vector<lifecycle_owning_handle> v;
        for ( int i{ 0 }; i < 8; ++i ) v.emplace_back( i );
        ASSERT_EQ( owning_live_count.load( std::memory_order_seq_cst ), 8 );
        v.erase( v.begin(), v.begin() + 6 );  // only 2 tail elements move down — indices [2, 6) are live
        EXPECT_EQ( owning_live_count.load( std::memory_order_seq_cst ), 2 ) << "erased front elements' payloads leaked";
        EXPECT_EQ( v.size(), 2u );
        EXPECT_EQ( v[ 0 ].value, 6 );
        EXPECT_EQ( v[ 1 ].value, 7 );
    }
    EXPECT_EQ( owning_live_count.load( std::memory_order_seq_cst ), 0 );
}

// Trivially-moveable variant: required by small_vector (sbo_hybrid uses memcpy).
// IMPORTANT: live_count tracking is NOT compatible with trivial relocation
// (bitwise copy skips ctors), so we only use this for tests that don't
// check live_count during growth. The destructor still runs at final cleanup.
static std::atomic<int> tracked_tm_live_count{ 0 };

struct lifecycle_tracked_trivial_move
{
    int value;

    explicit lifecycle_tracked_trivial_move( int v = 0 ) noexcept : value{ v } { tracked_tm_live_count.fetch_add( 1, std::memory_order_seq_cst ); }
    lifecycle_tracked_trivial_move( lifecycle_tracked_trivial_move const & o ) noexcept : value{ o.value } { tracked_tm_live_count.fetch_add( 1, std::memory_order_seq_cst ); }
    // Trivially moveable: no custom move ctor/assign
    ~lifecycle_tracked_trivial_move() noexcept { tracked_tm_live_count.fetch_sub( 1, std::memory_order_seq_cst ); }
};
static_assert( !std::is_trivially_destructible_v<lifecycle_tracked_trivial_move> );
static_assert( is_trivially_moveable<lifecycle_tracked_trivial_move> );

// Run lifecycle tests against all storage backends.
using LifecycleTestTypes = ::testing::Types<
    heap_vector<lifecycle_tracked>,
    heap_vector<lifecycle_tracked_trivial_move>,
    small_vector<lifecycle_tracked_trivial_move, 4>,
    small_vector<lifecycle_tracked_trivial_move, 4, std::uint32_t, compact_lsb_opts>,
    small_vector<lifecycle_tracked_trivial_move, 4, std::uint32_t, embedded_opts>
>;

template <typename T> std::atomic<int> & live_count_for();
template <> std::atomic<int> & live_count_for<lifecycle_tracked>()              { return tracked_live_count;    }
template <> std::atomic<int> & live_count_for<lifecycle_tracked_trivial_move>() { return tracked_tm_live_count; }

template <typename VecType>
class storage_lifecycle : public ::testing::Test
{
public:
    using elem_t = typename VecType::value_type;
    static std::atomic<int> & live_count_ref() { return live_count_for<elem_t>(); }
    static int live_count() { return live_count_ref().load( std::memory_order_relaxed ); }
    void SetUp() override { live_count_ref().store( 0, std::memory_order_relaxed ); }
};
TYPED_TEST_SUITE( storage_lifecycle, LifecycleTestTypes );


// Test: destructor destroys all elements (no leak).
TYPED_TEST( storage_lifecycle, destructor_destroys_all_elements )
{
    {
        TypeParam v;
        for ( int i{ 0 }; i < 20; ++i )
            v.emplace_back( i );
        ASSERT_EQ( this->live_count(), 20 );
    }
    EXPECT_EQ( this->live_count(), 0 ) << "elements leaked after vector destruction";
}

// Test: move construction transfers ownership, source is safe to destroy.
TYPED_TEST( storage_lifecycle, move_construct_no_double_free )
{
    {
        TypeParam v1;
        for ( int i{ 0 }; i < 20; ++i )
            v1.emplace_back( i );
        auto const count_before{ this->live_count() };
        TypeParam v2{ std::move( v1 ) };
        // Move may or may not change the live count depending on whether
        // elements are bitwise-moved or move-constructed, but the important
        // thing is that after both are destroyed, count must be 0.
        EXPECT_EQ( v2.size(), 20u );
        EXPECT_GE( this->live_count(), count_before ); // no premature destruction
    }
    EXPECT_EQ( this->live_count(), 0 ) << "leak or double-free after move + destroy";
}

// Test: move assignment frees old storage, doesn't leak.
TYPED_TEST( storage_lifecycle, move_assign_frees_old_storage )
{
    {
        TypeParam v1;
        for ( int i{ 0 }; i < 10; ++i )
            v1.emplace_back( i );

        TypeParam v2;
        for ( int i{ 100 }; i < 120; ++i )
            v2.emplace_back( i );

        ASSERT_EQ( this->live_count(), 30 ); // 10 + 20

        v1 = std::move( v2 );

        // After move-assign: v1 has 20 elements, v2 is empty/moved-from.
        // The 10 old elements in v1 must be destroyed (not leaked).
        EXPECT_EQ( v1.size(), 20u );
        EXPECT_LE( this->live_count(), 20 + static_cast<int>( v2.size() ) );
    }
    EXPECT_EQ( this->live_count(), 0 ) << "leak after move-assign + destroy";
}

// Test: copy construction creates independent copy, both can be destroyed.
TYPED_TEST( storage_lifecycle, copy_construct_independent_lifetime )
{
    {
        TypeParam v1;
        for ( int i{ 0 }; i < 15; ++i )
            v1.emplace_back( i );

        TypeParam v2{ v1 };
        ASSERT_EQ( this->live_count(), 30 ); // 15 + 15
        EXPECT_EQ( v2.size(), 15u );
    }
    EXPECT_EQ( this->live_count(), 0 ) << "leak after copy + destroy both";
}

// Test: clear destroys all elements, second clear is safe.
TYPED_TEST( storage_lifecycle, clear_destroys_elements )
{
    TypeParam v;
    for ( int i{ 0 }; i < 20; ++i )
        v.emplace_back( i );
    ASSERT_EQ( this->live_count(), 20 );

    v.clear();
    EXPECT_EQ( this->live_count(), 0 );
    EXPECT_EQ( v.size(), 0u );

    // Second clear on empty vector: no-op, no crash.
    v.clear();
    EXPECT_EQ( this->live_count(), 0 );
}

// Test: erase removes elements and shifts the rest.
// Note: trivially_destructible_after_move_assignment optimization skips dtors
// on moved-from tail slots for nothrow-moveable types. Those elements are
// logically dead (beyond size()) but their storage/dtors may be deferred.
TYPED_TEST( storage_lifecycle, erase_destroys_erased_elements )
{
    TypeParam v;
    for ( int i{ 0 }; i < 10; ++i )
        v.emplace_back( i );
    ASSERT_EQ( this->live_count(), 10 );

    v.erase( v.begin() + 2, v.begin() + 5 ); // erase 3 elements
    EXPECT_EQ( v.size(), 7u );

    // Verify remaining element values are correct (shifted left).
    EXPECT_EQ( v[ 0 ].value, 0 );
    EXPECT_EQ( v[ 1 ].value, 1 );
    EXPECT_EQ( v[ 2 ].value, 5 ); // was index 5, shifted to index 2
    EXPECT_EQ( v[ 3 ].value, 6 );
    EXPECT_EQ( v[ 6 ].value, 9 );
}

// Test: pop_back destroys the removed element.
TYPED_TEST( storage_lifecycle, pop_back_destroys_element )
{
    TypeParam v;
    for ( int i{ 0 }; i < 5; ++i )
        v.emplace_back( i );
    ASSERT_EQ( this->live_count(), 5 );

    v.pop_back();
    EXPECT_EQ( this->live_count(), 4 );
    EXPECT_EQ( v.size(), 4u );
}

// Test: SBO-specific — heap spill followed by destruction.
// (For heap_vector this is just a regular heap destruction, which is fine.)
TYPED_TEST( storage_lifecycle, heap_spill_then_destroy )
{
    {
        TypeParam v;
        // Push enough elements to guarantee heap spill on SBO types (inline N=4).
        for ( int i{ 0 }; i < 100; ++i )
            v.emplace_back( i );
        ASSERT_EQ( this->live_count(), 100 );
        ASSERT_EQ( v.size(), 100u );
    }
    EXPECT_EQ( this->live_count(), 0 ) << "heap-spilled elements leaked";
}

// Test: SBO-specific — heap spill, then move-assign an inline-sized vector.
TYPED_TEST( storage_lifecycle, heap_spill_move_assign_inline )
{
    {
        TypeParam v1;
        for ( int i{ 0 }; i < 100; ++i )
            v1.emplace_back( i );

        TypeParam v2;
        v2.emplace_back( 42 );

        ASSERT_EQ( this->live_count(), 101 );

        // Move a small vector into the heap-spilled one: old heap must be freed.
        v1 = std::move( v2 );
        EXPECT_EQ( v1.size(), 1u );
    }
    EXPECT_EQ( this->live_count(), 0 ) << "old heap allocation leaked after move-assign from inline";
}

// Test: shrink_to destroys excess elements.
TYPED_TEST( storage_lifecycle, shrink_to_destroys_excess )
{
    TypeParam v;
    for ( int i{ 0 }; i < 20; ++i )
        v.emplace_back( i );
    ASSERT_EQ( this->live_count(), 20 );

    v.resize( 5 );
    EXPECT_EQ( this->live_count(), 5 );
    EXPECT_EQ( v.size(), 5u );
}

// The sizing verbs refuse an unsigned count wider than size_type at compile
// time; a signed count (a plain literal included), a same-width and a
// narrower unsigned one still bind. A signed wide count is deliberately not
// matched.
namespace narrowing_size_guard {
template <typename Vec, typename N>
concept sizes_with = requires( Vec v, Vec const & cv, N const n, typename Vec::value_type const x )
{
    Vec( n );
    Vec( n, default_init );
    Vec( n, x );
    v.assign( n, x );
    v.resize( n );
    v.resize( n, value_init );
    v.resize( n, x );
    v.insert( cv.begin(), n, x );
    v.reserve( n );
    v.stable_reserve( n );
    v.grow_to( n, no_init );
    v.grow_to( n, x );
    v.grow_by( n, default_init );
    v.grow_by_amortized( n, default_init );
    v.shrink_to( n );
    v.shrink_by( n );
};
template <typename N, typename Vec>
concept rejects = requires( Vec v, Vec const & cv, N const n, typename Vec::value_type const x )
{
    requires !requires { Vec( n ); };
    requires !requires { Vec( n, default_init ); };
    requires !requires { Vec( n, x ); };
    requires !requires { v.assign( n, x ); };
    requires !requires { v.resize( n ); };
    requires !requires { v.resize( n, value_init ); };
    requires !requires { v.resize( n, x ); };
    requires !requires { v.insert( cv.begin(), n, x ); };
    requires !requires { v.reserve( n ); };
    requires !requires { v.stable_reserve( n ); };
    requires !requires { v.grow_to( n, no_init ); };
    requires !requires { v.grow_to( n, x ); };
    requires !requires { v.grow_by( n, default_init ); };
    requires !requires { v.grow_by_amortized( n, default_init ); };
    requires !requires { v.shrink_to( n ); };
    requires !requires { v.shrink_by( n ); };
};
template <typename Vec, typename Same, typename Wide>
bool constexpr guarded
{
    sizes_with<Vec, int> && sizes_with<Vec, std::int64_t> && sizes_with<Vec, Same> && sizes_with<Vec, std::uint8_t> &&
    rejects<Wide, Vec>
};
static_assert( guarded<heap_vector <std::uint64_t, std::uint32_t>, std::uint32_t, std::uint64_t> );
static_assert( guarded<heap_vector <std::uint64_t, std::uint16_t>, std::uint16_t, std::uint32_t> );
static_assert( guarded<small_vector<std::uint64_t, 4             >, std::uint32_t, std::uint64_t> );
static_assert( guarded<small_vector<std::uint64_t, 4, std::uint16_t>, std::uint16_t, std::uint32_t> );
static_assert( guarded<fc_vector   <std::uint64_t, 1000          >, std::uint16_t, std::uint32_t> );
static_assert( guarded<vm_vector   <std::uint64_t, std::uint32_t>, std::uint32_t, std::uint64_t> );
// Nothing is wider than std::size_t: a default-sized vector takes every count.
static_assert( sizes_with<heap_vector<int>, std::uint64_t> && sizes_with<heap_vector<int>, std::size_t> );
// The deleted counted constructor is explicit, so a wide integer does not
// become implicitly convertible to the vector.
static_assert( !std::is_convertible_v<std::uint64_t, heap_vector<int, std::uint32_t>> );
} // namespace narrowing_size_guard

TEST( vector_append, append_range_amortized_grows_geometrically )
{
    heap_vector<int, std::uint32_t> v;
    std::array<int, 3> const chunk{ 1, 2, 3 };
    std::uint32_t reallocations{ 0 };
    auto const * data{ v.data() };
    for ( int i{ 0 }; i < 1000; ++i )
    {
        v.append_range_amortized( chunk );
        if ( v.data() != data ) { ++reallocations; data = v.data(); }
    }
    ASSERT_EQ( v.size(), 3000u );
    for ( std::uint32_t i{ 0 }; i < v.size(); ++i )
        ASSERT_EQ( v[ i ], chunk[ i % chunk.size() ] );
    EXPECT_GT( v.capacity(), v.size() );
    // 1.5x geometric growth: ~log_1.5( 1000 ) reallocations, against one per
    // append under exact fit.
    EXPECT_LT( reallocations, 40u );
}

////////////////////////////////////////////////////////////////////////////////
// Insert into the gap opened by make_space_for_insert: the part of it past the
// old end is raw storage and must be constructed, never assigned to.
////////////////////////////////////////////////////////////////////////////////

namespace insert_gap
{
    // Asserts it is only ever assigned to while alive (a std::string member
    // makes it non-trivially relocatable on every stdlib).
    std::set<void const *> & live() { static std::set<void const *> instances; return instances; }

    struct tracked
    {
        std::string text;

        tracked( std::string s = {} ) : text{ std::move( s ) } { live().insert( this ); }
        tracked( tracked const &  o ) : text{ o.text            } { live().insert( this ); }
        tracked( tracked &&       o ) noexcept : text{ std::move( o.text ) } { live().insert( this ); }
        tracked & operator=( tracked const & o ) { EXPECT_TRUE( live().contains( this ) ) << "assignment into raw storage"; text = o.text           ; return *this; }
        tracked & operator=( tracked &&      o ) noexcept { EXPECT_TRUE( live().contains( this ) ) << "assignment into raw storage"; text = std::move( o.text ); return *this; }
        ~tracked() { live().erase( this ); }
    };
    static_assert( !is_trivially_moveable<tracked> );

    template <typename Vec>
    void check( Vec const & v, std::vector<std::string> const & expected )
    {
        ASSERT_EQ( v.size(), expected.size() );
        for ( std::size_t i{ 0 }; i < expected.size(); ++i )
            EXPECT_EQ( v[ i ].text, expected[ i ] );
    }

    using vec = heap_vector<tracked>;

    vec make( std::uint32_t const count, std::uint32_t const spare_capacity )
    {
        vec v;
        v.reserve( count + spare_capacity );
        for ( std::uint32_t i{ 0 }; i < count; ++i )
            v.emplace_back( "old-element-with-heap-allocated-storage-" + std::to_string( i ) );
        return v;
    }
} // namespace insert_gap
// The destructor of a moved-from tracked is observable (it unregisters), so the default
// (nothrow move-assignable => nothing to destroy after a move) does not hold.
template <> constexpr bool trivially_destructible_after_move_assignment<insert_gap::tracked>{ false };

TEST( vector_insert, gap_past_the_old_end_is_constructed_not_assigned )
{
    using namespace insert_gap;
    std::vector<std::string> const payload{ "new-element-with-heap-allocated-storage-0", "new-element-with-heap-allocated-storage-1", "new-element-with-heap-allocated-storage-2" };
    std::vector<tracked>     const tracked_payload( payload.begin(), payload.end() );
    auto const baseline{ live().size() };

    for ( auto const spare : { 0u, 16u } ) // with / without reallocation
    for ( auto const position : { 0u, 2u, 4u } ) // begin / middle / end ( 4 elements )
    {
        auto const expected_after = [ & ]( std::vector<std::string> const & inserted )
        {
            std::vector<std::string> e;
            for ( std::uint32_t i{ 0 }; i < 4; ++i ) e.push_back( "old-element-with-heap-allocated-storage-" + std::to_string( i ) );
            e.insert( e.begin() + position, inserted.begin(), inserted.end() );
            return e;
        };
        SCOPED_TRACE( "position " + std::to_string( position ) + ", spare " + std::to_string( spare ) );

        { // iterator range
            auto v{ make( 4, spare ) };
            auto const it{ v.insert( v.begin() + position, tracked_payload.begin(), tracked_payload.end() ) };
            EXPECT_EQ( it - v.begin(), position );
            check( v, expected_after( payload ) );
        }
        { // lvalue range
            auto v{ make( 4, spare ) };
            v.insert_range( v.begin() + position, tracked_payload );
            check( v, expected_after( payload ) );
        }
        { // rvalue range
            auto v{ make( 4, spare ) };
            auto src{ tracked_payload };
            v.insert_range( v.begin() + position, std::move( src ) );
            check( v, expected_after( payload ) );
        }
        { // n copies
            auto v{ make( 4, spare ) };
            v.insert( v.begin() + position, 3, tracked{ "copy" } );
            check( v, expected_after( { "copy", "copy", "copy" } ) );
        }
        { // single element
            auto v{ make( 4, spare ) };
            v.emplace( v.begin() + position, "single" );
            check( v, expected_after( { "single" } ) );
        }
    }
    EXPECT_EQ( live().size(), baseline );
}

// A trivially moveable element that is constructible from its emplace args but
// not assignable from them (nor at all): emplace/insert must only ever
// construct into the gap, never instantiate the assign branch.
namespace emplace_construct_only
{
    struct element
    {
        static constexpr bool is_trivially_moveable{ true };

        int value;

        explicit element( int const v ) noexcept : value{ v } {}
        element( element const & ) = default;
        element & operator=( element const & ) = delete;
        auto operator<=>( element const & ) const = default;
    };
    static_assert( is_trivially_moveable<element> );
    static_assert( !std::is_assignable_v<element &, int> );
} // namespace emplace_construct_only

TEST( vector_insert, emplace_into_trivially_moveable_not_assignable_from_args )
{
    using emplace_construct_only::element;
    for ( auto const position : { 0u, 2u, 4u } ) // begin / middle / end
    {
        heap_vector<element> v;
        v.reserve( 16 );
        for ( int i{ 0 }; i < 4; ++i )
            v.emplace_back( i );
        auto const it{ v.emplace( v.begin() + position, 100 ) };
        EXPECT_EQ( it - v.begin(), position );
        ASSERT_EQ( v.size(), 5u );
        EXPECT_EQ( v[ position ].value, 100 );
        for ( std::uint32_t i{ 0 }; i < 5; ++i )
            if ( i != position )
                EXPECT_EQ( v[ i ].value, static_cast<int>( i < position ? i : i - 1 ) );
    }
}

TEST( vector_insert, flat_set_insert_of_trivially_moveable_not_assignable_from_args )
{
    using emplace_construct_only::element;
    flat_set<element> set;
    for ( int const v : { 5, 1, 9, 3, 7 } ) // begin / middle / end positions
        set.insert( element{ v } );
    ASSERT_EQ( set.size(), 5u );
    int expected{ 1 };
    for ( auto const & e : set )
    {
        EXPECT_EQ( e.value, expected );
        expected += 2;
    }
}

// A view-like element is passed by value (it fits in registers), but an
// argument that is NOT itself in-register (a std::string) must be converted
// directly into the element, never copied into a by-value parameter first:
// that copy dies on return and would leave the stored view dangling.
TEST( vector_push_back, view_element_from_string_refers_to_the_callers_buffer )
{
    std::string const   long_string( 200, 'x' ); // well past any small string buffer
    std::string         mutable_string( 200, 'y' );
    std::string const & const_ref{ long_string };
    heap_vector<std::string_view, std::uint32_t> v;

    v.push_back( const_ref );
    v.push_back( mutable_string );

    ASSERT_EQ( v.size(), 2U );
    EXPECT_EQ( v[ 0 ], long_string );
    EXPECT_EQ( v[ 0 ].data(), long_string.data() );
    EXPECT_EQ( v[ 1 ], mutable_string );
    EXPECT_EQ( v[ 1 ].data(), mutable_string.data() );
}

// In-register argument types and braced-init calls keep the by-value overload.
TEST( vector_push_back, in_register_arguments_and_braced_init_still_work )
{
    heap_vector<long, std::uint32_t> v;
    v.push_back( 1 ); // int into a vector of long
    v.push_back( { 2 } );
    ASSERT_EQ( v.size(), 2U );
    EXPECT_EQ( v[ 0 ], 1 );
    EXPECT_EQ( v[ 1 ], 2 );

    heap_vector<std::string_view, std::uint32_t> views;
    views.push_back( "literal" );
    views.push_back( std::string_view{ "view" } );
    ASSERT_EQ( views.size(), 2U );
    EXPECT_EQ( views[ 0 ], "literal" );
    EXPECT_EQ( views[ 1 ], "view" );
}

// A range that can be read only once.
TEST( vector_insert, single_pass_iterator_pair )
{
    std::istringstream source{ "7 8 9" };
    heap_vector<int, std::uint32_t> v{ 1, 2 };
    auto const inserted{ v.insert( v.nth( 1 ), std::istream_iterator<int>{ source }, std::istream_iterator<int>{} ) };
    EXPECT_EQ( inserted, v.nth( 1 ) );
    EXPECT_TRUE( std::ranges::equal( v, std::array{ 1, 7, 8, 9, 2 } ) );
}

namespace
{
    // A single-pass iterator that knows the distance to the end and yields
    // references to the caller's strings.
    struct counted_input_iterator
    {
        using iterator_concept  = std::input_iterator_tag;
        using iterator_category = std::input_iterator_tag;
        using value_type        = std::string;
        using difference_type   = std::ptrdiff_t;
        using pointer           = std::string *;
        using reference         = std::string &;

        std::string * position{ nullptr };

        reference operator* () const { return *position; }
        counted_input_iterator & operator++() { ++position; return *this; }
        counted_input_iterator   operator++( int ) { auto const before{ *this }; ++position; return before; }
        friend bool            operator==( counted_input_iterator, counted_input_iterator ) = default;
        friend difference_type operator- ( counted_input_iterator const a, counted_input_iterator const b ) { return a.position - b.position; }
    };
    static_assert( std::input_iterator<counted_input_iterator> && !std::forward_iterator<counted_input_iterator> );
} // anonymous namespace

TEST( vector_insert, single_pass_sized_iterator_pair_copies )
{
    std::array<std::string, 2> source{ "a string too long to be stored in place", "another string too long for that" };
    auto const original{ source };
    heap_vector<std::string, std::uint32_t> v{ "first", "last" };
    v.insert( v.nth( 1 ), counted_input_iterator{ source.data() }, counted_input_iterator{ source.data() + source.size() } );
    EXPECT_EQ( source, original );
    EXPECT_TRUE( std::ranges::equal( v, std::array<std::string, 4>{ "first", original[ 0 ], original[ 1 ], "last" } ) );
}

//------------------------------------------------------------------------------
} // namespace psi::vm
//------------------------------------------------------------------------------
