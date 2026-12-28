////////////////////////////////////////////////////////////////////////////////
///
/// \file thin_vector.hpp
/// ---------------------
///
/// thin_vector<T, sz_t, Header> = vector<thin_storage<T, sz_t, Header>>, a
/// vector that is one pointer wide. The alias itself is in fwd.hpp.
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

#include <psi/vm/containers/fwd.hpp>
#include <psi/vm/containers/storage/thin.hpp>
#include <psi/vm/containers/vector.hpp>
//------------------------------------------------------------------------------
