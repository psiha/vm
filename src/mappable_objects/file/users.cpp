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

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <thread>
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
    OVERLAPPED user_byte_position( HANDLE const event = nullptr ) noexcept
    {
        OVERLAPPED position{};
        position.Offset     = static_cast<DWORD>( user_byte       );
        position.OffsetHigh = static_cast<DWORD>( user_byte >> 32 );
        position.hEvent     = event;
        return position;
    }

    bool lock_user_byte( HANDLE const file, DWORD const flags ) noexcept
    {
        auto position{ user_byte_position() };
        if ( ::LockFileEx( file, flags | LOCKFILE_FAIL_IMMEDIATELY, 0, 1, 0, &position ) )
            return true;
        if ( ( flags & LOCKFILE_FAIL_IMMEDIATELY ) || ( ::GetLastError() != ERROR_LOCK_VIOLATION ) )
            return false;
        // A lock that has to wait waits on an event of its own. A file opened
        // for overlapped I/O answers it with ERROR_IO_PENDING, and a wait on
        // the file handle would also end when other I/O on it completes.
        auto const event{ ::CreateEventW( nullptr, TRUE, FALSE, nullptr ) };
        if ( !event ) [[ unlikely ]]
            return false;
        position = user_byte_position( event );
        DWORD unused;
        auto const locked
        {
            ::LockFileEx( file, flags, 0, 1, 0, &position ) ||
            ( ( ::GetLastError() == ERROR_IO_PENDING ) && ::GetOverlappedResult( file, &position, &unused, TRUE ) )
        };
        ::CloseHandle( event );
        return locked;
    }

    // Locks taken by one handle on the same byte stack: unlock them all.
    void unlock_user_byte( HANDLE const file ) noexcept
    {
        for ( ;; )
        {
            auto position{ user_byte_position() };
            if ( !::UnlockFileEx( file, 0, 1, 0, &position ) )
                break;
        }
    }
#elif defined( F_OFD_SETLK )
    static_assert( sizeof( off_t ) == 8, "the user byte needs a 64 bit off_t" );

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
    static_assert( sizeof( off_t ) == 8, "the user byte needs a 64 bit off_t" );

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

namespace
{
    file_user_registration_result try_register_once( file_handle::reference const file ) noexcept
    {
        using enum file_user_registration_result;
#if defined( _WIN32 )
        if ( lock_user_byte( file, LOCKFILE_FAIL_IMMEDIATELY ) )
            return registered;
        return ( ::GetLastError() == ERROR_LOCK_VIOLATION ) ? excluded : failed;
#elif defined( F_OFD_SETLK )
        if ( lock_user_byte( file, F_OFD_SETLK, F_RDLCK ) == 0 )
            return registered;
        return ( ( errno == EAGAIN ) || ( errno == EACCES ) ) ? excluded : failed;
#else
        if ( flock_retrying( file, LOCK_SH | LOCK_NB ) == 0 )
            return registered;
        return ( errno == EWOULDBLOCK ) ? excluded : failed;
#endif
    }
} // anonymous namespace

file_user_registration_result try_register_file_user( file_handle::reference const file, std::chrono::steady_clock::time_point const deadline ) noexcept
{
    // The owner holds the exclusive lock for the length of one shrink: ask
    // again after a pause that doubles up to a limit.
    using namespace std::chrono_literals;
    for ( std::chrono::steady_clock::duration pause{ 1ms }; ; pause = std::min<std::chrono::steady_clock::duration>( pause * 2, 64ms ) )
    {
        auto const result{ try_register_once( file ) };
        if ( result != file_user_registration_result::excluded )
            return result;
        auto const now{ std::chrono::steady_clock::now() };
        if ( now >= deadline )
            return result;
        std::this_thread::sleep_for( std::min( pause, deadline - now ) );
    }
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

void file_user_registration::end() noexcept
{
    if ( *this )
        unregister_file_user( std::exchange( file_, file_handle::invalid_value ) );
}

bool file_has_users( file_handle::const_reference const file ) noexcept
{
#if defined( _WIN32 )
    // Taking and dropping the exclusive lock changes nothing the caller sees:
    // it cannot be taken over a shared lock of the same handle.
    file_handle::reference const probe{ file.value };
    if ( !exclude_file_users( probe ) )
        return true;
    readmit_file_users( probe );
    return false;
#else
    // Only asks: a flock() of the exclusive lock would first drop a shared
    // lock the open file holds. On the BSDs F_GETLK sees flock() locks too.
#   if defined( F_OFD_GETLK )
    auto const command{ F_OFD_GETLK };
#   else
    auto const command{ F_GETLK };
#   endif
    struct flock lock{};
    lock.l_type   = F_WRLCK;
    lock.l_whence = SEEK_SET;
    lock.l_start  = static_cast<off_t>( user_byte );
    lock.l_len    = 1;
    if ( ::fcntl( file.value, command, &lock ) != 0 )
        return true; // cannot tell: assume there are users
    return lock.l_type != F_UNLCK;
#endif
}

//------------------------------------------------------------------------------
} // namespace psi::vm
//------------------------------------------------------------------------------
