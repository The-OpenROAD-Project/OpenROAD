// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2020-2025, The OpenROAD Authors

#pragma once

#include <map>
#include <memory>
#include <optional>
#include <string>
#include <vector>

#include "odb/PtrSetMap.h"
#include "odb/db.h"
#include "odb/dbBlockCallBackObj.h"

namespace odb {
class dbDatabase;
class Point;
class dbNet;
class dbTechLayer;
}  // namespace odb

namespace sta {
class dbSta;
class Scene;
}  // namespace sta
namespace utl {
class Logger;
}
namespace est {
class EstimateParasitics;
}
namespace dpl {
class Opendp;
}
namespace web {
class HeatMapSourceRegistration;
using HeatMapSourceHandle = std::shared_ptr<HeatMapSourceRegistration>;
}  // namespace web

namespace psm {
class IRDropDataSource;
class IRSolver;
class IRNetwork;

enum class GeneratedSourceType
{
  kFull,
  kStraps,
  kBumps
};

class PDNSim : public odb::dbBlockCallBackObj
{
 public:
  struct GeneratedSourceSettings
  {
    // Bumps
    int bump_dx = 140;
    int bump_dy = 140;
    int bump_size = 70;
    int bump_interval = 3;

    // Straps
    int strap_track_pitch = 10;

    // Source resistance
    float resistance = 0.0;  // Ohms
  };

  using IRDropByPoint = std::map<odb::Point, double>;
  using IRDropByLayer = odb::PtrMap<odb::dbTechLayer, IRDropByPoint>;

  PDNSim(utl::Logger* logger,
         odb::dbDatabase* db,
         sta::dbSta* sta,
         est::EstimateParasitics* estimate_parasitics,
         dpl::Opendp* opendp);
  ~PDNSim() override;

  void setNetVoltage(odb::dbNet* net, sta::Scene* corner, double voltage);
  void setInterchipResistance(sta::Scene* scene, double resistance);
  void setInstPower(odb::dbInst* inst, sta::Scene* corner, float power);
  void analyzePowerGrid(odb::dbNet* net,
                        sta::Scene* corner,
                        GeneratedSourceType source_type,
                        const std::string& voltage_file,
                        bool use_prev_solution,
                        bool enable_em,
                        const std::string& em_file,
                        const std::string& error_file,
                        const std::string& voltage_source_file);
  void writeSpiceNetwork(odb::dbNet* net,
                         sta::Scene* corner,
                         GeneratedSourceType source_type,
                         const std::string& spice_file,
                         const std::string& voltage_source_file);
  void getIRDropForLayer(odb::dbNet* net,
                         sta::Scene* corner,
                         odb::dbTechLayer* layer,
                         IRDropByPoint& ir_drop) const;
  bool checkConnectivity(odb::dbNet* net,
                         bool floorplanning,
                         const std::string& error_file,
                         bool require_bterm);
  void setDebugGui(bool enable);

  void clearSolvers();
  void clearSolutions(sta::Scene* corner);

  void setGeneratedSourceSettings(const GeneratedSourceSettings& settings);

  // from dbBlockCallBackObj
  void inDbInstDestroy(odb::dbInst*) override;
  void inDbInstPlacementStatusBefore(odb::dbInst*,
                                     const odb::dbPlacementStatus&) override;
  void inDbInstSwapMasterAfter(odb::dbInst*) override;
  void inDbPostMoveInst(odb::dbInst*) override;
  void inDbITermPostConnect(odb::dbITerm*) override;
  void inDbITermPostDisconnect(odb::dbITerm*, odb::dbNet*) override;
  void inDbNetDestroy(odb::dbNet*) override;
  void inDbBTermPostConnect(odb::dbBTerm*) override;
  void inDbBTermPostDisConnect(odb::dbBTerm*, odb::dbNet*) override;
  void inDbBPinCreate(odb::dbBPin*) override;
  void inDbBPinAddBox(odb::dbBox*) override;
  void inDbBPinRemoveBox(odb::dbBox*) override;
  void inDbBPinDestroy(odb::dbBPin*) override;
  void inDbBPinPlacementStatusBefore(odb::dbBPin*,
                                     const odb::dbPlacementStatus&) override;
  void inDbSWireAddSBox(odb::dbSBox*) override;
  void inDbSWireRemoveSBox(odb::dbSBox*) override;
  void inDbSWirePostDestroySBoxes(odb::dbSWire*) override;
  void inDbFillCreate(odb::dbFill*) override;
  void inDbObstructionCreate(odb::dbObstruction*) override;
  void inDbObstructionDestroy(odb::dbObstruction*) override;
  void inDbWireDestroy(odb::dbWire*) override;
  void inDbWirePostModify(odb::dbWire*) override;
  void inDbWirePostAttach(odb::dbWire*) override;
  void inDbWirePostDetach(odb::dbWire*, odb::dbNet*) override;
  void inDbWirePostAppend(odb::dbWire*, odb::dbWire*) override;

  void getIRDropForLayer(odb::dbNet* net,
                         odb::dbTechLayer* layer,
                         IRDropByPoint& ir_drop) const;

  // Functions of decap cells
  void addDecapMaster(odb::dbMaster* decap_master, double decap_cap);
  void insertDecapCells(double target, const char* net_name);

  odb::dbNet* getLastAnalyzedNet() const { return last_net_; }
  sta::Scene* getLastAnalyzedCorner() const { return last_corner_; }

 private:
  // Functions of decap cells
  odb::dbTechLayer* getLowestLayer(odb::dbNet* db_net);
  odb::dbNet* findPowerNet(const char* net_name);
  odb::dbChipNet* findChipNet(odb::dbNet* local_net) const;
  std::unique_ptr<IRSolver> makeAssemblySolver(odb::dbChipNet* net,
                                               sta::Scene* scene);

  void checkAssemblyConnectivity(IRNetwork& network,
                                 bool floorplanning,
                                 bool require_bterm,
                                 const std::string& error_file);

  IRSolver* getIRSolver(odb::dbNet* net, bool floorplanning);
  void invalidateITerm(odb::dbITerm* iterm, odb::dbNet* net);

  odb::dbDatabase* db_ = nullptr;
  sta::dbSta* sta_ = nullptr;
  est::EstimateParasitics* estimate_parasitics_ = nullptr;
  dpl::Opendp* opendp_ = nullptr;
  utl::Logger* logger_ = nullptr;

  web::HeatMapSourceHandle heatmap_source_;

  bool debug_gui_enabled_ = false;

  GeneratedSourceSettings generated_source_settings_;
  std::map<sta::Scene*, double> interchip_resistances_;
  odb::PtrMap<odb::dbNet, std::unique_ptr<IRSolver>> solvers_;
  odb::PtrMap<odb::dbChipNet, std::map<sta::Scene*, std::unique_ptr<IRSolver>>>
      assembly_solvers_;
  odb::PtrMap<odb::dbNet, std::map<sta::Scene*, double>> user_voltages_;
  odb::PtrMap<odb::dbInst, std::map<sta::Scene*, float>> user_powers_;

  odb::dbNet* last_net_ = nullptr;
  sta::Scene* last_corner_ = nullptr;
};
}  // namespace psm
