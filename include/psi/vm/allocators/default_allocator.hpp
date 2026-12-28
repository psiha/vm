////////////////////////////////////////////////////////////////////////////////
///
/// \file default_allocator.hpp
/// ---------------------------
///
/// The allocator that the heap allocating containers use unless told otherwise:
/// mimalloc where it is built in (PSI_VM_HAS_MIMALLOC), the CRT's elsewhere.
///
/// Copyright (c) Domagoj Saric.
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

#if PSI_VM_HAS_MIMALLOC
#   include <psi/vm/allocators/mimalloc.hpp>
#else
#   include <psi/vm/allocators/crt.hpp>
#endif

#include <cstddef>
//------------------------------------------------------------------------------
namespace psi::vm
{
//------------------------------------------------------------------------------

#if PSI_VM_HAS_MIMALLOC
template <typename T, typename sz_t = std::size_t>
using default_allocator = mimalloc_allocator<T, sz_t>;
#else
template <typename T, typename sz_t = std::size_t>
using default_allocator = crt_allocator<T, sz_t>;
#endif

//------------------------------------------------------------------------------
} // namespace psi::vm
//------------------------------------------------------------------------------
