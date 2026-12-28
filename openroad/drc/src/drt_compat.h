// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026, The OpenROAD Authors

#pragma once

// TODO: Temporary. This file lists every drt name that drc code still uses,
// so drc can live in its own namespace while it depends on drt. Each later
// change that gives drc its own type removes the matching line here, and the
// file is deleted once it is empty. Do not add other drt names to drc code.

#include "db/obj/frBlockObject.h"
#include "frBaseTypes.h"
#include "frRTree.h"

namespace drt {
class frBTerm;
class frBlockObject;
class frBlockage;
class frConnFig;
class frDesign;
class frFig;
class frInst;
class frInstBlockage;
class frInstTerm;
class frMarker;
class frNet;
class frPatchWire;
class frPathSeg;
class frPinFig;
class frRect;
class frRegionQuery;
class frShape;
class frTerm;
class frVia;
class drConnFig;
class drFig;
class drNet;
class drPatchWire;
class drPathSeg;
class drPin;
class drShape;
class drVia;
class frConstraint;
class frCutSpacingConstraint;
class frLayer;
class frLef58CornerSpacingConstraint;
class frLef58CutSpacingConstraint;
class frLef58CutSpacingTableConstraint;
class frLef58EnclosureConstraint;
class frLef58EolExtensionConstraint;
class frLef58EolKeepOutConstraint;
class frLef58ForbiddenSpcConstraint;
class frLef58KeepOutZoneConstraint;
class frLef58MinStepConstraint;
class frLef58SpacingEndOfLineConstraint;
class frLef58SpacingEndOfLineWithinEncloseCutConstraint;
class frLef58TwoWiresForbiddenSpcConstraint;
class frMinStepConstraint;
class frMinimumcutConstraint;
class frSpacingConstraint;
class frSpacingEndOfLineConstraint;
class frSpacingTableInfluenceConstraint;
class frSpacingTablePrlConstraint;
class frSpacingTableTwConstraint;
class frTechObject;
class frViaDef;
struct RouterConfiguration;
}  // namespace drt

namespace drc {

// Database objects
using drt::frBlockage;
using drt::frBlockObject;
using drt::frBTerm;
using drt::frConnFig;
using drt::frDesign;
using drt::frFig;
using drt::frInst;
using drt::frInstBlockage;
using drt::frInstTerm;
using drt::frMarker;
using drt::frNet;
using drt::frPatchWire;
using drt::frPathSeg;
using drt::frPinFig;
using drt::frRect;
using drt::frRegionQuery;
using drt::frShape;
using drt::frTerm;
using drt::frVia;

// Detailed routing objects
using drt::drConnFig;
using drt::drFig;
using drt::drNet;
using drt::drPatchWire;
using drt::drPathSeg;
using drt::drPin;
using drt::drShape;
using drt::drVia;

// Technology and rules
using drt::frConstraint;
using drt::frCutSpacingConstraint;
using drt::frLayer;
using drt::frLef58CornerSpacingConstraint;
using drt::frLef58CutSpacingConstraint;
using drt::frLef58CutSpacingTableConstraint;
using drt::frLef58EnclosureConstraint;
using drt::frLef58EolExtensionConstraint;
using drt::frLef58EolKeepOutConstraint;
using drt::frLef58ForbiddenSpcConstraint;
using drt::frLef58KeepOutZoneConstraint;
using drt::frLef58MinStepConstraint;
using drt::frLef58SpacingEndOfLineConstraint;
using drt::frLef58SpacingEndOfLineWithinEncloseCutConstraint;
using drt::frLef58TwoWiresForbiddenSpcConstraint;
using drt::frMinimumcutConstraint;
using drt::frMinStepConstraint;
using drt::frSpacingConstraint;
using drt::frSpacingEndOfLineConstraint;
using drt::frSpacingTableInfluenceConstraint;
using drt::frSpacingTablePrlConstraint;
using drt::frSpacingTableTwConstraint;
using drt::frTechObject;
using drt::frViaDef;

// Router
using drt::RouterConfiguration;

// Base types
using drt::box_t;
using drt::frCoord;
using drt::frLayerNum;
using drt::frList;
using drt::frOrderedIdSet;
using drt::frSquaredDistance;
using drt::frString;
using drt::point_t;
using drt::rq_box_value_t;
using drt::RTree;
using drt::segment_t;

// Enums
using drt::frBlockObjectEnum;
using drt::frConstraintTypeEnum;
using drt::frCornerDirEnum;
using drt::frCornerTypeEnum;
using drt::frDirEnum;
using drt::frMinimumcutConnectionEnum;
using drt::frMinstepTypeEnum;
using drt::RipUpMode;

// frBlockObjectEnum values
using drt::drcPatchWire;
using drt::drcPathSeg;
using drt::drcVia;
using drt::frcBlockage;
using drt::frcBTerm;
using drt::frcInst;
using drt::frcInstBlockage;
using drt::frcInstTerm;
using drt::frcNet;
using drt::frcPatchWire;
using drt::frcPathSeg;
using drt::frcVia;
using drt::gccEdge;
using drt::gccNet;
using drt::gccPin;
using drt::gccPolygon;
using drt::gccRect;

// Constants
using drt::OPPOSITEDIR;

// drc logs under drt's tool ID until it has its own.
using drt::DRT;

namespace bg = drt::bg;

}  // namespace drc
