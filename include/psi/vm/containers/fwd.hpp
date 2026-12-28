////////////////////////////////////////////////////////////////////////////////
///
/// \file fwd.hpp
/// -------------
///
/// Forward declaration of box, for headers that only name it (as a pointer, a
/// reference, or a parameter or result of a function that is only declared). A
/// data member, a base or a call needs box.hpp. The value type has to be
/// complete only where a member function that touches the value is used.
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

//------------------------------------------------------------------------------
namespace psi::vm
{
//------------------------------------------------------------------------------

/// What a box does beyond holding its value on the heap.
struct box_options
{
    /// A copy allocates a copy of the value; otherwise the box is move-only.
    bool copyable{ true };
    /// Default construction allocates nothing and leaves the box empty;
    /// otherwise it holds a value-initialized T.
    bool empty_by_default{ true };
    /// A move hands over the pointer and leaves the source empty, so it never
    /// allocates or throws; otherwise it moves the value into a new allocation
    /// and the source keeps its moved-from value. Follows empty_by_default
    /// unless set, so a box that holds a value by default is never empty. With
    /// shallow moves such a box is empty only after a move, like C++26
    /// std::indirect.
    bool shallow_moves{ empty_by_default };
}; // struct box_options

template <typename T, box_options options = {}>
class box;


//------------------------------------------------------------------------------
} // namespace psi::vm
//------------------------------------------------------------------------------
