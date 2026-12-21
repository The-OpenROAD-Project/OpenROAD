// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2022-2025, The OpenROAD Authors

#pragma once

#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <limits>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <tuple>
#include <utility>
#include <vector>

#include "BufferSiteFinder.hh"
#include "BufferedNet.hh"
#include "OptimizerTypes.hh"
#include "absl/container/flat_hash_map.h"
#include "db_sta/dbNetwork.hh"
#include "db_sta/dbSta.hh"
#include "odb/geom.h"
#include "sta/ArcDelayCalc.hh"
#include "sta/Delay.hh"
#include "sta/Graph.hh"
#include "sta/Liberty.hh"
#include "sta/LibertyClass.hh"
#include "sta/MinMax.hh"
#include "sta/NetworkClass.hh"
#include "sta/Path.hh"
#include "sta/Scene.hh"
#include "sta/Transition.hh"
#include "utl/Logger.h"

namespace est {
class EstimateParasitics;
}

namespace odb {
class dbNet;
}

namespace rsz {

class Resizer;
class BufferedNet;
class BufferCandidate;
class RebufferPlannerPool;
class SetupLegacyBase;
enum class BufferedNetType;
using BufferedNetPtr = std::shared_ptr<BufferedNet>;
using BufferedNetSeq = std::vector<BufferedNetPtr>;

enum class BufferTreeStageType
{
  kWire,
  kVia,
  kBuffer
};

// One wire, via, or buffer encountered on a planned root-to-load path.
struct BufferTreePathStage
{
  BufferTreeStageType type{BufferTreeStageType::kWire};
  const sta::LibertyCell* buffer_cell{nullptr};
  WireRC wire_rc;
  // Capacitance seen below this stage in the proposed tree.
  float downstream_cap{0.0f};
  // True when the stage drives more than one load branch.
  bool drives_distributed_load{false};
};

// Ordered stages from the planned tree root to one load pin.
struct BufferTreeLoadPath
{
  const sta::Pin* load_pin{nullptr};
  std::vector<BufferTreePathStage> stages;

  // True when a buffer stage follows the stage at index.
  bool hasBufferAfter(size_t index) const;
};

// Buffer-tree proposal with the paths and loading needed for MT scoring.
struct RebufferTreePlan
{
  // Planner-owned tree kept alive until the candidate is applied.
  BufferedNetPtr tree;
  sta::Net* flat_net{nullptr};
  sta::Pin* driver_pin{nullptr};
  sta::Instance* parent{nullptr};
  const sta::Pin* target_load_pin{nullptr};
  // Root-to-load paths of every load; the target load's path carries the
  // primary timing estimate, the others the side-load timing.
  std::vector<BufferTreeLoadPath> load_paths;
  float tree_input_cap{0.0f};
  // Driver pin slack of the tree minus that of the current net.
  float driver_slack_gain{0.0f};
  // The anchor tree: the lineage of top-ranked options through the beam
  // rounds, kept in a reserved slot and exempt from the score gates.  Its
  // selector is the top-K one, so it is not the tree the serial Rebuffer would
  // build.
  bool anchor_tree{false};
  int buffer_count{0};
  int load_count{0};

  // The load path of load_pin, or nullptr when the tree does not reach it.
  const BufferTreeLoadPath* loadPath(const sta::Pin* load_pin) const;
  // The load path of the target load, or nullptr when the tree does not reach
  // it.
  const BufferTreeLoadPath* targetPath() const;
};

// Plans and applies timing-driven buffer trees for a driver net.
class Rebuffer : public sta::dbStaState
{
 public:
  Rebuffer(Resizer* resizer);
  ~Rebuffer() override;
  void fullyRebuffer(sta::Pin* user_pin = nullptr);
  void rebufferNet(const sta::Pin* drvr_pin);
  // Prepare makeRebufferTreePlans() on `corner`.  A worker planner gets its own
  // delay calculator, because OpenSTA's keeps per-call scratch state.
  void initForPlanning(sta::Scene* corner, bool worker = false);

  // The warnings a worker planner counted instead of logging them, by
  // message ID (see countWorkerWarning()).
  const std::map<int, int>& workerWarningCounts() const
  {
    return worker_warning_counts_;
  }
  // The driver's net as a BufferedNet on the planner's corner, or nullptr
  // with a warning when the driver cannot be buffered.  Main thread only: the
  // global-route reader behind it is not thread-safe.
  BufferedNetPtr makeBufferedNet(const sta::Pin* drvr_pin);
  // Tree plans over a net from makeBufferedNet().  The caller keeps the
  // required times current; the planner reads them without an STA refresh.
  std::vector<RebufferTreePlan> makeRebufferTreePlans(
      const sta::Pin* drvr_pin,
      BufferedNetPtr net,
      const sta::Pin* target_load_pin,
      int max_plans);
  // Materialize a scored tree in OpenDB and return its inserted-buffer count.
  // Appends each inserted buffer to `inserted_buffers` when it is given.
  int applyRebufferTreePlan(const RebufferTreePlan& plan,
                            const char* instance_base_name,
                            std::vector<sta::Instance*>* inserted_buffers
                            = nullptr);

 protected:
  // find_max_wire_length is false for a worker planner (see
  // initForPlanning()).
  void init(bool find_max_wire_length = true);
  void initOnCorner(sta::Scene* corner);

  void annotateLoadSlacks(BufferedNetPtr& tree, sta::Vertex* root_vertex);
  void annotateTiming(const BufferedNetPtr& tree);
  BufferedNetPtr stripTreeBuffers(const BufferedNetPtr& tree);
  BufferedNetPtr resteiner(const BufferedNetPtr& tree);
  BufferedNetPtr bufferForTiming(const BufferedNetPtr& tree,
                                 bool allow_topology_rewrite = true);
  BufferedNetPtr recoverArea(const BufferedNetPtr& root,
                             FixedDelay slack_target,
                             float alpha);

  void setPin(sta::Pin* drvr_pin);

  std::tuple<sta::Delay, sta::Delay, sta::Slew> drvrPinTiming(
      const BufferedNetPtr& bnet);
  FixedDelay slackAtDriverPin(const BufferedNetPtr& bnet);
  // Timing of the driver arc on transition `rf` if the driver were `cell`
  // driving `tree_cap`; the correction includes the extra delay a larger
  // input capacitance adds to the previous stage.  All zero with no
  // out_port when the path starts at the driver pin; empty when `cell` has
  // no equivalent arc.
  struct CellArcTiming
  {
    sta::Delay delay = 0.0;
    sta::Delay correction = 0.0;
    sta::Slew slew = 0.0;
    sta::LibertyPort* out_port = nullptr;
  };
  std::optional<CellArcTiming> cellArcTiming(const sta::RiseFall* rf,
                                             sta::LibertyCell* cell,
                                             float tree_cap);
  // The driver arc's input slew and the drive resistance of the previous
  // stage, which cellArcTiming() needs for every candidate cell.
  struct DriverArcContext
  {
    sta::Slew in_slew = 0.0;
    float prev_drive_resistance = 0.0;
  };
  const DriverArcContext& driverArcContext(const sta::RiseFall* rf,
                                           const sta::Path* driver_path,
                                           const sta::TimingArc* driver_arc,
                                           const sta::Edge* driver_edge);
  // The arc of `cell` equivalent to the driver arc on `rf`; arc is null when
  // `cell` has none.
  struct CellArc
  {
    const sta::TimingArc* arc = nullptr;
    sta::LibertyPort* from = nullptr;
    sta::LibertyPort* out_port = nullptr;
  };
  CellArc cellArc(const sta::RiseFall* rf,
                  sta::LibertyCell* cell,
                  const sta::TimingArc* driver_arc);
  // Forget the driver arc data cached for the previous net.
  void clearDriverArcCache();
  // Slack at the driver pin if the driver were resized to `cell`, including
  // the extra delay a larger input capacitance adds to the previous stage.
  // Empty when `cell` has no equivalent arc or violates slew or capacitance
  // limits.
  std::optional<FixedDelay> slackWithDriverCell(const BufferedNetPtr& bnet,
                                                sta::LibertyCell* cell);
  // The worst slack left on a load that resizing the driver to `cell` slows
  // through the larger capacitance on the nets of its inputs; INF when it
  // slows none.
  FixedDelay upstreamSideLoadSlack(sta::LibertyCell* cell);
  // `tree` with its first buffer removed and the driver wired straight to
  // the buffer's load, when only wires lie between the driver and that
  // buffer; nullptr otherwise.  An upsized driver can then take the
  // buffer's place.
  BufferedNetPtr withoutFirstBuffer(const BufferedNetPtr& tree);
  // `timing_tree` area-recovered with no slack floor, the cheapest driver
  // sizing candidate; nullptr when `area_tree` has no buffers, as nothing is
  // cheaper than a buffer-free tree.
  BufferedNetPtr cheapestTree(const BufferedNetPtr& timing_tree,
                              const BufferedNetPtr& area_tree);
  // Append to `trees` each of its trees without its first buffer.
  void appendWithoutFirstBuffer(std::vector<BufferedNetPtr>& trees);
  // Rejects candidate trees that collapse a buffered timing tree into a flat
  // high-fanout root net, which looks fast under zero-via placement RC but
  // blows up under detailed routing via resistance.
  class CollapseGuard
  {
   public:
    CollapseGuard(const BufferedNetPtr& timing_tree, float fanout_limit);
    // True when `tree` has fewer buffers than the timing tree and its root
    // drives more sinks than both max_flat_fo_ and the timing tree's root.
    bool collapses(const BufferedNetPtr& tree) const;

   private:
    // Buffers in the timing tree; only a timing tree with buffers can be
    // collapsed by a candidate.
    int timing_buffers_;
    // Sinks the driver sees directly in the timing tree; a candidate root
    // at or below this fanout adds no new flat load.
    int timing_root_fo_;
    // Largest root fanout a collapsed candidate may keep: the constant, but
    // at most half the net's max_fanout limit (never below 2).
    int max_flat_fo_;
  };
  // Remove from `cells` (sparing `current_cell`) every cell that raises the
  // setup input capacitance on a failing input net of `drvr_inst`, on a
  // transition whose pin load has already grown past kCapGrowthLimit from
  // resizes since the last timing refresh.
  void dropCapGrowthCells(sta::Instance* drvr_inst,
                          const sta::LibertyCell* current_cell,
                          sta::LibertyCellSeq& cells);
  // Pin load (farads) of a net per transition, indexed by RiseFall::index():
  // the input pins plus set_load, without wire parasitics.
  using PinLoad = std::array<float, sta::RiseFall::index_count>;
  // Per transition, indexed by RiseFall::index(): whether a net's pin load
  // has grown past kCapGrowthLimit.
  using PinLoadGrown = std::array<bool, sta::RiseFall::index_count>;
  // Input ports of one instance the cap growth guard holds, each with the
  // transitions over the limit.
  using CappedPorts
      = std::vector<std::pair<const sta::LibertyPort*, PinLoadGrown>>;
  // Input ports of `drvr_inst` on failing nets whose pin load grew past
  // kCapGrowthLimit since the last timing refresh; empty when the guard
  // holds no candidate cell of `drvr_inst`.
  CappedPorts cappedInputPorts(sta::Instance* drvr_inst);
  // Key: flat net of an input pin of one instance.
  // Value: the net's pin load.
  using NetPinLoads = absl::flat_hash_map<const odb::dbNet*, PinLoad>;
  // Pin load of each input net of `drvr_inst`.  It leaves out wire
  // parasitics, which replaceCell() deletes until the net is re-estimated.
  NetPinLoads inputNetPinLoads(sta::Instance* drvr_inst) const;
  // Add the change from `before` to `after` of each input net's pin load
  // around one resize to that net's cap growth since the last timing
  // refresh.
  void recordCapGrowth(const NetPinLoads& before, const NetPinLoads& after);
  // Buffer the net from scratch, timing and area recovery alike, as though
  // the driver were `cell`.  Returns the timing and area-recovered trees;
  // both null when `cell` cannot be planned for.
  std::pair<BufferedNetPtr, BufferedNetPtr> planForDriverCell(
      const BufferedNetPtr& unbuffered_tree,
      sta::LibertyCell* cell,
      FixedDelay relaxation);
  // The cells driver sizing may choose for one driver, the leakage the
  // driver and its buffers may reach together, and the area-upsize hurdle.
  struct DriverChoices
  {
    sta::LibertyCellSeq cells;
    // Limit on driver + buffer leakage; nullopt when no limit applies.
    std::optional<float> leakage_budget;
    // Leakage of the current driver with the reference tree; equal-area
    // swaps on a passing net may not exceed it.
    std::optional<float> reference_leakage;
    // Gate delay that scales areaUpsizeHurdle(); zero on a critical net,
    // which pays no hurdle.
    sta::Delay hurdle_delay = 0.0f;
  };
  // The candidate trees for one net, with the slack of each tree for each
  // driver cell and the side-load slack of each cell computed on first use.
  // planTreesForBestDriver(), bestSlackWithDriver(), and
  // chooseTreeAndDriver() share them.
  struct TreeDriverEvaluation
  {
    explicit TreeDriverEvaluation(const std::vector<BufferedNetPtr>& trees)
        : trees(trees)
    {
    }
    const std::vector<BufferedNetPtr>& trees;
    // The only cell that may drive the area tree when it is collapsed (the
    // current driver); nullptr when any cell may.
    const sta::LibertyCell* area_tree_cell = nullptr;
    // Buffer leakages of each tree, indexed like `trees`.
    std::vector<std::optional<std::vector<float>>> buffer_leakages;
    // Key: (driver cell, index into `trees`).
    // Value: slack of that tree driven by that cell; nullopt if infeasible.
    absl::flat_hash_map<std::pair<const sta::LibertyCell*, size_t>,
                        std::optional<FixedDelay>>
        slacks;
    // Key: candidate driver cell.
    // Value: worst upstream side-load slack after resizing to that cell.
    absl::flat_hash_map<const sta::LibertyCell*, FixedDelay> side_load_slacks;
  };
  // The trees planForDriverCell() builds for the one of `choices` that
  // improves the timing tree (at kTimingTreeIndex of `eval`) the most, net of
  // the area-upsize hurdle, while respecting upstream side-load slack; both
  // null when no cell does.
  std::pair<BufferedNetPtr, BufferedNetPtr> planTreesForBestDriver(
      const BufferedNetPtr& unbuffered_tree,
      sta::LibertyCell* current_cell,
      const DriverChoices& choices,
      FixedDelay relaxation,
      TreeDriverEvaluation& eval);
  // The cells `current_cell` may be resized to, with leakage limits measured
  // against `current_cell` driving `reference_tree`.
  DriverChoices driverChoices(sta::LibertyCell* current_cell,
                              const BufferedNetPtr& reference_tree);
  // Leakage of each buffer of `tree` in visit order; nullopt when a buffer
  // has no leakage data.
  std::optional<std::vector<float>> bufferLeakages(const BufferedNetPtr& tree);
  // Leakage of `cell` driving a tree with `buffer_leakages`; nullopt when a
  // cell has no leakage data.
  std::optional<float> netLeakage(
      sta::LibertyCell* cell,
      const std::optional<std::vector<float>>& buffer_leakages);
  // netLeakage() of `cell` driving tree `tree_index` of `eval`.
  std::optional<float> treeNetLeakage(TreeDriverEvaluation& eval,
                                      sta::LibertyCell* cell,
                                      size_t tree_index);
  bool withinLeakageBudget(TreeDriverEvaluation& eval,
                           const DriverChoices& choices,
                           sta::LibertyCell* cell,
                           size_t tree_index);
  // Whether `cell` driving tree `tree_index` keeps the net leakage within
  // choices.reference_leakage, which equal-area swaps on a passing net must.
  bool withinReferenceLeakage(TreeDriverEvaluation& eval,
                              const DriverChoices& choices,
                              sta::LibertyCell* current_cell,
                              sta::LibertyCell* cell,
                              size_t tree_index);
  std::optional<FixedDelay> slackWithDriverCell(TreeDriverEvaluation& eval,
                                                sta::LibertyCell* cell,
                                                size_t tree_index);
  FixedDelay upstreamSideLoadSlack(TreeDriverEvaluation& eval,
                                   sta::LibertyCell* cell);
  // Delay hurdle subtracted from candidate slack on non-critical failing nets
  // when `cell` grows driver area above `current_cell`, scaled by
  // `hurdle_delay`.  Zero-area/smaller swaps (e.g. VT upgrades) and critical
  // nets (zero `hurdle_delay`) incur zero hurdle.
  FixedDelay areaUpsizeHurdle(const sta::LibertyCell* current_cell,
                              const sta::LibertyCell* cell,
                              sta::Delay hurdle_delay) const;
  // The highest hurdle-adjusted slack any of the trees reaches with the
  // current driver or one of `choices` whose upstream side loads keep that
  // slack less `relaxation`.
  FixedDelay bestSlackWithDriver(TreeDriverEvaluation& eval,
                                 sta::LibertyCell* current_cell,
                                 const DriverChoices& choices,
                                 FixedDelay relaxation);
  // Pick the smallest (tree + driver) area among the candidate trees and the
  // driver `choices` whose slack meets `slack_target`.  Returns the chosen
  // tree and sets `chosen_cell`; returns nullptr when no combination meets
  // the target.
  BufferedNetPtr chooseTreeAndDriver(TreeDriverEvaluation& eval,
                                     sta::LibertyCell* current_cell,
                                     const DriverChoices& choices,
                                     FixedDelay slack_target,
                                     sta::LibertyCell*& chosen_cell);
  // With -rebuffer_size_driver, choose between `area_tree` and alternative
  // trees derived from `timing_tree`, each with every size of the driver of
  // `drvr_pin`.  `hurdle_delay` scales areaUpsizeHurdle().  Sets chosen_cell
  // to the selected replacement cell (or nullptr if unchanged) and
  // baseline_tree to the tree the net keeps with the current driver, without
  // mutating the netlist so callers can plan on worker threads.  Returns the
  // tree to export.
  BufferedNetPtr sizeDriverWithTree(const sta::Pin* drvr_pin,
                                    const BufferedNetPtr& unbuffered_tree,
                                    const BufferedNetPtr& timing_tree,
                                    const BufferedNetPtr& area_tree,
                                    FixedDelay slack_target,
                                    sta::Delay hurdle_delay,
                                    sta::LibertyCell*& chosen_cell,
                                    BufferedNetPtr& baseline_tree);
  // Per-driver planning inputs and outputs for one same-level batch in
  // fullyRebuffer(): main thread populates original/unbuffered trees, worker
  // threads fill area/chosen trees and chosen_cell against the read-only
  // level-start timing snapshot, and main thread commits in original order.
  struct DriverPlan
  {
    int iter{0};
    sta::Pin* drvr_pin{nullptr};
    odb::dbNet* db_net{nullptr};
    // Whether the driver's slack at pass start lies within the critical
    // band; such a failing driver pays no area hurdle.
    bool start_critical{false};
    BufferedNetPtr original_tree{};
    BufferedNetPtr unbuffered_tree{};
    BufferedNetPtr area_tree{};
    BufferedNetPtr chosen_tree{};
    // Tree the net keeps with the current driver if chosen_cell cannot be
    // placed.
    BufferedNetPtr baseline_tree{};
    sta::LibertyCell* chosen_cell{nullptr};
    // Planner that planned this driver.  A worker planner does not see the
    // resizes committed earlier in the batch, which the cap growth guard
    // reads.
    const Rebuffer* planner{nullptr};
    bool area_recovery_failed{false};
    bool import_failed{false};
    std::vector<const sta::Pin*> inner_import_failed_pins{};
  };
  // Claims drivers from jobs via next_job and computes buffer/sizing plans
  // without mutating ODB or STA.  Stored slacks at or below `critical_limit`
  // lie within the critical band; there is none when it is unset.
  void planDrivers(std::vector<DriverPlan>& jobs,
                   std::atomic<size_t>& next_job,
                   const std::optional<FixedDelay>& critical_limit);
  // Plans one driver of planDrivers().
  void planDriver(DriverPlan& job,
                  const std::optional<FixedDelay>& critical_limit);
  // Commits planned buffer trees and driver resizes to ODB in original driver
  // order, recording edited loads.  A driver a worker planned is planned
  // again first when the cap growth guard holds one of its inputs, so the
  // result does not depend on the thread count.
  void commitDrivers(
      std::vector<DriverPlan>& jobs,
      const std::optional<FixedDelay>& critical_limit,
      const std::function<void(const BufferedNetPtr&)>& record_loads,
      const std::function<void(int)>& print_progress_through);
  // Emits final progress, worker warning summary, sizing summary, and debug
  // runtime counters for fullyRebuffer().
  void finishFullyRebuffer(size_t total_pins,
                           double sta_runtime,
                           const RebufferPlannerPool& planners);
  std::optional<FixedDelay> evaluateOption(const BufferedNetPtr& option,
                                           // Only used for debug print.
                                           int index);

  float maxSlewMargined(float max_slew);
  float maxCapMargined(float max_cap);
  // True when `cap` exceeds the margined max capacitance of `port` in any
  // scene.  `cap` is the load in the command scene, also for the limits of
  // the other scenes.
  bool exceedsMaxCap(const sta::LibertyPort* port, float cap);

  bool loadSlewSatisfactory(sta::LibertyPort* driver,
                            const BufferedNetPtr& bnet);

  FixedDelay bufferDelay(sta::LibertyCell* cell,
                         const sta::RiseFallBoth* rf,
                         float load_cap);

  BufferedNetPtr addWire(const BufferedNetPtr& p,
                         odb::Point wire_end,
                         int wire_layer,
                         int level = -1);

  BufferedNetPtr importBufferTree(
      const sta::Pin* drvr_pin,
      const sta::Scene* corner,
      std::vector<const sta::Pin*>* failed_inner_pins = nullptr);
  // Reports a failed bnet import (RSZ 2002 for inner buffers, else RSZ 2001).
  void reportBnetFailure(const sta::Pin* pin, bool inner);
  BufferedNetPtr cloneBufferedNetTree(const BufferedNetPtr& tree);
  // Appends the stages from the root to every load of tree.
  void buildLoadPaths(const BufferedNetPtr& tree,
                      std::vector<BufferTreePathStage>& prefix,
                      std::vector<BufferTreeLoadPath>& load_paths);
  // Structural identity of a buffer tree: pre-order, type-tagged encoding
  // where pointers identify pins and cells within one planning call.
  using TreeSignature = std::vector<uint64_t>;

  // Encode the tree structure and referenced cells/pins for deduplication.
  TreeSignature treeSignature(const BufferedNetPtr& tree);
  // Append one subtree to that structural encoding.
  void appendTreeSignature(const BufferedNetPtr& tree,
                           TreeSignature& signature);
  // Gate delays of one buffer output port driving a lumped load, memoized on
  // every gateDelays() input (port, scene, load, target slews). The memo is
  // bypassed while annotated input slews are active and cleared by setPin()
  // for each driver.
  const std::array<sta::ArcDelay, sta::RiseFall::index_count>&
  gateDelaysForLoad(sta::LibertyPort* output,
                    const sta::Scene* scene,
                    float load_cap);

  // === Messages =============================================================
  // The messages the serial and the RebufferMt planning share, each with one
  // ID.  The warnings of tree planning may come from a worker planner, which
  // counts them instead.
  void warnTopPortDriver(const sta::Pin* drvr_pin);
  void warnBufferedNetFailed(const sta::Pin* drvr_pin);
  void warnPathTraceFailed(const sta::Pin* load_pin);
  void warnNoDesignRuleSolution();
  void warnNoViableBuffering(const sta::Pin* drvr_pin, int rounds);
  void errorAreaRecoveryFailed();
  void errorAreaRecoveryUnreproducible();
  // True when a worker planner counted the warning `id` instead of logging
  // it, which would make the log depend on the thread schedule.
  bool countWorkerWarning(int id);
  std::map<int, int> worker_warning_counts_;

  // === Option ranking =======================================================
  // A beam option with the measures the rankings compare.
  struct RankedOption
  {
    BufferedNetPtr option;
    // The driver slack evaluateOption() found when the option was selected;
    // the beam keeps it instead of evaluating the option again.
    FixedDelay slack{};
    // No slack transition: the tree is unconstrained and ranks first.
    bool unconstrained{false};
    // Area recovery: the option meets the slack target, and keeps the best
    // slack within slackLossFloor().
    bool meets_target{false};
    bool preserves_best_slack{false};
    TreeSignature signature{};
    // Position in the generated options: the tie-break, so fully tied trees
    // keep their generation order instead of their heap order.
    int index{0};
  };
  // Timing order: unconstrained, slack, cap, area, buffer count.
  static bool timingOrder(const RankedOption& lhs, const RankedOption& rhs);
  // Area-recovery order: meets the target, preserves the best slack, slack
  // among the others, area among the rest, cap, buffer count, slack, index.
  static bool areaOrder(const RankedOption& lhs, const RankedOption& rhs);
  // The slack an option may fall to below best_slack and still preserve it:
  // 1 ps under a negative best slack, 20 ps under a positive one.
  FixedDelay slackLossFloor(FixedDelay best_slack) const;
  // The timing options ranked by driver slack, each with the slack it was
  // evaluated at: the single best when max_plans is 1, as the serial Rebuffer
  // picks, else the max_plans best.
  std::vector<RankedOption> selectTimingOptions(const BufferedNetSeq& top_opts,
                                                int max_plans);
  std::vector<RankedOption> bufferForTimingTopK(const BufferedNetPtr& tree,
                                                bool allow_topology_rewrite,
                                                int max_plans);
  // The max_plans best area-recovered options of root that meet
  // slack_target, else the one with the best slack.
  std::vector<RankedOption> recoverAreaTopK(const BufferedNetPtr& root,
                                            FixedDelay slack_target,
                                            float alpha,
                                            int max_plans,
                                            bool strict_assured = true);
  // Keep the anchor in a beam of selected options: it replaces its
  // structural twin, else the last slot or a free one.
  static void keepAnchorTree(const std::vector<RankedOption>& ranked_options,
                             const RankedOption& anchor,
                             const TreeSignature& anchor_signature,
                             int plan_limit,
                             std::vector<RankedOption>& selected_options);

  // === RebufferMt tree planning (makeRebufferTreePlans) =====================
  // What one call plans for; the beam helpers read it when they turn a tree
  // into a RebufferTreePlan.
  struct PlanRequest
  {
    const sta::Pin* drvr_pin{nullptr};
    const sta::Pin* target_load_pin{nullptr};
    sta::Net* flat_net{nullptr};
    sta::Instance* parent{nullptr};
    FixedDelay original_slack{};
  };

  // Convert a buffered-net tree to an estimate-ready plan.
  RebufferTreePlan makePlanFromTree(const BufferedNetPtr& tree,
                                    const PlanRequest& request);
  // Drop trees that repeat an earlier tree's structure and record the
  // signature of the others.
  std::vector<RankedOption> uniqueTreeOptions(
      std::vector<RankedOption> options);
  // The plan_limit best trees by driver slack; the anchor keeps a slot.
  std::vector<RankedOption> limitTimingOptions(
      std::vector<RankedOption> options,
      const RankedOption& anchor,
      int plan_limit);
  // The plan_limit best area-recovered trees that meet slack_target; the
  // anchor keeps a slot.
  std::vector<RankedOption> limitAreaOptions(std::vector<RankedOption> options,
                                             FixedDelay slack_target,
                                             const RankedOption& anchor,
                                             int plan_limit);
  // The slack a tree may give back to area recovery.
  FixedDelay areaRecoveryTarget(const BufferedNetPtr& tree);
  // Three rounds of timing-driven buffering over the beam.  Returns false
  // when a round finds no viable tree.  anchor follows the top-ranked option
  // of the previous anchor's expansion.
  bool runTimingBeam(const BufferedNetPtr& bnet,
                     const sta::Pin* drvr_pin,
                     bool allow_topology_rewrite,
                     int plan_limit,
                     std::vector<RankedOption>& beam,
                     RankedOption& anchor);
  // Five rounds of area recovery over the beam, the anchor tree recovered
  // against its own target.
  void runAreaRecoveryBeam(int plan_limit,
                           std::vector<RankedOption>& beam,
                           RankedOption& anchor);
  // Convert the surviving beam options to scored tree proposals.
  std::vector<RebufferTreePlan> plansFromBeam(
      const std::vector<RankedOption>& beam,
      const RankedOption& anchor,
      const PlanRequest& request,
      int plan_limit);
  // Annotate every node of root with its arrival delay from the driver and
  // return the slack target area recovery works against: -INF when the tree
  // is unconstrained.
  FixedDelay annotateArrivalDelays(const BufferedNetPtr& root,
                                   FixedDelay slack_target);
  // Every tree that drops or downsizes buffers of root while each node keeps
  // the slack alpha sets between its current slack and slack_target.  With
  // strict_assured, a node without such an option is an error.  Otherwise the
  // tree yields no option.
  BufferedNetSeq areaRecoveryOptions(const BufferedNetPtr& root,
                                     FixedDelay slack_target,
                                     float alpha,
                                     bool strict_assured);

  bool insertBufferOptions(BufferedNetSeq& opts,
                           int level,
                           int next_segment_wl = 0,
                           bool area_oriented = false,
                           FixedDelay slack_threshold = FixedDelay::ZERO,
                           BufferedNet* exemplar = nullptr,
                           bool strict_assured = true);

  void insertAssuredOption(BufferedNetSeq& opts,
                           BufferedNetPtr assured_opt,
                           int level);

  std::vector<sta::Instance*> collectImportedTreeBufferInstances(
      sta::Pin* drvr_pin,
      const BufferedNetPtr& imported_tree);
  // Appends each inserted buffer to `inserted_buffers` when it is given.
  int exportBufferTree(const BufferedNetPtr& choice,
                       sta::Net* net,  // output of buffer.
                       int level,
                       sta::Instance* parent_in,
                       const char* instance_base_name,
                       std::vector<sta::Instance*>* inserted_buffers = nullptr);

  void printProgress(int iteration, bool force, bool end, int remaining) const;

  int fanout(sta::Vertex* vertex) const;
  int wireLengthLimitImpliedByLoadSlew(sta::LibertyCell*);
  int wireLengthLimitImpliedByMaxCap(sta::LibertyCell*);
  int wireLengthStepForLayer(int layer);

  BufferedNetPtr attemptTopologyRewrite(const BufferedNetPtr& node,
                                        const BufferedNetPtr& left,
                                        const BufferedNetPtr& right,
                                        float best_cap);

  float findBufferLoadLimitImpliedByDriverSlew(sta::LibertyCell* cell);
  void characterizeBuffers();

  struct BufferSize
  {
    sta::LibertyCell* cell;
    FixedDelay intrinsic_delay;
    float margined_max_cap;
    float driver_resistance;

    struct Asymptotics
    {
      // asymptotic parameters when buffering long wires
      float buffer_spacing;
      float delay_per_meter;
      float delay_per_farad;
      float input_cap;
    };
    // -1 for `set_wire_rc` values
    std::map<int, Asymptotics> long_wire_asymptotics;
  };

  sta::Delay characterizationDelay(BufferSize& size, float load_cap);
  void findLongWireAsymptotics(int layer, Rebuffer::BufferSize& size);

  // `size` at `location`, or where -pnr_aware sites it (see
  // adjustBufferLocation()), driving `head` through a wire on `layer`; nullptr
  // when it cannot drive that load or -pnr_aware declines it.
  BufferedNetPtr bufferAt(const BufferedNetPtr& head,
                          odb::Point location,
                          int layer,
                          BufferSize& size);
  // `count` buffers of `size` evenly spaced from `head` toward
  // `target_location`, except that the stage reaching `target_location` is
  // `upstream_fraction` of the others; nullptr when a buffer cannot drive
  // its stage or -pnr_aware declines one.
  BufferedNetPtr evenlySpacedChain(const BufferedNetPtr& head,
                                   odb::Point target_location,
                                   int layer,
                                   BufferSize& size,
                                   int count,
                                   float upstream_fraction);
  bool bufferSizeCanDriveLoad(const BufferSize& size,
                              const BufferedNetPtr& bnet,
                              int extra_wire_length = 0);

  bool hasTopLevelOutputPort(sta::Net* net);
  int rebufferPin(const sta::Pin* drvr_pin,
                  std::vector<sta::Instance*>* inserted_buffers = nullptr);

  ////////////////////////////////////////////////////////////////
  // PNR-aware rebuffering.  All of this is inert unless
  // `repair_timing -pnr_aware` is given on a globally routed design.

  // Site for a buffer costed at `desired` that drives `driven`: the emptiest
  // GCell near it inside driverLoadBoxes(`driven`) at or under the ceiling
  // their mean congestion sets, with room for it (see
  // BufferSiteFinder::siteInBox()). Nothing when no GCell qualifies, and the
  // caller drops the candidate.
  std::optional<odb::Point> adjustBufferLocation(const odb::Point& desired,
                                                 sta::LibertyCell* buffer_cell,
                                                 const BufferedNetPtr& driven);

  // The boxes between the net's driver and the pins a buffer driving `driven`
  // would drive: its loads, and the inputs of the buffers below it. Nothing
  // without a driver location or a pin.
  std::optional<BufferSiteFinder::DriverLoadBoxes> driverLoadBoxes(
      const BufferedNetPtr& driven) const;

  // Whether a pin left with no buffering solution is expected rather than worth
  // a warning: true under -pnr_aware, which declines candidates with nowhere
  // acceptable to stand.
  bool pnrDeclinesCandidates() const;

  utl::Logger* logger_ = nullptr;
  sta::dbNetwork* db_network_ = nullptr;
  Resizer* resizer_ = nullptr;
  est::EstimateParasitics* estimate_parasitics_ = nullptr;

  std::vector<BufferSize> buffer_sizes_;
  std::map<sta::LibertyCell*, BufferSize*> buffer_sizes_index_;

  // Electrical inputs that uniquely identify a cached buffer delay lookup.
  struct BufferDelayKey
  {
    const sta::LibertyPort* port{nullptr};
    const sta::Scene* scene{nullptr};
    float load_cap{0.0f};
    float rise_slew{0.0f};
    float fall_slew{0.0f};
    bool operator==(const BufferDelayKey& other) const = default;
  };

  // Hashes the complete buffer-delay lookup key.
  struct BufferDelayKeyHash
  {
    size_t operator()(const BufferDelayKey& key) const;
  };

  // Reuses gate delays at identical scene, load, and input-slew conditions.
  using BufferDelayCache = absl::flat_hash_map<
      BufferDelayKey,
      std::array<sta::ArcDelay, sta::RiseFall::index_count>,
      BufferDelayKeyHash>;
  BufferDelayCache buffer_delay_cache_;
  std::array<sta::ArcDelay, sta::RiseFall::index_count> uncached_gate_delays_;

  sta::Pin* pin_ = nullptr;
  // Where pin_ stands, one corner of driverLoadBoxes(). Held per planner, since
  // worker planners plan different nets at the same time.
  std::optional<odb::Point> siting_drvr_loc_;
  float fanout_limit_ = 0.0f;
  float drvr_pin_max_slew_ = 0.0f;
  // The net's clock -data_path/-clock_path slew limit (INF if none), applied to
  // every buffering load-slew check so inserted buffers honor it too.
  float net_clk_slew_limit_ = std::numeric_limits<float>::infinity();
  float drvr_load_high_water_mark_ = 0.0f;
  const sta::Scene* corner_ = nullptr;
  sta::LibertyPort* drvr_port_ = nullptr;
  // While planForDriverCell() plans for a driver resize: the cell and its
  // output port that driver timing and slew checks use instead.
  sta::LibertyCell* plan_cell_ = nullptr;
  sta::LibertyPort* plan_port_ = nullptr;
  sta::Path* arrival_paths_[sta::RiseFall::index_count] = {nullptr};
  // cellArcTiming() data for the net being sized, which no candidate cell or
  // tree changes; cleared with arrival_paths_ and for each sized net.
  std::array<std::optional<DriverArcContext>, sta::RiseFall::index_count>
      driver_arc_contexts_;
  absl::flat_hash_map<std::pair<const sta::LibertyCell*, int>, CellArc>
      cell_arcs_;

  // A worker planner's private delay calculator (see initForPlanning); every
  // gate delay this planner computes goes through delayCalc().
  std::unique_ptr<sta::ArcDelayCalc> owned_delay_calc_;
  sta::ArcDelayCalc* delayCalc() const
  {
    return owned_delay_calc_ != nullptr ? owned_delay_calc_.get()
                                        : arc_delay_calc_;
  }

  int resizer_max_wire_length_ = 0;
  double initial_design_area_ = 0.0;
  int print_interval_ = 0;
  int removed_count_ = 0;
  int inserted_count_ = 0;

  // margins in percent
  float slew_margin_ = 20.0f;
  float cap_margin_ = 20.0f;

  const sta::MinMax* min_ = sta::MinMax::min();
  const sta::MinMax* max_ = sta::MinMax::max();

  // Elmore factor for 20-80% slew thresholds.
  static constexpr float elmore_skew_factor_ = 1.39;
  static constexpr float relaxation_factor_ = 0.05;
  // Fraction of the worst slack within which a failing net counts as
  // critical in fullyRebuffer().
  static constexpr float kCriticalSlackBand = 0.1;
  // Growth of a net's pin load from driver resizes since the last timing
  // refresh in fullyRebuffer(), as a fraction of its pin load before them,
  // beyond which a failing net takes no more input capacitance from resizes.
  // Of 10%, 20%, 40% and no limit, 20% gave the best mean final Fmax on two
  // large designs (median of five GPL seeds; +1.7% over master before the
  // driver sizing work, vs +0.7%, +1.2% and +1.3%); the spread between seeds
  // is larger than these gaps.
  static constexpr float kCapGrowthLimit = 0.2f;
  // Required delay improvement (as a fraction of driver gate delay per unit
  // relative driver area increase) for geometric driver upsizing on
  // non-critical failing nets: a cell of twice the area must gain a quarter
  // of the gate delay.  Not tuned; buffer_varying_lengths_size_driver shows
  // its cost on single paths.
  static constexpr float kAreaUpsizeHurdle = 0.25f;
  // Maximum direct sink count under the first buffer for withoutFirstBuffer():
  // removing a buffer moves its sinks onto the driver, so only a buffer that
  // feeds a chain or a two-way split is removed.  Not tuned.
  static constexpr int kMaxWithoutFirstBufFanout = 2;
  // Maximum direct sink count allowed when collapsing a buffered timing tree
  // during driver sizing, well below the 36-sink flat port-buffer net that
  // cost most of asap7/aes's TNS after routing.  Not tuned.
  static constexpr int kMaxFlatCollapseFanout = 8;
  // Indexes of the area and timing trees in the candidate trees of
  // sizeDriverWithTree(); best-driver planning reuses the memoized slacks of
  // the timing tree.
  static constexpr size_t kAreaTreeIndex = 1;
  static constexpr size_t kTimingTreeIndex = 2;

  // Minimum filtered driver count to enable multi-threaded level planning.
  static constexpr size_t kMinParallelDrivers = 1000;

  // Debug runtime accumulators (seconds) for bufferForTiming and recoverArea.
  double bft_runtime_ = 0;
  double ra_runtime_ = 0;
  double long_wire_stepping_runtime_ = 0;

  // Choose the driver size together with the buffer tree in fullyRebuffer
  // (set_opt_config -rebuffer_size_driver).
  bool size_driver_ = false;
  int driver_resize_count_ = 0;
  double size_ra_runtime_ = 0;
  double size_eval_runtime_ = 0;
  double size_plan_runtime_ = 0;
  // Pin load of a net before the driver resizes since the last timing
  // refresh changed it, and the change they made.
  struct CapGrowth
  {
    // Pin load before the first such resize.
    PinLoad orig_cap{};
    // Signed pin load change since, summed over resizes and tied pins; a
    // downsize gives load back.
    PinLoad added_cap{};
  };
  // Key: flat net of a resized driver's input.
  // Value: its cap growth.
  using NetCapGrowth = absl::flat_hash_map<const odb::dbNet*, CapGrowth>;
  // Cap growth from driver resizes since the last timing refresh, for the
  // kCapGrowthLimit guard; a refresh times those resizes and clears it.
  NetCapGrowth net_cap_growth_;

  friend class rsz::BufferCandidate;
  friend class RebufferTestPeer;
  friend class rsz::SetupLegacyBase;
  friend class Resizer;
};

};  // namespace rsz
