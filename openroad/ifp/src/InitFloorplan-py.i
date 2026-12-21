// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2022-2025, The OpenROAD Authors

%{
#include "ifp/InitFloorplan.hh"
#include "odb/PtrSetMap.h"
%}

%include "odb/PtrSetMap.h"

%include "../../Exception-py.i"

%include <std_string.i>
%include <std_set.i>
%include <std_vector.i>
%import "dbtypes.i"

%typemap(typecheck,precedence=SWIG_TYPECHECK_STRING) ifp::RowParity {
  Py_ssize_t size;
  const char *str = PyUnicode_AsUTF8AndSize($input, &size);
  if (str == nullptr) {
    PyErr_Clear();
    SWIG_exception_fail(SWIG_TypeError, "failed to represent input string as utf-8");
  }
  $1 = strcasecmp(str, "NONE") != 0 || strcasecmp(str, "EVEN") != 0 || strcasecmp(str, "ODD") != 0;
}

%typemap(in) ifp::RowParity
{
  Py_ssize_t size;
  const char *str = PyUnicode_AsUTF8AndSize($input, &size);
  if (str == nullptr) {
    PyErr_Clear();
    SWIG_exception_fail(SWIG_TypeError, "failed to represent input value as utf-8 string");
  }

  if (strcasecmp(str, "NONE") == 0) {
    $1 = ifp::RowParity::kNone;
  } else if (strcasecmp(str, "EVEN") == 0) {
    $1 = ifp::RowParity::kEven;
  } else if (strcasecmp(str, "ODD") == 0) {
    $1 = ifp::RowParity::kOdd;
  } else {
    $1 = ifp::RowParity::kNone;
  }
}

// These are needed to coax swig into sending or returning Python
// lists, arrays, or sets (as appropriate) of opaque pointers. Note
// that you must %include (not %import) <std_vector.i> and <std_array.i>
// before these definitions
namespace std {
  %template(site_list)    std::vector<odb::dbSite*>;
  %template(site_set)     std::set<odb::dbSite*, odb::ODBPtrLess>;
}

%apply const std::set<odb::dbSite*, odb::ODBPtrLess>& { const odb::PtrSet<odb::dbSite>& };

%include "ifp/InitFloorplan.hh"
