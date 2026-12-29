// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2019-2025, The OpenROAD Authors

#pragma once

#include "drcBaseTypes.h"

namespace drc {

class gcBlockObject
{
 public:
  virtual ~gcBlockObject() = default;

  virtual gcBlockObjectEnum typeId() const = 0;

  int getId() const { return id_; }
  void setId(int in) { id_ = in; }

 private:
  int id_{-1};
};

}  // namespace drc
