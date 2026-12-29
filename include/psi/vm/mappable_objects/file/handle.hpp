////////////////////////////////////////////////////////////////////////////////
///
/// \file file/handle.hpp
/// ---------------------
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

#include <psi/vm/handles/handle.hpp>
//------------------------------------------------------------------------------
namespace psi::vm
{
//------------------------------------------------------------------------------

#if __has_include( <unistd.h> )
using file_handle = handle; // "Everything is a file" unofficial *nix philosophy
#else
struct file_handle : PSI_VM_IMPL()::handle
{
    using handle::handle;

    using       reference = handle_ref<file_handle, false>;
    using const_reference = handle_ref<file_handle, true >;
}; // struct file_handle
#endif

//! When the filesystem allocates storage for the bytes of a mapped file. A
//! property of the mapping, given when the file is opened.
enum class storage_allocation : bool
{
    //! When they are written back. Growth is cheap, but on a full disk a store
    //! into the view raises SIGBUS (on Windows, for a sparse file,
    //! EXCEPTION_IN_PAGE_ERROR), which ends the process.
    on_write,
    //! Before they are stored to: in the opening, for the holes that the file
    //! has below its size, and in the growth of the size. On a full disk these
    //! fail, as for any other reason, and a store does not. Reserved capacity
    //! takes no disk space (on Windows only in a sparse file).
    up_front
};

//------------------------------------------------------------------------------
} // namespace psi::vm
//------------------------------------------------------------------------------
