// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2019-2025, The OpenROAD Authors

#include "db/obj/frShape.h"

#include <optional>
#include <tuple>

#include "db/drObj/drShape.h"
#include "db/drObj/drVia.h"
#include "db/obj/frBlockObject.h"
#include "db/obj/frFig.h"
#include "db/obj/frVia.h"
#include "db/taObj/taShape.h"
#include "distributed/frArchive.h"
#include "frBaseTypes.h"
#include "odb/geom.h"
#include "serialization.h"

namespace drt {

std::optional<odb::Point> getOwnershipAnchor(const frBlockObject* obj)
{
  switch (obj->typeId()) {
    case frcVia:
      return static_cast<const frVia*>(obj)->getOrigin();
    case frcPatchWire:
      return static_cast<const frPatchWire*>(obj)->getOrigin();
    case frcPathSeg: {
      const auto* ps = static_cast<const frPathSeg*>(obj);
      if (ps->isApPathSeg()) {
        return ps->getApLoc();
      }
      return std::nullopt;
    }
    case drcVia:
      return static_cast<const drVia*>(obj)->getOrigin();
    case drcPatchWire:
      return static_cast<const drPatchWire*>(obj)->getOrigin();
    case drcPathSeg: {
      const auto* ps = static_cast<const drPathSeg*>(obj);
      if (ps->isApPathSeg()) {
        return ps->getApLoc();
      }
      return std::nullopt;
    }
    default:
      return std::nullopt;
  }
}

frPathSeg::frPathSeg(const drPathSeg& in)
{
  std::tie(begin_, end_) = in.getPoints();
  layer_ = in.getLayerNum();
  style_ = in.getStyle();
  owner_ = nullptr;
  setTapered(in.isTapered());
  if (in.isApPathSeg()) {
    setApPathSeg(in.getApLoc());
  }
}

frPathSeg::frPathSeg(const taPathSeg& in)
{
  std::tie(begin_, end_) = in.getPoints();
  layer_ = in.getLayerNum();
  style_ = in.getStyle();
  owner_ = nullptr;
  setTapered(false);
}

frPatchWire::frPatchWire(const drPatchWire& in)
{
  origin_ = in.getOrigin();
  offsetBox_ = in.getOffsetBox();
  layer_ = in.getLayerNum();
  owner_ = nullptr;
}

template <class Archive>
void frShape::serialize(Archive& ar, const unsigned int version)
{
  (ar) & boost::serialization::base_object<frPinFig>(*this);
  (ar) & index_in_owner_;
  serializeBlockObject(ar, owner_);
}

template void frShape::serialize<frIArchive>(frIArchive& ar,
                                             const unsigned int file_version);

template void frShape::serialize<frOArchive>(frOArchive& ar,
                                             const unsigned int file_version);

}  // namespace drt
