// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2019-2025, The OpenROAD Authors

#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <ostream>
#include <set>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#include "db_sta/SpefWriter.hh"
#include "db_sta/dbNetwork.hh"
#include "db_sta/dbSta.hh"
#include "est/ParasiticsService.h"
#include "est/SteinerTree.h"
#include "grt/GRoute.h"
#include "grt/GlobalRouter.h"
#include "odb/db.h"
#include "odb/geom.h"
#include "sta/ArcDelayCalc.hh"
#include "sta/Hash.hh"
#include "sta/MinMax.hh"
#include "sta/NetworkClass.hh"
#include "sta/Parasitics.hh"
#include "sta/ParasiticsClass.hh"
#include "sta/Path.hh"
#include "sta/Scene.hh"
#include "stt/SteinerTreeBuilder.h"
#include "utl/Logger.h"

namespace utl {
class ServiceRegistry;
}  // namespace utl

namespace est {

using SteinerPt = int;

class NetHash
{
 public:
  // Pointer hashing is nondeterministic across runs. Switch to
  // Network::id(net) when a Network handle is available here.
  size_t operator()(const sta::Net* net) const
  {
    return std::hash<const sta::Net*>()(net);
  }
};

enum class ParasiticsSrc
{
  kNone,
  kPlacement,
  kGlobalRouting,
  kDetailedRouting
};

struct ParasiticsResistance
{
  double h_res;
  double v_res;
};

struct ParasiticsCapacitance
{
  double h_cap;
  double v_cap;
};

class AbstractSteinerRenderer;
class OdbCallBack;

class EstimateParasitics : public sta::dbStaState, public ParasiticsService
{
 public:
  EstimateParasitics(utl::Logger* logger,
                     utl::ServiceRegistry* service_registry,
                     odb::dbDatabase* db,
                     sta::dbSta* sta,
                     stt::SteinerTreeBuilder* stt_builder,
                     grt::GlobalRouter* global_router);
  ~EstimateParasitics() override;

  void estimateAllGlobalRouteParasitics(int threads = 1) override;
  void updateGlobalRouteParasitics(
      const std::vector<std::pair<odb::dbNet*, grt::GRoute*>>& routes,
      int threads) override;
  void initSteinerRenderer(
      std::unique_ptr<est::AbstractSteinerRenderer> steiner_renderer);
  void setLayerRC(odb::dbTechLayer* layer,
                  const sta::Scene* corner,
                  double res,
                  double cap);
  void layerRC(odb::dbTechLayer* layer,
               const sta::Scene* corner,
               // Return values.
               double& res,
               double& cap) const;
  void layerRC(odb::dbTechLayer* layer,
               double& res,
               double& cap) const override;
  // A null tech in the setters below writes the default values used by
  // chips whose technology has no specific values.
  void addClkLayer(odb::dbTech* tech, odb::dbTechLayer* layer);
  void addSignalLayer(odb::dbTech* tech, odb::dbTechLayer* layer);
  void clearClkLayers(odb::dbTech* tech);
  void clearSignalLayers(odb::dbTech* tech);
  void sortClkAndSignalLayers();
  // Set the resistance and capacitance used for horizontal parasitics on signal
  // nets.
  void setHWireSignalRC(odb::dbTech* tech,
                        const sta::Scene* scene,
                        double res,   // ohms/meter
                        double cap);  // farads/meter
  // Set the resistance and capacitance used for vertical wires parasitics on
  // signal nets.
  void setVWireSignalRC(odb::dbTech* tech,
                        const sta::Scene* scene,
                        double res,   // ohms/meter
                        double cap);  // farads/meter
  // Set the resistance and capacitance used for parasitics on clock nets.
  void setHWireClkRC(odb::dbTech* tech,
                     const sta::Scene* scene,
                     double res,
                     double cap);  // farads/meter
  // Set the resistance and capacitance used for parasitics on clock nets.
  void setVWireClkRC(odb::dbTech* tech,
                     const sta::Scene* scene,
                     double res,
                     double cap);  // farads/meter
  // ohms/meter, farads/meter
  void wireSignalRC(const sta::Scene* scene,
                    // Return values.
                    double& res,
                    double& cap) const;
  double wireSignalResistance(const sta::Scene* scene) const;
  double wireSignalHResistance(const sta::Scene* scene) const;
  double wireSignalVResistance(const sta::Scene* scene) const;
  double wireClkResistance(const sta::Scene* scene) const;
  double wireClkHResistance(const sta::Scene* scene) const;
  double wireClkVResistance(const sta::Scene* scene) const;
  // farads/meter
  double wireSignalCapacitance(const sta::Scene* scene) const;
  double wireSignalHCapacitance(const sta::Scene* scene) const;
  double wireSignalVCapacitance(const sta::Scene* scene) const;
  double wireClkCapacitance(const sta::Scene* scene) const;
  double wireClkHCapacitance(const sta::Scene* scene) const;
  double wireClkVCapacitance(const sta::Scene* scene) const;
  void estimateParasitics(ParasiticsSrc src);
  void estimateParasitics(ParasiticsSrc src,
                          std::map<sta::Scene*, std::ostream*>& spef_streams);
  // The parasitics the design has: global routes when it has them, else
  // placement; kNone once a SPEF has been read. An unplaced design, a
  // congested route and a placement without wire RC are errors.
  ParasiticsSrc designParasiticsSrc();
  // Whether global routes can estimate parasitics. Routes rebuilt from
  // detailed_route guides cannot: they are not usable global routes.
  bool canEstimateFromGlobalRoutes();
  // Reject a source the design cannot estimate from, before any state
  // changes, so a caught error leaves the parasitics as they were.
  void checkParasiticsSrc(ParasiticsSrc src);
  // read_spef annotated the parasitics; designParasiticsSrc and incremental
  // parasitics updates leave them.
  void spefRead()
  {
    spef_read_ = true;
    parasitics_src_ = ParasiticsSrc::kNone;
    parasitics_invalid_.clear();
    observer_estimated_nets_.clear();
    deferred_ideal_clock_nets_.clear();
  }
  // Where the parasitics came from: spef, placement, global_routing or none.
  const char* parasiticsSource() const;
  void estimateWireParasitics(sta::SpefWriter* spef_writer = nullptr);
  void estimateWireParasitic(const sta::Net* net,
                             sta::SpefWriter* spef_writer = nullptr);
  // arc_delay_calc reduces the parasitics; nullptr uses the STA's.
  void estimateWireParasitic(const sta::Pin* drvr_pin,
                             const sta::Net* net,
                             sta::SpefWriter* spef_writer = nullptr,
                             sta::ArcDelayCalc* arc_delay_calc = nullptr);
  // is_clk uses the clock layer RC instead of the signal layer's.
  void makeWireParasitic(sta::Net* net,
                         sta::Pin* drvr_pin,
                         sta::Pin* load_pin,
                         double wire_length,  // meters
                         const sta::Scene* corner,
                         bool is_clk = false);
  bool haveEstimatedParasitics() const;
  void parasiticsInvalid(const sta::Net* net);
  void parasiticsInvalid(const odb::dbNet* net);
  void parasiticsInvalidForMasterSwap(const odb::dbNet* net);
  bool canDeferGrtUpdates() const;
  bool isDeferringGrtUpdates() const { return defer_grt_updates_; }
  bool hasDeferredGrtUpdate(const sta::Net* net) const;
  void eraseParasitics(const sta::Net* net);
  bool parasiticsValid() const;

  ParasiticsSrc getParasiticsSrc() { return parasitics_src_; }
  void setParasiticsSrc(ParasiticsSrc src);

  bool isIncrementalParasiticsEnabled() const
  {
    return incremental_parasitics_enabled_;
  }
  void setIncrementalParasiticsEnabled(bool enabled)
  {
    incremental_parasitics_enabled_ = enabled;
  }

  void removeNetFromParasiticsInvalid(sta::Net* net)
  {
    parasitics_invalid_.erase(net);
    observer_estimated_nets_.erase(net);
    deferred_ideal_clock_nets_.erase(net);
    deferred_grt_nets_.erase(net);
    deferred_grt_stale_routes_.erase(net);
  }

  bool hasParasiticsInvalid() const { return !parasitics_invalid_.empty(); }

  // Functions to estimate RC from global routing results
  void estimateGlobalRouteRC(sta::SpefWriter* spef_writer = nullptr);
  void estimateGlobalRouteRC(odb::dbNet* db_net);
  void estimateGlobalRouteParasitics(odb::dbNet* net, grt::GRoute& route);
  void estimateRoutesInParallel(
      const std::vector<std::pair<odb::dbNet*, grt::GRoute*>>& work,
      int threads,
      bool partial,
      bool full_chip);
  // Make parasitic placeholders so worker threads only look up existing
  // sta::Parasitics entries (which are not locked). When full_chip is true,
  // populate every driver pin (plus driverless nets in work); otherwise
  // populate only the nets in work and all of their driver pins.
  void ensureParasiticsForThreads(
      const std::vector<std::pair<odb::dbNet*, grt::GRoute*>>& work = {},
      bool full_chip = true);
  void clearParasitics();

  ////////////////////////////////////////////////////////////////
  // Returns nullptr if net has less than 2 pins or any pin is not placed.
  SteinerTree* makeSteinerTree(odb::Point drvr_location,
                               const std::vector<odb::Point>& sink_locations);
  SteinerTree* makeSteinerTree(const sta::Pin* drvr_pin);
  // Pre-build shared Steiner LUTs so worker threads can call makeSteinerTree().
  void prepareForThreads();
  void updateParasitics();
  // Updates pin access deferred by incremental global routing, reroutes the
  // nets whose access points changed and invalidates their parasitics.
  void finishIncrementalRoutes();
  // Returns true if the net's wire parasitics were estimated or updated.
  bool ensureWireParasitic(const sta::Pin* drvr_pin);
  bool ensureWireParasitic(const sta::Pin* drvr_pin, const sta::Net* net);
  // Pure check that returns true when drvr_pin has valid wire parasitics
  // and ensureWireParasitic(drvr_pin, net) would do nothing.
  bool hasValidWireParasitic(const sta::Pin* drvr_pin,
                             const sta::Net* net) const;
  void highlightSteiner(const sta::Pin* drvr);

  sta::dbNetwork* getDbNetwork() { return db_network_; }
  odb::dbBlock* getBlock() { return block_; }
  grt::GlobalRouter* getGlobalRouter() { return global_router_; }
  grt::IncrementalGRoute* getIncrementalGRT() { return incr_groute_; }
  void setIncrementalGRT(grt::IncrementalGRoute* incr_groute)
  {
    incr_groute_ = incr_groute;
  }
  void setDbCbkOwner(odb::dbBlock* block);
  void removeDbCbkOwner();

  void initBlock();
  void initChip(odb::dbChip* chip);

  utl::Logger* getLogger() { return logger_; }

  ////////////////////////////////////////////////////////////////
  // Profiling-related methods and attributes

  // updateParasitics() for an observer, such as the repair setup profiler,
  // that reads timing in the middle of a repair step.  The nets it estimates
  // stay in pendingNetCount() until the next updateParasitics().
  void updateParasiticsForObserver();
  // The nets the next updateParasitics() would estimate had no observer
  // updated the parasitics early: the invalid nets plus the nets
  // updateParasiticsForObserver() estimated since the last
  // updateParasitics().
  size_t pendingNetCount() const;

 private:
  friend class IncrementalParasiticsGuard;

  // The nets updateParasiticsForObserver() estimated since the last
  // updateParasitics().
  std::unordered_set<const sta::Net*, NetHash> observer_estimated_nets_;

  // Wire RC values and layers of one technology, indexed by corner->index()
  struct WireRC
  {
    std::vector<odb::dbTechLayer*> signal_layers;
    std::vector<odb::dbTechLayer*> clk_layers;
    std::vector<ParasiticsResistance> signal_res;   // ohms/meter
    std::vector<ParasiticsCapacitance> signal_cap;  // Farads/meter
    std::vector<ParasiticsResistance> clk_res;      // ohms/meter
    std::vector<ParasiticsCapacitance> clk_cap;     // Farads/meter
  };

  odb::dbTech* currentTech() const;
  WireRC& wireRC(odb::dbTech* tech) { return wire_rc_[tech]; }
  // Resolve one WireRC category for the current technology; a category left
  // unset for a tech falls back to the defaults (nullptr entry) independently.
  template <typename T>
  const std::vector<T>& resolveWireRC(std::vector<T> WireRC::* category) const;

  // Cap Steiner RC estimation on ideal clock nets to avoid excessive runtime
  // on very large ungated pre-CTS clock trunks (measured by dbNet term count,
  // including the driver).
  static constexpr uint32_t kMaxIdealClockTermCount = 2000;

  void setDeferIdealClockParasitics(bool defer)
  {
    defer_ideal_clock_parasitics_ = defer;
  }
  void setDeferGrtUpdates(bool defer);
  std::vector<const sta::Net*> flushDeferredGrtUpdates();
  bool hasValidDeferredGrtRoute(const sta::Net* net) const;
  void updateParasiticsImpl(std::vector<const sta::Net*>* updated_nets);
  bool isSkipPin(const sta::Pin* pin, bool skip_all_ideal_clocks = false) const;
  bool hasIdealClocks(const sta::Mode* mode) const;
  bool hasIdealClocks() const;
  bool isSkipNet(const sta::Net* net, bool skip_all_ideal_clocks = false) const;
  void updatePlacementParasitics();
  void updateRoutedParasitics();
  void estimateWireParasiticSteiner(const sta::Pin* drvr_pin,
                                    const sta::Net* net,
                                    sta::SpefWriter* spef_writer,
                                    sta::ArcDelayCalc* arc_delay_calc);
  void makePadParasitic(const sta::Net* net,
                        sta::SpefWriter* spef_writer,
                        sta::ArcDelayCalc* arc_delay_calc);
  bool isPadNet(const sta::Net* net) const;
  bool isPadPin(const sta::Pin* pin) const;
  bool isPad(const sta::Instance* inst) const;
  odb::dbTechLayer* getPinLayer(const sta::Pin* pin);
  double computeAverageCutResistance(sta::Scene* scene);
  // Connect the pins at a Steiner point to `node`, collapsing any multi-layer
  // via stack into a single equivalent series resistor.
  void parasiticNodeConnectPins(sta::Parasitics* parasitics,
                                sta::Parasitic* parasitic,
                                sta::ParasiticNode* node,
                                SteinerTree* tree,
                                SteinerPt pt,
                                size_t& resistor_id,
                                sta::Scene* scene,
                                std::set<const sta::Pin*>& connected_pins,
                                bool is_clk);
  // Insert equivalent via resistance between `pin_layer` and `tree_layer`,
  // summing all intermediate cut resistances into one series resistor.
  void insertViaResistances(odb::dbTechLayer* pin_layer,
                            odb::dbTechLayer* tree_layer,
                            sta::Parasitics* parasitics,
                            sta::Parasitic* parasitic,
                            sta::ParasiticNode* pin_node,
                            sta::ParasiticNode* node,
                            size_t& resistor_id,
                            sta::Scene* corner);
  void net2Pins(const sta::Net* net,
                const sta::Pin*& pin1,
                const sta::Pin*& pin2) const;
  double dbuToMeters(int dist) const;

  utl::Logger* logger_ = nullptr;
  utl::ServiceRegistry* service_registry_ = nullptr;
  stt::SteinerTreeBuilder* stt_builder_ = nullptr;
  grt::GlobalRouter* global_router_ = nullptr;
  grt::IncrementalGRoute* incr_groute_ = nullptr;
  sta::dbNetwork* db_network_ = nullptr;
  odb::dbDatabase* db_ = nullptr;
  odb::dbBlock* block_ = nullptr;
  std::unique_ptr<OdbCallBack> db_cbk_;

  // Layer RC per wire length indexed by layer number, then corner->index()
  std::vector<std::vector<double>> layer_res_;  // ohms/meter
  std::vector<std::vector<double>> layer_cap_;  // Farads/meter
  // Wire RC per technology; the nullptr entry holds the defaults used by
  // chips whose technology has no specific values
  std::unordered_map<odb::dbTech*, WireRC> wire_rc_;

  ParasiticsSrc parasitics_src_ = ParasiticsSrc::kNone;
  bool spef_read_ = false;

  std::unordered_set<const sta::Net*, NetHash> parasitics_invalid_;
  // Ideal clock nets invalidated during an IncrementalParasiticsGuard; deferred
  // past intermediate updateParasitics() calls and re-estimated once on guard
  // exit so mid-pass optimizations avoid redundant Steiner/RC rebuilds.
  std::unordered_set<const sta::Net*, NetHash> deferred_ideal_clock_nets_;
  std::unordered_set<const sta::Net*, NetHash> deferred_grt_nets_;
  std::unordered_set<const sta::Net*, NetHash> deferred_grt_stale_routes_;

  std::unique_ptr<AbstractSteinerRenderer> steiner_renderer_;

  int dbu_ = 0;

  bool incremental_parasitics_enabled_ = false;
  bool defer_grt_updates_ = false;
  bool defer_ideal_clock_parasitics_ = false;

  // constants
  const sta::MinMax* min_ = sta::MinMax::min();
  const sta::MinMax* max_ = sta::MinMax::max();
};

enum class GrtUpdateMode
{
  kImmediate,
  kDeferred,
};

class IncrementalParasiticsGuard
{
 public:
  explicit IncrementalParasiticsGuard(
      est::EstimateParasitics* estimate_parasitics);
  IncrementalParasiticsGuard(est::EstimateParasitics* estimate_parasitics,
                             GrtUpdateMode grt_update_mode);
  ~IncrementalParasiticsGuard();

  // calls estimate_parasitics_->updateParasitics()
  void update();
  // End deferred GRT mode, run one batched incremental route + RC refresh,
  // and return the refreshed nets so callers can recheck them under GRT RC.
  std::vector<const sta::Net*> flushDeferredGrtUpdates();

 private:
  est::EstimateParasitics* estimate_parasitics_;
  bool need_unregister_;
};

}  // namespace est
