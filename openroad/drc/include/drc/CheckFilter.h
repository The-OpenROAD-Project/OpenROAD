// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026, The OpenROAD Authors

#pragma once

#include <set>

#include "drc/RuleType.h"

namespace drc {

// Which checks run. By default all of them do.
class CheckFilter
{
 public:
  // Skips the checks for rules of type.
  void skip(const RuleType type) { skipped_types_.insert(type); }
  bool isSkipped(const RuleType type) const
  {
    return skipped_types_.contains(type);
  }
  // Skips the LEF58 minimum step check with MINADJACENTLENGTH on polygons that
  // are plain rectangles.
  void skipRectMinStep() { skip_rect_min_step_ = true; }
  bool isRectMinStepSkipped() const { return skip_rect_min_step_; }
  // Skips the end-of-line checks of edges along the preferred direction above
  // the first metal layer.
  void skipLongSideEol() { skip_long_side_eol_ = true; }
  bool isLongSideEolSkipped() const { return skip_long_side_eol_; }

 private:
  std::set<RuleType> skipped_types_;
  bool skip_rect_min_step_ = false;
  bool skip_long_side_eol_ = false;
};

}  // namespace drc
