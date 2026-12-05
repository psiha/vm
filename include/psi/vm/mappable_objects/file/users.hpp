////////////////////////////////////////////////////////////////////////////////
///
/// \file mappable_objects/file/users.hpp
/// -------------------------------------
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
#include <psi/vm/mappable_objects/file/handle.hpp>

#include <psi/err/fallible_result.hpp>

#include <chrono>
#include <cstdint>
#include <utility>

#if !PSI_VM_FILE_USERS
#   error "Users of a file need psi::vm built with PSI_VM_FILE_USERS (CMake option PSI_VM_FILE_USERS=ON)"
#endif
//------------------------------------------------------------------------------
namespace psi::vm
{
//------------------------------------------------------------------------------

// Users of a file another process owns
// ------------------------------------
// A process that maps a file it does not own (another process writes it and
// may make it shorter) registers each open file it maps as a user of that
// file. The owner of the file checks for users before it makes the file
// shorter and leaves its length alone while there are any: a file that gets
// shorter ends the pages past its new length in every mapping of it, and a
// reader that still touches one is killed (SIGBUS, or an in-page error on
// Windows).
//
// A registration is a shared lock on one byte far past the end of any real
// file, so it never covers data and never conflicts with I/O. The system
// releases it when the open file it was taken on is closed for good, which
// includes the death of the process that holds it: a reader that crashes does
// not keep the file long for ever. The owner takes the exclusive lock on the
// same byte, without waiting, around a shrink: when it gets it there are no
// users and none can register until it lets go.
//
// The lock belongs to the open file (not to the process), so:
// - the owner registers and checks through different opens of the file (a
//   registration through the owner's own open would not conflict with the
//   owner's check). exclude_file_users() and readmit_file_users() take an
//   open file that is not registered;
// - an open file is registered or it is not: registering it again changes
//   nothing, and one unregister_file_user() ends its registration;
// - a registration travels with its open file: a file opened and registered by
//   the owner and then handed to a reader (a descriptor passed over a UNIX
//   socket, or inherited) is the reader's registration from then on, as soon
//   as the owner closes its copy. That closes the window between a reader
//   learning the file length and registering;
// - a child process that inherits a registered open file keeps the
//   registration, and so the file long, for as long as it holds it. Files
//   psi::vm opens are not inherited unless asked for
//   (flags::access_privileges::child_process::inherits); open files that
//   other code registers should be close-on-exec or non-inheritable too.
//
// The locks protect the file only from processes on the same machine: on
// network and FUSE file systems locks can be local to one machine or missing.
//
// Per system:
// - Linux: an open file description lock (F_OFD_SETLK). It lives as long as
//   the open file description, and a mapping made through it keeps it alive:
//   the registration lasts until the last such mapping goes, even after the
//   descriptor is closed.
// - macOS: an open file description lock too. It ends when the last
//   descriptor of the open file is closed, mappings do not keep it: keep the
//   registered handle open for as long as the file is mapped.
// - Other BSDs: flock(), which locks the whole file (they have no open file
//   description locks). It ends like the macOS lock. The owner must not
//   flock() the file for anything else.
// - Windows: LockFileEx() on the same byte. It ends when the handle is closed
//   or the process ends, mappings do not keep it: keep the registered handle
//   open for as long as the file is mapped. Windows itself refuses to make a
//   file shorter while any process maps a view of it (ERROR_USER_MAPPED_FILE),
//   and the file then keeps its length; the check spares the owner that
//   failure.
//
// Readers call register_file_user() before they read the file length and map
// the file. It waits while the owner holds the exclusive lock, that is, for
// the length of one shrink. A reader that must not wait for ever (the owner
// can stall while it holds the lock) uses try_register_file_user().

//! Registers the open file as a user of the file. Waits while the owner is
//! making the file shorter. Fails only on a system error (for example on a
//! file system without locks).
err::fallible_result<void, error> register_file_user( file_handle::reference ) noexcept;

enum class file_user_registration_result : std::uint8_t
{
    registered, //!< the open file is registered
    excluded,   //!< the owner held the exclusive lock until the deadline
    failed      //!< a system error (for example a file system without locks)
};

//! Registers the open file like register_file_user(), but waits for the owner
//! only until the deadline. The default deadline tries once, without waiting.
[[ nodiscard ]] file_user_registration_result
try_register_file_user( file_handle::reference, std::chrono::steady_clock::time_point deadline = {} ) noexcept;

//! Ends a registration before the file is closed (closing it ends it too).
void unregister_file_user( file_handle::reference ) noexcept;

//! Ends the registration of an open file when it goes out of scope. It must
//! not outlive the open file: close the file only after the registration
//! ended or was released.
class [[ nodiscard ]] file_user_registration
{
public:
    file_user_registration() noexcept = default;
    //! Takes over the registration the open file holds.
    explicit file_user_registration( file_handle::reference const registered ) noexcept : file_{ registered.value } {}
    //! A temporary open file closes before the registration ends.
    explicit file_user_registration( file_handle && ) = delete;
    file_user_registration( file_user_registration && other ) noexcept : file_{ std::exchange( other.file_, file_handle::invalid_value ) } {}
    file_user_registration & operator=( file_user_registration && other ) noexcept
    {
        end();
        file_ = std::exchange( other.file_, file_handle::invalid_value );
        return *this;
    }
    ~file_user_registration() noexcept { end(); }

    //! Ends the registration now.
    void end() noexcept;
    //! Leaves the registration to the open file, for example one handed to
    //! another process: it ends when the open file is closed for good.
    void release() noexcept { file_ = file_handle::invalid_value; }

    explicit operator bool() const noexcept { return file_ != file_handle::invalid_value; }

private:
    file_handle::native_handle_t file_{ file_handle::invalid_value };
}; // class file_user_registration

//! Owner side: takes the exclusive lock if there are no users, without
//! waiting. True means there are none and none can register until
//! readmit_file_users(). False means there are users (or the lock could not be
//! taken): leave the file length alone.
[[ nodiscard ]] bool exclude_file_users( file_handle::reference ) noexcept;
void readmit_file_users( file_handle::reference ) noexcept;

//! Owner side: whether the file has users right now. Only a hint: a user may
//! register right after it answers; use exclude_file_users() around a change.
//! It only asks: it changes no registration. Given a registered open file, it
//! may count that registration too.
[[ nodiscard ]] bool file_has_users( file_handle::const_reference ) noexcept;

//------------------------------------------------------------------------------
} // namespace psi::vm
//------------------------------------------------------------------------------
