// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2019-2025, The OpenROAD Authors

#include "dbBox.h"

#include <bit>
#include <cassert>
#include <cstdint>
#include <cstring>
#include <memory>
#include <stdexcept>
#include <tuple>
#include <type_traits>
#include <vector>

#include "dbBPin.h"
#include "dbBTerm.h"
#include "dbBlock.h"
#include "dbBlockage.h"
#include "dbChip.h"
#include "dbCore.h"
#include "dbDatabase.h"
#include "dbInst.h"
#include "dbLib.h"
#include "dbMPin.h"
#include "dbMaster.h"
#include "dbNet.h"
#include "dbObstruction.h"
#include "dbPolygon.h"
#include "dbRegion.h"
#include "dbSWire.h"  // IWYU pragma: keep
#include "dbTable.h"
#include "dbTech.h"
#include "dbTechLayer.h"
#include "dbTechVia.h"
#include "dbVia.h"
#include "odb/db.h"
#include "odb/dbBlockCallBackObj.h"
#include "odb/dbObject.h"
#include "odb/dbSet.h"
#include "odb/dbShape.h"
#include "odb/dbTypes.h"
#include "odb/geom.h"
#include "odb/isotropy.h"
#include "utl/Logger.h"

namespace odb {

namespace {

static_assert(std::is_trivially_copyable_v<Oct>);
static_assert(std::is_trivially_copyable_v<Rect>);
static_assert(sizeof(Oct) == 20);
static_assert(sizeof(Rect) == 16);

_dbBoxFlags read_legacy_flags(dbIStream& stream, bool is_box_layer_bits)
{
  _dbBoxFlags flags;
  uint32_t bit_field;
  stream >> bit_field;
  if (is_box_layer_bits) {
    auto old = std::bit_cast<_dbBoxFlagsWithoutMask>(bit_field);
    flags.owner_type = old.owner_type;
    flags.soft = 0;
    flags.octilinear = old.octilinear;
    flags.is_tech_via = old.is_tech_via;
    flags.is_block_via = old.is_block_via;
    flags.layer_id = old.layer_id;
    flags.via_id = old.via_id;
    flags.layer_mask = 0;
  } else {
    auto old = std::bit_cast<_dbBoxFlagsBackwardCompatability>(bit_field);
    flags.owner_type = old.owner_type;
    flags.soft = 0;
    flags.octilinear = old.octilinear;
    flags.is_tech_via = old.is_tech_via;
    flags.is_block_via = old.is_block_via;
    flags.layer_id = old.layer_id;
    flags.via_id = old.via_id;
    flags.layer_mask = 0;
  }
  return flags;
}

}  // namespace

template class dbTable<_dbBox>;

bool _dbBox::isOct() const
{
  return flags_.octilinear;
}

bool _dbBox::operator==(const _dbBox& rhs) const
{
  if (flags_.owner_type != rhs.flags_.owner_type) {
    return false;
  }

  if (flags_.is_tech_via != rhs.flags_.is_tech_via) {
    return false;
  }

  if (flags_.is_block_via != rhs.flags_.is_block_via) {
    return false;
  }

  if (flags_.layer_id != rhs.flags_.layer_id) {
    return false;
  }

  if (flags_.layer_mask != rhs.flags_.layer_mask) {
    return false;
  }

  if (flags_.via_id != rhs.flags_.via_id) {
    return false;
  }
  if (flags_.octilinear != rhs.flags_.octilinear) {
    return false;
  }
  if (isOct()) {
    if (shape_.oct != rhs.shape_.oct) {
      return false;
    }
  } else if (shape_.rect != rhs.shape_.rect) {
    return false;
  }

  if (owner_ != rhs.owner_) {
    return false;
  }

  if (next_box_ != rhs.next_box_) {
    return false;
  }
  if (design_rule_width_ != rhs.design_rule_width_) {
    return false;
  }
  if (min_spacing_ != rhs.min_spacing_) {
    return false;
  }
  return true;
}

int _dbBox::equal(const _dbBox& rhs) const
{
  const Type lhs_type = getType();
  const Type rhs_type = rhs.getType();

  if (lhs_type != rhs_type) {
    return false;
  }

  switch (lhs_type) {
    case kBlockVia: {
      _dbVia* lhs_via = getBlockVia();
      _dbVia* rhs_via = rhs.getBlockVia();

      if (strcmp(lhs_via->name_, rhs_via->name_) != 0) {
        return false;
      }
      break;
    }

    case kTechVia: {
      _dbTechVia* lhs_via = getTechVia();
      _dbTechVia* rhs_via = rhs.getTechVia();

      if (strcmp(lhs_via->name_, rhs_via->name_) != 0) {
        return false;
      }
      break;
    }

    case kBox: {
      _dbTechLayer* lhs_lay = getTechLayer();
      _dbTechLayer* rhs_lay = rhs.getTechLayer();

      if (strcmp(lhs_lay->name_, rhs_lay->name_) != 0) {
        return false;
      }
      break;
    }
  }
  if (flags_.octilinear != rhs.flags_.octilinear) {
    return false;
  }
  if (flags_.layer_mask != rhs.flags_.layer_mask) {
    return false;
  }
  if (design_rule_width_ != rhs.design_rule_width_) {
    return false;
  }
  if (min_spacing_ != rhs.min_spacing_) {
    return false;
  }
  if (isOct()) {
    if (shape_.oct != rhs.shape_.oct) {
      return false;
    }
  } else if (shape_.rect != rhs.shape_.rect) {
    return false;
  }

  return true;
}

bool _dbBox::operator<(const _dbBox& rhs) const
{
  const Type lhs_type = getType();
  const Type rhs_type = rhs.getType();

  if (lhs_type < rhs_type) {
    return true;
  }

  if (lhs_type > rhs_type) {
    return false;
  }

  switch (lhs_type) {
    case kBlockVia: {
      _dbVia* lhs_via = getBlockVia();
      _dbVia* rhs_via = rhs.getBlockVia();
      int r = strcmp(lhs_via->name_, rhs_via->name_);

      if (r < 0) {
        return true;
      }

      if (r > 0) {
        return false;
      }
      break;
    }

    case kTechVia: {
      _dbTechVia* lhs_via = getTechVia();
      _dbTechVia* rhs_via = rhs.getTechVia();
      int r = strcmp(lhs_via->name_, rhs_via->name_);

      if (r < 0) {
        return true;
      }

      if (r > 0) {
        return false;
      }
      break;
    }

    case kBox: {
      if ((flags_.layer_id != 0) && (rhs.flags_.layer_id != 0)) {
        _dbTechLayer* lhs_lay = getTechLayer();
        _dbTechLayer* rhs_lay = rhs.getTechLayer();
        int r = strcmp(lhs_lay->name_, rhs_lay->name_);

        if (r < 0) {
          return true;
        }

        if (r > 0) {
          return false;
        }
      }

      else if (flags_.layer_id != 0) {
        return true;
      } else if (rhs.flags_.layer_id != 0) {
        return false;
      }

      break;
    }
  }
  if (isOct() != rhs.isOct()) {
    return !isOct();
  }
  if (isOct()) {
    if (shape_.oct != rhs.shape_.oct) {
      return shape_.oct < rhs.shape_.oct;
    }
  } else if (shape_.rect != rhs.shape_.rect) {
    return shape_.rect < rhs.shape_.rect;
  }
  const auto lhs_attrs = std::tuple(design_rule_width_,
                                    static_cast<uint32_t>(flags_.layer_mask),
                                    min_spacing_);
  const auto rhs_attrs
      = std::tuple(rhs.design_rule_width_,
                   static_cast<uint32_t>(rhs.flags_.layer_mask),
                   rhs.min_spacing_);
  return lhs_attrs < rhs_attrs;
}

_dbBox::Type _dbBox::getType() const
{
  if (flags_.is_tech_via) {
    return kTechVia;
  }

  if (flags_.is_block_via) {
    return kBlockVia;
  }

  return kBox;
}

_dbTechLayer* _dbBox::getTechLayer() const
{
  if (flags_.layer_id == 0) {
    return nullptr;
  }

  // A typed local, not the bitfield, so clang-tidy defers to -Wswitch.
  const dbBoxOwner::Value owner_type = flags_.owner_type;
  switch (owner_type) {
    case dbBoxOwner::UNKNOWN:
    case dbBoxOwner::BLOCKAGE:
    case dbBoxOwner::REGION:
      return nullptr;

    case dbBoxOwner::BLOCK:
    case dbBoxOwner::INST:
    case dbBoxOwner::BTERM:
    case dbBoxOwner::BPIN:
    case dbBoxOwner::VIA:
    case dbBoxOwner::OBSTRUCTION:
    case dbBoxOwner::SWIRE: {
      _dbBlock* block = static_cast<_dbBlock*>(getOwner());
      _dbTech* tech = block->getTech();
      return tech->layer_tbl_->getPtr(flags_.layer_id);
    }

    case dbBoxOwner::MASTER:
    case dbBoxOwner::MPIN:
    case dbBoxOwner::PBOX: {
      _dbMaster* master = static_cast<_dbMaster*>(getOwner());
      _dbLib* lib = static_cast<_dbLib*>(master->getOwner());
      _dbTech* tech = lib->getTech();
      return tech->layer_tbl_->getPtr(flags_.layer_id);
    }

    case dbBoxOwner::TECH_VIA: {
      _dbTech* tech = static_cast<_dbTech*>(getOwner());
      return tech->layer_tbl_->getPtr(flags_.layer_id);
    }
  }

  assert(0);
  return nullptr;
}

_dbTechVia* _dbBox::getTechVia() const
{
  if (flags_.is_tech_via == 0) {
    return nullptr;
  }

  // A typed local, not the bitfield, so clang-tidy defers to -Wswitch.
  const dbBoxOwner::Value owner_type = flags_.owner_type;
  switch (owner_type) {
    case dbBoxOwner::UNKNOWN:
    case dbBoxOwner::BLOCKAGE:
    case dbBoxOwner::OBSTRUCTION:
    case dbBoxOwner::REGION:
    case dbBoxOwner::PBOX:
      return nullptr;

    case dbBoxOwner::BLOCK:
    case dbBoxOwner::INST:
    case dbBoxOwner::BTERM:
    case dbBoxOwner::BPIN:
    case dbBoxOwner::VIA:
    case dbBoxOwner::SWIRE: {
      _dbBlock* block = static_cast<_dbBlock*>(getOwner());
      _dbTech* tech = block->getTech();
      return tech->via_tbl_->getPtr(flags_.via_id);
    }

    case dbBoxOwner::MASTER:
    case dbBoxOwner::MPIN: {
      _dbMaster* master = static_cast<_dbMaster*>(getOwner());
      _dbLib* lib = static_cast<_dbLib*>(master->getOwner());
      _dbDatabase* db = master->getDatabase();
      _dbTech* tech = db->tech_tbl_->getPtr(lib->tech_);
      return tech->via_tbl_->getPtr(flags_.via_id);
    }

    case dbBoxOwner::TECH_VIA: {
      _dbTech* tech = static_cast<_dbTech*>(getOwner());
      return tech->via_tbl_->getPtr(flags_.via_id);
    }
  }

  return nullptr;
}

_dbVia* _dbBox::getBlockVia() const
{
  if (flags_.is_block_via == 0) {
    return nullptr;
  }

  // A typed local, not the bitfield, so clang-tidy defers to -Wswitch.
  const dbBoxOwner::Value owner_type = flags_.owner_type;
  switch (owner_type) {
    case dbBoxOwner::UNKNOWN:
    case dbBoxOwner::REGION:
    case dbBoxOwner::PBOX:
      return nullptr;

    case dbBoxOwner::BLOCK:
    case dbBoxOwner::INST:
    case dbBoxOwner::BTERM:
    case dbBoxOwner::BPIN:
    case dbBoxOwner::VIA:
    case dbBoxOwner::OBSTRUCTION:
    case dbBoxOwner::BLOCKAGE:
    case dbBoxOwner::SWIRE: {
      _dbBlock* block = static_cast<_dbBlock*>(getOwner());
      return block->via_tbl_->getPtr(flags_.via_id);
    }

    // There are no block-vias on these objects
    case dbBoxOwner::MASTER:
    case dbBoxOwner::MPIN:
    case dbBoxOwner::TECH_VIA:
      break;
  }

  return nullptr;
}

Point _dbBox::getViaXY() const
{
  switch (getType()) {
    case kBlockVia: {
      dbVia* v = pub(getBlockVia());
      dbBox* b = v->getBBox();
      const int xmin = b->xMin();
      const int ymin = b->yMin();
      return {shape_.rect.xMin() - xmin, shape_.rect.yMin() - ymin};
    }

    case kTechVia: {
      dbTechVia* v = pub(getTechVia());
      dbBox* b = v->getBBox();
      const int xmin = b->xMin();
      const int ymin = b->yMin();
      return {shape_.rect.xMin() - xmin, shape_.rect.yMin() - ymin};
    }

    default:
      break;
  }
  return {};
}

void _dbBox::checkMask(const int mask) const
{
  if (mask >= 4) {
    getImpl()->getLogger()->error(
        utl::ODB, 434, "Mask must be between 0 and 3.");
  }
}

////////////////////////////////////////////////////////////////////
//
// dbBox - Methods
//
////////////////////////////////////////////////////////////////////

int dbBox::xMin() const
{
  const _dbBox* box = impl(this);
  if (box->flags_.octilinear) {
    return box->shape_.oct.xMin();
  }
  return box->shape_.rect.xMin();
}

int dbBox::yMin() const
{
  const _dbBox* box = impl(this);
  if (box->flags_.octilinear) {
    return box->shape_.oct.yMin();
  }
  return box->shape_.rect.yMin();
}

int dbBox::xMax() const
{
  const _dbBox* box = impl(this);
  if (box->flags_.octilinear) {
    return box->shape_.oct.xMax();
  }
  return box->shape_.rect.xMax();
}

int dbBox::yMax() const
{
  const _dbBox* box = impl(this);
  if (box->flags_.octilinear) {
    return box->shape_.oct.yMax();
  }
  return box->shape_.rect.yMax();
}

bool dbBox::isVia() const
{
  const _dbBox* box = impl(this);
  return box->flags_.via_id != 0;
}

dbTechVia* dbBox::getTechVia() const
{
  const _dbBox* box = impl(this);
  return pub(box->getTechVia());
}

dbVia* dbBox::getBlockVia() const
{
  const _dbBox* box = impl(this);
  return pub(box->getBlockVia());
}

Rect dbBox::getBox() const
{
  const _dbBox* box = impl(this);
  if (box->isOct()) {
    const Oct oct = box->shape_.oct;
    return Rect(oct.xMin(), oct.yMin(), oct.xMax(), oct.yMax());
  }
  return box->shape_.rect;
}

void dbBox::getViaBoxes(std::vector<dbShape>& shapes) const
{
  const _dbBox* box = impl(this);

  const Point pt = box->getViaXY();

  dbSet<dbBox> boxes;

  if (box->flags_.is_tech_via) {
    boxes = getTechVia()->getBoxes();
  } else if (box->flags_.is_block_via) {
    boxes = getBlockVia()->getBoxes();
  } else {
    throw std::runtime_error("getViaBoxes called with non-via");
  }

  shapes.clear();
  dbSet<dbBox>::iterator itr;

  for (itr = boxes.begin(); itr != boxes.end(); ++itr) {
    dbBox* b = *itr;
    const int xmin = b->xMin() + pt.getX();
    const int ymin = b->yMin() + pt.getY();
    const int xmax = b->xMax() + pt.getX();
    const int ymax = b->yMax() + pt.getY();
    const Rect r(xmin, ymin, xmax, ymax);
    const dbShape shape(b->getTechLayer(), r);
    shapes.push_back(shape);
  }
}

void dbBox::getViaLayerBoxes(dbTechLayer* layer,
                             std::vector<dbShape>& shapes) const
{
  const _dbBox* box = impl(this);

  const Point pt = box->getViaXY();

  dbSet<dbBox> boxes;

  if (box->flags_.is_tech_via) {
    boxes = getTechVia()->getBoxes();
  } else if (box->flags_.is_block_via) {
    boxes = getBlockVia()->getBoxes();
  } else {
    throw std::runtime_error("getViaBoxes called with non-via");
  }

  shapes.clear();

  for (dbBox* b : boxes) {
    dbTechLayer* box_layer = b->getTechLayer();
    if (box_layer == layer) {
      const int xmin = b->xMin() + pt.getX();
      const int ymin = b->yMin() + pt.getY();
      const int xmax = b->xMax() + pt.getX();
      const int ymax = b->yMax() + pt.getY();
      Rect r(xmin, ymin, xmax, ymax);
      dbShape shape(box_layer, r);
      shapes.push_back(shape);
    }
  }
}

Orientation2D dbBox::getDir() const
{
  Rect rect = getBox();
  return rect.getDir();
}

uint32_t dbBox::getDX() const
{
  const _dbBox* box = impl(this);
  if (box->flags_.octilinear) {
    return box->shape_.oct.dx();
  }
  return box->shape_.rect.dx();
}

uint32_t dbBox::getDY() const
{
  const _dbBox* box = impl(this);
  if (box->flags_.octilinear) {
    return box->shape_.oct.dy();
  }
  return box->shape_.rect.dy();
}

int dbBox::getDesignRuleWidth() const
{
  const _dbBox* box = impl(this);
  return box->design_rule_width_;
}

void dbBox::setDesignRuleWidth(const int width)
{
  _dbBox* box = impl(this);
  box->design_rule_width_ = width;
}

int dbBox::getMinSpacing() const
{
  const _dbBox* box = impl(this);
  return box->min_spacing_;
}

void dbBox::setMinSpacing(const int spacing)
{
  _dbBox* box = impl(this);
  box->min_spacing_ = spacing;
}

Point dbBox::getViaXY() const
{
  const _dbBox* box = impl(this);
  return box->getViaXY();
}

dbObject* dbBox::getBoxOwner() const
{
  const _dbBox* box = impl(this);

  dbObject* owner = getImpl()->getOwner();

  // A typed local, not the bitfield, so clang-tidy defers to -Wswitch.
  const dbBoxOwner::Value owner_type = box->flags_.owner_type;
  switch (owner_type) {
    case dbBoxOwner::UNKNOWN:
      return nullptr;

    case dbBoxOwner::BLOCK: {
      return owner;
    }

    case dbBoxOwner::INST: {
      _dbBlock* block = static_cast<_dbBlock*>(owner);
      return block->inst_tbl_->getPtr(box->owner_);
    }

    case dbBoxOwner::BTERM: {
      _dbBlock* block = static_cast<_dbBlock*>(owner);
      return block->bterm_tbl_->getPtr(box->owner_);
    }

    case dbBoxOwner::BPIN: {
      _dbBlock* block = static_cast<_dbBlock*>(owner);
      return block->bpin_tbl_->getPtr(box->owner_);
    }

    case dbBoxOwner::VIA: {
      _dbBlock* block = static_cast<_dbBlock*>(owner);
      return block->via_tbl_->getPtr(box->owner_);
    }

    case dbBoxOwner::OBSTRUCTION: {
      _dbBlock* block = static_cast<_dbBlock*>(owner);
      return block->obstruction_tbl_->getPtr(box->owner_);
    }

    case dbBoxOwner::BLOCKAGE: {
      _dbBlock* block = static_cast<_dbBlock*>(owner);
      return block->blockage_tbl_->getPtr(box->owner_);
    }

    case dbBoxOwner::SWIRE: {
      _dbBlock* block = static_cast<_dbBlock*>(owner);
      return block->swire_tbl_->getPtr(box->owner_);
    }

    case dbBoxOwner::MASTER: {
      return owner;
    }

    case dbBoxOwner::MPIN: {
      _dbMaster* master = static_cast<_dbMaster*>(owner);
      return master->mpin_tbl_->getPtr(box->owner_);
    }

    case dbBoxOwner::PBOX: {
      return owner;
    }

    case dbBoxOwner::TECH_VIA: {
      _dbTech* tech = static_cast<_dbTech*>(owner);
      return tech->via_tbl_->getPtr(box->owner_);
    }

    case dbBoxOwner::REGION: {
      _dbBlock* block = static_cast<_dbBlock*>(owner);
      return block->swire_tbl_->getPtr(box->owner_);
    }
  }

  assert(0);
  return nullptr;
}

dbBoxOwner dbBox::getOwnerType() const
{
  const _dbBox* box = impl(this);
  return dbBoxOwner(box->flags_.owner_type);
}

dbTechLayer* dbBox::getTechLayer() const
{
  const _dbBox* box = impl(this);
  return pub(box->getTechLayer());
}

uint32_t dbBox::getLayerMask() const
{
  const _dbBox* box = impl(this);
  return box->flags_.layer_mask;
}

void dbBox::setLayerMask(const uint32_t mask)
{
  _dbBox* box = impl(this);
  box->checkMask(mask);

  if (box->flags_.layer_id == 0 && mask != 0) {
    getImpl()->getLogger()->error(
        utl::ODB, 435, "Mask must be 0 when no layer is provided.");
  }

  box->flags_.layer_mask = mask;
}

dbBox* dbBox::create(dbBPin* bpin,
                     dbTechLayer* layer,
                     int x1,
                     int y1,
                     int x2,
                     int y2,
                     uint32_t mask)
{
  _dbBPin* bpin_impl = impl(bpin);
  _dbBlock* block = static_cast<_dbBlock*>(bpin_impl->getOwner());

  _dbBox* box = block->box_tbl_->create();
  box->flags_.octilinear = false;
  const auto layer_id = layer->getImpl()->getOID();
  if (layer_id >= (1 << 9)) {
    bpin_impl->getLogger()->error(
        utl::ODB,
        430,
        "Layer {} has index {} which is too large to be stored",
        layer->getName(),
        layer_id);
  }
  box->flags_.layer_id = layer_id;
  box->flags_.owner_type = dbBoxOwner::BPIN;
  box->owner_ = bpin_impl->getOID();
  box->shape_.rect.init(x1, y1, x2, y2);

  dbBox* dbbox = pub(box);
  dbbox->setLayerMask(mask);

  box->next_box_ = bpin_impl->boxes_;
  bpin_impl->boxes_ = box->getOID();

  block->add_rect(box->shape_.rect);

  for (auto callback : block->callbacks_) {
    callback->inDbBPinAddBox(pub(box));
  }

  return pub(box);
}

dbBox* dbBox::create(dbBPin* bpin,
                     dbTechLayer* layer,
                     const Rect& rect,
                     const uint32_t mask)
{
  return create(
      bpin, layer, rect.xMin(), rect.yMin(), rect.xMax(), rect.yMax(), mask);
}

dbBox* dbBox::create(dbVia* via,
                     dbTechLayer* layer,
                     int x1,
                     int y1,
                     int x2,
                     int y2)
{
  _dbVia* via_impl = impl(via);
  _dbBlock* block = static_cast<_dbBlock*>(via_impl->getOwner());
  _dbBox* box = block->box_tbl_->create();
  box->flags_.octilinear = false;
  box->flags_.layer_id = layer->getImpl()->getOID();
  box->flags_.owner_type = dbBoxOwner::VIA;
  box->owner_ = via_impl->getOID();
  box->shape_.rect.init(x1, y1, x2, y2);

  // update via bbox
  if (via_impl->bbox_ == 0) {
    _dbBox* vbbox = block->box_tbl_->create();
    vbbox->flags_.owner_type = dbBoxOwner::VIA;
    vbbox->owner_ = via_impl->getOID();
    vbbox->shape_.rect.init(x1, y1, x2, y2);
    via_impl->bbox_ = vbbox->getOID();
  } else {
    _dbBox* vbbox = block->box_tbl_->getPtr(via_impl->bbox_);
    vbbox->shape_.rect.merge(box->shape_.rect);
  }

  // Update the top-bottom layer of this via
  if (via_impl->top_ == 0) {
    via_impl->top_ = box->flags_.layer_id;
    via_impl->bottom_ = box->flags_.layer_id;
  } else {
    _dbTechLayer* layer_impl = impl(layer);
    _dbTech* tech = static_cast<_dbTech*>(layer_impl->getOwner());
    _dbTechLayer* top = tech->layer_tbl_->getPtr(via_impl->top_);
    _dbTechLayer* bottom = tech->layer_tbl_->getPtr(via_impl->bottom_);

    if (layer_impl->number_ > top->number_) {
      via_impl->top_ = layer_impl->getOID();
    }

    if (layer_impl->number_ < bottom->number_) {
      via_impl->bottom_ = layer_impl->getOID();
    }
  }

  // link box to via
  box->next_box_ = via_impl->boxes_;
  via_impl->boxes_ = box->getOID();
  return pub(box);
}

dbBox* dbBox::create(dbVia* via, dbTechLayer* layer, const Rect& rect)
{
  return create(via, layer, rect.xMin(), rect.yMin(), rect.xMax(), rect.yMax());
}

dbBox* dbBox::create(dbMaster* master,
                     dbTechLayer* layer,
                     int x1,
                     int y1,
                     int x2,
                     int y2)
{
  _dbMaster* master_impl = impl(master);
  _dbBox* box = master_impl->box_tbl_->create();
  box->flags_.octilinear = false;
  box->flags_.layer_id = layer->getImpl()->getOID();
  box->flags_.owner_type = dbBoxOwner::MASTER;
  box->owner_ = master_impl->getOID();
  box->shape_.rect.init(x1, y1, x2, y2);

  // link box to master
  box->next_box_ = master_impl->obstructions_;
  master_impl->obstructions_ = box->getOID();
  return pub(box);
}

dbBox* dbBox::create(dbMaster* master, dbTechLayer* layer, const Rect& rect)
{
  return create(
      master, layer, rect.xMin(), rect.yMin(), rect.xMax(), rect.yMax());
}

dbBox* dbBox::create(dbMaster* master, dbTechVia* via, int x, int y)
{
  _dbMaster* master_impl = impl(master);
  _dbTechVia* via_impl = impl(via);

  if (via_impl->bbox_ == 0) {
    return nullptr;
  }

  _dbTech* tech = static_cast<_dbTech*>(via_impl->getOwner());
  _dbBox* vbbox = tech->box_tbl_->getPtr(via_impl->bbox_);
  int xmin = vbbox->shape_.rect.xMin() + x;
  int ymin = vbbox->shape_.rect.yMin() + y;
  int xmax = vbbox->shape_.rect.xMax() + x;
  int ymax = vbbox->shape_.rect.yMax() + y;
  _dbBox* box = master_impl->box_tbl_->create();
  box->flags_.octilinear = false;
  box->flags_.owner_type = dbBoxOwner::MASTER;
  box->owner_ = master_impl->getOID();
  box->shape_.rect.init(xmin, ymin, xmax, ymax);
  box->flags_.is_tech_via = 1;
  box->flags_.via_id = via_impl->getOID();

  // link box to master
  box->next_box_ = master_impl->obstructions_;
  master_impl->obstructions_ = box->getOID();
  return pub(box);
}

dbBox* dbBox::create(dbPolygon* pbox, int x1, int y1, int x2, int y2)
{
  _dbPolygon* pbox_ = impl(pbox);
  _dbMaster* master = static_cast<_dbMaster*>(pbox_->getOwner());
  _dbBox* box = master->box_tbl_->create();
  box->flags_.octilinear = false;
  box->flags_.layer_id = pbox_->flags_.layer_id;
  box->flags_.owner_type = dbBoxOwner::PBOX;
  box->owner_ = pbox_->getOID();
  box->shape_.rect.init(x1, y1, x2, y2);

  // link box to pin
  box->next_box_ = pbox_->boxes_;
  pbox_->boxes_ = box->getOID();
  return pub(box);
}

dbBox* dbBox::create(dbPolygon* pbox, const Rect& rect)
{
  return create(pbox, rect.xMin(), rect.yMin(), rect.xMax(), rect.yMax());
}

dbBox* dbBox::create(dbMPin* pin,
                     dbTechLayer* layer,
                     int x1,
                     int y1,
                     int x2,
                     int y2)
{
  _dbMPin* pin_impl = impl(pin);
  _dbMaster* master = static_cast<_dbMaster*>(pin_impl->getOwner());
  _dbBox* box = master->box_tbl_->create();
  box->flags_.octilinear = false;
  box->flags_.layer_id = layer->getImpl()->getOID();
  box->flags_.owner_type = dbBoxOwner::MPIN;
  box->owner_ = pin_impl->getOID();
  box->shape_.rect.init(x1, y1, x2, y2);

  // link box to pin
  box->next_box_ = pin_impl->geoms_;
  pin_impl->geoms_ = box->getOID();
  return pub(box);
}

dbBox* dbBox::create(dbMPin* pin, dbTechLayer* layer, const Rect& rect)
{
  return create(pin, layer, rect.xMin(), rect.yMin(), rect.xMax(), rect.yMax());
}

dbBox* dbBox::create(dbMPin* pin, dbTechVia* via, int x, int y)
{
  _dbMPin* pin_impl = impl(pin);
  _dbTechVia* via_impl = impl(via);

  if (via_impl->bbox_ == 0) {
    return nullptr;
  }

  _dbMaster* master = static_cast<_dbMaster*>(pin_impl->getOwner());
  _dbTech* tech = static_cast<_dbTech*>(via_impl->getOwner());
  _dbBox* vbbox = tech->box_tbl_->getPtr(via_impl->bbox_);
  int xmin = vbbox->shape_.rect.xMin() + x;
  int ymin = vbbox->shape_.rect.yMin() + y;
  int xmax = vbbox->shape_.rect.xMax() + x;
  int ymax = vbbox->shape_.rect.yMax() + y;
  _dbBox* box = master->box_tbl_->create();
  box->flags_.octilinear = false;
  box->flags_.owner_type = dbBoxOwner::MPIN;
  box->owner_ = pin_impl->getOID();
  box->shape_.rect.init(xmin, ymin, xmax, ymax);
  box->flags_.is_tech_via = 1;
  box->flags_.via_id = via_impl->getOID();

  // link box to pin
  box->next_box_ = pin_impl->geoms_;
  pin_impl->geoms_ = box->getOID();
  return pub(box);
}

dbBox* dbBox::create(dbTechVia* via,
                     dbTechLayer* layer,
                     int x1,
                     int y1,
                     int x2,
                     int y2)
{
  _dbTechVia* via_impl = impl(via);
  _dbTech* tech = static_cast<_dbTech*>(via_impl->getOwner());
  _dbBox* box = tech->box_tbl_->create();
  box->flags_.octilinear = false;
  box->flags_.layer_id = layer->getImpl()->getOID();
  box->flags_.owner_type = dbBoxOwner::TECH_VIA;
  box->owner_ = via_impl->getOID();
  box->shape_.rect.init(x1, y1, x2, y2);

  // update via bbox
  if (via_impl->bbox_ == 0) {
    _dbBox* vbbox = tech->box_tbl_->create();
    // 10302012D via group POWER Extraction
    // vbbox->flags_.is_tech_via = 1;
    vbbox->flags_.owner_type = dbBoxOwner::TECH_VIA;
    vbbox->owner_ = via_impl->getOID();
    vbbox->shape_.rect.init(x1, y1, x2, y2);
    via_impl->bbox_ = vbbox->getOID();
  } else {
    _dbBox* vbbox = tech->box_tbl_->getPtr(via_impl->bbox_);
    vbbox->shape_.rect.merge(box->shape_.rect);
  }

  // Update the top-bottom layer of this via
  if (via_impl->top_ == 0) {
    via_impl->top_ = box->flags_.layer_id;
    via_impl->bottom_ = box->flags_.layer_id;
  } else {
    _dbTechLayer* layer_impl = impl(layer);
    _dbTechLayer* top = tech->layer_tbl_->getPtr(via_impl->top_);
    _dbTechLayer* bottom = tech->layer_tbl_->getPtr(via_impl->bottom_);

    if (layer_impl->number_ > top->number_) {
      via_impl->top_ = layer->getImpl()->getOID();
    }

    if (layer_impl->number_ < bottom->number_) {
      via_impl->bottom_ = layer->getImpl()->getOID();
    }
  }

  // link box to via
  box->next_box_ = via_impl->boxes_;
  via_impl->boxes_ = box->getOID();
  return pub(box);
}

dbBox* dbBox::create(dbTechVia* via, dbTechLayer* layer, const Rect& rect)
{
  return create(via, layer, rect.xMin(), rect.yMin(), rect.xMax(), rect.yMax());
}

dbBox* dbBox::create(dbRegion* region, int x1, int y1, int x2, int y2)
{
  _dbRegion* region_impl = impl(region);
  _dbBlock* block = static_cast<_dbBlock*>(region_impl->getOwner());
  _dbBox* box = block->box_tbl_->create();
  box->flags_.octilinear = false;
  box->flags_.owner_type = dbBoxOwner::REGION;
  box->owner_ = region_impl->getOID();
  box->shape_.rect.init(x1, y1, x2, y2);

  // link box to region
  box->next_box_ = region_impl->boxes_;
  region_impl->boxes_ = box->getOID();
  for (auto callback : block->callbacks_) {
    callback->inDbRegionAddBox(region, pub(box));
  }
  return pub(box);
}

dbBox* dbBox::create(dbRegion* region, const Rect& rect)
{
  return create(region, rect.xMin(), rect.yMin(), rect.xMax(), rect.yMax());
}

dbBox* dbBox::create(dbInst* inst, int x1, int y1, int x2, int y2)
{
  _dbInst* inst_impl = impl(inst);
  _dbBlock* block = static_cast<_dbBlock*>(inst_impl->getOwner());

  if (inst_impl->halo_) {
    return nullptr;
  }

  _dbBox* box = block->box_tbl_->create();
  box->flags_.octilinear = false;
  box->flags_.owner_type = dbBoxOwner::INST;
  box->owner_ = inst_impl->getOID();
  box->shape_.rect.reset(x1, y1, x2, y2);
  inst_impl->halo_ = box->getOID();
  return pub(box);
}

dbBox* dbBox::create(dbInst* inst, const Rect& rect)
{
  return create(inst, rect.xMin(), rect.yMin(), rect.xMax(), rect.yMax());
}

void dbBox::destroy(dbBox* box)
{
  _dbBox* db_box = impl(box);
  // A typed local, not the bitfield, so clang-tidy defers to -Wswitch.
  const dbBoxOwner::Value owner_type = db_box->flags_.owner_type;
  switch (owner_type) {
    case dbBoxOwner::BPIN: {
      _dbBPin* pin = static_cast<_dbBPin*>(box->getBoxOwner());
      pin->removeBox(db_box);
      _dbBlock* block = static_cast<_dbBlock*>(pin->getOwner());
      block->remove_rect(db_box->shape_.rect);
      dbProperty::destroyProperties(db_box);
      block->box_tbl_->destroy(db_box);
      break;
    }
    case dbBoxOwner::INST: {
      _dbInst* inst = static_cast<_dbInst*>(box->getBoxOwner());
      if (inst->halo_ == db_box->getOID()) {
        // Only remove if this box is the halo box
        inst->halo_ = 0;
        _dbBlock* block = static_cast<_dbBlock*>(inst->getOwner());
        dbProperty::destroyProperties(db_box);
        block->box_tbl_->destroy(db_box);
      }
      return;
    }
    case dbBoxOwner::UNKNOWN:
    case dbBoxOwner::BLOCK:
    case dbBoxOwner::BTERM:
    case dbBoxOwner::VIA:
    case dbBoxOwner::OBSTRUCTION:
    case dbBoxOwner::SWIRE:
    case dbBoxOwner::BLOCKAGE:
    case dbBoxOwner::MASTER:
    case dbBoxOwner::MPIN:
    case dbBoxOwner::TECH_VIA:
    case dbBoxOwner::REGION:
    case dbBoxOwner::PBOX:
      return;
  }
}

dbBox* dbBox::getBox(dbBlock* block, uint32_t oid)
{
  _dbBlock* block_impl = impl(block);
  return pub(block_impl->box_tbl_->getPtr(oid));
}

dbBox* dbBox::getBox(dbTech* tech, uint32_t oid)
{
  _dbTech* tech_impl = impl(tech);
  return pub(tech_impl->box_tbl_->getPtr(oid));
}

dbBox* dbBox::getBox(dbMaster* master, uint32_t oid)
{
  _dbMaster* master_impl = impl(master);
  return pub(master_impl->box_tbl_->getPtr(oid));
}

bool dbBox::isSoft() const
{
  const _dbBox* box = impl(this);
  return box->flags_.soft == 1;
}
void dbBox::setSoft(const bool value)
{
  _dbBox* box = impl(this);
  box->flags_.soft = value ? 1 : 0;
}

void _dbBox::collectMemInfo(MemInfo& info) const
{
  info.cnt++;
  info.size += sizeof(*this);
}

_dbBox::_dbBox(_dbDatabase*)
{
  flags_.owner_type = dbBoxOwner::UNKNOWN;
  flags_.is_tech_via = 0;
  flags_.is_block_via = 0;
  flags_.layer_id = 0;
  flags_.layer_mask = 0;
  flags_.via_id = 0;
  flags_.soft = 0;
  flags_.octilinear = false;
  owner_ = 0;
  design_rule_width_ = -1;
  min_spacing_ = -1;
}

_dbBox::_dbBox(_dbDatabase*, const _dbBox& b)
    : flags_(b.flags_),
      owner_(b.owner_),
      next_box_(b.next_box_),
      design_rule_width_(b.design_rule_width_),
      min_spacing_(b.min_spacing_)
{
  if (b.isOct()) {
    new (&shape_.oct) Oct();
    shape_.oct = b.shape_.oct;
  } else {
    new (&shape_.rect) Rect();
    shape_.rect = b.shape_.rect;
  }
}

dbOStream& operator<<(dbOStream& stream, const _dbBox& box)
{
  if (box.isOct()) {
    stream.writeValues(box.flags_,
                       box.shape_.oct,
                       box.owner_,
                       box.next_box_,
                       box.design_rule_width_,
                       box.min_spacing_);
  } else {
    stream.writeValues(box.flags_,
                       box.shape_.rect,
                       box.owner_,
                       box.next_box_,
                       box.design_rule_width_,
                       box.min_spacing_);
  }
  return stream;
}

dbIStream& operator>>(dbIStream& stream, _dbBox& box)
{
  if (box.getDatabase()->isSchema(kSchemaDbBoxMask)) {
    const bool has_min_spacing
        = box.getDatabase()->isSchema(kSchemaDbBoxMinSpacing);

    stream.readValues(box.flags_);

    if (box.isOct()) {
      std::construct_at(&box.shape_.oct);
      if (has_min_spacing) {
        stream.readValues(box.shape_.oct,
                          box.owner_,
                          box.next_box_,
                          box.design_rule_width_,
                          box.min_spacing_);
      } else {
        box.min_spacing_ = -1;
        stream.readValues(
            box.shape_.oct, box.owner_, box.next_box_, box.design_rule_width_);
      }
    } else {
      std::construct_at(&box.shape_.rect);
      if (has_min_spacing) {
        stream.readValues(box.shape_.rect,
                          box.owner_,
                          box.next_box_,
                          box.design_rule_width_,
                          box.min_spacing_);
      } else {
        box.min_spacing_ = -1;
        stream.readValues(
            box.shape_.rect, box.owner_, box.next_box_, box.design_rule_width_);
      }
    }
    return stream;
  }

  // Backward compatibility paths
  if (box.getDatabase()->isSchema(kSchemaBoxLayerBits)) {
    box.flags_ = read_legacy_flags(stream, true);
  } else {
    box.flags_ = read_legacy_flags(stream, false);
  }

  if (box.isOct()) {
    std::construct_at(&box.shape_.oct);
    stream >> box.shape_.oct;
  } else {
    std::construct_at(&box.shape_.rect);
    stream >> box.shape_.rect;
  }
  stream >> box.owner_;
  stream >> box.next_box_;
  stream >> box.design_rule_width_;
  if (box.getDatabase()->isSchema(kSchemaDbBoxMinSpacing)) {
    stream >> box.min_spacing_;
  } else {
    box.min_spacing_ = -1;
  }
  return stream;
}

}  // namespace odb
