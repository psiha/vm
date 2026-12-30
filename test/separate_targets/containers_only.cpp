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
// A program that links only psi::vm_containers.
//------------------------------------------------------------------------------
#include <psi/vm/containers/dynamic_bitset.hpp>
#include <psi/vm/containers/fc_vector.hpp>
#include <psi/vm/containers/flat_map.hpp>
#include <psi/vm/containers/heap_vector.hpp>
#include <psi/vm/populate.hpp>

#include <stdexcept>
//------------------------------------------------------------------------------

namespace
{
    template <typename Function>
    bool throws_out_of_range( Function && function )
    {
        try { function(); }
        catch ( std::out_of_range const & ) { return true; }
        return false;
    }
} // anonymous namespace

int main()
{
    psi::vm::heap_vector<int> vector;
    vector.reserve( 100'000 );
    if ( vector.populate_spare_capacity() != psi::vm::can_populate() )
        return 1;
    if ( !throws_out_of_range( [ & ]{ (void)vector.at( 0 ); } ) )
        return 2;

    psi::vm::fc_vector<int, 2, psi::vm::throw_on_overflow{}> full;
    full.push_back( 1 );
    full.push_back( 2 );
    if ( !throws_out_of_range( [ & ]{ full.push_back( 3 ); } ) )
        return 3;

    psi::vm::dynamic_bitset bits( 100, true );
    bits.resize( 1000 );
    if ( bits.count() != 100 )
        return 4;

    psi::vm::flat_map<int, int> map;
    map.insert( { 1, 2 } );
    map.insert( { 0, 3 } );
    return ( map.begin()->first == 0 && map.at( 1 ) == 2 ) ? 0 : 5;
}
