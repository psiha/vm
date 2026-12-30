////////////////////////////////////////////////////////////////////////////////
///
/// \file memory.hpp
/// ----------------
///
/// The functions that default_allocator, and so every container that is not given
/// another allocator, gets its memory from.
///
/// psi.vm's static library defines them with the C library's functions
/// (src/allocators/memory.cpp). On macOS those copy a large block into a new one
/// when it outgrows its room, instead of growing it with realloc(), which costs
/// the copying and, for a block that grows only once, more memory: see
/// crt_memory.hpp. A program that wants another allocator defines
/// them itself, all five, in one of its own source files: the linker then leaves
/// the library's definitions out. A program that defines only some of them, and
/// uses another one, does not link, because the library defines the five in one
/// object file. Apple's linker is an exception when it strips dead code
/// (-dead_strip, as in an optimised build): it links such a program, which then
/// has some functions of its own and the others of the library.
/// Do not put the definitions into a library: whether the linker
/// takes them would depend on the order of the libraries.
///
/// Includes only standard headers.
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
//------------------------------------------------------------------------------
/// An alignment of up to detail::guaranteed_alignment (16) asks for an ordinary
/// block, a larger one for an over-aligned block. All calls for one block pass
/// alignments of the same kind; for an over-aligned block they pass the same one.
///
/// Every block has to be aligned to the alignment it is asked for with. Who calls
/// these functions, as default_allocator does, keeps two rules:
///  - with an alignment above 8 and up to 16 the size is at least 16;
///  - reallocate() is not given the size 0.
/// So the ordinary functions of an allocator that aligns blocks of less than 16
/// bytes only to 8 (mimalloc, jemalloc, tcmalloc) give every alignment up to 16.
///
/// Null means that there is no memory. If the program is built with the overcommit
/// policy Full, the functions never return null: they end the program with a
/// message.
////////////////////////////////////////////////////////////////////////////////
namespace psi::vm::memory
{
//------------------------------------------------------------------------------

[[ nodiscard, gnu::malloc ]] void * allocate( std::size_t size, std::size_t alignment ) noexcept;

//! Changes the size of a block, which can move it, or allocates one if block is
//! null. The size is not 0. If there is no memory the old block stays as it was. A
//! size that fits into the old block always succeeds.
[[ nodiscard ]] void * reallocate( void * block, std::size_t size, std::size_t alignment ) noexcept;

//! The block can be null.
void deallocate( void * block, std::size_t alignment ) noexcept;

//! How many bytes of the block can be used: at least as many as were asked for.
[[ nodiscard, gnu::pure ]] std::size_t usable_size( void const * block, std::size_t alignment ) noexcept;

//! Gives free memory back to the system.
void trim() noexcept;

//------------------------------------------------------------------------------
} // namespace psi::vm::memory
//------------------------------------------------------------------------------
