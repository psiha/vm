// page_size.hpp is for code that needs only the constants: it includes no
// operating system header. This file is built without the precompiled header.
#include <psi/vm/page_size.hpp>

#if defined( _WINDOWS_ ) || defined( MEM_RESERVE ) || defined( PROT_READ )
#error "psi/vm/page_size.hpp includes an operating system header"
#endif

#include <gtest/gtest.h>

#include <bit>
//------------------------------------------------------------------------------
namespace psi::vm
{
//------------------------------------------------------------------------------

TEST( page_size, granularities )
{
    static_assert( std::has_single_bit( page_size           ) );
    static_assert( std::has_single_bit( reserve_granularity ) );
    static_assert( commit_granularity == page_size );
    static_assert( reserve_granularity % commit_granularity == 0 );
}

//------------------------------------------------------------------------------
} // namespace psi::vm
//------------------------------------------------------------------------------
