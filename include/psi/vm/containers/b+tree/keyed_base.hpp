#pragma once
////////////////////////////////////////////////////////////////////////////////
///
/// Everything that knows the key type but not how keys are ordered: the leaf
/// and inner node layouts, moving entries between nodes, splitting, merging,
/// underflow, the bulk-fill paths, and the key-typed iterators.
///
////////////////////////////////////////////////////////////////////////////////

#include "base.hpp"

#include <psi/vm/align.hpp>
#include <psi/vm/containers/heap_vector.hpp>
#include <psi/vm/containers/noninitialized_array.hpp>

#include <psi/build/disable_warnings.hpp>
#include <psi/build/no_unique_address.hpp>

#include <boost/assert.hpp>
#include <boost/config_ex.hpp>
#include <boost/stl_interfaces/iterator_interface.hpp>

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <iterator>
#include <optional>
#include <ranges>
#include <span>
#include <std_fix/const_iterator.hpp>
#include <type_traits>
#include <utility>

//------------------------------------------------------------------------------
namespace psi::vm
{
//------------------------------------------------------------------------------

PSI_WARNING_DISABLE_PUSH()
PSI_WARNING_MSVC_DISABLE( 4127 ) // conditional expression is constant
PSI_WARNING_MSVC_DISABLE( 5030 ) // unrecognized attribute



////////////////////////////////////////////////////////////////////////////////
// \class bptree_base_wkey
////////////////////////////////////////////////////////////////////////////////

template <typename Key, bool leaf_gap>
class bptree_base_wkey : public bptree_base
{
private:
    template <typename Impl, typename Tag>
    using iter_impl = boost::stl_interfaces::iterator_interface
    <
#   if !BOOST_STL_INTERFACES_USE_DEDUCED_THIS
        Impl,
#   endif
        Tag,
        Key
    >;

public:
    using key_type   = Key;
    using value_type = key_type; // TODO map support

    // support for non trivial types (for which move and pass-by-ref matters) is WiP, nowhere near complete
    static_assert( std::is_trivially_copyable_v<Key> );

    bptree_base_wkey(                                 ) noexcept = default;
    bptree_base_wkey( bptree_base_wkey const & source ) : bptree_base{ source } {}
    bptree_base_wkey( bptree_base_wkey &&             ) noexcept = default;
    bptree_base_wkey & operator=( bptree_base_wkey && ) noexcept = default;

    using key_rv_arg    = std::conditional_t<can_be_passed_in_reg<Key>, Key const, pass_rv_in_reg<Key>>;
    using key_const_arg = std::conditional_t<can_be_passed_in_reg<Key>, Key const, pass_in_reg   <Key>>;

    class [[ clang::trivial_abi, gsl::Pointer ]] fwd_iterator;
    class [[ clang::trivial_abi, gsl::Pointer ]]  ra_iterator;
    class [[ clang::trivial_abi, gsl::Pointer ]] leaf_iterator;

    using       iterator = fwd_iterator;
    using const_iterator = std::basic_const_iterator<iterator>;

public:
    static constexpr size_type max_size() noexcept
    {
        auto const max_number_of_nodes     { std::numeric_limits<typename node_slot::value_type>::max() };
        auto const max_number_of_leaf_nodes{ /*TODO*/ max_number_of_nodes };
        auto const values_per_node         { leaf_node::max_values };
        auto const max_sz                  { max_number_of_leaf_nodes * values_per_node };
        static_assert( max_sz <= std::numeric_limits<size_type>::max() );
        return max_sz;
    }

    storage_result map_memory    ( size_type initial_capacity = 0, huge_pages const huge = huge_pages::no ) noexcept { return bptree_base::map_memory    ( node_count_required_for_values( initial_capacity ), {}, huge ); }
    storage_result map_cow_memory( size_type initial_capacity = 0, huge_pages const huge = huge_pages::no ) noexcept { return bptree_base::map_cow_memory( node_count_required_for_values( initial_capacity ), {}, huge ); }
    size_type capacity() const noexcept
    {
        auto const n{ nodes_.capacity() };
        if ( !n ) [[ unlikely ]]
            return 0;

        // Iteratively compute how many of n node slots can be leaves:
        // start by assuming all are leaves, compute the inner node overhead
        // for that many leaves (maximally branching), subtract, converge.
        auto leaf_count{ n };
        for ( ;; )
        {
            node_slot::value_type inner_count{ 0 };
            auto level{ leaf_count };
            while ( level > 1 )
            {
                level = divide_up( level, inner_node::max_children );
                inner_count += level;
            }
            auto const new_leaf_count{ n - inner_count };
            if ( new_leaf_count == leaf_count )
                break;
            leaf_count = new_leaf_count;
        }
        return leaf_count * leaf_node::max_values;
    }

    void reserve_additional( size_type const additional_values ) { bptree_base::reserve_additional( node_count_required_for_values( additional_values ) ); }
    void reserve           ( size_type const new_capacity      ) { bptree_base::reserve           ( node_count_required_for_values( new_capacity      ) ); }

    const_iterator erase( const_iterator iter ) noexcept;
    const_iterator erase( const_iterator first, const_iterator last ) noexcept;
    // Erases every element in one step: each node is handed to the free list
    // (and marked dirty) as the range erase would, without moving a key, so a
    // copy-on-write clone's commit_to() carries the empty tree to its target.
    // Unlike clear() it keeps the storage attached. Invalidates every iterator.
    void erase_all() noexcept;
private:
    void free_subtree( node_slot slot, depth_t levels_below ) noexcept;
public:

    // optimized version of std::copy( bpt.begin(), bpt.end(), vec.begin() )
    template <typename Proj = std::identity>
    auto flatten(                                           std::output_iterator<std::invoke_result_t<Proj &, Key const &>> auto output, size_type available_space, Proj proj = {} ) const noexcept( std::is_nothrow_invocable_v<Proj &, Key const &> );
    template <typename Proj = std::identity>
    auto flatten( const_iterator begin, const_iterator end, std::output_iterator<std::invoke_result_t<Proj &, Key const &>> auto output, size_type available_space, Proj proj = {} ) const noexcept( std::is_nothrow_invocable_v<Proj &, Key const &> );

    // Leaf-node iteration: walk the doubly-linked list of leaves directly,
    // dereferencing to std::span<Key const> of each leaf's keys.  Lets callers
    // express a two-level loop ('for each leaf { for each key }') that avoids
    // the per-step bookkeeping of fwd_iterator.
    [[ gnu::pure ]] leaf_iterator node_begin() const noexcept;
    [[ gnu::pure ]] leaf_iterator node_end  () const noexcept;
    // Range facade: `for ( auto span : tree.leaves() ) { for ( auto k : span ) ... }`.
    [[ gnu::pure ]] auto leaves() const noexcept { return std::ranges::subrange{ node_begin(), node_end() }; }

    // solely a debugging helper (include b+tree_print.hpp)
    void print() const;

    // Merge under-filled neighbours into fewer nodes, then hand the freed
    // nodes' pages back to the OS (release_free_nodes()).  Returns how many
    // nodes it freed.
    //
    // Erasure merges two siblings only once both are at half capacity, so a
    // tree that has been modified settles well above that - and stays there
    // however much of it is empty.  compact() takes XMerge from LeanStore
    // (Alhomssi & Leis, CIDR 2021; see doc/b+tree_occupancy_and_variants.md):
    // X neighbouring siblings are merged into X - 1 as soon as their summed
    // free space is a whole node, which frees a node out of a group at fill f
    // once X >= 1 / ( 1 - f ).
    // With fixed size entries the test is the entry counts alone, so a group
    // that does not qualify costs a read of its headers.  Groups are up to
    // compact_group_size siblings under one parent, their entries spread
    // evenly over the nodes that remain, bottom-up from the leaves, and a
    // parent is never left below its minimum (unlike LeanStore, whose nodes
    // have none): it may only lose children it can spare, so a parent at its
    // minimum blocks the merges below it until the level above has been
    // merged too.  So the levels are swept again, until a sweep frees nothing.
    //
    // A group that does not merge is not written, which keeps what a COW
    // clone's commit_to() has to copy to what moved.  Invalidates every
    // iterator; the merging itself allocates nothing.
    std::uint32_t compact();
    static constexpr std::uint8_t compact_group_size{ 8 }; // X up to 8: covers a fill of up to 87.5%

protected: // node types
    struct alignas( node_size ) parent_node : node_header
    {
        static auto constexpr storage_space{ node_size - align_up( sizeof( node_header ), alignof( Key ) ) };

        // https://stackoverflow.com/questions/59362113/b-tree-minimum-internal-children-count-explanation
        // storage_space       = ( order - 1 ) * sizeof( key ) + order * sizeof( child_ptr )
        // storage_space       = order * szK - szK + order * szC
        // storage_space + szK = order * ( szK + szC )
        // order               = ( storage_space + szK ) / ( szK + szC )
        static constexpr node_size_type order // "m"
        {
            ( storage_space + sizeof( Key ) )
                /
            ( sizeof( Key ) + sizeof( node_slot ) )
        };

        using value_type = Key;

        static node_size_type constexpr max_children{ order }; // 'cardinality'
        static node_size_type constexpr max_values  { max_children - 1 };

        Key       keys_    [ max_values   ]; // storage: the live entries are keys()
        node_slot children_[ max_children ]; // storage: the live children are children()
    }; // struct parent_node

    struct inner_node : parent_node
    {
        static node_size_type constexpr min_children{ ihalf_ceil<parent_node::max_children> };
        static node_size_type constexpr min_values  { min_children - 1 };

        // Allowing for min two children would theoretically be possible but it
        // would complicate underflow handling (as it would lead to a bogus
        // intermediate state where the two children would get merged) and isn't
        // worth supporting (bordering on a plain BST).
        static_assert( min_children >= 3 );
        // see the leaf_node twin: the 2-into-1 merge has to fit
        static_assert( 2 * min_children <= parent_node::max_children + 1 );
    }; // struct inner_node

    struct root_node : parent_node
    {
        static node_size_type constexpr min_children{ 2 };
        static node_size_type constexpr min_values  { min_children - 1 };
    }; // struct root_node

    // A leaf carries a front gap, and stores its start, iff the tree's
    // leaf_front_gap<Key, Comparator> says so (see bptree_base).
    struct alignas( node_size ) leaf_node : node_header
    {
        // TODO support for maps (i.e. keys+values)
        using value_type = Key;

        static bool constexpr front_gap{ leaf_gap };
        // whether its start takes a byte of its own, behind the header - only
        // when the header has no spare byte to hold it
        static bool constexpr own_start_byte{ front_gap && !node_header::has_spare_byte };

        static node_size_type constexpr storage_space{ static_cast<node_size_type>( node_size - leaf_keys_offset( alignof( Key ), front_gap ) ) };
        static node_size_type constexpr max_values   { storage_space / sizeof( Key ) };
        static node_size_type constexpr min_values   { ihalf_ceil<max_values> };

        // The tree's central inequality, and the reason a minimum fill of half
        // the capacity is not an arbitrary choice: it is exactly what makes
        // "either a sibling can lend a value, or the two of them merge into
        // one node" true, which is what the entire underflow half of the tree
        // (handle_underflow, merge_right_into_left, append_and_free and the
        // bulk-fill partitions written as `min_values * 2`) rests on.  Raising
        // the minimum past it does not merely make those sites suboptimal - it
        // makes the 2-into-1 merge overflow the node, silently, before it
        // asserts.  A higher fill target therefore has to bring its own merge
        // shape (3-into-2) and re-state this bound; it can never be a constant
        // bump.
        static_assert( 2 * min_values <= max_values + 1 );

#   if PSI_VM_BT_FRONT_GAP_COMPILED
        // Where the live entries begin (node_header::live_start) - the devector
        // front gap.  It lets entries be taken from or given to the FRONT of a
        // leaf without moving the rest: relieve_into_sibling and
        // handle_underflow's borrow branches each hand over a few entries, and
        // without a gap each pays a whole-node move to do it - largest exactly
        // when the number of entries handed over is smallest.
        //
        // A byte with a gap: the header's spare byte when it has one, which
        // costs no room, and otherwise one of the leaf's own right behind the
        // header.  Without a gap nothing - the keys then begin right behind
        // the header, and start() does not exist, so a read that escaped the
        // compile-time choice of every gap helper does not compile.  Capped
        // at 8 bits - a gap of 255 entries.  A wider gap would only serve a
        // handover of more than 255 entries, where the whole-node move it
        // avoids is at most about twice the handover anyway; at 512-byte
        // nodes it cannot bind at all.  Without the gap in the build
        // (PSI_VM_BT_FRONT_GAP=0) none of this exists.
        struct no_own_start {}; // nothing, where the leaf has no gap or the spare byte holds start
        PSI_NO_UNIQUE_ADDRESS std::conditional_t<own_start_byte, std::uint8_t, no_own_start> own_start{};

        // auto: where one of the two bytes does not exist, its branch names
        // an empty member. A deduced return type leaves that discarded branch
        // unchecked; with a declared std::uint8_t, GCC checks the conversion
        // in the template definition already and rejects it.
        [[ gnu::pure ]] constexpr auto start() const noexcept requires front_gap
        {
            // the member itself rather than through start_byte(): read through
            // a deducing-this reference, clang allocates the handover paths'
            // registers differently from a plain member read
            if constexpr ( own_start_byte ) return own_start;
            else                            return spare_byte;
        }
        // the byte itself, for bptree_base::set_start - its one writer - and
        // where free() clears it
        constexpr auto & start_byte( this auto & self ) noexcept requires front_gap
        {
            PSI_WARNING_DISABLE_PUSH()
            PSI_WARNING_GCC_OR_CLANG_DISABLE( -Winvalid-offsetof )
            if constexpr ( own_start_byte ) { static_assert( offsetof( leaf_node, own_start  ) == front_gap_start_offset ); return ( self.own_start  ); }
            else                            { static_assert( offsetof( leaf_node, spare_byte ) == front_gap_start_offset ); return ( self.spare_byte ); }
            PSI_WARNING_DISABLE_POP()
        }
#   endif // PSI_VM_BT_FRONT_GAP_COMPILED

        Key keys_[ max_values ]; // storage: the live entries are keys()
    }; // struct leaf_node

    static_assert( sizeof( inner_node ) == node_size );
    static_assert( sizeof(  leaf_node ) == node_size );
    PSI_WARNING_DISABLE_PUSH()
    PSI_WARNING_GCC_OR_CLANG_DISABLE( -Winvalid-offsetof )
    // the keys begin no later than max_values reckons with: without a byte of
    // its own start takes no room at all...
    static_assert( offsetof( leaf_node, keys_ ) <= leaf_keys_offset( alignof( Key ), leaf_node::front_gap ) );
    // ...so where the header has a spare byte a gap costs a leaf no capacity
    static_assert( leaf_node::own_start_byte || ( leaf_node::max_values == leaf_capacity( sizeof( Key ), alignof( Key ), false ) ) );
    PSI_WARNING_DISABLE_POP()

public: // the node geometry, for callers that measure or report it
    // node_size alone does not say how many values a node holds - that follows
    // from the header size and sizeof( Key ), and it is what both the occupancy
    // numbers and the linear-vs-binary intra-node search dispatch are keyed on.
    [[ nodiscard ]] static constexpr node_size_type max_values_per_leaf () noexcept { return  leaf_node::max_values; }
    [[ nodiscard ]] static constexpr node_size_type max_values_per_inner() noexcept { return inner_node::max_values; }
    // whether a leaf carries a front gap (bptree_base::leaf_front_gap)
    [[ nodiscard ]] static constexpr bool           has_leaf_front_gap  () noexcept { return  leaf_node::front_gap; }

protected: // split_to_insert and its helpers
    root_node & new_root( node_slot const left_child, node_slot const right_child, key_rv_arg separator_key )
    {
        auto & new_root_node{ as<root_node>( bptree_base::new_root( left_child, right_child ) ) };
        new_root_node.keys_    [ 0 ] = std::move( separator_key );
        new_root_node.children_[ 0 ] =  left_child;
        new_root_node.children_[ 1 ] = right_child;
        return new_root_node;
    }

    auto insert_into_new_node
    (
        inner_node & node, inner_node & new_node,
        key_rv_arg value,
        node_size_type const insert_pos, node_size_type const new_insert_pos,
        node_slot const key_right_child
    ) noexcept
    {
        BOOST_ASSUME( bool( key_right_child ) );

        using N = inner_node;

        auto const max{ N::max_values };
        auto const mid{ N::min_values };

        BOOST_ASSUME(     node.num_vals == max );
        BOOST_ASSUME( new_node.num_vals == 0   );

        // the old node gets the minimum/median/mid -> the new gets the leftovers (i.e. mid or mid + 1)
        new_node.num_vals = max - mid;

        value_type key_to_propagate;
        if ( new_insert_pos == 0 )
        {
            key_to_propagate = std::move( value );

            move_entries( node, mid    , node.num_vals    , new_node, 0 );
            move_chldrn ( node, mid + 1, node.num_vals + 1, new_node, 1 );
        }
        else
        {
            key_to_propagate = std::move( node.key( mid ) );

            move_entries( node, mid + 1, insert_pos    , new_node, 0 );
            move_chldrn ( node, mid + 1, insert_pos + 1, new_node, 0 );

            move_entries( node, insert_pos    , node.num_vals    , new_node, new_insert_pos     );
            move_chldrn ( node, insert_pos + 1, node.num_vals + 1, new_node, new_insert_pos + 1 );

            new_node.keys()[ new_insert_pos - 1 ] = std::move( value );
        }
        insrt_child( new_node, new_insert_pos, key_right_child );

        node.num_vals = mid;

        BOOST_ASSUME( !underflowed( node     ) );
        BOOST_ASSUME( !underflowed( new_node ) );

        return std::make_pair( key_to_propagate, new_insert_pos );
    }

    static auto insert_into_new_node
    (
        leaf_node & node, leaf_node & new_node,
        key_rv_arg value,
        node_size_type const insert_pos, node_size_type const new_insert_pos,
        node_slot const key_right_child
    ) noexcept
    {
        BOOST_ASSUME( !key_right_child );

        using N = leaf_node;

        auto const max{ N::max_values };
        auto const mid{ N::min_values };

        BOOST_ASSUME(     node.num_vals == max );
        BOOST_ASSUME( new_node.num_vals == 0   );

        move_entries( node, mid       , insert_pos, new_node, 0                  );
        move_entries( node, insert_pos, max       , new_node, new_insert_pos + 1 );

        node    .num_vals = mid          ;
        new_node.num_vals = max - mid + 1;

        new_node.keys()[ new_insert_pos ] = std::move( value );
        auto const & key_to_propagate{ new_node.key( 0 ) };

        BOOST_ASSUME( !underflowed( node     ) );
        BOOST_ASSUME( !underflowed( new_node ) );

        return std::make_pair( key_to_propagate, static_cast<node_size_type>( new_insert_pos + 1 ) );
    }

    auto insert_into_existing_node( inner_node & node, inner_node & new_node, key_rv_arg value, node_size_type const insert_pos, node_slot const key_right_child ) noexcept
    {
        BOOST_ASSUME( bool( key_right_child ) );

        using N = inner_node;

        auto const max{ N::max_values };
        auto const mid{ N::min_values };

        BOOST_ASSUME(     node.num_vals == max );
        BOOST_ASSUME( new_node.num_vals == 0   );

        value_type key_to_propagate{ std::move( node.key( mid - 1 ) ) };

        move_entries( node, mid, node.num_vals, new_node, 0 );
        move_chldrn ( node, mid, node.num_chldrn(), new_node, 0 );

        rshift_entries( node, insert_pos    , mid     );
        rshift_chldrn ( node, insert_pos + 1, mid + 1 );

        node    .num_vals = mid;
        new_node.num_vals = max - mid;

        node.keys()[ insert_pos ] = std::move( value );
        insrt_child( node, insert_pos + 1, key_right_child );

        BOOST_ASSUME( !underflowed( node     ) );
        BOOST_ASSUME( !underflowed( new_node ) );

        return std::make_pair( std::move( key_to_propagate ), static_cast<node_size_type>( insert_pos + 1 ) );
    }

    static auto insert_into_existing_node( leaf_node & node, leaf_node & new_node, key_rv_arg value, node_size_type const insert_pos, node_slot const key_right_child ) noexcept
    {
        BOOST_ASSUME( !key_right_child );

        using N = leaf_node;

        auto const max{ N::max_values };
        auto const mid{ N::min_values };

        BOOST_ASSUME(     node.num_vals == max );
        BOOST_ASSUME( new_node.num_vals == 0   );

          move_entries( node, mid - 1   , max, new_node, 0 );
        rshift_entries( node, insert_pos, mid              );

        node    .num_vals = mid;
        new_node.num_vals = max - mid + 1;

        node.keys()[ insert_pos ] = std::move( value );
        auto const & key_to_propagate{ new_node.key( 0 ) };

        BOOST_ASSUME( !underflowed( node     ) );
        BOOST_ASSUME( !underflowed( new_node ) );

        return std::make_pair( key_to_propagate, static_cast<node_size_type>( insert_pos + 1 ) );
    }

    // The inner nodes that giving `parent` so many more children opens, there
    // and on the levels above it: a node takes children up to its maximum, the
    // rest go to new nodes, which are new children of the level above. A null
    // parent stands for the level a new root would open.
    [[ gnu::pure ]]
    node_slot::value_type inner_nodes_opened_by( node_slot parent, node_slot::value_type new_children ) const noexcept
    {
        node_slot::value_type opened{ 0 };
        while ( new_children )
        {
            node_slot::value_type const present{ parent ? inner( parent ).num_chldrn() : 1U };
            node_slot::value_type const room   { inner_node::max_children - present };
            opened      += !parent;
            new_children = ( new_children > room ) ? divide_up( new_children - room, inner_node::max_children ) : 0;
            opened      += new_children;
            parent       = parent ? inner( parent ).parent : node_slot{};
        }
        return opened;
    }

    template <typename N>
    insert_pos_t split_to_insert( N & full_node, node_size_type const insert_pos, key_rv_arg value, node_slot const key_right_child )
    {
        auto const max{ N::max_values };
        auto const mid{ N::min_values };
        BOOST_ASSUME( full_node.num_vals == max );
        auto const full_slot{ slot_of( full_node ) };
        if constexpr ( std::is_same_v<N, leaf_node> )
        {
            // The split goes on to the full ancestors: gets the nodes for all of
            // it, so that a pool that cannot grow leaves the tree as it was.
            if ( auto const opened{ inner_nodes_opened_by( full_node.parent, 1 ) } ) [[ unlikely ]]
                bptree_base::ensure_free_nodes( 1 + opened ); // may relocate the pool
        }
        auto [split_slot, new_slot]{ bptree_base::new_spillover_node_for( node<N>( full_slot ) ) };
        auto p_node    { &node<N>( split_slot ) };
        auto p_new_node{ &node<N>(  new_slot ) };
        BOOST_ASSUME( p_node->num_vals == max );
        BOOST_ASSERT
        (
            !p_node->parent || ( inner( p_node->parent ).children_[ p_node->parent_child_idx ] == split_slot )
        );

        auto const new_insert_pos         { insert_pos - mid };
        bool const insertion_into_new_node{ new_insert_pos >= 0 };
        auto [key_to_propagate, next_insert_pos]{ insertion_into_new_node // we cannot save a reference here because it might get invalidated by the new_node<root_node>() call below
            ? insert_into_new_node     ( *p_node, *p_new_node, std::move( value ), insert_pos, static_cast<node_size_type>( new_insert_pos ), key_right_child )
            : insert_into_existing_node( *p_node, *p_new_node, std::move( value ), insert_pos,                                                key_right_child )
        };

        verify_min_max( *p_node     );
        verify_min_max( *p_new_node );
        BOOST_ASSUME( p_node->num_vals == mid );

        if ( std::is_same_v<N, leaf_node> && !p_new_node->right ) {
            set_last_leaf( hdr(), new_slot );
        }

        // propagate the mid key to the parent
        if ( p_node->is_root() ) [[ unlikely ]] {
            new_root( split_slot, new_slot, std::move( key_to_propagate ) );
        } else {
            auto const key_pos{ static_cast<node_size_type>( p_new_node->parent_child_idx /*it is the _right_ child*/ - 1 ) };
            insert( parent( *p_node ), key_pos, std::move( key_to_propagate ), new_slot );
        }
        return insertion_into_new_node
            ? insert_pos_t{  new_slot, next_insert_pos }
            : insert_pos_t{ split_slot, next_insert_pos };
    }

    // Overflow by redistribution, as in D. Comer, "The Ubiquitous B-Tree"
    // (ACM Computing Surveys 11(2), 1979): a full node first hands values to an
    // adjacent sibling that still has room, and splits only when neither can
    // take them.
    //
    // Dual of handle_underflow's borrow branches, in the other direction: an
    // overflowing node hands values over to a sibling that still has room
    // instead of splitting, and the separator between the two follows the
    // values exactly as it does when the flow is the other way.  This is what
    // buys a fill above the ~ln2 a plain split-on-full settles at, without
    // moving the minimum-fill floor (which cannot be raised while merges stay
    // 2-into-1 - see the bound asserted at leaf_node::min_values).
    //
    // Leaves only, deliberately.  A node's children carry a back-index into
    // their parent (node_header::parent_child_idx), so relocating an
    // inner node's children re-indexes - and dirties - every one of them,
    // costing more than the split it would save; leaves are the overwhelming
    // majority of nodes at any realistic fanout, so that is where the fill is.
    //
    // Returns where the pending insertion ended up, or a null position - a
    // default iter_pos, whose node is node_slot::null - when no sibling could
    // take the load, in which case the caller splits as before.  A relieved
    // insertion always lands in a real node, so the null state cannot be
    // mistaken for an answer.
    [[ nodiscard ]] iter_pos
    relieve_into_sibling( leaf_node & node, node_size_type const insert_pos ) noexcept
    {
        auto constexpr max{ leaf_node::max_values };
        BOOST_ASSUME( node.num_vals == max );
        BOOST_ASSUME( insert_pos    <= max );
        if ( node.is_root() ) [[ unlikely ]] // no siblings to relieve into
            return {};

        auto const   this_slot       { slot_of( node ) };
        auto       & parent          { this->parent( node ) };
        auto const   parent_child_idx{ node.parent_child_idx };
        BOOST_ASSUME( parent.children_[ parent_child_idx ] == this_slot );

        // the left/right links are level links which can point across parents,
        // so sibling existence is resolved from the parent's child count - the
        // same idiom handle_underflow uses - and only then dereferenced
        auto const has_left { parent_child_idx > 0 };
        auto const has_right{ parent_child_idx < ( parent.num_chldrn() - 1 ) };
        auto const p_left   { has_left  ? &left ( node ) : nullptr };
        auto const p_right  { has_right ? &right( node ) : nullptr };
        auto const left_room ( p_left  ? max - p_left ->num_vals : 0 );
        auto const right_room( p_right ? max - p_right->num_vals : 0 );
        // Half of a single free slot is nothing, and handing over that one slot
        // would leave the sibling full - so it has to be worth a move.
        if ( std::max( left_room, right_room ) < 2 )
            return {};

        // Hand over half of the room found, rounded down, not all of it: the
        // sibling is a node in its own right, emptying its slack here only
        // moves the next split one node over, and a sibling left full would
        // have to be split by the very insertion this is trying to relieve.
        if ( left_room >= right_room )
        {
            auto & left_sibling{ *p_left };
            auto const to_move       { static_cast<node_size_type>( left_room / 2 ) };
            auto const left_prior_num{ left_sibling.num_vals };
            if constexpr ( leaf_node::front_gap ) {
                // the left sibling receives behind its entries, where its gap
                // is no help - close it if it is in the way
                if ( tail_room( left_sibling ) < to_move )
                    recentre( left_sibling );
                move_entries( node, 0, to_move, left_sibling, left_prior_num );
                drop_front  ( node, to_move ); // what the node keeps simply begins further in
                BOOST_ASSUME( node.num_vals == max - to_move );
            } else {
                move_entries( node, 0, to_move, left_sibling, left_prior_num );
                shift_entries_left( node, 0, max, to_move );
                node.num_vals = static_cast<node_size_type>( max - to_move );
            }
            left_sibling.num_vals = static_cast<node_size_type>( left_prior_num + to_move );
            this->mark_dirty( left_sibling, node.left );
            this->mark_dirty( node         , this_slot );
            // this node's first key moved, so its separator has to follow
            update_separator( node, node.key( 0 ) );
            verify_min_max( left_sibling );
            verify_min_max( node         );
            return ( insert_pos < to_move )
                ? iter_pos{ slot_of( left_sibling ), static_cast<node_size_type>( left_prior_num + insert_pos ) }
                : iter_pos{ this_slot              , static_cast<node_size_type>( insert_pos     - to_move    ) };
        }
        else
        {
            auto & right_sibling{ *p_right };
            auto const to_move   { static_cast<node_size_type>( right_room / 2 ) };
            auto const kept      { static_cast<node_size_type>( max - to_move ) };
            if constexpr ( leaf_node::front_gap ) open_front( right_sibling, to_move );
            else                                  shift_entries_right( right_sibling, 0, right_sibling.num_vals + to_move, to_move );
            move_entries( node, kept, max, right_sibling, 0 );
            right_sibling.num_vals = static_cast<node_size_type>( right_sibling.num_vals + to_move );
            node         .num_vals = kept;
            this->mark_dirty( right_sibling, node.right );
            this->mark_dirty( node          , this_slot  );
            // the sibling's first key moved, so its separator has to follow
            update_separator( right_sibling, right_sibling.key( 0 ) );
            verify_min_max( right_sibling );
            verify_min_max( node          );
            return ( insert_pos > kept )
                ? iter_pos{ slot_of( right_sibling ), static_cast<node_size_type>( insert_pos - kept ) }
                : iter_pos{ this_slot               , insert_pos                                        };
        }
    }

    // The overflow decision itself: relieve into a sibling when the policy asks
    // for it and one has room, split otherwise.
    template <typename N>
    insert_pos_t overflow_to_insert( N & node, node_size_type const insert_pos, key_rv_arg value, node_slot const key_right_child )
    {
        if constexpr ( redistribute_on_overflow && std::is_same_v<N, leaf_node> )
        {
            if ( auto const relieved{ relieve_into_sibling( node, insert_pos ) }; relieved.node )
            {
                auto & target{ leaf( relieved.node ) };
                // an assert, not an assume: full() runs verify(), and an
                // assumption carrying a side effect is discarded (with a
                // diagnostic) rather than believed
                BOOST_ASSERT( !full( target ) );
                return insert( target, relieved.value_offset, std::move( value ), key_right_child );
            }
        }
        return split_to_insert( node, insert_pos, std::move( value ), key_right_child );
    }


protected: // 'other'
    // key_locations (containing find_pos) should also be returnable through registers
    using find_pos = std::conditional_t
    <
        ( sizeof( find_pos1 ) > 2 ) &&
        ( leaf_node::max_values <= ( std::numeric_limits<node_size_type>::max() / 2 ) ), // we get only half the range if one bit is shaved off for exact_find
        bptree_base::find_pos0,
        bptree_base::find_pos1
    >;
    struct key_locations
    {
        leaf_node & leaf;
        find_pos    leaf_offset;
        // optional - if also present in an inner node as a separator key
        node_size_type inner_offset; // ordered for compact layout
        node_slot      inner;
    }; // struct key_locations

    // internal deque-like simpler/faster random access iterator for/over full
    // nodes (used for sorting input data in bulk insert operations)
    class [[ clang::trivial_abi ]] ra_full_node_iterator;

    [[ gnu::pure, nodiscard ]] const_iterator make_iter( auto const &... args    ) const noexcept { return static_cast<iterator &&>( const_cast<bptree_base_wkey &>( *this ).bptree_base::make_iter( args... ) ); }
    [[ gnu::pure, nodiscard ]] const_iterator make_iter( key_locations const loc ) const noexcept { return make_iter( loc.leaf, static_cast<node_size_type>( loc.leaf_offset.pos ) ); }

    template <typename N>
    insert_pos_t insert( N & target_node, node_size_type const target_node_pos, key_rv_arg v, node_slot const right_child )
    {
        verify( target_node );
        if ( full( target_node ) ) [[ unlikely ]] {
            return overflow_to_insert( target_node, target_node_pos, std::move( v ), right_child );
        } else {
            // A leaf with a gap opens the slot from whichever side moves fewer
            // entries, and must use the front once its entries reach the end
            // of the array; every other node type has only the back.
            if constexpr ( !N::front_gap ) {
                ++target_node.num_vals;
                rshift_entries( target_node, target_node_pos );
            } else {
                // Front or back, whichever moves fewer entries - and with no
                // room left behind the entries, the front, except for an
                // append: closing the gap once then lets an ascending run keep
                // appending, where opening from the front would move the whole
                // leaf on every insertion.
                bool const no_tail_room{ !tail_room( target_node ) };
                if ( no_tail_room && ( target_node_pos == target_node.num_vals ) )
                    recentre( target_node );
                bool const from_front
                {
                    target_node.start() && ( no_tail_room || ( target_node_pos * 2u < target_node.num_vals ) )
                };
                ++target_node.num_vals;
                if ( from_front ) open_slot_from_front( target_node, target_node_pos );
                else              rshift_entries      ( target_node, target_node_pos );
            }
            target_node.key( target_node_pos ) = std::move( v );
            this->mark_dirty( target_node );
            if constexpr ( requires { target_node.children_; } ) {
                node_size_type const ch_pos( target_node_pos + /*>right< child*/ 1 );
                rshift_chldrn( target_node, ch_pos );
                this->insrt_child( target_node, ch_pos, right_child );
            } else {
                // prior to Dec 11th 2025 this check was not here yet everything
                // worked (as if always going into the !leaf.left early exit) -
                // adding this check 'defensively' - TODO: investigate
                if ( !target_node_pos ) [[ unlikely ]] {
                    update_separator( target_node, v );
                }
            }
            return { slot_of( target_node ), static_cast<node_size_type>( target_node_pos + 1 ) };
        }
    }
    // the lone root leaf lost its last value: the tree is now empty
    void free_root_leaf( leaf_node & leaf ) noexcept
    {
        auto & hdr{ this->hdr() };
        BOOST_ASSUME( hdr.depth_ == 1 );
        BOOST_ASSUME( hdr.root_       == slot_of( leaf ) );
        BOOST_ASSUME( hdr.first_leaf_ == hdr.root_ );
        BOOST_ASSUME( hdr.last_leaf_  == hdr.root_ );
        hdr.root_ = hdr.first_leaf_ = hdr.last_leaf_ = {};
        bptree_base::free( leaf );
        --hdr.depth_;
    }

    [[ gnu::sysv_abi, gnu::noinline ]]
    iter_pos erase( leaf_node & leaf, node_size_type const leaf_key_offset ) noexcept
    {
        lshift_entries( leaf, leaf_key_offset );
        --leaf.num_vals;
        this->mark_dirty( leaf );

        iter_pos next_pos{ slot_of( leaf ), leaf_key_offset };

        auto & hdr   { this->hdr() };
        auto & depth_{ hdr.depth_ };
        if ( depth_ == 1 ) [[ unlikely ]] // handle 'leaf root' deletion directly to simplify handle_underflow()
        {
            auto & root_{ hdr.root_ };
            BOOST_ASSUME( root_ == slot_of( leaf ) );
            BOOST_ASSUME( leaf.is_root() );
            BOOST_ASSUME( hdr.size_ == static_cast<size_t>( leaf.num_vals ) + 1 );
            BOOST_ASSUME( !leaf.left  );
            BOOST_ASSUME( !leaf.right );
            if ( leaf.num_vals == 0 )
            {
                free_root_leaf( leaf );
                BOOST_ASSUME( depth_ == 0 );
                BOOST_ASSUME( hdr.size_ == 1 );
                next_pos = {}; // empty end_pos
            }
        }
        else
        {
            bool last_node_value_was_erased{ leaf_key_offset == leaf.num_vals };
            auto p_leaf{ &leaf };
            if ( underflowed( leaf ) )
            {
                BOOST_ASSUME( !leaf.is_root() );
                BOOST_ASSUME( depth_ > 1 );
                next_pos               = handle_underflow( leaf );
                next_pos.value_offset += leaf_key_offset;
                p_leaf                 = &this->leaf( next_pos.node );
                BOOST_ASSUME( next_pos.value_offset <= p_leaf->num_vals );
                last_node_value_was_erased = ( next_pos.value_offset == p_leaf->num_vals );
            }

            if ( last_node_value_was_erased )
            {
                if ( !p_leaf->right ) {
                    next_pos = bptree_base::end_pos();
                } else {
                    next_pos.node         = p_leaf->right;
                    next_pos.value_offset = 0;
                }
            }
        }

        --hdr.size_;
        return next_pos;
    }

    [[ gnu::sysv_abi, gnu::noinline ]]
    bool erase_single( key_locations const location ) noexcept
    {
        BOOST_ASSUME( location.leaf_offset.exact_find );
        leaf_node & leaf{ location.leaf };
        auto const  leaf_key_offset{ location.leaf_offset.pos };
        if ( location.inner ) [[ unlikely ]] // "most keys are (only) in the leaf nodes"
        {
            BOOST_ASSUME( leaf_key_offset == 0 );

            auto & inner        { this->inner( location.inner ) };
            auto & separator_key{ inner.key( location.inner_offset ) };
            BOOST_ASSUME( leaf_key_offset + 1 < leaf.num_vals );
            static_assert( leaf_node::min_values > 1 ); // makes this simpler to handle: we can assume that leaf.key( 1 ) exists
            separator_key = leaf.key( leaf_key_offset + 1 );
            this->mark_dirty( inner );
        }

        erase( leaf, leaf_key_offset );
        return true; // courtesy return to enable tail calls
    }

    // underflow handler helper for nonunique or bulk/range erase: returns
    // where the node's first value ends up
    iter_pos check_and_handle_bulk_erase_underflow( leaf_node & node ) noexcept
    {
        iter_pos pos{ slot_of( node ), 0 };
        if ( node.is_root() ) [[ unlikely ]]
        {
            BOOST_ASSERT( !underflowed( as<root_node>( node ) ) ); // otherwise it should have been erased completely (underflowed root == empty root)
            return pos;
        }
        // handle_underflow is designed for unique data, as such it may fill in
        // only a single missing value - for now call it in a loop (until a
        // specialized nonunique version becomes necessary)
        // (a merge can also collapse the tree down to the merged, then root,
        // leaf - which is fine with any number of values)
        auto p_node( &node );
        while ( underflowed( *p_node ) && !p_node->is_root() )
        {
            auto const moved{ handle_underflow( *p_node ) }; // where the values of *p_node went
            pos    = { moved.node, static_cast<node_size_type>( moved.value_offset + pos.value_offset ) };
            p_node = &this->leaf( pos.node );
        }
        return pos;
    }

    void remove_from_parent( inner_node & __restrict parent, node_size_type const child_idx ) noexcept
    {
        verify( parent );
        // for the leftmost child we also/simply delete the lead key (and the
        // logic just works out)
        auto const key_idx{ static_cast<node_size_type>( std::max( 0, child_idx - 1 ) ) };
        lshift_entries( parent,   key_idx );
        lshift_chldrn ( parent, child_idx );
        parent.num_vals--;
        this->mark_dirty( parent );
        BOOST_ASSUME( parent.num_vals || parent.is_root() );

        // propagate underflow
        auto & depth_{ this->hdr().depth_ };
        auto & root_ { this->hdr().root_  };
        if ( parent.is_root() ) [[ unlikely ]]
        {
            BOOST_ASSUME( root_ == slot_of( parent ) );
            auto & root{ as<root_node>( parent ) };
            BOOST_ASSUME( !!root.children_[ 0 ] );
            if ( underflowed( root ) )
            {
                // the last, lone child becomes the new root
                root_ = root.children_[ 0 ];
                auto & new_root_node{ bptree_base::node<root_node>( root_ ) };
                new_root_node.parent = {};
                this->mark_dirty( new_root_node );
                --depth_;
                free( root );
            }
        }
        else
        if ( underflowed( parent ) )
        {
            handle_underflow( parent );
        }
    }
    void remove_from_parent( node_header const & node ) noexcept
    {
        remove_from_parent( inner( node.parent ), node.parent_child_idx );
    }


    struct bulk_copied_input
    {
        node_slot begin;
        iter_pos  end;
        size_type size;
        // save a linearized array of (full) nodes in order to be able to use
        // "really random access iterators" (similar to std::deque iterators)
        // for subsequent sorting
        heap_vector<leaf_node *, std::uint32_t> nodes;
    }; // struct bulk_copied_input

    template <typename I, typename S, std::ranges::subrange_kind kind>
    bulk_copied_input
    bulk_insert_prepare( std::ranges::subrange<I, S, kind> keys )
    {
        auto constexpr can_preallocate{ kind == std::ranges::subrange_kind::sized };
        size_type input_size;
        heap_vector<leaf_node *, std::uint32_t> nodes;
        auto p_node{ nodes.end() };
        if constexpr ( can_preallocate ) {
            input_size = static_cast<size_type>( keys.size() );
            if ( !input_size ) [[ unlikely ]] // minor optimization for 'complex' ranges (like complex/compound views which have size methods but which are non trivial) - reuse size info for empty check
                return bulk_copied_input{};
            auto const required_nodes{ node_count_required_for_values( input_size ) };
            nodes.grow_to( required_nodes, default_init );
            p_node = nodes.begin();
            bptree_base::reserve_additional( required_nodes );
        } else {
            if ( keys.empty() ) [[ unlikely ]]
                return bulk_copied_input{};
            input_size = 0;
            //bptree_base::reserve_additional( 42 ); // ? assume big(ger) data
        }
        // w/o preallocation a saved hdr reference could get invalidated
        auto const begin{ can_preallocate ? hdr().free_list_ : slot_of( new_node<leaf_node>() ) };
        // (preallocated leaves are not taken from the free list until the end)
        detail::on_failure const give_back{ [ this, begin ]() noexcept { if constexpr ( !can_preallocate ) this->free_chain( begin ); } };

        auto      leaf_slot{ begin };
        auto      p_keys   { keys.begin() };
        size_type count    { 0 };
        for ( ;; )
        {
            auto & leaf{ this->leaf( leaf_slot ) };
            BOOST_ASSUME( leaf.num_vals == 0 );
            // fill this leaf
            if constexpr ( can_preallocate ) {
                auto const size_to_copy{ static_cast<node_size_type>( std::min<size_type>( leaf.max_values, input_size - count ) ) };
                BOOST_ASSUME( size_to_copy > 0 );
                p_keys = std::ranges::copy_n( std::move( p_keys ), size_to_copy, &leaf.key( 0 ) ).in;
                leaf.num_vals  = size_to_copy;
                // The leaf is being pulled directly off the free list (not via
                // new_node()), so its persisted dirty bit is whatever the prior
                // commit_to left behind — typically clean. Without re-marking,
                // the next commit_to would skip this freshly-populated leaf and
                // leave stale bytes in master, blowing up later tree walks.
                this->mark_dirty( leaf );
                count         += size_to_copy;
                *p_node++      = &leaf;
                BOOST_ASSUME( hdr().free_node_count_ ); // manual/local free node accounting
                --this->hdr().free_node_count_;
            } else {
                BOOST_ASSUME( !input_size );
                while ( ( p_keys != keys.end() ) && ( leaf.num_vals < leaf.max_values ) ) {
                    leaf.key( leaf.num_vals++ ) = *p_keys++;
                }
                count += leaf.num_vals;
                // ugh - cannot save pointers right away as they may get
                // invalidated by calls to new_node
                nodes.push_back( reinterpret_cast<leaf_node * const &>( leaf_slot ) );
            }

            BOOST_ASSUME( leaf.num_vals > 0 );

            // move to the next one or cleanup if we are at the end and return
            if constexpr ( can_preallocate ) {
                if ( count != input_size ) {
                    leaf_slot = leaf.right;
                    continue;
                } else {
                    this->hdr().free_list_ = leaf.right;
                    unlink_right( leaf );
                    BOOST_ASSERT( p_keys == keys.end() );
                    BOOST_ASSUME( count == input_size );
                    count = input_size; // help the compiler eliminate the accumulation code above
                }
            } else {
                BOOST_ASSUME( !input_size );
                if ( p_keys != keys.end() ) {
                    auto & new_leaf{ new_node<leaf_node>() };
                    link( this->leaf( leaf_slot ), new_leaf ); // new_node could have invalidated the 'leaf' reference so it must not be used anymore
                    leaf_slot = slot_of( new_leaf );
                    continue;
                }
#           ifdef __clang__
                #pragma clang loop unroll( disable )
#           endif
                for ( auto & leaf_ptr : nodes ) {
                    leaf_ptr = &this->leaf( reinterpret_cast<node_slot const &>( leaf_ptr ) );
                }
            }
            return bulk_copied_input{ begin, { leaf_slot, leaf.num_vals }, count, std::move( nodes ) };
        }
        std::unreachable();
    }
    // Deduplicating a bulk_copied_input (for a unique tree) leaves its trailing
    // leaves unused: shrink the last still-used one to its new fill, cut the
    // chain there and hand the leftovers back to the free pool - the same thing
    // bulk_insert_prepare does with the tail of the free list it did not need.
    // Returns the input's new end position.
    iter_pos shrink_bulk_copied_input( auto & nodes, size_type const old_size, size_type const new_size ) noexcept
    {
        BOOST_ASSUME( new_size > 0        );
        BOOST_ASSUME( new_size < old_size );
        // NB: `nodes` is sized by node_count_required_for_values(), i.e. for the
        // whole tree - leaves AND the interior levels above them - while only
        // its leaf entries were ever filled in. Derive the leaf count; reading
        // nodes.size() walks into default-initialized pointers.
        auto const old_leaves{ static_cast<std::uint32_t>( ( old_size + leaf_node::max_values - 1 ) / leaf_node::max_values ) };
        auto const last_index{ static_cast<std::uint32_t>( ( new_size - 1 ) / leaf_node::max_values ) };
        auto &     last_leaf { *nodes[ last_index ] };
        last_leaf.num_vals = static_cast<node_size_type>( new_size - ( size_type{ last_index } * leaf_node::max_values ) );
        this->mark_dirty( last_leaf );
        BOOST_ASSUME( last_leaf.num_vals > 0 );
        // Back to front, so that each node's right link is already cleared by
        // the time it is freed (bptree_base::free wants no dangling backlink).
        for ( auto i{ old_leaves }; i-- > last_index + 1; ) {
            unlink_right     ( *nodes[ i - 1 ] );
            bptree_base::free( *nodes[ i     ] );
        }
        return { slot_of( last_leaf ), last_leaf.num_vals };
    }

    [[ gnu::noinline ]]
    void bulk_insert_into_empty( node_slot const begin_leaf, iter_pos const end_leaf, size_type const total_size )
    {
        BOOST_ASSUME( empty() );
        auto * hdr{ &this->hdr() };
        set_first_leaf( *hdr, begin_leaf    );
        set_last_leaf ( *hdr, end_leaf.node );
        BOOST_ASSUME( hdr->depth_ == 0 );
        if ( begin_leaf == end_leaf.node ) [[ unlikely ]] // single-node-sized initial insert
        {
            BOOST_ASSUME( total_size <= leaf_node::max_values );
            hdr->root_  = begin_leaf;
            hdr->size_  = total_size;
            hdr->depth_ = ( total_size != 0 );
            return;
        }
        auto const & first_root_left { leaf ( begin_leaf      ) };
        auto       & first_root_right{ right( first_root_left ) };
        first_root_right.parent_child_idx = 1;
        hdr->depth_                       = 1;
        // if ( !first_unconnected_node ) then first_root_right is the last leaf
        // and it might be incomplete - we could perform this check&fix in an
        // appropriate else branch below but then we would also have to perform
        // the parent separator key update (like in bulk_append_tail) - so we
        // simply perform it beforehand.
        bulk_append_fill_leaf_if_incomplete( first_root_right );
        auto const first_unconnected_node{ first_root_right.right };
        new_root( begin_leaf, first_root_left.right, key_rv_arg{ /*mrmlj*/Key{ first_root_right.key( 0 ) } } ); // may invalidate references
        hdr = &this->hdr();
        BOOST_ASSUME( hdr->depth_ == 2 );
        if ( first_unconnected_node ) { // first check if there are more than two nodes
            bulk_append_tail( &leaf( first_unconnected_node ), { hdr->root_, 1 } );
            // bulk_append_tail allocates the new inner levels, and when the pool
            // has no free node left that grows it - which can move the header,
            // since it lives in the same mapping.
            hdr = &this->hdr();
        }
        BOOST_ASSUME( hdr->last_leaf_ == end_leaf.node || /*in case it got merged*/ hdr->free_list_ == end_leaf.node );
        BOOST_ASSUME( !!hdr->last_leaf_ );
        hdr->size_ = total_size;
    }

    // This function only serves the purpose of maintaining the rule about the
    // minimum number of children per node - that rule is actually only
    // 'academic' (for making sure that the performance/complexity guarantees
    // will be maintained) - the tree would operate correctly even without
    // maintaining that invariant (TODO make this an option).
    enum struct incomplete_resolution { not_incomplete = false, filled, merged_and_freed };
    [[ nodiscard ]]
    incomplete_resolution bulk_append_fill_leaf_if_incomplete( leaf_node * & p_leaf ) noexcept
    {
        if ( p_leaf->num_vals < p_leaf->min_values ) [[ unlikely ]]
        {
            auto const preceding{ p_leaf->left };
            auto const result{ bulk_append_fill_incomplete_leaf( *p_leaf ) };
            switch ( result ) {
                case incomplete_resolution::filled: break;
                case incomplete_resolution::merged_and_freed: p_leaf = &leaf( preceding ); break;
                default: BOOST_UNREACHABLE();
            }
            return result;
        }
        return incomplete_resolution::not_incomplete;
    }
    incomplete_resolution bulk_append_fill_leaf_if_incomplete( leaf_node & leaf ) noexcept
    { // version for callers which known that merge&free should not happen
        auto p_leaf{ &leaf };
        auto const result{ bulk_append_fill_leaf_if_incomplete( p_leaf ) };
        BOOST_ASSUME( result != incomplete_resolution::merged_and_freed );
        BOOST_ASSUME( p_leaf == &leaf );
        return incomplete_resolution::not_incomplete;
    }
    [[ gnu::noinline ]]
    incomplete_resolution bulk_append_fill_incomplete_leaf( leaf_node & leaf ) noexcept
    {
        BOOST_ASSUME( leaf.num_vals < leaf.min_values );
        node_size_type const missing_keys( leaf.min_values - leaf.num_vals );
        auto & preceding{ left( leaf ) };
        if ( preceding.num_vals + leaf.num_vals >= leaf_node::min_values * 2 ) [[ likely ]]
        {
            if constexpr ( leaf_node::front_gap ) open_front( leaf, missing_keys );
            else                                  shift_entries_right( leaf, 0, leaf.num_vals + missing_keys, missing_keys );
            this->move_entries( preceding, preceding.num_vals - missing_keys, preceding.num_vals, leaf, 0 );
            leaf     .num_vals += missing_keys;
            preceding.num_vals -= missing_keys;
            this->mark_dirty( leaf );
            this->mark_dirty( preceding );
            verify_min_max( leaf      );
            verify_min_max( preceding );
            return incomplete_resolution::filled;
        }
        else
        {
            BOOST_ASSUME( !leaf.right );
            append_and_free( preceding, leaf );
            return incomplete_resolution::merged_and_freed;
        }
    }
    // 'pure' bulk append - assumes empty and lone-root scenarios have been handled
    [[ gnu::noinline ]]
    void bulk_append_tail( leaf_node * src_leaf, insert_pos_t rightmost_parent_pos )
    {
        BOOST_ASSERT( src_leaf != static_cast<node_header const *>( &root() ) );
        for ( ;; )
        {
            BOOST_ASSUME( !src_leaf->parent );
            auto const next_src_slot{ src_leaf->right };
            // handle a super edge case: appending 2 nodes to a lone root such
            // that the three nodes together add up to only two nodes minimally
            // filled (resulting in the last one having to be merged and freed)
            if ( next_src_slot ) {
                verify_min_max( *src_leaf );
            } else { // this should only ever happen with the last input node
                if ( bulk_append_fill_leaf_if_incomplete( src_leaf ) == incomplete_resolution::merged_and_freed ) [[ unlikely ]] {
                    break;
                }
            }
            BOOST_ASSUME( rightmost_parent_pos.next_insert_offset == inner( rightmost_parent_pos.node ).num_vals );
            auto const src_slot{ slot_of( *src_leaf ) };
            rightmost_parent_pos = bulk_append_child // add src_leaf into (a) parent
            (
                rightmost_parent_pos.node,
                key_rv_arg{ /*mrmlj*/Key{ src_leaf->key( 0 ) } },
                src_slot
            );
            if ( !next_src_slot ) {
                src_leaf = &leaf( src_slot );
                break;
            }
            src_leaf = &leaf( next_src_slot );
        }
        set_last_leaf( hdr(), slot_of( *src_leaf ) );
        bulk_append_fill_right_edge();
    }
    // Add a child, and the separator in front of it, behind everything in the
    // rightmost inner node of its level - the only place a bulk append ever
    // adds to.  A full node is not split in half, the way insert() splits one:
    // that leaves every inner node a bulk build passes through half empty,
    // and the tree a level deeper than its fanout calls for.  It is left as it
    // is, full, and a new rightmost node is opened next to it holding only the
    // new child, with the separator going up to the parent - also its level's
    // rightmost node - the same way.  An opened node holds no key until the
    // next child arrives and can still be short of the minimum when the run
    // ends; bulk_append_fill_right_edge tops it up then.
    insert_pos_t bulk_append_child( node_slot const target_slot, key_rv_arg separator, node_slot const child )
    {
        auto & target{ inner( target_slot ) };
        BOOST_ASSUME( !target.right );
        if ( !full( target ) ) [[ likely ]] {
            return insert( target, target.num_vals, std::move( separator ), child );
        }

        auto const [full_slot, opened_slot]{ bptree_base::new_spillover_node_for( target ) }; // may relocate the pool
        auto & opened{ inner( opened_slot ) };
        BOOST_ASSUME( opened.num_vals == 0 );
        insrt_child( opened, 0, child, opened_slot );
        auto & full_node{ inner( full_slot ) };
        if ( full_node.is_root() ) [[ unlikely ]] {
            new_root( full_slot, opened_slot, std::move( separator ) );
        } else {
            BOOST_ASSUME( full_node.parent_child_idx == parent( full_node ).num_vals );
            bulk_append_child( full_node.parent, std::move( separator ), opened_slot );
        }
        return { opened_slot, 0 };
    }
    // The other half of bulk_append_child: the rightmost inner node of a level
    // can be left with fewer children than the minimum when a run ends - as
    // few as one - but only if bulk_append_child opened it, next to a node it
    // left full.  It takes what it is missing from the back of that left
    // sibling, which is left no less than half full.  Top-down, because until
    // the level above has been topped up a node opened with a lone child can
    // be its parent's only child, its left sibling under a different parent;
    // once its parent has the minimum the two share it.  The root needs only
    // two children, and the leaves were topped up as the run was linked in
    // (bulk_append_fill_leaf_if_incomplete).
    void bulk_append_fill_right_edge() noexcept
    {
        auto const depth{ hdr().depth_ };
        auto parent_slot{ hdr().root_ };
        for ( depth_t level{ 1 }; level + 1 < depth; ++level )
        {
            auto &     parent        { inner( parent_slot ) };
            auto const rightmost_slot{ parent.children().back() };
            auto &     rightmost     { inner( rightmost_slot ) };
            parent_slot = rightmost_slot;
            if ( !underflowed( rightmost ) ) [[ likely ]]
                continue;

            BOOST_ASSUME( parent.num_vals > 0 );
            BOOST_ASSERT( parent.children()[ parent.num_vals - 1 ] == rightmost.left );
            auto &               left_sibling{ left( rightmost ) };
            node_size_type const missing( inner_node::min_values - rightmost.num_vals );
            BOOST_ASSUME( left_sibling.num_vals >= inner_node::min_values + missing );

            // Make room: the node's own entries and children move 'missing'
            // slots in - NB the children by hand, and never through
            // num_chldrn(), as the node can still be one without a key.
            shift_entries_right( rightmost, 0, rightmost.num_vals + missing, missing );
            for ( auto ch{ rightmost.num_vals + 1 }; ch-- > 0; )
            {
                auto const ch_slot{ rightmost.children_[ ch ] };
                rightmost.children_[ ch + missing ] = ch_slot;
                node( ch_slot ).parent_child_idx = static_cast<node_header::child_index_type>( ch + missing );
                this->mark_dirty( ch_slot );
            }
            // Rotate the left sibling's last 'missing' children over through
            // the parent, as handle_underflow does one at a time: the
            // separator comes down in front of the node's own first child and
            // the key in front of the first child moved goes up in its place.
            auto & separator{ parent.keys().back() };
            rightmost.key( missing - 1 ) = std::move( separator );
            move_entries( left_sibling, left_sibling.num_vals - ( missing - 1 ), left_sibling.num_vals, rightmost, 0 );
            separator = std::move( left_sibling.key( left_sibling.num_vals - missing ) );
            move_chldrn ( left_sibling, left_sibling.num_vals + 1 - missing, left_sibling.num_vals + 1, rightmost, 0 );
            left_sibling.num_vals -= missing;
            rightmost   .num_vals += missing;

            this->mark_dirty( rightmost   , rightmost_slot );
            this->mark_dirty( left_sibling, rightmost.left );
            this->mark_dirty( parent      , rightmost.parent );
            verify_min_max( left_sibling );
            verify_min_max( rightmost    );
        }
    }
    [[ gnu::noinline ]]
    size_t bulk_append( node_header const & tgt_leaf, leaf_node & src_leaf, size_t const total_insertion_size, iter_pos const end_pos, node_slot const begin_leaf )
    {
        if ( tgt_leaf.is_root() ) [[ unlikely ]]
        {
            // handle the case of a bulk append to a lone root: reuse the
            // bulk_insert_into_empty method by (re)moving the root to the
            // start/left of the bulk of the nodes to be inserted
            auto & hdr{ this->hdr() };
            BOOST_ASSUME( hdr.depth_ == 1 );
            BOOST_ASSUME( hdr.root_  == slot_of( tgt_leaf ) );
            BOOST_ASSUME( hdr.first_leaf_ == hdr.root_ );
            BOOST_ASSUME( hdr.last_leaf_  == hdr.root_ );
            auto const root_slot    { hdr.root_ };
            auto const previous_size{ hdr.size_ };
#       if 0 // these need not hold as the root could have been filled up beyond
            // the minimum prior to any bulk_append_fill_leaf_if_incomplete-like
            // call (e.g. if
            // previous_size + a_source_leaf.num_vals < leaf_node::max_values)
            if ( previous_size < leaf_node::min_values ) { BOOST_ASSUME( tgt_leaf.num_vals == leaf_node::min_values ); } // was filled minimally by a previous step to form a valid leaf_node
            else                                         { BOOST_ASSUME( tgt_leaf.num_vals <= previous_size         ); } // may be less if src_leaf was incomplete and was filled from the root node
#       endif
            hdr.root_ = hdr.first_leaf_ = hdr.last_leaf_ = {};
            hdr.size_ = hdr.depth_ = 0;
            BOOST_ASSUME( tgt_leaf.right == begin_leaf );
            BOOST_ASSUME( previous_size <= leaf_node::max_values );
            bulk_insert_into_empty( root_slot, end_pos, previous_size + total_insertion_size );
            BOOST_ASSUME( this->hdr().size_ == previous_size + total_insertion_size );
        }
        else
        {
            auto const rightmost_parent_slot{ tgt_leaf.parent };
            node_size_type const parent_pos { static_cast<node_size_type>( tgt_leaf.parent_child_idx ) }; // key idx = child idx - 1 & this is the 'next' key
            bulk_append_tail( &src_leaf, { rightmost_parent_slot, parent_pos } );
            this->hdr().size_ += total_insertion_size;
        }
        // courtesy return for tail calls
        return total_insertion_size;
    }

    [[ gnu::pure ]]  leaf_node & leaf  ( node_slot const slot ) noexcept { return node< leaf_node>( slot ); }
    [[ gnu::pure ]] inner_node & inner ( node_slot const slot ) noexcept { return node<inner_node>( slot ); }
    [[ gnu::pure ]] inner_node & parent( node_header & child ) noexcept { return inner( child.parent ); }

     leaf_node const & leaf  ( node_slot   const   slot  ) const noexcept { return const_cast<bptree_base_wkey &>( *this ).leaf ( slot ); }
    inner_node const & inner ( node_slot   const   slot  ) const noexcept { return const_cast<bptree_base_wkey &>( *this ).inner( slot ); }
    inner_node const & parent( node_header const & child ) const noexcept { return const_cast<bptree_base_wkey &>( *this ).parent( const_cast<node_header &>( child ) ); }

    // new separator specified separately to support both use cases (pre or post
    // change of the node itself)
    void update_separator( leaf_node & leaf, Key const & new_separator ) noexcept
    {
        // the leftmost leaf does not have a separator key (at all)
        if ( !leaf.left ) [[ unlikely ]]
        {
            BOOST_ASSUME( leaf.parent_child_idx == 0 );
            BOOST_ASSUME( hdr().first_leaf_ == slot_of( leaf ) );
            return;
        }
        // a leftmost child does not have a key in the immediate parent
        // (because a left child is strictly less-than its separator key - for
        // the leftmost child there is no key further left that could be
        // greater-or-equal to it) so we have to search further up the ancestors
        auto   parent_child_idx{ leaf.parent_child_idx };
        auto * parent          { &this->parent( leaf ) };
        while ( parent_child_idx == 0 )
        {
            parent_child_idx = parent->parent_child_idx;
            parent           = &this->parent( *parent );
        }
        // can be zero only for the leftmost leaf which was checked for in the
        // loop above and at the beginning of the function
        BOOST_ASSUME( parent_child_idx > 0 );
        auto & parent_key{ parent->key( parent_child_idx - 1 ) };
        parent_key = new_separator;
        this->mark_dirty( *parent );
    }
    void update_separator( leaf_node & leaf ) noexcept { update_separator( leaf, leaf.key( 0 ) ); }

    template <typename N>
    [[ gnu::noinline, gnu::sysv_abi ]]
    iter_pos handle_underflow( N & node ) noexcept
    {
        BOOST_ASSUME( underflowed( node ) );
        BOOST_ASSUME( !node.is_root() );

        auto constexpr parent_node_type{ requires{ node.children_; } };
        auto constexpr leaf_node_type  { !parent_node_type };

        auto const this_slot{ slot_of( node ) };
        auto & parent{ inner( node.parent ) };
        verify( parent );

        // in nonunique instances more than one key (equivalent copy) can be
        // erased at once (with num_vals potentially dropping below min_vals-1,
        // i.e. missing_values can be > 1)
        //BOOST_ASSUME( node.num_vals == node.min_values - 1 || !unique );
        BOOST_ASSUME( node.num_vals > 0 );
        BOOST_ASSUME( node.num_vals < node.min_values );
        node_size_type const missing_values( node.min_values - node.num_vals );

        // It may happen that a leaf's separator key appears not in the
        // immediate parent but further up - which would require a more complex
        // (recursive climb) logic to update it (like other functions which call
        // update_separator) - however this is not in fact necessary since:
        // - this may happen only for the leftmost children (leaves) of a given
        //   immediate parent (lowest inner node)
        // - handle_underflow does not delete values, it may only change them in
        //   the sense of moving them around
        // - the only way for a leftmost value to change (get moved) is for its
        //   containing node to borrow from or to its left sibling
        // - the 'problematic' nodes in question here are the leftmost nodes
        //   i.e. ones which do _not have_ a left sibling
        // - the second way would be through merging but we always do
        //   right-to-left merging (which leaves the leftmost value of the left
        //   node intact).
        // Therefore this case can be ignored/can never happen in
        // handle_overflow for leaves (IOW WRT this leaves do not require
        // different handling compared to inner nodes).
        auto const parent_child_idx   { node.parent_child_idx };
        bool const parent_has_key_copy{ leaf_node_type && ( parent_child_idx > 0 ) };
        auto const parent_key_idx     { parent_child_idx - parent_has_key_copy };
        BOOST_ASSUME( !parent_has_key_copy || parent.key( parent_key_idx ) == node.key( 0 ) );

        BOOST_ASSUME( parent.children_[ parent_child_idx ] == this_slot );
        // the left and right level dlink pointers can point 'across' parents
        // (and so cannot be used to resolve the existence of siblings)
        auto const has_right_sibling{ parent_child_idx < ( parent.num_chldrn() - 1 ) };
        auto const has_left_sibling { parent_child_idx > 0 };
        auto const p_right_sibling  { has_right_sibling ? &right( node ) : nullptr };
        auto const p_left_sibling   { has_left_sibling  ? &left ( node ) : nullptr };

        // save&return the node (and offset) that the underflowed node's values
        // end up
        auto           final_node                     { this_slot };
        node_size_type final_node_original_keys_offset{ 0 };

        BOOST_ASSUME( has_right_sibling || has_left_sibling );
        BOOST_ASSERT( &node != p_left_sibling  );
        BOOST_ASSERT( &node != p_right_sibling );
        BOOST_ASSERT( static_cast<node_header *>( &node ) != static_cast<node_header *>( &parent ) );
        // Borrow from left sibling if possible
        if ( p_left_sibling && can_borrow( *p_left_sibling ) )
        {
            verify_min_max( *p_left_sibling );
            if constexpr ( leaf_node_type && N::front_gap ) {
                open_front( node, 1 ); // the borrow the gap exists for
                node.num_vals++;
            } else {
                node.num_vals++;
                rshift_entries( node );
            }
            node_size_type const left_separator_key_idx( parent_child_idx - 1 );
            auto & left_separator_key{ parent.keys()[ left_separator_key_idx ] };
            auto const node_keys{ node.keys() };
            auto const left_keys{ p_left_sibling->keys() };
            if constexpr ( leaf_node_type ) {
                // Move the largest key from left sibling to the current node
                BOOST_ASSUME( parent_has_key_copy );
                node_keys.front() = std::move( left_keys.back() );
                // adjust the separator key in the parent
                BOOST_ASSERT( left_separator_key == node_keys[ 1 ] );
                left_separator_key = node_keys.front();
            } else {
                // Move/rotate the largest key from left sibling to the current node 'through' the parent

                // no comparator in base classes :/ (also would need adjustments for non-unique support)
                //BOOST_ASSERT( lt( left_keys.back()  , left_separator_key ) );
                //BOOST_ASSERT( lt( left_separator_key, node_keys.front()  ) );
                node_keys.front()  = std::move( left_separator_key );
                left_separator_key = std::move( left_keys.back() );

                rshift_chldrn( node );
                insrt_child( node, 0, p_left_sibling->children().back(), this_slot );
            }

            p_left_sibling->num_vals--;
            this->mark_dirty( node            , this_slot   );
            this->mark_dirty( parent          , node.parent );
            this->mark_dirty( *p_left_sibling , node.left   );
            verify_min_max( *p_left_sibling );

            final_node_original_keys_offset = 1;

            BOOST_ASSUME( node.           num_vals == N::min_values - ( missing_values - 1 ) );
            BOOST_ASSUME( p_left_sibling->num_vals >= N::min_values );
        }
        // Borrow from right sibling if possible
        else
        if ( p_right_sibling && can_borrow( *p_right_sibling ) )
        {
            verify_min_max( *p_right_sibling );
            if constexpr ( leaf_node_type && N::front_gap ) {
                if ( !tail_room( node ) )
                    recentre( node );
            }
            node.num_vals++;
            auto const right_separator_key_idx{ parent_child_idx };
            auto & right_separator_key{ parent.keys()[ right_separator_key_idx ] };
            auto const node_keys{ node.keys() };
            if constexpr ( leaf_node_type ) {
                // Move the smallest key from the right sibling to the current node
                auto & leftmost_right_key{ p_right_sibling->keys().front() };
                BOOST_ASSUME( right_separator_key == leftmost_right_key ); // yes we expect exact or bitwise equality for key-copies in inner nodes
                node_keys.back() = std::move( leftmost_right_key );
                if constexpr ( N::front_gap ) {
                    drop_front( *p_right_sibling, 1 );
                    // adjust the separator key in the parent - to the sibling's
                    // new first key, which is no longer where leftmost_right_key
                    // points
                    right_separator_key = p_right_sibling->keys().front();
                } else {
                    lshift_entries( *p_right_sibling );
                    // adjust the separator key in the parent
                    right_separator_key = leftmost_right_key;
                    p_right_sibling->num_vals--;
                }
            } else {
                // Move/rotate the smallest key from the right sibling to the current node 'through' the parent

                // no comparator in base classes :/ (also would need adjustments for non-unique support)
                //BOOST_ASSUME( lt( parent.key( parent_child_idx ), p_right_sibling->key( 0 ) ) );
                //BOOST_ASSERT( lt( *( node_keys.end() - 2 ), right_separator_key ) );
                node_keys.back()    = std::move( right_separator_key );
                right_separator_key = std::move( p_right_sibling->keys().front() );
                insrt_child( node, node.num_chldrn() - 1, p_right_sibling->children().front(), this_slot );
                lshift_entries( *p_right_sibling );
                lshift_chldrn ( *p_right_sibling );
                p_right_sibling->num_vals--;
            }

            this->mark_dirty( node            , this_slot   );
            this->mark_dirty( parent          , node.parent );
            this->mark_dirty( *p_right_sibling, node.right  );
            verify_min_max( *p_right_sibling );

            BOOST_ASSUME( node.            num_vals == N::min_values - ( missing_values - 1 ) );
            BOOST_ASSUME( p_right_sibling->num_vals >= N::min_values );
        }
        // Merge with left or right sibling
        else
        {
            if ( p_left_sibling ) {
                // need not hold for nonunique trees&bulk erase underflow
                //verify_min_max( *p_left_sibling );
				verify( *p_left_sibling );
                BOOST_ASSUME( parent_has_key_copy == leaf_node_type );
                // Merge node -> left sibling
                final_node                      = node.left;
                final_node_original_keys_offset = p_left_sibling->num_vals;
                merge_right_into_left( parent, *p_left_sibling, node );
            } else {
                verify_min_max( *p_right_sibling );
                BOOST_ASSUME( parent_key_idx == 0 );
                // no comparator in base classes :/
                //BOOST_ASSUME( le( parent.key( parent_key_idx ), p_right_sibling->key( 0 ) ) );
                // Merge right sibling -> node
                merge_right_into_left( parent, node, *p_right_sibling );
            }
        }

        return { final_node, final_node_original_keys_offset };
    } // handle_underflow()

protected: // compact() and its helpers
    // A group's entries gathered in one sequence, then dealt back out: at most
    // compact_group_size nodes' worth, so a fixed buffer on the stack (about
    // 12 nodes: 48 kB with 4 kB nodes).
    struct compact_scratch
    {
        static std::uint32_t constexpr widest_node{ std::max<std::uint32_t>( leaf_node::max_values, inner_node::max_children ) };
        noninitialized_array<Key      , compact_group_size * widest_node             > keys;
        noninitialized_array<node_slot, compact_group_size * inner_node::max_children> children;
    };

    // What a merge moves, and what a node holds of it: a leaf's entries, an
    // inner node's children (its keys follow from those).
    template <typename N> static std::uint32_t compact_count( N const & node ) noexcept
    {
        if constexpr ( std::is_same_v<N, leaf_node> ) return node.num_vals;
        else                                          return node.num_chldrn();
    }
    template <typename N> static constexpr std::uint32_t compact_capacity{ std::is_same_v<N, leaf_node> ? leaf_node::max_values : inner_node::max_children };

    std::uint32_t compact_sweep( compact_scratch & ) noexcept;

    // Scan a parent's children for groups of neighbours that fit in one node
    // fewer, and merge each group found.
    template <typename N>
    std::uint32_t compact_children( inner_node & parent, compact_scratch & scratch ) noexcept
    {
        std::uint32_t  freed{ 0 };
        node_size_type first{ 0 };
        // not num_chldrn(): the root may be down to a single child, and no key
        auto const children{ [ & ] { return static_cast<node_size_type>( parent.num_vals + 1 ); } };
        while ( first + 1 < children() )
        {
            // what the parent can spare (the root: all but one, as it then
            // hands over to that one - see compact_sweep)
            if ( children() <= ( parent.is_root() ? 1U : inner_node::min_children ) )
                break;
            auto           total{ compact_count( node<N>( parent.children()[ first ] ) ) };
            node_size_type group{ 1 };
            bool           fits { false };
            while ( !fits && ( group < compact_group_size ) && ( first + group < children() ) )
            {
                total += compact_count( node<N>( parent.children()[ first + group ] ) );
                ++group;
                fits = ( total <= ( group - 1U ) * compact_capacity<N> );
            }
            if ( fits ) {
                compact_group<N>( parent, first, group, total, scratch );
                ++freed;
                first += group - 1; // past the merged nodes: a later sweep may merge them further
            } else {
                ++first;
            }
        }
        return freed;
    }

    // Merge the 'group' children of 'parent' from 'first' on, which together
    // hold 'total', into all but the last of them, spread evenly, and free the
    // last.  The first keeps its first entry, so its separator - which may lie
    // in any ancestor - holds; every other separator involved is in 'parent'.
    template <typename N>
    void compact_group( inner_node & parent, node_size_type const first, node_size_type const group, std::uint32_t const total, compact_scratch & scratch ) noexcept
    {
        BOOST_ASSUME( group >= 2 && group <= compact_group_size );
        auto const kept{ static_cast<node_size_type>( group - 1 ) };
        BOOST_ASSUME( total <= kept * compact_capacity<N> );
        auto const parent_slot{ slot_of( parent ) };
        std::array<node_slot, compact_group_size> slots;
        std::ranges::copy( parent.children().subspan( first, group ), slots.begin() );
        auto const share{ [ & ]( node_size_type const k ) { return static_cast<node_size_type>( total / kept + ( k < total % kept ) ); } };

        if constexpr ( std::is_same_v<N, leaf_node> )
        {
            auto * gathered{ scratch.keys.data };
            for ( node_size_type g{ 0 }; g < group; ++g )
                gathered = std::ranges::copy( leaf( slots[ g ] ).keys(), gathered ).out;
            Key const * source{ scratch.keys.data };
            for ( node_size_type k{ 0 }; k < kept; ++k )
            {
                auto &     lf   { leaf( slots[ k ] ) };
                auto const count{ share( k ) };
#           if PSI_VM_BT_FRONT_GAP_COMPILED
                if constexpr ( leaf_node::front_gap )
                    set_start( lf, 0 );
#           endif
                lf.num_vals = count;
                std::copy_n( source, count, &lf.key( 0 ) );
                source += count;
                this->mark_dirty( lf, slots[ k ] );
                if ( k )
                    parent.key( first + k - 1 ) = lf.key( 0 );
            }
        }
        else
        {
            // one sequence of children, and of keys - each node's own, with
            // the parent's separator between two neighbours in between
            auto * keys  { scratch.keys    .data };
            auto * chldrn{ scratch.children.data };
            for ( node_size_type g{ 0 }; g < group; ++g )
            {
                auto const & nd{ inner( slots[ g ] ) };
                if ( g )
                    *keys++ = parent.key( first + g - 1 );
                keys   = std::ranges::copy( nd.keys    (), keys   ).out;
                chldrn = std::ranges::copy( nd.children(), chldrn ).out;
            }
            BOOST_ASSUME( static_cast<std::uint32_t>( chldrn - scratch.children.data ) == total );
            std::uint32_t offset{ 0 };
            for ( node_size_type k{ 0 }; k < kept; ++k )
            {
                auto &     nd   { inner( slots[ k ] ) };
                auto const count{ share( k ) };
                nd.num_vals = static_cast<node_size_type>( count - 1 );
                std::copy_n( &scratch.keys.data[ offset ], count - 1, &nd.keys_[ 0 ] );
                for ( node_size_type ch{ 0 }; ch < count; ++ch )
                {
                    auto const ch_slot{ scratch.children.data[ offset + ch ] };
                    nd.children_[ ch ] = ch_slot;
                    // a child that stays where it was is not written
                    auto & child{ node( ch_slot ) };
                    if ( !( child.parent == slots[ k ] ) || ( child.parent_child_idx != ch ) ) {
                        child.parent           = slots[ k ];
                        child.parent_child_idx = static_cast<node_header::child_index_type>( ch );
                        this->mark_dirty( child, ch_slot );
                    }
                }
                this->mark_dirty( nd, slots[ k ] );
                if ( k + 1 < kept )
                    parent.key( first + k ) = scratch.keys.data[ offset + count - 1 ];
                offset += count;
            }
        }

        // the last of the group is empty now: out of the parent, off its level
        // and back to the free list
        auto const emptied{ static_cast<node_size_type>( first + kept ) };
        lshift_entries( parent, static_cast<node_size_type>( emptied - 1 ) );
        lshift_chldrn ( parent, emptied );
        --parent.num_vals;
        this->mark_dirty( parent, parent_slot );
        unlink_and_free_node( node<N>( slots[ kept ] ), node<N>( slots[ kept - 1 ] ) );
    }

    root_node       & root()       noexcept { return as<root_node>( bptree_base::root() ); }
    root_node const & root() const noexcept { return const_cast<bptree_base_wkey &>( *this ).root(); }

    using bptree_base::free;
    void free( leaf_node & leaf ) noexcept { bptree_base::free_leaf( leaf ); }

    using bptree_base::unlink_and_free_node;
    void unlink_and_free_node( leaf_node & leaf, leaf_node & cached_left_sibling ) noexcept { bptree_base::unlink_and_free_leaf( leaf, cached_left_sibling ); }

    template <typename N>
    [[ gnu::sysv_abi ]] static
    void move_entries
    (
        N const & source, node_size_type src_begin, node_size_type src_end,
        N       & target, node_size_type tgt_begin
    ) noexcept;
    [[ gnu::sysv_abi ]]
    void move_chldrn
    (
        inner_node const & source, node_size_type src_begin, node_size_type src_end,
        inner_node       & target, node_size_type tgt_begin
    ) noexcept;

    void insrt_child( inner_node & target, node_size_type const pos, node_slot const child_slot, node_slot const cached_target_slot ) noexcept
    {
        BOOST_ASSUME( cached_target_slot == slot_of( target ) );
        auto & child{ node( child_slot ) };
        target.children()[ pos ] = child_slot;
        child.parent              = cached_target_slot;
        child.parent_child_idx = pos;
        this->mark_dirty( child );
    }
    void insrt_child( inner_node & target, node_size_type const pos, node_slot const child_slot ) noexcept
    {
        insrt_child( target, pos, child_slot, slot_of( target ) );
    }

    void append_and_free( leaf_node & __restrict target, leaf_node & __restrict source ) noexcept
    {
        BOOST_ASSUME( target.num_vals + source.num_vals <= target.max_values );
        if constexpr ( leaf_node::front_gap ) {
            if ( tail_room( target ) < source.num_vals )
                recentre( target );
        }

        std::ranges::move( source.keys(), &target.key( target.num_vals ) );
        target.num_vals += source.num_vals;
        source.num_vals  = 0;
        this->mark_dirty( target );

        // need not hold for nonunique trees&bulk erase underflow
        //verify_min_max( target );
		verify( target );
        unlink_and_free_node( source, target );
        // does not assume that there is nothing right of source (e.g. could be
        // an in-the-middle removal with underflow)
    }

    void merge_right_into_left
    (
        inner_node & __restrict parent,
         leaf_node & __restrict left, leaf_node & __restrict right
    ) noexcept
    {
#   if 0 // need not hold for nonunique trees
        auto constexpr min{ leaf_node::min_values };
        BOOST_ASSUME( right.num_vals >= min - 1 ); BOOST_ASSUME( right.num_vals <= min );
        BOOST_ASSUME( left .num_vals >= min - 1 ); BOOST_ASSUME( left .num_vals <= min );
#   endif
        BOOST_ASSUME( left .right == slot_of( right ) );
        BOOST_ASSUME( right.left  == slot_of( left  ) );
        auto const parent_child_idx{ right.parent_child_idx };
        append_and_free( left, right );
        remove_from_parent( parent, parent_child_idx );
    }

    void merge_right_into_left
    (
        inner_node & __restrict parent,
        inner_node & __restrict left, inner_node & __restrict right
    ) noexcept
    {
        auto constexpr min{ inner_node::min_values };
        BOOST_ASSUME( right.num_vals >= min - 1 ); BOOST_ASSUME( right.num_vals <= min );
        BOOST_ASSUME( left .num_vals >= min - 1 ); BOOST_ASSUME( left .num_vals <= min );

        move_chldrn( right, 0, right.num_chldrn(), left, left.num_chldrn() );
        auto const parent_key_idx{ right.parent_child_idx - 1 };
        auto & separator_key{ parent.key( parent_key_idx ) };
        left.num_vals += 1;
        auto & last_left_key{ left.keys().back() };
        last_left_key = std::move( separator_key );
        std::ranges::move( right.keys(), std::next( &last_left_key ) );
        left.num_vals += right.num_vals;
        this->mark_dirty( left );
        BOOST_ASSUME( left.num_vals >= left.max_values - 1 ); BOOST_ASSUME( left.num_vals <= left.max_values );

        verify_min_max( left );
        remove_from_parent( parent, right.parent_child_idx );
        unlink_and_free_node( right, left );
    }

    static auto copy_n( leaf_node const & lf, node_size_type const offset, node_size_type const count, auto output, auto && proj ) noexcept( std::is_nothrow_invocable_v<decltype( proj ) &, Key const &> )
    {
        if constexpr ( std::is_same_v<std::remove_cvref_t<decltype( proj )>, std::identity> ) {
            return std::copy_n( &lf.key( offset ), count, output );
        } else {
            // std::invoke so any std::invocable projection works (lambdas,
            // function pointers, pointer-to-member, std::reference_wrapper…) —
            // std::transform's third-argument invocation path would only accept
            // plain `proj(x)` forms.
            auto const end{ &lf.key( offset + count ) };
            for ( auto const * p{ &lf.key( offset ) }; p != end; ++p ) {
                *output++ = std::invoke( proj, *p );
            }
            return output;
        }
    }

    static void verify( auto const & node ) noexcept
    {
        //...mrmlj...need not hold for nonunique trees
        //BOOST_ASSERT( std::ranges::adjacent_find( node.keys() ) == node.keys().end() );
        bptree_base::verify( node );
    }

protected:
    [[ gnu::const, gnu::noinline ]]
    static node_slot::value_type node_count_required_for_values( size_type const number_of_values ) noexcept
    {
        if ( number_of_values <= leaf_node::max_values )
            return ( number_of_values != 0 );
        auto const  leaf_count{ static_cast<node_slot::value_type>( divide_up( number_of_values, /*assuming an 'optimistic' reserve, i.e. for bulk insert*/leaf_node::max_values ) ) };
        auto       total_count{ leaf_count };
        auto       current_level_count{ leaf_count };
        auto       depth{ 1 };
        while ( current_level_count > 1 )
        {
            current_level_count = divide_up( current_level_count, inner_node::min_children ); // pessimistic about inner node utilization
            total_count += current_level_count;
            ++depth;
        }
        // +1 since we use a 1-based depth index (instead of a 0-based where -1
        // is used to denote an empty tree)
        auto const minimum_height{ static_cast<std::uint8_t>( 1 + std::ceil( std::log( leaf_count ) / std::log( inner_node::max_children ) ) ) };
        auto const maximum_height{ static_cast<std::uint8_t>( 1 + std::ceil( std::log( leaf_count ) / std::log( inner_node::min_children ) ) ) };
        BOOST_ASSUME( depth >= minimum_height );
        BOOST_ASSUME( depth <= maximum_height );
        [[ maybe_unused ]]
        auto tree_structure_overhead{ total_count - leaf_count };
        return total_count;
    }

private:
    template <typename Proj = std::identity>
    auto flatten( node_slot begin_node, node_slot end_node, std::output_iterator<std::invoke_result_t<Proj &, Key const &>> auto output, Proj proj = {} ) const noexcept( std::is_nothrow_invocable_v<Proj &, Key const &> );
}; // class bptree_base_wkey

////////////////////////////////////////////////////////////////////////////////
// \class bptree_base_wkey::fwd_iterator
////////////////////////////////////////////////////////////////////////////////

template <typename Key, bool leaf_gap>
class [[ clang::trivial_abi, gsl::Pointer ]] bptree_base_wkey<Key, leaf_gap>::fwd_iterator
    :
    public base_iterator,
    public iter_impl<fwd_iterator, std::bidirectional_iterator_tag>
{
private:
    using impl = iter_impl<fwd_iterator, std::bidirectional_iterator_tag>;

    using base_iterator::base_iterator;

public:
    constexpr fwd_iterator() noexcept = default;

    Key & operator*() const noexcept
    {
        auto & leaf{ static_cast<leaf_node &>( node() ) };
        BOOST_ASSUME( pos_.value_offset < leaf.num_vals );
        return leaf.key( pos_.value_offset );
    }

    std::span<Key const> get_contiguous_span_and_move_to_next_node() noexcept
    {
        auto & leaf{ static_cast<leaf_node &>( node() ) };
        BOOST_ASSUME( pos_.value_offset < leaf.num_vals );
        std::span<Key const> const span{ &leaf.key( pos_.value_offset ), leaf.num_vals - pos_.value_offset };
        if ( leaf.right ) [[ likely ]]
        {
            pos_.node         = leaf.right;
            pos_.value_offset = 0;
        }
        return span;
    }

    constexpr fwd_iterator & operator++() noexcept { return static_cast<fwd_iterator &>( base_iterator::operator++() ); }
    constexpr fwd_iterator & operator--() noexcept { return static_cast<fwd_iterator &>( base_iterator::operator--() ); }
    using impl::operator++;
    using impl::operator--;
}; // class fwd_iterator

////////////////////////////////////////////////////////////////////////////////
// \class bptree_base_wkey::ra_iterator
////////////////////////////////////////////////////////////////////////////////

template <typename Key, bool leaf_gap>
class [[ clang::trivial_abi, gsl::Pointer ]] bptree_base_wkey<Key, leaf_gap>::ra_iterator
    :
    public base_random_access_iterator,
    public iter_impl<ra_iterator, std::random_access_iterator_tag>
{
private: friend class bptree_base_wkey<Key, leaf_gap>;
    using base = base_random_access_iterator;
    using base::base;

    leaf_node & node() const noexcept { return static_cast<leaf_node &>( base::node() ); }

public:
    constexpr ra_iterator() noexcept = default;

    // TODO deduplicate this w/ fwd_iterator
    Key & operator*() const noexcept
    {
        auto & leaf{ node() };
        BOOST_ASSUME( pos_.value_offset < leaf.num_vals );
        return leaf.key( pos_.value_offset );
    }

    std::span<Key const> get_contiguous_span_and_move_to_next_node() noexcept
    {
        auto & leaf{ static_cast<leaf_node &>( node() ) };
        BOOST_ASSUME( pos_.value_offset < leaf.num_vals );
        std::span<Key const> const span{ &leaf.key( pos_.value_offset ), leaf.num_vals - pos_.value_offset };
        index_            += span.size();
        pos_.node          = leaf.right;
        pos_.value_offset  = 0;
        return span;
    }

    ra_iterator   operator+ ( difference_type const n ) const noexcept { return static_cast<ra_iterator &&>( base::operator+ (  n ) ); }
    ra_iterator & operator+=( difference_type const n )       noexcept { return static_cast<ra_iterator & >( base::operator+=(  n ) ); }
    ra_iterator   operator- ( difference_type const n ) const noexcept { return static_cast<ra_iterator &&>( base::operator+ ( -n ) ); }
    using base::operator-;

    ra_iterator & operator++(   ) noexcept { return static_cast<ra_iterator & >( base::operator++( ) ); }
    ra_iterator   operator++(int) noexcept { return static_cast<ra_iterator &&>( base::operator++(0) ); }
    ra_iterator & operator--(   ) noexcept { return static_cast<ra_iterator & >( base::operator--( ) ); }
    ra_iterator   operator--(int) noexcept { return static_cast<ra_iterator &&>( base::operator--(0) ); }

    friend constexpr auto operator<=>( ra_iterator const & left, ra_iterator const & right ) noexcept { return static_cast<base const &>( left ) <=> static_cast<base const &>( right ); }
    friend constexpr bool operator== ( ra_iterator const & left, ra_iterator const & right ) noexcept { return static_cast<base const &>( left ) ==  static_cast<base const &>( right ); }

    operator fwd_iterator() const noexcept { return static_cast<fwd_iterator const &>( static_cast<base_iterator const &>( *this ) ); }
}; // class ra_iterator


template <typename Key, bool leaf_gap>
class [[ clang::trivial_abi ]] bptree_base_wkey<Key, leaf_gap>::ra_full_node_iterator
    // Not using stl_interfaces because Clang 19.1.6 under OSX keeps using the
    // stl_interfaces implementations/wrappers for equality operators (even
    // though proper class specific ones are provided - as members, friends,
    // plain globals, nothing helps) which in turn produce UBSan noise.
    //:public iter_impl<ra_full_node_iterator, std::random_access_iterator_tag>
{
public:
    using iterator_category = std::random_access_iterator_tag;
    using iterator_concept  = std::random_access_iterator_tag;
    using value_type        = Key;
    using reference         = Key &;
    using pointer           = Key *;

    // Have to provide default construction in order to model
    // std::random_access_iterator (yet at the same time do not want to in order
    // to be able to omit the check in the assignment operator as is required
    // for base_iterator).
    constexpr ra_full_node_iterator() noexcept { std::unreachable(); }
    constexpr ra_full_node_iterator( leaf_node * const leaves[], size_type const value_index ) noexcept
        : leaves_{ leaves }, value_index_{ value_index } { refresh_cache(); }
    ra_full_node_iterator( ra_full_node_iterator const & ) = default;

    reference operator*() const noexcept
    {
        static_assert( std::random_access_iterator<ra_full_node_iterator> );
        // Lazy leaf load: refresh_cache() and operator++ leaf-crossing set
        // cached_keys_ to nullptr because the iterator position may be end()
        // (cached_node_index_ == leaf_count, i.e. one-past-last — reading
        // leaves_[cached_node_index_] would be OOB).  By the time we get here
        // the caller is actually dereferencing, so the position is valid and
        // the load is safe.  On the hot steady-state path the branch is not
        // taken (cached_keys_ was filled by a prior deref or by operator--).
        if ( !cached_keys_ ) [[ unlikely ]] {
            cached_keys_ = &leaves_[ cached_node_index_ ]->key( 0 );
        }
        BOOST_ASSUME( cached_offset_ < leaf_node::max_values );
        return cached_keys_[ cached_offset_ ];
    }
    reference operator[]( difference_type const n ) const noexcept { return *(*(this) + n); }

    PSI_WARNING_DISABLE_PUSH()
    PSI_WARNING_GCC_OR_CLANG_DISABLE( -Wsign-conversion )
    ra_full_node_iterator   operator+ ( difference_type const n ) const noexcept { return { leaves_, value_index_ + n }; }
    ra_full_node_iterator & operator+=( difference_type const n )       noexcept { value_index_ += n; refresh_cache(); return *this; }
    ra_full_node_iterator   operator- ( difference_type const n ) const noexcept { return { leaves_, value_index_ - n }; }
    ra_full_node_iterator & operator-=( difference_type const n )       noexcept { value_index_ -= n; refresh_cache(); return *this; }
    PSI_WARNING_DISABLE_POP()
    friend ra_full_node_iterator operator+( difference_type const n, ra_full_node_iterator const iter ) noexcept { return iter + n; }

    ra_full_node_iterator & operator++() noexcept
    {
        ++value_index_;
        if ( ++cached_offset_ == leaf_node::max_values ) [[ unlikely ]] {
            ++cached_node_index_;
            // Do not read leaves_[cached_node_index_] here: the ++ may have
            // advanced to end() (cached_node_index_ == leaf_count), in which
            // case that slot is OOB.  operator* reloads lazily when (and if)
            // the caller actually dereferences.
            cached_keys_   = nullptr;
            cached_offset_ = 0;
        }
        return *this;
    }
    ra_full_node_iterator operator++(int) noexcept { auto const tmp{ *this }; ++*this; return tmp; }
    ra_full_node_iterator & operator--() noexcept
    {
        --value_index_;
        if ( cached_offset_ == 0 ) [[ unlikely ]] {
            --cached_node_index_;
            cached_keys_   = &leaves_[ cached_node_index_ ]->key( 0 );
            cached_offset_ = leaf_node::max_values - 1;
        } else {
            --cached_offset_;
        }
        return *this;
    }
    ra_full_node_iterator operator--(int) noexcept { auto const tmp{ *this }; --*this; return tmp; }

    [[ gnu::const ]] constexpr auto            operator<=>( this ra_full_node_iterator const self, ra_full_node_iterator const other ) noexcept { BOOST_ASSUME( self.leaves_ == other.leaves_ ); return self.value_index_ <=> other.value_index_; }
    [[ gnu::const ]] constexpr bool            operator== ( this ra_full_node_iterator const self, ra_full_node_iterator const other ) noexcept { BOOST_ASSUME( self.leaves_ == other.leaves_ ); return self.value_index_ ==  other.value_index_; }
    [[ gnu::const ]] constexpr difference_type operator-  ( this ra_full_node_iterator const self, ra_full_node_iterator const other ) noexcept { BOOST_ASSUME( self.leaves_ == other.leaves_ ); return static_cast<difference_type>( self.value_index_ - other.value_index_ ); }

    ra_full_node_iterator & operator=( ra_full_node_iterator const & other ) noexcept
    {
        BOOST_ASSUME( this->leaves_ == other.leaves_ );
        this->value_index_       = other.value_index_;
        this->cached_keys_       = other.cached_keys_;
        this->cached_node_index_ = other.cached_node_index_;
        this->cached_offset_     = other.cached_offset_;
        return *this;
    }

private:
    constexpr void refresh_cache() noexcept
    {
        cached_node_index_ = static_cast<std::uint32_t >( value_index_ / leaf_node::max_values );
        cached_offset_     = static_cast<node_size_type>( value_index_ % leaf_node::max_values );
        // Do not eager-load leaves_[cached_node_index_] here: the constructor
        // (and operator+=/-=) may be forming the end() position, where
        // cached_node_index_ == leaf_count (one-past-last) and the read would
        // be OOB.  operator* fills cached_keys_ lazily on first actual deref.
        cached_keys_       = nullptr;
    }

    leaf_node * const * const leaves_           {};
    size_type                 value_index_      {};
    // Cache (lazily synchronized with value_index_): avoids per-deref div/mod
    // by non-power-of-2 max_values.  Updated on ++/-- via cheap inc/dec + rare
    // leaf crossing; rebuilt from scratch on +=n / -=n.  cached_keys_ is the
    // cached leaf's first live entry - so a dereference is one indexed load,
    // not a reload of where the leaf's entries start - and nullptr when the
    // cached (node_index, offset) may be past-the-end; operator* fills it on
    // demand.
    mutable Key *             cached_keys_      {};
    std::uint32_t             cached_node_index_{};
    node_size_type            cached_offset_    {};
}; // class ra_full_node_iterator


////////////////////////////////////////////////////////////////////////////////
// \class bptree_base_wkey::leaf_iterator
////////////////////////////////////////////////////////////////////////////////
// Bidirectional iterator over the doubly-linked list of leaf nodes: dereferences
// to std::span<Key const> of the leaf's keys.  Enables two-level loops that
// skip the per-step pos_ bookkeeping inside fwd_iterator.
template <typename Key, bool leaf_gap>
class [[ clang::trivial_abi, gsl::Pointer ]] bptree_base_wkey<Key, leaf_gap>::leaf_iterator
{
public:
    using iterator_category = std::bidirectional_iterator_tag;
    using iterator_concept  = std::bidirectional_iterator_tag;
    using value_type        = std::span<Key const>;
    using reference         = std::span<Key const>;
    using difference_type   = std::ptrdiff_t;
    using pointer           = void;

    constexpr leaf_iterator() noexcept = default;
    constexpr leaf_iterator( bptree_base_wkey const & tree, leaf_node const * const lf ) noexcept
        : p_leaf_{ lf }, p_tree_{ &tree } {}

    [[ gnu::pure ]]
    std::span<Key const> operator*() const noexcept
    {
        BOOST_ASSUME( p_leaf_ );
        BOOST_ASSUME( p_leaf_->num_vals <= leaf_node::max_values );
        return p_leaf_->keys();
    }

    leaf_iterator & operator++() noexcept
    {
        BOOST_ASSUME( p_leaf_ );
        p_leaf_ = BOOST_LIKELY( bool( p_leaf_->right ) ) ? &p_tree_->leaf( p_leaf_->right ) : nullptr;
        return *this;
    }
    leaf_iterator operator++( int ) noexcept { auto const tmp{ *this }; ++*this; return tmp; }

    // Decrementing end() yields the last leaf; decrementing begin() is
    // undefined (matches std::bidirectional_iterator contract).
    leaf_iterator & operator--() noexcept
    {
        if ( !p_leaf_ ) [[ unlikely ]] { // end -> last leaf
            BOOST_ASSUME( !p_tree_->empty() );
            p_leaf_ = &p_tree_->leaf( p_tree_->hdr().last_leaf_ );
        } else {
            BOOST_ASSUME( bool( p_leaf_->left ) );
            p_leaf_ = &p_tree_->leaf( p_leaf_->left );
        }
        return *this;
    }
    leaf_iterator operator--( int ) noexcept { auto const tmp{ *this }; --*this; return tmp; }

    // Order by the leaf's first key, i.e. by sequence/iteration order.  end()
    // (null p_leaf_) sorts after every real leaf.  Weak ordering because in a
    // non-unique tree two distinct leaves may share the same first key and
    // therefore compare equivalent here -- operator== (defaulted pointer
    // compare) still distinguishes them.  Raw-pointer ordering on p_leaf_
    // would be stable but meaningless (allocation order), so it's not exposed.
    [[ gnu::pure ]] friend std::weak_ordering operator<=>( leaf_iterator const & lhs, leaf_iterator const & rhs ) noexcept
    {
        BOOST_ASSUME( lhs.p_tree_ == rhs.p_tree_ );
        if ( !lhs.p_leaf_ ) return rhs.p_leaf_ ? std::weak_ordering::greater : std::weak_ordering::equivalent;
        if ( !rhs.p_leaf_ ) return std::weak_ordering::less;
        BOOST_ASSUME( lhs.p_leaf_->num_vals > 0 );
        BOOST_ASSUME( rhs.p_leaf_->num_vals > 0 );
        return lhs.p_leaf_->key( 0 ) <=> rhs.p_leaf_->key( 0 );
    }
    [[ gnu::pure ]] friend bool operator==( leaf_iterator const & lhs, leaf_iterator const & rhs ) noexcept { BOOST_ASSUME( lhs.p_tree_ == rhs.p_tree_ ); return lhs.p_leaf_ == rhs.p_leaf_; }

private:
    leaf_node        const * __restrict p_leaf_{};
    bptree_base_wkey const * __restrict p_tree_{};
}; // class leaf_iterator

template <typename Key, bool leaf_gap>
typename bptree_base_wkey<Key, leaf_gap>::leaf_iterator
bptree_base_wkey<Key, leaf_gap>::node_begin() const noexcept
{
    return { *this, empty() ? nullptr : &leaf( first_leaf() ) };
}

template <typename Key, bool leaf_gap>
typename bptree_base_wkey<Key, leaf_gap>::leaf_iterator
bptree_base_wkey<Key, leaf_gap>::node_end() const noexcept
{
    return { *this, nullptr };
}


template <typename Key, bool leaf_gap>
typename
bptree_base_wkey<Key, leaf_gap>::const_iterator
bptree_base_wkey<Key, leaf_gap>::erase( const_iterator const iter ) noexcept
{
    auto const [node, key_offset]{ iter.base().pos() };
    auto & lf{ leaf( node ) };
    if ( key_offset == 0 ) [[ unlikely ]] {
        static_assert( leaf_node::min_values > 1 ); // makes this simpler to handle: we can assume that lf.key( 1 ) exists, TODO reconsider the nonunique case
        update_separator( lf, lf.key( 1 ) );
    }
    return make_iter( erase( lf, key_offset ) );
}

template <typename Key, bool leaf_gap>
typename
bptree_base_wkey<Key, leaf_gap>::const_iterator
bptree_base_wkey<Key, leaf_gap>::erase( const_iterator const first, const_iterator const last ) noexcept
{
    auto const end_pos{ last.base().pos() };
    auto       pos    { first.base().pos() };
    if ( pos == end_pos ) [[ unlikely ]]
        return last;

    auto const free_nodes_before{ hdr().free_node_count_ };
    size_type erased_count{ 0 };
    auto const erase_values{ [ & ]( leaf_node & node, node_size_type const offset, node_size_type const count ) noexcept {
        shift_entries_left( node, offset, node.num_vals, count );
        node.num_vals -= count;
        this->mark_dirty( node );
        erased_count += count;
    } };

    // The starting leaf, when the range starts inside it, keeps its values
    // before the range (it is the only leaf which can be partially erased at
    // its end).
    bool const     within_one_leaf{ pos.node == end_pos.node };
    leaf_node *    p_start        { nullptr };
    node_size_type start_kept     { 0 };
    if ( pos.value_offset != 0 )
    {
        auto & node{ leaf( pos.node ) };
        start_kept = pos.value_offset;
        erase_values( node, start_kept, static_cast<node_size_type>( ( within_one_leaf ? end_pos.value_offset : node.num_vals ) - start_kept ) );
        p_start = &node;
        pos     = { node.right, 0 };
    }

    // Then the leaves the range covers entirely, freed a whole leaf at a time,
    // and the leaf in which it ends (which loses its values before the end).
    leaf_node * p_end{ nullptr }; // the leaf following the range (if any)
    if ( !p_start || !within_one_leaf )
    {
        bool separator_stale{ false };
        for ( ; ; )
        {
            if ( pos == end_pos ) { // the range ends at the start of a leaf
                p_end = &leaf( pos.node );
                break;
            }
            auto & node{ leaf( pos.node ) };
            if ( ( pos.node == end_pos.node ) && ( end_pos.value_offset < node.num_vals ) ) {
                if constexpr ( leaf_node::front_gap ) {
                    // the values before the end become gap (when it can hold them)
                    drop_front( node, end_pos.value_offset );
                    this->mark_dirty( node );
                    erased_count += end_pos.value_offset;
                } else {
                    erase_values( node, 0, end_pos.value_offset );
                }
                p_end           = &node;
                separator_stale = true;
                break;
            }
            // the entire leaf
            erased_count += node.num_vals;
            auto const next{ node.right };
            if ( node.is_root() ) [[ unlikely ]] { // the range was the whole tree
                this->free_root_leaf( node );
                break;
            }
            // (also the leftmost leaf - whose right sibling then becomes the
            // leftmost)
            this->remove_from_parent  ( node );
            this->unlink_and_free_leaf( node );
            separator_stale = true;
            if ( !next ) // the range ended at end()
                break;
            pos = { next, 0 };
        }
        // Freeing whole leaves can leave (only) the separator before the
        // following leaf out of date - and underflow handling relies on exact
        // separators.
        if ( p_end && separator_stale )
            this->update_separator( *p_end );
    }

    // Underflow of the (live) partially erased leaves: the end one first, the
    // starting one last - so that the latter can locate the value following
    // the range, as its surviving values are immediately followed by it.
    iter_pos result;
    if ( p_end )
        result = check_and_handle_bulk_erase_underflow( *p_end );
    if ( p_start )
    {
        result = check_and_handle_bulk_erase_underflow( *p_start );
        result.value_offset += start_kept;
        for ( ; ; ) {
            auto const & node{ leaf( result.node ) };
            if ( ( result.value_offset < node.num_vals ) || !node.right )
                break;
            result = { node.right, static_cast<node_size_type>( result.value_offset - node.num_vals ) };
        }
    }
    else if ( !p_end ) // erased through the end
        result = this->end_pos();

    this->hdr().size_ -= erased_count;
    this->note_bulk_free( free_nodes_before ); // (releases only free nodes: 'result' stays valid)
    return make_iter( result );
}

// Depth first through the children - which every tree has, however it was
// built - children before their parent, leaving the parent to be read until it
// is freed itself.
template <typename Key, bool leaf_gap>
void bptree_base_wkey<Key, leaf_gap>::free_subtree( node_slot const slot, depth_t const levels_below ) noexcept
{
    if ( levels_below )
    {
        for ( auto const child : inner( slot ).children() )
            free_subtree( child, static_cast<depth_t>( levels_below - 1 ) );
    }
    auto & node{ static_cast<node_header &>( this->node( slot ) ) };
    node.left = node.right = {}; // free() wants no sibling still linking to it
    bptree_base::free( node );
}

template <typename Key, bool leaf_gap>
void bptree_base_wkey<Key, leaf_gap>::erase_all() noexcept
{
    if ( this->empty() )
        return;
    auto & hdr{ this->hdr() };
    auto const free_nodes_before{ hdr.free_node_count_ };
    auto const depth            { hdr.depth_ };
    auto const root             { hdr.root_  };
    // The header first: free() expects the nodes it is given to be neither the
    // first nor the last leaf.
    hdr.root_  = hdr.first_leaf_ = hdr.last_leaf_ = {};
    hdr.depth_ = 0;
    hdr.size_  = 0;
    free_subtree( root, static_cast<depth_t>( depth - 1 ) );
    this->note_bulk_free( free_nodes_before );
}

template <typename Key, bool leaf_gap>
template <typename Proj>
auto bptree_base_wkey<Key, leaf_gap>::flatten( node_slot const begin_node, node_slot const end_node, std::output_iterator<std::invoke_result_t<Proj &, Key const &>> auto output, Proj proj ) const noexcept( std::is_nothrow_invocable_v<Proj &, Key const &> ) {
    auto node{ begin_node };
    do {
        auto const & lf{ leaf( node ) };
        output = copy_n( lf, 0, lf.num_vals, output, proj );
        node   = lf.right;
    } while ( node != end_node );
    return output;
}

template <typename Key, bool leaf_gap>
template <typename Proj>
auto bptree_base_wkey<Key, leaf_gap>::flatten( std::output_iterator<std::invoke_result_t<Proj &, Key const &>> auto const output, size_type const available_space, Proj proj ) const noexcept( std::is_nothrow_invocable_v<Proj &, Key const &> ) {
    BOOST_VERIFY( available_space >= this->size() );
    if ( empty() ) [[ unlikely ]]
        return output;
    BOOST_ASSERT( !leaf( hdr().last_leaf_ ).right ); // broken last_leaf (should have null-right sibling)
    return flatten( first_leaf(), {}, output, std::move( proj ) );
}

template <typename Key, bool leaf_gap>
template <typename Proj>
auto bptree_base_wkey<Key, leaf_gap>::flatten( const_iterator const begin, const_iterator const end, std::output_iterator<std::invoke_result_t<Proj &, Key const &>> auto output, size_type available_space, Proj proj ) const noexcept( std::is_nothrow_invocable_v<Proj &, Key const &> ) {
    BOOST_ASSERT( available_space >= static_cast<std::size_t>( std::distance( begin, end ) ) );
    auto const   end_pos{   end.base().pos() };
    auto       start_pos{ begin.base().pos() };
    if ( start_pos.value_offset ) // handle leading partial node
    {
        auto const & lf{ leaf( start_pos.node ) };
        BOOST_ASSUME( start_pos.value_offset <= lf.num_vals );
        if ( start_pos.value_offset == lf.num_vals ) {
            BOOST_ASSUME( start_pos == end_pos );
        }
        auto const start_node_is_end_node{ start_pos.node == end_pos.node };
        node_header::size_type const copy_end { start_node_is_end_node ? end_pos.value_offset : static_cast<node_header::size_type>( lf.num_vals ) };
        node_header::size_type const copy_size( copy_end - start_pos.value_offset );
        BOOST_ASSUME( copy_size <= available_space );
        output = copy_n( lf, start_pos.value_offset, copy_size, output, proj );
        if ( copy_size == available_space ) { // single (partial) node data
            // not simply testing start_node_is_end_node as it does not cover
            // the edge case of where start_pos is the last value of a node and
            // end_pos is the very first value of the next node
            return output;
        }
        BOOST_ASSUME( copy_size < available_space );
        available_space        -= copy_size;
        start_pos.value_offset += copy_size;
        BOOST_ASSUME( start_pos.value_offset == lf.num_vals );
        start_pos = { lf.right, 0 };
    }

    if ( start_pos.node != end_pos.node ) {
        output = flatten( start_pos.node, end_pos.node, output, proj );
    }

    if ( end_pos.node ) // handle trailing partial node
    {
        auto const & lf{ leaf( end_pos.node ) };
        output = copy_n( lf, 0, end_pos.value_offset, output, proj );
    }

    return output;
}

template <typename Key, bool leaf_gap>
template <typename N> [[ gnu::sysv_abi ]]
void bptree_base_wkey<Key, leaf_gap>::move_entries
(
    N const & source, node_size_type const src_begin, node_size_type const src_end,
    N       & target, node_size_type const tgt_begin
) noexcept
{
    BOOST_ASSUME( &source != &target ); // otherwise could require move_backwards or shift_*
    BOOST_ASSUME( src_begin <= src_end );
    BOOST_ASSUME( ( src_end - src_begin ) <= N::max_values );
    BOOST_ASSUME( tgt_begin < N::max_values );
    std::uninitialized_move( &source.key( src_begin ), &source.key( src_end ), &target.key( tgt_begin ) );
    if constexpr ( has_mapped_values<N> )
        std::uninitialized_move( &source.values[ source.live_start() + src_begin ], &source.values[ source.live_start() + src_end ], &target.values[ target.live_start() + tgt_begin ] );
}
template <typename Key, bool leaf_gap> [[ gnu::noinline, gnu::sysv_abi ]]
void bptree_base_wkey<Key, leaf_gap>::move_chldrn
(
    inner_node const & source, node_size_type const src_begin, node_size_type const src_end,
    inner_node       & target, node_size_type const tgt_begin
) noexcept
{
    BOOST_ASSUME( &source != &target ); // otherwise could require move_backwards or shift_*
    BOOST_ASSUME( src_begin <= src_end );
    auto const count{ static_cast<node_size_type>( src_end - src_begin ) };
    BOOST_ASSUME( count     <= inner_node::min_children + 1 );
    BOOST_ASSUME( tgt_begin <  inner_node::max_children     );
    auto const src_chldrn{ &source.children_[ src_begin ] };

    auto const target_slot{ slot_of( target ) };
    for ( node_size_type ch_idx{ 0 }; ch_idx < count; ++ch_idx )
    {
        auto & ch_slot{ src_chldrn[ ch_idx ] };
        auto & child  { node( ch_slot ) };
        target.children_[ tgt_begin + ch_idx ] = std::move( ch_slot );
        child.parent                          = target_slot;
        child.parent_child_idx           = tgt_begin + ch_idx;
        this->mark_dirty( child );
    }
}

template <typename Key, bool leaf_gap>
std::uint32_t bptree_base_wkey<Key, leaf_gap>::compact()
{
    std::uint32_t freed{ 0 };
    if ( has_attached_storage() && ( hdr().depth_ > 1 ) )
    {
        compact_scratch scratch;
        for ( ;; )
        {
            auto const swept{ compact_sweep( scratch ) };
            if ( !swept )
                break;
            freed += swept;
        }
    }
    release_free_nodes();
    return freed;
}

// One pass over every level, bottom-up: the children of each node of a level
// are merged before those of the level above, whose children they are.
template <typename Key, bool leaf_gap>
std::uint32_t bptree_base_wkey<Key, leaf_gap>::compact_sweep( compact_scratch & scratch ) noexcept
{
    std::uint32_t freed{ 0 };
    int const depth{ hdr().depth_ };
    for ( auto level{ depth - 2 }; level >= 0; --level ) // the level of the parents
    {
        auto parent_slot{ hdr().root_ };
        for ( auto l{ 0 }; l < level; ++l )
            parent_slot = inner( parent_slot ).children().front();
        auto const children_are_leaves{ level == depth - 2 };
        for ( ; parent_slot; parent_slot = inner( parent_slot ).right )
        {
            auto & parent{ inner( parent_slot ) };
            freed += children_are_leaves
                ? compact_children< leaf_node>( parent, scratch )
                : compact_children<inner_node>( parent, scratch );
        }
    }
    // a root left with a single child hands over to it
    while ( ( hdr().depth_ > 1 ) && ( root().num_vals == 0 ) )
    {
        auto & hdr     { this->hdr() };
        auto & old_root{ root() };
        hdr.root_ = old_root.children_[ 0 ];
        auto & new_root{ bptree_base::node<node_header>( hdr.root_ ) };
        new_root.parent           = {};
        new_root.parent_child_idx = 0;
        this->mark_dirty( new_root, hdr.root_ );
        --hdr.depth_;
        bptree_base::free( old_root );
        ++freed;
    }
    return freed;
}

PSI_WARNING_DISABLE_POP()

//------------------------------------------------------------------------------
} // namespace psi::vm
//------------------------------------------------------------------------------
