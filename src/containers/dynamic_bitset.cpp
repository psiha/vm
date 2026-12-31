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
#include <psi/vm/containers/dynamic_bitset.hpp>

#include <psi/vm/containers/storage/heap.hpp> // heap_block_ops

#include <algorithm>
#include <bit>
#include <cstddef>
#include <limits>
//------------------------------------------------------------------------------
namespace psi::vm
{
//------------------------------------------------------------------------------

namespace
{
    // the same as heap_vector<..., std::size_t> uses, so a program holds one copy
    using shell_t   = detail::heap_shell_t<void, std::size_t>;
    using block_ops = detail::heap_block_ops<shell_t, detail::small_block_alignment, true>;
    static_assert( alignof( dynamic_bitset::word_t ) <= detail::small_block_alignment );
} // anonymous namespace

dynamic_bitset::dynamic_bitset( size_type const bits, bool const value ) PSI_NOEXCEPT_EXCEPT_BADALLOC
{
    auto const words{ words_for( bits ) };
    storage_reserve( words );
    std::fill_n( p_words_, words, value ? ~word_t{ 0 } : word_t{ 0 } );
    size_ = bits;
    clear_unused_bits();
}

dynamic_bitset::dynamic_bitset( dynamic_bitset const & other ) PSI_NOEXCEPT_EXCEPT_BADALLOC
{
    auto const words{ other.words() };
    storage_reserve( static_cast<size_type>( words.size() ) );
    std::ranges::copy( words, p_words_ );
    size_ = other.size_;
}

void dynamic_bitset::resize( size_type const bits ) PSI_NOEXCEPT_EXCEPT_BADALLOC
{
    auto const old_words{ words_for( size_ ) };
    auto const new_words{ words_for( bits  ) };
    if ( new_words > old_words )
    {
        if ( new_words > capacity_ )
            storage_reserve( geometric_growth{}( new_words, capacity_, words_for( std::numeric_limits<size_type>::max() ) ) );
        std::fill( p_words_ + old_words, p_words_ + new_words, word_t{ 0 } );
    }
    size_ = bits;
    clear_unused_bits();
}

void dynamic_bitset::reset() noexcept { std::fill_n( p_words_, words_for( size_ ), word_t{ 0 } ); }

void dynamic_bitset::from_block_range( std::span<word_t const> const words, size_type const first_word ) noexcept
{
    BOOST_ASSERT_MSG( first_word <= words_for( size_ ) && words.size() <= words_for( size_ ) - first_word, "Words past the end of the set" );
    std::ranges::copy( words, p_words_ + first_word );
    clear_unused_bits();
}

dynamic_bitset::size_type dynamic_bitset::count() const noexcept
{
    size_type set{ 0 };
    for ( auto const word : words() )
        set += static_cast<size_type>( std::popcount( word ) );
    return set;
}

bool dynamic_bitset::any() const noexcept { return std::ranges::any_of( words(), []( word_t const word ) noexcept { return word != 0; } ); }

dynamic_bitset::size_type dynamic_bitset::find_first( size_type const from ) const noexcept
{
    set_bit_iterator const first{ words(), from };
    return ( first == std::default_sentinel ) ? size_ : *first;
}

bool dynamic_bitset::operator==( dynamic_bitset const & other ) const noexcept { return ( size_ == other.size_ ) && std::ranges::equal( words(), other.words() ); }

void dynamic_bitset::clear_unused_bits() noexcept
{
    if ( auto const used{ size_ % word_bits } )
        p_words_[ size_ / word_bits ] &= ( word_t{ 1 } << used ) - 1;
}

void dynamic_bitset::storage_reserve( size_type const words ) PSI_NOEXCEPT_EXCEPT_BADALLOC
{
    if ( words <= capacity_ )
        return;
    shell_t shell;
    auto const block{ block_ops::grow( shell, reinterpret_cast<std::byte *>( p_words_ ), allocated_bytes(), std::size_t{ words } * sizeof( word_t ) ) };
    p_words_  = reinterpret_cast<word_t *>( block.address );
    capacity_ = static_cast<size_type>( block.usable / sizeof( word_t ) );
}

void dynamic_bitset::storage_free() noexcept
{
    shell_t shell;
    block_ops::release( shell, reinterpret_cast<std::byte *>( p_words_ ), allocated_bytes() );
}

//------------------------------------------------------------------------------
} // namespace psi::vm
//------------------------------------------------------------------------------
