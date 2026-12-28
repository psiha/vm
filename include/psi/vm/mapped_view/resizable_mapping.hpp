////////////////////////////////////////////////////////////////////////////////
///
/// \file resizable_mapping.hpp
/// ---------------------------
///
/// A mappable object (a file or anonymous memory) and the one view that maps
/// it from its beginning, resized together.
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
#pragma once

#include <psi/vm/error/error.hpp>
#include <psi/vm/mappable_objects/file/file.hpp>
#include <psi/vm/mappable_objects/file/utility.hpp>
#include <psi/vm/mapped_view/mapped_view.hpp>
#include <psi/vm/mapping/mapping.hpp>

#include <psi/build/disable_warnings.hpp>

#include <cstddef>
#include <limits>
//------------------------------------------------------------------------------
namespace psi::vm
{
//------------------------------------------------------------------------------

//! When the filesystem allocates storage for the bytes a file grows by.
enum class storage_allocation : bool
{
    on_write, //!< when they are written back: growth is cheap, but a store into the view raises SIGBUS (POSIX) when the disk is full
    up_front  //!< in the growth itself, which then fails when the disk is full (see extend_allocated())
};

////////////////////////////////////////////////////////////////////////////////
///
/// \class resizable_mapping
///
/// \brief Maps a plain file whole, to read and to write, and resizes it. The
/// file holds the mapped bytes and nothing else: no header, no rounding of its
/// length.
///
/// The file is opened once: the view, the length and the flushes all refer to
/// the same open file, whatever happens to its name.
///
/// An open empty file has a null data() and no view. Growing and shrinking can
/// move the view.
///
/// The containers with a header (mem_mapping) are built on this class.
///
////////////////////////////////////////////////////////////////////////////////

PSI_WARNING_DISABLE_PUSH()
PSI_WARNING_CLANGCL_DISABLE( -Wignored-attributes )

class [[ clang::trivial_abi ]] resizable_mapping
{
public:
    using value_type = std::byte;
    using  size_type = std::size_t;

    constexpr resizable_mapping() = default;

    //! Opens the file, or creates an empty one.
    fallible_result<void> open( auto const * const file_name ) noexcept { return open( create_file( file_name, create_rw_file_flags() ) ); }
    //! Takes over a file that is open for reading and writing.
    fallible_result<void> open( file_handle && ) noexcept;

    [[ nodiscard, gnu::pure ]] explicit operator bool() const noexcept { return mapping_ || mapping_.is_file_based(); }

    [[ nodiscard, gnu::pure ]] value_type * data() const noexcept { return view_.data(); }

    //! The length of the view.
    [[ nodiscard, gnu::pure ]] size_type  mapped_size() const noexcept { return view_.size(); }
    //! The length of the mapped object, from the operating system: on POSIX
    //! that of the file, on Windows that of the section. Whether something else
    //! changed the file: get_size( underlying_file() ).
    [[ nodiscard, gnu::pure ]] size_type storage_size() const noexcept { return get_size( mapping_ ); }

    [[ nodiscard, gnu::pure ]] bool file_backed() const noexcept { return mapping_.is_file_based(); }

    auto underlying_file() const noexcept { return mapping_.underlying_file(); }

    //! Grows the object and the view to target_size bytes; the new ones read
    //! as zeros. After a failure both have the length they had, unless that
    //! cannot be restored either: the file is then longer than mapped_size().
    fallible_result<void> expand( size_type target_size, storage_allocation = storage_allocation::on_write ) noexcept;

    //! Shrinks the object and the view to target_size bytes, any number of
    //! them. A failure can leave the object longer than the view, and on
    //! Windows, where the view has to be mapped again, no view.
    fallible_result<void> shrink( size_type const target_size ) noexcept { return shrink( target_size, target_size ); }

    void unmap() noexcept { view_.unmap(); }

    void close() noexcept { unmap(); mapping_.close(); }

    void                  flush_async   ( size_type beginning, size_type size ) const noexcept;
    //! Returns when the bytes, and a file length that covers them, are on the
    //! device. (A changed length without bytes to flush, after shrink(), needs
    //! flush_blocking( underlying_file() ).)
    fallible_result<void> flush_blocking( size_type beginning, size_type size ) const noexcept;

protected:
    //! An object_size for shrink() that leaves the object as long as it is.
    static size_type constexpr keep_object_size{ std::numeric_limits<size_type>::max() };

    //! Maps the first mapping_size bytes of the file, which has at least as
    //! many, or as many bytes of anonymous memory when there is no file.
    err::result_or_error<void, error> map( file_handle, size_type mapping_size ) noexcept;

    //! Shrinks the view and the object, each to a length of its own.
    fallible_result<void> shrink( size_type view_size, size_type object_size ) noexcept;

protected:
    extendable_mapped_view view_;
    mapping                mapping_;
}; // class resizable_mapping

PSI_WARNING_DISABLE_POP()

//------------------------------------------------------------------------------
} // namespace psi::vm
//------------------------------------------------------------------------------
