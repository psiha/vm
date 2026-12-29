////////////////////////////////////////////////////////////////////////////////
///
/// \file view_report.hpp
/// ---------------------
///
/// The calls of view_observer (ops.hpp). Without assertions there are none.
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
#pragma once

#include <psi/vm/align.hpp>
#include <psi/vm/mapped_view/ops.hpp>
#include <psi/vm/page_size.hpp>
#include <psi/vm/span.hpp>

#include <cstddef>
//------------------------------------------------------------------------------
namespace psi::vm::detail
{
//------------------------------------------------------------------------------

#ifndef NDEBUG
inline void report_view( view_event const event, std::byte const * const begin, std::size_t const size ) noexcept
{
    if ( view_observer ) [[ unlikely ]]
        view_observer( event, read_only_mapped_span{ begin, size } );
}

inline void report_unmapped( mapped_span const range ) noexcept { report_view( view_event::unmapped, range.data(), range.size() ); }

//! Reports `growing` when it is made and `grew` when it goes out of scope.
template <typename View>
class [[ nodiscard ]] growth_report
{
public:
    //! For a view that moves, whatever its new size.
    explicit growth_report( View const & view, bool const active = true ) noexcept : view_{ view }, active_{ active } { report( view_event::growing ); }
    //! For growth to target_size: nothing to report inside the last page. (The
    //! rest of a Windows allocation granule is mapped, but not in the view:
    //! those pages are new to the observer.)
    growth_report( View const & view, std::size_t const target_size ) noexcept : growth_report{ view, align_up( view.size(), commit_granularity ) < target_size } {}
    growth_report( growth_report const & ) = delete;
   ~growth_report() noexcept { report( view_event::grew ); }

private:
    void report( view_event const event ) const noexcept
    {
        if ( active_ )
            report_view( event, view_.data(), view_.size() );
    }

    View const & view_;
    bool   const active_;
};
#else
inline void report_unmapped( mapped_span ) noexcept {}

template <typename View>
struct growth_report
{
    explicit growth_report( View const &, bool = true ) noexcept {}
             growth_report( View const &, std::size_t ) noexcept {}
};
#endif

//------------------------------------------------------------------------------
} // namespace psi::vm::detail
//------------------------------------------------------------------------------
