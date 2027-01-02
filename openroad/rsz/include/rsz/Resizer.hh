// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2019-2025, The OpenROAD Authors

#pragma once

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <functional>
#include <limits>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <string>
#include <tuple>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#include "db_sta/SpefWriter.hh"
#include "db_sta/dbNetwork.hh"
#include "db_sta/dbSta.hh"
#include "dpl/Opendp.h"
#include "est/EstimateParasitics.h"
#include "est/SteinerTree.h"
#include "grt/GlobalRouter.h"
#include "odb/PtrSetMap.h"
#include "odb/db.h"
#include "odb/dbObject.h"
#include "odb/dbTypes.h"
#include "odb/geom.h"
#include "rsz/OdbCallBack.hh"
#include "rsz/PlacementDensityGrid.hh"
#include "sta/ArcDelayCalc.hh"
#include "sta/Delay.hh"
#include "sta/Graph.hh"
#include "sta/GraphClass.hh"
#include "sta/Hash.hh"
#include "sta/Liberty.hh"
#include "sta/LibertyClass.hh"
#include "sta/MinMax.hh"
#include "sta/Mode.hh"
#include "sta/NetworkClass.hh"
#include "sta/Parasitics.hh"
#include "sta/ParasiticsClass.hh"
#include "sta/Path.hh"
#include "sta/TimingArc.hh"
#include "sta/TimingModel.hh"
#include "sta/Transition.hh"
#include "stt/SteinerTreeBuilder.h"
#include "utl/Logger.h"

namespace rsz {
class SetupLegacyBase;
struct UnbufferSlackParams;
}  // namespace rsz

namespace rsz {

// Buffer use classification
enum class BufferUse
{
  DATA,
  CLOCK
};

using LibertyPortTuple = std::tuple<sta::LibertyPort*, sta::LibertyPort*>;
using InstanceTuple = std::tuple<sta::Instance*, sta::Instance*>;
using InputSlews = std::array<sta::Slew, sta::RiseFall::index_count>;

using SteinerPt = int;

class BufferedNet;
using BufferedNetPtr = std::shared_ptr<BufferedNet>;

using PinPtr = const sta::Pin*;
using PinVector = std::vector<PinPtr>;

class RecoverPower;
class RepairDesign;
class RepairHold;
class Rebuffer;
class ResizerObserver;
class ConcreteSwapArithModules;
class RegisterOdbCallbackGuard;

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

using CellTargetLoadMap = std::map<sta::LibertyCell*, float>;
using TgtSlews = std::array<sta::Slew, sta::RiseFall::index_count>;

enum class MoveType : uint8_t
{
  kBuffer,
  kClone,
  kSizeUp,
  kSizeUpMatch,
  kSizeDownFanout,
  kSwapPins,
  kVtSwap,
  kUnbuffer,
  kSplitLoad,
  kReroute,
  kBufferToInverters,
  kDecompose,
  kCount
};

// How long repair_timing -setup keeps working once WNS and TNS converge.
// Only PARALLEL_EVAL reads it: low skips the WNS tail, medium stalls the
// batches and the tail sooner, and high runs the full tail.
enum class RepairEffort : uint8_t
{
  kLow,
  kMedium,
  kHigh
};

// Voltage Threshold (VT) category identifier
struct VTCategory
{
  // vt_index of a cell without IMPLANT obstructions.  Such a cell has no
  // identified VT: it forms no VT category and is no VT swap candidate.
  static constexpr int kUnclassifiedVtIndex = 0;

  int vt_index;
  std::string vt_name;

  bool isClassified() const { return vt_index != kUnclassifiedVtIndex; }

  // Enable use as map key
  bool operator<(const VTCategory& other) const
  {
    if (vt_index != other.vt_index) {
      return vt_index < other.vt_index;
    }
    return vt_name < other.vt_name;
  }
  bool operator==(const VTCategory& other) const
  {
    return (vt_index == other.vt_index && vt_name == other.vt_name);
  }
  bool operator!=(const VTCategory& other) const { return !(*this == other); }
};

// repair_power: instances of these cells may be at most max_percent of the
// logic cells.
struct VtBudget
{
  sta::LibertyCellSeq cells;
  float max_percent{100.0f};
};

// Leakage statistics for cells in a single VT category
struct VTLeakageStats
{
  int cell_count = 0;
  float total_leakage = 0.0f;

  float get_average_leakage() const
  {
    return cell_count > 0 ? total_leakage / cell_count : 0.0f;
  }

  void add_cell_leakage(std::optional<float> cell_leak)
  {
    cell_count++;
    if (cell_leak.has_value()) {
      total_leakage += *cell_leak;
    }
  }
};

struct VTMasterUsage
{
  int count = 0;
  double leakage = 0;  // Watts
};

// Instance count, area (DBU^2) and leakage of the cells in one VT category
struct VTUsage
{
  std::string vt_name;
  int count = 0;
  int64_t area = 0;
  double leakage = 0;  // Watts
  odb::PtrMap<odb::dbMaster, VTMasterUsage> masters;
};

// Complete analysis data for a library
struct LibraryAnalysisData
{
  // VT category leakage analysis
  std::map<VTCategory, VTLeakageStats> vt_leakage_by_category;
  // Cell footprint distribution (footprint_name -> count)
  std::map<std::string, int> cells_by_footprint;
  // LEF site usage distribution (site -> count)
  odb::PtrMap<odb::dbSite, int> cells_by_site;
  // VT categories sorted by VT type for HVT/RVT/LVT/uLVT ordering
  std::vector<std::pair<VTCategory, VTLeakageStats>> sorted_vt_categories;
  // Number of VT categories of the buffers, dont_use ones included
  int vt_category_count_with_dont_use = 0;

  // Helper methods for common operations
  void sort_vt_categories()
  {
    sorted_vt_categories.clear();
    sorted_vt_categories.reserve(vt_leakage_by_category.size());
    for (const auto& vt_pair : vt_leakage_by_category) {
      sorted_vt_categories.emplace_back(vt_pair);
    }

    // Sort by average leakage (ascending order - least leaky to most leaky)
    std::ranges::sort(sorted_vt_categories, [](const auto& a, const auto& b) {
      return a.second.get_average_leakage() < b.second.get_average_leakage();
    });
  }
};

class OdbCallBack;

// Options for surgical hybrid row-height balancing.
struct BalanceRowUsageOptions
{
  // Per-site local utilization threshold (0..1) above which an overloaded bin
  // swaps movable cells to another base site with headroom.
  double target_utilization = 0.85;
  // Optional physical bin size in DBU (0 selects automatically from row cycle).
  int bin_size_dbu = 0;
  // Allow swapping to a higher-VT (lower-leakage) equivalent on the target
  // site when timing is active and setup slack permits.
  bool allow_higher_vt = true;
  bool verbose = false;
};

// Owns timing-driven netlist repair and its OpenDB/STA services.
class Resizer : public sta::dbStaState, public sta::dbNetworkObserver
{
 public:
  Resizer(utl::Logger* logger,
          odb::dbDatabase* db,
          sta::dbSta* sta,
          stt::SteinerTreeBuilder* stt_builder,
          grt::GlobalRouter* global_router,
          dpl::Opendp* opendp,
          est::EstimateParasitics* estimate_parasitics);
  ~Resizer() override;

  // Core area (meters).
  double coreArea() const;
  // 0.0 - 1.0 (100%) of core size.
  double utilization();
  // Maximum utilizable area (core area * utilization)
  double maxArea() const;
  // Area (meters^2) left under maxArea() once added_area is added to the
  // tracked design area; negative when that crosses it, nullopt without a
  // -max_utilization limit.
  std::optional<double> maxAreaHeadroom(double added_area) const;
  // Placement density of region, given in block (DBU) coordinates, counted
  // as the GUI's placement density heat map counts it, and the area in it
  // that no standard cell can use; see PlacementDensityGrid.  The bins are
  // the global router's gcells, so the density of a gcell is exact.  The
  // gcells are sized from the routing layers and their tracks, so until
  // make_tracks and set_routing_layers have made them, there is no density
  // and the call returns nothing, for the caller to do without.  The first
  // call builds the grid, which odb callbacks then keep current, so later
  // calls cost a walk over the bins the region covers.  The grid, and its
  // upkeep on every instance edit, stays until releasePlacementDensityGrid().
  std::optional<PlacementDensity> placementDensity(const odb::Rect& region);
  // Placement density of the gcell holding point, so exact, or nothing
  // without the routing layers and their tracks; see PlacementDensityGrid.
  std::optional<PlacementDensity> placementDensity(const odb::Point& point);
  // The grid that placementDensity() queries, brought up to date, or null
  // without the routing layers and their tracks.  Its queries are const and
  // only read, so the threads of a parallel move scoring can make them at
  // once: get the grid before the scoring, and edit the db only after it.
  // The grid lives until releasePlacementDensityGrid() or a call once the db
  // holds another block.
  const PlacementDensityGrid* placementDensityGrid();
  // Drops the grid placementDensity() builds, which stops its callbacks and
  // frees its memory; the next call builds it afresh.  A pass that queries
  // the density calls this when it is done, so that later steps, such as
  // detailed placement, CTS, and filler placement, do not keep the grid
  // current.
  void releasePlacementDensityGrid();
  // Reports the placement density of region, as placementDensity() counts
  // it, from a grid built for the report alone.  Backs
  // report_placement_density.
  void reportPlacementDensity(const odb::Rect& region);
  sta::dbSta* sta() const { return sta_; }
  const sta::MinMax* maxAnalysisMode() const { return max_; }
  const sta::StaState* staState() const { return this; }
  utl::Logger* logger() const { return logger_; }
  sta::Network* network() const { return network_; }
  sta::Graph* graph() const { return graph_; }
  sta::dbNetwork* dbNetwork() const { return db_network_; }
  odb::dbBlock* block() const { return block_; }
  dpl::Opendp* opendp() const { return opendp_; }
  grt::GlobalRouter* globalRouter() const { return global_router_; }
  est::EstimateParasitics* estimateParasitics() const
  {
    return estimate_parasitics_;
  }
  bool& matchCellFootprint() { return match_cell_footprint_; }
  // Group `repair_timing -path_group` restricts optimization to, empty when
  // every group is repaired.  Set only for one repair_timing run.
  const std::string& pathGroup() const { return path_group_; }
  // Validates a -path_group name, defining the matching OpenSTA group_path
  // if the SDC has none.  Returns "" to repair every group.
  std::string resolvePathGroup(const char* path_group);
  Rebuffer& rebuffer() const { return *rebuffer_; }
  bool isRegister(sta::Vertex* vertex);

  sta::VertexSeq orderedLoadPinVertices();

  void setDontUse(sta::LibertyCell* cell, bool dont_use);
  void resetDontUse();
  bool dontUse(const sta::LibertyCell* cell);
  bool isLinkCell(sta::LibertyCell* cell) const;
  void reportDontUse() const;
  void setDontTouch(const sta::Instance* inst, bool dont_touch);
  bool dontTouch(const sta::Instance* inst) const;
  // A FIRM, LOCKED or COVER instance: its master must not change size.
  bool isFixed(const sta::Instance* inst) const;
  void setDontTouch(const sta::Net* net, bool dont_touch);
  bool dontTouch(const sta::Net* net) const;

  ///
  /// Wrapper for odb::dbNet::insertBufferAfterDriver().
  /// - This accepts STA objects instead of db objects.
  ///
  sta::Instance* insertBufferAfterDriver(sta::Net* net,
                                         sta::LibertyCell* buffer_cell,
                                         const odb::Point* loc = nullptr,
                                         const char* new_buf_base_name
                                         = kDefaultBufBaseName,
                                         const char* new_net_base_name
                                         = kDefaultNetBaseName,
                                         const odb::dbNameUniquifyType& uniquify
                                         = odb::dbNameUniquifyType::ALWAYS);
  odb::dbInst* insertBufferAfterDriver(odb::dbNet* net,
                                       odb::dbMaster* buffer_cell,
                                       const odb::Point* loc = nullptr,
                                       const char* new_buf_base_name
                                       = kDefaultBufBaseName,
                                       const char* new_net_base_name
                                       = kDefaultNetBaseName,
                                       const odb::dbNameUniquifyType& uniquify
                                       = odb::dbNameUniquifyType::ALWAYS);

  ///
  /// Wrapper for odb::dbNet::insertBufferBeforeLoad().
  /// - This accepts STA objects instead of db objects.
  ///
  sta::Instance* insertBufferBeforeLoad(sta::Pin* load_pin,
                                        sta::LibertyCell* buffer_cell,
                                        const odb::Point* loc = nullptr,
                                        const char* new_buf_base_name
                                        = kDefaultBufBaseName,
                                        const char* new_net_base_name
                                        = kDefaultNetBaseName,
                                        const odb::dbNameUniquifyType& uniquify
                                        = odb::dbNameUniquifyType::ALWAYS);
  odb::dbInst* insertBufferBeforeLoad(odb::dbObject* load_pin,
                                      odb::dbMaster* buffer_cell,
                                      const odb::Point* loc = nullptr,
                                      const char* new_buf_base_name
                                      = kDefaultBufBaseName,
                                      const char* new_net_base_name
                                      = kDefaultNetBaseName,
                                      const odb::dbNameUniquifyType& uniquify
                                      = odb::dbNameUniquifyType::ALWAYS);

  ///
  /// Wrapper for odb::dbNet::insertBufferBeforeLoads().
  /// - This accepts STA objects instead of db objects.
  ///
  sta::Instance* insertBufferBeforeLoads(
      sta::Net* net,
      sta::PinSeq* loads,
      sta::LibertyCell* buffer_cell,
      const odb::Point* loc = nullptr,
      const char* new_buf_base_name = kDefaultBufBaseName,
      const char* new_net_base_name = kDefaultNetBaseName,
      const odb::dbNameUniquifyType& uniquify = odb::dbNameUniquifyType::ALWAYS,
      bool loads_on_diff_nets = false);
  sta::Instance* insertBufferBeforeLoads(
      sta::Net* net,
      sta::PinSet* loads,
      sta::LibertyCell* buffer_cell,
      const odb::Point* loc = nullptr,
      const char* new_buf_base_name = kDefaultBufBaseName,
      const char* new_net_base_name = kDefaultNetBaseName,
      const odb::dbNameUniquifyType& uniquify = odb::dbNameUniquifyType::ALWAYS,
      bool loads_on_diff_nets = false);
  odb::dbInst* insertBufferBeforeLoads(
      odb::dbNet* net,
      const odb::PtrSet<odb::dbObject>& loads,
      odb::dbMaster* buffer_cell,
      const odb::Point* loc = nullptr,
      const char* new_buf_base_name = kDefaultBufBaseName,
      const char* new_net_base_name = kDefaultNetBaseName,
      const odb::dbNameUniquifyType& uniquify = odb::dbNameUniquifyType::ALWAYS,
      bool loads_on_diff_nets = false);
  bool dontTouch(const sta::Pin* pin) const;
  void reportDontTouch();

  void reportFastBufferSizes();

  void setMaxUtilization(double max_utilization);
  // Remove all or selected buffers from the netlist.
  void removeBuffers(const sta::InstanceSeq& insts);
  void unbufferNet(sta::Net* net);
  void bufferInputs(sta::LibertyCell* buffer_cell = nullptr,
                    bool verbose = false);
  void bufferOutputs(sta::LibertyCell* buffer_cell = nullptr,
                     bool verbose = false);

  // from sta::dbNetworkObserver callbacks
  void postReadLiberty() override;

  // Balance the usage of hybrid rows
  void balanceRowUsage();
  void balanceRowUsage(const BalanceRowUsageOptions& options);

  // Resize drvr_pin instance to target slew.
  void resizeDrvrToTargetSlew(const sta::Pin* drvr_pin);
  // Accessor for debugging.
  sta::Slew targetSlew(const sta::RiseFall* rf);
  // Accessor for debugging.
  float targetLoadCap(sta::LibertyCell* cell);

  ////////////////////////////////////////////////////////////////
  bool repairSetup(double setup_margin,
                   double repair_tns_end_percent,
                   int max_passes,
                   int max_iterations,
                   int max_repairs_per_pass,
                   bool match_cell_footprint,
                   bool verbose,
                   const std::vector<MoveType>& sequence,
                   const char* phases,
                   // Path group to restrict repair to, "" for all groups.
                   const char* path_group,
                   bool skip_pin_swap,
                   bool skip_gate_cloning,
                   bool skip_size_down_fanout,
                   bool skip_buffering,
                   bool skip_buffer_removal,
                   bool skip_buffer_to_inverters,
                   bool skip_last_gasp,
                   bool skip_vt_swap,
                   bool skip_crit_vt_swap,
                   RepairEffort effort = RepairEffort::kHigh,
                   int profile_mode = 0,
                   const char* profile_dir = "");
  // Swaps cells for lower power where setup slack allows, keeping setup and
  // hold WS above their margins (or no worse than at the start below them)
  // and their TNS within 1% of the start.  VT budgets are brought down first,
  // at the cost of TNS and then WNS where the setup slack does not cover them,
  // and no later swap breaks them.
  void repairPower(double setup_margin,
                   double hold_margin,
                   bool verbose,
                   const std::vector<VtBudget>& vt_budgets = {});
  // For testing.
  void repairSetup(const sta::Pin* end_pin);
  // For testing.
  void reportSwappablePins();
  // Rebuffer one net (for testing).
  // resizerPreamble() required.
  void rebufferNet(const sta::Pin* drvr_pin);

  ////////////////////////////////////////////////////////////////

  bool repairHold(double setup_margin,
                  double hold_margin,
                  bool allow_setup_violations,
                  // Max buffer count as percent of design instance count.
                  float max_buffer_percent,
                  int max_passes,
                  int max_iterations,
                  bool match_cell_footprint,
                  bool verbose,
                  // Path group to restrict repair to, "" for all groups.
                  const char* path_group);
  void repairHold(const sta::Pin* end_pin,
                  double setup_margin,
                  double hold_margin,
                  bool allow_setup_violations,
                  float max_buffer_percent,
                  int max_passes);
  int holdBufferCount() const;

  ////////////////////////////////////////////////////////////////
  bool recoverPower(float recover_power_percent,
                    bool match_cell_footprint,
                    bool verbose);

  ////////////////////////////////////////////////////////////////
  void swapArithModules(int path_count,
                        const std::string& target,
                        float slack_margin);

  ////////////////////////////////////////////////////////////////
  // Useful-skew budgeting via a minimum-perturbation LP. Emits
  // set_clock_latency annotations on register CK pins for CTS to consume.
  // See doc/useful_skew.md for the algorithm.
  struct SkewBudgetOptions
  {
    float max_skew = 0.0f;            // Δ_max; 0 ⇒ default 0.15 * min period
    float hold_margin = 50e-12f;      // G_h, seconds
    bool one_sided = false;           // t ∈ [0, Δ_max]: delay-only schedule
                                      // physically realizable by CTS
    float quantum = 0.0f;             // snap final targets to multiples of
                                      // this (the CTS delay-buffer delay);
                                      // 0 ⇒ no snapping
    float edge_threshold = 200e-12f;  // setup-endpoint candidate window
                                      // for the augmentation pass
    float emit_threshold = 1e-12f;    // below this, don't annotate
    // Iter-0 augmentation pass: one batched findPathEnds over the
    // critical endpoint set with this per-endpoint depth. 0 disables
    // (pure cutting-plane); Tcl default is 200.
    int paths_per_endpoint = 0;
    // Cutting-plane iteration cap. Each iteration applies the LP's
    // tentative latencies, re-walks endpoints with VertexPathIterator
    // (which surfaces a *different* worst-per-tag launch once shifts
    // change which path is critical), augments the LP edge set, and
    // re-solves. Converges in a handful of iterations.
    int max_iterations = 8;
  };
  void computeSkewBudget(const SkewBudgetOptions& opts);

  ////////////////////////////////////////////////////////////////

  // Area of the design in meter^2.
  double designArea();
  // Increment design_area
  void designAreaIncr(float delta);
  // Caller owns return value.
  sta::NetSeq* findFloatingNets();
  sta::PinSet* findFloatingPins();
  sta::NetSeq* findOverdrivenNets(bool include_parallel_driven);
  void repairTieFanout(sta::LibertyPort* tie_port,
                       double separation,  // meters
                       bool verbose);
  void bufferWireDelay(sta::LibertyCell* buffer_cell,
                       double wire_length,  // meters
                       sta::Delay& delay,
                       sta::Slew& slew);
  void setDebugPin(const sta::Pin* pin);
  void setWorstSlackNetsPercent(float);
  void annotateInputSlews(sta::Instance* inst,
                          const sta::Scene* scene,
                          const sta::MinMax* min_max);
  void resetInputSlews();

  ////////////////////////////////////////////////////////////////

  // Repair long wires, max fanout violations.
  void repairDesign(
      double max_wire_length,  // max_wire_length zero for none (meters)
      double slew_margin,      // 0.0-1.0
      double cap_margin,       // 0.0-1.0
      double buffer_gain,
      bool match_cell_footprint,
      bool reroute,
      bool verbose);
  int repairDesignBufferCount() const;
  // Try to reroute the net driven by drvr_pin to a lower-resistance layer.
  // Returns true if the reroute was accepted (net marked dirty for incremental
  // global re-routing and parasitics invalidated).  Returns false if the net
  // was already rerouted, doesn't exist, or the expected resistance reduction
  // is below the threshold.
  bool tryRerouteNet(const sta::Pin* drvr_pin);
  // for debugging
  void repairNet(sta::Net* net,
                 double max_wire_length,  // meters
                 double slew_margin,
                 double cap_margin);

  // Repair long wires from clock input pins to clock tree root buffer
  // because CTS ignores the issue.
  // no max_fanout/max_cap checks.
  // Use max_wire_length zero for none (meters)
  void repairClkNets(
      double max_wire_length);  // max_wire_length zero for none (meters)
  void setClockBuffersList(const sta::LibertyCellSeq& clk_buffers)
  {
    clk_buffers_ = clk_buffers;
  }
  const sta::LibertyCellSeq& clockBuffersList() const { return clk_buffers_; }
  void inferClockBufferList(const char* lib_name,
                            std::vector<std::string>& buffers);
  bool isClockCellCandidate(sta::LibertyCell* cell);

  // Clock buffer pattern configuration
  void setClockBufferString(const std::string& clk_str);
  void setClockBufferFootprint(const std::string& footprint);
  void resetClockBufferPattern();
  bool hasClockBufferString() const { return !clock_buffer_string_.empty(); }
  bool hasClockBufferFootprint() const
  {
    return !clock_buffer_footprint_.empty();
  }
  const std::string& getClockBufferString() const
  {
    return clock_buffer_string_;
  }
  const std::string& getClockBufferFootprint() const
  {
    return clock_buffer_footprint_;
  }
  BufferUse getBufferUse(sta::LibertyCell* buffer);

  // Clone inverters next to the registers they drive to remove them
  // from the clock network.
  // yosys is too stupid to use the inverted clock registers
  // and TritonCTS is too stupid to balance clock networks with inverters.
  void repairClkInverters();

  void reportLongWires(int count, int digits);
  // Find the max wire length before it is faster to split the wire
  // in half with a buffer (in meters).
  double findMaxWireLength(bool issue_error = true);
  double findMaxWireLength(sta::LibertyCell* buffer_cell,
                           const sta::Scene* corner);
  double findMaxWireLength(sta::LibertyPort* drvr_port,
                           const sta::Scene* corner);
  // Longest driver to load wire (in meters).
  double maxLoadManhattenDistance(const sta::Net* net);

  ////////////////////////////////////////////////////////////////
  // API for timing driven placement.
  // Each pass (findResizeSlacks)
  //  estiimate parasitics
  //  repair design
  //  save slacks
  //  remove inserted buffers
  //  restore resized gates
  // resizeSlackPreamble must be called before the first findResizeSlacks.
  void resizeSlackPreamble();
  // placed_net limits buffering to the nets the placer models. Buffers added
  // to any other net would have no connections in the placer.
  void findResizeSlacks(bool run_journal_restore,
                        bool run_repair_timing = false,
                        float repair_tns_end_percent = 0.01,
                        const std::function<bool(const odb::dbNet*)>& placed_net
                        = {});
  // Return nets with worst slack.
  sta::NetSeq resizeWorstSlackNets();
  // Return net slack, if any (indicated by the bool).
  std::optional<sta::Slack> resizeNetSlack(const sta::Net* net);
  std::optional<sta::Slack> resizeNetSlack(const odb::dbNet* db_net);

  ////////////////////////////////////////////////////////////////
  // API for logic resynthesis
  sta::PinSet findFaninFanouts(sta::PinSet& end_pins);
  sta::PinSet findFanins(sta::PinSet& end_pins);

  ////////////////////////////////////////////////////////////////
  double dbuToMeters(int dist) const;
  int metersToDbu(double dist) const;
  void makeEquivCells();
  sta::LibertyCellSeq* equivCells(sta::LibertyCell* cell);
  VTCategory cellVTType(odb::dbMaster* master);
  bool sizingKeepSite() const { return sizing_keep_site_; }
  bool sizingKeepVt() const { return sizing_keep_vt_; }
  // Filters candidate cells with the same function as source_cell against
  // Resizer's dont_use, footprint, user_function_class, area, and leakage
  // sizing limits (keeping the smallest larger fallback when no legal larger
  // variant exists).
  sta::LibertyCellSeq filterLegalSizingCandidates(
      sta::LibertyCell* source_cell,
      const sta::LibertyCellSeq& candidates,
      bool has_larger_cell = false);
  double computeDesignArea();

  ////////////////////////////////////////////////////////////////
  void initBlock();
  void journalBeginTest();
  void journalRestoreTest();
  void eliminateDeadLogic(bool clean_nets);
  std::optional<float> cellLeakage(sta::LibertyCell* cell);
  // For debugging - calls getSwappableCells
  void reportEquivalentCells(sta::LibertyCell* base_cell,
                             bool match_cell_footprint,
                             bool report_all_cells,
                             bool report_vt_equiv);
  void reportBuffers(bool filtered);
  // CORE leaf instances of module by VT. VTs in vt_order come first, in that
  // order, then the rest by name; "-" (no VT implant layer) is last unless
  // vt_order names it.
  // Leakage (W) of one instance of cell, from liberty only.
  static double libertyLeakage(sta::LibertyCell* cell);
  std::vector<VTUsage> vtUsage(odb::dbModule* module,
                               const std::vector<std::string>& vt_order = {},
                               bool activity_weighted = false);
  void reportVTUsage(odb::dbModule* module,
                     const std::vector<std::string>& vt_order,
                     bool activity_weighted,
                     bool verbose);
  void reportDelayEstimatorAccuracyForRebufferTree(sta::Instance* inst,
                                                   sta::Pin* driver_pin,
                                                   int delay_levels);
  void reportDelayEstimatorAccuracy(sta::Instance* inst,
                                    sta::LibertyCell* replacement,
                                    const std::string& estimator,
                                    int delay_levels);
  static bool isValidDelayEstimatorName(const std::string& name);
  static std::string delayEstimatorNames();
  void getBufferList(sta::LibertyCellSeq& buffer_list);
  void setDebugGraphics(std::shared_ptr<ResizerObserver> graphics);

  // Space- or comma-separated move names; an unknown name is error RSZ-3282.
  std::vector<MoveType> parseMoveSequence(const std::string& sequence) const;
  // "low", "medium" or "high"; anything else is error RSZ-3242.
  RepairEffort repairEffortFromString(const std::string& effort) const;
  void fullyRebuffer(sta::Pin* pin);

  bool hasFanout(sta::Vertex* drvr);
  bool hasFanout(sta::Pin* drvr);

  est::EstimateParasitics* getEstimateParasitics()
  {
    return estimate_parasitics_;
  }

  // Library analysis data
  std::unique_ptr<LibraryAnalysisData> lib_data_;

  // Compute slew RC factor based on library slew thresholds
  float getSlewRCFactor() const { return slew_shape_factor_; }

  sta::Slew findDriverSlewForLoad(sta::Pin* drvr_pin,
                                  float load,
                                  const sta::Scene* scene);
  bool computeNewDelaysSlews(
      sta::Pin* driver_pin,
      sta::Instance* buffer,
      const sta::Scene* corner,
      // return values
      sta::ArcDelay old_delay[sta::RiseFall::index_count],
      sta::ArcDelay new_delay[sta::RiseFall::index_count],
      sta::Slew old_drvr_slew[sta::RiseFall::index_count],
      sta::Slew new_drvr_slew[sta::RiseFall::index_count],
      // caps seen by driver_pin
      float& old_load_cap,
      float& new_load_cap);
  bool estimateSlewsAfterBufferRemoval(
      sta::Pin* drvr_pin,
      sta::Instance* buffer_instance,
      sta::Slew drvr_slew,
      const sta::Scene* corner,
      std::map<const sta::Pin*, float>& load_pin_slew);
  bool estimateSlewsInTree(sta::Pin* drvr_pin,
                           sta::Slew drvr_slew,
                           const BufferedNetPtr& tree,
                           const sta::Scene* corner,
                           std::map<const sta::Pin*, float>& load_pin_slew);

  // Any cell insertion or deletion should invalidate vertex ordering.
  void invalidateVertexOrdering() { level_drvr_vertices_valid_ = false; }

 protected:
  void init();
  void initDesignArea();
  sta::Instance* bufferInput(const sta::Pin* top_pin,
                             sta::LibertyCell* buffer_cell,
                             bool verbose);
  void bufferOutput(const sta::Pin* top_pin,
                    sta::LibertyCell* buffer_cell,
                    bool verbose);
  bool hasTristateOrDontTouchDriver(const sta::Net* net);
  bool isTristateDriver(const sta::Pin* pin) const;
  void checkLibertyForAllCorners();
  void copyDontUseFromLiberty();
  void clearEquivCells();
  bool bufferSizeOutmatched(sta::LibertyCell* worse,
                            sta::LibertyCell* better,
                            float max_drive_resist);
  void findBuffers();
  void findBuffersNoPruning();
  // Builds lib_data_ when it is unset: before its first use or after a
  // dont_use change reset it.
  void ensureLibData();
  void findFastBuffers();
  MoveType moveTypeFromString(const std::string& str) const;
  sta::LibertyCell* selectBufferCell(sta::LibertyCell* buffer_cell = nullptr);
  void findTargetLoads();

 public:
  //==============================
  // APIs for gate cloning
  sta::LibertyCell* halfDrivingPowerCell(sta::Instance* inst);
  sta::LibertyCell* halfDrivingPowerCell(sta::LibertyCell* cell);
  sta::LibertyCell* closestDriver(sta::LibertyCell* cell,
                                  const sta::LibertyCellSeq& candidates,
                                  float scale);
  std::vector<sta::LibertyPort*> libraryPins(sta::Instance* inst) const;
  std::vector<sta::LibertyPort*> libraryPins(sta::LibertyCell* cell) const;
  bool isSingleOutputCombinational(sta::Instance* inst) const;
  bool isSingleOutputCombinational(sta::LibertyCell* cell) const;
  bool isCombinational(sta::LibertyCell* cell) const;
  std::vector<sta::LibertyPort*> libraryOutputPins(
      sta::LibertyCell* cell) const;
  // Max capacitance limit of the first output of `cell` that has one (SDC
  // design and cell limits, Liberty port limit or library default) in the
  // command scene or `scene`; 0 when there is no limit.
  float outputMaxCap(sta::Cell* cell);
  float outputMaxCap(sta::Cell* cell, const sta::Scene* scene);
  // The same limit for the output `port` of a cell with several outputs.
  float outputMaxCap(const sta::LibertyPort* port, const sta::Scene* scene);
  // The limit of outputMaxCap(port, scene); `exists` is false when there is
  // none, which keeps an explicit 0 apart from no limit.
  void findOutputMaxCap(const sta::LibertyPort* port,
                        const sta::Scene* scene,
                        // Return values.
                        float& limit,
                        bool& exists);
  //==============================
  float findTargetLoad(sta::LibertyCell* cell);
  float findTargetLoad(sta::LibertyCell* cell,
                       sta::TimingArc* arc,
                       sta::Slew in_slew,
                       sta::Slew out_slew);
  sta::Slew gateSlewDiff(sta::LibertyCell* cell,
                         sta::TimingArc* arc,
                         sta::GateTimingModel* model,
                         sta::Slew in_slew,
                         float load_cap,
                         sta::Slew out_slew);
  void findBufferTargetSlews();
  void findBufferTargetSlews(sta::LibertyCell* buffer,
                             const sta::Pvt* pvt,
                             // Return values.
                             float slews[],
                             int counts[]);
  bool hasMultipleOutputs(const sta::Instance* inst);

  void resizePreamble();
  void runRepairSetupPreamble();
  sta::LibertyCellSeq getSwappableCells(sta::LibertyCell* source_cell);
  // getSwappableCells() without the sizing leakage limit, for callers that
  // limit the leakage of a whole net instead of a single cell.
  sta::LibertyCellSeq getSwappableCellsAnyLeakage(
      sta::LibertyCell* source_cell);
  sta::LibertyCellSeq getFastBufferSizes(sta::LibertyCell* source_cell) const;
  sta::LibertyCellSeq getVTEquivCells(sta::LibertyCell* source_cell);

  bool getCin(const sta::LibertyCell* cell, float& cin);
  // Resize drvr_pin instance to target slew.
  // Return 1 if resized.
  int resizeToTargetSlew(const sta::Pin* drvr_pin,
                         std::optional<float> load_cap_hint = std::nullopt);

  // Resize drvr_pin instance to target cap ratio.
  // Return 1 if resized.
  int resizeToCapRatio(const sta::Pin* drvr_pin, bool upsize_only);

  ////////////////////////////////////////////////////////////////

  void findLongWires(sta::VertexSeq& drvrs);
  int findMaxSteinerDist(sta::Vertex* drvr, const sta::Scene* corner);
  float driveResistance(const sta::Pin* drvr_pin) const;
  // Drive resistance from the scene's liberty models. A null scene uses the
  // linked liberty models, the same as driveResistance(drvr_pin).
  float driveResistance(const sta::Pin* drvr_pin,
                        const sta::Scene* scene) const;
  float bufferDriveResistance(const sta::LibertyCell* buffer) const;
  float bufferDriveResistance(const sta::LibertyCell* buffer,
                              const sta::Scene* scene) const;
  // Number of VT categories among the usable (non-dont_use) buffers.
  int vtCategoryCount();
  // True when a VT swap can apply to cell: more than one usable VT, or the
  // cell itself is dont_use and has an equivalent in a usable VT.
  bool canVtSwap(sta::LibertyCell* cell);
  // Number of identified VT categories among all buffers, dont_use ones
  // included.
  int vtCategoryCountWithDontUse();
  float cellDriveResistance(const sta::LibertyCell* cell) const;

  // Max distance from driver to load (in dbu).
  int maxLoadManhattenDistance(sta::Vertex* drvr);

  double findMaxWireLength1(bool issue_error = true);
  float portFanoutLoad(sta::LibertyPort* port) const;
  // Returns true when there's no liberty or SDC fanout-load limit.
  bool checkFanout(const sta::Pin* drvr_pin,
                   const sta::Mode* mode,
                   const sta::MinMax* min_max,
                   // Return values.
                   float& fanout,
                   float& max_fanout,
                   float& fanout_slack) const;
  // Backstop for high-fanout nets with no liberty or SDC fanout constraint.
  // This is a count of load pins, not a liberty fanout-load value.
  static constexpr int kDefaultMaxFanout = 50;
  int fanoutLoadCount(const sta::Pin* drvr_pin) const;
  float portCapacitance(sta::LibertyPort* input, const sta::Scene* scene) const;
  bool swapPins(sta::Instance* inst,
                sta::LibertyPort* port1,
                sta::LibertyPort* port2,
                bool journal = true);
  void findSwapPinCandidate(sta::LibertyPort* input_port,
                            sta::LibertyPort* drvr_port,
                            const sta::LibertyPortSet& equiv_ports,
                            float load_cap,
                            const sta::Scene* scene,
                            const sta::MinMax* min_max,
                            // Return value
                            sta::LibertyPort** swap_port);
  void findSwapPinCandidate(sta::LibertyPort* input_port,
                            sta::LibertyPort* drvr_port,
                            const sta::LibertyPortSeq& equiv_ports,
                            float load_cap,
                            const sta::Scene* scene,
                            const sta::MinMax* min_max,
                            sta::LibertyPort** swap_port,
                            sta::ArcDelay* base_delay = nullptr,
                            sta::ArcDelay* candidate_delay = nullptr);
  // The arc delays findSwapPinCandidate() compares, under the annotated
  // input slews and load_cap: through input_port (base_delay, -INF without
  // an arc) and through every other input of the cell (port_delays).
  void swapPinDelays(sta::LibertyPort* input_port,
                     sta::LibertyPort* drvr_port,
                     float load_cap,
                     const sta::Scene* scene,
                     const sta::MinMax* min_max,
                     sta::ArcDelay& base_delay,
                     std::map<sta::LibertyPort*, sta::ArcDelay>& port_delays);
  void gateDelays(const sta::LibertyPort* drvr_port,
                  float load_cap,
                  const sta::Scene* scene,
                  const sta::MinMax* min_max,
                  // Return values.
                  sta::ArcDelay delays[sta::RiseFall::index_count],
                  sta::Slew slews[sta::RiseFall::index_count]);
  // Worker-safe overload: uses the caller-provided ArcDelayCalc instead of the
  // shared member, so the table-model lookup can run concurrently.
  void gateDelays(const sta::LibertyPort* drvr_port,
                  float load_cap,
                  const sta::Scene* scene,
                  const sta::MinMax* min_max,
                  sta::ArcDelayCalc* arc_delay_calc,
                  // Return values.
                  sta::ArcDelay delays[sta::RiseFall::index_count],
                  sta::Slew slews[sta::RiseFall::index_count]);
  void gateDelays(const sta::LibertyPort* drvr_port,
                  float load_cap,
                  const sta::Slew in_slews[sta::RiseFall::index_count],
                  const sta::Scene* scene,
                  const sta::MinMax* min_max,
                  // Return values.
                  sta::ArcDelay delays[sta::RiseFall::index_count],
                  sta::Slew out_slews[sta::RiseFall::index_count]);
  sta::ArcDelay gateDelay(const sta::LibertyPort* drvr_port,
                          float load_cap,
                          const sta::Scene* scene,
                          const sta::MinMax* min_max);
  // Worker-safe overload (see gateDelays above).
  sta::ArcDelay gateDelay(const sta::LibertyPort* drvr_port,
                          float load_cap,
                          const sta::Scene* scene,
                          const sta::MinMax* min_max,
                          sta::ArcDelayCalc* arc_delay_calc);
  sta::ArcDelay gateDelay(const sta::LibertyPort* drvr_port,
                          const sta::RiseFall* rf,
                          float load_cap,
                          const sta::Scene* scene,
                          const sta::MinMax* min_max);
  float bufferDelay(sta::LibertyCell* buffer_cell,
                    float load_cap,
                    const sta::Scene* scene,
                    const sta::MinMax* min_max);
  float bufferDelay(sta::LibertyCell* buffer_cell,
                    const sta::RiseFall* rf,
                    float load_cap,
                    const sta::Scene* scene,
                    const sta::MinMax* min_max);
  void bufferDelays(sta::LibertyCell* buffer_cell,
                    float load_cap,
                    const sta::Scene* scene,
                    const sta::MinMax* min_max,
                    // Return values.
                    sta::ArcDelay delays[sta::RiseFall::index_count],
                    sta::Slew slews[sta::RiseFall::index_count]);
  void cellWireDelay(sta::LibertyPort* drvr_port,
                     sta::LibertyPort* load_port,
                     double wire_length,  // meters
                     std::unique_ptr<sta::dbSta>& sta,
                     // Return values.
                     sta::Delay& delay,
                     sta::Slew& slew);
  float getRerouteResistanceReduction();

 protected:
  void makeWireParasitic(sta::Net* net,
                         sta::Pin* drvr_pin,
                         sta::Pin* load_pin,
                         double wire_length,  // meters
                         const sta::Scene* scene,
                         sta::Parasitics* parasitics);

 public:
  bool overMaxArea();
  // Placement area (meters^2) of a core auto-placeable master, else 0.
  double area(odb::dbMaster* master);

 protected:
  bool bufferBetweenPorts(sta::Instance* buffer);
  bool hasPort(const sta::Net* net);
  odb::Point location(sta::Instance* inst);
  double area(sta::Cell* cell);
  double splitWireDelayDiff(double wire_length,
                            sta::LibertyCell* buffer_cell,
                            std::unique_ptr<sta::dbSta>& sta);
  double maxSlewWireDiff(sta::LibertyPort* drvr_port,
                         sta::LibertyPort* load_port,
                         double wire_length,
                         double max_slew);
  void bufferWireDelay(sta::LibertyCell* buffer_cell,
                       double wire_length,  // meters
                       std::unique_ptr<sta::dbSta>& sta,
                       sta::Delay& delay,
                       sta::Slew& slew);
  void findCellInstances(sta::LibertyCell* cell,
                         // Return value.
                         sta::InstanceSeq& insts);
  void findLoads(sta::Pin* drvr_pin, sta::PinSeq& loads);
  bool isFuncOneZero(const sta::Pin* drvr_pin);
  bool hasPins(sta::Net* net);
  void getPins(sta::Net* net, PinVector& pins) const;
  void getPins(sta::Instance* inst, PinVector& pins) const;
  odb::Point tieLocation(const sta::Pin* load, int separation);
  sta::InstanceSeq findClkInverters();
  void cloneClkInverter(sta::Instance* inv);

  void makePadParasitic(const sta::Net* net, sta::SpefWriter* spef_writer);
  bool isPadNet(const sta::Net* net) const;
  bool isPadPin(const sta::Pin* pin) const;
  bool isPad(const sta::Instance* inst) const;
  void net2Pins(const sta::Net* net,
                const sta::Pin*& pin1,
                const sta::Pin*& pin2) const;
  void parasiticNodeConnectPins(sta::Parasitic* parasitic,
                                sta::ParasiticNode* node,
                                est::SteinerTree* tree,
                                SteinerPt pt,
                                size_t& resistor_id);

 public:
  bool replaceCell(sta::Instance* inst,
                   const sta::LibertyCell* replacement,
                   bool journal = true);

  void findResizeSlacks1();
  sta::Instance* makeInstance(sta::LibertyCell* cell,
                              const char* name,
                              sta::Instance* parent,
                              const odb::Point& loc,
                              const odb::dbNameUniquifyType& uniquify
                              = odb::dbNameUniquifyType::ALWAYS);
  void deleteTieCellAndNet(const sta::Instance* tie_inst,
                           sta::LibertyPort* tie_port);
  const sta::Pin* findArithBoundaryPin(const sta::Pin* load_pin);
  // loc_pin is the leaf pin that the new tie cell is placed next to.  It is
  // load_pin unless load_pin is a hierarchical pin.
  sta::Instance* createNewTieCellForLoadPin(const sta::Pin* load_pin,
                                            const sta::Pin* loc_pin,
                                            const char* new_inst_name,
                                            sta::Instance* parent,
                                            sta::LibertyPort* tie_port,
                                            int separation_dbu);
  void getBufferPins(sta::Instance* buffer,
                     sta::Pin*& ip_pin,
                     sta::Pin*& op_pin);

  sta::Instance* makeBuffer(sta::LibertyCell* cell,
                            const char* name,
                            sta::Instance* parent,
                            const odb::Point& loc);

  void insertBufferPostProcess(odb::dbInst* buffer_inst);

  void setLocation(odb::dbInst* db_inst, const odb::Point& pt);
  odb::Point clampLocToCore(const odb::Point& loc, odb::dbMaster* master) const;
  sta::LibertyCell* findTargetCell(sta::LibertyCell* cell,
                                   float load_cap,
                                   bool revisiting_inst);
  bool removeBufferIfPossible(sta::Instance* buffer,
                              bool honor_dont_touch_fixed = true);
  // estimate_wires first estimates the wire parasitics an earlier move
  // dropped from each fanin net it checks, which would otherwise leave only
  // pin capacitances in the driver's load.
  bool replacementPreservesMaxCap(sta::Instance* inst,
                                  const sta::LibertyCell* replacement,
                                  const sta::Mode* mode = nullptr,
                                  bool estimate_wires = false);
  // Requires inst to be swapped from before_cell and wire parasitics to be
  // current.
  bool swappedInputPinsKeepMaxCap(sta::Instance* inst,
                                  const sta::LibertyCell* before_cell,
                                  const sta::Mode* mode = nullptr);
  // An input pin whose fanin max-cap check a cell swap skips: a register
  // clock pin of an ideal clock, or a scan-enable/scan-in pin.
  bool skipsFaninMaxCap(const sta::Pin* pin, const sta::Mode* mode);
  // The load a driver can still take under its max-cap limit: none once the
  // limit is violated, and no bound without a limit.
  float maxCapIncrease(const sta::Pin* drvr_pin);
  bool checkMaxCapOK(const sta::Pin* drvr_pin, float cap_delta);

  // Cached fanin max-cap headroom for one input pin of a candidate cell.
  struct InputCapBudget
  {
    // Current cell's Liberty input port matched to candidate ports.
    const sta::LibertyPort* port{nullptr};
    // Input capacitance of that current port.
    float current_cap{0.0f};
    // The smallest maxCapIncrease() of the drivers of the input net.
    float max_cap_increase{std::numeric_limits<float>::infinity()};
  };

  // Capture fanin max-cap state once before screening equivalent cells.
  // The pins that skipsFaninMaxCap() exempts get no budget.
  std::vector<InputCapBudget> inputCapBudgets(sta::Instance* inst,
                                              const sta::Mode* mode = nullptr);
  // Test a replacement using captured headroom without new STA queries.
  bool replacementFitsInputCapBudgets(
      const std::vector<InputCapBudget>& budgets,
      const sta::LibertyCell* replacement) const;

  // === Buffer removal timing checks =======================================
  bool estimateInputSlewImpact(
      sta::Instance* instance,
      const sta::Scene* scene,
      const sta::MinMax* min_max,
      const std::array<sta::Slew, sta::RiseFall::index_count>& old_in_slew,
      const std::array<sta::Slew, sta::RiseFall::index_count>& new_in_slew,
      float delay_adjust,
      const rsz::UnbufferSlackParams& params,
      bool accept_if_slack_improves);
  bool canRemoveBuffer(sta::Instance* buffer,
                       bool honor_dont_touch_fixed = true);
  bool hasSdcConstraintBlockingRemoval(sta::Instance* inst);
  bool removeBuffer(sta::Instance* buffer, bool honor_dont_touch_fixed = true);
  // Whether removeBuffer() keeps the output net of buffer and moves the pins
  // of its input net onto it, instead of the other way round.
  bool removeBufferKeepsOutputNet(sta::Instance* buffer) const;
  // Check removal legality and optionally return the measured delay terms.
  bool estimatedUnbufferSlackOK(const rsz::UnbufferSlackParams& params,
                                float* upstream_delay_delta_out = nullptr,
                                float* buffer_delay_saved_out = nullptr);

  // === Buffered-net construction ==========================================
  // False when makeBufferedNet() is known to return nullptr: no parasitics
  // source, or a net without a Steiner tree in placement mode.
  bool canMakeBufferedNet(const sta::Pin* drvr_pin) const;
  BufferedNetPtr makeBufferedNet(const sta::Pin* drvr_pin,
                                 const sta::Scene* scene);
  BufferedNetPtr makeBufferedNetSteiner(const sta::Pin* drvr_pin,
                                        const sta::Scene* scene);
  BufferedNetPtr makeBufferedNetSteinerOverBnets(
      odb::Point root,
      const std::vector<BufferedNetPtr>& sinks,
      const sta::Scene* scene);
  BufferedNetPtr makeBufferedNetGroute(const sta::Pin* drvr_pin,
                                       const sta::Scene* scene);
  float bufferSlew(sta::LibertyCell* buffer_cell,
                   float load_cap,
                   const sta::Scene* scene,
                   const sta::MinMax* min_max);
  float maxInputSlew(const sta::LibertyPort* input,
                     const sta::Scene* scene) const;
  // maxInputSlew(port), or for a top-level port the design's and the
  // port's set_max_transition, tightened by the set_max_transition
  // -clock_path/-data_path limits of the clocks whose paths reach pin.
  float maxInputSlew(const sta::Pin* pin, const sta::Scene* scene) const;
  // Tightest clock -clock_path/-data_path slew limit at pin, INF when none.
  // Uses the paths already found at pin (no arrival search), so a pin
  // created since the last arrival update has none.
  float clockSlewLimit(const sta::Pin* pin, const sta::Scene* scene) const;
  // The same limit for the rf transition at pin, as CheckSlews finds it for
  // each transition.
  float clockSlewLimit(const sta::Pin* pin,
                       const sta::Scene* scene,
                       const sta::RiseFall* rf) const;
  // True when any scene constrains clock slew (set_max_transition with
  // -clock_path/-data_path or a [get_clocks] object).  The slew checks do
  // the per-pin clock-domain lookup (check_clks) only when it is true.
  bool haveClkSlewLimits() const;
  void checkLoadSlews(const sta::Pin* drvr_pin,
                      double slew_margin,
                      // Return values.
                      sta::Slew& slew,
                      float& limit,
                      float& slack,
                      const sta::Scene*& corner);
  bool isLogicStdCell(const sta::Instance* inst);
  // True when an instance is a mutable std-cell with a DB-backed Liberty cell.
  bool isEditableLogicStdCell(const sta::Instance* inst);

  bool okToBufferNet(const sta::Pin* driver_pin) const;
  // False for a net outside the placer's nets during findResizeSlacks.
  bool isPlacedNet(const odb::dbNet* net) const;
  // True when the block has logic standard cells and none of them is placed,
  // as in a netlist straight from synthesis. Placed well taps, tie cells,
  // and other non-logic cells do not count.
  bool isUnplacedNetlist() const;
  sta::LibertyCell* lowestDriveBufferCell() const;
  sta::LibertyCell* selectBetterRfDriveVtCell(sta::LibertyCell* curr_cell);
  bool checkAndMarkVTSwappable(sta::Instance* inst,
                               std::unordered_set<sta::Instance*>& notSwappable,
                               sta::LibertyCell*& best_lib_cell);

  BufferedNetPtr stitchTrees(const BufferedNetPtr& outer_tree,
                             sta::Pin* stitching_load,
                             const BufferedNetPtr& inner_tree);

  ////////////////////////////////////////////////////////////////
  // Move-undo journal: open an OpenDB ECO transaction, commit it on
  // success, or roll it back via undoEco() on regret.  journalEnd()
  // and journalRestore() additionally refresh parasitics, run
  // findRequireds(), and (on restore) invalidate vertex ordering.
  void journalBegin();
  void journalEnd();
  void journalRestore();
  void journalMakeBuffer(sta::Instance* buffer);
  void initForJournalRestore();
  // An ECO undo skips the incremental area updates of the undone edits.
  void recountDesignAreaAfterUndo();
  // Undoes the innermost OpenDB ECO.  When it held edits, recounts the
  // design area and brings parasitics and timing up to date.
  void undoEcoAndUpdateTiming();
  void updateParasiticsAndTiming();
  void invalidateParasitics(sta::Net* net);
  void addAcceptedLegacyMoveCount(int count);
  void addRejectedLegacyMoveCount(int count);
  int acceptedLegacyMoveCount() const;
  int rejectedLegacyMoveCount() const;

 protected:
  bool inputPinsKeepMaxCap(sta::Instance* inst,
                           const sta::LibertyCell* before_cell,
                           const sta::LibertyCell* after_cell,
                           const sta::Mode* mode,
                           bool estimate_wires,
                           bool already_applied);
  ////////////////////////////////////////////////////////////////
  // API for logic resynthesis
  sta::VertexSet findFaninFanouts(sta::VertexSet& ends);
  sta::VertexSet findFaninRoots(sta::VertexSet& ends);
  sta::VertexSet findFanouts(sta::VertexSet& reg_outs);
  bool isRegOutput(sta::Vertex* vertex);
  ////////////////////////////////////////////////////////////////

  void computeSlewShapeFactor();
  // Whether moves keep cells on legal sites: under global or detailed
  // routing parasitics, and on a detail-routed design whatever the
  // parasitics source.
  bool shouldLegalize() const;
  ////////////////////////////////////////////////////////////////

  // Components
  std::unique_ptr<RecoverPower> recover_power_;
  std::unique_ptr<RepairDesign> repair_design_;
  // Set only for the duration of findResizeSlacks.
  std::function<bool(const odb::dbNet*)> placed_net_;
  std::unique_ptr<RepairHold> repair_hold_;
  std::unique_ptr<ConcreteSwapArithModules> swap_arith_modules_;
  std::unique_ptr<Rebuffer> rebuffer_;

  // Layer RC per wire length indexed by layer->getNumber(), corner->index
  sta::LibertyCellSet dont_use_;
  double max_area_ = 0.0;

  utl::Logger* logger_ = nullptr;
  est::EstimateParasitics* estimate_parasitics_ = nullptr;
  stt::SteinerTreeBuilder* stt_builder_ = nullptr;
  grt::GlobalRouter* global_router_ = nullptr;
  sta::dbNetwork* db_network_ = nullptr;
  odb::dbDatabase* db_ = nullptr;
  odb::dbBlock* block_ = nullptr;
  int dbu_ = 0;
  const sta::Pin* debug_pin_ = nullptr;

  odb::Rect core_;
  bool core_exists_ = false;
  // A rectilinear core decomposed into rectangles; empty when the core is
  // a rectangle.
  std::vector<odb::Rect> core_rects_;
  // Refreshed by resizePreamble(); read by shouldLegalize().
  bool have_detailed_routes_ = false;

  double design_area_ = 0.0;
  const sta::MinMax* min_ = sta::MinMax::min();
  const sta::MinMax* max_ = sta::MinMax::max();
  sta::LibertyCellSeq buffer_cells_;
  sta::LibertyCell* buffer_lowest_drive_ = nullptr;
  sta::LibertyCell* port_buffer_ = nullptr;
  std::unordered_set<sta::LibertyCell*> buffer_fast_sizes_;
  // Buffer list created by CTS kept here so that we use the
  // exact same buffers when reparing clock nets.
  sta::LibertyCellSeq clk_buffers_;

  struct SwappableCells
  {
    sta::LibertyCellSeq cells;
    // Also the cells only the sizing leakage limit excludes.
    sta::LibertyCellSeq any_leakage;
  };
  const SwappableCells& findSwappableCells(sta::LibertyCell* source_cell);
  bool passesSizingAreaLimit(int64_t source_area, int64_t cand_area) const;
  bool exceedsSizingLeakageLimit(sta::LibertyCell* cand,
                                 std::optional<float> source_leakage);
  // Cache results of findSwappableCells() as this is expensive for large
  // PDKs.
  std::unordered_map<sta::LibertyCell*, SwappableCells> swappable_cells_cache_;
  // Cache VT equivalent cells for each cell, equivalent cells are sorted in
  // increasing order of leakage
  // BUF_X1_RVT : { BUF_X1_RVT, BUF_X1_LVT, BUF_X1_SLVT }
  // BUF_X1_LVT : { BUF_X1_RVT, BUF_X1_LVT, BUF_X1_SLVT }
  // ...
  std::unordered_map<sta::LibertyCell*, sta::LibertyCellSeq>
      vt_equiv_cells_cache_;

  std::unique_ptr<CellTargetLoadMap> target_load_map_;
  sta::VertexSeq level_drvr_vertices_;
  bool level_drvr_vertices_valid_ = false;
  TgtSlews tgt_slews_;
  sta::Scene* tgt_slew_corner_ = nullptr;
  // Instances with multiple output ports that have been resized.
  sta::InstanceSet resized_multi_output_insts_;
  int inserted_buffer_count_ = 0;
  int cloned_gate_count_ = 0;
  int swap_pin_count_ = 0;
  int removed_buffer_count_ = 0;
  bool match_cell_footprint_ = false;
  std::string path_group_;

  // Equivalence classes over the link cells, owned by equiv_cell_groups_ (a
  // deque so the classes keep stable addresses).  No dont_use filtering;
  // callers of equivCells apply dont_use_.  Cells with no equivalents are not
  // in equiv_cells_.  Belongs in dbSta, but cannot move there until the two
  // dont_use fields are unified.
  bool equiv_cells_made_ = false;
  std::unordered_map<sta::LibertyCell*, sta::LibertyCellSeq*> equiv_cells_;
  std::deque<sta::LibertyCellSeq> equiv_cell_groups_;

  // Slack map variables.
  // This is the minimum length of wire that is worth while to split and
  // insert a buffer in the middle of. Theoretically computed using the smallest
  // drive cell (because larger ones would give us a longer length).
  float max_wire_length_ = 0;
  float worst_slack_nets_percent_ = 10;
  std::map<const sta::Net*, sta::Slack> net_slack_map_;

  std::unordered_map<sta::LibertyCell*, std::optional<float>>
      cell_leakage_cache_;

  sta::InstanceSet inserted_buffer_set_;
  sta::InstanceSet all_inserted_buffer_set_;
  sta::InstanceSet removed_buffer_set_;

  dpl::Opendp* opendp_ = nullptr;

  // "factor debatable"
  static constexpr float tgt_slew_load_cap_factor = 10.0;

  // Use actual input slews for accurate delay/slew estimation
  std::unordered_map<sta::LibertyPort*, InputSlews> input_slew_map_;

  std::unique_ptr<OdbCallBack> db_cbk_;
  // Made by the first placementDensity() call on a block, and dropped by
  // releasePlacementDensityGrid().
  std::unique_ptr<PlacementDensityGrid> density_grid_;

  // Restrict default sizing such that one sizing move cannot increase area or
  // leakage by more than 4X.  Subsequent sizing moves can exceed the 4X limit.
  std::optional<double> sizing_area_limit_ = 4.0;
  std::optional<double> sizing_leakage_limit_ = 4.0;
  bool default_sizing_area_limit_set_ = true;
  bool default_sizing_leakage_limit_set_ = true;
  bool sizing_keep_site_ = false;
  bool sizing_keep_vt_ = false;
  bool disable_buffer_pruning_ = false;

  // Clock buffer pattern configuration
  std::string clock_buffer_string_;
  std::string clock_buffer_footprint_;

  // Sizing
  const double default_sizing_cap_ratio_ = 4.0;
  const double default_buffer_sizing_cap_ratio_ = 9.0;
  double sizing_cap_ratio_{default_sizing_cap_ratio_};
  double buffer_sizing_cap_ratio_{default_buffer_sizing_cap_ratio_};

  // VT layer hash
  std::unordered_map<odb::dbMaster*, VTCategory> vt_map_;
  std::unordered_map<size_t, int>
      vt_hash_map_;  // maps hash value to unique int

  std::shared_ptr<ResizerObserver> graphics_;

  // Reroute
  const float kMinResistanceReduction = 0.50f;

  int accepted_move_count_ = 0;
  int rejected_move_count_ = 0;

  // For Elmore slew modeling, see computeSlewShapeFactor()
  float slew_shape_factor_ = 0.0;

  friend class BalanceRowUsage;
  friend class BufferedNet;
  friend class GateCloner;
  friend class PreChecks;
  friend class RecoverPower;
  friend class RepairDesign;
  friend class RepairDesignTestPeer;
  friend class ResizerTestPeer;
  friend class RepairHold;
  friend class SwapArithModules;
  friend class ConcreteSwapArithModules;
  friend class Rebuffer;
  friend class OdbCallBack;
  friend class SetupLegacyBase;
  friend class RepairTargetCollector;
  friend class GlobalSizingPolicy;
  friend class LrSubproblem;
  friend class SweepEngine;
  friend class DelayEstimatorReporter;
};

}  // namespace rsz
