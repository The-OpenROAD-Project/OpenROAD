// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2019-2025, The OpenROAD Authors

#pragma once

#include <map>

#include "db/drObj/drBlockObject.h"
#include "drc/ViolationType.h"
#include "frBaseTypes.h"

namespace drt {
class drNet;
class drMazeMarker : public drBlockObject
{
 public:
  // constructors
  drMazeMarker() = default;
  // setters
  void setType(const drc::ViolationType type) { type_ = type; }
  // The violated constraint's id in the tech (frConstraint::getId()).
  void setConstraintId(const int constraint_id)
  {
    constraint_id_ = constraint_id;
  }
  void addTrigNet(drNet* in)
  {
    auto it = trigNets_.find(in);
    if (it == trigNets_.end()) {
      trigNets_[in] = 1;
    } else {
      ++trigNets_[in];
    }
    cnt_++;
  }
  bool subTrigNet(drNet* in)
  {
    auto it = trigNets_.find(in);
    if (it != trigNets_.end()) {
      if (it->second == 1) {
        trigNets_.erase(it);
      } else {
        --it->second;
      }
      --cnt_;
    }
    return cnt_ != 0;
  }
  // getters
  drc::ViolationType getType() const { return type_; }
  int getConstraintId() const { return constraint_id_; }
  drNet* getTrigNet() const { return trigNets_.cbegin()->first; }
  const std::map<drNet*, int>& getTrigNets() const { return trigNets_; }
  int getCnt() const { return cnt_; }
  // others
  frBlockObjectEnum typeId() const override { return drcMazeMarker; }
  bool operator<(const drMazeMarker& b) const
  {
    return constraint_id_ < b.constraint_id_;
  }

 private:
  drc::ViolationType type_{drc::ViolationType::kNone};
  int constraint_id_{-1};
  std::map<drNet*, int> trigNets_;
  int cnt_{0};

  template <class Archive>
  void serialize(Archive& ar, const unsigned int version)
  {
    ar& boost::serialization::base_object<drBlockObject>(*this);
    ar & type_;
    ar & constraint_id_;
    ar & trigNets_;
    ar & cnt_;
  }

  friend class boost::serialization::access;
};
}  // namespace drt
