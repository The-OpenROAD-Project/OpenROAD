/* SPDX-License-Identifier: BSD-3-Clause
   Copyright (c) 2026, The OpenROAD Authors */

/* The Python extension exports its module init functions only; see
   PYTHON_EXTENSION_LINKOPTS in python_wrap_cc.bzl. */
{
  global: PyInit_*;
  local: *;
};
