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
// The out-of-line error functions of the containers and their allocators. This
// file and src/allocators/memory.cpp are the psi::vm_containers target, so a
// program can use the containers without compiling any memory mapping code.
//
// The file includes only standard headers. A project that includes vm.cmake and
// attaches psi.vm's dependencies to psi::vm alone can therefore still compile it.
// allocators/allocator_base.hpp and containers/abi.hpp declare the functions.
// The definitions here must spell the parameter types exactly as the declarations
// do: with no declaration in sight, the Microsoft ABI puts even a parameter's top
// level const into the symbol name.
//------------------------------------------------------------------------------
#include <cstdio>
#include <cstdlib>
#include <new>
#include <stdexcept>

// The same attributes as PSI_COLD (psi/build/attributes.hpp), which the
// declarations carry.
#if defined( __clang__ )
#   define PSI_VM_COLD [[ gnu::cold, clang::minsize ]]
#elif defined( __GNUC__ ) && !defined( _MSC_VER )
#   define PSI_VM_COLD [[ gnu::cold ]]
#else
#   define PSI_VM_COLD
#endif
//------------------------------------------------------------------------------
namespace psi::vm::detail
{
//------------------------------------------------------------------------------

[[ noreturn ]] PSI_VM_COLD void throw_out_of_range( char const * msg ) { throw std::out_of_range( msg ); }
#if PSI_MALLOC_OVERCOMMIT != PSI_OVERCOMMIT_Full
[[ noreturn ]] PSI_VM_COLD void throw_bad_alloc()
{
#   ifdef _MSC_VER
    std::_Xbad_alloc();
#   else
    throw std::bad_alloc{};
#   endif
}
#else
[[ noreturn ]] PSI_VM_COLD void throw_bad_alloc() noexcept
{
    std::fputs( "psi::vm: out of memory\n", stderr );
    std::abort();
}
#endif
// This one does not depend on the overcommit policy: a failed in place command is
// not a failed allocation. See the declaration in allocators/allocator_base.hpp.
[[ noreturn ]] PSI_VM_COLD void throw_command_failure()
{
#ifdef _MSC_VER
    std::_Xbad_alloc();
#else
    throw std::bad_alloc{};
#endif
}
// A length error does not depend on the policy either: it reports a request that
// the size type cannot express, and no allocation policy makes such a request
// acceptable. See the declaration in allocators/allocator_base.hpp.
[[ noreturn ]] PSI_VM_COLD void throw_length_error()
{
    throw std::length_error{ "psi::vm: requested size exceeds the allocator's addressable byte range" };
}

//------------------------------------------------------------------------------
} // namespace psi::vm::detail
//------------------------------------------------------------------------------
