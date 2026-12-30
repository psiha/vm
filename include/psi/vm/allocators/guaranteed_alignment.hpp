////////////////////////////////////////////////////////////////////////////////
///
/// \file guaranteed_alignment.hpp
/// ------------------------------
///
/// Copyright (c) Domagoj Saric.
///
/// Use, modification and distribution is subject to the
/// Boost Software License, Version 1.0.
///
////////////////////////////////////////////////////////////////////////////////
//------------------------------------------------------------------------------
#pragma once

#include <cstddef>
#include <cstdint> // __GLIBC__, where it is the C library
//------------------------------------------------------------------------------
namespace psi::vm::detail
{
//------------------------------------------------------------------------------

// The largest alignment that malloc() gives to every block that is large enough
// to need it. A larger one ("over-aligned") takes the functions for aligned blocks.
// https://www.gnu.org/software/libc/manual/html_node/Aligned-Memory-Blocks.html
inline std::uint8_t constexpr guaranteed_alignment{ 16 }; // all known x64 and arm64 platforms

// Two blocks for which malloc() was asked for the same size can differ in usable
// size by up to this many bytes. glibc does not split off a remainder that is
// smaller than its smallest block; the block that it returns keeps those bytes.
#if defined( __GLIBC__ )
inline std::size_t constexpr malloc_usable_size_difference{ 4 * sizeof( std::size_t ) }; // glibc's smallest block
#else
inline std::size_t constexpr malloc_usable_size_difference{ 0 };
#endif

//------------------------------------------------------------------------------
} // namespace psi::vm::detail
//------------------------------------------------------------------------------
