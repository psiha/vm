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
// Part of the psi::vm_containers target: vm::vector offers populate() for the
// memory of any storage. Like src/containers/errors.cpp, this file needs none of
// psi.vm's dependencies to compile, and neither do the two headers it includes.
//------------------------------------------------------------------------------
#include <psi/vm/page_size.hpp>
#include <psi/vm/populate.hpp>

#include <cstdint>

#if defined( __linux__ ) && !defined( __ANDROID__ )
#   include <cerrno>
#   include <sys/mman.h>
#   ifndef MADV_POPULATE_READ // Linux 5.14
#       define MADV_POPULATE_READ  22
#       define MADV_POPULATE_WRITE 23
#   endif
#endif
//------------------------------------------------------------------------------
namespace psi::vm
{
//------------------------------------------------------------------------------

bool populate( void * const address, std::size_t const size, [[ maybe_unused ]] populate_access const access ) noexcept
{
    // align_up/align_down are not used here because align.hpp needs Boost and psi
    // headers that this file must not require.
    auto constexpr mask { std::uintptr_t{ page_size } - 1 };
    auto const     first{ reinterpret_cast<std::uintptr_t>( address ) };
    auto const     begin{ ( first + mask ) & ~mask };
    auto const     end  { ( first + size ) & ~mask };
    if ( end <= begin )
        return true;
#if defined( __linux__ ) && !defined( __ANDROID__ )
    auto const advice{ ( access == populate_access::write ) ? MADV_POPULATE_WRITE : MADV_POPULATE_READ };
    // (EINTR: a signal arrived, what was done stays done: go on)
    while ( ::madvise( reinterpret_cast<void *>( begin ), end - begin, advice ) != 0 )
        if ( errno != EINTR )
            return false; // ENOMEM: no memory or a hole in the range, EFAULT/EINVAL: a mapping that cannot be populated
    return true;
#else
    // Nothing populates committed memory that was never touched on Windows:
    // PrefetchVirtualMemory leaves such pages non-resident (measured).
    return false;
#endif
}

//------------------------------------------------------------------------------
} // namespace psi::vm
//------------------------------------------------------------------------------
