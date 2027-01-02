// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2022-2025, The OpenROAD Authors

// Generator Code Begin Header
#pragma once

#include <cstdint>

#include "dbCore.h"
#include "dbVector.h"
#include "odb/dbId.h"

namespace odb {
class dbIStream;
class dbOStream;
class _dbDatabase;
class _dbModule;
class _dbModITerm;
class _dbModBTerm;
class _dbITerm;
class _dbBTerm;
class _dbNet;

class _dbModNet : public _dbObject
{
 public:
  _dbModNet(_dbDatabase*);

  ~_dbModNet();

  bool operator==(const _dbModNet& rhs) const;
  bool operator!=(const _dbModNet& rhs) const { return !operator==(rhs); }
  bool operator<(const _dbModNet& rhs) const;
  void collectMemInfo(MemInfo& info) const;
  // User Code Begin Methods

  // Makes `net` the flat net of this hierarchical net.  A null `net` leaves
  // it with none.
  void setNet(_dbNet* net);

  // Makes `net` the flat net of this hierarchical net, and of each
  // hierarchical net with no flat net that is tied to it through module pins.
  // Called when a leaf pin is on both nets.
  void adoptNet(_dbNet* net);

  // Called when a leaf pin has left this hierarchical net.  A net that still
  // has a leaf pin takes the flat net of its first leaf pin, when that pin is
  // on a flat net other than the stored one: the pin that left may have been
  // the only one on the stored net.  A net with no leaf pin left is handled
  // by dropNetIfDetached().
  void leafPinLeft();

  // Called when the last leaf pin, a module pin, or a port has left this
  // hierarchical net, or a module pin that tied it to another net is gone.
  // A net with a leaf pin keeps its flat net, and so does a net that module
  // pins tie to one with a leaf pin on the same flat net.  A net with no pin
  // of any kind keeps a flat net that has no pin either, as when it was
  // created for that flat net.  Any other net is left with no flat net,
  // together with the nets that hold their flat net through it.
  void dropNetIfDetached();

  bool hasLeafPin() const { return iterms_ != 0 || bterms_ != 0; }

  // Called when a module pin ties two hierarchical nets together.  The one
  // with no flat net adopts the flat net of the other.
  static void join(_dbModNet* modnet, _dbModNet* other);

  // Joins the hierarchical net of a module pin and that of the port the pin
  // stands for, when the two have one.
  static void joinAcross(const _dbModITerm* mod_iterm,
                         const _dbModBTerm* mod_bterm);
  // User Code End Methods

  char* name_;
  dbId<_dbModule> parent_;
  dbId<_dbModNet> next_entry_;
  dbId<_dbModNet> prev_entry_;
  dbId<_dbModITerm> moditerms_;
  dbId<_dbModBTerm> modbterms_;
  dbId<_dbITerm> iterms_;
  dbId<_dbBTerm> bterms_;
  dbId<_dbNet> net_;
  dbId<_dbModNet> next_net_modnet_;
  dbId<_dbModNet> prev_net_modnet_;

  // User Code Begin Fields
  enum Field  // dbJournalField name
  {
    kName,
    kNet,
  };
  // User Code End Fields
};
dbIStream& operator>>(dbIStream& stream, _dbModNet& obj);
dbOStream& operator<<(dbOStream& stream, const _dbModNet& obj);

class dbModNet;

template <>
struct dbImplType<dbModNet>
{
  using type = _dbModNet;
};

template <>
struct dbPublicType<_dbModNet>
{
  using type = dbModNet;
};

}  // namespace odb
   // Generator Code End Header
