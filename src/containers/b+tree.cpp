#include <psi/vm/containers/b+tree.hpp>

#include <cstring> // memcmp, memcpy
#include <span>
//------------------------------------------------------------------------------
namespace psi::vm
{
//------------------------------------------------------------------------------

// https://en.wikipedia.org/wiki/B-tree
// https://en.wikipedia.org/wiki/B%2B_tree
// https://opendsa-server.cs.vt.edu/ODSA/Books/CS3/html/BTree.html
// http://www.cburch.com/cs/340/reading/btree/index.html
// https://www.programiz.com/dsa/b-plus-tree
// https://courses.cs.washington.edu/courses/cse332/23su/lectures/9_B_Trees.pdf (version, as this impl, which has different key counts in inner vs leaf nodes)
// https://www.geeksforgeeks.org/b-trees-implementation-in-c
// https://flatcap.github.io/linux-ntfs/ntfs/concepts/tree/index.html
// https://benjamincongdon.me/blog/2021/08/17/B-Trees-More-Than-I-Thought-Id-Want-to-Know
// https://web.archive.org/web/20190126073810/http://supertech.csail.mit.edu/cacheObliviousBTree.html
// https://www.researchgate.net/publication/220225482_Cache-Oblivious_Databases_Limitations_and_Opportunities
// https://www.postgresql.org/docs/current/btree.html
// https://www.scylladb.com/2021/11/23/the-taming-of-the-b-trees
// https://www.scattered-thoughts.net/writing/smolderingly-fast-btrees
// B+tree vs LSM-tree https://www.usenix.org/conference/fast22/presentation/qiao
// Data Structure Visualizations https://www.cs.usfca.edu/~galles/visualization/Algorithms.html
// Griffin: Fast Transactional Database Index with Hash and B+-Tree https://ieeexplore.ieee.org/abstract/document/10678674
// Restructuring the concurrent B+-tree with non-blocked search operations https://www.sciencedirect.com/science/article/abs/pii/S002002550200261X
// Cache-Friendly Search Trees https://arxiv.org/pdf/1907.01631
// ZBTree: A Fast and Scalable B+-Tree for Persistent Memory https://ieeexplore.ieee.org/document/10638243

// https://abseil.io/about/design/btree
// https://github.com/tlx/tlx/tree/master/tlx/container
// https://github.com/jeffplaisance/BppTree
// https://github.com/postgres/postgres/blob/master/src/backend/access/nbtree/README
// https://github.com/scylladb/scylladb/blob/master/utils/intrusive_btree.hh
// https://github.com/malbrain/Btree-source-code

// https://en.wikipedia.org/wiki/Judy_array

bptree_base::bptree_base() noexcept = default;

void bptree_base::clear() noexcept
{
    nodes_.clear();
    dirty_.reset( 0 );
    released_.clear();
    freed_in_bulk_ = 0;
    update_cached_pointers(); // required for targets which cannot downsize mappings but have to unmap-remap (e.g. Windows)
    hdr() = {};
}

[[ gnu::pure ]]
std::span<std::byte>
bptree_base::user_header_data() noexcept { return header_data().second; }

[[ gnu::pure ]]
bptree_base::header &
bptree_base::get_hdr() noexcept { return *header_data().first; }

[[ gnu::pure, gnu::hot ]]
bptree_base::header &
bptree_base::hdr() noexcept
{
    BOOST_ASSUME( p_hdr_ == &get_hdr() );
    return *p_hdr_;
}

// Every lookup and insertion descent is a chain of dependent loads, one per
// level, into nodes scattered across the whole pool: with 4 KiB pages nearly
// every one of those also misses the TLB once the pool outgrows its reach, so
// a walk bound by those loads pays a page walk per level on top of the cache
// miss, and huge pages (512x fewer translations) take most of that away. A
// comparator that loads each key from elsewhere (an index of rows) spends the
// descent on those loads instead, and gains nothing measurable - so huge pages
// are the caller's request (doc/huge_pages.md). They are asked for before the
// pool is first touched (constructing the initial capacity writes every
// node): advice given after that leaves the whole initial capacity in small
// pages. A memfd backed (map_cow_memory()) pool gets them where shmem_enabled
// lets madvise() ask; its COW clones never do (a clone's writes copy into small
// pages whatever the advice). map_file() does not ask: a huge folio would make
// every sparse node update dirty, and the next flush write, 2 MiB of the file.
bptree_base::storage_result
bptree_base::map_memory( std::uint32_t const initial_capacity_as_number_of_nodes, header_info const hdr_info, huge_pages const huge ) noexcept
{
    auto success{ nodes_.map_memory( initial_capacity_as_number_of_nodes, hdr_info.add_header<header>(), value_init, huge )() };
    if ( success )
        init_fresh_pool( initial_capacity_as_number_of_nodes );
    return success;
}

bptree_base::storage_result
bptree_base::map_cow_memory( std::uint32_t const initial_capacity_as_number_of_nodes, header_info const hdr_info, huge_pages const huge ) noexcept
{
    auto success{ nodes_.map_cow_memory( initial_capacity_as_number_of_nodes, hdr_info.add_header<header>(), value_init, huge )() };
    if ( success )
        init_fresh_pool( initial_capacity_as_number_of_nodes );
    return success;
}

void bptree_base::init_fresh_pool( std::uint32_t const initial_capacity_as_number_of_nodes ) noexcept
{
    update_cached_pointers();
    hdr() = {};
    released_.clear();
    freed_in_bulk_ = 0;
    cow_group_.leave(); // fresh storage: no clone maps it
    if ( initial_capacity_as_number_of_nodes ) {
        dirty_.reset( nodes_.size() ); // sized before anything can mark
        assign_nodes_to_free_pool( 0 );
        // assign_nodes_to_free_pool() threads the pool through free(),
        // which marks every node it writes.  Here those marks mean nothing:
        // the tree has just been created, so there is no target a COW clone
        // of it could owe those nodes to, and the storage already holds
        // what they say.
        dirty_.clear();
    }
}

PSI_COLD
void bptree_base::reserve_additional( node_slot::value_type additional_nodes )
{
    // the callers walk the free list itself, so released nodes go back on it
    if ( additional_nodes > hdr().free_node_count_ )
        reclaim_released( additional_nodes - hdr().free_node_count_ );
    auto const preallocated_count{ hdr().free_node_count_ };
    additional_nodes -= std::min( preallocated_count, additional_nodes );
    auto const current_size{ nodes_.size() };
    nodes_.grow_by( additional_nodes, value_init );
    update_cached_pointers();
    assign_nodes_to_free_pool( current_size );
}
PSI_COLD
void bptree_base::reserve( node_slot::value_type new_capacity_in_number_of_nodes )
{
    if ( new_capacity_in_number_of_nodes <= nodes_.capacity() )
        return;
    auto const current_size{ nodes_.size() };
    nodes_.grow_to( new_capacity_in_number_of_nodes, value_init );
    update_cached_pointers();
    assign_nodes_to_free_pool( current_size );
}
PSI_COLD
void bptree_base::assign_nodes_to_free_pool( node_slot::value_type const starting_node ) noexcept
{
    for ( auto & n : std::views::reverse( std::span( nodes_.data(), nodes_.size() ).subspan( starting_node ) ) )
        free( n );
}

bptree_base::node_slot::value_type bptree_base::used_number_of_nodes() const noexcept
{
    return nodes_.size() - hdr().free_node_count_ - nodes_released();
}

std::uint32_t bptree_base::nodes_used    () const noexcept { return used_number_of_nodes(); }
std::uint32_t bptree_base::nodes_reserved() const noexcept { return static_cast<std::uint32_t>( nodes_.size() ); }
//--- dirty_node_set -----------------------------------------------------------
// All of it lives here rather than in the header: the build is LTO'd, so the
// marking path still inlines, and the class does not have to be read to use the
// tree.
void dirty_node_set::reset( std::size_t const nodes )
{
    words_.clear();
    words_.resize( ( nodes + word_bits - 1 ) / word_bits, word_t{ 0 } );
}
void dirty_node_set::grow( std::size_t const nodes )
{
    words_.resize( ( nodes + word_bits - 1 ) / word_bits, word_t{ 0 } );
}
void dirty_node_set::clear() noexcept
{
    std::ranges::fill( words_, word_t{ 0 } );
}
void dirty_node_set::set( std::uint32_t const node ) noexcept
{
    auto const word{ node / word_bits };
    BOOST_ASSUME( word < words_.size() );
    words_[ word ] |= word_t{ 1 } << ( node % word_bits );
}
void dirty_node_set::unset( std::uint32_t const node ) noexcept
{
    auto const word{ node / word_bits };
    if ( word < words_.size() ) [[ likely ]]
        words_[ word ] &= ~( word_t{ 1 } << ( node % word_bits ) );
}
bool dirty_node_set::test( std::uint32_t const node ) const noexcept
{
    auto const word{ node / word_bits };
    return ( word < words_.size() ) && ( ( words_[ word ] >> ( node % word_bits ) ) & 1 );
}
std::uint32_t dirty_node_set::count() const noexcept
{
    std::uint32_t n{ 0 };
    for ( auto const w : words_ )
        n += static_cast<std::uint32_t>( std::popcount( w ) );
    return n;
}
std::uint32_t dirty_node_set::past_the_end() const noexcept
{
    return static_cast<std::uint32_t>( words_.size() * word_bits );
}
std::uint32_t dirty_node_set::next_set( std::uint32_t const from ) const noexcept
{
    auto word{ from / word_bits };
    if ( word >= words_.size() ) [[ unlikely ]]
        return past_the_end();
    // the first word starts at `from`, the rest are whole - a word of clean
    // nodes is skipped by a single test.
    auto bits{ words_[ word ] & ( ~word_t{ 0 } << ( from % word_bits ) ) };
    while ( !bits )
    {
        if ( ++word >= words_.size() ) [[ unlikely ]]
            return past_the_end();
        bits = words_[ word ];
    }
    return static_cast<std::uint32_t>( word * word_bits + static_cast<std::uint32_t>( std::countr_zero( bits ) ) );
}

std::uint32_t bptree_base::nodes_dirty   () const noexcept { return dirty_.count(); }
std::span<std::byte const> bptree_base::node_pool_bytes() const noexcept
{
    if ( !nodes_.has_attached_storage() ) [[ unlikely ]]
        return {};
    return { reinterpret_cast<std::byte const *>( nodes_.data() ), std::size_t( nodes_.size() ) * node_size };
}

void bptree_base::rshift_sibling_parent_pos( node_header & node ) noexcept
{
    auto p_node{ &node };
    while ( p_node->right )
    {
        auto & right{ this->node( p_node->right ) };
        BOOST_ASSUME( right.parent_child_idx == p_node->parent_child_idx );
        ++right.parent_child_idx;
        mark_dirty( right );
        p_node = &right;
    }
}

void bptree_base::update_right_sibling_link( node_header const & left_node, node_slot const left_node_slot ) noexcept
{
    BOOST_ASSUME( slot_of( left_node ) == left_node_slot );
    if ( left_node.right ) [[ likely ]]
    {
        auto & right_nd{ right( left_node ) };
        BOOST_ASSUME( right_nd.left != left_node_slot );
        right_nd.left  = left_node_slot;
        mark_dirty( right_nd );
    }
}

void bptree_base::unlink_and_free_node( node_header & node, node_header & cached_left_sibling ) noexcept
{
    auto & left{ cached_left_sibling };
    // update left sibling link
    BOOST_ASSUME( left.right == slot_of( node ) );
    BOOST_ASSUME( node.left  == slot_of( left ) );
    left.right = node.right;
    mark_dirty( left );
    update_right_sibling_link( left, node.left );
    free( node );
    BOOST_ASSERT( !node.parent );
    BOOST_ASSERT( !node.left   );
    BOOST_ASSERT( !node.right || slot_of( node ) == hdr().free_list_ );
}
[[ gnu::noinline ]]
void bptree_base::update_leaf_list_ends( node_header & removed_leaf ) noexcept
{
    auto & hdr{ this->hdr() };
    auto const slot{ slot_of( removed_leaf ) };
    if ( slot == hdr.first_leaf_ ) [[ unlikely ]]
    {
        BOOST_ASSUME( !removed_leaf.left );
        set_first_leaf( hdr, removed_leaf.right );
    }
    if ( slot == hdr.last_leaf_ ) [[ unlikely ]]
    {
        BOOST_ASSUME( !removed_leaf.right );
        set_last_leaf( hdr, removed_leaf.left );
    }
}
void bptree_base::set_first_leaf( header & /*cached*/hdr, node_slot const new_leftmost_leaf ) noexcept
{
    BOOST_ASSERT( new_leftmost_leaf ); // otherwise we are or are transitioning into the lone root state which should be handled separately
    BOOST_ASSERT( !node( new_leftmost_leaf ).left ); // should have no left sibling
    hdr.first_leaf_ = new_leftmost_leaf;
}
void bptree_base::set_last_leaf ( header & /*cached*/hdr, node_slot const new_rightmost_leaf ) noexcept
{
    BOOST_ASSERT( new_rightmost_leaf ); // otherwise we are or are transitioning into the lone root state which should be handled separately
    BOOST_ASSERT( !node( new_rightmost_leaf ).right ); // should have no right sibling
    hdr.last_leaf_ = new_rightmost_leaf;
}
[[ gnu::noinline ]]
void bptree_base::unlink_and_free_leaf( node_header & leaf, node_header & cached_left_sibling ) noexcept
{
    // Ugh: cannot simply perform the two-liner _and_ use the set_*_leaf
    // checking setters in update_leaf_list_ends as the conditions that they
    // check for are fulfilled only at the later, unlink_and_free_node, step...
    // so we have to duplicate&inline the update_leaf_list_ends logic.
    // TODO: cleaner solution for this chicken&egg ughliness.
#if 0
    update_leaf_list_ends( leaf );
    unlink_and_free_node( leaf, cached_left_sibling );
#else
    auto & hdr{ this->hdr() };
    auto const  leftmost{ std::exchange( hdr.first_leaf_, node_slot{} ) };
    auto const rightmost{ std::exchange( hdr.last_leaf_ , node_slot{} ) };
    auto const slot{ slot_of( leaf ) };
    node_header const leaf_hdr{ leaf };
    unlink_and_free_node( leaf, cached_left_sibling );
    hdr.first_leaf_ =  leftmost;
    hdr.last_leaf_  = rightmost;
    if ( slot == hdr.first_leaf_ ) [[ unlikely ]]
    {
        BOOST_ASSUME( !leaf_hdr.left );
        set_first_leaf( hdr, leaf_hdr.right );
    }
    if ( slot == hdr.last_leaf_ ) [[ unlikely ]]
    {
        BOOST_ASSUME( !leaf_hdr.right );
        set_last_leaf( hdr, leaf_hdr.left );
    }
#endif
}
void bptree_base::unlink_and_free_leaf( node_header & leaf ) noexcept
{
    if ( leaf.left ) [[ likely ]]
        return unlink_and_free_leaf( leaf, left( leaf ) );
    // the leftmost leaf: there is no left sibling to relink, the right one
    // becomes the leftmost leaf
    auto const right_slot{ leaf.right };
    BOOST_ASSUME( !!right_slot ); // a lone root leaf is freed by emptying the tree
    unlink_right( leaf );
    set_first_leaf( hdr(), right_slot );
    free( leaf );
}


void bptree_base::unlink_left( node_header & nd ) noexcept
{
    if ( !nd.left )
        return;
    auto & left_nd{ left( nd ) };
    BOOST_ASSUME( left_nd.right == slot_of( nd ) );
    left_nd.right = nd.left = {};
    mark_dirty( left_nd );
    mark_dirty( nd );
}

void bptree_base::unlink_right( node_header & nd ) noexcept
{
    if ( !nd.right )
        return;
    auto & right_nd{ right( nd ) };
    BOOST_ASSUME( right_nd.left == slot_of( nd ) );
    right_nd.left = nd.right = {};
    mark_dirty( right_nd );
    mark_dirty( nd );
}

void bptree_base::link( node_header & left, node_header & right ) const noexcept
{
    BOOST_ASSUME( !left .right );
    BOOST_ASSUME( !right.left  );
    left .right = slot_of( right );
    right.left  = slot_of( left  );
    mark_dirty( left );
    mark_dirty( right );
}

[[ gnu::noinline, gnu::sysv_abi ]]
std::pair<bptree_base::node_slot, bptree_base::node_slot>
bptree_base::new_spillover_node_for( node_header & existing_node )
{
    auto   const existing_node_slot{ slot_of( existing_node ) };
    auto &       right_node        { new_node() };
    auto &       left_node         { node( existing_node_slot ) };  // handle relocation (by new_node())
    auto   const right_node_slot   { slot_of( right_node ) };

    // insert into the level dlinked list (TODO extract into small specialized dlinked list functions)
    // node <- left/lesser | new_node -> right/greater
    right_node.left  = existing_node_slot;
    right_node.right = left_node.right;
     left_node.right = right_node_slot;
     mark_dirty( left_node );
    update_right_sibling_link( right_node, right_node_slot );
    right_node.parent           = left_node.parent;
    right_node.parent_child_idx = left_node.parent_child_idx + 1;
    //right-sibling parent_child_idx rshifting is performed by insert_into_*
    //rshift_sibling_parent_pos( right_node );

    return std::make_pair( existing_node_slot, right_node_slot );
}
[[ gnu::noinline ]]
bptree_base::node_placeholder &
bptree_base::new_root( node_slot const left_child, node_slot const right_child )
{
    auto & new_root{ new_node() };
    auto & hdr     { this->hdr() };
    auto & left { node(  left_child ) }; BOOST_ASSUME( left.is_root() );
    auto & right{ node( right_child ) };
    new_root.left = new_root.right = {};
    new_root.num_vals = 1; // the minimum of two children with one separator key
    hdr.root_         = slot_of( new_root );
    left .parent      = hdr.root_;
    right.parent      = hdr.root_;
    mark_dirty( left );
    mark_dirty( right );
    BOOST_ASSUME( left .parent_child_idx == 0 );
    BOOST_ASSUME( right.parent_child_idx == 1 );
    ++hdr.depth_;
    return new_root;
}

bptree_base::base_iterator::base_iterator( node_pool & nodes, iter_pos const pos ) noexcept
    :
    nodes_{},
    pos_{ pos }
{
    update_pool_ptr( nodes );

    BOOST_ASSERT( !pos_.node || ( pos_.value_offset <= node().num_vals ) );
}

void bptree_base::base_iterator::update_pool_ptr( node_pool & nodes ) const noexcept
{
#ifndef NDEBUG // for bounds checking
    nodes_ = nodes;
#else
    nodes_ = nodes.data();
#endif
}

[[ gnu::pure ]]
bptree_base::node_header &
bptree_base::base_iterator::node() const noexcept { return nodes_[ *pos_.node ]; }

[[ clang::no_sanitize( "implicit-conversion" ) ]]
bptree_base::base_iterator &
bptree_base::base_iterator::operator--() noexcept
{
    auto & node{ this->node() };
    BOOST_ASSERT_MSG( ( pos_.value_offset > 0 ) || node.left, "Iterator at end: not incrementable" );
    BOOST_ASSUME( pos_.value_offset <= node.num_vals );
    BOOST_ASSUME( node.num_vals >= 1 );
    if ( pos_.value_offset-- == 0 ) [[ unlikely ]]
    {
        pos_.node         = node.left;
        pos_.value_offset = this->node().num_vals - 1;
    }
    return *this;
}

bptree_base::base_iterator &
bptree_base::base_iterator::operator+=( difference_type const n ) noexcept
{
#if __has_builtin( __builtin_constant_p )
    if ( __builtin_constant_p( n ) )
    {
             if ( n == +1 ) return ++(*this);
        else if ( n == -1 ) return --(*this);
        else if ( n ==  0 ) return   (*this);
    }
#endif

    if ( n >= 0 )
    {
        auto const un{ static_cast<size_type>( n ) };
        this->pos_ = at_positive_offset<true>( un );
    }
    else
    {
        auto const un{ static_cast<size_type>( -n ) };
        this->pos_ = at_negative_offset( un );
    }

    BOOST_ASSUME( !pos_.node || ( pos_.value_offset < node().num_vals ) );

    return *this;
}

template <bool precise_end_handling> [[ using gnu: sysv_abi, hot, const ]]
bptree_base::base_iterator
bptree_base::base_iterator::incremented( this base_iterator iter ) noexcept
{
    auto & node{ iter.node() };
    BOOST_ASSERT_MSG( iter.pos_.value_offset < node.num_vals, "Iterator at end: not incrementable" );
    BOOST_ASSUME( node.num_vals >= 1 );
    BOOST_ASSUME( iter.pos_.value_offset < node.num_vals );
    if ( ++iter.pos_.value_offset == node.num_vals ) [[ unlikely ]]
    {
        // additional check to allow the iterator to arrive to the end position
        // (if required by the precise_end_handling flag)
        if ( !precise_end_handling || node.right ) [[ likely ]]
        {
            iter.pos_.node         = node.right;
            iter.pos_.value_offset = 0;
        }
    }
    return iter;
}
template bptree_base::base_iterator bptree_base::base_iterator::incremented<true >( this base_iterator ) noexcept;
template bptree_base::base_iterator bptree_base::base_iterator::incremented<false>( this base_iterator ) noexcept;

template <bool precise_end_handling> [[ using gnu: noinline, hot, leaf, const ]][[ clang::preserve_most ]]
bptree_base::iter_pos
bptree_base::base_iterator::at_positive_offset( nodes_t const nodes, iter_pos const pos, size_type n ) noexcept
{
    BOOST_ASSERT_MSG( pos.node || !n, "Iterator at end: not incrementable" );
    base_iterator iter{ nodes, pos };
    for ( ;; )
    {
        auto & node{ iter.node() };
        auto const available_offset{ static_cast<node_size_type>( node.num_vals/* - 1*/ - iter.pos_.value_offset ) }; // +1 (i.e. including end position)
        if ( n < available_offset ) {
            iter.pos_.value_offset += static_cast<node_size_type>( n );
            BOOST_ASSUME( iter.pos_.value_offset < node.num_vals );
            break;
        }
        if ( !precise_end_handling || node.right ) [[ likely ]] {
            iter.pos_.node         = node.right;
            iter.pos_.value_offset = 0;
            n -= available_offset;
            if ( n == 0 ) [[ unlikely ]]
                break;
            BOOST_ASSERT_MSG( iter.pos_.node, "Incrementing out of bounds" );
        } else {
            BOOST_ASSUME( n == available_offset ); // i.e. n is exactly one past available_offset, otherwise incrementing out of bounds/past end
            BOOST_ASSUME( iter.pos_.value_offset + n == node.num_vals );
            iter.pos_.value_offset = node.num_vals;
            break;
        }
    }
    return iter.pos_;
}
template bptree_base::iter_pos bptree_base::base_iterator::at_positive_offset<true >( nodes_t, iter_pos, size_type ) noexcept;
template bptree_base::iter_pos bptree_base::base_iterator::at_positive_offset<false>( nodes_t, iter_pos, size_type ) noexcept;

[[ using gnu: noinline, hot, leaf, const ]][[ clang::preserve_most ]]
bptree_base::iter_pos
bptree_base::base_iterator::at_negative_offset( nodes_t const nodes, iter_pos const pos, size_type n ) noexcept
{
    base_iterator iter{ nodes, pos };
    for ( ;; )
    {
        auto const available_offset{ iter.pos_.value_offset };
        if ( available_offset >= n ) {
            iter.pos_.value_offset -= static_cast<node_size_type>( n );
            BOOST_ASSUME( iter.pos_.value_offset < iter.node().num_vals );
            break;
        } else {
            n -= ( available_offset + 1 );
            iter.pos_.node         = iter.node().left;
            iter.pos_.value_offset = iter.node().num_vals - 1;
            BOOST_ASSERT_MSG( iter.pos_.node, "Incrementing out of bounds" );
            BOOST_ASSUME( iter.pos_.value_offset < iter.node().num_vals );
        }
    }
    return iter.pos_;
}

bool bptree_base::base_iterator::operator==( base_iterator const & other ) const noexcept
{
    BOOST_ASSERT_MSG( ( this->nodes_.empty() && other.nodes_.empty() ) || ( &this->nodes_[ 0 ] == &other.nodes_[ 0 ] ), "Comparing iterators from different containers" );
#ifdef NDEBUG
    BOOST_ASSUME( this->nodes_ == other.nodes_ );
#endif
    return this->pos_ == other.pos_;
}

[[ using gnu: sysv_abi, hot, pure ]]
bptree_base::base_random_access_iterator
bptree_base::base_random_access_iterator::at_offset( difference_type const n ) const noexcept
{
    iter_pos new_pos;
    if ( n >= 0 )
    {
        auto const un{ static_cast<size_type>( n ) };
        // Here we don't have to perform the same check as in the generic/
        // fwd_iterator increment since (end) iterator comparison is done solely
        // through the index_ member...
        // ...but we do need it if we want the 'arrived at end iterators' to be
        // decrementable (and some sort algorithms rely on this).
        new_pos = at_positive_offset<true>( un );
    }
    else
    {
        auto const un{ static_cast<size_type>( -n ) };
        BOOST_ASSERT_MSG( index_ >= un, "Moving iterator out of bounds" );
        new_pos = at_negative_offset( un );
    }

    return { base_iterator{ nodes_, new_pos }, static_cast<size_type>( static_cast<difference_type>( index_ ) + n ) };
}

void bptree_base::swap( bptree_base & other ) noexcept
{
    using std::swap;
    swap( this->nodes_ , other.nodes_  );
    swap( this->p_hdr_ , other.p_hdr_  );
    swap( this->dirty_ , other.dirty_  ); // indexed by the pool it describes, so it goes with it
    swap( this->released_ , other.released_  ); // ditto
    swap( this->freed_in_bulk_, other.freed_in_bulk_ );
    this->cow_group_.swap( other.cow_group_ );
#ifndef NDEBUG
    swap( this->nodes__, other.nodes__ );
#endif
}


bptree_base::base_iterator bptree_base::make_iter( iter_pos const pos ) noexcept { return { nodes_, pos }; }
bptree_base::base_iterator bptree_base::make_iter( node_slot const node, node_size_type const offset ) noexcept { return make_iter(iter_pos{ node, offset }); }
bptree_base::base_iterator bptree_base::make_iter( node_header const & node, node_size_type const offset ) noexcept { return make_iter( slot_of( node ), offset ); }
bptree_base::base_iterator bptree_base::make_iter( insert_pos_t const next_pos ) noexcept
{
    auto iter{ make_iter( next_pos.node, next_pos.next_insert_offset ) };
    --iter;
    return iter;
}

[[ gnu::pure ]] bptree_base::iter_pos bptree_base::begin_pos() const noexcept { return { this->first_leaf(), 0 }; }
[[ gnu::pure ]] bptree_base::iter_pos bptree_base::  end_pos() const noexcept {
    auto const last_leaf{ hdr().last_leaf_ };
    return { last_leaf, last_leaf ? static_cast<node_size_type>( node( last_leaf ).num_vals ) : node_size_type{} };
}

[[ gnu::pure ]] bptree_base::base_iterator bptree_base::begin() noexcept { return make_iter( begin_pos() ); }
[[ gnu::pure ]] bptree_base::base_iterator bptree_base::end  () noexcept { return make_iter(   end_pos() ); }

[[ gnu::pure ]] bptree_base::base_random_access_iterator bptree_base::ra_begin() noexcept { return { *this, begin_pos(), 0      }; }
[[ gnu::pure ]] bptree_base::base_random_access_iterator bptree_base::ra_end  () noexcept { return { *this,   end_pos(), size() }; }

PSI_COLD
bptree_base::node_header &
bptree_base::create_root()
{
    BOOST_ASSUME( !hdr().root_  );
    BOOST_ASSUME( !hdr().depth_ );
    BOOST_ASSUME( !hdr().size_  );
    // the initial/'lone' root node is a leaf node
    auto & root{ new_node() };
    auto & hdr { this->hdr() };
    BOOST_ASSUME( root.num_vals == 0 );
    root.num_vals   = 1;
    root.left       = {};
    root.right      = {};
    hdr.root_       = slot_of( root );
    hdr.first_leaf_ = hdr.root_;
    hdr.last_leaf_  = hdr.root_;
    hdr.depth_      = 1;
    hdr.size_       = 1;
    return root;
}

bptree_base::depth_t bptree_base::   leaf_level() const noexcept { BOOST_ASSUME( hdr().depth_ ); return hdr().depth_ - 1; }
             bool    bptree_base::is_leaf_level( depth_t const level ) const noexcept { return level == leaf_level(); }

bool bptree_base::is_my_node( node_header const & node ) const noexcept
{
    return ( &node >= &nodes_.front() ) && ( &node <= &nodes_.back() );
}

bptree_base::node_slot
bptree_base::slot_of( node_header const & node ) const noexcept
{
    BOOST_ASSUME( is_my_node( node ) );
    return { static_cast<node_slot::value_type>( static_cast<node_placeholder const *>( &node ) - nodes_.data() ) };
}


[[ gnu::noinline ]]
bptree_base::node_placeholder &
bptree_base::new_node()
{
    auto & hdr      { this->hdr() };
    auto & free_list{ hdr.free_list_ };
    if ( free_list )
    {
        auto & cached_node{ node<free_node>( free_list ) };
        BOOST_ASSUME( !cached_node.num_vals );
        BOOST_ASSUME( !cached_node.left     );
        if constexpr ( PSI_VM_BT_FRONT_GAP_COMPILED )
            BOOST_ASSUME( !front_gap_start_of( cached_node ) ); // free() reset it with the header: a recycled node inherits no gap
        free_list = cached_node.right;
        unlink_right( cached_node );
        BOOST_ASSUME( hdr.free_node_count_ );
        --hdr.free_node_count_;
        mark_dirty( cached_node );
        return as<node_placeholder>( cached_node );
    }
    if ( !released_.empty() )
    {
        auto const slot{ released_.back() };
        released_.pop_back();
        reinitialise_released( slot );
        mark_dirty( slot );
        return node( slot );
    }
    auto & new_nd{ nodes_.emplace_back() };
    dirty_.grow( nodes_.size() ); // emplace_back does not go through update_cached_pointers before the mark below
    BOOST_ASSUME( !new_nd.num_vals );
    BOOST_ASSUME( !new_nd.left     );
    BOOST_ASSUME( !new_nd.right    );
    mark_dirty( new_nd );
    update_cached_pointers();
    return new_nd;
}
[[ gnu::noinline ]]
void bptree_base::free( node_header & node ) noexcept
{
    auto & hdr{ this->hdr() };
    auto & free_list{ hdr.free_list_ };
    auto & freed_node{ static_cast<struct free_node &>( node ) };
    auto const freed_node_slot{ slot_of( freed_node ) };
    BOOST_ASSUME( freed_node_slot != hdr.first_leaf_ ); // should have been handled in the dedicated overload
    BOOST_ASSUME( freed_node_slot != hdr.last_leaf_  ); // ditto
#ifndef NDEBUG
    if ( freed_node.left )
        BOOST_ASSERT( left( freed_node ).right != freed_node_slot );
    if ( freed_node.right )
        BOOST_ASSERT( right( freed_node ).left != freed_node_slot );
#endif
    // TODO (re)consider whether the calling code is expected to reset num_vals
    // (and thus mark the node as 'free'/empty) and/or unlink from its siblings
    // and the parent (which complicates code but possibly catches errors
    // earlier) or have free perform all of the cleanup.
    //BOOST_ASSUME( node.num_vals == 0 );
    // We have to touch the header (i.e. its residing cache line) anyway here
    // (to update the right link) so reset/setup the whole header right now for
    // the new allocation step.
    static_cast<node_header &>( freed_node ) = {};
    // ...and the start of a leaf with a front gap, whether it lies in the
    // header's spare byte (which the line above has cleared already) or
    // behind the header: whatever type the node was, it enters service as a
    // leaf without a gap (or as a node type that stores no start, and
    // overwrites the byte or leaves the spare one 0)
    if constexpr ( PSI_VM_BT_FRONT_GAP_COMPILED )
        front_gap_start_of( freed_node ) = 0;
    mark_dirty( freed_node ); // node content changed (was reset to zero)
    // update the right link
    if ( free_list ) { BOOST_ASSUME(  hdr.free_node_count_ ); link( freed_node, this->node( free_list ) ); }
    else             { BOOST_ASSUME( !hdr.free_node_count_ ); }
    free_list = freed_node_slot;
    ++hdr.free_node_count_;
}

bptree_base::node_header &
bptree_base::reinitialise_released( node_slot const slot ) noexcept
{
    auto & released{ static_cast<node_header &>( node( slot ) ) };
    auto * const page{ reinterpret_cast<std::byte *>( align_down( reinterpret_cast<std::uintptr_t>( &released ), std::size_t{ page_size } ) ) };
    nodes_.reuse_pages( page, std::max<std::size_t>( page_size, node_size ) );
    released = {};
    if constexpr ( PSI_VM_BT_FRONT_GAP_COMPILED )
        front_gap_start_of( released ) = 0;
    return released;
}

void bptree_base::reclaim_released( node_slot::value_type count ) noexcept
{
    for ( ; count && !released_.empty(); --count )
    {
        auto const slot{ released_.back() };
        released_.pop_back();
        free( reinitialise_released( slot ) );
    }
}

void bptree_base::note_bulk_free( node_slot::value_type const free_nodes_before ) noexcept
{
    auto const free_nodes{ hdr().free_node_count_ };
    if ( free_nodes <= free_nodes_before )
        return;
    freed_in_bulk_ += free_nodes - free_nodes_before;
    (void)release_free_nodes_if_due();
}

std::uint32_t bptree_base::release_free_nodes_if_due() noexcept
{
    // (the count is kept where nothing can be released: it goes with the
    // free nodes to the tree a clone commits to, which may release them)
    if ( !freed_in_bulk_ || !has_attached_storage() || shares_pages() || !nodes_.can_release_pages( false ) )
        return 0;
    auto const nodes_per_unit{ static_cast<std::uint32_t>( std::max<std::size_t>( 1, nodes_.release_granularity() / node_size ) ) };
    auto const threshold     { std::max( { nodes_per_unit, static_cast<std::uint32_t>( nodes_.size() / auto_release_pool_share ), hdr().free_node_count_ / 2 } ) };
    if ( freed_in_bulk_ < threshold )
        return 0;
    try { return release_free_nodes(); }
    catch ( ... ) { return 0; } // (its bookkeeping allocates) nothing released, nothing lost
}

std::uint32_t bptree_base::release_free_nodes()
{
    freed_in_bulk_ = 0;
    auto const shared{ shares_pages() };
    if ( !has_attached_storage() || !hdr().free_node_count_ || !nodes_.can_release_pages( shared ) )
        return 0;

    // Which release units - pages, or PMD spans of a huge page backed pool
    // (see mem_mapping::release_granularity()) - are entirely free, by
    // address: the pool is page aligned but not necessarily aligned to a unit
    // (the header shares the first one with the leading nodes) or to a node
    // (when a node spans several pages), and a node is either a whole number
    // of units or a whole fraction of one.  A unit is a run of nodes_per_page
    // nodes starting at an address that is a multiple of the granularity; when
    // the nodes cannot be laid out so (a pool that is not aligned to a node
    // smaller than a unit), no unit is made of whole nodes: nothing is released.
    auto const granularity   { nodes_.release_granularity() };
    auto const nodes_per_page{ static_cast<node_slot::value_type>( std::max<std::size_t>( 1, granularity / node_size ) ) };
    auto const pool_begin    { reinterpret_cast<std::uintptr_t>( nodes_.data() ) };
    auto const lead_bytes    { align_up( pool_begin, granularity ) - pool_begin };
    if ( lead_bytes % node_size )
        return 0;
    auto const first_whole   { static_cast<node_slot::value_type>( lead_bytes / node_size ) };
    auto const node_count    { static_cast<node_slot::value_type>( nodes_.size() ) };

    // allocations first: nothing below may fail half way through the list
    dirty_node_set on_free_list; on_free_list.reset( node_count );
    dirty_node_set released    ; released    .reset( node_count );
    for ( auto slot{ hdr().free_list_ }; slot; slot = node( slot ).right )
        on_free_list.set( *slot );
    for ( auto const slot : released_ )
        released.set( *slot );
    heap_vector<node_slot> newly_released;
    for ( auto first{ first_whole }; first + nodes_per_page <= node_count; first += nodes_per_page )
    {
        bool whole_page_free{ true }, any_on_list{ false };
        for ( auto n{ first }; n != first + nodes_per_page; ++n )
        {
            auto const listed{ on_free_list.test( n ) };
            any_on_list     |= listed;
            whole_page_free &= listed || released.test( n );
        }
        if ( whole_page_free && any_on_list )
            for ( auto n{ first }; n != first + nodes_per_page; ++n )
                if ( on_free_list.test( n ) )
                    newly_released.push_back( node_slot{ n } );
    }
    if ( newly_released.empty() )
        return 0;
    released_.reserve( released_.size() + newly_released.size() );

    auto & hdr{ this->hdr() };
    // unlink them from the free list: it is doubly linked (see free())...
    for ( auto const n : newly_released )
    {
        auto & freed{ node( n ) };
        if ( freed.left ) { node( freed.left ).right = freed.right; mark_dirty( freed.left ); }
        else              { BOOST_ASSERT( hdr.free_list_ == n ); hdr.free_list_ = freed.right; }
        if ( freed.right ) { node( freed.right ).left = freed.left; mark_dirty( freed.right ); }
        --hdr.free_node_count_;
    }
    // ...and only then drop their pages, which takes their links with them -
    // coalesced into runs of neighbouring pages, all handed over at once
    auto const page_bytes{ std::size_t{ nodes_per_page } * node_size };
    auto * const pool{ reinterpret_cast<std::byte *>( nodes_.data() ) };
    heap_vector<mem_mapping::page_range> runs;
    for ( auto const n : newly_released )
    {
        auto * const page{ pool + std::size_t{ first_whole + ( *n - first_whole ) / nodes_per_page * nodes_per_page } * node_size };
        if ( !runs.empty() && ( page < runs.back().first + runs.back().size ) ) // another node on a page already in the run
            continue;
        if ( !runs.empty() && ( page == runs.back().first + runs.back().size ) )
            runs.back().size += page_bytes;
        else
            runs.push_back( { page, page_bytes } );
    }
    auto const released_pages{ nodes_.release_pages( runs, shared ) };
    // (kept even should a call fail: off the free list their contents no
    // longer matter, and they are reclaimed on demand all the same)
    auto const old_size{ released_.size() };
    for ( auto const n : newly_released )
        released_.push_back( n );
    std::ranges::inplace_merge( released_, released_.begin() + static_cast<std::ptrdiff_t>( old_size ), {}, &node_slot::index );
    return released_pages ? static_cast<std::uint32_t>( newly_released.size() ) : 0;
}

void bptree_base::free_leaf( node_header & leaf ) noexcept
{
    update_leaf_list_ends( leaf );
    free( leaf );
}

PSI_COLD
void bptree_base::reset() noexcept // cheaper/simpler 'clear()' (when retaining the storage mapped/open is not required)
{
    static_assert( std::is_nothrow_destructible_v<bptree_base> && std::is_nothrow_default_constructible_v<bptree_base> );
    std::  destroy_at( this );
    std::construct_at( this );
}

void bptree_base::update_cached_pointers() noexcept {
    p_hdr_ = &get_hdr();
    // Every path that attaches, remaps or grows the pool comes through here, so
    // this is where the dirty set - which is indexed by node - is kept in step
    // with it.  Nothing may mark a node before its bit exists.
    dirty_.grow( nodes_.size() );
    update_dbg_helpers();
}
void bptree_base::update_dbg_helpers() noexcept {
#ifndef NDEBUG
    nodes__ = nodes_;
#endif
}

////////////////////////////////////////////////////////////////////////////////
// COW (copy-on-write) copy constructor
//
// Creates a shallow clone of the source tree: all physical pages are shared
// via kernel COW (PAGE_WRITECOPY / MAP_PRIVATE / mach_vm_remap). The first
// write to any page in either the source or the clone triggers a private copy
// of that page only.
////////////////////////////////////////////////////////////////////////////////
// TODO research: RCU-style generation switching
//
// Instead of mutating T1 in place, they:
// - Build new snapshot(T2)
// - Atomically publish pointer to new root
// - Readers pin generation
// - Old generation reclaimed when readers drain
////////////////////////////////////////////////////////////////////////////////

#if !defined( __APPLE__ )
void bptree_base::cow_group::join( cow_group const & source )
{
    auto * members{ source.members_.load( std::memory_order_acquire ) };
    if ( !members )
    {
        auto * const fresh{ new std::atomic<std::uint32_t>{ 1 } }; // the source itself
        if ( source.members_.compare_exchange_strong( members, fresh, std::memory_order_acq_rel, std::memory_order_acquire ) )
            members = fresh;
        else
            delete fresh; // a concurrent clone of the same source got there first
    }
    members->fetch_add( 1, std::memory_order_relaxed );
    leave();
    members_.store( members, std::memory_order_release );
}

void bptree_base::cow_group::leave() noexcept
{
    if ( auto * const members{ members_.exchange( nullptr, std::memory_order_acq_rel ) } )
        if ( members->fetch_sub( 1, std::memory_order_acq_rel ) == 1 )
            delete members;
}
#endif // !__APPLE__

PSI_COLD
bptree_base::bptree_base( bptree_base const & source )
    :
    p_hdr_{},
    nodes_{ source.nodes_ }, // COW copy via mem_mapping copy ctor
    released_{ source.released_ } // their pages are no more use to the clone than to the source
{
    if ( nodes_.has_attached_storage() )
    {
        cow_group_.join( source.cow_group_ );
        update_cached_pointers();
        // A clone starts owing its target nothing: what it must commit is what
        // IT writes from here on, not what the source wrote before the clone.
        dirty_.reset( nodes_.size() );
    }
}

////////////////////////////////////////////////////////////////////////////////
// commit_to(): commit a COW clone's changes back to the target tree.
//
// Selective dirty-node copy: uses the dirty_node_set (set by mark_dirty() on
// every mutation) to skip clean nodes entirely.  Only dirty nodes are copied
// into the target.  In debug builds a memcmp cross-check validates the set
// (catches missing mark_dirty() calls).
//
// If the clone grew (new_node() called emplace_back), the target's node pool
// is extended first so the new dirty nodes have room - for memory- and
// file-backed targets alike, since the copied header (root, leaf links, free
// list) refers to those nodes either way.  (Cannot swap storage — MAP_PRIVATE
// mutations are not written back to the underlying file/memfd, so future COW
// copies of a swapped target would see stale content and report the
// pre-commit element count.)
////////////////////////////////////////////////////////////////////////////////

PSI_COLD
void bptree_base::commit_to( bptree_base & target, commit_executor const & requested ) const noexcept
{
    if ( !nodes_.has_attached_storage() || !target.nodes_.has_attached_storage() )
        return;

    // Extend the target's node pool if the clone grew past it (new dirty nodes
    // at positions >= original tgt size need room).
    if ( nodes_.size() > target.nodes_.size() )
    {
        target.nodes_.storage_grow_to( nodes_.size() );
        target.dirty_.grow( target.nodes_.size() );
    }

    auto const src_mapped{ nodes_.mapped_size() };
    auto const tgt_mapped{ target.nodes_.mapped_size() };
    auto const common{ std::min( src_mapped, tgt_mapped ) };
    if ( !common )
        return;

    auto const stride{ static_cast<std::size_t>( node_size ) };

    // Always commit the entire mapped region's header area (before the node
    // array) -- it contains tree metadata (root_, first_leaf_, size_, etc.).
    // Use the node data pointers to determine where the node array starts;
    // everything before that is header.
    auto const * const src_nodes{ nodes_.data() };
    auto       * const tgt_nodes{ target.nodes_.data() };
    auto const src_hdr_begin{ reinterpret_cast<std::byte const *>( nodes_.header_storage().data() ) };
    auto const tgt_hdr_begin{ reinterpret_cast<std::byte       *>( target.nodes_.header_storage().data() ) };
    auto const hdr_bytes{ static_cast<std::size_t>( reinterpret_cast<std::byte const *>( src_nodes ) - src_hdr_begin ) };
    if ( hdr_bytes && std::memcmp( src_hdr_begin, tgt_hdr_begin, hdr_bytes ) != 0 )
        std::memcpy( tgt_hdr_begin, src_hdr_begin, hdr_bytes );

    // Node area: visit the nodes this tree wrote, and only those.  The pool
    // itself is never walked - that is the whole point of keeping the bits
    // outside the nodes (dirty_node_set), because walking it here would fault
    // in every page of a copy-on-write clone to find the few that moved.
    auto const node_count{ static_cast<node_slot::value_type>( std::min( nodes_.size(), target.nodes_.size() ) ) };

    // Copy the dirty nodes of [first, end).  The only thing it writes outside
    // the target's nodes is the target's dirty bits of that very range, so
    // disjoint ranges aligned to the dirty set's word size may run in parallel.
    auto const copy_range = [ & ]( node_slot::value_type const first, node_slot::value_type const end ) noexcept
    {
        for ( auto i{ dirty_.next_set( first ) }; i < end; i = dirty_.next_set( i + 1 ) )
        {
            std::memcpy( &tgt_nodes[ i ], &src_nodes[ i ], stride );
            target.dirty_.unset( i ); // the target now holds what this node says
        }
    };

    // Without an executor, or below min_dirty_nodes (the pages are then almost
    // certainly resident and the plain loop is the fastest) the plain loop;
    // the dirty set is not even counted unless there is an executor to decide for.
    auto constexpr word_bits{ dirty_node_set::word_bits };
    bool const chunked
    {
        requested.run_chunks && ( requested.chunk_count > 1 ) && ( node_count > word_bits ) &&
        ( !requested.min_dirty_nodes || ( dirty_.count() >= requested.min_dirty_nodes ) )
    };
    if ( chunked )
    {
        // whole words of the dirty sets per chunk
        auto const per_chunk{ ( ( node_count / requested.chunk_count + ( node_count % requested.chunk_count != 0 ) ) + word_bits - 1 ) / word_bits * word_bits };
        auto const chunks   { ( node_count + per_chunk - 1 ) / per_chunk };
        struct chunk_context { decltype( copy_range ) const & copy; std::uint32_t per_chunk; node_slot::value_type node_count; };
        chunk_context context{ copy_range, per_chunk, node_count };
        requested.run_chunks(
            requested.context, chunks,
            []( void * const body_context, std::uint32_t const chunk ) noexcept
            {
                auto const & c{ *static_cast<chunk_context const *>( body_context ) };
                auto const first{ chunk * c.per_chunk };
                c.copy( first, std::min( first + c.per_chunk, c.node_count ) );
            },
            &context
        );
    }
    else
    {
        copy_range( 0, node_count );
    }

    // Sync the target's cached header pointer (the header contents may have
    // changed -- size_, root_, depth_, free list, etc.).
    target.update_cached_pointers();

    // The header now describes this tree's free list, which holds none of the
    // nodes this tree released - so those are the target's released set too,
    // except that the target may still hold (resident) nodes this tree
    // released but it did not: those go back on its free list instead, where
    // a node lives that the target has not released.  Both sets are sorted,
    // so this is one merge - and allocates nothing, as commit_to must not.
    auto &     kept    { target.released_ };
    auto       kept_end{ kept.begin() };
    auto       p_kept  { kept.begin() };
    for ( auto const slot : released_ )
    {
        while ( ( p_kept != kept.end() ) && ( p_kept->index < slot.index ) )
            ++p_kept; // released by the target, since reused here: live now
        if ( ( p_kept != kept.end() ) && ( *p_kept == slot ) ) {
            *kept_end++ = slot;
            ++p_kept;
        } else {
            target.free( target.reinitialise_released( slot ) );
        }
    }
    kept.shrink_by( static_cast<decltype( kept.size() )>( kept.end() - kept_end ) );
    target.freed_in_bulk_ = freed_in_bulk_; // it has this tree's free list now
}

//------------------------------------------------------------------------------
} // namespace psi::vm
//------------------------------------------------------------------------------
