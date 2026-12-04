////////////////////////////////////////////////////////////////////////////////
///
/// \file mappable_objects/file/users.cpp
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
#if defined( __linux__ ) && !defined( _GNU_SOURCE )
#   define _GNU_SOURCE // F_OFD_SETLK
#endif

#include <psi/vm/mappable_objects/file/users.hpp>

#include <boost/assert.hpp>

#ifdef _WIN32
#include <psi/vm/detail/win32.hpp>
#else
#include <fcntl.h>
#include <sys/file.h>
#include <unistd.h>

#include <cerrno>
#endif

#include <cstdint>
//------------------------------------------------------------------------------
namespace psi::vm
{
//------------------------------------------------------------------------------

namespace
{
    // The byte the locks are taken on: far past the end of any real file, so
    // a lock never covers data (Windows byte range locks are mandatory for
    // ReadFile/WriteFile) and the largest offset every system accepts.
    constexpr std::uint64_t user_byte{ ( std::uint64_t{ 1 } << 63 ) - 2 };

#if defined( _WIN32 )
    OVERLAPPED user_byte_position() noexcept
    {
        OVERLAPPED position{};
        position.Offset     = static_cast<DWORD>( user_byte       );
        position.OffsetHigh = static_cast<DWORD>( user_byte >> 32 );
        return position;
    }

    bool lock_user_byte( HANDLE const file, DWORD const flags ) noexcept
    {
        auto position{ user_byte_position() };
        if ( ::LockFileEx( file, flags, 0, 1, 0, &position ) )
            return true;
        // A file opened for overlapped I/O answers a lock that has to wait
        // with ERROR_IO_PENDING.
        DWORD unused;
        return ( ::GetLastError() == ERROR_IO_PENDING ) && ::GetOverlappedResult( file, &position, &unused, TRUE );
    }

    void unlock_user_byte( HANDLE const file ) noexcept
    {
        auto position{ user_byte_position() };
        ::UnlockFileEx( file, 0, 1, 0, &position );
    }
#elif defined( F_OFD_SETLK )
    int lock_user_byte( int const fd, int const command, short const type ) noexcept
    {
        struct flock lock{};
        lock.l_type   = type;
        lock.l_whence = SEEK_SET;
        lock.l_start  = static_cast<off_t>( user_byte );
        lock.l_len    = 1;
        int result;
        do { result = ::fcntl( fd, command, &lock ); } while ( ( result != 0 ) && ( errno == EINTR ) );
        return result;
    }
#else // flock(): the whole file
    int flock_retrying( int const fd, int const operation ) noexcept
    {
        int result;
        do { result = ::flock( fd, operation ); } while ( ( result != 0 ) && ( errno == EINTR ) );
        return result;
    }
#endif
} // anonymous namespace

err::fallible_result<void, error> register_file_user( file_handle::reference const file ) noexcept
{
#if defined( _WIN32 )
    if ( lock_user_byte( file, 0 ) )
#elif defined( F_OFD_SETLK )
    if ( lock_user_byte( file, F_OFD_SETLKW, F_RDLCK ) == 0 )
#else
    if ( flock_retrying( file, LOCK_SH ) == 0 )
#endif
        return err::success;
    return error{};
}

void unregister_file_user( file_handle::reference const file ) noexcept
{
#if defined( _WIN32 )
    unlock_user_byte( file );
#elif defined( F_OFD_SETLK )
    lock_user_byte( file, F_OFD_SETLK, F_UNLCK );
#else
    flock_retrying( file, LOCK_UN );
#endif
}

bool exclude_file_users( file_handle::reference const file ) noexcept
{
#if defined( _WIN32 )
    return lock_user_byte( file, LOCKFILE_EXCLUSIVE_LOCK | LOCKFILE_FAIL_IMMEDIATELY );
#elif defined( F_OFD_SETLK )
    return lock_user_byte( file, F_OFD_SETLK, F_WRLCK ) == 0;
#else
    return flock_retrying( file, LOCK_EX | LOCK_NB ) == 0;
#endif
}

void readmit_file_users( file_handle::reference const file ) noexcept { unregister_file_user( file ); }

bool file_has_users( file_handle::const_reference const file ) noexcept
{
#if defined( F_OFD_GETLK ) && !defined( _WIN32 )
    struct flock lock{};
    lock.l_type   = F_WRLCK;
    lock.l_whence = SEEK_SET;
    lock.l_start  = static_cast<off_t>( user_byte );
    lock.l_len    = 1;
    if ( ::fcntl( file.value, F_OFD_GETLK, &lock ) != 0 )
        return true; // cannot tell: assume there are users
    return lock.l_type != F_UNLCK;
#else
    // Taking and dropping the exclusive lock changes nothing the caller sees.
    file_handle::reference const probe{ file.value };
    if ( !exclude_file_users( probe ) )
        return true;
    readmit_file_users( probe );
    return false;
#endif
}

//------------------------------------------------------------------------------
} // namespace psi::vm
//------------------------------------------------------------------------------
