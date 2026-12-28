////////////////////////////////////////////////////////////////////////////////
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
// The definitions for a program that has none of its own. This file must define
// nothing else that other files use, and all five of the functions: see memory.hpp.
//------------------------------------------------------------------------------
#include <psi/vm/allocators/crt_memory.hpp>
#include <psi/vm/allocators/memory.hpp>
//------------------------------------------------------------------------------
namespace psi::vm
{
//------------------------------------------------------------------------------

#if PSI_MALLOC_OVERCOMMIT == PSI_OVERCOMMIT_Full
namespace detail { [[ noreturn ]] void throw_bad_alloc() noexcept; } // src/containers/errors.cpp
#endif

namespace memory
{
    static void * checked( void * const block ) noexcept
    {
#   if PSI_MALLOC_OVERCOMMIT == PSI_OVERCOMMIT_Full
        if ( !block ) [[ unlikely ]]
            detail::throw_bad_alloc();
#   endif
        return block;
    }

    void *      allocate   (                           std::size_t const size, std::size_t const alignment ) noexcept { return checked( detail::crt_allocate   (        size, alignment ) ); }
    void *      reallocate ( void       * const block, std::size_t const size, std::size_t const alignment ) noexcept { return checked( detail::crt_reallocate ( block, size, alignment ) ); }
    void        deallocate ( void       * const block,                         std::size_t const alignment ) noexcept {                 detail::crt_deallocate ( block,       alignment )  ; }
    std::size_t usable_size( void const * const block,                         std::size_t const alignment ) noexcept { return          detail::crt_usable_size( block,       alignment )  ; }
    void        trim       (                                                                               ) noexcept {                 detail::crt_trim       (                        )  ; }
} // namespace memory

//------------------------------------------------------------------------------
} // namespace psi::vm
//------------------------------------------------------------------------------
