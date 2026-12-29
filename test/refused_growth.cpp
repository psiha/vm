////////////////////////////////////////////////////////////////////////////////
///
/// \file refused_growth.cpp
/// ------------------------
///
/// A tree in a file whose growth fails, at each growth that an operation needs:
/// a limit on the size of the file stands for whatever makes it fail.
///
////////////////////////////////////////////////////////////////////////////////
//------------------------------------------------------------------------------
#include "refused_growth.hpp"

#ifndef _WIN32
#include <psi/vm/containers/b+tree.hpp>

#include <gtest/gtest.h>

#include <algorithm>
#include <array>
#include <compare>
#include <cstdint>
#include <filesystem>
#include <iterator>
#include <ostream>
#include <random>
#include <ranges>
#include <set>
#include <span>
#include <system_error>
#include <vector>
//------------------------------------------------------------------------------
namespace psi::vm
{
//------------------------------------------------------------------------------

namespace
{
    auto constexpr create{ flags::named_object_construction_policy::create_new_or_truncate_existing };

    // The largest a key can be: a node takes few, which makes a tree of few deep.
    struct wide_key
    {
        std::uint64_t value;
        std::uint64_t rest{ 0 };

        friend constexpr auto operator<=>( wide_key const &, wide_key const & ) = default;
        friend std::ostream & operator<<( std::ostream & out, wide_key const & key ) { return out << key.value; }
    };
    using deep_tree = bptree_set<wide_key>;
    using wide_keys = std::vector<wide_key>;

    // A whole tree of these keys...
    void expect_keys( deep_tree const & tree, wide_keys const & expected )
    {
        ASSERT_EQ  ( tree.size(), expected.size() );
        ASSERT_TRUE( std::ranges::equal( tree, expected ) );
        for ( auto const & key : expected )
            ASSERT_TRUE( tree.contains( key ) ) << key;
    }
    // ...that has no nodes besides the ones they are in.
    void expect_no_lost_nodes( deep_tree & tree )
    {
        for ( auto const & key : wide_keys( tree.begin(), tree.end() ) )
            ASSERT_TRUE( tree.erase( key ) );
        EXPECT_TRUE( tree.empty() );
        EXPECT_EQ  ( tree.nodes_used(), 0U );
    }

    auto constexpr page{ std::uint64_t{ 4096 } };

    class refused_growth : public testing::Test
    {
    protected:
        void TearDown() override
        {
            std::error_code ec;
            std::filesystem::remove( path, ec );
        }

        static constexpr auto path{ "refused_growth.bin" };

        static std::uint64_t length( char const * const file ) { return std::filesystem::file_size( file ); }

        // Runs change on a tree of `initial` keys, again and again: each time
        // the file may get one page longer than the time before, until change
        // gets through. After each failure the tree must have the keys it had
        // and none but those and the ones of `added`, and take the rest later.
        void at_each_growth( wide_keys const & initial, wide_keys const & added, auto const & change )
        {
            wide_keys all;
            std::ranges::set_union( initial, added, std::back_inserter( all ) );
            auto failures{ 0U };
            for ( auto more_pages{ 0U }; ; ++more_pages )
            {
                ASSERT_LT( more_pages, 10'000U );
                deep_tree tree;
                ASSERT_TRUE( tree.map_file( path, create )() );
                tree.insert( initial ); // which makes full leaves, and hardly a spare one
                auto const used{ tree.nodes_used() };
                bool fails;
                {
                    file_size_limit const limit{ length( path ) + more_pages * page };
                    fails = refused( [ & ] { change( tree ); } );
                }
                if ( !fails )
                {
                    expect_keys( tree, all );
                    break;
                }
                ++failures;
                wide_keys const kept( tree.begin(), tree.end() );
                ASSERT_NO_FATAL_FAILURE( expect_keys( tree, kept ) ) << more_pages;
                ASSERT_TRUE( std::ranges::includes( kept, initial ) && std::ranges::includes( all, kept ) ) << more_pages;
                if ( kept.size() == initial.size() )
                    ASSERT_EQ( tree.nodes_used(), used ) << more_pages;
                if ( more_pages % 2 )
                    change( tree );
                else
                    for ( auto const & key : added )
                        tree.insert( key );
                ASSERT_NO_FATAL_FAILURE( expect_keys( tree, all ) ) << more_pages;
                ASSERT_NO_FATAL_FAILURE( expect_no_lost_nodes( tree ) ) << more_pages;
            }
            EXPECT_TRUE( failures || ( added.size() * sizeof( wide_key ) < page_size ) ) << "these need more than a page";
        }

        // A few trees that differ in how full their last nodes are.
        void on_trees_of_many_sizes( auto const & make_added, auto const & change )
        {
            for ( std::uint64_t const size : { 0U, 1U, 31U, 400U, 3'000U } )
            {
                wide_keys initial;
                for ( std::uint64_t i{ 0 }; i < size; ++i )
                    initial.push_back( { i * 10 } );
                auto const added{ make_added( size * 10 ) };
                SCOPED_TRACE( size );
                ASSERT_NO_FATAL_FAILURE( at_each_growth( initial, added, [ & ]( deep_tree & tree ) { change( tree, added ); } ) );
            }
        }

        static wide_keys behind( std::uint64_t const end )
        {
            wide_keys keys;
            for ( auto key{ end }; key < end + 1'500; ++key )
                keys.push_back( { key } );
            return keys;
        }
        static wide_keys between( std::uint64_t const end ) // and behind
        {
            wide_keys keys;
            for ( auto key{ end / 40 * 10 }; key < end + 3'000; ++key )
                if ( key % 10 == 3 || key % 10 == 7 )
                    keys.push_back( { key } );
            return keys;
        }
        static wide_keys scattered( std::uint64_t const end ) // one for each full leaf, and behind
        {
            wide_keys keys;
            for ( std::uint64_t key{ 3 }; key < end; key += 310 )
                keys.push_back( { key } );
            for ( auto key{ end }; key < end + 700; ++key )
                keys.push_back( { key } );
            return keys;
        }
        static constexpr auto additions{ std::array{ &behind, &between, &scattered } };
    };
} // anonymous namespace

// Each growth fails once, wherever it falls in the splits of an insertion.
TEST_F( refused_growth, an_insertion_leaves_the_tree_as_it_was )
{
    struct tree_without_spare_room : deep_tree
    {
        void trim() { nodes_.shrink_to_fit(); } // (which leaves the nodes where they are)
    };
    // A header in front of the nodes moves the ends of the pages between them,
    // so that a split finds one free node, and not the second one it needs.
    for ( auto const variant : std::views::iota( 0U, 16U ) )
    {
        auto const hinted{ variant % 2 == 0 };
        SCOPED_TRACE( variant );
        std::mt19937_64 rng{ variant };
        tree_without_spare_room tree;
        ASSERT_TRUE( tree.map_file( path, create, header_info{ 1 + variant / 2 * 512, header_info::minimal_data_alignment } )() );
        std::set<wide_key> expected;
        auto failures{ 0U };
        while ( expected.size() < 3'000 )
        {
            wide_key const key{ rng() };
            auto const insert{ [ & ]
            {
                if ( hinted && !tree.empty() ) tree.insert( tree.lower_bound( key ), key );
                else                           tree.insert( key );
            } };
            auto const used{ tree.nodes_used() };
            bool fails;
            {
                file_size_limit const no_more{ length( path ) };
                fails = refused( insert );
            }
            if ( fails )
            {
                ++failures;
                ASSERT_EQ   ( tree.nodes_used(), used );
                ASSERT_FALSE( tree.contains( key ) );
                wide_keys const keys( expected.begin(), expected.end() );
                ASSERT_NO_FATAL_FAILURE( expect_keys( tree, keys ) );
                insert();
                tree.trim();
            }
            expected.insert( key );
        }
        EXPECT_GT( failures, 10U );
        expect_keys( tree, { expected.begin(), expected.end() } );
        expect_no_lost_nodes( tree );
    }
}

TEST_F( refused_growth, a_presorted_insertion_leaves_a_whole_tree )
{
    for ( auto const make_added : additions )
        on_trees_of_many_sizes( make_added, []( deep_tree & tree, wide_keys const & added ) { tree.insert_presorted( added ); } );
}

TEST_F( refused_growth, a_bulk_insertion_leaves_a_whole_tree )
{
    auto const unsized{ []( wide_keys const & keys ) { return keys | std::views::take_while( []( auto const & ) { return true; } ); } };
    for ( auto const make_added : additions )
    {
        on_trees_of_many_sizes( make_added, []( deep_tree & tree, wide_keys const & added ) { tree.insert( added ); } );
        // of a number of keys that is not known beforehand
        on_trees_of_many_sizes( make_added, [ & ]( deep_tree & tree, wide_keys const & added )
        {
            tree.insert( unsized( added ) );
        } );
    }
    // into an empty tree, with the last leaf anywhere in what the pool has got
    for ( auto leaves{ 1U }; leaves < 64; ++leaves )
    {
        SCOPED_TRACE( leaves );
        auto added{ behind( 0 ) };
        added.resize( std::min<std::size_t>( leaves * 20, added.size() ) );
        ASSERT_NO_FATAL_FAILURE( at_each_growth( {}, added, [ & ]( deep_tree & tree ) { tree.insert( unsized( added ) ); } ) );
    }
}

TEST_F( refused_growth, a_merge_leaves_a_whole_tree )
{
    for ( auto const make_added : additions )
        on_trees_of_many_sizes( make_added, []( deep_tree & tree, wide_keys const & added )
        {
            deep_tree source;
            source.map_memory();
            source.insert_presorted( added );
            tree.merge( source );
        } );
}

TEST_F( refused_growth, a_commit_leaves_both_trees_as_they_were )
{
    auto const after { behind( 0 ) };
    auto const before{ wide_keys( after.begin(), after.begin() + 100 ) };
    deep_tree tree;
    ASSERT_TRUE( tree.map_file( path, create )() );
    tree.insert_presorted( before );
    auto clone{ tree };
    clone.insert_presorted( std::span{ after }.subspan( before.size() ) );
    {
        file_size_limit const no_more{ length( path ) };
        EXPECT_TRUE( refused( [ & ] { clone.commit_to( tree ); } ) );
    }
    expect_keys( tree , before );
    expect_keys( clone, after  );
    clone.commit_to( tree );
    expect_keys( tree, after );
}

//------------------------------------------------------------------------------
} // namespace psi::vm
//------------------------------------------------------------------------------
#endif // !_WIN32
