////////////////////////////////////////////////////////////////////////////////
///
/// \file page_size.hpp
/// -------------------
///
/// Page size and allocation granularity constants. Kept apart from
/// allocation.hpp so that code which needs only these does not include the
/// operating system's headers.
///
/// Copyright (c) Domagoj Saric 2023 - 2026.
///
/// Use, modification and distribution is subject to the
/// Boost Software License, Version 1.0.
/// (See accompanying file LICENSE_1_0.txt or copy at
/// http://www.boost.org/LICENSE_1_0.txt)
///
/// For more information, see http://www.boost.org
///
////////////////////////////////////////////////////////////////////////////////
#pragma once

#include <cstdint>
//------------------------------------------------------------------------------
namespace psi::vm
{
//------------------------------------------------------------------------------

#if defined( _WIN32 )

inline std::uint16_t constexpr page_size          {  4 * 1024 };
inline std::uint16_t constexpr commit_granularity {  4 * 1024 };
inline std::uint32_t constexpr reserve_granularity{ 64 * 1024 };

#else // POSIX

#if defined( __APPLE__ ) && defined( __aarch64__ )
// https://bugzilla.redhat.com/show_bug.cgi?id=2001569
inline std::uint16_t constexpr page_size{ 16 * 1024 };
#else
// TODO AArch64 https://www.kernel.org/doc/html/next/arm64/memory.html
inline std::uint16_t constexpr page_size{ 4 * 1024 };
#endif

inline std::uint16_t constexpr  commit_granularity{ page_size };
inline std::uint16_t constexpr reserve_granularity{ page_size };

#endif // platform

//------------------------------------------------------------------------------
} // namespace psi::vm
//------------------------------------------------------------------------------
