#pragma once
////////////////////////////////////////////////////////////////////////////////
///
/// The node pool and everything about a b+tree that does not depend on the
/// key type: node headers and slots, the free list, depth and size
/// bookkeeping, and the two iterators expressed purely in those terms.
///
////////////////////////////////////////////////////////////////////////////////

#include <psi/vm/containers/comparator_traits.hpp>
#include <psi/vm/containers/heap_vector.hpp>
#include <psi/vm/containers/vm_vector.hpp>
#include <psi/vm/align.hpp>
#include <psi/vm/allocation.hpp>
#include <psi/vm/containers/lookup.hpp>

#include <psi/build/attributes.hpp>
#include <psi/build/disable_warnings.hpp>
#include <psi/build/no_unique_address.hpp>

#include <boost/assert.hpp>
#include <boost/config_ex.hpp>
#include <boost/integer.hpp>
#include <boost/stl_interfaces/iterator_interface.hpp>

#include <algorithm>
#include <bit>
#include <array>
#include <climits>
#include <concepts>
#include <cstddef>
#include <atomic>
#include <cstdint>
#include <exception>
#include <iterator>
#include <limits>
#include <span>
#include <type_traits>
#include <utility>
//------------------------------------------------------------------------------
namespace psi::vm
{
//------------------------------------------------------------------------------

PSI_WARNING_DISABLE_PUSH()
PSI_WARNING_MSVC_DISABLE( 4127 ) // conditional expression is constant
PSI_WARNING_MSVC_DISABLE( 5030 ) // unrecognized attribute


// LookupType now shared from lookup.hpp

template <typename K, bool transparent_comparator, typename StoredKeyType>
concept InsertableType = ( transparent_comparator && std::is_convertible_v<K, StoredKeyType> ) || std::is_same_v<StoredKeyType, K>;


template <typename T>                                  constexpr bool is_statically_sized   { true };
template <typename T> requires requires{ T{}.size(); } constexpr bool is_statically_sized<T>{ T{}.size() != 0 };

// Dispatch the intra-node search on the node's ACTUAL fill (lookup.hpp's
// runtime form) rather than on its capacity.  Off by default, and the default
// is measured: wherever the two forms differ, dispatching on fill LOSES.
// Random lookup, 4 blocks with the arm order reversed on alternate blocks and a
// same-config duplicate arm as the noise floor (<= 1.6%):
//
//   4096-byte nodes, 4-byte keys   +11.8% (Zen 5, clang)  +19.7% (Arrow Lake, clang-cl)
//   4096-byte nodes, 8-byte keys    +8.6%                 +27.7%
//   2048-byte nodes                 within noise except 8-byte keys, +10.6% (Zen 5)
//
// The reason is one-sided: fill dispatch can only ADD scans, since it sends
// every node filled under the limit to a scan that the capacity rule had given
// to binary search.  In a large tree those nodes are reached by a pointer chase
// and are cold, and a scan of up to `linear_search_max_values` of them loses to
// the handful of dependent probes a binary search needs.
//
// Where the two forms agree they are the same code: at 512-byte nodes, and on
// AArch64 (limit 0), the whole test binary disassembles identically either way.
//
// What this does NOT settle: the regime (test/lookup_threshold.cpp measures
// both).  In a cache-RESIDENT range a binary search wins at every length: its few
// probes are cheap and a scan's extra comparisons are not.  In a COLD one it is
// the scan that wins, up to a few hundred values, even though it touches more
// cache lines: each binary probe is a dependent miss - the next address is not
// known until the previous comparison resolves, so the misses serialise - while
// a scan's addresses are known in advance and stream under the prefetcher with
// their misses overlapped.  Neither the capacity nor the fill says which regime
// a given tree is in; that is a property of how a consumer uses it, so it wants
// to be stated by the consumer rather than guessed here.
#ifndef PSI_VM_BT_RUNTIME_DISPATCH
#   define PSI_VM_BT_RUNTIME_DISPATCH 0
#endif

// Whether the leaf front gap exists at all (see
// bptree_base::front_gap_min_node_size): -DPSI_VM_BT_FRONT_GAP=0 does not merely
// turn it off for every leaf type, it leaves its code out of the build.
#if defined( PSI_VM_BT_FRONT_GAP ) && !PSI_VM_BT_FRONT_GAP
#   define PSI_VM_BT_FRONT_GAP_COMPILED 0
#else
#   define PSI_VM_BT_FRONT_GAP_COMPILED 1
#endif

// Software prefetch on the way down (bp_tree_impl::find_nodes_for): as soon as
// the next child's slot is known, request this many of its 64-byte lines.  0
// turns it off; the default covers a whole 512-byte node.
//
// Left to demand loads, a cold node's lines are requested only as its search
// reaches them: the header first (num_vals bounds the search, and a leaf with a
// front gap addresses its keys through its start), then whichever keys the
// search touches - one probe after another for a bisection.  The slot alone,
// though, already fixes where every line of the node is, so they can all be
// requested at once, before anything of the child has arrived.  The addresses are compile-time offsets
// from the node's base; only a leaf with a front gap, whose entries move with
// its start, reads that start (from the header line) to place the lines past
// the header.
//
// Which lines, when the extent is less than a whole node: a node searched by a
// linear scan is fetched from the front of its entries, where the scan starts.  A node
// searched by bisection gets its header line plus a band ending at the line of
// a FULL node's first probe, keys_[max_values/2]: the first probe of a node
// holding n values is keys_[n/2] (keys_[start + n/2] with a front gap, where
// the band moves with start), never above that line, so the band catches it
// for any fill from full down to however far the band reaches.
//
// Such a partial band is only issued with a direct comparator (one that reads
// nothing but the keys).  An indirect one bisects with data-dependent
// branches, and a mispredicted step runs a wrong-path descent that issues the
// band for a wrong child: most of the lines fetched are then never used, and
// they only add fill-buffer and page-walk pressure to the search's own misses.
// A whole node is prefetched for any comparator.
#ifndef PSI_VM_BT_PREFETCH_LINES
#   define PSI_VM_BT_PREFETCH_LINES 8
#endif

// The value limit + eligibility live in lookup.hpp (shared, measured); the node
// capacity is a compile-time constant here so the dispatch is compile-time.
template <typename Comparator, typename Key, std::uint32_t maximum_array_length>
constexpr bool use_linear_search_for_sorted_array
{
    ( linear_search_eligible<Comparator, Key>                ) &&
    ( linear_search_max_values<Key> != 0                     ) &&
    ( maximum_array_length <= linear_search_max_values<Key>  ) &&
    ( is_statically_sized<Key>                               )
}; // use_linear_search_for_sorted_array

// The binary arm of the intra-node search: the one a node takes whenever it does
// not scan (a capacity past linear_search_max_values, a comparator or key that
// cannot scan, or AArch64, where the limit is 0).  For a comparator that reads
// only the keys it prefetches both candidate next probes on every step
// (lookup.hpp, prefetching_lower_bound), for the same reason the scan threshold
// sits where it does: a node has just been reached by a pointer chase and is
// cold, so every probe of a plain binary search is a dependent miss, and the
// prefetch lets consecutive probes' misses overlap.  A flat container searches a
// range whose residency this cannot assume and keeps plain binary_lower_bound.
// 0 restores that here too, for an A/B.
#ifndef PSI_VM_BT_PREFETCHING_BINARY_SEARCH
#   define PSI_VM_BT_PREFETCHING_BINARY_SEARCH 1
#endif

// Which comparators get the prefetching search: only those whose comparison
// operand IS the key in the probed line.  The prefetching search is a chain of
// conditional moves - the next probe's address is a data dependency of the
// current comparison - and that is only a win when the comparison waits on
// nothing but the line the prefetch already requested.  An indirect comparator
// (e.g. one that orders row ids by a column: values[ left ] < values[ right ])
// loads its operand from outside the node, so each step becomes a full,
// serialised round trip to that operand, and the prefetches fetch the row ids
// rather than the values that are actually compared.  A predicted branch -
// what std::lower_bound normally compiles to - instead lets the CPU run ahead
// through the probes and keep several of those operand misses in flight at
// once; its occasional mispredict costs less than one miss.  Such a comparator therefore
// keeps the plain binary_lower_bound.
//
// is_direct_comparator alone does not say enough here: it holds for
// std::less<T>/std::greater<T> with ANY T (they name the key's own ordering,
// which is all the scan needs to know about equality), including a class key
// whose operator< dereferences a pointer - a string, or a handle into another
// array - and that is exactly the indirect case again.  So the key must also
// be one whose ordering reads only itself: a scalar, or a class type that says
// so with `orders_directly` (komparator.hpp).  The cost is that an unannotated
// class key that does order directly keeps the plain search, which is the
// status quo for it and one member away from the faster one; the alternative
// is to guess, and the price of a wrong guess is the indirect pathology.
template <typename Comparator, typename Key>
constexpr bool use_prefetching_binary_search
{
    ( PSI_VM_BT_PREFETCHING_BINARY_SEARCH != 0  ) &&
    ( is_direct_comparator<Comparator, Key>      ) &&
    ( detail::key_orders_directly<Key>           )
}; // use_prefetching_binary_search

// The result is std::lower_bound's / std::upper_bound's exactly either way.
template <typename Comparator, typename Key, typename It, typename Comp>
[[ nodiscard, gnu::pure ]] constexpr
It node_binary_lower_bound( It const first, It const last, auto const & key, Comp const & comp ) noexcept
{
    if constexpr ( use_prefetching_binary_search<Comparator, Key> ) { return prefetching_lower_bound( first, last, key, comp ); }
    else                                                            { return      binary_lower_bound( first, last, key, comp ); }
}
template <typename Comparator, typename Key, typename It, typename Comp>
[[ nodiscard, gnu::pure ]] constexpr
It node_binary_upper_bound( It const first, It const last, auto const & key, Comp const & comp ) noexcept
{
    if constexpr ( use_prefetching_binary_search<Comparator, Key> ) { return prefetching_upper_bound( first, last, key, comp ); }
    else                                                            { return      binary_upper_bound( first, last, key, comp ); }
}


// utility to help avoid having to write custom move ctors/assignments when having
// non-owning unique pointers as members
template <typename T>
struct [[ clang::trivial_abi ]] unique_nonowned_ptr {
    constexpr unique_nonowned_ptr() noexcept = default;
    constexpr unique_nonowned_ptr( T * const p ) noexcept : ptr{ p } {}
    constexpr ~unique_nonowned_ptr() noexcept = default;
    constexpr unique_nonowned_ptr( unique_nonowned_ptr && other ) noexcept : ptr{ std::exchange( other.ptr, nullptr ) } {}
    constexpr unique_nonowned_ptr & operator=( unique_nonowned_ptr && other ) noexcept { ptr = std::exchange( other.ptr, nullptr ); return *this; }
    constexpr unique_nonowned_ptr & operator=( T * const other ) noexcept { ptr = other; return *this; }
    [[ gnu::pure ]] constexpr bool operator==( unique_nonowned_ptr const & other ) const noexcept = default;
    [[ gnu::pure ]] constexpr bool operator==( T const * const other ) const noexcept { return ptr == other; }
    [[ gnu::pure ]] constexpr T       * get()       noexcept { return ptr; }
    [[ gnu::pure ]] constexpr T const * get() const noexcept { return ptr; }
    [[ gnu::pure ]] constexpr T       & operator*()       noexcept { return *ptr; }
    [[ gnu::pure ]] constexpr T const & operator*() const noexcept { return *ptr; }
    [[ gnu::pure ]] constexpr T       * operator->()       noexcept { return ptr; }
    [[ gnu::pure ]] constexpr T const * operator->() const noexcept { return ptr; }

    constexpr explicit operator bool() const noexcept { return ptr != nullptr; }

    T * __restrict ptr{ nullptr };
}; // class unique_nonowned_ptr


////////////////////////////////////////////////////////////////////////////////
/// \class dirty_node_set
///
/// Which nodes a transaction has written, kept BESIDE the node pool rather than
/// as a bit inside each node.
///
/// A commit has to find the changed nodes.  With the bit in the node, finding
/// them means reading one byte out of every node in the tree - and on a
/// copy-on-write clone that read is also what faults each of those pages in, so
/// a commit of one changed node pays for the whole tree.  A bit per node is 8
/// KiB per 64 Ki nodes (a 32 MiB tree at 512-byte nodes), which the scan walks
/// as words, so the search for the changed nodes costs a few cache lines
/// instead of the pool.
///
/// The same argument as keeping an allocator's free list out of the blocks it
/// tracks, and it is the portable one: kernel-level dirty page tracking exists
/// on Linux and Windows but not on macOS.
////////////////////////////////////////////////////////////////////////////////

class dirty_node_set
{
public:
    using word_t = std::uint64_t;
    static constexpr std::uint32_t word_bits{ 64 };

    void reset( std::size_t nodes );          // size to `nodes`, all clean
    void grow ( std::size_t nodes );          // keep what is set, cover `nodes`
    void clear() noexcept;

    void set  ( std::uint32_t node ) noexcept;
    void unset( std::uint32_t node ) noexcept;
    [[ nodiscard ]] bool test( std::uint32_t node ) const noexcept;

    [[ nodiscard ]] std::uint32_t count() const noexcept;

    /// The first set node at or after `from`, or `past_the_end()` - so a commit
    /// walks what changed without looking at what did not.
    [[ nodiscard ]] std::uint32_t next_set( std::uint32_t from ) const noexcept;
    [[ nodiscard ]] std::uint32_t past_the_end() const noexcept;

private:
    // The library's own vector: this grows every time the node pool does, and
    // that is the operation it expands in place instead of reallocating.
    heap_vector<word_t> words_;
}; // class dirty_node_set

////////////////////////////////////////////////////////////////////////////////
/// \struct commit_options
///
/// How bptree_base::commit_to( target, scheduler, options ) cuts its copy up.
///
/// `nodes_per_chunk`: the copy is cut into chunks of about this many dirty
/// nodes each (the chunks are equal node ranges, so a chunk holds this many on
/// average). A commit of no more dirty nodes than this is one chunk, and one
/// chunk is the plain loop on the calling thread: the scheduler is not asked.
/// The default, 4096 nodes, is 16 MiB of copying with 4 KiB nodes: a few
/// milliseconds when the pages are in memory, where handing work to other
/// threads only costs. 0 makes every commit the plain loop.
////////////////////////////////////////////////////////////////////////////////

struct commit_options
{
    std::uint32_t nodes_per_chunk{ 4096 };
}; // struct commit_options

namespace detail
{
    //! Calls undo when an exception leaves the block it is declared in.
    template <typename Undo>
    class [[ nodiscard ]] on_failure
    {
    public:
        explicit on_failure( Undo const & undo ) noexcept : undo_{ undo } {}
        on_failure( on_failure const & ) = delete;
        ~on_failure() noexcept { if ( std::uncaught_exceptions() > exceptions_before_ ) [[ unlikely ]] undo_(); }

    private:
        Undo const undo_;
        int  const exceptions_before_{ std::uncaught_exceptions() };
    };
} // namespace detail

////////////////////////////////////////////////////////////////////////////////
// \class bptree_base
////////////////////////////////////////////////////////////////////////////////

class [[ gsl::Owner ]] bptree_base
{
public:
    using size_type       = std::size_t;
    using difference_type = std::make_signed_t<size_type>;
    using storage_result  = err::fallible_result<void, error>;

    static bool constexpr all_bulk_erase_keys_must_exist{ false };

    // The leaf front gap (leaf_node::start): a leaf's live entries may begin
    // past the front of its arrays, so entries are handed over at its front -
    // to or from a sibling, or on erasure - without moving the rest.
    //
    // Off by default, for every leaf type.  A tree opts in
    //  * per comparator, with a static constexpr bool leaf_front_gap{ true }
    //    member (detail::comparator_leaf_front_gap), and then a leaf has a gap
    //    iff
    //     * its in-node search is binary - use_linear_search_for_sorted_array
    //       is false for its capacity, which folds in the ISA, the key type and
    //       the comparator - and
    //     * its node is at least front_gap_min_node_size bytes;
    //  * or globally, with -DPSI_VM_BT_FRONT_GAP=1, which gives every leaf type
    //    a gap whatever its search or size.  -DPSI_VM_BT_FRONT_GAP=0 leaves the
    //    gap out of the build entirely - its helpers, a leaf's start and every
    //    branch that uses them - comparators that ask for it included.
    //
    // The cost is a runtime start on the address path of every key load in the
    // leaf, which cannot be issued until the leaf's header has arrived.  A
    // linear scan issues its loads back to back and overlaps their misses, and
    // waiting on start first costs it that overlap: with 512-byte nodes and
    // 4-byte keys (a scan) the gap is 8-10% slower in every measured operation.
    // A binary search waits on its first probe anyway and start hides behind
    // it, while the benefit grows with the number of entries a front handover
    // would otherwise move: with 4096-byte nodes and 4-byte keys insertion is
    // 4.5% and erasure 1.9% faster, lookup 5.9% slower, and with an indirect
    // (row-index) comparator at 4096 bytes it is about neutral.  An
    // application-level workload measured no difference either way.  Hence off
    // unless asked for, and where asked for only where those measurements say
    // it can pay; the size threshold lies between the two measured geometries.
    // PSI_VM_BT_RUNTIME_DISPATCH=1 lets an under-filled leaf scan whatever its
    // capacity; the rule still keys on the capacity.
    //
    // Only a leaf with a gap stores start: in the header's spare byte where
    // the header's fields leave one (node_header::spare_byte), and otherwise in
    // a byte right behind the header.  A leaf without a gap, and an inner node
    // (which never has one), read start as a compile-time 0
    // (node_header::live_start): no storage, every index into them compiles to
    // what a plain array's would, their keys begin right behind the header,
    // and every handover moves the entries it displaces.
    static constexpr std::uint16_t front_gap_min_node_size{ 2048 };

    bptree_base(                      ) noexcept;
    bptree_base( bptree_base const &  );  // COW copy (shares file-mapped pages)
    bptree_base( bptree_base       && ) noexcept = default;
    bptree_base & operator=( bptree_base && ) noexcept = default;

    // Commit dirty pages from this (COW) tree to the target.
    // Selective dirty-node copy: only nodes marked dirty (via mark_dirty() on
    // every mutation) are written into the target.  For memory-backed targets
    // the target's node pool is pre-grown first if the clone allocated new nodes.
    //
    // commit_to( target ) copies the dirty nodes in node order on the calling
    // thread.  When the pages are not in memory (a tree larger than RAM) every
    // touch is a blocking page fault taken one at a time, so the commit runs at
    // a storage queue depth of one; the overload taking a scheduler cuts the
    // copy into chunks that run on several threads, each with its own page fault
    // in flight.  The result in the target is the same either way.
    //
    // `Scheduler` has the shape of the C++26 std::execution::bulk: `sch.bulk( n, f )`
    // calls f( chunk ) once for every chunk in [0, n), in any order and from any
    // threads (the calling one included), and returns only after all of them
    // returned.  (A std::execution scheduler would be driven with
    // sync_wait( bulk( schedule( sch ), n, f ) ) in its place.)  f is noexcept and
    // takes no locks; the chunks are disjoint node ranges whose bounds are
    // multiples of dirty_node_set::word_bits, so no word of the target's dirty set
    // is shared between two chunks.
    //
    // The growth of the target's pool is all that can fail (it throws): it comes
    // first, so both trees are then as they were.
    void commit_to( bptree_base & target ) const;

    template <typename Scheduler>
    void commit_to( bptree_base & target, Scheduler && scheduler, commit_options const options = {} ) const
    {
        auto const plan{ commit_begin( target ) };
        if ( !plan.proceed )
            return;
        auto constexpr word_bits{ dirty_node_set::word_bits };
        auto const node_count{ plan.node_count };
        // A tree of no more nodes than one chunk cannot hold more dirty ones:
        // its dirty set is not counted.
        auto const chunks_wanted{ ( options.nodes_per_chunk && ( node_count > options.nodes_per_chunk ) ) ? ( commit_dirty_count() + options.nodes_per_chunk - 1 ) / options.nodes_per_chunk : 1U };
        // equal node ranges of whole words of the dirty sets
        auto const per_chunk{ ( chunks_wanted > 1 ) ? ( ( node_count + chunks_wanted - 1 ) / chunks_wanted + word_bits - 1 ) / word_bits * word_bits : node_count };
        if ( ( chunks_wanted > 1 ) && ( per_chunk < node_count ) )
        {
            scheduler.bulk( ( node_count + per_chunk - 1 ) / per_chunk, [ & ]( std::uint32_t const chunk ) noexcept
            {
                auto const first{ chunk * per_chunk };
                commit_copy_range( target, first, std::min( first + per_chunk, node_count ) );
            } );
        }
        else
            commit_copy_range( target, 0, node_count );
        commit_finish( target );
    }

    [[ gnu::pure ]] bool empty() const noexcept { return BOOST_UNLIKELY( size() == 0 ); }

    void clear() noexcept;

    // storage_allocation::up_front: see mem_mapping::map_file(). An insertion of
    // one value that cannot grow the pool leaves the tree as it was; one of many
    // values can leave some of them inserted (size() counts them).
    storage_result map_file  ( auto file, flags::named_object_construction_policy, header_info = {}, storage_allocation = storage_allocation::on_write ) noexcept;
    // huge_pages::yes backs the node pool with transparent huge pages where
    // the kernel allows it (see mem_mapping::map_memory()). It pays where
    // descents are bound by page walks (keys compared in the node, a pool well
    // past the TLB's reach), and costs memory; doc/huge_pages.md.
    storage_result map_memory( std::uint32_t initial_capacity_as_number_of_nodes = 0, header_info = {}, huge_pages = huge_pages::no ) noexcept;
    // map_memory() for a tree that will be COW cloned (see the copy
    // constructor): on Linux the node pool is memfd-backed, so a clone shares
    // its pages (dup + MAP_PRIVATE) instead of copying the whole pool up front.
    // Elsewhere it is exactly map_memory().
    storage_result map_cow_memory( std::uint32_t initial_capacity_as_number_of_nodes = 0, header_info = {}, huge_pages = huge_pages::no ) noexcept;

    std::span<std::byte> user_header_data() noexcept;

    bool has_attached_storage() const noexcept { return nodes_.has_attached_storage(); }

    // Footprint, in nodes: the ones the tree is actually using (all levels),
    // and the ones the pool holds - which is what is resident, less the
    // nodes_released(): the pool grows geometrically for bulk operations and
    // never shrinks, and a freed node stays resident until
    // release_free_nodes() hands its page back.
    [[ gnu::pure, nodiscard ]] std::uint32_t nodes_used    () const noexcept;
    [[ gnu::pure, nodiscard ]] std::uint32_t nodes_reserved() const noexcept;
    [[ gnu::pure, nodiscard ]] std::uint32_t nodes_released() const noexcept { return static_cast<std::uint32_t>( released_.size() ); }

    // Return the memory of free nodes to the OS, without renumbering a single
    // node: a node is a fixed slot of a contiguous pool, so the pages of free
    // nodes can be dropped from under them in place (see
    // doc/b+tree_occupancy_and_variants.md).  Takes whole pages only - every
    // node on the page free - which with page sized nodes is every free node,
    // and with smaller ones only runs of free neighbours; from a pool backed by
    // huge pages, whole huge pages only (see
    // mem_mapping::release_granularity()).  A released node
    // leaves the free list (a dropped page would lose its links) for a set
    // beside the pool, which new_node() and reserve_additional() draw on once
    // the free list runs dry, reinitialising the node; the next write faults
    // its page back in.  Nothing is released from file backed storage, nor
    // from shared storage while a COW clone of this tree (or the tree this is
    // a clone of) is alive, where that would pull pages from under it - see
    // mem_mapping::release_pages().
    //
    // When it runs (see doc/b+tree_occupancy_and_variants.md for the numbers):
    //  * explicitly: this call, and compact(), which ends with it;
    //  * automatically after the bulk operations that free many nodes at
    //    once - erase( first, last ), erase_sorted*(), merge() - once the nodes
    //    they have freed since the last release (counted by the free list's
    //    count across each, never per node) reach
    //        max( nodes per page, pool / auto_release_pool_share, free nodes / 2 )
    //    and no COW clone shares the pool;
    //  * never from single-key erase(), which does not even count: its code
    //    is what it was before release existed;
    //  * not after bulk insertion: the free nodes it leaves are the pool's
    //    growth headroom, which the next insertion takes.
    // A release costs a system call per run of neighbouring free pages - on
    // Windows a reset per run plus one working set call for all of them, on
    // Linux 6.13 on one process_madvise() per 1024 runs (see
    // mem_mapping::release_pages()): ~0.2-2 us a run, several times what
    // erasing a node costs, which is why it is batched and why only a batch
    // can see which pages are entirely free.
    // Its bookkeeping is a scan of the pool (~1 ns a node), which the pool
    // share bounds per freed node, and a walk of the whole free list (a cache
    // miss per free node), which the half bounds: the walk is never mostly
    // over nodes an earlier release found it could not release (small nodes
    // whose page neighbours are live).  A tree which shares its pool with a
    // live COW clone is either the source, which may not release, or the
    // clone, whose commit_to() writes every node it released back into the
    // target: an automatic release there would be work thrown away.
    // Returns how many nodes it released.
    std::uint32_t release_free_nodes();
    // The automatic release's own test, for the tree whose pool has just
    // stopped being shared: bulk erasures made in a COW clone could not
    // release there, and commit_to() hands the nodes they freed, and their
    // count, to the target - which can release them once the clone is gone.
    // Releases when the count has reached the threshold above (a constant
    // time check when it has not), and returns how many nodes it released.
    std::uint32_t release_free_nodes_if_due() noexcept;
    static constexpr std::uint32_t auto_release_pool_share{ 16 };
    // ...and the ones a commit_to() would copy, which is what a COW clone of
    // this tree costs to commit.  A tree nobody has mutated owes nothing.
    [[ gnu::pure, nodiscard ]] std::uint32_t nodes_dirty   () const noexcept;
    [[ nodiscard ]] static constexpr std::uint32_t node_byte_size() noexcept { return node_size; }
    // The node pool as bytes: its address and extent, for whoever needs to talk
    // to the OS about these pages (dirty tracking, advice, residency).
    [[ gnu::pure, nodiscard ]] std::span<std::byte const> node_pool_bytes() const noexcept;

protected:
    // TODO make this properly configurable (a template parameter)
    // -DPSI_VM_BT_NODE_SIZE=n overrides both branches below.  The two shipping
    // geometries are an order of magnitude apart in how many values a node
    // holds, and that count - not the byte size - is what the intra-node search
    // dispatch and the occupancy numbers turn on, so the sizes in between have
    // to be reachable for a sweep to say where the crossovers actually are.
#if defined( PSI_VM_BT_NODE_SIZE )
    static constexpr std::uint16_t node_size{ PSI_VM_BT_NODE_SIZE };
#elif PSI_VM_BT_PAGE_SIZED_NODES // favoring TLB and disk access related issues
    static constexpr std::uint16_t node_size
    {
#   if ( defined( __APPLE__ ) && defined( __aarch64__ ) ) // Quickfix: CPU and especially RSS memory spike regressions with full Apple Silicon 16kB node sizes, TODO investigate properly
        4096
#   else
        page_size
#   endif
    };
#else // favoring CPU cache & branch prediction (linear scans w/ trivial data and comparators)
    // 512 measured better than 256 at every tree size on x64 and Apple
    // Silicon (in-memory random-find sweep, 100k..32M uint32/uint64 keys):
    // one level less depth at equal-or-better intra-node search cost.
    static constexpr std::uint16_t node_size{ 512 };
#endif

    using depth_t = std::uint8_t;

    // Overflow policy: hand values to a sibling with room before splitting.
    // On by default: a tree that is only ever built settles at ~70% occupancy
    // under random insertion and 50% under sequential, and one that is built
    // and then modified decays back toward the former; relieving first holds
    // it near 90%. See relieve_into_sibling for the mechanism and its cost.
    // Define PSI_VM_BT_REDISTRIBUTE_ON_OVERFLOW=0 to get plain split-on-full.
    static bool constexpr redistribute_on_overflow
    {
#if defined( PSI_VM_BT_REDISTRIBUTE_ON_OVERFLOW )
        PSI_VM_BT_REDISTRIBUTE_ON_OVERFLOW != 0
#else
        true
#endif
    };

    template <auto value>
    // ceil( m / 2 )
    static constexpr auto ihalf_ceil{ static_cast<decltype( value )>( ( value + 1 ) / 2 ) };

    struct [[ nodiscard, clang::trivial_abi ]] node_slot // instead of node pointers we store offsets - slots in the node pool
    {
        using value_type = std::uint32_t;
        static node_slot const null;
        value_type index{ static_cast<value_type>( -1 ) }; // in-pool index/offset
        [[ gnu::pure ]] value_type operator*() const noexcept { BOOST_ASSUME( index != null.index ); return index; }
        [[ gnu::pure ]] bool operator==( node_slot const other ) const noexcept { return this->index == other.index; }
        [[ gnu::pure ]] explicit operator bool() const noexcept { return index != null.index; }
    }; // struct node_slot

    struct [[ nodiscard, clang::trivial_abi ]] node_header
    {
        static auto constexpr minimum_header_size{ 3 * sizeof( node_slot ) + 2 * sizeof( /*minimum size_type*/ std::uint8_t ) };
        using size_type = typename boost::uint_value_t<node_size - minimum_header_size>::least;

        // At minimum we need a single-linked/directed list in the vertical/depth
        // and horizontal/breadth directions (and the latter only for the leaf
        // level - to have a connected sorted 'list' of all the values).
        // However having a precise vertical back/up-link (parent_child_idx):
        // * speeds up walks up the tree [as the parent (separator) key slots do
        //   not have to be searched for]
        // * simplifies code (enabling several functions to become independent
        //   of the comparator - no longer need searching - and moved up into
        //   the base b+tree classes)
        // * while at the same time being a negligible overhead considering we
        //   are targeting much larger (page or at least n*cacheline-size sized)
        //   nodes.
        node_slot parent  {};
        node_slot left    {};
        node_slot right   {};
        // --- the counted fields ---
        // Bounds from node_size alone, since the header cannot see Key.
        // Children always cost a slot each, so their bound does not depend on
        // the key width.
        static constexpr auto max_entries_ { std::uint32_t{ node_size - minimum_header_size } };
        static constexpr auto max_children_{ max_entries_ / ( 1 + sizeof( node_slot ) ) + 1 };
        using child_index_type = typename boost::uint_value_t<max_children_>::least;

        // Largest first, so no field is padded to its successor's alignment.
        size_type        num_vals        {};
        child_index_type parent_child_idx{};

        // --- the spare byte ---
        // Whether the fields above leave padding at the end of the header,
        // measured on a struct of the same fields in the same order rather
        // than assumed of an ABI (MSVC never reuses a base's tail padding for
        // a derived type's members, so only a member of the header itself can
        // occupy it).  With 256- and 512-byte nodes they add up to 14 and 15
        // bytes of a 16-byte header, with 2048- and 4096-byte ones to all 16.
        struct fields_layout { node_slot parent, left, right; size_type num_vals; child_index_type parent_child_idx; };
        static constexpr std::size_t fields_size   { 3 * sizeof( node_slot ) + sizeof( size_type ) + sizeof( child_index_type ) };
        static constexpr bool        has_spare_byte{ sizeof( fields_layout ) > fields_size };
        struct no_spare_byte {};
        // A byte of that padding when there is one, and nothing otherwise, so
        // the header's size is the same either way.  Only a leaf type with a
        // front gap uses it, for its start (leaf_node::start()); every other
        // node type leaves it 0 and reads no start at all.
        PSI_NO_UNIQUE_ADDRESS std::conditional_t<has_spare_byte, std::uint8_t, no_spare_byte> spare_byte{};

        static constexpr bool front_gap{ false }; // a leaf type with a gap says so (and an inner node never has one)

        // Each counted field is the smallest standard integer type that holds
        // its range, and none of them is a bitfield.  num_vals (and a gap
        // leaf's start) are read on every visit to a node and num_vals is
        // written by every insertion and erasure; packed into one word they
        // become a shift-and-mask on every read and a read-modify-write on
        // every write, which measures at up to 37% on insertion (512-byte
        // nodes, x86-64 Linux) against one entry per node saved.  Natural types
        // keep every access a single load or store, and the header is simply
        // what they add up to.

        [[ gnu::pure ]] bool is_root() const noexcept { return !parent; }

        // Where a node's live entries begin in its storage arrays: at the front
        // gap of a leaf type that has one, and at a compile-time 0 for every
        // other node type - which stores no start, so its keys (and an inner
        // node's children) are addressed from the node's address alone.  A
        // runtime start sits on the address path of every key load: a search
        // cannot issue its first probe into a node until the node's header has
        // arrived, so a descent pays that once, at the leaf, rather than at
        // every level.  Same type as the stored field, so every index computed
        // from it promotes exactly as one computed from the field.
        [[ gnu::pure ]] constexpr std::uint8_t live_start( this auto const & self ) noexcept
        {
            if constexpr ( std::remove_cvref_t<decltype( self )>::front_gap ) { return self.start(); }
            else                                                                { return 0;            }
        }

        // A node's own view of its entries.  The live ones begin at
        // live_start() (a leaf's front gap), so every index into them goes
        // through here rather than through the storage arrays - which the node
        // types therefore name for what they are: keys_ and children_.  Defined
        // once, here, for every node type: `self` is the derived node, which is
        // where the arrays and the key type live.
        [[ gnu::pure ]] constexpr decltype( auto ) key( this auto & self, auto const i ) noexcept { return ( self.keys_[ self.live_start() + i ] ); }
        [[ gnu::pure ]] constexpr auto keys( this auto & self ) noexcept
        {
            BOOST_ASSUME( std::size_t{ self.live_start() } + self.num_vals <= self.max_values );
            return std::span{ &self.keys_[ self.live_start() ], static_cast<std::size_t>( self.num_vals ) };
        }
        [[ gnu::pure ]] constexpr auto children( this auto & self ) noexcept
        {
            BOOST_ASSUME( self.num_vals <= self.max_values );
            // only an inner node has children, and an inner node has no gap
            if constexpr ( requires{ self.children_; } ) return std::span{ &self.children_[ 0 ], static_cast<std::size_t>( self.num_vals + 1U ) };
            else                                         return std::array<node_slot, 0>{};
        }
        [[ gnu::pure ]] constexpr size_type num_chldrn( this auto const & self ) noexcept
        {
            if constexpr ( requires{ self.children_; } ) { BOOST_ASSUME( self.num_vals ); return static_cast<size_type>( self.num_vals + 1U ); }
            else                                         return 0;
        }

        // A node carries no dirty bit: which nodes a transaction wrote is the
        // tree's dirty_node_set, see the class comment there.

#   ifndef __clang__ // https://github.com/llvm/llvm-project/issues/36032
        // merely to prevent slicing (in return-node-by-ref cases)
        constexpr explicit node_header( node_header const & ) noexcept = default;
        constexpr explicit node_header( node_header &&      ) noexcept = default;

        constexpr node_header            (                     ) noexcept = default;
        constexpr node_header & operator=( node_header &&      ) noexcept = default;
        constexpr node_header & operator=( node_header const & ) noexcept = default;
#   endif
    }; // struct node_header
    using node_size_type = node_header::size_type;

    // The header is exactly its fields - the spare byte, when there is one,
    // sits in what would otherwise be padding.
    static_assert( sizeof( node_header ) == sizeof( node_header::fields_layout ) );
    PSI_WARNING_DISABLE_PUSH()
    PSI_WARNING_GCC_OR_CLANG_DISABLE( -Winvalid-offsetof )
    static_assert( !node_header::has_spare_byte || ( offsetof( node_header, spare_byte ) == node_header::fields_size ) );
    PSI_WARNING_DISABLE_POP()

    // Where a leaf with a front gap stores its start: in the header's spare
    // byte when it has one, and otherwise in the first byte behind the header
    // - which is where leaf_node places it (and asserts).  free() clears that
    // byte along with the header, so a recycled node enters service as a leaf
    // without a gap.
    static std::size_t constexpr front_gap_start_offset{ node_header::has_spare_byte ? node_header::fields_size : sizeof( node_header ) };
    // that byte of any node, whatever its type
    static std::uint8_t & front_gap_start_of( node_header & node ) noexcept { return reinterpret_cast<std::uint8_t *>( &node )[ front_gap_start_offset ]; }

public: // the leaf geometry and the front gap policy, which follow from Key
    // Where a leaf's keys begin: right behind the header - and behind a start
    // byte of the leaf's own if it has a front gap but the header has no
    // spare byte to hold its start - aligned for the key.  An upper bound,
    // whatever an ABI makes of the header's tail padding.
    static constexpr std::size_t leaf_keys_offset( std::size_t const key_align, bool const front_gap ) noexcept
    {
        return align_up( sizeof( node_header ) + ( front_gap && !node_header::has_spare_byte ), key_align );
    }
    // How many values a leaf holds: what is left of the node from there.
    static constexpr node_size_type leaf_capacity( std::size_t const key_size, std::size_t const key_align, bool const front_gap ) noexcept
    {
        return static_cast<node_size_type>( ( node_size - leaf_keys_offset( key_align, front_gap ) ) / key_size );
    }

    // Whether the leaves of a tree of Key ordered by Comparator carry a front
    // gap - see front_gap_min_node_size for the rule and its basis.  Decided
    // on the capacity a leaf with a gap has.
    template <typename Key, typename Comparator>
    static bool constexpr leaf_front_gap
    {
#   if defined( PSI_VM_BT_FRONT_GAP )
        PSI_VM_BT_FRONT_GAP != 0
#   else
        detail::comparator_leaf_front_gap<Comparator> &&
        ( node_size >= front_gap_min_node_size ) &&
        !use_linear_search_for_sorted_array<Comparator, Key, leaf_capacity( sizeof( Key ), alignof( Key ), true )>
#   endif
    };

public: //...mrmlj...needs to be public for does_not_hold_addresses<> specialization at namespace scope
    struct alignas( node_size ) node_placeholder : node_header {};
    struct alignas( node_size ) free_node        : node_header {};
protected:

    // SCARY iterator parts
    struct iter_pos
    {
        node_slot      node        {};
        node_size_type value_offset{};
        [[ gnu::pure ]]
        bool operator==( this iter_pos const self, iter_pos const other ) noexcept { return ( self.node == other.node ) && ( self.value_offset == other.value_offset ); }
    };

    class [[ clang::trivial_abi, gsl::Pointer ]] base_iterator;
    class [[ clang::trivial_abi, gsl::Pointer ]] base_random_access_iterator;

    struct insert_pos_t { node_slot node; node_size_type next_insert_offset; }; // TODO 'merge' with iter_pos

    struct find_pos0 // msvc pass-in-reg facepalm
    {
        node_size_type pos        : ( sizeof( node_size_type ) * CHAR_BIT - 1 );
        node_size_type exact_find : 1;
    };
    struct find_pos1
    {
        node_size_type pos;
        bool           exact_find;
    };

    struct header // or persisted data members
    {
        node_slot             root_;
        node_slot             first_leaf_;
        node_slot             last_leaf_;
        node_slot             free_list_;
        node_slot::value_type free_node_count_{};
        size_t                size_ {};
        depth_t               depth_{};
    }; // struct header

    using node_pool = vm::vm_vector<node_placeholder, node_slot::value_type>;

protected:
    void swap( bptree_base & other ) noexcept;

    base_iterator make_iter( iter_pos ) noexcept;
    base_iterator make_iter( node_slot, node_size_type offset ) noexcept;
    base_iterator make_iter( node_header const &, node_size_type offset ) noexcept;
    base_iterator make_iter( insert_pos_t ) noexcept;

    [[ gnu::pure ]] iter_pos begin_pos() const noexcept;
    [[ gnu::pure ]] iter_pos   end_pos() const noexcept;

    [[ gnu::pure ]] base_iterator begin() noexcept;
    [[ gnu::pure ]] base_iterator end  () noexcept;

    [[ gnu::pure ]] base_random_access_iterator ra_begin() noexcept;
    [[ gnu::pure ]] base_random_access_iterator ra_end  () noexcept;

    [[ gnu::pure ]] size_type size() const noexcept { return hdr().size_; }

    [[ gnu::pure ]] node_slot::value_type used_number_of_nodes() const noexcept;

    // The parts of commit_to(): the header copy and pool growth, the copy of the
    // dirty nodes of [first, end) (writes only those nodes of the target and its
    // dirty bits of that range), and the release-set merge.
    struct commit_plan { bool proceed; node_slot::value_type node_count; };
    [[ nodiscard ]] commit_plan commit_begin( bptree_base & target ) const;
    [[ nodiscard ]] std::uint32_t commit_dirty_count() const noexcept;
    void commit_copy_range( bptree_base & target, node_slot::value_type first, node_slot::value_type end ) const noexcept;
    void commit_finish( bptree_base & target ) const noexcept;

    PSI_COLD node_header & create_root();

    [[ gnu::pure ]] static bool underflowed( auto const & node ) noexcept { return node.num_vals < node.min_values; }
    [[ gnu::pure ]] static bool can_borrow ( auto const & node ) noexcept { return node.num_vals > node.min_values; }

    [[ gnu::pure ]] depth_t    leaf_level(                     ) const noexcept;
    [[ gnu::pure ]] bool    is_leaf_level( depth_t const level ) const noexcept;

    void free     ( node_header & ) noexcept;
    void free_leaf( node_header & ) noexcept;

    void reserve_additional( node_slot::value_type additional_nodes );
    void reserve           ( node_slot::value_type new_capacity_in_number_of_nodes );
    // At least so many free nodes: what follows a change of the tree must not
    // have to grow the pool, which can fail. May relocate the pool.
    void ensure_free_nodes ( node_slot::value_type const count ) { if ( hdr().free_node_count_ < count ) [[ unlikely ]] reserve_additional( count ); }
    // Frees the leaves of a chain that is not a part of the tree.
    void free_chain        ( node_slot first ) noexcept;

    [[ gnu::pure ]] header       & hdr()       noexcept;
    [[ gnu::pure ]] header const & hdr() const noexcept { return const_cast<bptree_base &>( *this ).hdr(); }

    node_slot first_leaf() const noexcept { return hdr().first_leaf_; }

    // The entries, a leaf's front gap included, fit the array.  Only a leaf
    // type can have a gap - an inner node's children are indexed by their
    // parent_child_idx, which a gap would have to be folded into - and a node
    // type without one stores no start: it reads a compile-time 0.
    static void verify( auto const & node ) noexcept
    {
        BOOST_ASSUME( std::size_t{ node.live_start() } + node.num_vals <= node.max_values );
        // also used for underflowing nodes and (most problematically) for root nodes 'interpreted' as inner nodes...TODO...
        //BOOST_ASSUME( node.num_vals >= node.min_values );
    }
    static void verify_min_max( auto const & node ) noexcept
    { // temporary wrkrnd version for the comment above in version()
        verify( node );
        BOOST_ASSUME( node.num_vals >= node.min_values );
    }


    // How many entries the node type actually being worked on holds. Leaf and
    // inner capacities are not interchangeable: they already differ for a set
    // (the inner node spends space on child slots), and a map inverts which of
    // the two is larger.  It lives here, on the non-dependent base, so that
    // unqualified lookup finds it from the class templates below - it needs
    // nothing from the key type.
    template <typename N>
    static node_size_type constexpr node_capacity{ std::remove_cvref_t<N>::max_values };

protected:


    template <auto array>
    static constexpr node_size_type size( auto const & node ) noexcept
    {
        if constexpr ( requires{ &(node.*array) == &node.keys_; } ) return node.num_vals;
        else                                                       return node.num_chldrn();
    }

    template <auto array>
    static auto rshift( auto & node, node_size_type const start_offset, node_size_type const end_offset ) noexcept
    {
        auto const max{ std::size( node.*array ) - node.live_start() };
        BOOST_ASSUME(   end_offset <= max        );
        BOOST_ASSUME( start_offset  < max        );
        BOOST_ASSUME( start_offset  < end_offset );
        auto const begin{ &(node.*array)[ node.live_start() + start_offset ] };
        auto const end  { &(node.*array)[ node.live_start() +   end_offset ] };
        auto const new_begin{ std::shift_right( begin, end, 1 ) };
        BOOST_ASSUME( new_begin == begin + 1 );
        return std::span{ new_begin, end };
    }
    template <auto array> static auto rshift( auto & node, node_size_type const offset ) noexcept { return rshift<array>( node, offset, size<array>( node ) ); }
    template <auto array> static auto rshift( auto & node                              ) noexcept { return rshift<array>( node, 0                           ); }
    template <auto array>
    static auto lshift( auto & node, node_size_type const start_offset, node_size_type const end_offset ) noexcept
    {
        auto const max{ std::size( node.*array ) - node.live_start() };
        BOOST_ASSUME(   end_offset <= max        );
        BOOST_ASSUME( start_offset  < max        );
        BOOST_ASSUME( start_offset  < end_offset );
        auto const begin{ &(node.*array)[ node.live_start() + start_offset ] };
        auto const end  { &(node.*array)[ node.live_start() +   end_offset ] };
        auto const new_end{ std::shift_left( begin, end, 1 ) };
        BOOST_ASSUME( new_end == end - 1 );
        return std::span{ begin, new_end };
    }
    template <auto array> static auto lshift( auto & node, node_size_type const offset ) noexcept { return lshift<array>( node, offset, size<array>( node ) ); }
    template <auto array> static auto lshift( auto & node                              ) noexcept { return lshift<array>( node, 0                           ); }

    // A node's entry is not necessarily just its key: a map's leaf carries a
    // parallel array of mapped values, and the two are one entry - always moved
    // and shifted together, by the same indices.  A node's child slots are
    // deliberately NOT part of this: moving those has to re-index and dirty
    // every child touched, which is move_chldrn's job.
    template <typename N> static bool constexpr has_mapped_values{ requires( N & n ) { n.values; } };

    template <typename N> static void rshift_entries( N & node, auto... args ) noexcept
    {
        rshift<&N::keys_>( node, args... );
        if constexpr ( has_mapped_values<N> ) rshift<&N::values>( node, args... );
    }
    template <typename N> static void lshift_entries( N & node, auto... args ) noexcept
    {
        lshift<&N::keys_>( node, args... );
        if constexpr ( has_mapped_values<N> ) lshift<&N::values>( node, args... );
    }
    // shift a half-open entry range by 'distance' slots, the whole entry moving
    template <typename N>
    static void shift_entries_left( N & node, auto const first, auto const last, auto const distance ) noexcept
    {
        std::shift_left( &node.key( first ), &node.key( last ), distance );
        if constexpr ( has_mapped_values<N> ) std::shift_left( &node.values[ node.live_start() + first ], &node.values[ node.live_start() + last ], distance );
    }
    template <typename N>
    static void shift_entries_right( N & node, auto const first, auto const last, auto const distance ) noexcept
    {
        std::shift_right( &node.key( first ), &node.key( last ), distance );
        if constexpr ( has_mapped_values<N> ) std::shift_right( &node.values[ node.live_start() + first ], &node.values[ node.live_start() + last ], distance );
    }

#if PSI_VM_BT_FRONT_GAP_COMPILED
    // The front gap.  Only a leaf type carries one (see verify), and every
    // path that writes behind a node's entries either reckons with it or
    // closes it first: 'full' means num_vals == max_values, but a node with a
    // gap has only max_values - start - num_vals slots behind its entries.
    //
    // Every helper below is for a leaf type with a gap only: each of their
    // callers branches on the node type's front_gap at compile time and does
    // the plain array operation for every other node type.  Without the gap
    // in the build (PSI_VM_BT_FRONT_GAP=0) none of them exists.

    // the widest gap a leaf's 8-bit start can hold (see leaf_node::start())
    static constexpr std::uint32_t max_front_gap{ std::numeric_limits<std::uint8_t>::max() };

    // the one writer of start
    template <typename N>
    static constexpr void set_start( N & node, auto const value ) noexcept
    {
        static_assert( N::front_gap );
        node.start_byte() = static_cast<std::uint8_t>( value );
    }

    // Room behind a node's entries - what an append at key( num_vals ) can use.
    template <typename N>
    [[ gnu::pure ]] static constexpr node_size_type tail_room( N const & node ) noexcept
    {
        static_assert( N::front_gap );
        verify( node );
        return static_cast<node_size_type>( node.max_values - node.start() - node.num_vals );
    }

    // Make room at logical position 'pos' by moving the entries BELOW it one
    // slot down into the gap, instead of the entries above it one slot up.  The
    // free slot lands at the same logical position either way; this direction
    // moves 'pos' entries rather than 'num_vals - pos', and it is the only one
    // available once a leaf's entries reach the end of their array.  Expects
    // num_vals to count the opened slot already, as rshift_entries does.
    template <typename N>
    static void open_slot_from_front( N & node, node_size_type const pos ) noexcept
    {
        static_assert( N::front_gap );
        BOOST_ASSUME( node.start() > 0 );
        // one slot further in, the entries below 'pos' step back down into it
        set_start( node, node.start() - 1 );
        shift_entries_left( node, 0, pos + 1, 1 );
    }

    // Open 'count' slots in front of a leaf's entries: the gap supplies what it
    // can and only the deficit is shifted.  Expects room for num_vals + count
    // entries, and leaves num_vals to the caller.
    template <typename N>
    static void open_front( N & node, node_size_type const count ) noexcept
    {
        static_assert( N::front_gap );
        BOOST_ASSUME( node.num_vals + count <= N::max_values );
        if ( node.start() >= count ) {
            set_start( node, node.start() - count );
            return;
        }
        auto const deficit{ static_cast<node_size_type>( count - node.start() ) };
        shift_entries_right( node, 0, node.num_vals + deficit, deficit );
        set_start( node, 0 );
    }

    // Retire a leaf's first 'count' entries (already moved out or destroyed):
    // they become gap when the gap can hold them, and are closed over
    // otherwise.  Takes them out of num_vals too, in the same step, so that
    // start + num_vals never runs past the array - not even between this and
    // the caller's next line.
    template <typename N>
    static void drop_front( N & node, node_size_type const count ) noexcept
    {
        static_assert( N::front_gap );
        BOOST_ASSUME( count <= node.num_vals );
        if ( node.start() + count <= max_front_gap ) {
            set_start( node, node.start() + count );
        } else {
            shift_entries_left( node, 0, node.num_vals, count );
        }
        node.num_vals -= count;
    }

    // Move a node's entries back to the front of their array, closing the gap -
    // for the paths that fill a node towards capacity, to which a gap is worth
    // nothing.  Every logical index is preserved.
    template <typename N>
    void recentre( N & node ) noexcept
    {
        static_assert( N::front_gap );
        if ( !node.start() ) [[ likely ]]
            return;
        auto const base{ node.start() };
        set_start( node, 0 );
        shift_entries_left( node, 0, base + node.num_vals, base );
        mark_dirty( node );
    }
#endif // PSI_VM_BT_FRONT_GAP_COMPILED

    template <typename N>
    void rshift_chldrn( N & parent, auto... args ) noexcept {
        auto const shifted_children{ rshift<&N::children_>( parent, static_cast<node_size_type>( args )... ) };
        for ( auto ch_slot : shifted_children )
        {
            auto & child{ node( ch_slot ) };
            child.parent_child_idx++;
            mark_dirty( child );
        }
    }
    template <typename N>
    void lshift_chldrn( N & parent, auto... args ) noexcept {
        auto const shifted_children{ lshift<&N::children_>( parent, static_cast<node_size_type>( args )... ) };
        for ( auto ch_slot : shifted_children )
        {
            auto & child{ node( ch_slot ) };
            child.parent_child_idx--;
            mark_dirty( child );
        }
    }

    void rshift_sibling_parent_pos( node_header & node ) noexcept;
    void update_right_sibling_link( node_header const & left_node, node_slot left_node_slot ) noexcept;
    void unlink_and_free_node( node_header & node, node_header & cached_left_sibling ) noexcept;
    void unlink_and_free_leaf( node_header & leaf, node_header & cached_left_sibling ) noexcept;
    void unlink_and_free_leaf( node_header & leaf ) noexcept; // also the leftmost one (but not a lone root)

    void unlink_left ( node_header & nd ) noexcept;
    void unlink_right( node_header & nd ) noexcept;
    void link( node_header & left, node_header & right ) const noexcept;

    [[ gnu::sysv_abi ]]
    std::pair<node_slot, node_slot> new_spillover_node_for( node_header & existing_node );

    node_placeholder & new_root( node_slot left_child, node_slot right_child );

    template <typename NodeType, typename SourceNode>
    static NodeType & as( SourceNode & slot ) noexcept
    {
        static_assert( sizeof( NodeType ) == sizeof( slot ) || std::is_same_v<NodeType const, node_header const> );
        return static_cast<NodeType &>( static_cast<node_header &>( slot ) );
    }
    template <typename NodeType, typename SourceNode>
    static NodeType const & as( SourceNode const & slot ) noexcept { return as<NodeType>( const_cast<SourceNode &>( slot ) ); }

    [[ gnu::pure ]] node_placeholder       & node( node_slot const offset )       noexcept { return nodes_[ *offset ]; }
    [[ gnu::pure ]] node_placeholder const & node( node_slot const offset ) const noexcept { return nodes_[ *offset ]; }

    auto       & root()       noexcept { return node( hdr().root_ ); }
    auto const & root() const noexcept { return const_cast<bptree_base &>( *this ).root(); }

    template <typename N> N       & node( node_slot const offset )       noexcept { return as<N>( node( offset ) ); }
    template <typename N> N const & node( node_slot const offset ) const noexcept { return as<N>( node( offset ) ); }

    template <typename N> N       & right( N const & nd )       noexcept { return node<N>( nd.right ); }
    template <typename N> N const & right( N const & nd ) const noexcept { return node<N>( nd.right ); }
    template <typename N> N       & left ( N const & nd )       noexcept { return node<N>( nd.left  ); }
    template <typename N> N const & left ( N const & nd ) const noexcept { return node<N>( nd.left  ); }

    [[ gnu::pure ]] bool      is_my_node( node_header const & ) const noexcept;
    [[ gnu::pure ]] node_slot slot_of   ( node_header const & ) const noexcept;

    static bool full( auto const & node ) noexcept { 
        BOOST_ASSUME( node.num_vals <= node.max_values );
        return node.num_vals == node.max_values;
    }

    [[ nodiscard ]] node_placeholder & new_node();

    template <typename N>
    [[ nodiscard ]] N & new_node() { return as<N>( new_node() ); }

    void reset() noexcept;

    void set_first_leaf( header &, node_slot ) noexcept;
    void set_last_leaf ( header &, node_slot ) noexcept;

private:
    auto header_data() noexcept { return vm::header_data<header>( nodes_.user_header_data() ); }

    header & get_hdr() noexcept;

    void assign_nodes_to_free_pool( node_slot::value_type starting_node ) noexcept;

    // Put up to 'count' released nodes back on the free list (see
    // release_free_nodes()).
    void reclaim_released( node_slot::value_type count ) noexcept;
    // A released node as a freshly freed one would be: its released page
    // reads back unspecified bytes (see mem_mapping::release_pages()), which
    // are not a null link.
    node_header & reinitialise_released( node_slot ) noexcept;
    // Whether another tree may be reading this one's pages (see cow_group).
    [[ gnu::pure ]] bool shares_pages() const noexcept { return cow_group_.shared(); }

    void init_fresh_pool( std::uint32_t initial_capacity_as_number_of_nodes ) noexcept;

    void update_leaf_list_ends( node_header & removed_leaf ) noexcept;


    void update_cached_pointers() noexcept;
    void update_dbg_helpers() noexcept;

protected:
    // Records what a mutation did to the storage, so const like the node
    // mutators that call it.  The bit lives in dirty_ (see dirty_node_set), not
    // in the node.  Prefer the slot overload wherever the caller already knows
    // which node it is holding: deriving the slot back from the address is
    // needless there.
    void mark_dirty( node_slot   const   slot ) const noexcept { dirty_.set( *slot ); }
    void mark_dirty( node_header const & node ) const noexcept { mark_dirty( slot_of( node ) ); }
    void mark_dirty( [[ maybe_unused ]] node_header const & node, node_slot const slot ) const noexcept
    {
        BOOST_ASSERT_MSG( slot_of( node ) == slot, "the slot does not name the node being marked" );
        mark_dirty( slot );
    }

    mutable dirty_node_set dirty_; // which nodes this tree has written - see dirty_node_set
    unique_nonowned_ptr<header> p_hdr_; // cached pointer to header in mapped storage (compilers/clang still unable to fully optimize away the vm::header_data code)
    node_pool nodes_;
    // Free nodes whose pages release_free_nodes() handed back, ascending (so
    // the one new_node() takes, the back, is the highest).  Not persisted:
    // file backed storage never releases.
    heap_vector<node_slot> released_;

    // The automatic release (see release_free_nodes()): a bulk operation
    // notes what it has freed, by the free list count it started from, and
    // once enough has been freed since the last release the free nodes are
    // released.  Nothing on the single-key paths calls it.
    void note_bulk_free( node_slot::value_type free_nodes_before ) noexcept;
    node_slot::value_type freed_in_bulk_{ 0 }; // since the last release (not persisted)

    // How many trees map one pool's pages: a tree and every COW clone made of
    // it (and of those) share one count, allocated by the first clone.  It
    // cannot live in the pool's own header, which a clone maps copy-on-write
    // (its increment would land in its private copy) and which the source may
    // unmap before its clones.
    // (macOS: releasing memory a clone shares is inert rather than harmful -
    // see mem_mapping::can_release_pages() - so there is nothing to count, and
    // the group is an empty stand-in with the same interface.)
#if defined( __APPLE__ )
    class cow_group
    {
    public:
        void join ( cow_group const & ) noexcept {}
        void leave(                   ) noexcept {}
        [[ gnu::const ]] static constexpr bool shared() noexcept { return false; }
        void swap ( cow_group &       ) noexcept {}
    }; // class cow_group
#else
    class cow_group
    {
    public:
        constexpr cow_group() noexcept = default;
        cow_group( cow_group && other ) noexcept : members_{ other.members_.exchange( nullptr, std::memory_order_relaxed ) } {}
        cow_group & operator=( cow_group && other ) noexcept { swap( other ); other.leave(); return *this; }
        ~cow_group() noexcept { leave(); }

        // Join the group of 'source' (a const tree being cloned, possibly by
        // several threads at once), creating it on the first clone.
        void join( cow_group const & source );
        void leave() noexcept;
        [[ gnu::pure ]] bool shared() const noexcept
        {
            auto const members{ members_.load( std::memory_order_acquire ) };
            return members && ( members->load( std::memory_order_acquire ) > 1 );
        }
        void swap( cow_group & other ) noexcept
        {
            auto const mine{ members_.load( std::memory_order_relaxed ) };
            members_.store( other.members_.exchange( mine, std::memory_order_relaxed ), std::memory_order_relaxed );
        }

    private:
        mutable std::atomic<std::atomic<std::uint32_t> *> members_{ nullptr };
    }; // class cow_group
#endif
    PSI_NO_UNIQUE_ADDRESS cow_group cow_group_;
#ifndef NDEBUG // debugging helpers (undoing type erasure done by contiguous_container_storage_base)
    std::span<node_placeholder const> nodes__{};
#endif
}; // class bptree_base

inline constexpr bptree_base::node_slot const bptree_base::node_slot::null{ static_cast<value_type>( -1 ) };

template <> // tell vm_vector it is safe to persist nodes
inline bool constexpr does_not_hold_addresses<bptree_base::node_placeholder>{ true };

bptree_base::storage_result
bptree_base::map_file( auto const file, flags::named_object_construction_policy const policy, header_info const hdr_info, storage_allocation const allocation ) noexcept
{
    auto success{ nodes_.map_file( file, policy, hdr_info.add_header<header>(), size_check::strict, allocation )() };
    if ( success )
    {
        update_cached_pointers();
        released_.clear();
        freed_in_bulk_ = 0;
        cow_group_.leave();
        if ( nodes_.empty() )
            hdr() = {};
    }
    return success;
}

////////////////////////////////////////////////////////////////////////////////
// \class bptree_base::base_iterator
////////////////////////////////////////////////////////////////////////////////
class [[ clang::trivial_abi, gsl::Pointer ]] bptree_base::base_iterator
{
public:
    constexpr base_iterator() noexcept = default;
    constexpr base_iterator( base_iterator const & ) noexcept = default;

    base_iterator & operator++() noexcept { return ( *this = incremented<true>() ); }
    base_iterator & operator--() noexcept;

    bool operator==( base_iterator const & ) const noexcept;

    base_iterator & operator+=( difference_type n ) noexcept;

    constexpr base_iterator & operator=( base_iterator const & other ) noexcept
    {
#   if defined( NDEBUG ) && __has_builtin( __builtin_constant_p )
        // try to skip the redundant assignment of the nodes pointer yet at the
        // same time support default constructed iterators - so it cannot be
        // skipped unconditionally
        if ( __builtin_constant_p( this->nodes_ ) && this->nodes_ )
            { BOOST_ASSUME( this->nodes_ == other.nodes_ ); }
        else
#   endif
        this->nodes_ = other.nodes_;
        this->pos_   = other.pos_  ;
        return *this;
    }

public: // extensions
    using position = iter_pos;
    [[ gnu::pure ]]
    position const & pos() const noexcept { return pos_; }

protected: friend class bptree_base;
    using nodes_t =
#   ifndef NDEBUG // for bounds checking
        std::span<node_placeholder>;
#   else
        node_placeholder * __restrict;
#   endif

    base_iterator( [[ clang::lifetimebound ]] node_pool &, iter_pos ) noexcept;

    [[ gnu::pure ]] node_header & node() const noexcept;

    template <bool precise_end_handling> [[ using gnu: sysv_abi, hot, const ]]
    base_iterator incremented( this base_iterator ) noexcept; // similarly this pass-by-val to avoid going through the stack

    template <bool precise_end_handling>
    iter_pos at_positive_offset( size_type const n ) const noexcept { return at_positive_offset<precise_end_handling>( nodes_, pos_, n ); }
    iter_pos at_negative_offset( size_type const n ) const noexcept { return at_negative_offset                      ( nodes_, pos_, n ); }

private:
    // noninlined core pass-in-reg functionality for random-access iterator movement
    template <bool precise_end_handling>
    [[ using gnu: hot, leaf, const ]][[ clang::preserve_most ]] static iter_pos at_positive_offset( nodes_t, iter_pos, size_type n ) noexcept;
    [[ using gnu: hot, leaf, const ]][[ clang::preserve_most ]] static iter_pos at_negative_offset( nodes_t, iter_pos, size_type n ) noexcept;

protected:
    // Closest to type D or 'fat pointer' according to this taxonomy
    // https://www.open-std.org/jtc1/sc22/wg21/docs/papers/2017/p0773r0.html
    mutable nodes_t  nodes_{};
            iter_pos pos_  {};

private: template <typename T, typename Comparator> friend class bp_tree_impl;
    constexpr base_iterator( nodes_t const nodes, iter_pos const pos ) noexcept : nodes_{ nodes }, pos_{ pos } {}
    void update_pool_ptr( node_pool & ) const noexcept;
}; // class base_iterator


////////////////////////////////////////////////////////////////////////////////
// \class bptree_base::base_random_access_iterator
////////////////////////////////////////////////////////////////////////////////

class [[ clang::trivial_abi, gsl::Pointer ]] bptree_base::base_random_access_iterator : public base_iterator
{
public:
    constexpr base_random_access_iterator() noexcept = default;

    [[ clang::no_sanitize( "unsigned-integer-overflow" ) ]]
    difference_type operator-( base_random_access_iterator const & other ) const noexcept
    {
        BOOST_ASSUME( verify_comparable( *this, other ) );
        return static_cast<difference_type>( this->index_ - other.index_ );
    }
    base_random_access_iterator & operator+=( difference_type const n )       noexcept { return (*this = *this + n); }
    base_random_access_iterator   operator+ ( difference_type const n ) const noexcept
    {
#   if __has_builtin( __builtin_constant_p )
        if ( __builtin_constant_p( n ) ) // has to be in the header (even w/ LTO)
        {
                 if ( n == +1 ) return ++auto(*this);
            else if ( n == -1 ) return --auto(*this);
            else if ( n ==  0 ) return       (*this);
        }
#   endif
        return at_offset( n );
    }

    // same reason for 'precise_end_handling=true' as in operator+
    base_random_access_iterator & operator++(   ) noexcept { static_cast<base_iterator &>( *this ) = base_iterator::incremented<true>(); ++index_; return *this; }
    base_random_access_iterator   operator++(int) noexcept { auto current{ *this }; operator++(); return current; }
    base_random_access_iterator & operator--(   ) noexcept { base_iterator::operator--(); --index_; return *this; }
    base_random_access_iterator   operator--(int) noexcept { auto current{ *this }; operator--(); return current; }

    // should implicitly handle end iterator comparison also (this requires the
    // start_index constructor argument for the construction of end iterators)
    [[ gnu::pure ]] friend auto operator<=>( base_random_access_iterator const & left, base_random_access_iterator const & right ) noexcept
    {
        BOOST_ASSUME( verify_comparable( left, right ) );
        return left.index_ <=> right.index_;
    }
    [[ gnu::pure ]] friend bool operator==( base_random_access_iterator const & left, base_random_access_iterator const & right ) noexcept
    {
        BOOST_ASSUME( verify_comparable( left, right ) );
        return left.index_ == right.index_;
    }

    // the position of the iterator as an index into/offset from the beginning
    // of the container
    [[ gnu::pure ]] size_type absolute_offset() const noexcept { return index_; }

protected:
                                               friend class bptree_base;
    template <typename T, typename Comparator> friend class bp_tree_impl;

    base_random_access_iterator( bptree_base & parent, iter_pos const pos, size_type const start_index ) noexcept
        : base_iterator{ parent.nodes_, pos }, index_{ start_index } {}
    base_random_access_iterator( base_iterator const base, size_type const start_index ) noexcept
        : base_iterator{ base }, index_{ start_index } {}

    size_type index_;
private:
    [[ using gnu: sysv_abi, hot, pure ]]
    base_random_access_iterator at_offset( difference_type n ) const noexcept;

    [[ gnu::pure ]] static bool verify_comparable( base_random_access_iterator const & left, base_random_access_iterator const & right ) noexcept
    {
#   ifdef NDEBUG
        auto const same_source{ left.nodes_ == right.nodes_ };
#   else
        auto const same_source{ left.nodes_.data() == right.nodes_.data() };
#   endif
        BOOST_ASSUME( same_source );
        return same_source;
    }
}; // class base_random_access_iterator

PSI_WARNING_DISABLE_POP()

//------------------------------------------------------------------------------
} // namespace psi::vm
//------------------------------------------------------------------------------
