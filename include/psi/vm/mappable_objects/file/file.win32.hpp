////////////////////////////////////////////////////////////////////////////////
///
/// Copyright (c) Domagoj Saric 2010 - 2024.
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
#pragma once

#include <psi/vm/detail/impl_selection.hpp>
#include <psi/vm/error/error.hpp>
#include <psi/vm/flags/opening.win32.hpp>
#include <psi/vm/mapping/mapping.hpp>
#include <psi/vm/mappable_objects/file/handle.hpp>

#include <cstddef>
//------------------------------------------------------------------------------
namespace psi::vm
{
//------------------------------------------------------------------------------
inline namespace win32
{
//------------------------------------------------------------------------------

template <typename> struct is_resizable;
template <        > struct is_resizable<file_handle> : std::true_type {};

BOOST_ATTRIBUTES( BOOST_EXCEPTIONLESS, BOOST_RESTRICTED_FUNCTION_L1 )
file_handle create_file( char    const * file_name, flags::opening ) noexcept;
file_handle create_file( wchar_t const * file_name, flags::opening ) noexcept;
bool        delete_file( char    const * file_name                 ) noexcept;
bool        delete_file( wchar_t const * file_name                 ) noexcept;


err::fallible_result<void, error> set_size( file_handle::      reference, std::uint64_t desired_size ) noexcept;
// A file that is not sparse (see make_sparse()) gets storage for the bytes that
// set_size() adds.
inline err::fallible_result<void, error> extend_allocated( file_handle::reference const file, [[ maybe_unused ]] std::uint64_t const current_size, std::uint64_t const desired_size ) noexcept { return set_size( file, desired_size ); }
// Nothing to do: see extend_allocated().
inline err::fallible_result<void, error> allocate_storage( file_handle::reference, std::uint64_t /*begin*/, std::uint64_t /*end*/ ) noexcept { return err::success; }
// Allocates storage for the holes of the file: its bytes stay what they are.
// NTFS does that, and fails on a full disk, when the mark of make_sparse() is
// taken from the file: for all of its holes, also those past end. The file is
// not sparse afterwards.
err::fallible_result<void, error> allocate_holes( file_handle::reference, std::uint64_t end ) noexcept;
std::uint64_t                     get_size( file_handle::const_reference                             ) noexcept;
// The bytes the filesystem has allocated to the file (AllocationSize): less than get_size() when the file is sparse and has holes.
std::uint64_t           get_allocated_size( file_handle::const_reference                             ) noexcept;

// Marks the file sparse (FSCTL_SET_SPARSE), so that ranges it is extended by
// afterwards - with set_size() or by growing a mapping of it - stay
// unallocated holes until they are written. NTFS and ReFS otherwise allocate
// (reserve) the whole extended range right away, while POSIX filesystems leave
// a hole for a plain extension anyway. Only extensions made after the call
// are affected; space that is already allocated stays allocated.
//
// Opt-in rather than the default, because it changes behaviour beyond space:
// - writing into a hole needs free space at that moment: on a full volume the
//   page fault raises EXCEPTION_IN_PAGE_ERROR (as SIGBUS does on POSIX)
//   instead of the extension failing up front;
// - on NTFS, page faults on a mapped view of a sparse file are slower even
//   where the file is fully allocated, so re-reading it through a mapping
//   costs more;
// - FSCTL_DUPLICATE_EXTENTS_TO_FILE (ReFS block cloning) requires the target
//   of a sparse source to be sparse as well.
// Returns false where the filesystem has no sparse files (e.g. FAT, exFAT);
// the file is then simply extended as before.
bool make_sparse( file_handle::reference ) noexcept;

// Deallocates the byte range [offset, offset + length) of the file: it reads
// back as zeros, occupies no disk space (nor page cache) and the file size is
// unchanged, so it can be used to give back the backing store of data that is
// no longer needed while the file stays mapped and addressable. The range is
// clamped to the current file size.
//
// Whole filesystem blocks (clusters) inside the range are freed, partial ones
// at its edges are zeroed (they stay allocated). Mapped views of the file
// observe the zeros afterwards.
//
// Implemented with FSCTL_SET_ZERO_DATA, which deallocates only on a file
// marked sparse (see make_sparse(), call it before the file is filled): on a
// non-sparse file the range is zero-filled, which is equally correct to read
// but does not give any space back (and allocates if it was a hole).
//
// Returns false where the filesystem cannot do it (the file is then
// unchanged); never throws.
bool punch_hole( file_handle::reference, std::uint64_t offset, std::uint64_t length ) noexcept;

// https://msdn.microsoft.com/en-us/library/ms810613.aspx Managing Memory-Mapped Files

mapping create_mapping( file_handle && file, flags::mapping, std::uint64_t maximum_size, char const * name ) noexcept;

mapping create_mapping
(
    file_handle &&,
    flags::access_privileges::object,
    flags::access_privileges::child_process,
    flags::mapping          ::share_mode,
    std  ::size_t size
) noexcept;

//------------------------------------------------------------------------------
} // namespace win32
//------------------------------------------------------------------------------
} // namespace psi::vm
//------------------------------------------------------------------------------
