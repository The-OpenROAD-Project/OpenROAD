// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026, The OpenROAD Authors

#include "StaCheck.h"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <span>
#include <string>
#include <utility>
#include <vector>

#include "RegisterUtils.h"
#include "RetimePlacer.h"
#include "db_sta/dbNetwork.hh"
#include "db_sta/dbSta.hh"
#include "est/EstimateParasitics.h"
#include "fmt/format.h"
#include "odb/db.h"
#include "sta/Delay.hh"
#include "sta/Graph.hh"
#include "sta/MinMax.hh"
#include "sta/Scene.hh"
#include "utl/Logger.h"

namespace ret {

namespace {

constexpr int kSlackDigits = 4;
constexpr char kRoundHeader[]
    = " Round | Proposed | Trials | Kept | Class | Unmap | Added |"
      "     Area |         WNS |           TNS |  Viol | Worst";
constexpr char kRoundSubheader[]
    = "       |          |        |      | Moves | Moves |       |"
      "          |             |               |       | Endpoint";

int64_t cellArea(const odb::dbInst* inst)
{
  odb::dbMaster* const master = inst->getMaster();
  return master->isFiller() ? 0 : master->getArea();
}

bool notWorse(const StaSlack& a, const StaSlack& start)
{
  return a.worst >= start.worst - kStaSlackEps
         && a.total >= start.total - kStaSlackEps
         && a.hold_worst >= start.hold_worst - kStaSlackEps
         && a.hold_total >= start.hold_total - kStaSlackEps;
}

std::vector<odb::dbITerm*> sharedNetDrivers(odb::dbBlock* block)
{
  std::vector<odb::dbITerm*> drivers;
  for (odb::dbNet* net : block->getNets()) {
    if (net->getSigType().isSupply() || !hasSecondDriver(net)) {
      continue;
    }
    odb::dbITerm* driver = net->getFirstOutput();
    if (driver != nullptr) {
      drivers.push_back(driver);
    }
  }
  return drivers;
}

StaSlack sceneSlack(sta::dbSta* sta, const sta::Scene* scene)
{
  const sta::MinMax* setup = sta::MinMax::max();
  const sta::MinMax* hold = sta::MinMax::min();
  sta::Slack worst;
  sta::Slack hold_worst;
  sta::Vertex* setup_vertex = nullptr;
  sta::Vertex* hold_vertex = nullptr;
  sta->worstSlack(scene, setup, worst, setup_vertex);
  sta->worstSlack(scene, hold, hold_worst, hold_vertex);
  StaSlack slack;
  slack.worst = sta::delayAsFloat(worst);
  slack.total = sta::delayAsFloat(sta->totalNegativeSlack(scene, setup));
  slack.hold_worst = std::min(sta::delayAsFloat(hold_worst), 0.0f);
  slack.hold_total = sta::delayAsFloat(sta->totalNegativeSlack(scene, hold));
  if (setup_vertex != nullptr) {
    slack.worst_endpoint = sta->getDbNetwork()->pathName(setup_vertex->pin());
  }
  return slack;
}

std::vector<odb::dbInst*> prefix(const std::vector<odb::dbInst*>& slides,
                                 const int count)
{
  const size_t length = std::min(slides.size(), static_cast<size_t>(count));
  return {slides.begin(), slides.begin() + length};
}

}  // namespace

bool keepsTrial(const StaSlack& trial,
                const StaSlack& round_start,
                const StaSlack& start)
{
  for (size_t i = 0; i < trial.scenes.size(); ++i) {
    if (!notWorse(trial.scenes[i], round_start.scenes[i])
        || !notWorse(trial.scenes[i], start.scenes[i])) {
      return false;
    }
  }
  return trial.worst > round_start.worst + kStaSlackEps
         || trial.total > round_start.total + kStaSlackEps;
}

NewCells::NewCells(odb::dbBlock* block)
{
  for (const odb::dbInst* inst : block->getInsts()) {
    registers_ += inst->getMaster()->isSequential();
    initial_area_ += cellArea(inst);
  }
  addOwner(block);
}

void NewCells::inDbInstCreate(odb::dbInst* inst)
{
  created_.insert(inst);
  if (inst->getMaster()->isSequential()) {
    ++registers_;
  }
}

void NewCells::inDbInstDestroy(odb::dbInst* inst)
{
  created_.erase(inst);
  if (inst->getMaster()->isSequential()) {
    --registers_;
  }
}

std::vector<odb::dbInst*> NewCells::inBlockOrder() const
{
  return {created_.begin(), created_.end()};
}

CellChanges NewCells::changes(std::span<odb::dbInst* const> discarded) const
{
  CellChanges result{.added = static_cast<int>(created_.size())};
  for (odb::dbInst* inst : created_) {
    result.area += cellArea(inst);
  }
  for (odb::dbInst* inst : discarded) {
    result.added -= created_.contains(inst);
    result.area -= cellArea(inst);
  }
  return result;
}

StaCheck::StaCheck(sta::dbSta* sta,
                   utl::Logger* logger,
                   RetimePlacer* placer,
                   odb::dbBlock* block,
                   est::IncrementalParasiticsGuard* guard,
                   Discards* discards,
                   Propose propose,
                   Apply apply,
                   Undone undone)
    : sta_(sta),
      logger_(logger),
      placer_(placer),
      block_(block),
      guard_(guard),
      discards_(discards),
      propose_(std::move(propose)),
      apply_(std::move(apply)),
      undone_(std::move(undone)),
      new_cells_(block)
{
}

void StaCheck::warnOtherScene(const StaSlack& slack) const
{
  const sta::SceneSeq& scenes = sta_->scenes();
  const sta::Scene* current = sta_->cmdScene();
  const sta::Scene* failing = nullptr;
  for (size_t i = 0; i < scenes.size(); ++i) {
    const bool fails = slack.scenes[i].worst < -kStaSlackEps;
    if (fails && scenes[i] == current) {
      return;
    }
    if (fails && failing == nullptr) {
      failing = scenes[i];
    }
  }
  if (failing != nullptr) {
    logger_->warn(utl::RET,
                  50,
                  "Scene {} fails timing, but the search reads the current "
                  "scene, {}, which meets it; make the failing one current "
                  "with set_scene.",
                  failing->name(),
                  current->name());
  }
}

void StaCheck::reportStart(const StaSlack& slack, const int violations) const
{
  logger_->report("{}", kRoundHeader);
  logger_->report("{}", kRoundSubheader);
  reportRule();
  Round start;
  start.slack = slack;
  reportRow("start",
            start,
            new_cells_.initialArea(),
            violations,
            /*show_counts=*/false);
}

void StaCheck::reportRow(const std::string& round,
                         const Round& result,
                         const int64_t area_before,
                         const int violations,
                         const bool show_counts) const
{
  const auto count = [show_counts](const int value) {
    return show_counts ? std::to_string(value) : "-";
  };
  const std::string area
      = !show_counts || area_before == 0
            ? "-"
            : fmt::format("{:+.2f}%", 100.0 * result.cells.area / area_before);
  const StaSlack& slack = result.slack;
  logger_->report(
      "{:>6} | {:>8} | {:>6} | {:>4} | {:>5} | {:>5} | {:>5} | "
      "{:>8} | {:>11} | {:>13} | {:>5} | {}",
      round,
      count(result.proposed),
      count(result.trials),
      count(result.kept),
      count(result.kept - result.unmap_moves),
      count(result.unmap_moves),
      count(result.cells.added),
      area,
      slackText(slack.worst),
      slackText(slack.total),
      violations,
      slack.worst_endpoint.empty() ? "-" : slack.worst_endpoint);
}

void StaCheck::reportRule() const
{
  logger_->report("{:->{}}", "", sizeof(kRoundSubheader) - 1);
}

void StaCheck::reportTotals(const Round& totals,
                            const int rounds,
                            const std::string& unmapping_rounds) const
{
  if (totals.unmapped_registers > 0) {
    logger_->info(utl::RET,
                  8,
                  "Unmapped {} {} in accepted trials ({}).",
                  totals.unmapped_registers,
                  totals.unmapped_registers == 1 ? "register" : "registers",
                  unmapping_rounds);
  }
  logger_->info(utl::RET,
                53,
                "Retime: slides {}, rounds {}, WNS {}, TNS {}, registers {}, "
                "placed {}, resized {}.",
                totals.kept,
                rounds,
                slackText(totals.slack.worst),
                slackText(totals.slack.total),
                registerCount(),
                totals.placed.placed,
                totals.placed.resized);
}

std::string StaCheck::slackText(const float slack) const
{
  return sta::delayAsString(slack, kSlackDigits, sta_);
}

void StaCheck::run(const int max_moves)
{
  placer_->prepare();
  shared_drivers_ = sharedNetDrivers(block_);
  const StaSlack start = slack();
  warnOtherScene(start);
  const int64_t initial_area = new_cells_.initialArea();
  Round totals;
  std::string unmapping_rounds;
  int rounds = 0;
  int start_violations = -1;
  int violations = 0;
  int moves_left = max_moves;
  bool table = false;
  bool finished_without_moves = false;
  for (int number = 1;; ++number) {
    Round round = runRound(moves_left, start, start_violations);
    if (round.kept == 0) {
      totals.slack = slack();
      round.slack = totals.slack;
      finished_without_moves = true;
    }
    if (round.proposed > 0) {
      if (!table) {
        reportStart(start, start_violations);
        table = true;
      }
      violations = sta_->endpointViolationCount(sta::MinMax::max());
      reportRow(std::to_string(number),
                round,
                initial_area + totals.cells.area,
                violations);
    }
    totals.proposed += round.proposed;
    totals.trials += round.trials;
    if (round.kept == 0) {
      break;
    }
    ++rounds;
    totals.kept += round.kept;
    totals.unmap_moves += round.unmap_moves;
    totals.unmapped_registers += round.unmapped_registers;
    if (round.unmapped_registers > 0) {
      if (!unmapping_rounds.empty()) {
        unmapping_rounds += ", ";
      }
      unmapping_rounds
          += fmt::format("{} in round {}", round.unmapped_registers, number);
    }
    totals.cells.added += round.cells.added;
    totals.cells.area += round.cells.area;
    totals.placed.placed += round.placed.placed;
    totals.placed.resized += round.placed.resized;
    if (max_moves > 0) {
      moves_left -= round.kept;
      if (moves_left <= 0) {
        break;
      }
    }
  }
  if (!finished_without_moves) {
    totals.slack = slack();
  }
  if (table) {
    violations = sta_->endpointViolationCount(sta::MinMax::max());
    reportRow("final", totals, initial_area, violations);
    reportRule();
  }
  reportTotals(totals, rounds, unmapping_rounds);
}

StaCheck::Round StaCheck::runRound(const int max_moves,
                                   const StaSlack& start,
                                   int& start_violations)
{
  Round round;
  round.slack = slack();
  const StaSlack round_start = round.slack;
  const std::vector<odb::dbInst*> slides = propose_(max_moves);
  int length = static_cast<int>(slides.size());
  round.proposed = length;
  if (length > 0 && start_violations < 0) {
    start_violations = sta_->endpointViolationCount(sta::MinMax::max());
  }
  // The first trial keeps the caller's cap, which may be none; a shorter
  // one is capped at its own length.
  int cap = max_moves;
  while (length > 0) {
    const Trial trial = runTrial(prefix(slides, length), cap, round_start);
    round.proposed = std::max(round.proposed, std::abs(trial.moves.count));
    ++round.trials;
    if (keepsTrial(trial.slack, round_start, start)) {
      keepTrial(trial, round);
      break;
    }
    undoTrial();
    length = cap = length / 2;
  }
  return round;
}

StaCheck::Trial StaCheck::runTrial(const std::vector<odb::dbInst*>& slides,
                                   const int max_moves,
                                   const StaSlack& round_start)
{
  Trial trial;
  trial.slack = round_start;
  odb::dbDatabase::beginEco(block_);
  new_cells_.clear();
  try {
    trial.moves = apply_(slides, max_moves);
    if (trial.moves.count > 0) {
      trial.placed = placer_->placeNewCells(new_cells_.inBlockOrder(), *guard_);
      trial.slack = slack();
    }
  } catch (...) {
    odb::dbDatabase::undoEco(block_);
    throw;
  }
  return trial;
}

void StaCheck::undoTrial()
{
  odb::dbDatabase::undoEco(block_);
  // The next search reads STA arcs: the restored nets need parasitics.
  guard_->update();
  discards_->undo();
  undone_();
}

void StaCheck::keepTrial(const Trial& trial, Round& round)
{
  round.cells = new_cells_.changes(discards_->trialCells());
  discards_->keep();
  odb::dbDatabase::commitEco(block_);
  round.kept = trial.moves.count;
  round.unmap_moves = trial.moves.unmap_moves;
  round.unmapped_registers = trial.moves.unmapped_registers;
  round.slack = trial.slack;
  round.placed = trial.placed;
}

StaSlack StaCheck::slack() const
{
  guard_->update();
  sta::dbNetwork* network = sta_->getDbNetwork();
  for (odb::dbITerm* driver : shared_drivers_) {
    sta_->delaysInvalidFrom(network->dbToSta(driver));
  }
  StaSlack all;
  all.worst = sta::INF;
  for (const sta::Scene* scene : sta_->scenes()) {
    const StaSlack of_scene = sceneSlack(sta_, scene);
    if (of_scene.worst < all.worst) {
      all.worst = of_scene.worst;
      all.worst_endpoint = of_scene.worst_endpoint;
    }
    all.total = std::min(all.total, of_scene.total);
    all.hold_worst = std::min(all.hold_worst, of_scene.hold_worst);
    all.hold_total = std::min(all.hold_total, of_scene.hold_total);
    all.scenes.push_back(of_scene);
  }
  return all;
}

int StaCheck::registerCount() const
{
  return new_cells_.registerCount() - discards_->registerCount();
}

}  // namespace ret
