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
// A program that links only psi::vm_sorting.
//------------------------------------------------------------------------------
#include <psi/vm/inplace_merge.hpp>
#include <psi/vm/sort.hpp>
#include <psi/vm/sort_keys.hpp>

#include <algorithm>
#include <cstdint>
#include <functional>
#include <span>
#include <vector>
//------------------------------------------------------------------------------

int main()
{
    std::uint32_t constexpr n{ 100'000 };
    std::vector<std::uint32_t> keys ( n );
    std::vector<std::uint32_t> items( n );
    std::uint32_t random{ 1 };
    for ( std::uint32_t i{ 0 }; i < n; ++i )
    {
        random     = random * 1'664'525U + 1'013'904'223U;
        keys [ i ] = random >> 8;
        items[ i ] = i;
    }

    std::vector<std::uint32_t> by_key( n );
    psi::vm::argsort_keys( keys, std::span{ by_key } );
    auto const in_order{ [ & ]( std::uint32_t const left, std::uint32_t const right ) noexcept { return keys[ left ] < keys[ right ] || ( keys[ left ] == keys[ right ] && left < right ); } };
    if ( !std::ranges::is_sorted( by_key, in_order ) )
        return 1;

    // the small limits partition, and gather with the scratch memory inline and
    // on the heap
    for ( auto const bucket_limit : { 2U, 64U, 1'000U, psi::vm::sort_by_key_bucket_limit } )
    {
        auto sorted{ items };
        psi::vm::sort_by_key( sorted.begin(), sorted.end(), [ & ]( std::uint32_t const item ) noexcept { return keys[ item ]; }, 32, 32, bucket_limit );
        if ( sorted != by_key )
            return 2;
    }

    auto       merged{ keys };
    auto const middle{ merged.begin() + 90'000 };
    psi::vm::sort         ( merged.begin(), middle              , std::less<>{} );
    psi::vm::sort         (                 middle, merged.end(), std::less<>{} );
    psi::vm::inplace_merge( merged.begin(), middle, merged.end(), std::less<>{} );
    return std::ranges::is_sorted( merged ) ? 0 : 3;
}
