////////////////////////////////////////////////////////////////////////////////
///
/// \file mapped_view.hpp
/// ---------------------
///
/// Copyright (c) Domagoj Saric 2010 - 2026.
///
/// Use, modification and distribution is subject to the
/// Boost Software License, Version 1.0.
/// (See accompanying file LICENSE_1_0.txt or copy at
/// http://www.boost.org/LICENSE_1_0.txt)
///
/// For more information, see http://www.boost.org
///
////////////////////////////////////////////////////////////////////////////////
#pragma once

#include <psi/vm/allocation.hpp>
#include <psi/vm/detail/impl_selection.hpp>
#include <psi/vm/error/error.hpp>
#include <psi/vm/mapping/mapping.hpp>
#include <psi/vm/span.hpp>

#include <boost/assert.hpp>
#include <boost/config.hpp>

#include <cstddef>
#include <cstdint>
#include <span>
#include <utility>
//------------------------------------------------------------------------------
namespace psi::vm
{
//------------------------------------------------------------------------------

////////////////////////////////////////////////////////////////////////////////
///
/// \class basic_mapped_view
///
/// \brief RAII wrapper around an immutable span that 'points to' a mapped
/// memory region.
///
////////////////////////////////////////////////////////////////////////////////

template <bool read_only>
class [[ clang::trivial_abi ]] basic_mapped_view : public std::conditional_t<read_only, read_only_mapped_span, mapped_span>
{
public:
    using error_t    = error;
    using mapping_t  = mapping;
    using span       = std::conditional_t<read_only, read_only_mapped_span, mapped_span>;
    using value_type = typename span::value_type;

public:
    constexpr basic_mapped_view() noexcept = default;
    explicit basic_mapped_view
    (
        mapping_t     &       source_mapping,
        std::uint64_t   const offset       = 0,
        std::size_t     const desired_size = 0
    ) : basic_mapped_view{ map( source_mapping, offset, desired_size ) } {}
    basic_mapped_view( basic_mapped_view && other ) noexcept : span{ other } { take_extent( other ); static_cast<span &>( other ) = {}; }
    basic_mapped_view( basic_mapped_view const &  ) = delete;
   ~basic_mapped_view(                            ) noexcept { maybe_unmap(); }

    basic_mapped_view & operator=( basic_mapped_view && other ) noexcept
    {
        maybe_unmap();
        static_cast<span &>( *this ) = other;
        take_extent( other );
        static_cast<span &>( other ) = {};
        return *this;
    }

    //! Gives up the end of the view. What it showed there stays as it is in the
    //! mapped object. Windows cannot cut a view short: what remains mapped past
    //! the new end goes when the view is unmapped, and a private view that grows
    //! again before that can still show its own writes there.
    void shrink( std::size_t target_size ) noexcept;

    //! Adds the part of the mapping that follows, with its view_mapping_flags.
    //! The view has to begin where the mapping begins. It can move.
    fallible_result<void> expand( std::size_t target_size, mapping & ) noexcept;
#ifdef _WIN32
    //! Grows a private (copy-on-write) view with private memory of its own,
    //! committed into the address space reserved behind it, never mapping more
    //! of the object it views. What is still mapped after a shrink is used first.
    //! Returns false (the view unchanged) where the reserve is too small.
    [[ nodiscard ]] bool expand_privately( std::size_t target_size ) noexcept;

    //! Takes over a view mapped at the head of a placeholder reservation, the
    //! rest of which (trailing_placeholder_size bytes) it keeps for growth.
    static basic_mapped_view adopt( span view, std::size_t trailing_placeholder_size ) noexcept;
#endif

    explicit operator bool() const noexcept { return !this->empty(); }

    void unmap() noexcept
    {
        do_unmap();
        static_cast<span &>( *this ) = {};
    }

    //! Hands over what is mapped. Address space reserved behind it is freed.
    span release() noexcept
    {
#   ifdef _WIN32
        free_behind( extent_ );
        extent_ = 0;
#   endif
        span as_span{ *this };
        static_cast<span &>( *this ) = {};
        return as_span;
    }

    void swap( basic_mapped_view & other ) noexcept
    {
        std::swap( *this, other );
    }

public: // Factory methods.
    static err::fallible_result<basic_mapped_view, error_t>
    map
    (
        mapping       &       source_mapping,
        std::uint64_t   const offset       = 0,
        std::size_t     const desired_size = 0
    ) noexcept
    {
        return map( source_mapping, source_mapping.view_mapping_flags, offset, desired_size );
    }

    static err::fallible_result<basic_mapped_view, error_t>
    map
    (
        mapping        &       source_mapping,
        flags::viewing   const flags,
        std::uint64_t    const offset       = 0,
        std::size_t      const desired_size = 0
    ) noexcept;

    static auto map( mapping && source_mapping, auto const... args ) noexcept
    {
        return map( source_mapping, args... );
    }

private:
    /// \note Required to enable the emplacement constructors of err
    /// wrappers. To be solved in a cleaner way...
    ///                                       (28.05.2015.) (Domagoj Saric)
    friend class  err::result_or_error<basic_mapped_view, error_t>;
    friend struct std::is_constructible<basic_mapped_view, span &&>;
    friend struct std::is_constructible<basic_mapped_view, span const &>;
    basic_mapped_view( span const & mapped_range                            ) noexcept : span{ mapped_range   } { set_extent( this->size() ); }
    basic_mapped_view( value_type * const p_begin, value_type * const p_end ) noexcept : span{ p_begin, p_end } { set_extent( this->size() ); }

#ifdef _WIN32
    void set_extent ( std::size_t const   extent ) noexcept { extent_ = extent;                            }
    void take_extent( basic_mapped_view & other  ) noexcept { extent_ = std::exchange( other.extent_, 0 ); }

    // If the old_size bytes reached past the Windows view (or private memory)
    // that this view ends in now: frees all that belongs to it behind that.
    void free_behind( std::size_t old_size ) noexcept;

    // How far the address space belongs to this view, from data() on: all that it
    // has mapped, which is several Windows views when it grew in place, and what
    // is reserved behind that to grow into. The system knows what is mapped where,
    // but not which of the views that lie side by side are ours.
    // It reaches into the last one of these, not always to its end: each of them
    // is freed whole. So it can also be less than size(), after growth inside of
    // the last one. With a reserve it is exact: it ends where the reserve does.
    std::size_t extent_{ 0 };
#else
    static void set_extent ( std::size_t         ) noexcept {}
    static void take_extent( basic_mapped_view & ) noexcept {}
#endif

    // The emptiness test is materialised into a local before being handed to
    // __builtin_constant_p: applied straight to the call expression it never
    // fires, whereas a plain value gives llvm.is.constant a single thing to
    // resolve once inlining has exposed the moved-from store. Where the view is
    // provably empty the unmap folds away entirely; otherwise nothing is
    // emitted and the out-of-line do_unmap() runs as before.
    void maybe_unmap() noexcept
    {
#   if __has_builtin( __builtin_constant_p )
        auto const is_empty{ this->empty() };
        if ( __builtin_constant_p( is_empty ) && is_empty )
            return;
#   endif
        do_unmap();
    }

    void do_unmap() noexcept;
}; // class basic_mapped_view

using           mapped_view = basic_mapped_view<false>;
using read_only_mapped_view = basic_mapped_view<true >;

////////////////////////////////////////////////////////////////////////////////
///
/// \class reserving_basic_mapped_view
///
/// \brief Address-stable growable view: reserves a caller-specified virtual
/// address range up front and maps/commits the mapping's pages into it as the
/// view grows. The base address never changes for the lifetime of the view so
/// pointers into the mapped range remain valid across expansions.
///
/// Expansion beyond the reservation is a clean failure (no silent fallback to
/// a relocating remap) - the caller chooses the reservation size and owns the
/// consequences of exhausting it. On 64-bit targets address space is plentiful
/// so generous reservations are the intended usage.
///
/// Windows: MEM_RESERVE_PLACEHOLDER reservation + NtMapViewOfSectionEx
///          (MEM_REPLACE_PLACEHOLDER) section views mapped into it.
/// POSIX:   PROT_NONE MAP_NORESERVE anonymous reservation + MAP_FIXED file
///          mappings over its sub-ranges.
///
////////////////////////////////////////////////////////////////////////////////

template <bool read_only>
class [[ clang::trivial_abi ]] reserving_basic_mapped_view : public std::conditional_t<read_only, read_only_mapped_span, mapped_span>
{
public:
    using error_t    = error;
    using mapping_t  = mapping;
    using span       = std::conditional_t<read_only, read_only_mapped_span, mapped_span>;
    using value_type = typename span::value_type;

public:
    constexpr reserving_basic_mapped_view() noexcept = default;

    reserving_basic_mapped_view( reserving_basic_mapped_view && other ) noexcept
        : span{ other }
    {
        static_cast<span &>( other ) = {};
        reservation_size_   = std::exchange( other.reservation_size_  , 0 );
        kernel_mapped_size_ = std::exchange( other.kernel_mapped_size_, 0 );
    }

    reserving_basic_mapped_view( reserving_basic_mapped_view const & ) = delete;

   ~reserving_basic_mapped_view() noexcept { do_unmap(); }

    reserving_basic_mapped_view & operator=( reserving_basic_mapped_view && other ) noexcept
    {
        do_unmap();
        static_cast<span &>( *this ) = other;
        static_cast<span &>( other ) = {};
        reservation_size_   = std::exchange( other.reservation_size_  , 0 );
        kernel_mapped_size_ = std::exchange( other.kernel_mapped_size_, 0 );
        return *this;
    }

    //! Grow the view in place, within the reservation, mapping additional
    //! mapping pages at [current end, target_size). The base address is
    //! guaranteed unchanged on success. Fails (without side effects on the
    //! existing range) if target_size exceeds the reservation.
    fallible_result<void> expand( std::size_t target_size, mapping & ) noexcept;

    //! Shrink the (logical) view. Pages stay mapped (the high-water mapped
    //! extent is retained for cheap re-expansion); the base address is
    //! unchanged.
    void shrink( std::size_t const target_size ) noexcept
    {
        BOOST_ASSERT( target_size <= this->size() );
        static_cast<span &>( *this ) = { this->data(), target_size };
    }

    [[ nodiscard ]] std::size_t reservation_size() const noexcept { return reservation_size_; }

    explicit operator bool() const noexcept { return reservation_size_ != 0; }

    void unmap() noexcept
    {
        do_unmap();
        static_cast<span &>( *this ) = {};
        reservation_size_   = 0;
        kernel_mapped_size_ = 0;
    }

    void swap( reserving_basic_mapped_view & other ) noexcept { std::swap( *this, other ); }

public: // Factory methods.
    //! Reserve reservation_size bytes of address space and map the first
    //! desired_size bytes of the mapping into its beginning. desired_size may
    //! be zero - the whole range then remains a pure reservation until the
    //! first expand(). The view always covers the mapping from offset zero
    //! (expansion appends mapping pages at the current end).
    static err::fallible_result<reserving_basic_mapped_view, error_t>
    map
    (
        mapping       &       source_mapping,
        std::size_t     const reservation_size,
        std::size_t     const desired_size = 0
    ) noexcept;

private:
    friend class err::result_or_error<reserving_basic_mapped_view, error_t>;

    reserving_basic_mapped_view( span const & mapped_range, std::size_t const reservation_size, std::size_t const kernel_mapped_size ) noexcept
        : span{ mapped_range }, reservation_size_{ reservation_size }, kernel_mapped_size_{ kernel_mapped_size } {}

    [[ nodiscard ]] std::byte * base() const noexcept { return const_cast<std::byte *>( reinterpret_cast<std::byte const *>( this->data() ) ); }

    void do_unmap() noexcept;

private:
    std::size_t reservation_size_  { 0 }; //!< total reserved address range (aligned up to reserve_granularity)
    std::size_t kernel_mapped_size_{ 0 }; //!< high-water extent actually backed by mapping pages
}; // class reserving_basic_mapped_view

using           reserving_mapped_view = reserving_basic_mapped_view<false>;
using read_only_reserving_mapped_view = reserving_basic_mapped_view<true >;

template <bool read_only>
using extendable_basic_mapped_view = basic_mapped_view<read_only>;

using extendable_mapped_view = mapped_view;

//------------------------------------------------------------------------------
} // namespace vm::psi
//------------------------------------------------------------------------------
