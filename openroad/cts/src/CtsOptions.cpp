// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2025-2025, The OpenROAD Authors

#include "CtsOptions.h"

#include <algorithm>
#include <string>
#include <string_view>

#include "odb/db.h"

namespace cts {

CtsOptions::MasterType CtsOptions::getType(odb::dbInst* inst) const
{
  // The name of an instance inside a module instance starts with the path
  // of that module instance, so look at the last part of the name.
  const std::string name = inst->getName();
  const std::string_view local_name
      = inst->getBlock()->getBaseName(name.c_str());
  if (local_name.starts_with(dummyload_prefix_)) {
    return MasterType::DUMMY;
  }

  return MasterType::TREE;
}

void CtsOptions::inDbInstCreate(odb::dbInst* inst)
{
  recordBuffer(inst->getMaster(), getType(inst));
}

void CtsOptions::limitSinkClusteringSizes(unsigned limit)
{
  unsigned new_size = limit;
  if (sinkClustersSizeSet_) {
    new_size = std::min(new_size, sinkClustersSize_);
  }
  setSinkClusteringSize(new_size);
}

void CtsOptions::recordBuffer(odb::dbMaster* master, MasterType type)
{
  switch (type) {
    case MasterType::DUMMY:
      dummy_count_[master]++;
      break;
    case MasterType::TREE:
      buffer_count_[master]++;
      break;
  }
}

}  // namespace cts
