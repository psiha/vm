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
#include <psi/vm/containers/ranked_bitset.hpp>

#include <bit>
#include <cstddef>
#include <utility>
//------------------------------------------------------------------------------
namespace psi::vm
{
//------------------------------------------------------------------------------

ranked_bitset::ranked_bitset( bitset && bits ) PSI_NOEXCEPT_EXCEPT_BADALLOC
{
    static_assert( sizeof( word_t ) % sizeof( size_type ) == 0 );
    auto constexpr counts_per_word{ size_type{ sizeof( word_t ) / sizeof( size_type ) } };

    auto const words{ bitset::words_for( bits.size() ) };
    bits.storage_reserve( words + ( words + counts_per_word - 1 ) / counts_per_word );
    auto * const before{ reinterpret_cast<size_type *>( bits.p_words_ + words ) };
    size_type    set   { 0 };
    for ( size_type i{ 0 }; i < words; ++i )
    {
        before[ i ] = set;
        set        += static_cast<size_type>( std::popcount( bits.p_words_[ i ] ) );
    }
    bits_ = std::move( bits );
}

//------------------------------------------------------------------------------
} // namespace psi::vm
//------------------------------------------------------------------------------
