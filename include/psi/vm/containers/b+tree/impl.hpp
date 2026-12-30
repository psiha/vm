#pragma once
////////////////////////////////////////////////////////////////////////////////
///
/// The comparator-dependent half: search, and the insert/erase/merge
/// entry points that have to search before they can place anything.
///
////////////////////////////////////////////////////////////////////////////////

#include "keyed_base.hpp"

#include <psi/vm/containers/komparator.hpp>
#include <psi/vm/containers/lookup.hpp>
#include <psi/vm/containers/noninitialized_array.hpp>

#include <psi/build/disable_warnings.hpp>

#include <boost/assert.hpp>
#include <boost/config_ex.hpp>
#include <boost/stl_interfaces/sequence_container_interface.hpp>

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <iterator>
#include <limits>
#include <memory>
#include <ranges>
#include <span>
#include <tuple>
#include <type_traits>
#include <utility>

//------------------------------------------------------------------------------
namespace psi::vm
{
//------------------------------------------------------------------------------

PSI_WARNING_DISABLE_PUSH()
PSI_WARNING_MSVC_DISABLE( 4127 ) // conditional expression is constant
PSI_WARNING_MSVC_DISABLE( 5030 ) // unrecognized attribute


/// How a forward search searches the rest of the leaf it starts in.  A forward
/// search starts from a position the caller already holds and only moves
/// forward: lower_bound_from, replace_keys_inplace, erase_sorted and
/// erase_sorted_exact, and the search for the next insertion point of the bulk
/// inserts (insert of a range, insert_presorted*) and merge into a unique tree.
/// It is chosen per call, as a template argument of each of those operations,
/// not per tree type.
///  * bisect    - the leaf is searched from the position on as a lookup from
///                the root searches a leaf: about log2( num_vals - offset ) + 2
///                comparisons wherever in the rest of the leaf the key is.
///  * gallop    - exponential search from the position: the keys 1, 2, 4, 8...
///                slots on are compared until one is not less than the key,
///                and only that last stride is bisected.  A key d slots on
///                takes at most 2 ceil( log2( d + 1 ) ) + 3 comparisons and
///                only the first 2d + 1 slots are read; a key near the end of a
///                full leaf takes up to about twice the comparisons of bisect.
///  * automatic - gallop for a direct comparator (is_direct_comparator: a
///                comparison reads nothing but the two keys it is handed and
///                costs about the same wherever the key is, so the search costs
///                what its comparisons cost); bisect for any other.
/// A leaf that the tree scans (use_linear_search_for_sorted_array) is scanned
/// from the position under every policy: a scan already costs what the
/// distance costs.  The insertion point of a non-unique tree (an upper bound,
/// past the keys equivalent to the inserted one) is searched as before under
/// every policy.
/// An indirect comparator - one that reads what orders a key from somewhere
/// else - pays for each comparison with a load that may miss the cache, and
/// gallop then trades the fewer comparisons it makes for a near key against
/// the more it makes for a far one: opt in with gallop when the keys a caller
/// searches for usually lie a few slots past the previous position and a
/// measurement of its own searches agrees.  benchmark_forward_search
/// (test/b+tree.cpp) measured, with 4096-byte nodes (1020 keys a leaf) on an
/// AMD EPYC 9B45, counting a difference smaller than the spread between
/// identical searches as none: with the keys themselves gallop was 1.3-3.1x
/// faster for keys 1 to 48 slots on and at gaps averaging 16 slots; with a
/// comparator that reads a 32-byte row of a column per key it was 8-18% faster
/// in a cached column for keys 1 to 6 slots on and at gaps averaging 16, and
/// 1.1-1.5x slower 48 to 200 slots on, while in a column that misses the cache
/// it was 10-27% slower 3, 6, 48 and 200 slots on and level 1 and 12 slots on.
enum struct forward_search : std::uint8_t
{
    automatic,
    gallop,
    bisect
}; // enum struct forward_search


////////////////////////////////////////////////////////////////////////////////
// \class bp_tree_impl
////////////////////////////////////////////////////////////////////////////////

template <typename Key, typename Comparator = std::less<>>
class bp_tree_impl
    :
    public  bptree_base_wkey<Key, bptree_base::leaf_front_gap<Key, Comparator>>,
#if 0 // reexamining...
    public  boost::stl_interfaces::sequence_container_interface<bp_tree_impl<Key, Comparator>, boost::stl_interfaces::element_layout::discontiguous>,
#endif
    protected Komparator<Comparator>
{
protected:
    using base = bptree_base_wkey<Key, bptree_base::leaf_front_gap<Key, Comparator>>;

    using Komp = Komparator<Comparator>;

    using depth_t        = base::depth_t;
    // named where it is defined, not through base: spelled through base, MSVC
    // rejects every explicit capacity argument of the node-local searches
    // (lower_bound<N>/upper_bound<N>) for a leaf
    using node_size_type = bptree_base::node_size_type;
    using key_const_arg  = base::key_const_arg;
    using node_slot      = base::node_slot;
    using node_header    = base::node_header;
    using leaf_node      = base::leaf_node;
    using root_node      = base::root_node;
    using inner_node     = base::inner_node;
    using parent_node    = base::parent_node;
    using fwd_iterator   = base::fwd_iterator;
    using  ra_iterator   = base:: ra_iterator;
    using find_pos       = base::find_pos;
    using iter_pos       = base::iter_pos;

    using bptree_base::as;
    using bptree_base::node;
    using bptree_base::shift_entries_left;
    using bptree_base::shift_entries_right;
    using bptree_base::lshift_entries;
    using bptree_base::rshift_entries;
    using bptree_base::lshift_chldrn;
    using bptree_base::rshift_chldrn;
    using bptree_base::slot_of;
    using bptree_base::underflowed;
    using bptree_base::verify;

    using base::free;
    using base::insrt_child;
    using base::leaf;
    using base::leaf_level;
    using base::parent;
    using base::right;
    using base::root;

public:
    static constexpr auto transparent_comparator{ requires{ typename Comparator::is_transparent; } };

    using size_type       = base::size_type;
    using value_type      = base::value_type;
    using       pointer   = value_type       *;
    using const_pointer   = value_type const *;
    using       reference = value_type       &;
    using const_reference = value_type const &;
    using       iterator  = base::      iterator;
    using const_iterator  = base::const_iterator;

    using const_ra_iterator = std::basic_const_iterator<ra_iterator>;

    using       iter_pair = std::pair<      iterator,       iterator>;
    using const_iter_pair = std::pair<const_iterator, const_iterator>;

    using base::empty;
    using base::size;
    using base::clear;

    bp_tree_impl(                             ) noexcept = default;
    bp_tree_impl( Comparator const & comparator ) noexcept : Komp{ comparator } {}
    bp_tree_impl( bp_tree_impl const & source ) : base{ source }, Komp{ static_cast<Komp const &>( source ) } {}
    bp_tree_impl( bp_tree_impl &&             ) noexcept = default;
    bp_tree_impl & operator=( bp_tree_impl && ) noexcept = default;

    [[ gnu::pure ]] const_iterator begin() const noexcept { return static_cast<iterator &&>( mutable_this().base::begin() ); }
    [[ gnu::pure ]] const_iterator   end() const noexcept { return static_cast<iterator &&>( mutable_this().base::  end() ); }

    [[ gnu::pure ]] auto random_access() const noexcept { return std::ranges::subrange{ ra_begin(), ra_end(), size() }; }
    [[ gnu::pure ]] const_ra_iterator ra_begin() const noexcept { return static_cast<ra_iterator &&>( mutable_this().base::ra_begin() ); }
    [[ gnu::pure ]] const_ra_iterator ra_end  () const noexcept { return static_cast<ra_iterator &&>( mutable_this().base::ra_end  () ); }

    template <forward_search Search = forward_search::automatic>
    size_type merge( bp_tree_impl       && other, bool unique );
    template <forward_search Search = forward_search::automatic>
    size_type merge( bp_tree_impl const &  other, bool unique );

    void swap( bp_tree_impl & other ) noexcept { base::swap( other ); }

    using Komp::comp;
    using Komp::lt;
    using Komp::gt;
    using Komp::eq;
    using Komp::le;
    using Komp::ge;

    // UB if the comparator is changed in such a way as to invalidate the order of elements already in the container
    [[ nodiscard, gnu::pure ]] Comparator & mutable_comp() noexcept { return this->comp(); }

protected: // pass-in-reg public function overloads/impls
    bp_tree_impl & mutable_this() const noexcept { return const_cast<bp_tree_impl &>( *this ); }
    base         & mutable_base() const noexcept { return mutable_this(); }

    bool contains_impl( Reg auto const key, bool const unique ) const noexcept { return find_internal<true>( key, unique ).first != nullptr; }

    [[ using gnu: pure, sysv_abi ]]
    const_iterator find_impl( Reg auto const key, bool const unique ) const noexcept
    {
        auto const find_result{ find_internal<true>( key, unique ) };
        if ( find_result.first ) [[ likely ]]
            return base::make_iter( *find_result.first, find_result.second );

        return end();
    }

    // Forward-only lower_bound: returns the first element >= key starting from pos.
    // Reuses find_from() which already computes the insertion point — but instead
    // of discarding non-exact positions, returns the lower_bound iterator.
    //
    // Contract (FORWARD-ONLY): the key must be ≥ the key currently at `pos`.
    // I.e. either `pos` is past-the-end of its leaf (value_offset == num_vals,
    // nothing to compare against), or `key ≥ leaf(pos.node).keys()[pos.value_offset]`.
    // Passing a smaller key would require walking *backward* in the leaf — a case
    // `find_from`'s one-leaf fast path doesn't support and which later trips the
    // `starting_leaf != containing_leaf || pos.pos == num_vals` assumption inside
    // `find_from` with no caller context.
    template <forward_search Search, Reg K>
    [[ using gnu: pure, sysv_abi ]]
    const_iterator lower_bound_from_impl( iter_pos const pos, K const key, bool const unique ) const noexcept
    {
        BOOST_ASSUME( !empty() );
        auto const & starting_leaf{ leaf( pos.node ) };
        BOOST_ASSERT_MSG
        (
            pos.value_offset == starting_leaf.num_vals ||
            !lt( key, starting_leaf.keys()[ pos.value_offset ] ),
            "lower_bound_from() contract violation: 'key' is smaller than the key at the given position"
        );
        auto const [p_leaf, next_pos]{ find_from<Search>( starting_leaf, pos.value_offset, key, unique ) };
        // next_pos.pos is the insertion point (first element >= key) regardless of exact_find
        if ( next_pos.pos < p_leaf->num_vals ) {
            return base::make_iter( *p_leaf, next_pos.pos );
        }
        // Key is past the end of the found leaf — advance to next leaf
        if ( p_leaf->right ) [[ unlikely ]] {
            return base::make_iter( base::leaf( p_leaf->right ), node_size_type{ 0 } );
        }
        return end();
    }

    [[ using gnu: pure, sysv_abi ]]
    const_iterator lower_bound_impl( Reg auto const key, bool const unique ) const noexcept
    {
        if ( !empty() ) [[ likely ]]
        {
            auto const location{ mutable_this().find_nodes_for( key, unique ) };
            // find_nodes_for() returns an insertion point, which can be one
            // pass the end of a node (like an end iterator, indicating an
            // append/push_back position) but iterators do not support this
            // (have to be initialized with a valid position for the increment
            // operator to work) - so such a position is expressed as the first
            // value of the following leaf, or, past the last leaf, as end()
            // (which is the last leaf at its num_vals offset, not a null node).
            if ( location.leaf_offset.pos == location.leaf.num_vals ) [[ unlikely ]] {
                BOOST_ASSUME( !location.leaf_offset.exact_find );
                if ( BOOST_UNLIKELY( !location.leaf.right ) )
                    return end();
                return base::make_iter( location.leaf.right, node_size_type{ 0 } );
            }
            return base::make_iter( location );
        }

        return end();
    }

    std::pair<const_iterator, bool> insert_impl( Reg auto const v, bool const unique )
    {
        if ( empty() )
        {
            auto & new_root{ static_cast<leaf_node &>( base::create_root() ) };
            BOOST_ASSUME( new_root.num_vals == 1 );
            new_root.key( 0 ) = v;
            return { begin(), true };
        }

        auto const [p_leaf, pos]{ find_insertion_point( v, unique ) };
        if ( pos.exact_find ) [[ unlikely ]] {
            BOOST_ASSUME( unique );
            return { base::make_iter( *p_leaf, pos.pos ), false };
        }
        auto const insert_pos_next{ base::insert( *p_leaf, pos.pos, static_cast<Key>( v ), { /*insertion starts from leaves which do not have children*/ } ) };
        ++this->hdr().size_;
        return { base::make_iter( insert_pos_next ), true };
    }

    const_iterator insert_impl( const_iterator const pos_hint, Reg auto const v, [[ maybe_unused ]] bool const unique )
    {
        // yes, for starters, generic 'hint as just a hint' is not supported:
        // the hint has to be the exact resulting position, i.e. lower_bound(v).
        // end() is a valid hint - it is the append position (the last leaf at
        // its num_vals offset) and is what lower_bound() yields for a value
        // greater than every value in the tree.
        BOOST_ASSUME( !empty() );
        BOOST_ASSERT_MSG( ( pos_hint == end()   ) || lt( v, *pos_hint            ), "Invalid insertion hint" );
        BOOST_ASSERT_MSG( ( pos_hint == begin() ) || gt( v, *std::prev( pos_hint ) ) || !unique, "Invalid insertion hint" );

        auto const [hint_slot, hint_slot_offset]{ pos_hint.base().pos() };
        if ( hint_slot_offset == 0 ) [[ unlikely ]] {
            // the separator must not change for an insertion that then fails
            if ( auto const & full_leaf{ leaf( hint_slot ) }; base::full( full_leaf ) )
                base::ensure_free_nodes( 1 + base::inner_nodes_opened_by( full_leaf.parent, 1 ) );
            base::update_separator( leaf( hint_slot ), v );
        }
        auto const insert_pos_next{ base::insert( leaf( hint_slot ), hint_slot_offset, static_cast<Key>( v ), {} ) };
        ++this->hdr().size_;
        // the value landed at the hinted position, which now denotes the
        // inserted value rather than the one it was taken from - except for an
        // append, where the hint was end() and the inserted value sits at the
        // offset the hint carried.
        return base::make_iter( insert_pos_next );
    }

    // any_equivalent: see find_nodes_for
    // (the lookup type is a named parameter: MSVC cannot take explicit
    // template arguments for an abbreviated function template)
    template <bool any_equivalent = false, Reg K>
    [[ using gnu: pure, sysv_abi ]]
    std::pair<leaf_node *, node_size_type> find_internal( K const key, bool const unique ) const noexcept
    {
        if ( !empty() ) [[ likely ]]
        {
            auto const location{ mutable_this().template find_nodes_for<any_equivalent>( key, unique ) };
            if ( location.leaf_offset.exact_find ) [[ likely ]] {
                return { &location.leaf, location.leaf_offset.pos };
            }
        }
        return {};
    }

private:
    // The capacity a node search is instantiated for.  It is the node's own
    // only where it changes the generated code - a node that fits under the
    // linear limit, and so scans unconditionally - and one shared unbounded
    // value otherwise.  A comparator that can never scan, and a node kind whose
    // capacity is past the limit, therefore share ONE instantiation instead of
    // getting one each for a body that does not read the number.
    template <node_size_type capacity>
    static node_size_type constexpr search_capacity
    {
        use_linear_search_for_sorted_array<Comparator, Key, capacity> ? capacity : std::numeric_limits<node_size_type>::max()
    };

#if !defined( PSI_VM_BT_FRONT_GAP )
    // a leaf with a front gap was asked for one, is searched binary and its
    // node is large enough - see bptree_base::front_gap_min_node_size
    static_assert
    (
        !leaf_node::front_gap ||
        (
            detail::comparator_leaf_front_gap<Comparator> &&
            ( base::node_byte_size() >= bptree_base::front_gap_min_node_size ) &&
            !use_linear_search_for_sorted_array<Comparator, Key, leaf_node::max_values>
        )
    );
#endif

    // lower_bound find >limited to/within a node<
    // maximum_values is search_capacity of the searched node - its own, not the
    // leaf's, wherever that matters: it bounds num_vals and it can select the
    // intra-node search. Inner and leaf nodes hold a different number of entries
    // the moment a leaf carries anything besides the key (a map), and for a set
    // the two still differ by the child slots.
    template <node_size_type maximum_values>
    [[ using gnu: pure, hot, noinline, sysv_abi, leaf ]]
    static find_pos lower_bound( Key const keys[], node_size_type const num_vals, Reg auto const key, pass_in_reg<Comparator> const comparator ) noexcept
    {
        // The binary arm is node_binary_lower_bound (base.hpp): for a comparator
        // that reads only the keys, a branchless halving that prefetches both
        // candidate next probes, unless PSI_VM_BT_PREFETCHING_BINARY_SEARCH says
        // otherwise; for any other, plain binary_lower_bound.
        // TODO still open - refinements beyond that:
        // Alexandrescu's TLC: the binary search tweaks from his conference
        // talks, e.g. https://conftalks.com/v/rethinking-binary-search-improving-on-a
        // https://orlp.net/blog/bitwise-binary-search
        // https://algorithmica.org/en/eytzinger
        // FAST: Fast Architecture Sensitive Tree Search on Modern CPUs and GPUs http://kaldewey.com/pubs/FAST__SIGMOD10.pdf
        // ...
        BOOST_ASSUME( num_vals >  0              );
        BOOST_ASSUME( num_vals <= maximum_values );
        Comparator const & __restrict comp( comparator );
        decltype( auto ) value{ prefetch( comp, key ) };
        auto const pos_iter
        {
#       if PSI_VM_BT_RUNTIME_DISPATCH
            // Dispatch on the length the node ACTUALLY has, not on the length it
            // could have.  A node is rarely full - a half-full one scans half as
            // far - and the compile-time form cannot see that, so it picks the
            // strategy for a fill the node may never reach.  The BOOST_ASSUME
            // above states num_vals <= maximum_values, which lets the compiler
            // fold this check away entirely whenever the whole node fits under
            // the threshold: the small-node case pays nothing for the choice.
            psi::vm::lower_bound( &keys[ 0 ], &keys[ num_vals ], value, make_trivially_copyable_predicate( comp ) )
#       else
            use_linear_search_for_sorted_array<Comparator, Key, maximum_values>
                ?      linear_lower_bound( &keys[ 0 ], &keys[ num_vals ], value, make_trivially_copyable_predicate( comp ) )
                : node_binary_lower_bound<Comparator, Key>( &keys[ 0 ], &keys[ num_vals ], value, make_trivially_copyable_predicate( comp ) )
#       endif
        };
        auto const pos_idx   { static_cast<node_size_type>( std::distance( &keys[ 0 ], pos_iter ) ) };
        auto const exact_find{ ( pos_idx != num_vals ) && !comp( value, keys[ pos_idx ] ) };
        return { pos_idx, exact_find };
    }
    template <node_size_type maximum_values>
    find_pos lower_bound( Key const keys[], node_size_type const num_vals, Reg auto const value ) const noexcept { return lower_bound<search_capacity<maximum_values>>( keys, num_vals, value, pass_in_reg{ comp() } ); }
    find_pos lower_bound( auto const & nd, auto const & value ) const noexcept { return lower_bound<bptree_base::node_capacity<decltype( nd )>>( nd.keys().data(), nd.num_vals, pass_in_reg{ value } ); }
    [[ using gnu: pure, hot, sysv_abi ]]
    find_pos lower_bound( auto const & nd, node_size_type const offset, Reg auto const value ) const noexcept
    {
        BOOST_ASSUME( offset < nd.num_vals );
        auto result{ lower_bound<bptree_base::node_capacity<decltype( nd )>>( &nd.key( offset ), nd.num_vals - offset, value ) };
        result.pos += offset;
        return result;
    }

    // Whether a forward search with the given policy gallops a bisected leaf
    // (see forward_search).
    template <forward_search Search>
    static constexpr bool gallops
    {
        ( Search == forward_search::gallop ) ||
        ( ( Search == forward_search::automatic ) && is_direct_comparator<Comparator, Key> )
    };

    // The in-node step of a forward search (find_from), which already stands
    // at `offset`: the value is not greater than the node's last one and may
    // lie any distance d slots past `offset`.  A node that is scanned needs
    // nothing more under any policy: its scan starts at the offset and stops
    // at the value, so it costs what the distance costs.  A bisected node is
    // either bisected from the offset on (forward_search::bisect) or galloped
    // (forward_search::gallop): the values 1, 2, 4, 8... slots past the offset
    // are compared until one is not less than the value, and only that last
    // stride is bisected.  The gallop takes at most 2 ceil( log2( d + 1 ) ) + 3
    // comparisons and reads only the first 2d + 1 slots; the bisection takes
    // about log2( num_vals - offset ) + 2 wherever the value is, so for a value
    // near the end of a full node the gallop takes up to about twice as many.
    template <forward_search Search, typename Node, Reg K>
    [[ using gnu: pure, hot, sysv_abi ]]
    find_pos lower_bound_near( Node const & nd, node_size_type const offset, K const value ) const noexcept
    {
        auto constexpr capacity{ bptree_base::node_capacity<Node const &> };
        if constexpr ( !gallops<Search> || use_linear_search_for_sorted_array<Comparator, Key, capacity> )
        {
            return lower_bound( nd, offset, value );
        }
        else
        {
            BOOST_ASSUME( offset < nd.num_vals );
            auto const keys{ &nd.key( offset ) };
            auto const size{ static_cast<std::uint32_t>( nd.num_vals - offset ) };
            std::uint32_t bound{ 1 }; // wider than a slot index: doubling past the node must not wrap
            while ( ( bound < size ) && lt( keys[ bound - 1 ], value ) )
                bound *= 2;
            // keys[ bound / 2 - 1 ] < value (when bound > 1) and the value lies
            // below keys[ bound ] (or the end of the node)
            auto const first{ bound / 2 };
            auto result{ lower_bound<capacity>( keys + first, static_cast<node_size_type>( std::min( bound, size ) - first ), value ) };
            result.pos = static_cast<node_size_type>( result.pos + offset + first );
            return result;
        }
    }

protected:
    template <forward_search Search>
    size_type replace_keys_inplace( std::span<Key const> old_keys, std::span<Key const> new_keys, bool unique ) noexcept;
    template <bool require_exact_equality, forward_search Search>
    size_type erase_sorted_impl   ( std::span<Key const> keys_to_remove                         , bool unique ) noexcept;
    template <forward_search Search>
    size_type erase_sorted        ( std::span<Key const> keys_to_remove                         , bool unique ) noexcept { return erase_sorted_impl<false, Search>( keys_to_remove, unique ); }
    // Like erase_sorted, but requires exact key equality (==) not just equivalence by comparator.
    // Useful when keys are indirect indices and comparison is by looked-up values.
    template <forward_search Search>
    size_type erase_sorted_exact  ( std::span<Key const> keys_to_remove                         , bool unique ) noexcept { return erase_sorted_impl<true , Search>( keys_to_remove, unique ); }

    // upper_bound find >limited to/within a node<
    template <node_size_type maximum_values>
    [[ using gnu: pure, hot, noinline, sysv_abi, leaf ]]
    static node_size_type upper_bound( Key const keys[], node_size_type const num_vals, Reg auto const key, pass_in_reg<Comparator> const comparator ) noexcept
    {
        BOOST_ASSUME( num_vals >  0              );
        BOOST_ASSUME( num_vals <= maximum_values );
        Comparator const & __restrict comp( comparator );
        decltype( auto ) value{ prefetch( comp, key ) };
        auto const pos_iter
        {
#       if PSI_VM_BT_RUNTIME_DISPATCH // see the lower_bound twin
            psi::vm::upper_bound( &keys[ 0 ], &keys[ num_vals ], value, make_trivially_copyable_predicate( comp ) )
#       else
            use_linear_search_for_sorted_array<Comparator, Key, maximum_values>
                ?      linear_upper_bound( &keys[ 0 ], &keys[ num_vals ], value, make_trivially_copyable_predicate( comp ) )
                : node_binary_upper_bound<Comparator, Key>( &keys[ 0 ], &keys[ num_vals ], value, make_trivially_copyable_predicate( comp ) )
#       endif
        };
        return static_cast<node_size_type>( std::distance( &keys[ 0 ], pos_iter ) );
    }
    template <node_size_type maximum_values>
    node_size_type upper_bound( Key const keys[], node_size_type const num_vals, Reg auto const value ) const noexcept { return upper_bound<search_capacity<maximum_values>>( keys, num_vals, value, pass_in_reg{ comp() } ); }
    node_size_type upper_bound( auto const & nd, auto const & value ) const noexcept { return upper_bound<bptree_base::node_capacity<decltype( nd )>>( nd.keys().data(), nd.num_vals, pass_in_reg{ value } ); }
    [[ using gnu: pure, hot, sysv_abi ]]
    node_size_type upper_bound( auto const & nd, node_size_type const offset, Reg auto const value ) const noexcept
    {
        BOOST_ASSUME( offset < nd.num_vals );
        return upper_bound<bptree_base::node_capacity<decltype( nd )>>( &nd.key( offset ), nd.num_vals - offset, value ) + offset;
    }

    // upper_bound find >from a starting point, across nodes within the level/depth of the starting node<
    std::pair<iter_pos, size_type> upper_bound_across_nodes( auto const & start_node, node_size_type const offset, Reg auto const value ) const noexcept
    {
        // 'optimized' (simplified to linear across the leaves) for the
        // assumption/prevalence of shorter equal-range spans that will mostly
        // fit within a single node (making it not worth it to go up the tree
        // like find_from, the lower_bound version, does).
        auto * p_node{ &start_node };
        // extracted the initial call to upper_bound as it is the only one that
        // has to take the offset in to account (simplifies the loop slightly)
        auto pos  { upper_bound( *p_node, offset, value ) };
        auto count{ static_cast<size_type>( pos - offset ) };
        for ( ; ; )
        {
            if ( ( pos < p_node->num_vals ) || !p_node->right )
                break;
            p_node = &right( *p_node );
            pos    = upper_bound( *p_node, value );
            count += pos;
        }
        return { { slot_of( *p_node ), pos }, count };
    }

private:
    // The byte offsets, within a node of type N, of the lines prefetch_child()
    // requests - see PSI_VM_BT_PREFETCH_LINES for which lines and why.  They are
    // constants, placed for a node whose entries begin at index 0; the first is
    // always the header line.
    template <typename N>
    static consteval auto make_prefetch_offsets() noexcept
    {
        std::uint32_t constexpr line_size { 64 };
        std::uint32_t constexpr node_lines{ sizeof( N ) / line_size };
        std::uint32_t constexpr count     { std::min<std::uint32_t>( PSI_VM_BT_PREFETCH_LINES, node_lines ) };
        std::array<std::uint32_t, count> offsets{};
        if constexpr ( ( count == node_lines ) || use_linear_search_for_sorted_array<Comparator, Key, N::max_values> )
        {
            // the whole node, or the front of it a scan starts from
            for ( std::uint32_t line{ 0 }; line < count; ++line ) { offsets[ line ] = line * line_size; }
        }
        else if constexpr ( count != 0 )
        {
            // the header line, and the band ending at a full node's first probe
            // (at or above line 1: the header line is already the first entry)
            std::uint32_t constexpr keys_offset{ sizeof( N ) - N::storage_space };
            std::uint32_t constexpr probe_line { ( keys_offset + sizeof( Key ) * ( N::max_values / 2 ) ) / line_size };
            std::uint32_t constexpr band_top   { std::max( probe_line, count - 1 ) };
            offsets[ 0 ] = 0;
            for ( std::uint32_t line{ 1 }; line < count; ++line ) { offsets[ line ] = ( band_top - ( count - 1 ) + line ) * line_size; }
        }
        return offsets;
    }
    template <typename N>
    static constexpr auto prefetch_offsets{ make_prefetch_offsets<N>() };

    // Whether the lines past the header follow the node's live start (a leaf's
    // front gap): only when they do not already cover the whole node.  Then
    // they wait on start, which is read from the header line; a node without a
    // gap (every inner node, and a leaf type without one) has a compile-time 0.
    template <typename N>
    static constexpr bool prefetch_follows_start{ N::front_gap && ( prefetch_offsets<N>.size() > 1 ) && ( prefetch_offsets<N>.size() < sizeof( N ) / 64 ) };

    // Unrolled by construction: one prefetch per line at a constant
    // displacement - as a loop over the table (which is what -Os leaves it
    // as) each prefetch would first have to load its offset.  The lines past
    // the header move by the live entries' offset (0 without a gap); with a
    // wide gap in a sparse node that can put one past the node, where it is
    // only a wasted line - the band then misses the probe anyway, and a
    // prefetch cannot fault.
    template <typename N, std::size_t... line>
    [[ gnu::always_inline ]] static void prefetch_offsets_from( std::byte const * const node_bytes, std::size_t const live_offset, std::index_sequence<line...> ) noexcept
    {
        ( prefetch_for_read( node_bytes + prefetch_offsets<N>[ line ] + ( line != 0 ? live_offset : 0 ) ), ... );
    }
    template <typename N>
    [[ gnu::always_inline ]] void prefetch_lines( node_slot const slot ) const noexcept
    {
        static_assert( std::ranges::all_of( prefetch_offsets<N>, []( std::uint32_t const offset ) { return offset < sizeof( N ); } ) );
        auto const & nd{ this->template node<N>( slot ) };
        std::size_t live_offset{ 0 };
        if constexpr ( prefetch_follows_start<N> ) { live_offset = std::size_t{ nd.live_start() } * sizeof( Key ); }
        prefetch_offsets_from<N>( reinterpret_cast<std::byte const *>( &nd ), live_offset, std::make_index_sequence<prefetch_offsets<N>.size()>{} );
    }
    // Start fetching the child a descent is about to search, from its slot
    // (PSI_VM_BT_PREFETCH_LINES).
    [[ gnu::always_inline ]] void prefetch_child( [[ maybe_unused ]] node_slot const child, [[ maybe_unused ]] bool const child_is_inner ) const noexcept
    {
        // A partial band only for a direct comparator (see PSI_VM_BT_PREFETCH_LINES).
        constexpr bool whole_nodes{ ( prefetch_offsets<inner_node>.size() == sizeof( inner_node ) / 64 ) && ( prefetch_offsets<leaf_node>.size() == sizeof( leaf_node ) / 64 ) };
        if constexpr ( !whole_nodes && !is_direct_comparator<Comparator, Key> ) {}
        // With the same lines for either kind of node (a whole 512-byte one, or
        // a front for both scans) there is nothing to choose, so no branch -
        // unless a leaf's lines follow its start, which an inner node lacks.
        else if constexpr ( ( prefetch_offsets<inner_node> == prefetch_offsets<leaf_node> ) && !prefetch_follows_start<leaf_node> ) { prefetch_lines<leaf_node>( child ); }
        else if ( child_is_inner )                                                   { prefetch_lines<inner_node>( child ); }
        else                                                                         { prefetch_lines<leaf_node >( child ); }
    }

protected:
    // Whether a lookup of type K is equivalent to at most one key of a unique
    // tree: a lookup of the tree's own Key type, any lookup through a
    // comparator that is not transparent (it compares the lookup as a Key), or
    // one through a comparator that declares that its heterogeneous lookups
    // match at most one key (strictly_unique_heterogeneous_lookup).  A search
    // for the first key equivalent to such a lookup, in a unique tree, can
    // take the right child of a separator equivalent to it: no key left of
    // that separator is equivalent too.  Any other search for the first
    // equivalent key - every one in a non-unique tree - has to look left of
    // it (see find_nodes_for and find_from_climb).
    template <typename K>
    static constexpr bool single_equivalent_lookup
    {
        !transparent_comparator ||
        std::is_same_v<reg_value_t<K>, Key> ||
        detail::strictly_unique_heterogeneous_lookup<Comparator>
    };

    // any_equivalent: the caller takes any key equivalent to the searched
    // one (find, contains) rather than the first of them (lower_bound,
    // equal_range, erase)
    template <bool any_equivalent = false, Reg K>
    [[ using gnu: pure, hot, sysv_abi, noinline ]]
    base::key_locations find_nodes_for( K const key, bool const unique ) noexcept
    {
        node_slot      separator_key_node;
        node_size_type separator_key_offset{};
        // A leaf (lone) root is implicitly handled by the loop condition:
        // if depth == 1 the loop is skipped entirely and the lone root is never
        // examined through an incorrectly typed reference.
        auto       current_node{ this->hdr().root_  };
        auto const depth       { this->hdr().depth_ };
        BOOST_ASSUME( depth >= 1 );
        // The upper bound descent below lands on the LAST leaf that can hold a
        // key equivalent to the searched one.  In a unique tree that is the
        // only such key for a lookup of the tree's own Key type, and for any
        // lookup through a comparator that is not transparent (it compares the
        // lookup as a Key), or one that declares that its heterogeneous
        // lookups match at most one key (strictly_unique_heterogeneous_lookup).
        // Any other heterogeneous lookup through a transparent
        // comparator may be equivalent to several keys (which is what the
        // heterogeneous equal_range is for), and the upper bound descent
        // still finds one of them: the leaf it lands on starts with its own
        // separator, so an equivalent key left of that leaf would make the
        // separator equivalent too.  That serves find and contains; an
        // operation that has to land on the first equivalent key takes the
        // lower bound descent instead, the one non-unique trees take for
        // their runs of copies.
        constexpr bool upper_bound_descent{ single_equivalent_lookup<decltype( key )> || any_equivalent };
        if ( unique && upper_bound_descent ) [[ likely ]]
        {
            // Descend by upper bound.  With unique separators the first key
            // greater than the searched one is exactly the child to follow (a
            // separator equal to the searched key sits just left of it and
            // sends the search to its right child anyway), so the next node's
            // address hangs off the search result alone.  The lower bound form
            // (the non-unique loop below) cannot know which child to take until
            // it has reloaded the key it stopped at and tested it for equality:
            // a dependent load and compare on the pointer chase at every level,
            // i.e. on the latency of every lookup.
            // An equal separator is still reported (erase must update it, and
            // it lets the leaf search be skipped), but it is looked for once,
            // after the descent, off that chain: it can only be the key left of
            // the LAST right turn - the deepest level whose position is not
            // zero - because every separator under such a separator's right
            // child is ordered after it, so below it the descent takes the
            // first child at every level.
            node_slot      right_turn_node;
            node_size_type right_turn_pos{};
            for ( auto level{ 0 }; level < depth - 1; ++level )
            {
                auto const & nd{ this->inner( current_node ) };
                auto const   pos { upper_bound( nd, key ) };
                // selects rather than a branch: pos is zero about once per
                // node fanout, often enough to cost mispredictions
                right_turn_node = pos ? current_node : right_turn_node;
                right_turn_pos  = pos ? pos          : right_turn_pos;
                current_node = nd.children_[ pos ];
                // the child is itself an inner node until the last inner level
                prefetch_child( current_node, level + 2 < depth );
            }
            // the separator in front of a leaf is its first key: what makes the
            // upper bound descent land on an equivalent key when there is one
            // (erase, bulk erase, underflow handling and the bulk builds keep
            // separators exact)
            BOOST_ASSERT( !right_turn_pos || eq( this->inner( right_turn_node ).key( right_turn_pos - 1 ), this->leaf( current_node ).key( 0 ) ) );
            if ( right_turn_pos && !lt( this->inner( right_turn_node ).key( right_turn_pos - 1 ), key ) ) [[ unlikely ]] // "most keys are in leaves"
            {
                separator_key_node   = right_turn_node;
                separator_key_offset = right_turn_pos - 1;
            }
        }
        else
        {
            for ( auto level{ 0 }; level < depth - 1; ++level )
            {
                auto const & nd{ this->inner( current_node ) };
                auto const [pos, exact_find]{ lower_bound( nd, key ) };
                if ( exact_find ) [[ unlikely ]] // "most keys are in leaves"
                {
                    // separator key: the first key of the right child's subtree
                    separator_key_node   = current_node;
                    separator_key_offset = pos;
                    // Keys equivalent to the searched one can also END the
                    // left child's subtree - a run of them may start anywhere
                    // in its last leaf (or span several leaves and inner
                    // nodes). The left subtree is therefore searched with
                    // plain lower bound semantics and, should all of its keys
                    // turn out to be smaller, the leaf level resolves to the
                    // right sibling (whose first key is this separator).
                }
                current_node = nd.children_[ pos ];
                // the child is itself an inner node until the last inner level
                prefetch_child( current_node, level + 2 < depth );
            }
        }
        auto & lf{ this->leaf( current_node ) };
        if ( BOOST_LIKELY( !separator_key_node ) )
            return { lf, lower_bound( lf, key ), {}, {} };
        if ( unique && upper_bound_descent ) // short circuit since we know separator keys only exist for first keys
            return { lf, find_pos{ 0, true }, separator_key_offset, separator_key_node };
        // lower bound descent: the last separator equivalent to the key is the
        // one of the leaf following the one reached (if the key is not found in
        // the latter)
        auto const leaf_pos{ lower_bound( lf, key ) };
        if ( leaf_pos.pos != lf.num_vals )
            return { lf, leaf_pos, {}, {} };
        BOOST_ASSUME( !!lf.right );
        return { this->leaf( lf.right ), find_pos{ 0, true }, separator_key_offset, separator_key_node };
    }
    auto find_nodes_for( Key const & key, bool const unique ) noexcept { return find_nodes_for<false, Key>( key, unique ); }

    using insertion_point_t = std::pair<leaf_node *, find_pos>;
    [[ using gnu: pure, hot, sysv_abi, noinline ]]
    insertion_point_t find_insertion_point( Reg auto const key, bool const unique ) const noexcept
    {
        if ( unique ) {
            auto const loc{ mutable_this().find_nodes_for( key, unique ) };
            return { &loc.leaf, loc.leaf_offset };
        } else {
            auto       p_node{ &this->template as<parent_node>( root() ) };
            auto const depth { this->hdr().depth_ };
            BOOST_ASSUME( depth >= 1 );
            for ( auto level{ 0 }; level < depth - 1; ++level )
            {
                auto const pos{ upper_bound( *p_node, key ) };
                p_node = &this->template node<parent_node>( p_node->children_[ std::min( pos, static_cast<node_size_type>( p_node->num_vals ) ) ] );
            }
            auto & lf{ base::template as<leaf_node>( *p_node ) };
            auto const leaf_pos{ upper_bound( lf, key ) };
            return { const_cast<leaf_node *>( &lf ), { leaf_pos, false } };
        }
    }

    // Search selects how find_from searches a unique tree's leaf (see
    // forward_search); a non-unique tree's insertion point is an upper bound,
    // searched the same way under every policy.
    template <forward_search Search, Reg K>
    insertion_point_t find_next_insertion_point( leaf_node const & starting_leaf, node_size_type const starting_leaf_offset, K const key, bool const unique ) const noexcept
    {
        if ( unique ) return find_from<Search>  ( starting_leaf, starting_leaf_offset, key, unique );
        else          return find_from_nonunique( starting_leaf, starting_leaf_offset, key );
    }

    // dedup_source: as for insert_presorted_impl - false for input the caller
    // knows to be distinct (or checks itself afterwards), which a unique tree
    // then does not search for equivalent keys.
    template <comparator_erasure Erasure = Komp::erasure, forward_search Search = forward_search::automatic>
    size_type insert( typename base::bulk_copied_input, bool unique, bool dedup_source = true );

    // dedup_source: when true and unique, inline-deduplicates the presorted
    // input at each copy/merge point (empty-tree bulk, append, interleaved merge).
    template <bool dedup_source, forward_search Search>
    size_type insert_presorted_impl( std::span<Key const> presorted_input, bool unique );

    // Handles possibly non-unique presorted input (deduplicates inline for unique trees).
    template <forward_search Search>
    size_type insert_presorted       ( std::span<Key const> input, bool unique ) { return insert_presorted_impl<true, Search>( input, unique ); }
    // Assumes all keys in presorted_input are distinct (faster for unique trees).
    template <forward_search Search>
    size_type insert_presorted_unique( std::span<Key const> input, bool unique )
    {
        BOOST_ASSERT( std::ranges::adjacent_find( input, [this]( auto const & a, auto const & b ) noexcept { return this->eq( a, b ); } ) == input.end() );
        return insert_presorted_impl<false, Search>( input, unique );
    }

    // Presorted input that is not a contiguous array of Key (a merge of sorted
    // sequences, a transform/filter view, a list, a single-pass generator...).
    // Contiguous ranges of Key go straight to the span path; everything else is
    // gathered into a bounded stack buffer and fed to the span path one chunk
    // at a time, so the input is never materialised as a whole.
    static constexpr size_type presorted_range_chunk_size
    {
        std::max<size_type>( ( 16 * 1024 / sizeof( Key ) ) / leaf_node::max_values, 1 ) * leaf_node::max_values
    };

    template <bool dedup_source, forward_search Search, std::ranges::input_range R>
    size_type insert_presorted_range( R && input, bool const unique )
    {
        using value_t = std::remove_cv_t<std::ranges::range_value_t<R>>;
        auto const span_path{ [this, unique]( std::span<Key const> const chunk ) {
            if constexpr ( dedup_source ) return insert_presorted       <Search>( chunk, unique );
            else                          return insert_presorted_unique<Search>( chunk, unique );
        } };

        if constexpr ( std::ranges::contiguous_range<R> && std::ranges::sized_range<R> && std::is_same_v<value_t, Key> )
        {
            return span_path( std::span<Key const>{ std::ranges::data( input ), static_cast<std::size_t>( std::ranges::size( input ) ) } );
        }
        else
        {
            auto constexpr chunk_capacity{ presorted_range_chunk_size };
            auto constexpr chunk_headroom{ chunk_capacity * 4 / 3 }; // what the span path reserves per call

            // The span path reserves (exact fit) per call: grow up front when the
            // total is known, else geometrically whenever a chunk would not fit.
            [[ maybe_unused ]] typename node_slot::value_type chunk_nodes{ 0 };
            if constexpr ( std::ranges::sized_range<R> )
                this->reserve_additional( static_cast<size_type>( std::ranges::size( input ) ) * 4 / 3 );
            else
                chunk_nodes = base::node_count_required_for_values( chunk_headroom );

            noninitialized_array<Key, chunk_capacity> chunk;
            [[ maybe_unused ]] Key  prev_chunk_back{};
            [[ maybe_unused ]] bool first_chunk{ true };
            size_type inserted{ 0 };
            auto       p_input{ std::ranges::begin( input ) };
            auto const input_end{ std::ranges::end( input ) };
            while ( p_input != input_end )
            {
                size_type count{ 0 };
                do {
                    std::construct_at( &chunk.data[ count++ ], *p_input );
                    ++p_input;
                } while ( count < chunk_capacity && p_input != input_end );

                // cross-chunk half of the precondition (the span path checks within the chunk)
                BOOST_ASSERT( first_chunk || ( dedup_source ? !this->lt( chunk.data[ 0 ], prev_chunk_back ) : this->lt( prev_chunk_back, chunk.data[ 0 ] ) ) );
                prev_chunk_back = chunk.data[ count - 1 ];
                first_chunk     = false;
                if constexpr ( !std::ranges::sized_range<R> )
                {
                    if ( this->hdr().free_node_count_ < chunk_nodes ) [[ unlikely ]]
                        this->reserve_additional( std::max( chunk_headroom, this->size() / 2 ) );
                }
                inserted += span_path( std::span<Key const>{ chunk.data, count } );
            }
            return inserted;
        }
    }

#if !( defined( _MSC_VER ) && !defined( __clang__ ) )
    // ambiguous call (C2668) w/ MSVC 19.52
    void verify( auto const & nd ) const noexcept
    {
        BOOST_ASSERT( std::ranges::is_sorted( nd.keys(), comp() ) );
        base::verify( nd );
    }
#endif
    using base::verify_min_max;

private:
    // Where find_from_climb's descent goes at a separator equivalent to the
    // key - the one choice that differs between the searches it serves:
    //  * right_child - the first equivalent key, where no key left of the
    //    separator can be equivalent too (a single_equivalent_lookup in a
    //    unique tree): the separator is that key, the first of its right
    //    subtree.
    //  * left_child - the first equivalent key, where keys left of the
    //    separator can be equivalent too (any lookup in a non-unique tree):
    //    a run of them may start anywhere in the left subtree's last leaf,
    //    or span several leaves and inner nodes, so the left subtree is
    //    searched and, should all of its keys turn out to be smaller, the
    //    answer is the first key of the leaf that follows (the separator) -
    //    the lower bound descent of find_nodes_for.
    //  * past - after every equivalent key (the insertion point of a
    //    non-unique tree): keys equivalent to the key can continue past such
    //    a separator, even across whole leaves and into another subtree, so
    //    the climb goes on past it and the descent takes the rightmost child
    //    whose separator is not greater than the key - the choice the
    //    root-to-leaf descent of find_insertion_point makes for a non-unique
    //    tree.
    enum struct equal_separator : std::uint8_t { right_child, left_child, past };

    struct climb_result
    {
        leaf_node * leaf;
        // the descent went left of a separator equivalent to the key (only
        // ever with equal_separator::left_child): the leaf that follows the
        // one reached starts with an equivalent key
        bool        equivalent_follows;
    };

    // Shared tree-climbing middle used by find_from and find_from_nonunique.
    // Precondition: key > starting_leaf.back() (>= for equal_separator::past)
    // AND starting_leaf.right != null.
    // Climbs the parent chain until a node whose key range contains key, then
    // descends back to the containing leaf. Returns that leaf for the caller to
    // apply its own lower_bound / upper_bound epilogue.
    climb_result find_from_climb( leaf_node const & starting_leaf, Reg auto const key, equal_separator const rule ) const noexcept
    {
        bool const after_equal_keys{ rule == equal_separator::past };
        // Key in tree but not in starting leaf - go up the tree:
        auto const * prnt{ &parent( starting_leaf ) };
        auto         parent_offset{ starting_leaf.parent_child_idx };
        // Children are right shifted (WRT the keys array which has one less
        // element) - those which have a key on the same/corresponding index
        // should have a strictily less-than starting key value than the parent
        // (separator key).
        BOOST_ASSUME( ( parent_offset == prnt->num_vals ) || le( starting_leaf.key( 0 ), prnt->key( parent_offset ) ) ); // == possible in non-unique trees
        auto const depth{ this->hdr().depth_ }; BOOST_ASSUME( depth >= 1 );
        auto       level{ depth - 1 };
        while ( after_equal_keys ? le( prnt->keys().back(), key ) : lt( prnt->keys().back(), key ) )
        {
            if ( level == 1 ) [[ unlikely ]]
            {
                // reached the root
                BOOST_ASSUME( !prnt->parent );
                // the case where the key does not exist at all is handled at
                // the beginning so the only case where parent_offset could
                // point to the end is on intermediate inner/parent nodes (when
                // depth is more then 2 levels)
                // (and this has to be handled explicitly because otherwise the
                // lower_bound call below would get fed empty input which
                // it does not support)
                BOOST_ASSUME( depth > 2 || ( parent_offset < prnt->num_vals ) );
                parent_offset = std::min( static_cast<node_size_type>( parent_offset ), static_cast<node_size_type>( prnt->num_vals - 1 ) );
                break;
            }
            parent_offset = prnt->parent_child_idx;
            prnt          = &parent( *prnt );
            --level;
        }
        BOOST_ASSUME( parent_offset < prnt->num_vals );
        // descend to the leaf containing the key
        bool equivalent_follows{ false };
        for ( ; level < depth; ++level )
        {
            node_size_type pos;
            if ( after_equal_keys )
            {
                pos = upper_bound( *prnt, parent_offset, key );
            }
            else
            {
                auto const [lb_pos, exact_find]{ lower_bound( *prnt, parent_offset, key ) };
                // prior to Dec 11th 2025 the assumption below always held
                // (inexplicably so) and then after the addition of the
                // insert_presorted method it started failing (when this function
                // was called from within it) - TODO investigate
                //BOOST_ASSUME( !exact_find );
                // Once left of an equivalent separator every key below is not
                // greater than the key, so each level further down either
                // takes the left child of another equivalent separator or the
                // last child: the leaf reached is followed by one starting
                // with an equivalent key.
                bool const right_of_equivalent{ exact_find && ( rule == equal_separator::right_child ) };
                equivalent_follows = equivalent_follows || ( exact_find && !right_of_equivalent );
                pos = static_cast<node_size_type>( lb_pos + right_of_equivalent );
            }
            prnt = &base::inner( prnt->children()[ pos ] );
            parent_offset = 0;
        }
        BOOST_ASSUME( parent_offset == 0 );
        return { const_cast<leaf_node *>( &this->template as<leaf_node>( *prnt ) ), equivalent_follows };
    }

    // Forward-only lower_bound search: the first key not less than key at or
    // after the starting position - the insertion point of a unique tree, and
    // the first of several equivalent keys in a non-unique one (unique selects
    // which, see equal_separator).
    // Exploits sorted-input invariant to avoid repeated root-to-leaf traversals.
    // starting_leaf_offset must be <= num_vals. When == num_vals (past-the-end,
    // e.g. after merge fills a leaf), the caller guarantees key > back() so the
    // in-leaf fast path is never taken and no OOB access occurs.
    template <forward_search Search, Reg K>
    insertion_point_t find_from( leaf_node const & starting_leaf, node_size_type const starting_leaf_offset, K const key, bool const unique ) const noexcept
    {
        BOOST_ASSUME( starting_leaf_offset <= starting_leaf.num_vals );
        if ( le( key, starting_leaf.keys().back() ) )
        {
            // Fast path: check the immediate next element before binary search.
            // In cursor-walk patterns the next key is almost always at offset.
            // When offset == num_vals the le() guard above must be false (caller
            // guarantees key > back()), so we never reach here with an OOB offset.
            BOOST_ASSUME( starting_leaf_offset < starting_leaf.num_vals );
            auto const leaf_keys{ starting_leaf.keys() };
            if ( le( key, leaf_keys[ starting_leaf_offset ] ) ) // key <= keys[offset]
                return { const_cast<leaf_node *>( &starting_leaf ), find_pos{ starting_leaf_offset, eq( key, leaf_keys[ starting_leaf_offset ] ) } };
            // Fall back to a search of the rest of the leaf, one that starts
            // next to the tested slot (see lower_bound_near)
            auto const search_from{ static_cast<node_size_type>( starting_leaf_offset + 1 ) };
            auto const pos{ lower_bound_near<Search>( starting_leaf, search_from, key ) };
            BOOST_ASSUME( pos.pos != starting_leaf.num_vals );
            BOOST_ASSUME( pos.pos >= starting_leaf_offset   );
            return { const_cast<leaf_node *>( &starting_leaf ), pos };
        }

        if ( !starting_leaf.right ) [[ unlikely ]] // we are at the end of the tree/leaf level: key not present at all
            return { const_cast<leaf_node *>( &starting_leaf ), find_pos{ starting_leaf.num_vals, false } };

        // Right-sibling fast path: should work but needs investigation — crashes
        // in bp_tree.playground test (erase returns false → access violation).
        // Hypothesis: during bulk insert/merge the tree traversal path (up parent
        // chain, back down) correctly accounts for structural changes (splits,
        // pool reallocations) that the direct right-sibling jump bypasses.
#   if 0
        {
            auto const & right_leaf{ leaf( starting_leaf.right ) };
            if ( le( key, right_leaf.keys().back() ) )
            {
                auto const pos{ lower_bound( right_leaf, 0, key ) };
                return { const_cast<leaf_node *>( &right_leaf ), pos };
            }
        }
#   endif

        auto const rule{ ( unique && single_equivalent_lookup<decltype( key )> ) ? equal_separator::right_child : equal_separator::left_child };
        auto const [p_containing_leaf, equivalent_follows]{ find_from_climb( starting_leaf, key, rule ) };
        auto const & containing_leaf{ *p_containing_leaf };
        auto const pos{ lower_bound( containing_leaf, key ) };
        BOOST_ASSUME
        (
            ( &starting_leaf != &containing_leaf  ) ||
            // the worst case: when the value falls between existing nodes we
            // will land on the starting node again - TODO insert a new node
            ( pos.pos == containing_leaf.num_vals )
        );
        // the run of equivalent keys starts with the next leaf (whose
        // separator the descent went left of)
        if ( equivalent_follows && ( pos.pos == containing_leaf.num_vals ) )
            return { const_cast<leaf_node *>( &this->leaf( containing_leaf.right ) ), find_pos{ 0, true } };
        return { const_cast<leaf_node *>( &containing_leaf ), pos };
    }

    // Forward-only insertion-point search for non-unique trees (upper_bound semantics).
    // Inserts after all equal keys; exact_find is always false.
    // starting_leaf_offset must be <= num_vals. When == num_vals (past-the-end,
    // e.g. after merge fills a leaf) key >= back(): unlike for unique trees,
    // duplicate input keys are not skipped, so key == back() is possible and
    // is resolved by the climb (the keys after back() may be in the right
    // sibling(s)).
    insertion_point_t find_from_nonunique( leaf_node const & starting_leaf, node_size_type const starting_leaf_offset, Reg auto const key ) const noexcept
    {
        BOOST_ASSUME( starting_leaf_offset <= starting_leaf.num_vals );
        if ( ( starting_leaf_offset != starting_leaf.num_vals ) && le( key, starting_leaf.keys().back() ) )
        {
            auto const leaf_keys{ starting_leaf.keys() };
            // Quick-probe: if key < keys[offset], upper_bound stops here — no search needed.
            if ( lt( key, leaf_keys[ starting_leaf_offset ] ) )
                return { const_cast<leaf_node *>( &starting_leaf ), find_pos{ starting_leaf_offset, false } };
            auto const pos{ upper_bound( starting_leaf, starting_leaf_offset, key ) };
            return { const_cast<leaf_node *>( &starting_leaf ), find_pos{ pos, false } };
        }

        if ( !starting_leaf.right ) [[ unlikely ]] // we are at the end of the tree/leaf level
            return { const_cast<leaf_node *>( &starting_leaf ), find_pos{ starting_leaf.num_vals, false } };

        auto const & containing_leaf{ *find_from_climb( starting_leaf, key, equal_separator::past ).leaf };
        auto const pos{ upper_bound( containing_leaf, key ) };
        BOOST_ASSUME
        (
            ( &starting_leaf != &containing_leaf  ) ||
            ( pos == containing_leaf.num_vals )
        );
        return { const_cast<leaf_node *>( &containing_leaf ), find_pos{ pos, false } };
    }

    // erase_sorted_exact helpers for non-unique trees (independent of the search policy)
    [[ gnu::noinline ]]
    insertion_point_t find_equal_in_run       ( insertion_point_t cursor, std::span<Key const> keys, size_t key_idx ) const noexcept;
    PSI_COLD [[ gnu::noinline ]]
    insertion_point_t find_equal_in_run_before( insertion_point_t cursor, Key const & key ) const noexcept;
    [[ gnu::noinline ]]
    insertion_point_t scan_run_for_equal      ( leaf_node * p_leaf, node_size_type offset, Key const & key, leaf_node const * stop_leaf, node_size_type stop_offset ) const noexcept;

    // bulk insert helper: merge a new, presorted leaf into an existing leaf
    auto merge
    (
        leaf_node const & source, node_size_type source_offset,
        leaf_node       & target, node_size_type target_offset,
        bool unique
    );
    auto merge
    (
        Key const src_keys[], node_size_type input_length,
        leaf_node & target  , node_size_type target_offset,
        bool unique, bool dedup_source = false
    );

    node_size_type merge_interleaved_values
    (
        Key const source0[], node_size_type source0_size,
        Key const source1[], node_size_type source1_size,
        Key       target [], bool unique, bool dedup_source = false
    ) const noexcept;

}; // class bp_tree_impl



//--------------------------------------------------------------------------
// Replace keys in-place (used for row index updates after compaction).
//
// When row indices change but the sort order (determined by the comparator
// looking up coordinate values) remains the same, this method replaces old
// row indices with new ones using efficient tree traversal.
//
// Preconditions:
// - old_keys and new_keys have the same size
// - Both spans are sorted by the tree's comparator ordering
// - Each old_keys[i] exists in the tree
// - Each pair (old_keys[i], new_keys[i]) compares equivalent (same position)
//
// Returns: number of keys replaced (i.e. old_keys.size())
//--------------------------------------------------------------------------

template <typename Key, typename Comparator>
template <forward_search Search>
bp_tree_impl<Key, Comparator>::size_type
bp_tree_impl<Key, Comparator>::replace_keys_inplace( std::span<Key const> const old_keys, std::span<Key const> const new_keys, bool const unique ) noexcept
{
    BOOST_ASSERT( old_keys.size() == new_keys.size() );
    BOOST_ASSERT( this   ->size() >= old_keys.size() || !this->all_bulk_erase_keys_must_exist );
    if ( old_keys.empty() || ( !this->all_bulk_erase_keys_must_exist && this->empty() ) )
        return 0;

    size_type replaced{ 0 };
    size_t    key_idx { 0 };

    // Find starting position for first key
    auto const location{ find_nodes_for( old_keys[ key_idx ], unique ) };
    if ( !location.leaf_offset.exact_find ) [[ unlikely ]] {
        BOOST_ASSUME( !this->all_bulk_erase_keys_must_exist );
        return 0; // First key not found
    }

    auto p_leaf{ &location.leaf };
    auto offset{ location.leaf_offset.pos };

    while ( key_idx < old_keys.size() )
    {
        // Verify and replace the key at current position
        BOOST_ASSERT( p_leaf->key( offset ) == old_keys[ key_idx ] );
        BOOST_ASSERT_MSG(
            eq( old_keys[ key_idx ], new_keys[ key_idx ] ),
            "Replacement key must compare equivalent to old key (same ordering position)"
        );
        p_leaf->key( offset ) = new_keys[ key_idx ];
        if ( offset == 0 ) [[ unlikely ]] {
            this->update_separator( *p_leaf, new_keys[ key_idx ] );
        }
        this->mark_dirty( *p_leaf );
        ++replaced;
        ++key_idx;

        if ( key_idx >= old_keys.size() )
            break;

        // Advance past the just-processed key. If we land at num_vals (past-the-end),
        // move to the right sibling so offset stays in-range for find_from's in-leaf
        // probe (replacement keys compare equivalent → key <= back() takes the fast path).
        auto next_offset{ static_cast<node_size_type>( offset + 1 ) };
        if ( next_offset == p_leaf->num_vals )
        {
            if ( !p_leaf->right ) [[ unlikely ]]
                break; // no more leaves
            p_leaf      = &this->leaf( p_leaf->right );
            next_offset = 0;
        }

        // Find next key using find_from (O(1) quick-probe + in-leaf binary search + tree climbing)
        auto const [next_leaf, next_pos]{ find_from<Search>( *p_leaf, next_offset, old_keys[ key_idx ], unique ) };
        if ( !next_pos.exact_find ) [[ unlikely ]] {
            BOOST_ASSUME( !this->all_bulk_erase_keys_must_exist );
            break; // Key not found
        }

        p_leaf = next_leaf;
        offset = next_pos.pos;
    }

    BOOST_ASSERT( replaced == old_keys.size() );
    return replaced;
}

//--------------------------------------------------------------------------
// Bulk erase with pre-sorted keys.
//
// Removes multiple keys using find_nodes_for for the first key, then
// find_from for subsequent keys to avoid repeated tree traversals.
//
// When require_exact_equality is true, keys must match by operator== (not
// just comparator equivalence). This is useful when keys are indirect indices
// and comparison is done by looking up external values. In a non-unique tree
// several different keys can then be equivalent, in any order relative to
// their order in keys_to_remove: the entry == a key can be anywhere in the
// run of entries equivalent to it, which can span several leaves.
//
// Preconditions:
// - keys_to_remove is sorted by the tree's comparator ordering
//
// Returns: number of keys actually removed
//--------------------------------------------------------------------------

template <typename Key, typename Comparator>
template <bool require_exact_equality, forward_search Search>
bp_tree_impl<Key, Comparator>::size_type
bp_tree_impl<Key, Comparator>::erase_sorted_impl( std::span<Key const> const keys_to_remove, bool const unique ) noexcept
{
    BOOST_ASSERT( this->size() >= keys_to_remove.size() || !this->all_bulk_erase_keys_must_exist );
    if ( keys_to_remove.empty() || ( !this->all_bulk_erase_keys_must_exist && this->empty() ) )
        return 0;

    BOOST_ASSERT( std::ranges::is_sorted( keys_to_remove, comp() ) );

    auto const free_nodes_before{ this->hdr().free_node_count_ };
    size_type erased_count{ 0 };
    size_t    key_idx     { 0 };

    // The cursor: where the search for keys_to_remove[ key_idx ] landed - the
    // first entry, at or after the previous position, that is not less than
    // the key - and whether that entry is equivalent to the key. The first key
    // is searched from the root.
    auto const first_location{ find_nodes_for( keys_to_remove[ 0 ], unique ) };
    auto * p_leaf    { &first_location.leaf };
    auto   offset    { first_location.leaf_offset.pos };
    bool   equivalent( first_location.leaf_offset.exact_find );

    for ( ;; )
    {
        auto found{ equivalent };
        if constexpr ( require_exact_equality )
        {
            found =
                found &&
                ( p_leaf->key( offset ) == keys_to_remove[ key_idx ] );
            // a unique tree holds at most one entry equivalent to the key
            if
            (
                ( !found  ) &&
                ( !unique )
            )
            {
                auto const exact{ find_equal_in_run( { p_leaf, find_pos{ offset, equivalent } }, keys_to_remove, key_idx ) };
                p_leaf = exact.first;
                offset = exact.second.pos;
                found  = exact.second.exact_find;
            }
        }

        if ( found )
        {
            // erase the key and, while the next one is at the position that
            // follows, it as well
            do
            {
                BOOST_ASSERT( eq( p_leaf->key( offset ), keys_to_remove[ key_idx ] ) );
                BOOST_ASSERT( !require_exact_equality || ( p_leaf->key( offset ) == keys_to_remove[ key_idx ] ) );

                // Update separator key if erasing at position 0
                if ( offset == 0 && p_leaf->num_vals > 1 ) [[ unlikely ]]
                {
                    this->update_separator( *p_leaf, p_leaf->key( 1 ) );
                }

                auto const next_pos{ this->erase( *p_leaf, offset ) };
                ++erased_count;
                if
                (
                    ( ++key_idx == keys_to_remove.size() ) ||
                    ( this->empty()                      )
                )
                {
                    this->note_bulk_free( free_nodes_before );
                    return erased_count;
                }

                p_leaf = &this->leaf( next_pos.node );
                offset = next_pos.value_offset;
                // The last entry of the tree was erased: continue from the
                // entry that is now the last. find_from requires a past-the-end
                // start to be less than the key, which a next key equivalent to
                // the last entry (in exact mode) is not.
                if ( offset == p_leaf->num_vals ) [[ unlikely ]]
                    offset = static_cast<node_size_type>( offset - 1 );
            } while
            (
                eq( p_leaf->key( offset ), keys_to_remove[ key_idx ] ) &&
                ( !require_exact_equality || ( p_leaf->key( offset ) == keys_to_remove[ key_idx ] ) )
            );
        }
        else
        {
            if ( ++key_idx == keys_to_remove.size() )
                break;
        }

        auto const [next_leaf, found_pos]{ find_from<Search>( *p_leaf, offset, keys_to_remove[ key_idx ], unique ) };
        p_leaf     = next_leaf;
        offset     = found_pos.pos;
        equivalent = found_pos.exact_find;
    }

    this->note_bulk_free( free_nodes_before );
    return erased_count;
}

// Exact erase from a non-unique tree, where the entry at the cursor is not ==
// keys[ key_idx ]: looks for the entry that is in the run of entries
// equivalent to the key. The run continues after the cursor, and only the
// search for an earlier key, equivalent to this one, can have left the cursor
// past the start of the run.
template <typename Key, typename Comparator>
bp_tree_impl<Key, Comparator>::insertion_point_t
bp_tree_impl<Key, Comparator>::find_equal_in_run( insertion_point_t const cursor, std::span<Key const> const keys, size_t const key_idx ) const noexcept
{
    auto const & key{ keys[ key_idx ] };
    auto const [p_leaf, pos]{ cursor };
    if ( pos.exact_find )
    {
        auto const after_cursor{ scan_run_for_equal( p_leaf, static_cast<node_size_type>( pos.pos + 1 ), key, nullptr, 0 ) };
        if ( after_cursor.second.exact_find )
            return after_cursor;
    }
    if
    (
        ( key_idx == 0                     ) ||
        ( !eq( keys[ key_idx - 1 ], key ) )
    )
        return { p_leaf, find_pos{ pos.pos, false } };
    return find_equal_in_run_before( cursor, key );
}

// The rare part of find_equal_in_run: searches the run from its start up to
// the cursor.
template <typename Key, typename Comparator>
bp_tree_impl<Key, Comparator>::insertion_point_t
bp_tree_impl<Key, Comparator>::find_equal_in_run_before( insertion_point_t const cursor, Key const & key ) const noexcept
{
    auto const [p_leaf, pos]{ cursor };
    insertion_point_t const not_found{ p_leaf, find_pos{ pos.pos, false } };
    auto const run_start{ mutable_this().find_nodes_for( key, false ) };
    if ( !run_start.leaf_offset.exact_find )
        return not_found;
    // without an equivalent entry at the cursor the run ends before it
    auto const stop_leaf{ pos.exact_find ? p_leaf : nullptr };
    auto const found{ scan_run_for_equal( &run_start.leaf, run_start.leaf_offset.pos, key, stop_leaf, pos.pos ) };
    if ( !found.second.exact_find )
        return not_found;
    return found;
}

// Walks the run of entries equivalent to key forward from (p_leaf, offset),
// across leaves, up to the end of the run or to (stop_leaf, stop_offset), for
// the entry == key. The exact_find of the result tells whether it was found.
template <typename Key, typename Comparator>
bp_tree_impl<Key, Comparator>::insertion_point_t
bp_tree_impl<Key, Comparator>::scan_run_for_equal
(
    leaf_node * p_leaf, node_size_type offset, Key const & key,
    leaf_node const * const stop_leaf, node_size_type const stop_offset
) const noexcept
{
    for ( ;; )
    {
        if
        (
            ( p_leaf == stop_leaf   ) &&
            ( offset == stop_offset )
        )
            return { p_leaf, find_pos{ offset, false } };
        if ( offset == p_leaf->num_vals )
        {
            if ( !p_leaf->right )
                return { p_leaf, find_pos{ offset, false } };
            p_leaf = &mutable_this().leaf( p_leaf->right );
            offset = 0;
            continue;
        }
        auto const & entry{ p_leaf->key( offset ) };
        if ( !eq( entry, key ) )
            return { p_leaf, find_pos{ offset, false } };
        if ( entry == key )
            return { p_leaf, find_pos{ offset, true } };
        ++offset;
    }
}



template <typename Key, typename Comparator>
// bulk insert helper: merge a new, presorted leaf into an existing leaf
auto /*[ inserted_size, consumed_size, &target, next_tgt_offset ]*/
bp_tree_impl<Key, Comparator>::merge
(
    leaf_node const & source, node_size_type const source_offset,
    leaf_node       & target, node_size_type const target_offset,
    bool const unique
)
{
    verify( source );
    BOOST_ASSUME( source_offset < source.num_vals );
    node_size_type const input_length( source.num_vals - source_offset );
    auto           const src_keys{ &source.key( source_offset ) };
    return merge( src_keys, input_length, target, target_offset, unique );
}

template <typename Key, typename Comparator>
auto /*[ inserted_size, consumed_size, &target, next_tgt_offset ]*/
bp_tree_impl<Key, Comparator>::merge
(
    Key const src_keys[], node_size_type const input_length,
    leaf_node & target  , node_size_type const target_offset,
    bool const unique, bool const dedup_source
)
{
    BOOST_ASSUME( input_length > 0 );
    verify( target );
    // the room and the move that opens the merge point below are both reckoned
    // from num_vals, so a front gap has to be closed first
    if constexpr ( leaf_node::front_gap ) this->recentre( target );
    node_size_type const available_space( target.max_values - target.num_vals ); // recheck: do we need a different value for roots here?
    auto * const tgt_keys{ &target.key( 0 ) }; // indexed past num_vals: it writes into the spare capacity
    BOOST_ASSERT
    (
        ( lower_bound( target, src_keys[ 0 ] ).pos == target_offset ) ||
        // in non unique contents lower_bound will return the first occurrence while target_offset should point past the last occurrence
        ( !unique && eq( tgt_keys[ target_offset - 1 ], src_keys[ 0 ] ) )
    );

    if ( !available_space ) [[ unlikely ]]
    {
        // if the first source key already exists simply 'consume' it and return
        // (in hope that a different target leaf, with available space, will be
        // selected next time)
        if (
            !unique && // skip duplicates only for unique instances
            ( target_offset != target.num_vals ) &&
            eq( target.key( target_offset ), src_keys[ 0 ] )
        ) [[ unlikely ]]
        {
            return std::make_tuple<node_size_type, node_size_type>( 0, 1, &target, target_offset );
        }
#   if 0 // a possibility for the merge overload which works with source nodes
        // support merging nodes from another tree instance:
        auto const source_slot{ base::is_my_node( source ) ? slot_of( source ) : node_slot{} };
        auto       [target_slot, nxt_tgt_offset]{ base::split_to_insert( target, target_offset, pass_rv_in_reg{ /*mrmlj*/Key{ src_keys[ 0 ] } }, {} ) };
        auto const & src{ source_slot ? leaf( source_slot ) : source };
        auto       & tgt{               leaf( target_slot )          };
        BOOST_ASSUME( nxt_tgt_offset <= tgt.num_vals );
        BOOST_ASSUME( nxt_tgt_offset >  0 );
        auto const nxt_src_offset{ static_cast<node_size_type>( source_offset + 1 ) };
        // next_tgt_offset returned by split_to_insert points to the
        // position in the target node that immediately follows the
        // position for the inserted src_keys[ 0 ] - IOW it need not be
        // the position for src.key( next_src_offset )
        if
        (
            ( nxt_tgt_offset != tgt.num_vals ) && // necessary check because find assumes non-empty input
            ( nxt_src_offset != src.num_vals ) && // possible edge case where there was actually only one key left in the source
            false                                 // not really worth it: the caller still has to call find on/for returns from all the other branches
        )
        {
            nxt_tgt_offset = lower_bound( tgt, nxt_tgt_offset, key_const_arg{ src.key( nxt_src_offset ) } ).pos;
        }
#   else
        auto [target_slot, nxt_tgt_offset]{ base::overflow_to_insert( target, target_offset, pass_rv_in_reg{ /*mrmlj*/Key{ src_keys[ 0 ] } }, {} ) };
        auto & tgt{ leaf( target_slot ) };
#   endif
        verify_min_max( tgt );
        return std::make_tuple<node_size_type, node_size_type>( 1, 1, &tgt, nxt_tgt_offset );
    }

    if ( target_offset == 0 ) [[ unlikely ]]
    {
        auto const & new_separator{ src_keys[ 0 ] };
        BOOST_ASSERT( lt( new_separator, tgt_keys[ 0 ] ) );
        base::update_separator( target, new_separator );
        // TODO rather simply insert the source leaf into the parent (if all of
        // its keys come before the first key in target)
    }

    auto copy_size{ std::min( input_length, available_space ) };
    // If there is an existing right sibling we must first check if the
    // source contains values beyond its separator key (and adjust the copy
    // size accordingly to maintain the sorted property).
    if ( target.right )
    {
        auto const & right_delimiter{ right( target ).key( 0 ) };
        // For unique trees: stop before any key >= right_delimiter (no duplicates allowed).
        // For non-unique trees: equal keys may span leaf boundaries, so stop only before
        // keys strictly greater than right_delimiter (equal keys go into the current leaf).
        node_size_type const cut_pos
        { unique
            ? lower_bound<leaf_node::max_values>( src_keys, copy_size, key_const_arg{ right_delimiter } ).pos
            : upper_bound<leaf_node::max_values>( src_keys, copy_size, key_const_arg{ right_delimiter } )
        };
        if ( cut_pos != copy_size )
        {
            BOOST_ASSUME( cut_pos > 0         );
            BOOST_ASSUME( cut_pos < copy_size );
            copy_size = cut_pos;
        }
    }

    node_size_type inserted_size;
    node_size_type next_tgt_offset;
    if ( target_offset == target.num_vals ) // a simple append
    {
        if ( dedup_source && unique )
        {
            auto const out{ std::unique_copy( src_keys, src_keys + copy_size, &tgt_keys[ target_offset ],
                [this]( auto const & a, auto const & b ) noexcept { return this->eq( a, b ); } ) };
            inserted_size = static_cast<node_size_type>( out - &tgt_keys[ target_offset ] );
        }
        else
        {
            std::copy_n( src_keys, copy_size, &tgt_keys[ target_offset ] );
            inserted_size = copy_size;
        }
        target.num_vals        += inserted_size;
        next_tgt_offset  = target.num_vals;
    }
    else
    {
        BOOST_ASSUME( target.num_vals + copy_size <= leaf_node::max_values );
        // make room for merge: move existing values (beyond the insertion/merge
        // point) to the end of the buffer
        std::move_backward( &tgt_keys[ target_offset ], &tgt_keys[ target.num_vals ], &tgt_keys[ target.num_vals + copy_size ] );
        auto const new_tgt_size{ target_offset + merge_interleaved_values
        (
            &src_keys[ 0                         ], copy_size,
            &tgt_keys[ target_offset + copy_size ], target.num_vals - target_offset,
            &tgt_keys[ target_offset             ], unique, dedup_source
        ) };
        inserted_size   = static_cast<node_size_type>( new_tgt_size - target.num_vals );
        target.num_vals        = static_cast<node_size_type>( new_tgt_size            );
        next_tgt_offset = target_offset + inserted_size;
    }
    this->mark_dirty( target );
    if ( !target.is_root() )
        verify_min_max( target );
    BOOST_ASSUME( inserted_size <= copy_size );
    return std::make_tuple( inserted_size, copy_size, &target, next_tgt_offset );
}

template <typename Key, typename Comparator>
bp_tree_impl<Key, Comparator>::node_size_type
bp_tree_impl<Key, Comparator>::merge_interleaved_values
(
    Key const source0[], node_size_type const source0_size,
    Key const source1[], node_size_type const source1_size,
    Key       target [], bool const unique, bool const dedup_source
) const noexcept
{
    node_size_type const input_size( source0_size + source1_size );
    if ( unique )
    {
        // On a tie the EXISTING key (source1) stays and the incoming one
        // (source0) is dropped - the same outcome the merge loop gives a tie it
        // meets at a leaf boundary, where it skips the incoming key, and the
        // same as std::set::insert, and as C++17 std::set::merge, which leaves an
        // element whose key the destination already holds in the source.  The
        // tree being merged into is the newer state, so it rejects its
        // equivalents from the older one.  With keys compared through what they point
        // at, two equivalent keys are different entries, so a rule that depended
        // on where in a leaf the tie happened to fall would decide which entry
        // survives by leaf layout.
        if ( dedup_source )
        {
            // Like std::set_union but also removes consecutive duplicates
            // within source0 (the presorted input may contain dupes).
            // source1 (existing tree keys) is already unique.
            auto       * out    { target };
            auto const * s0     { source0 }, * const s0_end{ &source0[ source0_size ] };
            auto const * s1     { source1 }, * const s1_end{ &source1[ source1_size ] };
            while ( s0 != s0_end && s1 != s1_end )
            {
                if ( lt( *s1, *s0 ) )
                {
                    *out++ = *s1++;
                }
                else if ( lt( *s0, *s1 ) )
                {
                    *out++ = *s0++;
                    while ( s0 != s0_end && eq( *s0, out[ -1 ] ) ) ++s0;
                }
                else // equivalent: the existing key stays (see below)
                {
                    *out++ = *s1++;
                    ++s0;
                    while ( s0 != s0_end && eq( *s0, out[ -1 ] ) ) ++s0;
                }
            }
            while ( s0 != s0_end )
            {
                *out++ = *s0++;
                while ( s0 != s0_end && eq( *s0, out[ -1 ] ) ) ++s0;
            }
            while ( s1 != s1_end )
                *out++ = *s1++;
            auto const merged_size{ static_cast<node_size_type>( out - target ) };
            BOOST_ASSUME( merged_size <= input_size );
            return merged_size;
        }
        else
        {
            // std::set_union copies equivalent elements from its FIRST range, so
            // the existing keys go first - see the note at the top of this branch.
            auto const out_pos{ std::set_union( source1, &source1[ source1_size ], source0, &source0[ source0_size ], target, comp() ) };
            auto const merged_size{ static_cast<node_size_type>( out_pos - target ) };
            BOOST_ASSUME( merged_size <= input_size );
            return merged_size;
        }
    }
    else
    {
        auto const out_pos{ std::merge( source0, &source0[ source0_size ], source1, &source1[ source1_size ], target, comp() ) };
        BOOST_ASSUME( out_pos == target + input_size );
        return input_size;
    }
}


template <typename Key, typename Comparator>
template <comparator_erasure Erasure, forward_search Search>
bp_tree_impl<Key, Comparator>::size_type
bp_tree_impl<Key, Comparator>::insert( typename base::bulk_copied_input input, bool const unique, bool const dedup_source )
{
    // https://www.sciencedirect.com/science/article/abs/pii/S0020025502002025 On batch-constructing B+-trees: algorithm and its performance
    // https://www.vldb.org/conf/2001/P461.pdf An Evaluation of Generic Bulk Loading Techniques
    // https://stackoverflow.com/questions/15996319/is-there-any-algorithm-for-bulk-loading-in-b-tree

    if ( input.size == 0 )
        return 0;

    auto const begin_leaf{ input.begin };
    auto       end_pos   { input.end   };
    auto       total_size{ input.size  };
    {
        // use specialized/optimized iterators (that can assume all nodes are
        // full)
        typename base::ra_full_node_iterator const sort_begin{ input.nodes.data(), 0          };
        typename base::ra_full_node_iterator const sort_end  { input.nodes.data(), total_size };
        this->template sort<Erasure>( sort_begin, sort_end );
        // Collapse keys equivalent to each other WITHIN the input - nothing
        // downstream does it. The empty-tree shortcut below adopts the input as
        // the tree verbatim, and the merge/bulk-append paths carry whole
        // presorted runs across rather than looking every key up; both leave a
        // unique tree holding equivalent keys and report all of them as
        // inserted. Doing it here, once, on the just-sorted input, is what
        // makes every one of those paths correct - and it is the same thing
        // insert_presorted has always done for its own (contiguous) input.
        // Unless the caller takes that on (dedup_source false): then equivalent
        // keys of the input all land in the tree.
        if
        (
            unique &&
            dedup_source
        ) {
            auto const deduped_end
            {
                std::unique( sort_begin, sort_end, [this]( auto const & lhs, auto const & rhs ) noexcept
                    { return this->eq( lhs, rhs ); } )
            };
            auto const deduped_size{ static_cast<size_type>( deduped_end - sort_begin ) };
            if ( deduped_size != total_size ) {
                end_pos    = base::shrink_bulk_copied_input( input.nodes, total_size, deduped_size );
                total_size = deduped_size;
            }
        }
        input.nodes.clear();
    }

    auto const leaf_count{ static_cast<typename node_slot::value_type>( divide_up( total_size, leaf_node::max_values ) ) };

    if ( empty() )
    {
        detail::on_failure const give_back{ [ & ]() noexcept { base::free_chain( begin_leaf ); } };
        base::ensure_free_nodes( base::inner_nodes_opened_by( {}, leaf_count - 1 ) );
        base::bulk_insert_into_empty( begin_leaf, end_pos, total_size );
        BOOST_ASSUME( this->hdr().size_ == total_size );
        return total_size;
    }

    ra_iterator p_new_keys{ *this, { begin_leaf, 0 }, 0 };
    BOOST_ASSERT( p_new_keys.absolute_offset() == 0 );
    auto [source_slot, source_slot_offset]{ p_new_keys.pos() };
    auto src_leaf{ &leaf( source_slot ) };

    auto [tgt_leaf, tgt_leaf_next_pos]{ find_insertion_point( *p_new_keys, unique ) };

    size_type inserted{ 0 };
    // Where the pool has to grow and cannot, the tree keeps what it has got.
    detail::on_failure const stop_here{ [ & ]() noexcept
    {
        this->hdr().size_ += inserted;
        base::free_chain( source_slot );
    } };
    for ( ;; )
    {
        BOOST_ASSUME( source_slot_offset < src_leaf->num_vals );
        // skip preexisting values for unique containers
        if ( tgt_leaf_next_pos.exact_find ) [[ unlikely ]]
        {
            BOOST_ASSUME( unique );
            // in case of many consecutive duplicates this devolves
            // pathologically into basically a loop of single-element insertions
            // - very slow - but at least it is documented that non-unique
            // insertions are "handled but not optimally so" - should probably
            // be relatively easy to fix given that the internal merge used
            // below supports this case (maybe needs a modification to allow for
            // "all duplicates"/no insertions case)
            ++p_new_keys;
        }
        else
        // if we have reached the end of the rightmost leaf simply perform a
        // bulk_append
        if ( ( tgt_leaf_next_pos.pos == tgt_leaf->num_vals ) && !tgt_leaf->right )
        {
            auto const so_far_consumed{ p_new_keys.absolute_offset() };
            BOOST_ASSUME( so_far_consumed < total_size );
            // nothing past this can fail
            auto const tgt_slot        { slot_of( *tgt_leaf ) };
            auto const remaining_leaves{ static_cast<typename node_slot::value_type>( leaf_count - so_far_consumed / leaf_node::max_values ) };
            base::ensure_free_nodes( base::inner_nodes_opened_by( tgt_leaf->parent, remaining_leaves ) );
            tgt_leaf = &leaf( tgt_slot    );
            src_leaf = &leaf( source_slot );
            // at this point we know that all the remaining items will in fact
            // be inserted (even for unique instances) since we are inserting
            // right of/after all the existing data/items - so precalculate the
            // inserted count - before all of the horrendous ifology below
            inserted += static_cast<size_type>( total_size - so_far_consumed );
            // before proceeding with the bulk_append we have to:
            // - prepare the current src_leaf (so that it does not have a hole
            //   at the beginning)
            shift_entries_left( *src_leaf, 0, src_leaf->num_vals, source_slot_offset );
            src_leaf->num_vals -= source_slot_offset;
            // - link/append it to existing leaves
            base::link( *tgt_leaf, *src_leaf );
            // - fill it up if it is underflowed to make it a valid node (either
            //   by merging with the left sibling (tgt_leaf) or 'borrowing' from
            //   the next src leaf, the right sibling)
            // (yes, in case src_leaf is really incomplete, the shift_left above
            // is theoretically redundant, i.e. could be merged with the shifts/
            // copies in append_and_free or bulk_append_fill_leaf_if_incomplete)
            if ( ( tgt_leaf->num_vals + src_leaf->num_vals ) <= tgt_leaf->max_values ) {
                auto const src_size{ src_leaf->num_vals };
                base::append_and_free( *tgt_leaf, *src_leaf );
                if ( !tgt_leaf->is_root() )
                    verify_min_max( *tgt_leaf );
                if ( !tgt_leaf->right ) {
                    BOOST_ASSUME( so_far_consumed + src_size == total_size );
                    break; // to the trailing size_ update & return
                }
                src_leaf = &right( *tgt_leaf );
            }
            // yes - an else if will not do here because of yet another edge
            // case: when exactly two source leaves remain _and_ the one before
            // last is merged/consumed in the if above _and_ the last remaining
            // one is incomplete
            auto const fill_result{ base::bulk_append_fill_leaf_if_incomplete( src_leaf ) };
            if ( fill_result == base::incomplete_resolution::merged_and_freed ) {
                BOOST_ASSUME( tgt_leaf == src_leaf );
                if ( !tgt_leaf->right ) [[ likely ]] {
                    break; // to the trailing size_ update & return
                } else {
                    // we should actually never reach here: since
                    // bulk_copied_input is generated to have all nodes full
                    // (except possibly the last one)
                    src_leaf = &right( *tgt_leaf );
                    BOOST_UNREACHABLE();
                }
            } else
            if (
                ( fill_result == base::incomplete_resolution::not_incomplete ) &&
                ( tgt_leaf->num_vals < tgt_leaf->min_values ) // in case tgt_leaf is the root it too could be incomplete
            ) { [[ unlikely ]]
                BOOST_ASSUME( tgt_leaf->is_root() );
                node_size_type const missing_keys( tgt_leaf->min_values - tgt_leaf->num_vals );
                BOOST_ASSUME( tgt_leaf->num_vals + src_leaf->num_vals >= leaf_node::min_values * 2 );
                if constexpr ( leaf_node::front_gap ) {
                    if ( base::tail_room( *tgt_leaf ) < missing_keys )
                        this->recentre( *tgt_leaf );
                }
                this->move_entries( *src_leaf, 0, missing_keys, *tgt_leaf, tgt_leaf->num_vals );
                shift_entries_left( *src_leaf, 0, src_leaf->num_vals, missing_keys );
                tgt_leaf->num_vals += missing_keys;
                src_leaf->num_vals -= missing_keys;
                this->mark_dirty( *tgt_leaf );
                this->mark_dirty( *src_leaf );
            }
            verify_min_max( *tgt_leaf );
            verify_min_max( *src_leaf );

            return base::bulk_append( *tgt_leaf, *src_leaf, inserted, end_pos, begin_leaf );
        }
        else // TODO in-the-middle partial bulk-inserts
        {
            auto const [inserted_count, consumed_source, tgt_next_leaf, tgt_next_offset]
            {
                merge
                (
                    *src_leaf, source_slot_offset,
                    *tgt_leaf, tgt_leaf_next_pos.pos,
                    unique
                )
            };
            tgt_leaf = tgt_next_leaf;
            if ( !tgt_leaf->is_root() ) {
                verify_min_max( *tgt_leaf );
            }
            tgt_leaf_next_pos.pos = tgt_next_offset;

            // merge might have caused a relocation (by calling split_to_insert)
            // TODO use iter_pos directly
            p_new_keys.update_pool_ptr( this->nodes_ );
            src_leaf = &leaf( source_slot );

            p_new_keys += consumed_source;
            inserted   += inserted_count;
        }

        if ( p_new_keys.pos() == end_pos ) [[ unlikely ]] {
            BOOST_ASSERT( source_slot == p_new_keys.pos().node );
            BOOST_ASSERT( !src_leaf->right );
            free( *src_leaf ); // see the comment below
            break;
        }

        if ( source_slot != p_new_keys.pos().node ) // have we moved to the next node?
        {
            // merged leaves (their contents) were effectively copied (or
            // potentially skipped, in case of unique trees) into existing
            // leaves (instead of simply linked into the tree structure) and now
            // have to be returned to the free pool
            // TODO: add leak detection to/for the entire bp_tree_impl class
            base::unlink_right( *src_leaf );
            free( *src_leaf );

            source_slot = p_new_keys.pos().node;
            src_leaf    = &leaf( source_slot );
        }
        source_slot_offset = p_new_keys.pos().value_offset;

        // seek the next position starting from the current one (relying on the
        // fact that we are using presorted data) rather than starting every
        // time from scratch (using find_insertion_point)
        std::tie( tgt_leaf, tgt_leaf_next_pos ) =
            find_next_insertion_point<Search>( *tgt_leaf, tgt_leaf_next_pos.pos, key_const_arg{ src_leaf->key( source_slot_offset ) }, unique );
    }

    BOOST_ASSUME( inserted <= total_size );
    this->hdr().size_ += inserted;
    return inserted;
} // bp_tree_impl::insert()

template <typename Key, typename Comparator>
template <bool dedup_source, forward_search Search>
bp_tree_impl<Key, Comparator>::size_type
bp_tree_impl<Key, Comparator>::insert_presorted_impl( std::span<Key const> const presorted_input, bool const unique )
{
    BOOST_ASSERT( std::ranges::is_sorted( presorted_input, comp() ) );

    if ( presorted_input.empty() )
        return 0;

    auto const total_size{ presorted_input.size() };

    // Helper lambda to create linked leaves from a contiguous span of presorted keys.
    // When dedup_source && unique, skips consecutive duplicates while copying.
    // Returns { first_leaf_slot, end_pos, actual_count_copied }.
    auto const do_dedup{ dedup_source && unique };
    auto const copy_to_nodes{ [this, do_dedup]( Key const * __restrict p_input, size_type count ) noexcept
        -> std::tuple<node_slot, iter_pos, size_type>
    {
        node_slot first_leaf_slot;
        node_slot prev_leaf_slot;
        size_type actual_copied{ 0 };
        auto const input_end{ p_input + count };

        while ( p_input != input_end )
        {
            if ( do_dedup )
            {
                // Skip leading dups against previous leaf's last key
                if ( actual_copied > 0 )
                {
                    auto const & prev_leaf{ this->leaf( prev_leaf_slot ) };
                    auto const & last_key{ prev_leaf.key( prev_leaf.num_vals - 1 ) };
                    while ( p_input != input_end && this->eq( *p_input, last_key ) )
                        ++p_input;
                    if ( p_input == input_end )
                        break;
                }
            }

            auto & new_leaf{ this->template new_node<leaf_node>() };
            auto const leaf_slot{ slot_of( new_leaf ) };
            node_size_type fill{ 0 };

            if ( do_dedup )
            {
                while ( p_input != input_end && fill < leaf_node::max_values )
                {
                    if ( fill > 0 && this->eq( *p_input, new_leaf.key( fill - 1 ) ) )
                    {
                        ++p_input;
                        continue;
                    }
                    new_leaf.key( fill++ ) = *p_input++;
                }
            }
            else
            {
                fill = static_cast<node_size_type>( std::min<size_type>(
                    static_cast<size_type>( input_end - p_input ),
                    leaf_node::max_values
                ));
                std::copy_n( p_input, fill, &new_leaf.key( 0 ) );
                p_input += fill;
            }

            new_leaf.num_vals  = fill;
            actual_copied     += fill;

            if ( !first_leaf_slot ) [[ unlikely ]] {
                first_leaf_slot = leaf_slot;
            } else {
                base::link( this->leaf( prev_leaf_slot ), new_leaf );
            }
            prev_leaf_slot = leaf_slot;
        }

        std::ignore = do_dedup; // avoid unused lambda capture warning when dedup_source is false
        return { first_leaf_slot, { prev_leaf_slot, this->leaf( prev_leaf_slot ).num_vals }, actual_copied };
    }}; // copy_to_nodes()

    this->reserve_additional( total_size * 4 / 3 ); // some headroom to account for splits and partial node fills

    if ( empty() ) [[ unlikely ]]
    {
        // Bulk insert into empty tree: create leaves directly from presorted input
        auto const [first_leaf_slot, end_pos, unique_count]{ copy_to_nodes( presorted_input.data(), total_size ) };
        base::bulk_insert_into_empty( first_leaf_slot, end_pos, unique_count );
        BOOST_ASSUME( this->hdr().size_ == unique_count );
        return unique_count;
    }

    // Insert into non-empty tree

    auto [tgt_leaf, tgt_leaf_next_pos]{ find_insertion_point( key_const_arg{ presorted_input[ 0 ] }, unique ) };

    size_type inserted{ 0 };
    size_type input_offset{ 0 };
    // Where the pool has to grow and cannot, the tree keeps what it has got.
    detail::on_failure const stop_here{ [ & ]() noexcept { this->hdr().size_ += inserted; } };
    while ( input_offset < total_size )
    {
        // Skip duplicates for unique containers
        if ( tgt_leaf_next_pos.exact_find ) [[ unlikely ]]
        {
            BOOST_ASSUME( unique );
            ++input_offset;
        }
        else // Check for bulk append opportunity: at end of rightmost leaf
        if ( ( tgt_leaf_next_pos.pos == tgt_leaf->num_vals ) && !tgt_leaf->right )
        {
            // All remaining input goes after all existing data - use bulk append
            auto remaining_count{ total_size - input_offset };

            // nothing past this can fail
            if ( auto const room{ static_cast<node_size_type>( tgt_leaf->max_values - tgt_leaf->num_vals ) }; remaining_count > room )
            {
                auto const tgt_slot  { slot_of( *tgt_leaf ) };
                auto const new_leaves{ static_cast<typename node_slot::value_type>( divide_up( remaining_count - room, leaf_node::max_values ) ) };
                base::ensure_free_nodes( new_leaves + base::inner_nodes_opened_by( tgt_leaf->parent, new_leaves ) );
                tgt_leaf = &leaf( tgt_slot );
            }

            // First, fill up the current target leaf if there's space - all of
            // it, so a front gap is closed first
            if constexpr ( leaf_node::front_gap ) this->recentre( *tgt_leaf );
            if ( auto const missing{ static_cast<node_size_type>( tgt_leaf->max_values - tgt_leaf->num_vals ) } )
            {
                if ( do_dedup )
                {
                    node_size_type fill{ 0 };
                    while ( input_offset < total_size && fill < missing )
                    {
                        bool const is_dup =
                            ( fill > 0 ) ? eq( presorted_input[ input_offset ], tgt_leaf->key( tgt_leaf->num_vals + fill - 1 ) )
                                         : ( tgt_leaf->num_vals > 0 && eq( presorted_input[ input_offset ], tgt_leaf->key( tgt_leaf->num_vals - 1 ) ) );
                        if ( !is_dup )
                            tgt_leaf->key( tgt_leaf->num_vals + fill++ ) = presorted_input[ input_offset ];
                        ++input_offset;
                    }
                    tgt_leaf->num_vals += fill;
                    this->mark_dirty( *tgt_leaf );
                    inserted        += fill;
                    remaining_count  = total_size - input_offset;
                }
                else
                {
                    auto const fill_size{ static_cast<node_size_type>( std::min<size_type>( remaining_count, missing ) ) };
                    std::copy_n( &presorted_input[ input_offset ], fill_size, &tgt_leaf->key( tgt_leaf->num_vals ) );
                    tgt_leaf->num_vals += fill_size;
                    this->mark_dirty( *tgt_leaf );
                    input_offset       += fill_size;
                    inserted           += fill_size;
                    remaining_count    -= fill_size;
                }

                if ( input_offset == total_size )
                    break; // to the trailing size_ update & return
            }

            // Skip any trailing dups of tgt_leaf's last key before creating
            // new leaves — copy_to_nodes has no context about tgt_leaf.
            if ( do_dedup )
            {
                auto const & last_key{ tgt_leaf->key( tgt_leaf->num_vals - 1 ) };
                while ( input_offset < total_size && eq( presorted_input[ input_offset ], last_key ) )
                    ++input_offset;
                remaining_count = total_size - input_offset;
                if ( !remaining_count )
                    break;
            }

            // Create new linked leaves for remaining data
            auto const tgt_leaf_slot{ slot_of( *tgt_leaf ) };
            auto [first_new_leaf, end_pos, new_count]{ copy_to_nodes( &presorted_input[ input_offset ], remaining_count ) };
            tgt_leaf = &leaf( tgt_leaf_slot );

            // Link to existing tree
            auto & leftmost_new_leaf{ leaf( first_new_leaf ) };
            base::link( *tgt_leaf, leftmost_new_leaf );

            return base::bulk_append( *tgt_leaf, leftmost_new_leaf, inserted + new_count, end_pos, first_new_leaf );
        }
        else // Regular in-the-middle insertion (TODO partial bulk-inserts)
        {
            auto const remaining_count{ total_size - input_offset };
            auto const [inserted_count, consumed_source, tgt_next_leaf, tgt_next_offset]
            {
                merge
                (
                    &presorted_input[ input_offset ], static_cast<node_size_type>( std::min<size_type>( remaining_count, tgt_leaf->max_values ) ),
                    *tgt_leaf, tgt_leaf_next_pos.pos,
                    unique, do_dedup
                )
            };
            tgt_leaf = tgt_next_leaf;
            if ( !tgt_leaf->is_root() ) {
                verify_min_max( *tgt_leaf );
            }
            tgt_leaf_next_pos.pos = tgt_next_offset;

            input_offset += consumed_source;
            inserted     += inserted_count;
        }

        if ( input_offset == total_size )
            break;

        // For non-unique input into a unique tree: skip consecutive dups
        // before calling find_next_insertion_point. This avoids violating
        // find_from's precondition (when offset==num_vals it requires
        // key > back(), but a dup of the last inserted key is == back()).
        if constexpr ( dedup_source )
        {
            if ( unique )
            {
                while ( input_offset < total_size && input_offset > 0 && eq( presorted_input[ input_offset ], presorted_input[ input_offset - 1 ] ) )
                    ++input_offset;
                if ( input_offset == total_size )
                    break;
            }
        }

        // Find next insertion point, leveraging sorted input
        std::tie( tgt_leaf, tgt_leaf_next_pos ) =
            find_next_insertion_point<Search>( *tgt_leaf, tgt_leaf_next_pos.pos, key_const_arg{ presorted_input[ input_offset ] }, unique );
    }

    BOOST_ASSUME( inserted <= total_size );
    this->hdr().size_ += inserted;
    return inserted;
} // bp_tree_impl::insert_presorted_impl()

template <typename Key, typename Comparator>
template <forward_search Search>
bp_tree_impl<Key, Comparator>::size_type
bp_tree_impl<Key, Comparator>::merge( bp_tree_impl const & other, bool const unique )
{
    // Shares the same high-level structure as insert_presorted (empty-tree fast
    // path → find insertion point → merge/bulk_append loop → find_next), but the
    // input source differences (span vs cross-tree leaf chain with separate node
    // pool) are woven into every phase, making extraction of a common template
    // impractical without an input-source abstraction that would add complexity
    // without clear benefit.
    // Key differences from insert_presorted:
    //  - no need to copy and sort the input
    //  - bulk_append must first copy source nodes (not extractable from other tree)
    //  - node slot resolution goes through other's pool, not this->
    //  - no need to call update_pool_ptr since the source tree is not modified

    // (this is a refurbished move-merge implementation that only had its
    // explicitly other-destructive calls removed - good enough while only
    // trivial types are supported - TODO calls like move_entries will need to be
    // changed also to support non trivial types)

    if ( other.empty() )
        return 0;

    auto const total_size{ other.size() };

    if ( this->empty() ) [[ unlikely ]]
    {
        // Mirror the rvalue-merge's swap-when-empty optimization but for const
        // sources: copy other's leaf chain into freshly allocated nodes and
        // build the tree structure via bulk_insert_into_empty (same pattern as
        // insert_presorted's empty-tree fast path).
        bptree_base::reserve( other.used_number_of_nodes() );

        node_slot first_leaf_slot;
        node_slot prev_leaf_slot;

        for ( auto src_slot{ other.first_leaf() }; src_slot; )
        {
            auto const & src{ other.leaf( src_slot ) };
            auto & new_leaf{ this->template new_node<leaf_node>() };
            auto const leaf_slot{ slot_of( new_leaf ) };

            std::ranges::copy( src.keys(), &new_leaf.key( 0 ) );
            new_leaf.num_vals = src.num_vals;

            if ( !first_leaf_slot ) [[ unlikely ]] {
                first_leaf_slot = leaf_slot;
            } else {
                base::link( leaf( prev_leaf_slot ), new_leaf );
            }
            prev_leaf_slot = leaf_slot;
            src_slot = src.right;
        }

        base::bulk_insert_into_empty( first_leaf_slot, { prev_leaf_slot, leaf( prev_leaf_slot ).num_vals }, total_size );
        return total_size;
    }

    // We do not know the state (i.e. the fill factor) of the nodes from 'other'
    // and since we, for simplicity, copy them as-is in the tail-bulk phase we
    // cannot rely on the optimistic occupancy logic in reserve_additional to
    // produce the correct number (which would guarantee no further allocation
    // happens beyond this point).
    // ...this is still enough only in optimistic cases where all or most of the
    // merge happens at the (bulk) end - otherwise lots of splitting can occur
    // of intermediate leaves (with, then, lower load percentages)...
    //this->reserve_additional( total_size );
    auto const free_nodes_before{ this->hdr().free_node_count_ };
    bptree_base::reserve( this->used_number_of_nodes() + other.used_number_of_nodes() * 3 / 2 );

    auto const p_new_nodes_begin{ other.ra_begin() };
    auto const p_new_nodes_end  { other.ra_end  () };

    auto p_new_keys{ p_new_nodes_begin };
    auto [source_start_slot, source_slot_offset]{ p_new_keys.base().pos() };
    auto src_leaf{ &other.leaf( source_start_slot ) };

    auto [tgt_leaf, tgt_leaf_next_pos]{ find_insertion_point( *p_new_keys, unique ) };

    // Once p_new_keys has moved on: re-derive the source position from it and
    // find where its key goes in the target, searching forward from tgt_start.
    // Returns false when the source is exhausted.  Skipping a key the target
    // already has and finishing a merge round both move on through here, so
    // they cannot disagree about what moving on has to update.
    auto const seek_next_source_key{ [ & ]( node_size_type const tgt_start )
    {
        if ( p_new_keys == p_new_nodes_end ) [[ unlikely ]]
            return false;
        auto const new_pos{ p_new_keys.base().pos() };
        src_leaf           = &other.leaf( new_pos.node );
        source_slot_offset = new_pos.value_offset;
        BOOST_ASSUME( src_leaf->num_vals );
        std::tie( tgt_leaf, tgt_leaf_next_pos ) =
            find_next_insertion_point<Search>( *tgt_leaf, tgt_start, key_const_arg{ src_leaf->key( source_slot_offset ) }, unique );
        return true;
    } };

    size_type inserted{ 0 };
    // Where the pool has to grow and cannot, the tree keeps what it has got.
    detail::on_failure const stop_here{ [ & ]() noexcept
    {
        this->hdr().size_ += inserted;
        this->note_bulk_free( free_nodes_before );
    } };
    for ( ;; )
    {
        if ( tgt_leaf_next_pos.exact_find ) [[ unlikely ]]
        {
            BOOST_ASSUME( unique );
            // Skip just this key.  Re-testing the position found for it would
            // report it present again, and every remaining key with it.
            ++p_new_keys;
            if ( !seek_next_source_key( tgt_leaf_next_pos.pos ) ) [[ unlikely ]]
                break;
            continue;
        }

        BOOST_ASSUME( source_slot_offset < src_leaf->num_vals );
        // simple bulk_append at the end of the rightmost leaf
        if ( ( tgt_leaf_next_pos.pos == tgt_leaf->num_vals ) && !tgt_leaf->right )
        {
            // nothing past this can fail: as many nodes as the source has are
            // enough for the copies of its leaves and the levels above them,
            // but for one node a level
            auto const target_slot{ slot_of( *tgt_leaf ) };
            base::ensure_free_nodes( other.used_number_of_nodes() + std::max( this->hdr().depth_, other.hdr().depth_ ) + 1U );
            tgt_leaf = &leaf( target_slot );
            // first fill up tgt_leaf (and handle when that's all that's left of
            // the input) - all of it, so a front gap is closed first
            if constexpr ( leaf_node::front_gap ) this->recentre( *tgt_leaf );
            if ( auto const remaining_tgt_node_space{ node_size_type( tgt_leaf->max_values - tgt_leaf->num_vals ) } )
            {
                node_size_type const remaining_src_node_data( src_leaf->num_vals - source_slot_offset );
                node_size_type const copy_size{ std::min( remaining_tgt_node_space, remaining_src_node_data ) };
                BOOST_ASSUME( copy_size );
                this->move_entries( *src_leaf, source_slot_offset, source_slot_offset + copy_size, *tgt_leaf, tgt_leaf->num_vals );
                tgt_leaf->num_vals += copy_size;
                this->mark_dirty( *tgt_leaf );
                if ( copy_size == remaining_src_node_data )
                {
                    if ( !src_leaf->right )
                    {
                        // this breaks out fully/out of the main loop, skipping
                        // the bulk_append call below (as there is nothing more
                        // to append) and the update of 'inserted' right after
                        // it so we have to update it here
                        inserted += copy_size;
                        break;
                    }
                    src_leaf = &other.right( *src_leaf );
                    source_slot_offset = 0;
                }
                else
                {
                    source_slot_offset += copy_size;
                }
            }

            // pre-copy the (remainder of the) source into fresh nodes in
            // order to simply call bulk_append
            node_slot src_copy_begin;
            node_slot prev_src_copy_node;
            for ( ;; )
            {
                BOOST_ASSUME( src_leaf->num_vals );
                //...mrmlj...see the note for reserve
                //BOOST_ASSUME( this->hdr().free_node_count_ ); // verify that we have preallocated/reserved enough nodes so that we can assume tgt_leaf references to be stable (src_leaf comes from 'other')
                auto const tgt_slot{ slot_of( *tgt_leaf ) };
                auto & src_leaf_copy{ this->template new_node<leaf_node>() };
                tgt_leaf = &leaf( tgt_slot );
                if ( !src_copy_begin ) [[ unlikely ]]
                {
                    src_copy_begin = slot_of( src_leaf_copy );
                    this->move_entries( *src_leaf, source_slot_offset, src_leaf->num_vals, src_leaf_copy, 0 );
                    src_leaf_copy.num_vals = src_leaf->num_vals - source_slot_offset;
#               if 0 // actually there should be no need for this src update (see the note at the end of the function for a TODO on proper src/other cleanup)
                    src_leaf->num_vals     = source_slot_offset;
#               endif
                    this->link( *tgt_leaf, src_leaf_copy );
                    prev_src_copy_node = tgt_slot; //...mrmlj...so that it can be used to fetch last_src_copy_node below
                    // TODO examine if we need the logic involving
                    // append_and_free here as well (as in insert())
                    this->bulk_append_fill_leaf_if_incomplete( src_leaf_copy );
                }
                else
                {
                    this->move_entries( *src_leaf, 0, src_leaf->num_vals, src_leaf_copy, 0 );
                    src_leaf_copy.num_vals = src_leaf->num_vals;
#               if 0 // see above
                    src_leaf->num_vals     = 0;
#               endif
                    this->link( this->leaf( prev_src_copy_node ), src_leaf_copy );
                }
                BOOST_ASSUME( !src_leaf_copy.parent );
                BOOST_ASSUME( !src_leaf_copy.parent_child_idx );
                    
                if ( !src_leaf->right )
                    break;
                src_leaf           = &other.right( *src_leaf );
                prev_src_copy_node = slot_of( src_leaf_copy );
            }

            auto const so_far_consumed{ static_cast<size_type>( p_new_keys - p_new_nodes_begin ) };
            BOOST_ASSUME( so_far_consumed < total_size );
            inserted += static_cast<size_type>( total_size - so_far_consumed );
            auto const last_src_copy_node{ this->leaf( prev_src_copy_node ).right };
            iter_pos const end_pos{ last_src_copy_node, src_leaf->num_vals };
            auto const appended{ base::bulk_append( *tgt_leaf, this->leaf( src_copy_begin ), inserted, end_pos, src_copy_begin ) };
            this->note_bulk_free( free_nodes_before );
            return appended;
        }
        // TODO in-the-middle partial bulk-inserts

        auto const [inserted_count, consumed_source, tgt_next_leaf, tgt_next_offset]
        {
            merge
            (
                *src_leaf, source_slot_offset,
                *tgt_leaf, tgt_leaf_next_pos.pos,
                unique
            )
        };
        tgt_leaf = tgt_next_leaf;
        if ( !tgt_leaf->is_root() )
            verify_min_max( *tgt_leaf );

        p_new_keys += consumed_source;
        inserted   += inserted_count;

        if ( !seek_next_source_key( tgt_next_offset ) ) [[ unlikely ]]
            break;
    }

    BOOST_ASSUME( inserted <= total_size );
    this->hdr().size_ += inserted;

    // what the reservation above overestimated is left free
    this->note_bulk_free( free_nodes_before );
    return inserted;
} // bp_tree_impl::merge()

template <typename Key, typename Comparator>
template <forward_search Search>
bp_tree_impl<Key, Comparator>::size_type
bp_tree_impl<Key, Comparator>::merge( bp_tree_impl && other, bool const unique )
{
    if ( this->empty() ) {
        swap( other );
        return size();
    }

    // does not actually move-out values - makes no difference currently (with
    // only trivial types support) - TODO
    auto const inserted{ merge<Search>( std::as_const( other ), unique ) };
    // TODO significant modifications will be required here when adding support
    // for non trivial types: avoid redundant destruction of moved out values -
    // make sure all are moved out or in-situ reset/destroyed (in case of
    // duplicates and unique trees) so that merely the storage of other can be
    // freed here.
    static_assert( std::is_trivially_destructible_v<Key> );
    other.reset();
    return inserted;
}


PSI_WARNING_DISABLE_POP()

//------------------------------------------------------------------------------
} // namespace psi::vm
//------------------------------------------------------------------------------
