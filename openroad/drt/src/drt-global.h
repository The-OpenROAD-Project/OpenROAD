// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2019-2025, The OpenROAD Authors

#pragma once

#include <cstdint>
#include <iostream>
#include <limits>
#include <memory>
#include <optional>
#include <set>
#include <string>
#include <vector>

#include "db/obj/frMarker.h"
#include "frBaseTypes.h"

namespace odb {
class Point;
class Rect;
}  // namespace odb

namespace drt {

struct RouterConfiguration
{
  std::string DBPROCESSNODE;
  std::string OUT_MAZE_FILE;
  std::string DRC_RPT_FILE;
  int DRC_RPT_ITER_STEP = 0;  // 0 means disabled
  std::string GUIDE_REPORT_FILE;

  // to be removed
  int OR_SEED = -1;
  double OR_K = 0;

  int MAX_THREADS = 1;
  int BATCHSIZE = 1024;
  int BATCHSIZETA = 8;
  // The margins around a worker's route box: the context it loads (ext box)
  // and the markers it owns (DRC box). These are the largest over the layers.
  int MTSAFEDIST = 2000;
  int DRCSAFEDIST = 500;
  // The same margins for each layer, by layer number. Empty until the tech is
  // read; every layer then uses the two values above.
  std::vector<int> LAYER_MTSAFEDIST;
  std::vector<int> LAYER_DRCSAFEDIST;
  int getExtDist(const int layer_num) const
  {
    return LAYER_MTSAFEDIST.empty() ? MTSAFEDIST
                                    : LAYER_MTSAFEDIST.at(layer_num);
  }
  int getDrcDist(const int layer_num) const
  {
    return LAYER_DRCSAFEDIST.empty() ? DRCSAFEDIST
                                     : LAYER_DRCSAFEDIST.at(layer_num);
  }
  int VERBOSE = 1;
  int BOTTOM_ROUTING_LAYER = 2;
  int TOP_ROUTING_LAYER = std::numeric_limits<int>::max();
  bool ALLOW_PIN_AS_FEEDTHROUGH = true;
  bool USENONPREFTRACKS = true;
  bool USEMINSPACING_OBS = true;
  bool ENABLE_BOUNDARY_MAR_FIX = true;
  bool ENABLE_VIA_GEN = true;
  bool CLEAN_PATCHES = false;
  bool DO_PA = true;
  bool SINGLE_STEP_DR = false;
  bool SAVE_GUIDE_UPDATES = false;

  std::string VIAINPIN_BOTTOMLAYER_NAME;
  std::string VIAINPIN_TOPLAYER_NAME;
  frLayerNum VIAINPIN_BOTTOMLAYERNUM = std::numeric_limits<frLayerNum>::max();
  frLayerNum VIAINPIN_TOPLAYERNUM = std::numeric_limits<frLayerNum>::max();

  std::string VIA_ACCESS_LAYER_NAME;
  frLayerNum VIA_ACCESS_LAYERNUM = 2;

  int MINNUMACCESSPOINT_MACROCELLPIN = 3;
  int MINNUMACCESSPOINT_STDCELLPIN = 3;
  int ACCESS_PATTERN_END_ITERATION_NUM = 10;
  float CONGESTION_THRESHOLD = 0.4;
  int MAX_CLIPSIZE_INCREASE = 18;

  int END_ITERATION = 80;

  // When the loaded design already has DRC markers, detailed routing imports
  // them and resumes from this iteration instead of iteration 0 (skipping the
  // initial full rip-up passes that are not useful when re-routing violations).
  int REROUTE_VIOLATIONS_START_ITER = 3;

  int NDR_NETS_RIPUP_HARDINESS = 3;  // max ripup avoids
  int CLOCK_NETS_TRUNK_RIPUP_HARDINESS = 100;
  int CLOCK_NETS_LEAF_RIPUP_HARDINESS = 10;
  bool AUTO_TAPER_NDR_NETS = true;
  int TAPERBOX_RADIUS = 3;
  int NDR_NETS_ABS_PRIORITY = 2;
  int CLOCK_NETS_ABS_PRIORITY = 4;

  frUInt4 TAPINCOST = 4;
  frUInt4 TAALIGNCOST = 4;
  frUInt4 TADRCCOST = 32;
  float TASHAPEBLOATWIDTH = 1.5;

  frUInt4 VIACOST = 4;
  // new cost used
  frUInt4 GRIDCOST = 2;
  // Multiplier applied to GRIDCOST on non-preferred-direction edges when
  // routing a watermark net.  Higher values more strongly suppress
  // wrong-way jogs, tightening the "limit way" watermark constraint.  At the
  // default a wrong-way edge costs 200 per unit length: above the shape and
  // marker costs of the early search iterations, so the router avoids
  // wrong-way jogs on tagged nets in the first place, and below the 256 to
  // 512 per unit those costs reach in the last iterations, so any violation
  // left on a tagged net is still repaired ahead of the mark.
  float WATERMARK_WRONGWAY_MULT = 100.0f;
  frUInt4 ROUTESHAPECOST = 8;
  frUInt4 MARKERCOST = 32;
  frUInt4 MARKERBLOATWIDTH = 1;  // unused
  frUInt4 BLOCKCOST = 32;
  frUInt4 GUIDECOST = 1;      // disabled change getNextPathCost to enable
  float SHAPEBLOATWIDTH = 3;  // unused

  std::string REPAIR_PDN_LAYER_NAME;
  frLayerNum REPAIR_PDN_LAYER_NUM = -1;
  frLayerNum GC_IGNORE_PDN_LAYER_NUM = -1;

  // unidirectional layers (stored as layer names)
  std::set<std::string> unidirectional_layer_names_;

  template <class Archive>
  void serialize(Archive& ar, unsigned int version);
};

constexpr int DIRBITSIZE = 3;
constexpr int WAVEFRONTBUFFERSIZE = 2;
constexpr int WAVEFRONTBITSIZE = (WAVEFRONTBUFFERSIZE * DIRBITSIZE);
constexpr int WAVEFRONTBUFFERHIGHMASK
    = (111 << ((WAVEFRONTBUFFERSIZE - 1) * DIRBITSIZE));

constexpr int LARGE_NET_FANOUT_THRESHOLD = 100;

class drConnFig;
class drNet;
class frBPin;
class frBTerm;
class frBlock;
class frBlockObject;
class frConnFig;
class frGuide;
class frInst;
class frInstTerm;
class frMPin;
class frMTerm;
class frMaster;
class frNet;
class frPathSeg;
class frPin;
class frPolygon;
class frRect;
class frShape;
class frTerm;
class frViaDef;

// These need to be in the fr namespace to support argument-dependent
// lookup
std::ostream& operator<<(std::ostream& os, const frViaDef& viaDefIn);
std::ostream& operator<<(std::ostream& os, const frBlock& blockIn);
std::ostream& operator<<(std::ostream& os, const frInst& instIn);
std::ostream& operator<<(std::ostream& os, const frInstTerm& instTermIn);
std::ostream& operator<<(std::ostream& os, const frBTerm& termIn);
std::ostream& operator<<(std::ostream& os, const frMTerm& termIn);
std::ostream& operator<<(std::ostream& os, const frMPin& pinIn);
std::ostream& operator<<(std::ostream& os, const frBPin& pinIn);
std::ostream& operator<<(std::ostream& os, const frRect& pinFig);
std::ostream& operator<<(std::ostream& os, const frPolygon& pinFig);
std::ostream& operator<<(std::ostream& os, const drConnFig& fig);
std::ostream& operator<<(std::ostream& os, const frShape& fig);
std::ostream& operator<<(std::ostream& os, const frConnFig& fig);
std::ostream& operator<<(std::ostream& os, const frPathSeg& p);
std::ostream& operator<<(std::ostream& os, const frGuide& p);
std::ostream& operator<<(std::ostream& os, const frBlockObject& fig);
std::ostream& operator<<(std::ostream& os, const frNet& n);
std::ostream& operator<<(std::ostream& os, const drNet& n);
std::ostream& operator<<(std::ostream& os, const frMarker& m);

using utl::format_as;

}  // namespace drt
