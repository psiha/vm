////////////////////////////////////////////////////////////////////////////////
///
/// \file jagged_array.hpp
/// ----------------------
///
/// Jagged arrays: arrays of rows whose lengths differ, with the values of all
/// rows back to back in one vector. In place of a vector of vectors: no
/// allocation per row, and neighbouring rows are neighbours in memory.
///
///     jagged_array<int>::builder builder;
///     builder.push_back( 7 );
///     builder.push_back( 3 );
///     builder.end_row();                              // { 7, 3 }
///     builder.end_row();                              // an empty row
///     jagged_array<int> const rows{ std::move( builder ).build() };
///     rows[ 0 ];                                      // a span of 7 and 3
///
///   * jagged_array keeps the values of a row in the order they came in.
///   * sorted_jagged_array is a jagged_array each of whose rows ascends
///     strictly, which adds the searches for a value in a row.
///
/// Both are built once and do not change after that.
///
/// The position of a value is its index in the vector of all values. Rows and
/// values are counted in 32 bits.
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

#include <psi/vm/attributed_span.hpp>
#include <psi/vm/containers/heap_vector.hpp>
#include <psi/vm/containers/is_trivially_moveable.hpp>
#include <psi/vm/containers/lookup.hpp>

#include <psi/build/attributes.hpp>
#include <psi/build/disable_warnings.hpp>

#include <boost/config_ex.hpp>
#include <boost/assert.hpp>

#include <algorithm>
#include <concepts>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <limits>
#include <ranges>
#include <span>
#include <stdexcept>
#include <type_traits>
#include <utility>
//------------------------------------------------------------------------------
namespace psi::vm
{
//------------------------------------------------------------------------------

PSI_WARNING_DISABLE_PUSH()
PSI_WARNING_MSVC_DISABLE( 5030 ) // unrecognized attribute

/// The type that counts the values of one row, which decides how a jagged array
/// stores where its rows are:
///   * std::uint32_t: where each row starts, in 4 bytes per row. A row may be
///     as long as the array.
///   * std::uint16_t: the length of each row in 16 bits, and the start of every
///     fourth row: 3 bytes per row. The start of a row is computed rather than
///     loaded, so finding a row takes more instructions. A row has at most
///     65535 values, and building an array with a longer one throws
///     std::length_error.
template <typename T>
concept jagged_array_row_size = std::same_as<T, std::uint32_t> || std::same_as<T, std::uint16_t>;

namespace detail
{
    // Where the rows of a jagged array are. Both classes are made from the
    // offsets of the rows, that is where each one starts, then the end of the
    // last. An array without rows holds no memory.

    using row_offsets = heap_vector<std::uint32_t, std::uint32_t>;

    /// The offsets as they are.
    class row_starts
    {
    public:
        using size_type = std::uint32_t;

        row_starts() noexcept = default;
        explicit row_starts( row_offsets && offsets ) noexcept
        {
            if ( offsets.size() > 1 )
                starts_ = std::move( offsets );
        }

        [[ nodiscard ]] size_type size() const noexcept { return starts_.empty() ? 0 : starts_.size() - 1; }

        [[ nodiscard ]] size_type begin ( size_type const row ) const noexcept { BOOST_ASSERT( row < size() ); return starts_[ row     ]; }
        [[ nodiscard ]] size_type end   ( size_type const row ) const noexcept { BOOST_ASSERT( row < size() ); return starts_[ row + 1 ]; }
        [[ nodiscard ]] size_type length( size_type const row ) const noexcept { return end( row ) - begin( row ); }

        [[ nodiscard ]] std::size_t allocated_bytes() const noexcept { return std::size_t{ starts_.capacity() } * sizeof( size_type ); }

        [[ nodiscard ]] friend bool operator==( row_starts const &, row_starts const & ) noexcept = default;

    private:
        row_offsets starts_;
    }; // class row_starts

    /// Rows in groups of four: a word with their four 16 bit lengths, and the
    /// start of the first. A row starts at the start of its group plus the
    /// lengths before its own, which are masked out of the word and summed.
    class packed_row_lengths
    {
    public:
        using size_type = std::uint32_t;

        packed_row_lengths() noexcept = default;
        [[ gnu::noinline ]] explicit packed_row_lengths( row_offsets const & offsets )
        {
            if ( offsets.size() <= 1 )
                return;
            auto const rows{ offsets.size() - 1 };
            // checked before anything is allocated
            size_type longest{ 0 };
            for ( size_type row{ 0 }; row < rows; ++row )
                longest = std::max( longest, offsets[ row + 1 ] - offsets[ row ] );
            if ( longest > std::numeric_limits<std::uint16_t>::max() ) [[ unlikely ]]
                throw_row_too_long();

            auto const groups{ rows / group_size + ( rows % group_size != 0 ) };
            starts_ .grow_to( groups, no_init    );
            lengths_.grow_to( groups, value_init );
            for ( size_type row{ 0 }; row < rows; ++row )
            {
                if ( row % group_size == 0 )
                    starts_[ row / group_size ] = offsets[ row ];
                lengths_[ row / group_size ] |= std::uint64_t{ offsets[ row + 1 ] - offsets[ row ] } << ( row % group_size * length_bits );
            }
            size_ = rows;
        }

        // (a moved from array has no rows; jagged_array assigns a copy by moving it)
        packed_row_lengths( packed_row_lengths const &  ) = default;
        packed_row_lengths( packed_row_lengths && other ) noexcept
            : starts_{ std::move( other.starts_ ) }, lengths_{ std::move( other.lengths_ ) }, size_{ std::exchange( other.size_, size_type{ 0 } ) } {}
        packed_row_lengths & operator=( packed_row_lengths && other ) noexcept
        {
            auto const rows{ std::exchange( other.size_, size_type{ 0 } ) }; // before the assignment: moving an array to itself keeps it
            starts_  = std::move( other.starts_  );
            lengths_ = std::move( other.lengths_ );
            size_    = rows;
            return *this;
        }

        [[ nodiscard ]] size_type size() const noexcept { return size_; }

        [[ nodiscard ]] size_type begin( size_type const row ) const noexcept
        {
            BOOST_ASSERT( row < size() );
            auto const before{ lengths_[ row / group_size ] & ( ( std::uint64_t{ 1 } << ( row % group_size * length_bits ) ) - 1 ) };
            // the even and the odd lengths, added apart in 32 bit halves
            std::uint64_t constexpr even{ 0x0000'FFFF'0000'FFFF };
            auto const halves{ ( before & even ) + ( ( before >> length_bits ) & even ) };
            return starts_[ row / group_size ] + static_cast<size_type>( halves ) + static_cast<size_type>( halves >> 32 );
        }
        [[ nodiscard ]] size_type end   ( size_type const row ) const noexcept { return begin( row ) + length( row ); }
        [[ nodiscard ]] size_type length( size_type const row ) const noexcept
        {
            BOOST_ASSERT( row < size() );
            return static_cast<std::uint16_t>( lengths_[ row / group_size ] >> ( row % group_size * length_bits ) );
        }

        [[ nodiscard ]] std::size_t allocated_bytes() const noexcept
        {
            return std::size_t{ starts_.capacity() } * sizeof( size_type ) + std::size_t{ lengths_.capacity() } * sizeof( std::uint64_t );
        }

        [[ nodiscard ]] friend bool operator==( packed_row_lengths const &, packed_row_lengths const & ) noexcept = default;

    private:
        static constexpr size_type length_bits{ 16 };
        static constexpr size_type group_size { 64 / length_bits };

        [[ noreturn ]] PSI_COLD static void throw_row_too_long() { throw std::length_error{ "psi::vm::jagged_array: a row of more than 65535 values" }; }

        row_offsets                               starts_ ; // per group
        heap_vector<std::uint64_t, std::uint32_t> lengths_; // per group, zero past the last row
        size_type                                 size_{ 0 };
    }; // class packed_row_lengths
} // namespace detail

////////////////////////////////////////////////////////////////////////////////
/// \class jagged_array
///
/// \tparam RowSize see jagged_array_row_size
////////////////////////////////////////////////////////////////////////////////

template <typename T, jagged_array_row_size RowSize = std::uint32_t>
class [[ nodiscard ]] jagged_array
{
public:
    using value_type    = T;
    using size_type     = std::uint32_t;
    using row_type      = std::span<T const>;
    using value_vector  = heap_vector<T, size_type>;
    using offset_vector = detail::row_offsets;

    static constexpr size_type max_row_size{ std::numeric_limits<RowSize>::max() };

    /// Appends the rows one after the other: the values of a row, then
    /// end_row().
    class builder
    {
    public:
        builder() { offsets_.push_back( 0 ); }

        /// Makes room for that many rows and values in all.
        void reserve( size_type const rows, size_type const values )
        {
            offsets_.reserve( rows + 1 );
            values_ .reserve( values   );
        }

        // Append to the current row.
        void push_back   ( T const & value       ) { values_.push_back             ( value  ); }
        void append_range( row_type const values ) { values_.append_range_amortized( values ); }

        /// Ends the current row, an empty one if nothing was appended to it.
        void end_row() { offsets_.push_back( values_.size() ); }

        [[ nodiscard ]] jagged_array build() && noexcept( nothrow_from_vectors ) { return { std::move( values_ ), std::move( offsets_ ) }; }

    private:
        value_vector  values_ ;
        offset_vector offsets_; // where each row starts, the current one included
    }; // class builder

    jagged_array() noexcept = default;
    /// Takes over rows that already are back to back in `values`. `offsets` has
    /// where each row starts, then the end of the last one (values.size()); no
    /// offsets at all are no rows.
    jagged_array( value_vector && values, offset_vector && offsets ) noexcept( nothrow_from_vectors )
        : rows_{ ( verify( values, offsets ), std::move( offsets ) ) }, values_{ std::move( values ) } {}

    jagged_array( jagged_array const &  ) = default;
    jagged_array( jagged_array       && ) = default;
    // (through a copy, so that the rows and their values change together or, if the copy throws, not at all)
    jagged_array & operator=( jagged_array const & other ) { return *this = jagged_array{ other }; }
    jagged_array & operator=( jagged_array       &&      ) = default;

    /// The number of rows.
    [[ nodiscard ]] size_type size () const noexcept { return rows_.size(); }
    [[ nodiscard ]] bool      empty() const noexcept { return size() == 0; }

    [[ nodiscard ]] row_type operator[]( size_type const row ) const noexcept PSI_LIFETIMEBOUND { return { values_.data() + row_begin( row ), row_size( row ) }; }

    // The positions of the first value of a row and of the one after its last,
    // and the number of its values.
    [[ nodiscard ]] size_type row_begin( size_type const row ) const noexcept { return rows_.begin ( row ); }
    [[ nodiscard ]] size_type row_end  ( size_type const row ) const noexcept { return rows_.end   ( row ); }
    [[ nodiscard ]] size_type row_size ( size_type const row ) const noexcept { return rows_.length( row ); }

    /// The row that holds the value at `position`. A binary search.
    [[ nodiscard ]] size_type row_of( size_type const position ) const noexcept
    {
        BOOST_ASSERT_MSG( position < values_.size(), "Position out of bounds" );
        return *std::ranges::partition_point( std::views::iota( size_type{ 0 }, size() ), [ this, position ]( size_type const row ) noexcept { return row_end( row ) <= position; } );
    }

    /// The values of all rows, back to back.
    [[ nodiscard ]] row_type values() const noexcept PSI_LIFETIMEBOUND { return { values_.data(), values_.size() }; }

    /// The memory of the array, including any held in reserve.
    [[ nodiscard ]] std::size_t allocated_bytes() const noexcept { return rows_.allocated_bytes() + std::size_t{ values_.capacity() } * sizeof( T ); }

    [[ nodiscard ]] friend bool operator==( jagged_array const &, jagged_array const & ) noexcept requires( std::equality_comparable<T> ) = default;

private:
    using row_positions = std::conditional_t<std::same_as<RowSize, std::uint32_t>, detail::row_starts, detail::packed_row_lengths>;

    static constexpr bool nothrow_from_vectors{ std::is_nothrow_constructible_v<row_positions, offset_vector &&> };

    static void verify( [[ maybe_unused ]] value_vector const & values, [[ maybe_unused ]] offset_vector const & offsets ) noexcept
    {
        BOOST_ASSERT_MSG( offsets.empty() ? values.empty() : ( offsets.front() == 0 && offsets.back() == values.size() ), "The offsets begin at zero and end where the values do" );
        BOOST_ASSERT_MSG( std::ranges::is_sorted( offsets ), "The offsets ascend" );
    }

    row_positions rows_  ;
    value_vector  values_;
}; // class jagged_array

////////////////////////////////////////////////////////////////////////////////
/// \class sorted_jagged_array
///
/// A jagged_array each of whose rows is sorted and without duplicates, by
/// operator<. A row need not be greater than the one before it. Made from a
/// jagged_array, without copying it:
///
///     sorted_jagged_array const sorted{ std::move( builder ).build() };
////////////////////////////////////////////////////////////////////////////////

template <std::totally_ordered T, jagged_array_row_size RowSize = std::uint32_t>
class [[ nodiscard ]] sorted_jagged_array : public jagged_array<T, RowSize>
{
    using base = jagged_array<T, RowSize>;

public:
    using size_type = typename base::size_type;
    using row_type  = attributed_span<T const>; // states that it is sorted and unique

    /// The position that find() returns for a value that is not in the row.
    static constexpr size_type npos{ std::numeric_limits<size_type>::max() };

    sorted_jagged_array() noexcept = default;
    explicit sorted_jagged_array( base && rows ) noexcept : base{ std::move( rows ) }
    {
        BOOST_ASSERT_MSG( rows_ascend(), "Every row is sorted and unique" );
    }

    [[ nodiscard ]] row_type operator[]( size_type const row ) const noexcept PSI_LIFETIMEBOUND { return { base::operator[]( row ), span_facts{ .sorted = true, .unique = true } }; }

    /// The position of the first value of the row that is not less than
    /// `value`, row_end( row ) if there is none.
    [[ nodiscard ]] size_type lower_bound( size_type const row, T const & value ) const noexcept
    {
        auto const values{ this->values().data() };
        return static_cast<size_type>( binary_lower_bound( values + this->row_begin( row ), values + this->row_end( row ), value, std::less<>{} ) - values );
    }

    /// The position of `value`, npos if the row does not hold it.
    [[ nodiscard ]] size_type find( size_type const row, T const & value ) const noexcept
    {
        auto const position{ lower_bound( row, value ) };
        return ( position != this->row_end( row ) ) && ( this->values()[ position ] == value ) ? position : npos;
    }
    [[ nodiscard ]] bool contains( size_type const row, T const & value ) const noexcept { return find( row, value ) != npos; }

private:
    [[ nodiscard ]] bool rows_ascend() const noexcept
    {
        return std::ranges::all_of( std::views::iota( size_type{ 0 }, this->size() ), [ this ]( size_type const row ) noexcept
        {
            auto const values{ base::operator[]( row ) };
            return std::ranges::adjacent_find( values, std::ranges::greater_equal{} ) == values.end();
        } );
    }
}; // class sorted_jagged_array

template <typename T, typename RowSize> bool constexpr is_trivially_moveable<       jagged_array<T, RowSize>>{ is_trivially_moveable<typename jagged_array<T, RowSize>::value_vector> };
template <typename T, typename RowSize> bool constexpr is_trivially_moveable<sorted_jagged_array<T, RowSize>>{ is_trivially_moveable<jagged_array<T, RowSize>> };

PSI_WARNING_DISABLE_POP()

//------------------------------------------------------------------------------
} // namespace psi::vm
//------------------------------------------------------------------------------
