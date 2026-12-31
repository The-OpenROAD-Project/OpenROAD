// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026, The OpenROAD Authors

#pragma once

#include <bitset>
#include <cstddef>

#include "drc/RuleType.h"

namespace drc {

// Which checks run. By default all of them do.
class CheckFilter
{
 public:
  // Skips the checks of rules of type.
  void skip(const RuleType type) { skipped_types_.set(index(type)); }
  bool isSkipped(const RuleType type) const
  {
    return skipped_types_.test(index(type));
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
  static std::size_t index(const RuleType type)
  {
    return static_cast<std::size_t>(type);
  }

  // One bit per rule type, set when its checks are skipped.
  std::bitset<static_cast<std::size_t>(RuleType::kCount)> skipped_types_;
  bool skip_rect_min_step_ = false;
  bool skip_long_side_eol_ = false;
};

}  // namespace drc
