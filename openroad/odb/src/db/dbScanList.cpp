// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2022-2025, The OpenROAD Authors

// Generator Code Begin Cpp
#include "dbScanList.h"

#include "dbCore.h"
#include "dbDatabase.h"
#include "dbDft.h"
#include "dbScanChain.h"
#include "dbScanListScanInstItr.h"  // IWYU pragma: keep
#include "dbScanPartition.h"
#include "dbTable.h"
#include "odb/db.h"
// User Code Begin Includes
#include "dbBlock.h"
#include "odb/dbSet.h"
// User Code End Includes
namespace odb {
template class dbTable<_dbScanList>;

bool _dbScanList::operator==(const _dbScanList& rhs) const
{
  // NOLINTBEGIN(readability-simplify-boolean-expr)
  if (unused_ != rhs.unused_) {
    return false;
  }
  if (first_scan_inst_ != rhs.first_scan_inst_) {
    return false;
  }

  return true;
  // NOLINTEND(readability-simplify-boolean-expr)
}

bool _dbScanList::operator<(const _dbScanList& rhs) const
{
  return true;
}

_dbScanList::_dbScanList(_dbDatabase* db)
{
  unused_ = 0;
}

dbIStream& operator>>(dbIStream& stream, _dbScanList& obj)
{
  if (obj.getDatabase()->isSchema(kSchemaBlockOwnsScanInsts)) {
    stream >> obj.unused_;
  }
  if (obj.getDatabase()->isSchema(kSchemaBlockOwnsScanInsts)) {
    stream >> obj.first_scan_inst_;
  }
  return stream;
}

dbOStream& operator<<(dbOStream& stream, const _dbScanList& obj)
{
  stream << obj.unused_;
  stream << obj.first_scan_inst_;
  return stream;
}

void _dbScanList::collectMemInfo(MemInfo& info) const
{
  info.cnt++;
  info.size += sizeof(*this);
}

////////////////////////////////////////////////////////////////////
//
// dbScanList - Methods
//
////////////////////////////////////////////////////////////////////

// User Code Begin dbScanListPublicMethods
dbSet<dbScanInst> dbScanList::getScanInsts() const
{
  const _dbScanList* scan_list = impl(this);
  _dbScanPartition* scan_partition
      = static_cast<_dbScanPartition*>(scan_list->getOwner());
  _dbScanChain* scan_chain
      = static_cast<_dbScanChain*>(scan_partition->getOwner());
  _dbDft* dft = static_cast<_dbDft*>(scan_chain->getOwner());
  _dbBlock* block = static_cast<_dbBlock*>(dft->getOwner());
  return dbSet<dbScanInst>(scan_list, block->scan_list_scan_inst_itr_);
}

dbScanInst* dbScanList::add(dbInst* inst)
{
  dbScanInst* scan_inst = dbScanInst::create(this, inst);
  scan_inst->insertAtFront(this);
  return scan_inst;
}

void dbScanList::clear()
{
  _dbScanList* list = impl(this);
  list->first_scan_inst_ = 0;
}

dbScanList* dbScanList::create(dbScanPartition* scan_partition)
{
  _dbScanPartition* obj = impl(scan_partition);
  return pub(obj->scan_lists_->create());
}
// User Code End dbScanListPublicMethods
}  // namespace odb
// Generator Code End Cpp
