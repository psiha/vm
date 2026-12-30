////////////////////////////////////////////////////////////////////////////////
///
/// Copyright (c) Domagoj Saric 2026.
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
#include <psi/vm/mapped_view/resizable_mapping.hpp>

#include <psi/vm/align.hpp>
#include <psi/vm/mapped_view/ops.hpp>

#include <psi/build/attributes.hpp>

#include <boost/assert.hpp>

#include "view_report.hpp"

#ifdef __linux__
#   include <fcntl.h> // sync_file_range
#endif

#include <utility>
//------------------------------------------------------------------------------
namespace psi::vm
{
//------------------------------------------------------------------------------

namespace
{
#ifdef _WIN32
    error to_error( nt::error const status ) noexcept { return { ::RtlNtStatusToDosError( status ) }; }
#else
    error to_error(     error const code   ) noexcept { return code; }
#endif
} // anonymous namespace

err::result_or_error<void, error>
resizable_mapping::map( file_handle file, size_type const mapping_size ) noexcept
{
    using ap    = flags::access_privileges;
    using flags = flags::mapping;
    mapping_ = create_mapping
    (
        std::move( file ),
        ap::object{ ap::readwrite },
        ap::child_process::does_not_inherit,
#   ifdef __linux__
        // TODO solve in a cleaner/'in a single place' way
        // https://bugzilla.kernel.org/show_bug.cgi?id=8691 mremap: Wrong behaviour expanding a MAP_SHARED anonymous mapping
        !file ? flags::share_mode::hidden :
#   endif
        flags::share_mode::shared,
        mapping_size
    );
    // (Windows makes no section of an empty file: the mapping then has only
    // the file, and set_size() makes the section)
    if ( !mapping_ && ( mapping_size || !mapping_.is_file_based() ) ) [[ unlikely ]]
    {
        error const reason{};
        mapping_ = {};
        return reason;
    }

    if ( mapping_size ) [[ likely ]]
    {
        auto view{ extendable_mapped_view::map( mapping_, 0, mapping_size ).as_result_or_error() };
        if ( !view ) [[ unlikely ]]
        {
            // Nothing was mapped: a mapping left attached would pass for storage.
            unmap();
            mapping_ = {};
            return view.error();
        }
        view_ = *std::move( view );
        BOOST_ASSERT( view_.size() == mapping_size );
    }
    else
    {
        unmap();
    }

    return err::success;
}

PSI_COLD
fallible_result<void> resizable_mapping::open( file_handle && file, storage_allocation const allocation ) noexcept
{
    if ( !file ) [[ unlikely ]]
        return error{}; // without a file map() would map anonymous memory
    auto const file_size{ get_size( file ) };
    BOOST_ASSERT_MSG( file_size <= std::numeric_limits<size_type>::max(), "File larger than the address space" );
    if ( allocation == storage_allocation::up_front )
    {
        if ( auto const allocated{ allocate_holes( file, file_size )() }; !allocated ) [[ unlikely ]]
            return allocated.error();
    }
    auto mapped{ map( std::move( file ), static_cast<size_type>( file_size ) ) };
    mapping_.set_storage_allocation( allocation );
    return mapped.as_fallible_result();
}

fallible_result<void> resizable_mapping::expand( size_type const target_size ) noexcept
{
    auto const current_size{ mapped_size() };
    BOOST_ASSUME( target_size >= current_size );
    auto const undo{ [ & ]( error const reason ) noexcept { shrink( current_size ).ignore_failure(); return reason; } };

    auto const resized{ ( mapping_.allocates_up_front() ? extend_allocated( mapping_, current_size, target_size ) : set_size( mapping_, target_size ) )() };
    if ( !resized ) [[ unlikely ]]
        return undo( to_error( resized.error() ) );
    auto const mapped{ view_.expand( target_size, mapping_ )() };
    if ( !mapped ) [[ unlikely ]]
        return undo( mapped.error() );
    return err::success;
}

fallible_result<void> resizable_mapping::shrink( size_type const view_size, size_type const object_size ) noexcept
{
    BOOST_ASSUME( view_size <= mapped_size() );
    auto const resize{ object_size != keep_object_size };
    // Windows can neither cut a view short nor make a file shorter while a
    // view of it is mapped. An empty view is unmapped everywhere: it has no
    // address for expand() to grow from.
    auto const remap{ !mapping::views_downsizeable && ( resize || ( view_size != mapped_size() ) ) };
    detail::growth_report const report{ view_, remap && view_size };
    if ( remap || !view_size )
        view_.unmap();
    else
        view_.shrink( view_size );

    auto const resized{ [ & ]() noexcept -> err::result_or_error<void, error>
    {
        if ( resize )
        {
            if ( auto const result{ set_size( mapping_, object_size )() }; !result ) [[ unlikely ]]
                return to_error( result.error() );
        }
        return err::success;
    }() };
    if ( remap && view_size )
    {
        auto view{ extendable_mapped_view::map( mapping_, 0, view_size )() };
        if ( !view ) [[ unlikely ]]
            return view.error();
        view_ = *std::move( view );
    }
    if ( !resized ) [[ unlikely ]]
        return resized.error();
    return err::success;
}

void resizable_mapping::flush_async( size_type const beginning, size_type const size ) const noexcept
{
#ifdef __linux__
    // MS_ASYNC does nothing on Linux (dirty pages of shared mappings are
    // already tracked by the kernel and written when it decides);
    // sync_file_range starts the writeback now without waiting. The view
    // maps the file from offset 0, so view offsets are file offsets. For a
    // mapping without a file the call just fails (or has nothing to write).
    ::sync_file_range( mapping_.underlying_file().value, static_cast<off_t>( beginning ), static_cast<off_t>( size ), SYNC_FILE_RANGE_WRITE ); // fire-and-forget, like msync( MS_ASYNC )
#else
    vm::flush_async( mapped_span({ view_.subspan( beginning, size ) }) );
#endif
}

fallible_result<void> resizable_mapping::flush_blocking( size_type const beginning, size_type const size ) const noexcept
{
    auto const first{ align_down( beginning, commit_granularity ) }; // the system calls take whole pages
    return vm::flush_blocking( mapped_span({ view_.subspan( first, beginning + size - first ) }), mapping_.underlying_file() );
}

//------------------------------------------------------------------------------
} // namespace psi::vm
//------------------------------------------------------------------------------
