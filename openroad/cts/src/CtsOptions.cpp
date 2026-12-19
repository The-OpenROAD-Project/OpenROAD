// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2025-2025, The OpenROAD Authors

#include "CtsOptions.h"

#include <algorithm>
#include <string>

#include "odb/db.h"
#include "utl/Logger.h"

namespace cts {

static std::string toString(const CtsOptions::SinkClusteringMethod method)
{
  switch (method) {
    case CtsOptions::SinkClusteringMethod::CURVE:
      return "curve";
    case CtsOptions::SinkClusteringMethod::COVER:
      return "cover";
  }
  return "";
}

CtsOptions::MasterType CtsOptions::getType(odb::dbInst* inst) const
{
  if (inst->getName().substr(0, dummyload_prefix_.size())
      == dummyload_prefix_) {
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

std::string CtsOptions::getSinkClusteringMethodName() const
{
  return toString(sinkClusteringMethod_);
}

void CtsOptions::setSinkClusteringMethod(const std::string& name)
{
  for (const SinkClusteringMethod method :
       {SinkClusteringMethod::CURVE, SinkClusteringMethod::COVER}) {
    if (name == toString(method)) {
      setSinkClusteringMethod(method);
      return;
    }
  }
  logger_->error(utl::CTS,
                 234,
                 "Unknown sink clustering method {}. Use curve or cover.",
                 name);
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
