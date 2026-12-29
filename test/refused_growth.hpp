////////////////////////////////////////////////////////////////////////////////
///
/// \file refused_growth.hpp
/// ------------------------
///
/// For tests of a growth that fails.
///
////////////////////////////////////////////////////////////////////////////////
//------------------------------------------------------------------------------
#pragma once

#include <psi/vm/error/error.hpp>

#include <gtest/gtest.h>

#include <csignal>
#include <cstdint>

#ifndef _WIN32
#   include <sys/resource.h>
#endif
//------------------------------------------------------------------------------
namespace psi::vm
{
//------------------------------------------------------------------------------

//! Whether step throws, as a growth that fails does (what it throws depends on
//! the system: error, an NTSTATUS, std::bad_alloc).
inline bool refused( auto && step )
{
    try { step(); return false; }
    catch ( ... ) { return true; }
}

#ifndef _WIN32
//! While it lives, this process can make no file longer than the limit: a
//! growth past it fails with EFBIG.
class [[ nodiscard ]] file_size_limit
{
public:
    explicit file_size_limit( std::uint64_t const bytes )
    {
        EXPECT_EQ( ::getrlimit( RLIMIT_FSIZE, &before_ ), 0 );
        auto limited{ before_ };
        limited.rlim_cur = static_cast<rlim_t>( bytes );
        EXPECT_EQ( ::setrlimit( RLIMIT_FSIZE, &limited ), 0 );
    }
    ~file_size_limit()
    {
        EXPECT_EQ( ::setrlimit( RLIMIT_FSIZE, &before_ ), 0 );
        std::signal( SIGXFSZ, handler_ );
    }
    file_size_limit( file_size_limit const & ) = delete;

private:
    rlimit before_{};
    void ( * handler_ )( int ) { std::signal( SIGXFSZ, SIG_IGN ) };
}; // class file_size_limit
#endif // !_WIN32

//------------------------------------------------------------------------------
} // namespace psi::vm
//------------------------------------------------------------------------------
