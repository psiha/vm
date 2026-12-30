////////////////////////////////////////////////////////////////////////////////
///
/// Copyright (c) Domagoj Saric.
///
/// Use, modification and distribution is subject to the
/// Boost Software License, Version 1.0.
/// (See accompanying file LICENSE_1_0.txt or copy at
/// http://www.boost.org/LICENSE_1_0.txt)
///
/// For more information, see http://www.boost.org
///
////////////////////////////////////////////////////////////////////////////////
//------------------------------------------------------------------------------
#include <psi/vm/containers/vm_vector.hpp>

#include <psi/vm/align.hpp>
#include <psi/vm/allocators/allocator_base.hpp> // detail::throw_bad_alloc
#include <psi/vm/mapped_view/ops.hpp>
#if PSI_VM_FILE_USERS
#include <psi/vm/mappable_objects/file/users.hpp>
#endif

#include <psi/build/attributes.hpp>

#include <boost/assert.hpp>

#include "../mapped_view/view_report.hpp"

#ifdef __linux__
#   include "../allocation/expand_linux.hpp" // pmd_span
#   include <sys/mman.h>
#   include <fcntl.h>
#   include <unistd.h> // ftruncate, close, getpid, syscall
#   include <sys/syscall.h>
#   include <sys/uio.h> // iovec
#   include <cerrno>
#   include <climits>  // IOV_MAX
#   ifndef MADV_COLLAPSE // Linux 6.1
#       define MADV_COLLAPSE 25
#   endif
#elif defined( __APPLE__ )
#   include <sys/mman.h>
#elif defined( _WIN32 )
#   include <psi/vm/detail/nt.hpp>
#endif

#include <algorithm> // all_of, clamp, max, min
#include <atomic>
#include <cstddef>
#include <cstring> // memcpy, memset
#include <span>
//------------------------------------------------------------------------------
namespace psi::vm
{
//------------------------------------------------------------------------------

void mem_mapping::publish_size() noexcept
{
    // No view: the section was never mapped, or it is a zero-length mapping.
    // There is no header page to store the length into.
    if ( !has_attached_storage() || view_.empty() )
        return;

    // Store only on an actual change - publishing an unchanged length would
    // dirty the header page for nothing.
    auto & persisted{ persisted_size() };
    if ( persisted != live_size_ )
        persisted = live_size_;
}

void mem_mapping::close() noexcept
{
    // A clean detach is a commit point: publish the live length so an orderly
    // shutdown persists exactly what the container spans (this is what keeps
    // the change invisible to users who never crash). An abnormal termination
    // by definition does not reach here, which is precisely why the persisted
    // length then still denotes the last committed extent.
    publish_size();
    resizable_mapping::close();
    live_size_     = 0;
    object_extent_ = 0;
    ready_size_    = 0;
#if PSI_VM_HUGE_PAGE_MAX_COVERAGE && defined( __linux__ ) && !defined( __ANDROID__ )
    huge_pages_    = false;
#endif
}

// A flush that starts at 0 covers sizes_hdr, so it is also the point at which
// the live length becomes the committed one. Doing it here (rather than on
// every growth) is the whole point of the split: after an abnormal
// termination the persisted length denotes the last committed extent, and
// everything physically beyond it is uncommitted by construction. Data-only
// flushes (beginning != 0) must NOT publish - a length made durable ahead of
// the bytes it spans would be exactly the corruption this prevents.
void mem_mapping::flush_async( std::size_t const beginning, std::size_t const size ) noexcept
{
    if ( beginning == 0 ) { publish_size(); }
    resizable_mapping::flush_async( beginning, size );
}
err::fallible_result<void, error> mem_mapping::flush_blocking( std::size_t const beginning, std::size_t const size )       noexcept { if ( beginning == 0 ) { publish_size(); } return resizable_mapping::flush_blocking( beginning, size ); }
[[ gnu::pure ]]
mem_mapping::size_type
mem_mapping::client_to_storage_size( size_type const sz ) const noexcept
{
    return sz + get_sizes().total_hdr_size();
}

namespace
{
    /// The on-disk length to give a file that has to hold storage_size bytes.
    ///
    /// Resizing a file is documented as a metadata-only operation, and it is -
    /// as far as block allocation goes - but on a filesystem which journals the
    /// size change (e.g. xfs) an *extending* resize of a file that both has
    /// dirty mmap pages and an unaligned EOF must first flush and wait for the
    /// tail block (xfs_setattr_size -> filemap_write_and_wait_range ->
    /// folio_wait_writeback) before it can move the size across it. That wait is
    /// a synchronous device round trip; on network-attached storage it dominates
    /// everything else the resize does. Neither condition is sufficient alone:
    /// measured per-call cost on xfs over a network block device is ~0.7us for a
    /// clean file, ~1.1us for dirty-but-aligned and ~645us for dirty+unaligned.
    ///
    /// Rounding the length up to a page keeps the EOF off the dirty tail block
    /// and so avoids the wait entirely. The cost is under one page of slack per
    /// file: the *logical* size lives in the header (sizes_hdr::data_size) and
    /// the container's capacity comes from the mapped view (vm_capacity), so the
    /// surplus is nothing but spare fs_capacity - it is not visible as size and
    /// needs no format change.
    ///
    /// commit_granularity (the page size) rather than the filesystem's
    /// st_blksize: it is the granularity the mmap write-back path itself works
    /// in, it is what makes the EOF fall on a page boundary, and it avoids a
    /// per-file statvfs. Filesystems whose block size exceeds the page size
    /// simply see a partial win rather than a wrong result.
    [[ gnu::const ]] std::size_t file_length_for( std::size_t const storage_size ) noexcept
    {
        return align_up( storage_size, commit_granularity );
    }
} // anonymous namespace

bool mem_mapping::views_privately() const noexcept
{
#ifdef _WIN32
    return mapping_.view_mapping_flags.is_cow();
#else
    // An anonymous MAP_PRIVATE mapping is private too, but it views no object
    return mapping_.has_fd() && mapping_.view_mapping_flags.is_cow();
#endif
}

// A private (copy-on-write) view - a COW clone - shares the object it views
// (a file, a memfd, a pagefile section) with the container it was cloned
// from, which alone owns its length: resizing it from here would resize the
// source's object under it (and, shrinking, cut off pages the source still
// maps), and mapping more of it would show the source's bytes as the
// clone's. So a clone grows past the object with anonymous memory of its own
// (grow_privately()). Only where that cannot be done does it move off the
// object entirely, into memory of its own, carrying the header and its live
// elements (the rest reads as zero, as fresh growth anywhere does): from
// there on it is an ordinary memory backed container - it grows, and clones,
// like one.
PSI_COLD
void mem_mapping::move_into_memory( std::size_t const mapped_size )
{
    auto const carried_size{ get_sizes().data_offset + live_size_ };
    BOOST_ASSUME( carried_size <= mapped_size );

    detail::growth_report const report{ view_ };

    auto       file_view   { std::move( view_    ) };
    auto       file_mapping{ std::move( mapping_ ) };
    if ( auto const mapped{ map( {}, mapped_size ) }; !mapped ) [[ unlikely ]]
    {
        view_    = std::move( file_view    );
        mapping_ = std::move( file_mapping );
        detail::throw_bad_alloc();
    }
    std::memcpy( view_.data(), file_view.data(), carried_size );
    object_extent_ = 0;
    ready_size_    = 0;
}

[[ gnu::noinline ]]
void * mem_mapping::expand_capacity( std::size_t target_capacity )
{
    BOOST_ASSUME( target_capacity > mapped_size() );
    auto const private_view{ views_privately() };
#if defined( __linux__ ) && !defined( __ANDROID__ ) // server Linux
    // A memory backed view that spans at least one PMD grows to end on a PMD
    // boundary: the kernel faults a huge page in only where the whole aligned
    // pmd_span lies inside the mapping, so a view ending mid-span backs that
    // last span with small pages - which stay small once the next growth
    // covers the rest of it (only khugepaged would collapse them). The extra
    // tail is untouched address space (and, for a memfd, a sparse length).
    // File backed views are left exact: their length is the file's (a
    // private view grows with anonymous memory, so it is not).
    if ( ( !mapping_.is_file_based() || private_view ) && ( target_capacity >= detail::pmd_span ) )
    {
        // (A private view grows in place or relocates as a whole, keeping its
        // phase: it never takes the move into its file's phase.)
        auto const phase{ detail::pmd_phase_after_growth( view_.data(), mapped_size(), target_capacity, private_view ? -1 : mapping_.get() ) };
        target_capacity = align_up( phase + target_capacity, detail::pmd_span ) - phase;
    }
#endif
    if ( private_view ) [[ unlikely ]]
    {
        if ( grow_privately( target_capacity ) ) [[ likely ]]
            return attached_data();
        move_into_memory( mapped_size() );
    }
    // Exact-size expansion only. Geometric growth is the vector's responsibility.
    // A file with storage_allocation::up_front gets longer when it gets the
    // storage (see allocate_storage_to()): until then the view is longer.
    if ( !mapping_.allocates_up_front() )
    {
        auto const current_fc_capacity{ storage_size() };
        if ( current_fc_capacity < target_capacity ) [[ unlikely ]]
            set_size( mapping_, file_length_for( target_capacity ) );
    }
#if PSI_VM_HUGE_PAGE_MAX_COVERAGE && defined( __linux__ ) && !defined( __ANDROID__ )
    auto const populated_size{ mapped_size() };
    auto * const data{ expand_view( target_capacity ) };
    // Storage that asked for huge pages but started below a PMD span has
    // just reached one: advise it now (see map_memory()).
    if ( huge_pages_ && ( populated_size < detail::pmd_span ) && ( target_capacity >= detail::pmd_span ) )
        advise_huge_pages( populated_size );
    return data;
#else
    return expand_view( target_capacity );
#endif
}

void * mem_mapping::expand_view( std::size_t const target_size )
{
    BOOST_ASSERT( ( get_size( mapping_ ) >= target_size ) || mapping_.allocates_up_front() );
    view_.expand( target_size, mapping_ );
    return attached_data();
}

[[ gnu::noinline ]]
void mem_mapping::make_ready_for( size_type const data_size, size_type const capacity, header_info::align_t const data_alignment )
{
    auto const up_front{ has_attached_storage() && mapping_.allocates_up_front() };
    if ( up_front )
    {
        // Before the capacity, which can move the data.
        auto const data_offset{ get_sizes().data_offset };
        if ( data_offset + data_size > object_extent_ )
            allocate_storage_to( data_offset + data_size, data_offset + capacity );
    }
    if ( capacity > vm_capacity() )
        reserve( capacity, data_alignment );
    ready_size_ = up_front ? std::min( attached_vm_capacity(), object_extent_ - get_sizes().data_offset ) : attached_vm_capacity();
}

PSI_COLD
void mem_mapping::allocate_storage_to( size_type const storage_end, size_type const storage_capacity )
{
    // Ahead of the length, by a share of it: a call costs as much as storing
    // hundreds of KiB (ext4), and what is ahead is disk space not in use.
    auto const step  { std::clamp( storage_end / 8, size_type{ 64 } << 10, size_type{ 1 } << 20 ) };
    auto const file  { mapping_.underlying_file() };
    auto       target{ file_length_for( std::min( storage_end + step, storage_capacity ) ) };
    if ( !allocate_storage( file, object_extent_, target )() ) [[ unlikely ]]
    {
        // the disk can have room for what is needed
        target = file_length_for( storage_end );
        allocate_storage( file, object_extent_, target ); // throws on failure
    }
    object_extent_ = target;
}

err::result_or_error<void, error> mem_mapping::allocate_holes_to( size_type const storage_end ) noexcept
{
    auto const allocated{ allocate_holes( mapping_.underlying_file(), storage_end )() };
    if ( !allocated ) [[ unlikely ]]
        return allocated.error();
    object_extent_ = storage_end;
    return err::success;
}

bool mem_mapping::punch_hole( std::uint64_t const offset, std::uint64_t const length ) noexcept
{
    if ( !file_backed() )
        return false;
    // What had its storage ahead of the length can be a hole now.
    ready_size_ = 0;
    if ( mapping_.allocates_up_front() )
        object_extent_ = std::min( object_extent_, std::max( static_cast<size_type>( offset ), client_to_storage_size( live_size_ ) ) );
    return vm::punch_hole( mapping_.underlying_file(), offset, length );
}

bool mem_mapping::make_sparse() noexcept
{
    if ( !file_backed() )
        return false;
    if ( mapping_.allocates_up_front() )
    {
        // From here on the file is as long as the view (see expand_capacity()).
        if ( auto const length{ file_length_for( mapped_size() ) }; length > storage_size() )
        {
            if ( !set_size( mapping_, length )() )
                return false;
        }
        mapping_.set_storage_allocation( storage_allocation::on_write );
    }
    return vm::make_sparse( mapping_.underlying_file() );
}

[[ gnu::noinline ]]
void * mem_mapping::shrink_to_slow( std::size_t const target_size ) noexcept( mapping::views_downsizeable )
{
    auto const storage_size{ client_to_storage_size( target_size ) };
    ready_size_ = 0;
    // A private view never resizes what it views (see move_into_memory()).
    if ( views_privately() ) [[ unlikely ]]
    {
        shrink_privately( storage_size );
        return attached_data();
    }
    auto const current_file_length{ this->storage_size() };
    // Keep the on-disk EOF page-aligned here too - a file that shrank to an
    // unaligned length would pay the tail-block flush on its next extension
    // (see file_length_for). A shrink never *grows* the file: when the aligned
    // length would not actually be smaller the resize is skipped outright,
    // which also spares the syscall for the common small-shrink case.
    auto const new_file_length{ file_length_for( storage_size ) };
#if PSI_VM_FILE_USERS
    auto       resize_file    { new_file_length < current_file_length };
    // Storage whose file other processes map leaves its length alone while
    // the file has users, and keeps them from registering while it shrinks.
    auto       users_excluded { false };
    if ( resize_file && mapping_.keeps_length_for_users ) [[ unlikely ]]
    {
        users_excluded = exclude_file_users( mapping_.underlying_file() );
        resize_file    = users_excluded;
    }
#else
    auto const resize_file    { new_file_length < current_file_length };
#endif
    if ( resize_file )
        object_extent_ = std::min( object_extent_, new_file_length );
    // A file that cannot get shorter keeps its length, as it does while it has
    // users: Windows refuses while any process still maps a view of it. The
    // pages past the storage size stay as slack for a later shrink_to_fit().
    auto const shrunk{ resizable_mapping::shrink( storage_size, resize_file ? new_file_length : keep_object_size )() };
#if PSI_VM_FILE_USERS
    if ( users_excluded )
        readmit_file_users( mapping_.underlying_file() );
#endif
    if ( !shrunk && ( mapped_size() != storage_size ) ) [[ unlikely ]]
        err::make_and_throw_exception( shrunk.error() ); // the view is gone (never where views are downsizeable)
    return attached_data();
}

void mem_mapping::shrink_mapped_size_to( std::size_t const target_size ) noexcept( mapping::views_downsizeable )
{
    ready_size_ = 0;
    resizable_mapping::shrink( target_size, keep_object_size ); // throws on failure
}


void mem_mapping::shrink_to_fit() noexcept
{
    if ( has_attached_storage() )
        shrink_to_slow( live_size() );
}

void mem_mapping::reserve( size_type const new_capacity, header_info::align_t const data_alignment )
{
    if ( !has_attached_storage() ) [[ unlikely ]]
    {
        // The first growth of storage nothing was mapped for: anonymous
        // memory, so a container can be used without an explicit map_memory().
        // Mapped at the requested capacity in the one call, not mapped empty
        // and then grown. Unattached storage has a zero live length (default
        // construction, close() and a move all leave it so), and fresh
        // anonymous memory reads as zeros, so the persisted length in the new
        // header already is zero too: only the layout fields are written.
        BOOST_ASSUME( live_size() == 0 );
        auto const hdr{ unpack( header_info{}.with_final_alignment( data_alignment ) ) };
        auto storage_size{ hdr.total_hdr_size() + new_capacity };
#if defined( __linux__ ) && !defined( __ANDROID__ ) // server Linux
        // A growth like any other, so it ends on a PMD boundary like the ones
        // expand_capacity() makes: otherwise a first growth of at least a
        // pmd_span leaves its last span in small pages for good. The mapping
        // is a new one, so its phase is taken as zero: kernels since 6.7
        // place an anonymous mapping of whole PMD spans on a PMD boundary.
        if ( storage_size >= detail::pmd_span )
            storage_size = align_up( storage_size, detail::pmd_span );
#endif
        if ( !map( {}, memory_storage_size( storage_size, huge_pages::no ) ) ) [[ unlikely ]]
            detail::throw_bad_alloc();
        auto & sizes{ get_sizes() };
        BOOST_ASSUME( sizes.data_size == 0 );
        sizes.data_offset = hdr.data_offset;
        sizes.hdr_size    = hdr.hdr_size;
        sizes.hdr_offset  = hdr.hdr_offset;
        return;
    }
    if ( new_capacity > attached_vm_capacity() ) [[ unlikely ]]
        expand_capacity( client_to_storage_size( new_capacity ) );
}

void * mem_mapping::shrink_to( size_type const target_size ) noexcept
{
    auto & sz{ live_size() };
    if ( sz == target_size ) { // minimize every bit of unnecessary page touching/dirtying
        return data();
    }

    if ( align_down( size_type{ sz }, commit_granularity ) == align_down( target_size, commit_granularity ) ) {
        sz = target_size;
        return attached_data();
    }

    sz = target_size;
    return shrink_to_slow( target_size );
}

// Fresh memory reads as zeros, but a shrink leaves the old contents behind: in
// the mapped capacity and, where the mappable object stayed longer than the
// view, in the pages a growth maps. Only what lies past both is left unwritten.
void * mem_mapping::grow_to_zeroed( size_type const target_size, header_info::align_t const data_alignment )
{
    auto const old_size{ size() };
    BOOST_ASSUME( target_size >= old_size );
    size_type used_size{ 0 };
    if ( has_attached_storage() )
    {
        used_size = vm_capacity();
        // A clone grows with memory of its own, never into the source's object.
        // (fs_capacity() costs a system call.)
        if ( ( target_size > used_size ) && !views_privately() )
            used_size = std::max( used_size, fs_capacity() );
    }
    auto * const data     { static_cast<std::byte *>( grow_to( target_size, data_alignment ) ) };
    auto   const dirty_end{ std::clamp( used_size, old_size, target_size ) };
    std::memset( data + old_size, 0, dirty_end - old_size );
    BOOST_ASSERT_MSG( std::all_of( data + dirty_end, data + target_size, []( std::byte const b ) { return b == std::byte{ 0 }; } ), "Broken storage promise to zero-extend" );
    return data;
}

void mem_mapping::resize( size_type const target_size )
{
    if ( target_size > size() ) {
        grow_to( target_size );
    } else {
        // or skip this like std::vector and rely on an explicit shrink_to_fit() call?
        shrink_to( target_size );
    }
    BOOST_ASSUME( live_size() == target_size );
}

[[ gnu::pure, nodiscard ]]
std::span<std::byte> mem_mapping::header_storage() noexcept
{
    auto const & sizes{ get_sizes() };
    return
    {
        std::assume_aligned<header_info::minimal_subheader_alignment>( mapped_data() + sizes.hdr_offset ),
        sizes.client_hdr_size()
    };
}

#ifdef __GNUC__
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wconversion"
#endif
[[ gnu::const ]] constexpr
mem_mapping::sizes_hdr
mem_mapping::unpack( header_info const hdr_info ) noexcept
{
    auto const         base_hdr_size{ align_up( std::uint8_t{ sizeof( sizes_hdr ) }, hdr_info.final_alignment() ) };
    auto const       client_hdr_size{ hdr_info.final_header_size() };
    auto const        total_hdr_size{ align_up( base_hdr_size + client_hdr_size, hdr_info.data_extra_alignment ) };
    auto const final_client_hdr_size{ total_hdr_size - base_hdr_size };
    return
    {
        .data_offset = total_hdr_size,
        .hdr_size    = static_cast<std::uint32_t>( final_client_hdr_size ),
        .hdr_offset  = static_cast<std::uint32_t>( base_hdr_size ),
        .data_size   = 0
    };
}
#ifdef __GNUC__
#pragma GCC diagnostic pop
#endif

PSI_COLD
err::result_or_error<void, error>
mem_mapping::map_file( file_handle file, flags::named_object_construction_policy const policy, header_info const hdr_info, size_check const check, storage_allocation const allocation ) noexcept
{
    ready_size_ = 0;
    if ( !file )
        return error{};
    BOOST_ASSERT_MSG( get_size( file ) <= std::numeric_limits<std::size_t>::max(), "Pagging file larger than address space!?" );
    using construction = flags::named_object_construction_policy;
    std::size_t existing_size;
    bool        created_file;
    switch ( policy )
    {
        case construction::create_new                     : created_file = true ; existing_size = 0; break;
        case construction::create_new_or_truncate_existing: created_file = true ; existing_size = 0; break;
        case construction::open_and_truncate_existing     : created_file = true ; existing_size = 0; break;
        case construction::open_existing                  : created_file = false; existing_size = static_cast<std::size_t>( get_size( file ) ); break;
        case construction::open_or_create                 : existing_size = static_cast<std::size_t>( get_size( file ) ); created_file = ( existing_size == 0 ); break;
    }
    BOOST_ASSERT( existing_size == static_cast<std::size_t>( get_size( file ) ) );
    auto const hdr{ unpack( hdr_info ) };
    auto const total_hdr_size{ hdr.total_hdr_size() };
    auto mapping_size{ existing_size };
    if ( created_file )
    {
        BOOST_ASSUME( existing_size == 0 );
        mapping_size = total_hdr_size;
        if constexpr ( !mapping::create_mapping_can_set_source_size )
        {
            auto sz{ ( ( allocation == storage_allocation::up_front ) ? extend_allocated( file, 0, mapping_size ) : set_size( file, mapping_size ) )() };
            if ( !sz ) [[ unlikely ]]
                return sz.error();
        }
    }
    else
    {
        if ( existing_size < total_hdr_size ) [[ unlikely ]]
        {
            // Corrupted file: bogus or unexpected on-disk size
            return error{ error::invalid_data };
        }
    }

#if PSI_VM_HUGE_PAGE_MAX_COVERAGE && defined( __linux__ ) && !defined( __ANDROID__ )
    huge_pages_ = false;
#endif
    auto map_rslt{ map( std::move( file ), mapping_size ) };
    if ( map_rslt )
    {
        // Detach WITHOUT publishing: close() would write live_size_ into the
        // header.
        auto const detach{ [ this ]() noexcept { unmap(); mapping_.close(); } };
        mapping_.set_storage_allocation( allocation );
        auto & on_disk_sizes{ get_sizes() };
        if ( created_file )
        {
            BOOST_ASSUME( hdr          .data_size == 0 );
            BOOST_ASSUME( on_disk_sizes.data_size == 0 );
            on_disk_sizes = hdr;
        }
        // else: validated below - either way the live length starts at the
        // persisted (committed) one, which for a fresh file is 0.
        else
        {
            // The layout fields are the expected ones - or, for an extendable
            // header, none of them is smaller (the client header can be longer
            // and, for a stricter alignment, start and end further on). The
            // expected header size includes the padding up to the data
            // alignment, which a longer header that starts further on need not
            // have: an extendable one only has to hold the client's own bytes.
            auto const fits{ [ extendable = hdr_info.extendable ]( std::uint32_t const stored, std::uint32_t const expected )
            {
                return extendable ? ( stored >= expected ) : ( stored == expected );
            } };
            auto const min_hdr_size{ hdr_info.extendable ? hdr_info.final_header_size() : std::uint32_t{ hdr.hdr_size } };
            // They agree with each other, the header and the data start at the
            // persisted offsets, aligned and within the file, and - for a
            // strict open - the file holds the length its header records.
            if
            (
                !fits( on_disk_sizes.data_offset, hdr.data_offset ) ||
                !fits( on_disk_sizes.hdr_size   , min_hdr_size    ) ||
                !fits( on_disk_sizes.hdr_offset , hdr.hdr_offset  ) ||
                ( on_disk_sizes.data_offset - on_disk_sizes.hdr_offset != on_disk_sizes.hdr_size ) ||
                ( on_disk_sizes.hdr_offset  % hdr_info.final_alignment()    != 0 ) ||
                ( on_disk_sizes.data_offset % hdr_info.data_extra_alignment != 0 ) ||
                ( on_disk_sizes.data_offset > mapping_size ) ||
                (
                    ( check == size_check::strict ) &&
                    ( on_disk_sizes.data_size > mapping_size - on_disk_sizes.data_offset )
                )
            ) [[ unlikely ]]
            {
                // Corrupted file: bogus or unexpected on-disk header.
                // Publishing a length would quietly repair the very header
                // just declared corrupt, hiding the corruption from the next
                // open (and from any consistency checker running over the
                // file). Nothing here has been validated, so there is no
                // length worth persisting - only resources worth releasing.
                detach();
                return error{ error::invalid_data };
            }
        }
        // Seed the live length from the committed one: an attach observes
        // exactly what the last header-covering flush (or clean detach)
        // published - which, after an abnormal termination, is the last
        // committed extent rather than an in-flight cursor. A relaxed open
        // takes no more than the file holds.
        auto const held     { mapping_size - on_disk_sizes.data_offset };
        auto const live_size{ std::min( on_disk_sizes.data_size, held ) };
        if ( allocation == storage_allocation::up_front )
        {
            if ( auto const allocated{ allocate_holes_to( on_disk_sizes.data_offset + live_size ) }; !allocated ) [[ unlikely ]]
            {
                detach();
                return allocated.error();
            }
        }
        live_size_ = live_size;
    }
    return map_rslt.propagate();
}

PSI_COLD
err::result_or_error<void, error> mem_mapping::set_committed_size( size_type const length ) noexcept
{
    BOOST_ASSERT( has_attached_storage() );
    // What the file holds past the data offset, and the view shows.
    if ( length > std::min( attached_vm_capacity(), fs_capacity() ) ) [[ unlikely ]]
        return error{ error::invalid_data };
    if ( auto const storage_end{ client_to_storage_size( length ) }; mapping_.allocates_up_front() && ( storage_end > object_extent_ ) )
    {
        if ( auto const allocated{ allocate_holes_to( storage_end ) }; !allocated ) [[ unlikely ]]
            return allocated.error();
    }
    live_size_ = length;
    publish_size();
    return err::success;
}
PSI_COLD
err::result_or_error<void, error> mem_mapping::map_memory( size_type const data_size, header_info const hdr_info, huge_pages const huge ) noexcept
{
    ready_size_ = 0;
    auto hdr{ unpack( hdr_info ) };
    auto map_success{ map( {}, memory_storage_size( hdr.total_hdr_size() + data_size, huge ) ) };
    if ( !map_success )
        return map_success.error();
#if PSI_VM_HUGE_PAGE_MAX_COVERAGE && defined( __linux__ ) && !defined( __ANDROID__ )
    huge_pages_ = ( huge == huge_pages::yes );
#endif
    if ( huge == huge_pages::yes )
        advise_huge_pages( 0 ); // before anything is written
    hdr.data_size = data_size;
    get_sizes() = hdr;
    live_size_  = data_size; // anonymous storage: nothing to commit to, live == committed
    return err::success;
}

PSI_COLD
err::result_or_error<void, error> mem_mapping::map_cow_memory( size_type const data_size, header_info const hdr_info, huge_pages const huge ) noexcept
{
    ready_size_ = 0;
#ifdef __linux__
    // On Linux, create a memfd-backed mapping so that future COW copies (via
    // the copy constructor) are zero-copy: dup(fd) + MAP_PRIVATE, instead of
    // requiring an initial memcpy into a memfd. The memfd is anonymous but
    // fd-backed, so it participates in the regular file-backed COW path.
    auto const total_size{ memory_storage_size( unpack( hdr_info ).total_hdr_size() + data_size, huge ) };
    auto const mfd{ ::memfd_create( "psi_vm_cow_src", MFD_CLOEXEC ) };
    if ( mfd != -1 )
    {
        if ( ::ftruncate( mfd, static_cast<off_t>( total_size ) ) == 0 )
        {
            auto hdr{ unpack( hdr_info ) };
            auto map_success{ map( file_handle{ mfd }, total_size ) };
            if ( !map_success )
                return map_success.error();
            mapping_.set_ephemeral(); // memfd: fd-backed but not on-disk
#if PSI_VM_HUGE_PAGE_MAX_COVERAGE && defined( __linux__ ) && !defined( __ANDROID__ )
            huge_pages_ = ( huge == huge_pages::yes );
#endif
            if ( huge == huge_pages::yes )
                advise_huge_pages( 0 ); // before anything is written
            hdr.data_size = data_size;
            get_sizes() = hdr;
            live_size_  = data_size; // ephemeral storage: live == committed
            return err::success;
        }
        ::close( mfd );
    }
    // memfd_create or ftruncate failed -- fall back to regular anonymous
#endif // __linux__
    return map_memory( data_size, hdr_info, huge );
}

mem_mapping::size_type mem_mapping::memory_storage_size( size_type const storage_size, [[ maybe_unused ]] huge_pages const huge ) noexcept
{
#if PSI_VM_HUGE_PAGE_MAX_COVERAGE && defined( __linux__ ) && !defined( __ANDROID__ )
    // A huge page is only ever mapped where the whole PMD span lies inside
    // the mapping, so storage that asked for them spans whole PMDs: the last
    // span gets a huge page too, at the cost of up to one span of capacity
    // the storage may never use (and, on kernels that allocate a huge folio
    // for a partly covered memfd span, would pay for anyway).
    if ( ( huge == huge_pages::yes ) && ( storage_size >= detail::pmd_span ) )
        return align_up( storage_size, detail::pmd_span );
#endif
    return storage_size;
}

mem_mapping::size_type mem_mapping::release_granularity() const noexcept
{
#if PSI_VM_HUGE_PAGE_MAX_COVERAGE && defined( __linux__ ) && !defined( __ANDROID__ )
    // (a COW clone does not carry the flag: its own pages are the small copies
    // its writes made)
    if ( huge_pages_ )
        return detail::pmd_span;
#endif
    return page_size;
}

bool mem_mapping::can_release_pages( [[ maybe_unused ]] bool const shared ) const noexcept
{
    if ( !has_attached_storage() || mapping_.is_file_based() )
        return false;
    [[ maybe_unused ]] auto const clone_view{ mapping_.view_mapping_flags.is_cow() };
#if defined( __linux__ )
    // A private view (map_memory(), and every COW clone: a MAP_PRIVATE view of
    // the source's memfd) drops only its own pages.  The shared memfd view of
    // map_cow_memory() has to punch its pages out of the memfd itself (for it
    // MADV_DONTNEED frees nothing: the pages stay in the memfd) - and a clone
    // reads the pages it has not copied yet straight from the memfd, so they
    // would read back as zeros: only while no clone is alive.
    return clone_view || !shared;
#elif defined( _WIN32 )
    // The pool is a pagefile backed section.  A clone's copy-on-write view
    // resets only the pages it has copied: the section's own pages stay dirty.
    // The read-write view resets the section's pages, which a clone that has
    // not copied them yet reads, and would then lose once the OS repurposes
    // them: only while no clone is alive.
    return clone_view || !shared;
#elif defined( __APPLE__ )
    // A clone is a mach_vm_remap() copy of the source's shared anonymous
    // memory, and while the two share it the kernel takes MADV_FREE_REUSABLE
    // from either side without freeing anything: not a hazard, just a
    // wasted call - which a clone's view never makes, and which the b+tree
    // does not even track clones to avoid (its cow_group is a no-op here).
    return !clone_view && !shared;
#else
    return false;
#endif
}

bool mem_mapping::release_pages( std::byte * const first, size_type const size, bool const shared ) noexcept
{
    page_range const range{ first, size };
    return release_pages( { &range, 1 }, shared );
}

namespace
{
    // Whether release_pages() may hand many ranges to the OS in one call,
    // found out by trying (never from a version number): off once the OS
    // refuses the call, or while switched off (allow_release_ranges_at_once()).
    [[ maybe_unused ]] constinit std::atomic<bool> ranges_at_once_refused { false };
    [[ maybe_unused ]] constinit std::atomic<bool> ranges_at_once_disabled{ false };
    [[ maybe_unused ]] bool ranges_at_once() noexcept { return !ranges_at_once_refused.load( std::memory_order_relaxed ) && !ranges_at_once_disabled.load( std::memory_order_relaxed ); }
    [[ maybe_unused ]] void refuse_ranges_at_once() noexcept { ranges_at_once_refused.store( true, std::memory_order_relaxed ); }

#if defined( __linux__ )
    // process_madvise() takes up to IOV_MAX ranges in one call, but any advice
    // (MADV_DONTNEED, MADV_REMOVE) only for the calling process and only since
    // Linux 6.13; before that, and for another process, only MADV_COLD,
    // MADV_PAGEOUT, MADV_WILLNEED and MADV_COLLAPSE - EINVAL otherwise.  The
    // process is named by a pidfd: since 6.15 the PIDFD_SELF_PROCESS sentinel,
    // which needs no descriptor and stays right across a fork; on 6.13-6.14,
    // which reject the sentinel (EBADF), a pidfd_open() of this process,
    // opened again after a fork (the parent's pidfd names another process to
    // the child, for which the kernel refuses this advice).
    // Returns whether every range was released; on false the caller goes over
    // them all with madvise() (a no-op for the pages already released).
    auto constexpr pidfd_self_process{ -10001 }; // PIDFD_SELF_PROCESS = PIDFD_SELF_THREAD_GROUP (<linux/fcntl.h>, 6.15)
#   ifdef SYS_process_madvise
    auto constexpr sys_process_madvise{ SYS_process_madvise };
#   else
    auto constexpr sys_process_madvise{ 440 }; // the same on every architecture (the generic syscall table)
#   endif
#   ifdef SYS_pidfd_open
    auto constexpr sys_pidfd_open{ SYS_pidfd_open };
#   else
    auto constexpr sys_pidfd_open{ 434 };
#   endif
    constinit std::atomic<bool>          self_sentinel_refused{ false };
    constinit std::atomic<std::uint64_t> own_pidfd{ 0 }; // ( pid << 32 ) | fd, 0: none yet

    int pidfd_of_this_process() noexcept
    {
        auto const pid   { static_cast<std::uint32_t>( ::getpid() ) };
        auto       cached{ own_pidfd.load( std::memory_order_acquire ) };
        if ( cached && ( ( cached >> 32 ) == pid ) )
            return static_cast<int>( cached & 0xFFFF'FFFF );
        auto const fd{ static_cast<int>( ::syscall( sys_pidfd_open, static_cast<::pid_t>( pid ), 0 ) ) };
        if ( fd < 0 )
            return -1;
        auto const fresh{ ( std::uint64_t{ pid } << 32 ) | static_cast<std::uint32_t>( fd ) };
        if ( !own_pidfd.compare_exchange_strong( cached, fresh, std::memory_order_acq_rel ) ) {
            ::close( fd ); // another thread got there first
            return ( ( cached >> 32 ) == pid ) ? static_cast<int>( cached & 0xFFFF'FFFF ) : -1;
        }
        // (one inherited across a fork is left open: closing a descriptor
        // another thread may still be passing is worse than one idle fd)
        return fd;
    }

    bool process_madvise_all( std::span<mem_mapping::page_range const> const ranges, int const advice ) noexcept
    {
        static_assert( sizeof ( mem_mapping::page_range        ) == sizeof ( ::iovec           ) );
        static_assert( offsetof( mem_mapping::page_range, first ) == offsetof( ::iovec, iov_base ) );
        static_assert( offsetof( mem_mapping::page_range, size  ) == offsetof( ::iovec, iov_len  ) );
        for ( std::size_t done{ 0 }; done < ranges.size(); )
        {
            auto const count{ std::min<std::size_t>( ranges.size() - done, IOV_MAX ) };
            auto const chunk{ ranges.subspan( done, count ) };
            std::size_t bytes{ 0 };
            for ( auto const & range : chunk )
                bytes += range.size;
            auto const * const iov{ reinterpret_cast<::iovec const *>( chunk.data() ) };
            for ( ;; )
            {
                auto const sentinel{ !self_sentinel_refused.load( std::memory_order_relaxed ) };
                auto const pidfd   { sentinel ? pidfd_self_process : pidfd_of_this_process() };
                if ( pidfd == -1 ) {
                    refuse_ranges_at_once();
                    return false;
                }
                auto const advised{ ::syscall( sys_process_madvise, pidfd, iov, count, advice, 0U ) };
                if ( advised == static_cast<long>( bytes ) )
                    break;
                if ( advised >= 0 ) // partial: madvise() takes it from here
                    return false;
                if ( sentinel && ( errno == EBADF ) ) { // before 6.15
                    self_sentinel_refused.store( true, std::memory_order_relaxed );
                    continue;
                }
                refuse_ranges_at_once(); // EINVAL (before 6.13), ENOSYS, EPERM
                return false;
            }
            done += count;
        }
        return true;
    }
#endif // __linux__
} // anonymous namespace

#if defined( _WIN32 )
static_assert( sizeof ( mem_mapping::page_range        ) == sizeof ( nt::MEMORY_RANGE_ENTRY               ) );
static_assert( offsetof( mem_mapping::page_range, first ) == offsetof( nt::MEMORY_RANGE_ENTRY, VirtualAddress ) );
static_assert( offsetof( mem_mapping::page_range, size  ) == offsetof( nt::MEMORY_RANGE_ENTRY, NumberOfBytes  ) );
#endif

bool mem_mapping::release_pages( std::span<page_range const> const ranges, bool const shared ) noexcept
{
    for ( [[ maybe_unused ]] auto const & range : ranges )
    {
        BOOST_ASSERT( is_aligned( range.first, page_size ) );
        BOOST_ASSERT( range.size % page_size == 0 );
        BOOST_ASSERT( ( range.first >= view_.data() ) && ( range.first + range.size <= view_.data() + view_.size() ) );
    }
    if ( ranges.empty() || !can_release_pages( shared ) )
        return false;
    bool released{ true };
#if defined( __linux__ ) || defined( __APPLE__ )
#   if defined( __linux__ )
    auto const advice{ mapping_.view_mapping_flags.is_cow() ? MADV_DONTNEED : MADV_REMOVE };
#   else
    auto const advice{ MADV_FREE_REUSABLE };
#   endif
#   if defined( __linux__ )
    // all the ranges in one call where the kernel takes it (see
    // process_madvise_all()), else one madvise() per range
    if ( ( ranges.size() > 1 ) && ranges_at_once() && process_madvise_all( ranges, advice ) )
        return true;
#   endif
    for ( auto const & range : ranges )
        released &= ( ::madvise( range.first, range.size, advice ) == 0 );
#elif defined( _WIN32 )
    // MEM_RESET marks the contents disposable, and taking the pages out of the
    // working set then puts them on the standby list clean, for the OS to
    // repurpose without writing them to the pagefile (without the reset they
    // would go to the modified list, owed a pagefile write).  The reset has no
    // multi-range form (MEM_RESET is an NtAllocateVirtualMemory call, and
    // VmPageDirtyStateInformation does not take these pages), but the
    // working set removal has: VmRemoveFromWorkingSetInformation takes every
    // range at once, where NtUnlockVirtualMemory - VirtualUnlock(), which on
    // pages that were never locked just removes them - takes one per call.
    // DiscardVirtualMemory() is a MEM_RESET, a page priority change and an
    // unlock too, preceded by a scan of the range's working set entries, and
    // costs per call in proportion to the whole mapping, not the range: a few
    // us in a 1 MB one, milliseconds in 256 MB.
    for ( auto const & range : ranges )
    {
        PVOID  address{ range.first };
        SIZE_T size   { range.size  };
        released &= ( nt::NtAllocateVirtualMemory( nt::current_process, &address, 0, &size, MEM_RESET, PAGE_READWRITE ) == nt::STATUS_SUCCESS );
    }
    auto const * const entries{ reinterpret_cast<nt::MEMORY_RANGE_ENTRY const *>( ranges.data() ) };
    nt::MEMORY_REMOVE_WORKING_SET_INFORMATION flags{ 0 };
    bool const at_once{ ranges_at_once() };
    if ( !at_once || ( nt::NtSetInformationVirtualMemory( nt::current_process, nt::VmRemoveFromWorkingSetInformation, ranges.size(), entries, &flags, sizeof( flags ) ) != nt::STATUS_SUCCESS ) )
    {
        if ( at_once )
            refuse_ranges_at_once(); // an OS without the class
        for ( auto const & range : ranges )
        {
            PVOID  address{ range.first };
            SIZE_T size   { range.size  };
            nt::NtUnlockVirtualMemory( nt::current_process, &address, &size, nt::MAP_PROCESS ); // 'fails' with STATUS_NOT_LOCKED, having done its job
        }
    }
#else
    released = false;
#endif
    return released;
}

bool mem_mapping::release_takes_ranges_at_once() noexcept
{
#if defined( _WIN32 ) || defined( __linux__ )
    return ranges_at_once();
#else
    return false;
#endif
}

void mem_mapping::allow_release_ranges_at_once( bool const allowed ) noexcept
{
    ranges_at_once_disabled.store( !allowed, std::memory_order_relaxed );
}

void mem_mapping::reuse_pages( [[ maybe_unused ]] std::byte * const first, [[ maybe_unused ]] size_type const size ) noexcept
{
#if defined( __APPLE__ )
    // Without it a page released with MADV_FREE_REUSABLE stays out of the
    // task's footprint however much it is written again.
    BOOST_ASSERT( is_aligned( first, page_size ) );
    ::madvise( first, size, MADV_FREE_REUSE );
#endif
}

PSI_COLD
void mem_mapping::advise_huge_pages( [[ maybe_unused ]] size_type const populated_size ) noexcept
{
#if defined( __linux__ ) && !defined( __ANDROID__ ) // server Linux
    if ( view_.size() < detail::pmd_span )
        return;
    // Only hints, and the kernel decides per backing whether they apply, so
    // their results are not checked (a kernel built without THP rejects them
    // with EINVAL, one older than 6.1 does not know MADV_COLLAPSE).
    (void)::madvise( view_.data(), view_.size(), MADV_HUGEPAGE );
#   if PSI_VM_HUGE_PAGE_MAX_COVERAGE
    // Storage that reached its first PMD span by growing already holds small
    // pages there, and they would stay small (khugepaged may collapse them,
    // eventually, or never): collapse them now, synchronously - a copy of up
    // to one span, once per storage.
    auto const begin{ reinterpret_cast<std::uintptr_t>( view_.data() ) };
    auto const first{ align_up  ( begin                                  , detail::pmd_span ) };
    auto const last { align_down( begin + std::min( view_.size(), align_up( populated_size, detail::pmd_span ) ), detail::pmd_span ) };
    if ( populated_size && ( last > first ) )
        (void)::madvise( reinterpret_cast<void *>( first ), last - first, MADV_COLLAPSE );
#   endif
#endif
}

//------------------------------------------------------------------------------
} // namespace psi::vm
//------------------------------------------------------------------------------
