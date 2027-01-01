// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2022-2025, The OpenROAD Authors

#include "db/tech/frConstraint.h"

#include <string>

#include "db/tech/frLayer.h"
#include "frBaseTypes.h"
#include "utl/Logger.h"
namespace drt {

void frLef58MinStepConstraint::report(utl::Logger* logger) const
{
  logger->report(
      "MINSTEP minStepLength {} insideCorner {} outsideCorner {} step {} "
      "maxLength {} maxEdges {} minAdjLength {} convexCorner {} exceptWithin "
      "{} concaveCorner {} threeConcaveCorners {} width {} minAdjLength2 {} "
      "minBetweenLength {} exceptSameCorners {} eolWidth {} concaveCorners "
      "{} ",
      minStepLength_,
      insideCorner_,
      outsideCorner_,
      step_,
      maxLength_,
      maxEdges_,
      minAdjLength_,
      convexCorner_,
      exceptWithin_,
      concaveCorner_,
      threeConcaveCorners_,
      width_,
      minAdjLength2_,
      minBetweenLength_,
      exceptSameCorners_,
      eolWidth_,
      concaveCorners_);
}

frCoord frSpacingTableTwConstraint::find(frCoord width1,
                                         frCoord width2,
                                         frCoord prl) const
{
  auto dbLayer = layer_->getDbLayer();
  return dbLayer->findTwSpacing(width1, width2, prl);
}

}  // namespace drt
