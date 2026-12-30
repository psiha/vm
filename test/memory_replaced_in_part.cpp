////////////////////////////////////////////////////////////////////////////////
///
/// \file memory_replaced_in_part.cpp
/// ---------------------------------
///
/// Must not link: it defines two of the functions of allocators/memory.hpp, and
/// the vector uses others too.
///
////////////////////////////////////////////////////////////////////////////////
//------------------------------------------------------------------------------
#include <psi/vm/allocators/memory.hpp>
#include <psi/vm/containers/heap_vector.hpp>

#include <cstdlib>
//------------------------------------------------------------------------------
void * psi::vm::memory::allocate  ( std::size_t const size , std::size_t ) noexcept { return std::malloc( size ); }
void   psi::vm::memory::deallocate( void *      const block, std::size_t ) noexcept { std::free( block ); }

int main( int const argc, char ** )
{
    psi::vm::heap_vector<int> vec;
    for ( int i{ 0 }; i < argc * 100; ++i )
        vec.push_back( i );
    return vec.back() != argc * 100 - 1;
}
