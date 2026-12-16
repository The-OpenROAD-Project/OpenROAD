// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2019-2025, The OpenROAD Authors

#pragma once

#include <memory>
#include <set>
#include <tuple>
#include <utility>
#include <vector>

#include "db/obj/frBlockObject.h"
#include "db/obj/frMarker.h"
#include "db/tech/frTechObject.h"
#include "drt-global.h"
#include "frBaseTypes.h"
#include "frDesign.h"
#include "utl/Logger.h"

namespace drt {
class drNet;
class drPatchWire;
class FlexDRWorker;
class gcNet;
class gcPin;

class FlexGCWorker
{
 public:
  // constructors
  FlexGCWorker(frTechObject* techIn,
               utl::Logger* logger,
               RouterConfiguration* router_cfg,
               FlexDRWorker* drWorkerIn = nullptr);
  ~FlexGCWorker();
  // setters
  void setExtBox(const odb::Rect& in);
  void setDrcBox(const odb::Rect& in);
  // Sets the ext box and the DRC box from the margins of each layer around
  // the route box, in place of the two setters above.
  void setRouteBox(const odb::Rect& in);
  odb::Rect getDrcBox(frLayerNum layer_num) const;
  bool setTargetNet(frBlockObject* in);
  bool setTargetNet(drNet* in);
  gcNet* getTargetNet();
  void resetTargetNet();
  void addTargetObj(frBlockObject* in);
  void setTargetObjs(const std::set<frBlockObject*>& targetObjs);
  void setIgnoreDB();
  void setIgnoreMinArea();
  void setIgnoreLongSideEOL();
  void setIgnoreCornerSpacing();
  void setEnableSurgicalFix(bool in);
  void addPAObj(frConnFig* obj, frBlockObject* owner);
  // getters
  std::vector<std::unique_ptr<gcNet>>& getNets();
  gcNet* getNet(frNet* net);
  frDesign* getDesign() const;
  const std::vector<std::unique_ptr<frMarker>>& getMarkers() const;
  const std::vector<std::unique_ptr<drPatchWire>>& getPWires() const;
  // others
  void init(const frDesign* design);
  int main();
  void clearPWires();
  // initialization from FlexPA, initPA0 --> addPAObj --> initPA1
  // Enable reuse only for seeds owned by one pattern-generation operation.
  void initPA0(const frDesign* design, bool enableReuse = false);
  void initPA1();
  bool hasSamePAFixedGeometry(const FlexGCWorker& other) const;
  bool replacePAObjects(
      const std::vector<std::pair<frConnFig*, frBlockObject*>>& objects);
  void updateDRNet(drNet* net);
  // used in rp_prep
  void checkMinStep(gcPin* pin);
  void updateGCWorker();

 private:
  class Impl;
  std::unique_ptr<Impl> impl_;
};
struct MarkerId
{
  odb::Rect box;
  frLayerNum lNum;
  frConstraint* con;
  frOrderedIdSet<frBlockObject*> srcs;
  bool operator<(const MarkerId& rhs) const
  {
    return std::tie(box, lNum, con, srcs)
           < std::tie(rhs.box, rhs.lNum, rhs.con, rhs.srcs);
  }
};
}  // namespace drt
