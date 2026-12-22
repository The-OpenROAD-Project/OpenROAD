// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2022-2025, The OpenROAD Authors

#pragma once

#include <cstddef>
#include <unordered_set>

#include "db_sta/dbNetwork.hh"
#include "db_sta/dbSta.hh"
#include "odb/db.h"
#include "odb/geom.h"
#include "sta/Delay.hh"
#include "sta/Graph.hh"
#include "sta/GraphClass.hh"
#include "sta/Liberty.hh"
#include "sta/LibertyClass.hh"
#include "sta/MinMax.hh"
#include "sta/NetworkClass.hh"
#include "sta/Transition.hh"
#include "utl/Logger.h"

namespace est {
class EstimateParasitics;
}

namespace rsz {

class Resizer;

using Slacks = sta::Slack[sta::RiseFall::index_count][sta::MinMax::index_count];

class RepairHold : public sta::dbStaState
{
 public:
  RepairHold(Resizer* resizer);
  bool repairHold(double setup_margin,
                  double hold_margin,
                  bool allow_setup_violations,
                  // Max buffer count as percent of design instance count.
                  float max_buffer_percent,
                  int max_passes,
                  int max_iterations,
                  bool verbose);
  void repairHold(const sta::Pin* end_pin,
                  double setup_margin,
                  double hold_margin,
                  bool allow_setup_violations,
                  float max_buffer_percent,
                  int max_passes);
  int holdBufferCount() const { return inserted_buffer_count_; }
  void setHoldBufferCount(const int count) { inserted_buffer_count_ = count; }
  // Iterations between rows of the -verbose progress table for a design
  // with endpoint_count timing endpoints. A row's worst hold slack can
  // read every endpoint's slack (OpenSTA's worst slack queue is rebuilt
  // from all endpoints once the endpoints it kept are repaired, as hold
  // repair does in worst-first order), so the rows are spaced to read
  // about 100 endpoints an iteration: every 10 below 2,000 endpoints,
  // endpoint_count / 100 in tens above, at most every 1,000.
  static int printInterval(size_t endpoint_count);
  sta::LibertyCell* reportHoldBuffer();
  sta::LibertyCell* findHoldBuffers(sta::LibertyCellSeq& hold_buffers,
                                    bool error_if_none = true);
  // True if drvr_pin is part of the clock tree proper, i.e. it is in the
  // clock network and (transitively) drives a clock sink.  Hold moves
  // must not touch such nets: that would change clock latency.
  bool isClockTreeDriver(const sta::Pin* drvr_pin);
  void invalidateClockTreePins()
  {
    clk_tree_pins_.clear();
    clk_tree_pins_valid_ = false;
  }

 private:
  void init();
  sta::LibertyCell* findHoldBuffer();
  sta::LibertyCell* selectPrimaryHoldBuffer(
      const sta::LibertyCellSeq& hold_buffers);
  void collectHoldBuffers(sta::LibertyCellSeq& hold_buffers,
                          bool error_if_none = true);
  void filterHoldBuffers(sta::LibertyCellSeq& hold_buffers,
                         bool error_if_none = true);
  bool addMatchingBuffers(const sta::LibertyCellSeq& buffer_list,
                          sta::LibertyCellSeq& hold_buffers,
                          int best_vt_index,
                          odb::dbSite* best_site,
                          bool lib_has_footprints,
                          bool match_site,
                          bool match_vt,
                          bool match_footprint);
  float bufferHoldDelay(sta::LibertyCell* buffer);
  void bufferHoldDelays(sta::LibertyCell* buffer,
                        // Return values.
                        sta::Delay delays[sta::RiseFall::index_count]);
  // Hold slack at `end` of the paths being repaired: the selected path
  // group's under `repair_timing -path_group`, every path's otherwise.
  sta::Slack holdSlack(sta::Vertex* end) const;
  void findHoldViolations(sta::VertexSeq& ends,
                          double hold_margin,
                          // Return values.
                          sta::Slack& worst_slack,
                          sta::VertexSeq& hold_violations);
  bool repairHold(sta::VertexSeq& ends,
                  sta::LibertyCell* buffer_cell,
                  double setup_margin,
                  double hold_margin,
                  bool allow_setup_violations,
                  int max_buffer_count,
                  int max_passes,
                  int max_iterations,
                  bool verbose);
  void repairHoldPass(sta::VertexSeq& hold_failures,
                      sta::LibertyCell* buffer_cell,
                      double setup_margin,
                      double hold_margin,
                      bool allow_setup_violations,
                      int max_buffer_count,
                      bool verbose,
                      int& pass);
  void findClockTreePins();
  void repairEndHold(sta::Vertex* end_vertex,
                     sta::LibertyCell* buffer_cell,
                     double setup_margin,
                     double hold_margin,
                     bool allow_setup_violations);
  // Buffers/resizes from one hold-fix attempt; committed by repairEndHold.
  struct HoldMoveStats
  {
    int buffers = 0;
    int resizes = 0;
  };
  HoldMoveStats makeHoldDelay(sta::Vertex* drvr,
                              sta::PinSeq& load_pins,
                              bool loads_have_out_port,
                              sta::LibertyCell* buffer_cell,
                              const odb::Point& loc);
  bool checkMaxSlewCap(const sta::Pin* drvr_pin);
  void mergeInit(Slacks& slacks);
  void mergeInto(Slacks& from, Slacks& result);

  void printProgress(int iteration, bool force, bool end) const;

  utl::Logger* logger_ = nullptr;
  sta::dbNetwork* db_network_ = nullptr;
  Resizer* resizer_;
  est::EstimateParasitics* estimate_parasitics_ = nullptr;

  // Clock-network pins that drive a clock sink.  Computed lazily.
  std::unordered_set<const sta::Pin*> clk_tree_pins_;
  bool clk_tree_pins_valid_ = false;

  int resize_count_ = 0;
  int inserted_buffer_count_ = 0;
  int cloned_gate_count_ = 0;
  double initial_design_area_ = 0;
  const sta::MinMax* min_ = sta::MinMax::min();
  const sta::MinMax* max_ = sta::MinMax::max();
  const int min_index_ = sta::MinMax::minIndex();
  const int max_index_ = sta::MinMax::maxIndex();
  const int rise_index_ = sta::RiseFall::riseIndex();
  const int fall_index_ = sta::RiseFall::fallIndex();

  static constexpr float hold_slack_limit_ratio_max_ = 0.2;
  // Iterations between rows of the -verbose progress table; see
  // printInterval().
  int print_interval_ = min_print_interval_;
  static constexpr int min_print_interval_ = 10;
  static constexpr int max_print_interval_ = 1000;
};

}  // namespace rsz
