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

#include <cstdint>
//------------------------------------------------------------------------------
namespace psi::vm::detail
{
//------------------------------------------------------------------------------

// The largest alignment that malloc() gives to every block that is large enough
// to need it. A larger one ("over-aligned") takes the functions for aligned blocks.
// https://www.gnu.org/software/libc/manual/html_node/Aligned-Memory-Blocks.html
inline std::uint8_t constexpr guaranteed_alignment{ 16 }; // all known x64 and arm64 platforms

//------------------------------------------------------------------------------
} // namespace psi::vm::detail
//------------------------------------------------------------------------------
