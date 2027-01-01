// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2019-2025, The OpenROAD Authors

// dbSta, OpenSTA on OpenDB

// Network edit function flow
// tcl edit cmd -> dbNetwork -> db -> dbStaCbk -> Sta
// Edits from tcl, Sta api and db edits are all supported.

#include "db_sta/dbSta.hh"

#include <algorithm>  // min
#include <cctype>
#include <cmath>
#include <cstdarg>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <functional>
#include <iterator>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <ranges>
#include <regex>
#include <set>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "DmpCeffLambertWDelayCalc.hh"
#include "boost/json.hpp"
#include "dbSdcNetwork.hh"
#include "db_sta/dbNetwork.hh"
#include "odb/PtrSetMap.h"
#include "odb/db.h"
#include "odb/dbBlockCallBackObj.h"
#include "odb/dbObject.h"
#include "odb/dbTypes.h"
#include "power/Power.hh"
#include "search/Levelize.hh"
#include "sta/ArcDelayCalc.hh"
#include "sta/Clock.hh"
#include "sta/Delay.hh"
#include "sta/DelayCalc.hh"
#include "sta/EquivCells.hh"
#include "sta/Graph.hh"
#include "sta/GraphCmp.hh"
#include "sta/GraphDelayCalc.hh"
#include "sta/LevelizeObserver.hh"
#include "sta/Liberty.hh"
#include "sta/MinMax.hh"
#include "sta/Mode.hh"
#include "sta/Network.hh"
#include "sta/NetworkClass.hh"
#include "sta/ObjectId.hh"
#include "sta/Parasitics.hh"
#include "sta/ParasiticsClass.hh"
#include "sta/Path.hh"
#include "sta/PortDirection.hh"
#include "sta/PowerClass.hh"
#include "sta/Property.hh"
#include "sta/ReportTcl.hh"
#include "sta/Sdc.hh"
#include "sta/Search.hh"
#include "sta/Sta.hh"
#include "sta/StaMain.hh"
#include "sta/Transition.hh"
#include "sta/Units.hh"
#include "tcl.h"
#include "utl/Logger.h"
#include "utl/histogram.h"
#include "utl/validation.h"

////////////////////////////////////////////////////////////////

namespace sta {

namespace {
// Holds the usage information of a specific cell which includes (i) name of
// the cell, (ii) number of instances of the cell, and (iii) area of the cell
// in microns^2.
struct CellUsageInfo
{
  std::string name;
  int count = 0;
  double area = 0.0;
};

// Holds a snapshot of cell usage information at a given stage.
struct CellUsageSnapshot
{
  std::string stage;
  std::vector<CellUsageInfo> cells_usage_info;
};

void tag_invoke(boost::json::value_from_tag,
                boost::json::value& json_value,
                CellUsageInfo const& cell_usage_info)
{
  json_value = {{"name", cell_usage_info.name},
                {"count", cell_usage_info.count},
                {"area", cell_usage_info.area}};
}

void tag_invoke(boost::json::value_from_tag,
                boost::json::value& json_value,
                CellUsageSnapshot const& cell_usage_snapshot)
{
  json_value
      = {{"stage", cell_usage_snapshot.stage},
         {"cell_usage_info",
          boost::json::value_from(cell_usage_snapshot.cells_usage_info)}};
}
}  // namespace

using utl::Logger;
using utl::STA;

class dbStaReport : public sta::ReportTcl
{
 public:
  explicit dbStaReport() = default;

  void setLogger(Logger* logger);
  void warnMsg(int id, const std::string& formatted_msg) override;
  void fileWarnMsg(int id,
                   std::string_view filename,
                   int line,
                   const std::string& formatted_msg) override;
  void errorMsg(int id, const std::string& formatted_msg) override;
  void fileErrorMsg(int id,
                    std::string_view filename,
                    int line,
                    const std::string& formatted_msg) override;
  void criticalMsg(int id, const std::string& formatted_msg) override;
  void fileCriticalMsg(int id,
                       std::string_view filename,
                       int line,
                       const std::string& formatted_msg) override;
  size_t printString(const char* buffer, size_t length) override;

  // Redirect output to filename until redirectFileEnd is called.
  void redirectFileBegin(std::string_view filename) override;
  // Redirect append output to filename until redirectFileEnd is called.
  void redirectFileAppendBegin(std::string_view filename) override;
  void redirectFileEnd() override;
  // Redirect output to a string until redirectStringEnd is called.
  void redirectStringBegin() override;
  const char* redirectStringEnd() override;

 protected:
  void printLine(const char* line, size_t length) override;

  Logger* logger_ = nullptr;
  std::string redirect_string_result_;
};

class dbStaCbk : public odb::dbBlockCallBackObj
{
 public:
  dbStaCbk(dbSta* sta);
  void setNetwork(dbNetwork* network);
  void inDbInstCreate(odb::dbInst* inst) override;
  void inDbInstDestroy(odb::dbInst* inst) override;
  void inDbPostInstRename(odb::dbInst* inst, const char* old_name) override;
  void inDbPostInstParentChange(odb::dbInst* inst) override;
  void inDbModuleCreate(odb::dbModule* module) override;
  void inDbModuleDestroy(odb::dbModule* module) override;
  void inDbInstSwapMasterBefore(odb::dbInst* inst,
                                odb::dbMaster* master) override;
  void inDbInstSwapMasterAfter(odb::dbInst* inst) override;
  void inDbNetDestroy(odb::dbNet* net) override;
  void inDbITermPostConnect(odb::dbITerm* iterm) override;
  void inDbITermPreDisconnect(odb::dbITerm* iterm) override;
  void inDbITermPostConnectModNet(odb::dbITerm* iterm) override;
  void inDbITermDestroy(odb::dbITerm* iterm) override;
  void inDbModITermPostConnect(odb::dbModITerm* moditerm) override;
  void inDbModITermDestroy(odb::dbModITerm* moditerm) override;
  void inDbBTermPostConnect(odb::dbBTerm* bterm) override;
  void inDbBTermPreDisconnect(odb::dbBTerm* bterm) override;
  void inDbBTermPostConnectModNet(odb::dbBTerm* bterm) override;
  void inDbBTermCreate(odb::dbBTerm*) override;
  void inDbBTermDestroy(odb::dbBTerm* bterm) override;
  void inDbBTermSetIoType(odb::dbBTerm* bterm,
                          const odb::dbIoType& io_type) override;
  void inDbBTermSetSigType(odb::dbBTerm* bterm,
                           const odb::dbSigType& sig_type) override;
  // 3DIC: warn + skip for chiplet boundary-port edits (not supported for
  // incremental timing). Returns true when the edit was declined.
  bool decline3DicBoundaryEdit(odb::dbBTerm* bterm, const char* what);
  void inDbModInstCreate(odb::dbModInst* modinst) override;
  void inDbModInstDestroy(odb::dbModInst* modinst) override;
  void inDbModBTermPostConnect(odb::dbModBTerm* modbterm) override;

 private:
  // for inDbInstSwapMasterBefore/inDbInstSwapMasterAfter
  bool swap_master_arcs_equiv_ = false;
  // Neither the old nor the new master has a liberty cell.
  bool swap_master_sta_oblivious_ = false;
  // The old or new cell has Liberty internal pins; replaceCellBefore/After
  // do not clean up or create vertices for those, so handle them explicitly.
  bool swap_master_internal_pins_ = false;

  dbSta* sta_;
  dbNetwork* network_ = nullptr;
  // Cached so the per-edit callbacks don't pay a dynamic_cast each time.
  dbSdcNetwork* sdc_network_ = nullptr;
};

////////////////////////////////////////////////////////////////

void dbStaState::init(dbSta* sta)
{
  sta_ = sta;
  copyState(sta);
  sta->registerStaState(this);
}

dbStaState::~dbStaState()
{
  if (sta_) {
    sta_->unregisterStaState(this);
  }
}

////////////////////////////////////////////////////////////////

namespace {
std::once_flag init_sta_flag;
}

dbSta::dbSta(Tcl_Interp* tcl_interp, odb::dbDatabase* db, utl::Logger* logger)
{
  std::call_once(init_sta_flag, []() { sta::initSta(); });
  sta::registerDelayCalc("dmp_ceff_lambert_w",
                         sta::makeDmpCeffLambertWDelayCalc);
  initVars(tcl_interp, db, logger);
  if (!sta::Sta::sta()) {
    sta::Sta::setSta(this);
  }
}

dbSta::~dbSta()
{
  if (sta::Sta::sta() == this) {
    sta::Sta::setSta(nullptr);
  }
}

void dbSta::initVars(Tcl_Interp* tcl_interp,
                     odb::dbDatabase* db,
                     utl::Logger* logger)
{
  db_ = db;
  db->addObserver(this);
  logger_ = logger;
  makeComponents();
  if (tcl_interp) {
    setTclInterp(tcl_interp);
  }
  db_report_->setLogger(logger);
  db_network_->init(db, logger);
  db_cbk_ = std::make_unique<dbStaCbk>(this);
}

void dbSta::updateComponentsState()
{
  Sta::updateComponentsState();
  for (auto& state : sta_states_) {
    state->copyState(this);
  }
}

void dbSta::registerStaState(dbStaState* state)
{
  sta_states_.insert(state);
}

void dbSta::unregisterStaState(dbStaState* state)
{
  sta_states_.erase(state);
}

std::unique_ptr<dbSta> dbSta::makeBlockSta(odb::dbBlock* block)
{
  auto clone = std::make_unique<dbSta>(tclInterp(), db_, logger_);
  clone->getDbNetwork()->setBlock(block);
  clone->getDbNetwork()->setDefaultLibertyLibrary(
      network_->defaultLibertyLibrary());
  clone->copyUnits(units());
  return clone;
}

////////////////////////////////////////////////////////////////

void dbSta::makeReport()
{
  db_report_ = new dbStaReport();
  report_ = db_report_;
}

void dbSta::makeNetwork()
{
  db_network_ = new class dbNetwork();
  network_ = db_network_;
}

void dbSta::makeSdcNetwork()
{
  sdc_network_ = new dbSdcNetwork(network_);
}

// Extend the default StaLevelizeObserver (Search + GraphDelayCalc forwarding)
// to also invalidate dbSta's driver-vertex cache.
class DbStaLevelizeObserver : public StaLevelizeObserver
{
 public:
  DbStaLevelizeObserver(dbSta* sta, Search* search, GraphDelayCalc* gdc)
      : StaLevelizeObserver(search, gdc), sta_(sta)
  {
  }
  void levelsChangedBefore() override
  {
    StaLevelizeObserver::levelsChangedBefore();
    sta_->invalidateLevelizedDrvrVertices();
  }
  void levelChangedBefore(Vertex* vertex) override
  {
    StaLevelizeObserver::levelChangedBefore(vertex);
    sta_->invalidateLevelizedDrvrVertices();
  }

 private:
  dbSta* sta_;
};

void dbSta::makeObservers()
{
  Sta::makeObservers();
  setLevelizeObserver(
      new DbStaLevelizeObserver(this, search_, graph_delay_calc_));
}

void dbSta::invalidateLevelizedDrvrVertices()
{
  if (drvr_vertices_level_valid_) {
    drvr_vertices_level_valid_ = false;
    levelized_drvr_vertices_.clear();
  }
}

const VertexSeq& dbSta::levelizedDrvrVertices()
{
  ensureLevelized();
  if (!drvr_vertices_level_valid_) {
    Graph* g = graph();
    // Approx half of vertices are drivers.
    levelized_drvr_vertices_.reserve(g->vertexCount() / 2);
    Network* net = network();
    VertexIterator vertex_iter(g);
    while (vertex_iter.hasNext()) {
      Vertex* vertex = vertex_iter.next();
      if (vertex->isDriver(net)) {
        levelized_drvr_vertices_.push_back(vertex);
      }
    }
    VertexNameLess name_less(net);
    std::ranges::sort(levelized_drvr_vertices_,
                      [&name_less](const Vertex* a, const Vertex* b) {
                        if (a->level() != b->level()) {
                          return a->level() < b->level();
                        }
                        return name_less(a, b);
                      });
    drvr_vertices_level_valid_ = true;
  }
  return levelized_drvr_vertices_;
}

void dbSta::postReadLef(odb::dbTech* tech, odb::dbLib* library)
{
  if (library) {
    db_network_->readLefAfter(library);
  }
}

static void registerSrcAttributeProperties(Properties* props,
                                           dbNetwork* network)
{
  props->defineProperty<Instance>("instance", "src", "string");
  props->defineProperty(
      "src", [network](const Instance* inst, Sta*) -> PropertyValue {
        if (odb::dbInst* db_inst = network->staToDb(inst)) {
          if (auto* prop = odb::dbStringProperty::find(db_inst, "src")) {
            return PropertyValue(prop->getValue());
          }
        }
        return PropertyValue();
      });
  props->defineProperty<Pin>("pin", "src", "string");
  props->defineProperty(
      "src", [network](const Pin* pin, Sta*) -> PropertyValue {
        if (odb::dbObject* obj = network->staToDb(pin)) {
          if (auto* prop = odb::dbStringProperty::find(obj, "src")) {
            return PropertyValue(prop->getValue());
          }
        }
        return PropertyValue();
      });
}

void dbSta::postReadDef(odb::dbBlock* block)
{
  // If this is the top block of the main chip:
  if (!block->getParent() && block->getChip() == block->getDb()->getChip()) {
    db_network_->readDefAfter(block);
    registerSrcAttributeProperties(properties(), db_network_);
    db_cbk_->addOwner(block);
    db_cbk_->setNetwork(db_network_);
  }
}

void dbSta::postRead3Dbx(odb::dbChip* chip)
{
  if (chip == nullptr) {
    return;
  }
  // Timing-precondition policy first: on an unsupported or malformed
  // configuration, warn and decline the 3DIC timing network -- never abort
  // the read (this callback also fires in pure-odb structural flows). The
  // structural 3DBlox model stays intact either way.
  if (!db_network_->isChipSupportedForTiming(chip)) {
    logger_->warn(utl::STA,
                  3000,
                  "3DIC timing network not created for chip {} (see prior "
                  "warnings). Structural 3DBlox data is unaffected.",
                  chip->getName());
    return;
  }
  // The unfolded model is already built before this callback fires
  // (dbDatabase::triggerPostRead3Dbx constructs it before notifying
  // observers), so STA can consume it directly here.
  db_network_->setTopChip(chip);
  if (!db_network_->has3DicChip()) {
    // Leaf/flat chip (own dbBlock): routed through the single-block path;
    // no chiplet callbacks to hook.
    return;
  }

  // dbBlockCallBackObj is single-owner (addOwner removes the previous owner).
  // The 3DIC top has no own dbBlock; callbacks must hook every chiplet's
  // dbBlock, so allocate one dbStaCbk per chiplet block rather than reusing
  // db_cbk_ (which would unhook all but the last chiplet).
  chiplet_cbks_.clear();
  // Dedupe by block: hook one dbStaCbk per distinct chiplet dbBlock. A dbBlock
  // holds a LIST of callbacks, so hooking one per chip-inst would register
  // redundant live callbacks. setTopChip has already declined hierarchical
  // (STA-3001) and duplicated (STA-3004) masters, so every chip-inst here has
  // a distinct, own dbBlock; the dedupe set is defensive.
  odb::PtrSet<odb::dbBlock> hooked_blocks;
  for (odb::dbChipInst* chip_inst : chip->getChipInsts()) {
    odb::dbBlock* chiplet_block = db_network_->blockOf(chip_inst);
    if (chiplet_block == nullptr) {
      continue;
    }
    if (!hooked_blocks.insert(chiplet_block).second) {
      continue;  // already hooked
    }
    auto cbk = std::make_unique<dbStaCbk>(this);
    cbk->setNetwork(db_network_);
    cbk->addOwner(chiplet_block);
    chiplet_cbks_.push_back(std::move(cbk));
  }

  // No unconditional INFO banner here: read_3dbx runs on pure-odb flows too,
  // and announcing "STA active" on every read is noise. The structural
  // counts are available on demand via report_3dic_summary.
}

void dbSta::postReadDb(odb::dbDatabase* db)
{
  db_network_->readDbAfter(db);
  registerSrcAttributeProperties(properties(), db_network_);
  odb::dbChip* chip = db_->getChip();
  if (chip) {
    odb::dbBlock* block = chip->getBlock();
    if (block) {
      db_cbk_->addOwner(block);
      db_cbk_->setNetwork(db_network_);
    }
    // A restored 3DIC database (write_db/read_db round-trip) arrives through
    // this callback, not postRead3Dbx. The structural chip data is intact
    // and odb rebuilt the unfolded model during the read; run the same 3DIC
    // timing initialization so the restored design is timeable.
    if (dbNetwork::is3DicTopChip(chip)) {
      postRead3Dbx(chip);
    }
  }
}

float dbSta::slack(const odb::dbNet* db_net, const MinMax* min_max)
{
  const Net* net = db_network_->dbToSta(db_net);
  return slack(net, min_max);
}

void dbSta::copyUserActivity(odb::dbITerm* from, odb::dbITerm* to)
{
  copyUserActivity(db_network_->dbToSta(from), db_network_->dbToSta(to));
}

void dbSta::copyUserActivity(const Pin* from, const Pin* to, bool overwrite)
{
  if (from == nullptr || to == nullptr) {
    return;
  }
  const std::optional<PwrActivity> activity
      = overwrite ? userActivity(from) : explicitUserActivity(from);
  if (!activity.has_value()
      || (!overwrite && explicitUserActivity(to).has_value())) {
    return;
  }
  journalUserActivity(to);
  power()->setUserActivity(
      to, activity->density(), activity->duty(), activity->origin());
}

void dbSta::swapUserActivity(const Pin* pin1, const Pin* pin2)
{
  if (pin1 == nullptr || pin2 == nullptr) {
    return;
  }
  const std::optional<PwrActivity> act1 = explicitUserActivity(pin1);
  const std::optional<PwrActivity> act2 = explicitUserActivity(pin2);
  if (!act1.has_value() && !act2.has_value()) {
    return;
  }
  journalUserActivity(pin1);
  journalUserActivity(pin2);
  if (act2.has_value()) {
    power()->setUserActivity(
        pin1, act2->density(), act2->duty(), act2->origin());
  } else {
    power()->unsetUserActivity(pin1);
  }
  if (act1.has_value()) {
    power()->setUserActivity(
        pin2, act1->density(), act1->duty(), act1->origin());
  } else {
    power()->unsetUserActivity(pin2);
  }
}

std::optional<PwrActivity> dbSta::userActivity(const Pin* pin)
{
  if (power()->hasUserActivity(pin)) {
    return power()->userActivity(pin);
  }
  return std::nullopt;
}

std::optional<PwrActivity> dbSta::explicitUserActivity(const Pin* pin)
{
  std::optional<PwrActivity> activity = userActivity(pin);
#ifdef STA_OPENROAD_FORK
  // Only the OpenROAD fork caches ActivitySim results.
  if (activity.has_value()
      && activity->origin() == PwrActivityOrigin::simulation) {
    return std::nullopt;
  }
#endif
  return activity;
}

void dbSta::setUserActivity(const Pin* pin, const PwrActivity& activity)
{
  if (pin != nullptr) {
    journalUserActivity(pin);
    power()->setUserActivity(
        pin, activity.density(), activity.duty(), activity.origin());
  }
}

void dbSta::beginActivityJournal()
{
  activity_journal_.emplace_back();
}

void dbSta::commitActivityJournal()
{
  if (activity_journal_.empty()) {
    return;
  }
  std::vector<ActivityJournalEntry> entries
      = std::move(activity_journal_.back());
  activity_journal_.pop_back();
  // Like odb::dbDatabase::commitEco(), a nested commit hands the entries to
  // the parent journal so the parent can still undo them.
  if (!activity_journal_.empty()) {
    std::ranges::move(entries, std::back_inserter(activity_journal_.back()));
  }
}

void dbSta::restoreActivityJournal()
{
  if (activity_journal_.empty()) {
    return;
  }
  std::vector<ActivityJournalEntry> entries
      = std::move(activity_journal_.back());
  activity_journal_.pop_back();
  // Replay newest first so each pin ends up with its oldest recorded value.
  // Pins are found by name because undoEco() recreates deleted instances
  // with new pins; pins of instances it removed are skipped.
  for (const ActivityJournalEntry& entry : std::views::reverse(entries)) {
    const Pin* pin = nullptr;
    if (entry.inst_name.empty()) {
      if (odb::dbBTerm* bterm
          = entry.block->findBTerm(entry.term_name.c_str())) {
        pin = db_network_->dbToSta(bterm);
      }
    } else if (odb::dbInst* inst
               = entry.block->findInst(entry.inst_name.c_str())) {
      if (odb::dbITerm* iterm = inst->findITerm(entry.term_name.c_str())) {
        pin = db_network_->dbToSta(iterm);
      }
    }
    if (pin == nullptr) {
      continue;
    }
    if (entry.activity.has_value()) {
      power()->setUserActivity(pin,
                               entry.activity->density(),
                               entry.activity->duty(),
                               entry.activity->origin());
    } else if (userActivity(pin).has_value()) {
      // Also drops a simulation entry copied onto the pin in the journal.
      power()->unsetUserActivity(pin);
    }
  }
}

void dbSta::journalUserActivity(const Pin* pin, const bool annotated_only)
{
  if (activity_journal_.empty()) {
    return;
  }
  // Simulation entries are derived state; ActivitySim recomputes them.
  const std::optional<PwrActivity> activity = explicitUserActivity(pin);
  if (annotated_only && !activity.has_value()) {
    return;
  }
  odb::dbITerm* iterm;
  odb::dbBTerm* bterm;
  odb::dbModITerm* moditerm;
  db_network_->staToDb(pin, iterm, bterm, moditerm);
  ActivityJournalEntry entry;
  entry.activity = activity;
  if (iterm != nullptr) {
    entry.block = iterm->getInst()->getBlock();
    entry.inst_name = iterm->getInst()->getName();
    entry.term_name = iterm->getMTerm()->getName();
  } else if (bterm != nullptr) {
    entry.block = bterm->getBlock();
    entry.term_name = bterm->getName();
  } else {
    return;
  }
  activity_journal_.back().push_back(std::move(entry));
}

void dbSta::moveConstraints(odb::dbITerm* from, odb::dbITerm* to)
{
  Sta::moveConstraints(db_network_->dbToSta(from), db_network_->dbToSta(to));
}

void dbSta::moveConstraints(odb::dbInst* from, odb::dbInst* to)
{
  Sta::moveConstraints(db_network_->dbToSta(from), db_network_->dbToSta(to));
}

odb::PtrSet<odb::dbNet> dbSta::findClkNets()
{
  return findClkNets(cmdMode());
}

odb::PtrSet<odb::dbNet> dbSta::findClkNets(Mode* mode)
{
  ensureClkNetwork(mode);
  odb::PtrSet<odb::dbNet> clk_nets;
  for (Clock* clk : mode->sdc()->clocks()) {
    const PinSet* clk_pins = pins(clk, mode);
    if (clk_pins) {
      for (const Pin* pin : *clk_pins) {
        odb::dbNet* db_net = nullptr;
        sta::dbNetwork* db_network = getDbNetwork();
        db_net = db_network->flatNet(pin);
        if (db_net) {
          clk_nets.insert(db_net);
        }
      }
    }
  }
  return clk_nets;
}

odb::PtrSet<odb::dbNet> dbSta::findClkNets(const Clock* clk)
{
  sta::Mode* mode = cmdMode();
  ensureClkNetwork(mode);
  odb::PtrSet<odb::dbNet> clk_nets;
  const PinSet* clk_pins = pins(clk, mode);
  if (clk_pins) {
    for (const Pin* pin : *clk_pins) {
      odb::dbNet* db_net = nullptr;
      sta::dbNetwork* db_network = getDbNetwork();
      // hierarchical fix
      if (db_network->hasHierarchy()) {
        db_net = db_network_->flatNet(pin);
        if (db_net) {
          clk_nets.insert(db_net);
        }
      }
      // for backward compatibility with jpeg regression case.
      else {
        Net* net = network_->net(pin);
        if (net) {
          clk_nets.insert(db_network_->staToDb(net));
        }
      }
    }
  }
  return clk_nets;
}

std::string dbSta::getInstanceTypeText(InstType type) const
{
  switch (type) {
    case BLOCK:
      return "Macro";
    case PAD:
      return "Pad";
    case PAD_INPUT:
      return "Input pad";
    case PAD_OUTPUT:
      return "Output pad";
    case PAD_INOUT:
      return "Input/output pad";
    case PAD_POWER:
      return "Power pad";
    case PAD_SPACER:
      return "Pad spacer";
    case PAD_AREAIO:
      return "Area IO";
    case ENDCAP:
      return "Endcap cell";
    case FILL:
      return "Fill cell";
    case TAPCELL:
      return "Tap cell";
    case BUMP:
      return "Bump";
    case COVER:
      return "Cover";
    case ANTENNA:
      return "Antenna cell";
    case TIE:
      return "Tie cell";
    case LEF_OTHER:
      return "Other";
    case STD_CELL:
      return "Standard cell";
    case STD_BUF:
      return "Buffer";
    case STD_BUF_CLK_TREE:
      return "Clock buffer";
    case STD_BUF_TIMING_REPAIR:
      return "Timing Repair Buffer";
    case STD_INV:
      return "Inverter";
    case STD_INV_CLK_TREE:
      return "Clock inverter";
    case STD_INV_TIMING_REPAIR:
      return "Timing Repair inverter";
    case STD_CLOCK_GATE:
      return "Clock gate cell";
    case STD_LEVEL_SHIFT:
      return "Level shifter cell";
    case STD_SEQUENTIAL:
      return "Sequential cell";
    case STD_PHYSICAL:
      return "Generic Physical";
    case STD_COMBINATIONAL:
      return "Multi-Input combinational cell";
    case STD_OTHER:
      return "Other";
  }

  return "Unknown";
}

dbSta::InstType dbSta::getInstanceType(odb::dbInst* inst)
{
  odb::dbMaster* master = inst->getMaster();
  const auto master_type = master->getType();
  const auto source_type = inst->getSourceType();
  if (master->isBlock()) {
    return BLOCK;
  }
  if (master->isPad()) {
    if (master_type == odb::dbMasterType::PAD_INPUT) {
      return PAD_INPUT;
    }
    if (master_type == odb::dbMasterType::PAD_OUTPUT) {
      return PAD_OUTPUT;
    }
    if (master_type == odb::dbMasterType::PAD_INOUT) {
      return PAD_INOUT;
    }
    if (master_type == odb::dbMasterType::PAD_POWER) {
      return PAD_POWER;
    }
    if (master_type == odb::dbMasterType::PAD_SPACER) {
      return PAD_SPACER;
    }
    if (master_type == odb::dbMasterType::PAD_AREAIO) {
      return PAD_AREAIO;
    }
    return PAD;
  }
  if (master->isEndCap()) {
    return ENDCAP;
  }
  if (master->isFiller()) {
    return FILL;
  }
  if (master_type == odb::dbMasterType::CORE_WELLTAP) {
    return TAPCELL;
  }
  if (master->isCover()) {
    if (master_type == odb::dbMasterType::COVER_BUMP) {
      return BUMP;
    }
    return COVER;
  }
  if (master_type == odb::dbMasterType::CORE_ANTENNACELL) {
    return ANTENNA;
  }
  if (master_type == odb::dbMasterType::CORE_TIEHIGH
      || master_type == odb::dbMasterType::CORE_TIELOW) {
    return TIE;
  }
  if (source_type == odb::dbSourceType::DIST) {
    return LEF_OTHER;
  }

  sta::dbNetwork* network = getDbNetwork();
  sta::Cell* cell = network->dbToSta(master);
  if (cell == nullptr) {
    return LEF_OTHER;
  }
  sta::LibertyCell* lib_cell = network->libertyCell(cell);
  if (lib_cell == nullptr) {
    if (master->isCore()) {
      return STD_CELL;
    }
    // default to use overall instance setting if there is no liberty cell and
    // it's not a core cell.
    return STD_OTHER;
  }

  const bool is_inverter = lib_cell->isInverter();
  if (is_inverter || lib_cell->isBuffer()) {
    if (source_type == odb::dbSourceType::TIMING) {
      for (auto* iterm : inst->getITerms()) {
        // look through iterms and check for clock nets
        auto* net = iterm->getNet();
        if (net == nullptr) {
          continue;
        }
        if (net->getSigType() == odb::dbSigType::CLOCK) {
          return is_inverter ? STD_INV_CLK_TREE : STD_BUF_CLK_TREE;
        }
      }
      return is_inverter ? STD_INV_TIMING_REPAIR : STD_BUF_TIMING_REPAIR;
    }
    return is_inverter ? STD_INV : STD_BUF;
  }
  if (lib_cell->isClockGate()) {
    return STD_CLOCK_GATE;
  }
  if (lib_cell->isLevelShifter()) {
    return STD_LEVEL_SHIFT;
  }
  if (lib_cell->isSequential()) {
    return STD_SEQUENTIAL;
  }
  if (lib_cell->portCount() == 0) {
    return STD_PHYSICAL;  // generic physical
  }
  // not anything else, so combinational
  return STD_COMBINATIONAL;
}

void dbSta::addInstanceByTypeInstance(odb::dbInst* inst,
                                      InstTypeMap& inst_type_stats)
{
  InstType type = getInstanceType(inst);
  auto& stats = inst_type_stats[type];
  stats.count++;
  auto master = inst->getMaster();
  stats.area += master->getArea();
}

void dbSta::countInstancesByType(odb::dbModule* module,
                                 InstTypeMap& inst_type_stats,
                                 std::vector<odb::dbInst*>& insts)
{
  for (auto inst : module->getLeafInsts()) {
    addInstanceByTypeInstance(inst, inst_type_stats);
    insts.push_back(inst);
  }
}

void dbSta::countPhysicalOnlyInstancesByType(InstTypeMap& inst_type_stats,
                                             std::vector<odb::dbInst*>& insts)
{
  odb::dbBlock* block = db_->getChip()->getBlock();
  for (auto inst : block->getInsts()) {
    if (!inst->isPhysicalOnly()) {
      continue;
    }

    addInstanceByTypeInstance(inst, inst_type_stats);
    insts.push_back(inst);
  }
}

static std::string toLowerCase(std::string str)
{
  std::ranges::transform(
      str, str.begin(), [](unsigned char c) { return std::tolower(c); });
  return str;
}

void dbSta::reportCellUsage(odb::dbModule* module,
                            const bool verbose,
                            const char* file_name,
                            const char* stage_name)
{
  InstTypeMap instances_types;
  std::vector<odb::dbInst*> insts;
  countInstancesByType(module, instances_types, insts);
  auto block = db_->getChip()->getBlock();
  const double area_to_microns = std::pow(block->getDbUnitsPerMicron(), 2);

  if (block->getTopModule() != module) {
    logger_->report("Cell type report for {} ({})",
                    module->getModInst()->getHierarchicalName(),
                    module->getName());
  } else {
    countPhysicalOnlyInstancesByType(instances_types, insts);
  }

  const std::regex regexp(" |/|-");
  std::string metrics_suffix;
  if (block->getTopModule() != module) {
    metrics_suffix = fmt::format("__in_module:{}", module->getName());
  }

  int max_type_name_length = 0;
  int max_master_name_length = 0;
  int total_usage = 0;
  int64_t total_area = 0;
  for (auto [type, stats] : instances_types) {
    total_usage += stats.count;
    total_area += stats.area;
    max_type_name_length
        = std::max(max_type_name_length,
                   static_cast<int>(getInstanceTypeText(type).size()));
  }
  if (verbose) {
    for (auto inst : insts) {
      auto master = inst->getMaster();
      max_master_name_length = std::max(
          max_master_name_length, static_cast<int>(master->getName().size()));
    }
  }

  const int column_padding = 2;

  const int count_width = std::max(
      7, static_cast<int>(std::to_string(total_usage).size()) + column_padding);
  const int area_width
      = std::max(10,
                 static_cast<int>(
                     fmt::format("{:.2f}", total_area / area_to_microns).size())
                     + column_padding);
  const int type_width = std::max({37,
                                   max_master_name_length + column_padding,
                                   max_type_name_length + column_padding});

  const std::string header_format = fmt::format(
      "{{:{}}} {{:>{}}} {{:>{}}}", type_width, count_width, area_width);
  const std::string format = fmt::format("  {{:{}}} {{:>{}}} {{:>{}.2f}}",
                                         type_width - 2,
                                         count_width,
                                         area_width);

  logger_->report(header_format, "Cell type report:", "Count", "Area");
  for (auto [type, stats] : instances_types) {
    const std::string type_name = getInstanceTypeText(type);
    logger_->report(
        format, type_name, stats.count, stats.area / area_to_microns);

    const std::string type_class
        = toLowerCase(regex_replace(type_name, regexp, "_"));
    const std::string metric_suffix = type_class + metrics_suffix;

    logger_->metric("design__instance__count__class:" + metric_suffix,
                    stats.count);
    logger_->metric("design__instance__area__class:" + metric_suffix,
                    stats.area / area_to_microns);
  }
  logger_->metric("design__instance__count" + metrics_suffix, total_usage);
  logger_->metric("design__instance__area" + metrics_suffix,
                  total_area / area_to_microns);
  logger_->report(format, "Total", total_usage, total_area / area_to_microns);

  if (verbose) {
    logger_->report("\nCell instance report:");
    odb::PtrMap<odb::dbMaster, TypeStats> usage_count;
    for (auto inst : insts) {
      auto master = inst->getMaster();
      auto& stats = usage_count[master];
      stats.count++;
      stats.area += master->getArea();
    }
    for (auto [master, stats] : usage_count) {
      logger_->report(
          format, master->getName(), stats.count, stats.area / area_to_microns);
    }
  }

  std::string file(file_name);
  if (!file.empty()) {
    std::map<std::string, CellUsageInfo> name_to_cell_usage_info;
    for (const odb::dbInst* inst : insts) {
      const std::string& cell_name = inst->getMaster()->getName();
      auto [it, inserted] = name_to_cell_usage_info.insert(
          {cell_name,
           CellUsageInfo{
               .name = cell_name,
               .count = 1,
               .area = inst->getMaster()->getArea() / area_to_microns,
           }});
      if (!inserted) {
        it->second.count++;
      }
    }

    CellUsageSnapshot cell_usage_snapshot{
        .stage = std::string(stage_name),
        .cells_usage_info = std::vector<CellUsageInfo>()};
    cell_usage_snapshot.cells_usage_info.reserve(
        name_to_cell_usage_info.size());
    for (const auto& [cell_name, cell_usage_info] : name_to_cell_usage_info) {
      cell_usage_snapshot.cells_usage_info.push_back(cell_usage_info);
    }
    boost::json::value output = boost::json::value_from(cell_usage_snapshot);

    std::ofstream snapshot;
    snapshot.open(file);
    if (snapshot.fail()) {
      logger_->error(STA, 1001, "Could not open snapshot file {}", file_name);
    } else {
      snapshot << output.as_object();
      snapshot.close();
    }
  }
}

// bin_size: fixed bin width in user time units (e.g., ns).
//           If 0.0, num_bins is used to determine bin width automatically.
void dbSta::reportTimingHistogram(int num_bins,
                                  const MinMax* min_max,
                                  float bin_size) const
{
  utl::Validator validator(logger_, utl::STA);
  validator.check_non_negative("bin_size", bin_size, 71);
  if (bin_size == 0.0) {
    validator.check_positive("num_bins", num_bins, 70);
  }

  sta::Unit* time_unit = sta_->units()->timeUnit();
  utl::Histogram<float> histogram(logger_);
  for (sta::Vertex* vertex : sta_->endpoints()) {
    float slack
        = sta::delayAsFloat(sta_->slack(vertex, min_max), min_max, sta_);
    if (slack != sta::INF) {  // Ignore unconstrained paths.
      histogram.addData(time_unit->staToUser(slack));
    }
  }

  if (!histogram.hasData()) {
    logger_->warn(utl::STA, 72, "No constrained paths found.");
    return;
  }

  if (bin_size > 0.0) {
    const float min_slack = histogram.getMinValue();
    const float max_slack = histogram.getMaxValue();
    const float hist_min = std::floor(min_slack / bin_size) * bin_size;
    const float hist_max = std::ceil(max_slack / bin_size) * bin_size;
    int actual_num_bins
        = static_cast<int>(std::ceil((hist_max - hist_min) / bin_size));
    if (actual_num_bins <= 0) {
      actual_num_bins = 1;
    }
    histogram.generateBins(actual_num_bins, hist_min, bin_size);
  } else {
    histogram.generateBins(num_bins);
  }

  histogram.report(/*precision=*/3);
}

std::vector<int> dbSta::levelsOfLogic(bool exclude_buffers,
                                      bool exclude_inverters) const
{
  std::vector<int> depths;
  depths.reserve(sta_->endpoints().size());
  sta_->worstSlack(MinMax::max());  // Update timing.
  for (sta::Vertex* vertex : sta_->endpoints()) {
    int path_length = 0;
    Path* path = sta_->vertexWorstSlackPath(vertex, MinMax::max());
    odb::dbInst* prev_inst
        = nullptr;  // Used to count only unique OR instances.
    while (path && !path->isClock(sta_)) {
      Pin* pin = path->vertex(sta_)->pin();
      Instance* sta_inst = sta_->cmdNetwork()->instance(pin);
      odb::dbInst* inst = db_network_->staToDb(sta_inst);
      if (!network_->isTopLevelPort(pin) && inst != prev_inst) {
        prev_inst = inst;
        LibertyCell* lib_cell = db_network_->libertyCell(inst);
        if (lib_cell && !lib_cell->isSequential()
            && (!exclude_buffers || !lib_cell->isBuffer())
            && (!exclude_inverters || !lib_cell->isInverter())) {
          path_length++;
        }
      }
      path = path->prevPath();
    }
    depths.push_back(path_length);
  }
  return depths;
}

void dbSta::reportLogicDepthHistogram(int num_bins,
                                      bool exclude_buffers,
                                      bool exclude_inverters) const
{
  utl::Histogram<int> histogram(logger_);
  for (int depth : levelsOfLogic(exclude_buffers, exclude_inverters)) {
    histogram.addData(depth);
  }
  histogram.generateBins(num_bins);
  histogram.report();
}

int dbSta::checkSanity()
{
  ensureGraph();
  ensureLevelized();

  const int pre_warn_cnt = logger_->getWarningCount();
  checkSanityNetlistConsistency();
  const int violation_count = logger_->getWarningCount() - pre_warn_cnt;
  if (violation_count > 0) {
    logger_->error(utl::ORD,
                   2068,
                   "SanityCheck: {} inconsistencies between the timing graph "
                   "and the database.",
                   violation_count);
  }
  return violation_count;
}

void dbSta::checkSanityDrvrVertexEdges(const odb::dbObject* term) const
{
  if (term == nullptr) {
    logger_->error(
        utl::STA, 2056, "checkSanityDrvrVertexEdges: input term is null");
    return;
  }

  sta::Pin* pin = db_network_->dbToSta(const_cast<odb::dbObject*>(term));
  if (pin == nullptr) {
    logger_->error(utl::STA,
                   2057,
                   "checkSanityDrvrVertexEdges: failed to convert dbObject to "
                   "sta::Pin for {}",
                   term->getName());
    return;
  }

  checkSanityDrvrVertexEdges(pin);
}

void dbSta::checkSanityDrvrVertexEdges(const Pin* pin) const
{
  if (pin == nullptr || !db_network_->isDriver(pin)) {
    return;
  }

  sta::Graph* graph = this->graph();
  if (graph == nullptr) {
    return;  // Graph not yet built, skip check
  }
  sta::Vertex* drvr_vertex = graph->pinDrvrVertex(pin);

  if (drvr_vertex == nullptr) {
    logger_->warn(utl::STA,
                  2058,
                  "checkSanityDrvrVertexEdges: could not find driver vertex "
                  "for pin {}",
                  db_network_->pathName(pin));
    return;
  }

  // Store load vertices to check for consistency
  std::set<sta::Vertex*> visited_to_vertices;
  sta::VertexOutEdgeIterator edge_iter(drvr_vertex, graph);
  while (edge_iter.hasNext()) {
    sta::Edge* edge = edge_iter.next();
    sta::Vertex* to_vertex = edge->to(graph);
    visited_to_vertices.insert(to_vertex);
  }

  // Compare with ODB connectivity
  Net* sta_net = network_->net(pin);
  if (sta_net == nullptr) {
    return;
  }

  std::set<const sta::Pin*> odb_loads;
  class ODBLoadVisitor : public PinVisitor
  {
   public:
    std::set<const sta::Pin*>& loads_;
    const Pin* drvr_;
    const Network* network_;
    ODBLoadVisitor(std::set<const sta::Pin*>& loads,
                   const Pin* drvr,
                   const Network* network)
        : loads_(loads), drvr_(drvr), network_(network)
    {
    }

    void operator()(const Pin* load_pin) override
    {
      if (load_pin != nullptr && load_pin != drvr_
          && network_->isLoad(load_pin)) {
        loads_.insert(load_pin);
      }
    }
  };

  ODBLoadVisitor visitor(odb_loads, pin, network_);
  NetSet visited_nets(network_);
  sta_net = db_network_->net(pin);
  if (sta_net) {
    db_network_->visitConnectedPins(sta_net, visitor, visited_nets);
  }

  std::set<const sta::Pin*> sta_loads;
  for (sta::Vertex* to_vertex : visited_to_vertices) {
    const Pin* load_pin = to_vertex->pin();
    if (load_pin != nullptr) {
      sta_loads.insert(load_pin);
    }
  }

  // Loads in ODB must appear in STA edges.
  for (const sta::Pin* odb_load : odb_loads) {
    if (sta_loads.find(odb_load) == sta_loads.end()) {
      logger_->warn(
          utl::STA,
          2301,
          "Inconsistent load: ODB has load '{}' for driver '{}', but STA graph "
          "edge is missing.",
          db_network_->pathName(odb_load),
          db_network_->pathName(pin));
    }
  }
}

void dbSta::checkSanityNetlistConsistency() const
{
  odb::dbBlock* block = db_->getChip()->getBlock();
  if (block == nullptr) {
    return;
  }

  // Check all ITerms
  for (odb::dbITerm* iterm : block->getITerms()) {
    if (iterm->getNet() != nullptr) {
      checkSanityDrvrVertexEdges(iterm);
    }
  }

  // Check BTerms
  for (odb::dbBTerm* bterm : block->getBTerms()) {
    if (bterm->getNet() != nullptr) {
      checkSanityDrvrVertexEdges(bterm);
    }
  }

  // Check ModITerms recursively
  std::function<void(odb::dbModule*)> check_module
      = [&](odb::dbModule* module) {
          if (module == nullptr) {
            return;
          }
          for (odb::dbModInst* mod_inst : module->getModInsts()) {
            for (odb::dbModITerm* moditerm : mod_inst->getModITerms()) {
              Pin* pin = db_network_->dbToSta(moditerm);
              if (pin != nullptr && db_network_->isDriver(pin)) {
                checkSanityDrvrVertexEdges(pin);
              }
            }
            check_module(mod_inst->getMaster());
          }
        };

  check_module(block->getTopModule());
}

void dbSta::checkSanityDrvrVertexEdges() const
{
  // Iterate over all driver vertices in the graph.
  sta::VertexIterator vertex_iter(this->graph());
  while (vertex_iter.hasNext()) {
    sta::Vertex* vertex = vertex_iter.next();
    // Synthesized internal pins have no ODB term and are both driver and
    // load in the graph; they are not ODB driver endpoints.
    if (db_network_->direction(vertex->pin())->isInternal()) {
      continue;
    }
    if (vertex->isDriver(this->network())) {
      checkSanityDrvrVertexEdges(db_network_->staToDb(vertex->pin()));
    }
  }
}

////////////////////////////////////////////////////////////////

// Network edit functions.
// These override the default sta functions that call sta before/after
// functions because the db calls them via callbacks.

void dbSta::deleteInstance(Instance* inst)
{
  NetworkEdit* network = networkCmdEdit();
  network->deleteInstance(inst);
}

void dbSta::replaceCell(Instance* inst, Cell* to_cell, LibertyCell* to_lib_cell)
{
  // do not call `Sta::replaceCell` as sta's before/after hooks are called
  // from db callbacks
  NetworkEdit* network = networkCmdEdit();
  network->replaceCell(inst, to_cell);
}

void dbSta::replaceCellBefore(const Instance* inst, const LibertyCell* to_cell)
{
  if (to_cell && network_->libertyCell(inst)) {
    Sta::replaceCellBefore(inst, to_cell);
    return;
  }
  if (!graph_) {
    return;
  }
  // Sta::replaceCellBefore needs liberty cells on both sides. When one side
  // has none, every input pin capacitance changes and every arc between pins
  // is removed or added.
  std::unique_ptr<InstancePinIterator> pin_iter{network_->pinIterator(inst)};
  while (pin_iter->hasNext()) {
    const Pin* pin = pin_iter->next();
    Vertex* vertex;
    Vertex* bidir_drvr_vertex;
    graph_->pinVertices(pin, vertex, bidir_drvr_vertex);
    if (!vertex) {
      continue;
    }
    const PortDirection* dir = network_->direction(pin);
    if (dir->isAnyInput()) {
      delaysInvalidFromFanin(vertex);
      // New arcs start at input pins; relevelize through them.
      levelize_->relevelizeFrom(vertex);
    }
    if (bidir_drvr_vertex) {
      delaysInvalidFrom(bidir_drvr_vertex);
    } else if (dir->isAnyOutput()) {
      delaysInvalidFrom(vertex);
    }
    for (Vertex* from_vertex : {vertex, bidir_drvr_vertex}) {
      if (!from_vertex) {
        continue;
      }
      VertexOutEdgeIterator edge_iter(from_vertex, graph_);
      while (edge_iter.hasNext()) {
        Edge* edge = edge_iter.next();
        if (!edge->isWire()) {
          deleteEdge(edge);
        }
      }
    }
  }
}

void dbSta::replaceCellAfter(const Instance* inst)
{
  // makeInstanceAfter makes no vertices for an instance without a liberty
  // cell, so its pins may still lack them.
  std::vector<const Pin*> new_vertex_pins;
  if (graph_) {
    std::unique_ptr<InstancePinIterator> pin_iter{network_->pinIterator(inst)};
    while (pin_iter->hasNext()) {
      Pin* pin = pin_iter->next();
      if (!network_->direction(pin)->isPowerGround()
          && !graph_->pinLoadVertex(pin)) {
        graph_->makePinVertices(pin);
        new_vertex_pins.push_back(pin);
      }
    }
  }
  Sta::replaceCellAfter(inst);
  // Make the wire edges to and from the new vertices.
  for (const Pin* pin : new_vertex_pins) {
    connectPinAfter(pin);
  }
}

void dbSta::deleteNet(Net* net)
{
  NetworkEdit* network = networkCmdEdit();
  network->deleteNet(net);
}

void dbSta::connectPin(Instance* inst, Port* port, Net* net)
{
  NetworkEdit* network = networkCmdEdit();
  network->connect(inst, port, net);
}

void dbSta::connectPin(Instance* inst, LibertyPort* port, Net* net)
{
  NetworkEdit* network = networkCmdEdit();
  network->connect(inst, port, net);
}

void dbSta::disconnectPin(Pin* pin)
{
  NetworkEdit* network = networkCmdEdit();
  network->disconnectPin(pin);
}

void dbSta::disconnectPinBefore(const Pin* pin)
{
  // OpenSTA can drop the activity of a disconnected load, so record it first.
  journalUserActivity(pin, /*annotated_only=*/true);
  Sta::disconnectPinBefore(pin);
}

void dbSta::deletePinBefore(const Pin* pin)
{
  // Every pin deletion path ends here, including the leaf pins of a
  // destroyed hierarchical instance, so journal before the activity goes.
  journalUserActivity(pin, /*annotated_only=*/true);
  Sta::deletePinBefore(pin);
}

void dbSta::connectModNetPinAfter(const Pin* pin)
{
  if (pin == nullptr) {
    return;
  }
  for (Mode* mode : modes_) {
    mode->sdc()->connectPinAfter(pin);
    for (const auto& [corner, corner_sdc] : mode->cornerSdcs()) {
      corner_sdc->connectPinAfter(pin);
    }
  }
  if (graph_) {
    if (network_->isHierarchical(pin)) {
      EdgesThruHierPinIterator edge_iter(pin, network_, graph_);
      while (edge_iter.hasNext()) {
        Edge* edge = edge_iter.next();
        if (edge->isWire()) {
          Vertex* from_vertex = edge->from(graph_);
          Vertex* to_vertex = edge->to(graph_);
          search_->requiredInvalid(from_vertex);
          search_->arrivalInvalid(to_vertex);
          search_->endpointInvalid(to_vertex);
        }
      }
    } else {
      Vertex* vertex = nullptr;
      Vertex* bidir_drvr_vertex = nullptr;
      graph_->pinVertices(pin, vertex, bidir_drvr_vertex);
      auto invalidate_vertex = [this](Vertex* v) {
        if (v) {
          search_->arrivalInvalid(v);
          search_->requiredInvalid(v);
          search_->endpointInvalid(v);
        }
      };
      invalidate_vertex(vertex);
      invalidate_vertex(bidir_drvr_vertex);
      if (network_->isDriver(pin)) {
        Vertex* drvr_vertex = bidir_drvr_vertex ? bidir_drvr_vertex : vertex;
        if (drvr_vertex) {
          VertexOutEdgeIterator edge_iter(drvr_vertex, graph_);
          while (edge_iter.hasNext()) {
            Edge* edge = edge_iter.next();
            Vertex* to_vertex = edge->to(graph_);
            search_->arrivalInvalid(to_vertex);
            search_->endpointInvalid(to_vertex);
          }
        }
      }
    }
  }
}

////////////////////////////////////////////////////////////////

void dbStaReport::setLogger(Logger* logger)
{
  logger_ = logger;
}

// Line return \n is implicit.
void dbStaReport::printLine(const char* line, size_t length)
{
  logger_->report("{}", line);
}

// Only used by encapsulated Tcl channels, ie puts and command prompt.
size_t dbStaReport::printString(const char* buffer, size_t length)
{
  logger_->reportLiteral(buffer);
  return length;
}

void dbStaReport::warnMsg(int id, const std::string& formatted_msg)
{
  logger_->warn(STA, id, "{}", formatted_msg);
}

void dbStaReport::fileWarnMsg(int id,
                              std::string_view filename,
                              int line,
                              const std::string& formatted_msg)
{
  logger_->warn(STA, id, "{} line {}, {}", filename, line, formatted_msg);
}

void dbStaReport::errorMsg(int id, const std::string& formatted_msg)
{
  logger_->error(STA, id, "{}", formatted_msg);
}

void dbStaReport::fileErrorMsg(int id,
                               std::string_view filename,
                               int line,
                               const std::string& formatted_msg)
{
  logger_->error(STA, id, "{} line {}, {}", filename, line, formatted_msg);
}

void dbStaReport::criticalMsg(int id, const std::string& formatted_msg)
{
  logger_->critical(STA, id, "{}", formatted_msg);
}

void dbStaReport::fileCriticalMsg(int id,
                                  std::string_view filename,
                                  int line,
                                  const std::string& formatted_msg)
{
  logger_->critical(STA, id, "{} line {}, {}", filename, line, formatted_msg);
}

void dbStaReport::redirectFileBegin(std::string_view filename)
{
  flush();
  logger_->redirectFileBegin(std::string(filename));
}

void dbStaReport::redirectFileAppendBegin(std::string_view filename)
{
  flush();
  logger_->redirectFileAppendBegin(std::string(filename));
}

void dbStaReport::redirectFileEnd()
{
  flush();
  logger_->redirectFileEnd();
}

void dbStaReport::redirectStringBegin()
{
  flush();
  logger_->redirectStringBegin();
}

const char* dbStaReport::redirectStringEnd()
{
  flush();
  redirect_string_result_ = logger_->redirectStringEnd();
  return redirect_string_result_.c_str();
}

////////////////////////////////////////////////////////////////
//
// OpenDB callbacks to notify OpenSTA of network edits
//
////////////////////////////////////////////////////////////////

dbStaCbk::dbStaCbk(dbSta* sta) : sta_(sta)
{
}

void dbStaCbk::setNetwork(dbNetwork* network)
{
  network_ = network;
  sdc_network_ = dynamic_cast<dbSdcNetwork*>(sta_->sdcNetwork());
}

// Keep the dbSdcNetwork's lazy literal-lookup map consistent across
// hierarchy edits. Incremental updates avoid the O(N) DFS rebuild that
// blanket invalidation forced on every edit — the create-then-query
// loop in repair_timing used to be O(N^2) here.

void dbStaCbk::inDbInstCreate(odb::dbInst* inst)
{
  if (sdc_network_) {
    sdc_network_->onInstCreated(network_->dbToSta(inst));
  }
  sta_->makeInstanceAfter(network_->dbToSta(inst));
  // New driver vertices may exist; invalidate cached driver-vertex list.
  sta_->invalidateLevelizedDrvrVertices();
}

void dbStaCbk::inDbInstDestroy(odb::dbInst* inst)
{
  if (sdc_network_) {
    sdc_network_->onInstDestroyed(network_->dbToSta(inst));
  }
  Instance* sta_inst = network_->dbToSta(inst);
  // Synthesized internal pins have no ODB ITerm, so no inDbITermDestroy
  // callback removes their graph vertices. Remove them explicitly, then drop
  // the instance's active internal pin mapping (objects stay alive until
  // network clear so any remaining Pin* references stay valid).
  for (const Pin* pin : network_->cachedInternalPins(sta_inst)) {
    sta_->deletePinBefore(pin);
  }
  network_->invalidateInternalPins(sta_inst);
  // This is called after the iterms have been destroyed
  // so it side-steps Sta::deleteInstanceAfter.
  sta_->deleteLeafInstanceBefore(sta_inst);
  // Sta::deleteLeafInstanceBefore calls Levelize::deleteVertexBefore
  // directly (bypassing the LevelizeObserver), so the dbSta cache must be
  // invalidated explicitly here to avoid a dangling Vertex* on next query.
  sta_->invalidateLevelizedDrvrVertices();
}

void dbStaCbk::inDbPostInstRename(odb::dbInst* inst, const char* /*old_name*/)
{
  if (sdc_network_) {
    sdc_network_->onInstRenamed(network_->dbToSta(inst));
  }
}

void dbStaCbk::inDbPostInstParentChange(odb::dbInst* inst)
{
  if (sdc_network_) {
    if (inst->getModule() == nullptr) {
      // Remove the detached leaf's old path before any later observer queries
      // it. The instance-destroy callback can safely repeat this erase.
      sdc_network_->onInstDestroyed(network_->dbToSta(inst));
    } else {
      // Reparenting moves a whole subtree at once and can flip descendants'
      // pathological status. Drop the cache; reparent is rare.
      sdc_network_->invalidateSdcPathToInstMap();
    }
  }
}

void dbStaCbk::inDbModuleCreate(odb::dbModule* module)
{
  network_->registerHierModule(network_->dbToSta(module));
}

void dbStaCbk::inDbModuleDestroy(odb::dbModule* module)
{
  network_->unregisterHierModule(network_->dbToSta(module));
}

void dbStaCbk::inDbInstSwapMasterBefore(odb::dbInst* inst,
                                        odb::dbMaster* master)
{
  LibertyCell* to_lib_cell = network_->libertyCell(network_->dbToSta(master));
  LibertyCell* from_lib_cell = network_->libertyCell(inst);
  Instance* sta_inst = network_->dbToSta(inst);

  swap_master_arcs_equiv_ = false;
  swap_master_sta_oblivious_ = false;
  swap_master_internal_pins_
      = (from_lib_cell && network_->hasInternalLibertyPins(from_lib_cell))
        || (to_lib_cell && network_->hasInternalLibertyPins(to_lib_cell));
  if (swap_master_internal_pins_) {
    // replaceCellBefore() does not remove vertices/edges of internal pins.
    // Delete them explicitly, then let replaceCellBefore handle ordinary pins.
    std::unique_ptr<InstancePinIterator> pin_iter{
        network_->pinIterator(sta_inst)};
    while (pin_iter->hasNext()) {
      Pin* pin = pin_iter->next();
      if (network_->direction(pin)->isInternal()) {
        sta_->deletePinBefore(pin);
      }
    }
    sta_->replaceCellBefore(sta_inst, to_lib_cell);
    return;
  }

  swap_master_sta_oblivious_ = !to_lib_cell && !from_lib_cell;
  if (swap_master_sta_oblivious_) {
    return;
  }

  swap_master_arcs_equiv_ = from_lib_cell && to_lib_cell
                            && sta::equivCellsArcs(from_lib_cell, to_lib_cell);

  if (swap_master_arcs_equiv_) {
    sta_->replaceEquivCellBefore(sta_inst, to_lib_cell);
  } else {
    sta_->replaceCellBefore(sta_inst, to_lib_cell);
  }
}

void dbStaCbk::inDbInstSwapMasterAfter(odb::dbInst* inst)
{
  Instance* sta_inst = network_->dbToSta(inst);
  if (swap_master_internal_pins_) {
    network_->invalidateInternalPins(sta_inst);
    // dbSta::replaceCellAfter creates any missing pin vertices (including new
    // synthesized internal pins), builds the instance edges and invalidates.
    sta_->replaceCellAfter(sta_inst);
    return;
  }
  if (swap_master_sta_oblivious_) {
    return;
  }

  if (swap_master_arcs_equiv_) {
    sta_->replaceEquivCellAfter(sta_inst);
  } else {
    sta_->replaceCellAfter(sta_inst);
  }
}

void dbStaCbk::inDbNetDestroy(odb::dbNet* db_net)
{
  Net* net = network_->dbToSta(db_net);
  sta_->deleteNetBefore(net);
  network_->deleteNetBefore(net);
}

void dbStaCbk::inDbITermPostConnect(odb::dbITerm* iterm)
{
  Pin* pin = network_->dbToSta(iterm);
  network_->connectPinAfter(pin);
  sta_->connectPinAfter(pin);
}

void dbStaCbk::inDbITermPreDisconnect(odb::dbITerm* iterm)
{
  Pin* pin = network_->dbToSta(iterm);
  sta_->disconnectPinBefore(pin);
  network_->disconnectPinBefore(pin);
}

void dbStaCbk::inDbITermPostConnectModNet(odb::dbITerm* iterm)
{
  if (iterm->getNet() != nullptr) {
    sta_->connectModNetPinAfter(network_->dbToSta(iterm));
  }
}

void dbStaCbk::inDbITermDestroy(odb::dbITerm* iterm)
{
  sta_->deletePinBefore(network_->dbToSta(iterm));
}

void dbStaCbk::inDbModITermPostConnect(odb::dbModITerm* moditerm)
{
  Pin* pin = network_->dbToSta(moditerm);
  // Wire edges are maintained by odb::dbITerm/dbBTerm callbacks on dbNet.
  sta_->connectModNetPinAfter(pin);
}

void dbStaCbk::inDbModITermDestroy(odb::dbModITerm* moditerm)
{
  sta_->deletePinBefore(network_->dbToSta(moditerm));
}

void dbStaCbk::inDbBTermPostConnect(odb::dbBTerm* bterm)
{
  Pin* pin = network_->dbToSta(bterm);
  network_->connectPinAfter(pin);
  sta_->connectPinAfter(pin);
}

void dbStaCbk::inDbBTermPreDisconnect(odb::dbBTerm* bterm)
{
  Pin* pin = network_->dbToSta(bterm);
  sta_->disconnectPinBefore(pin);
  network_->disconnectPinBefore(pin);
}

void dbStaCbk::inDbBTermPostConnectModNet(odb::dbBTerm* bterm)
{
  if (bterm->getNet() != nullptr) {
    sta_->connectModNetPinAfter(network_->dbToSta(bterm));
  }
}

// 3DIC: these callbacks are hooked on chiplet blocks, whose bterms are
// chiplet boundary ports, NOT top-level ports -- they own no Port on the
// synthesized top cell and no graph vertex (the bump's pad iterm is the
// boundary pin). Routing them through the 2D top-port path would mutate the
// wrong cell (or null-deref in setTopPortDirection). Incremental editing of
// a chiplet boundary is not supported yet: warn loudly and skip, so a future
// edit flow fails visibly instead of silently going stale.
bool dbStaCbk::decline3DicBoundaryEdit(odb::dbBTerm* bterm, const char* what)
{
  if (!network_->has3DicChip()) {
    return false;
  }
  network_->getLogger()->warn(
      utl::STA,
      3007,
      "3DIC: {} of chiplet boundary port {} is not supported for incremental "
      "timing; re-read the design to re-time.",
      what,
      bterm->getName());
  return true;
}

void dbStaCbk::inDbBTermCreate(odb::dbBTerm* bterm)
{
  if (decline3DicBoundaryEdit(bterm, "creation")) {
    return;
  }
  sta_->getDbNetwork()->makeTopPortBeforeBusPorts(bterm);
  Pin* pin = network_->dbToSta(bterm);
  sta_->makePortPinAfter(pin);
}

void dbStaCbk::inDbBTermDestroy(odb::dbBTerm* bterm)
{
  if (decline3DicBoundaryEdit(bterm, "destruction")) {
    return;
  }
  Pin* pin = network_->dbToSta(bterm);
  sta_->disconnectPin(pin);
  sta_->deletePinBefore(pin);
  // Sta::deletePinBefore calls Levelize::deleteVertexBefore directly, so
  // invalidate the dbSta cache like inDbInstDestroy().
  sta_->invalidateLevelizedDrvrVertices();
  // sta::NetworkEdit does not support port removal.
}

void dbStaCbk::inDbBTermSetIoType(odb::dbBTerm* bterm,
                                  const odb::dbIoType& io_type)
{
  if (decline3DicBoundaryEdit(bterm, "direction change")) {
    return;
  }
  sta_->getDbNetwork()->setTopPortDirection(bterm, io_type);
}

void dbStaCbk::inDbBTermSetSigType(odb::dbBTerm* bterm,
                                   const odb::dbSigType& sig_type)
{
  if (decline3DicBoundaryEdit(bterm, "signal-type change")) {
    return;
  }
  // sta can't handle such changes, see OpenROAD#6025, so just reset the whole
  // thing.
  sta_->networkChangedNonSdc();
  // The above is insufficient, see OpenROAD#6089, clear the vertex id as a
  // workaround.
  bterm->staSetVertexId(object_id_null);
  network_->setTopPortDirection(bterm, bterm->getIoType());
}

void dbStaCbk::inDbModInstCreate(odb::dbModInst* modinst)
{
  if (sdc_network_) {
    sdc_network_->onInstCreated(network_->dbToSta(modinst));
  }
  sta_->makeInstanceAfter(network_->dbToSta(modinst));
}

void dbStaCbk::inDbModInstDestroy(odb::dbModInst* modinst)
{
  // A modInst destroy takes its whole subtree with it. Surgical erase
  // would need to walk every cached descendant entry; full invalidate.
  if (sdc_network_) {
    sdc_network_->invalidateSdcPathToInstMap();
  }
  sta_->deleteInstanceBefore(network_->dbToSta(modinst));
}

void dbStaCbk::inDbModBTermPostConnect(odb::dbModBTerm* modbterm)
{
  if (odb::dbModITerm* parent_moditerm = modbterm->getParentModITerm()) {
    Pin* pin = network_->dbToSta(parent_moditerm);
    sta_->connectModNetPinAfter(pin);
  }
}

////////////////////////////////////////////////////////////////

void dbSta::dumpModInstPinSlacks(const char* mod_inst_name,
                                 const char* filename,
                                 const MinMax* min_max)
{
  std::ofstream out(filename);
  if (!out) {
    return;
  }

  Instance* sta_inst = network()->findInstance(mod_inst_name);
  if (!sta_inst) {
    out << "Instance " << mod_inst_name << " not found.\n";
    return;
  }

  std::vector<std::string> lines;

  odb::dbInst* db_inst = nullptr;
  odb::dbModInst* db_mod_inst = nullptr;
  db_network_->staToDb(sta_inst, db_inst, db_mod_inst);

  if (db_mod_inst) {
    odb::dbModule* master = db_mod_inst->getMaster();
    for (odb::dbInst* leaf : master->getInsts()) {
      for (odb::dbITerm* iterm : leaf->getITerms()) {
        if (iterm->getSigType().isSupply()) {
          continue;
        }
        Pin* pin = db_network_->dbToSta(iterm);
        float slack = this->slack(
            pin, sta::RiseFallBoth::riseFall(), scenes(), min_max);
        float arrival = 0.0;
        float required = 0.0;

        Graph* g = graph();
        Vertex* vertex = g->pinDrvrVertex(pin);
        if (!vertex) {
          vertex = g->pinLoadVertex(pin);
        }
        if (vertex) {
          float min_s = 1e30;
          for (Scene* corner : scenes()) {
            for (const RiseFall* rf : RiseFall::range()) {
              SceneSeq corner1{corner};
              float s
                  = this->slack(vertex, rf->asRiseFallBoth(), corner1, min_max);
              if (s < min_s) {
                min_s = s;
                arrival = this->arrival(
                    vertex, rf->asRiseFallBoth(), corner1, min_max);
                required = this->required(
                    vertex, rf->asRiseFallBoth(), corner1, min_max);
              }
            }
          }
        }

        float cap = 0.0;
        float res = 0.0;
        Net* net = network()->net(pin);
        Scene* corner = cmdScene();
        if (net && corner) {
          Parasitics* parasitics = corner->parasitics(MinMax::max());
          if (parasitics) {
            Parasitic* p = parasitics->findParasiticNetwork(net);
            if (p) {
              cap = parasitics->capacitance(p);
              ParasiticResistorSeq resistors = parasitics->resistors(p);
              for (ParasiticResistor* r : resistors) {
                res += parasitics->value(r);
              }
            }
          }
        }
        std::string pin_name = network()->name(pin);
        lines.push_back(fmt::format("{} {:e} {:e} {:e} {:e} {:e}",
                                    pin_name,
                                    slack,
                                    arrival,
                                    required,
                                    cap,
                                    res));
      }
    }
  }

  std::ranges::sort(lines);
  out << "Pin_Name Slack Arrival Required Capacitance Resistance\n";
  for (const std::string& line : lines) {
    out << line << "\n";
  }
  logger_->report("Dumped sorted pin slacks to {}", filename);
}

void dbSta::dumpModInstGraphConnections(const char* mod_inst_name,
                                        const char* filename)
{
  std::ofstream out(filename);
  if (!out) {
    logger_->warn(
        utl::STA, 203, "Could not open debug file {} for writing.", filename);
    return;
  }

  Instance* sta_inst = network()->findInstance(mod_inst_name);
  if (!sta_inst) {
    out << "Instance " << mod_inst_name << " not found.\n";
    return;
  }

  odb::dbInst* db_inst = nullptr;
  odb::dbModInst* db_mod_inst = nullptr;
  db_network_->staToDb(sta_inst, db_inst, db_mod_inst);

  if (!db_mod_inst) {
    return;  // Only for ModInst for now
  }

  odb::dbModule* master = db_mod_inst->getMaster();
  if (!master) {
    return;
  }

  std::vector<std::string> lines;
  Graph* g = graph();

  auto get_cell_type = [&](Pin* p) -> std::string {
    if (!p) {
      return "NO_PIN";
    }
    if (network()->isTopLevelPort(p)) {
      const PortDirection* dir = network()->direction(p);
      if (dir) {
        if (dir->isInput()) {
          return "PI";
        }
        if (dir->isOutput()) {
          return "PO";
        }
        if (dir->isBidirect()) {
          return "PIO";
        }
      }
      return "PORT";
    }
    Instance* inst = network()->instance(p);
    if (inst) {
      LibertyCell* cell = network()->libertyCell(inst);
      if (cell) {
        return cell->name();
      }
      return "BLOCK";
    }
    return "UNKNOWN";
  };

  // Iterate over all leaf instances inside the hierarchical module
  for (odb::dbInst* inst : master->getInsts()) {
    for (odb::dbITerm* iterm : inst->getITerms()) {
      Pin* pin = db_network_->dbToSta(iterm);
      Vertex* vertex = g->pinDrvrVertex(pin);
      if (!vertex) {
        vertex = g->pinLoadVertex(pin);
      }

      if (!vertex) {
        continue;
      }

      std::string src_cell_name = get_cell_type(pin);
      std::string src_str = fmt::format("{} ({}, V_ID:{}, LV:{})",
                                        network()->name(pin),
                                        src_cell_name,
                                        g->id(vertex),
                                        vertex->level());

      // Outgoing Edges
      sta::VertexOutEdgeIterator out_iter(vertex, g);
      while (out_iter.hasNext()) {
        sta::Edge* edge = out_iter.next();
        Vertex* to = edge->to(g);
        Pin* to_pin = to->pin();

        std::string dst_cell_name = get_cell_type(to_pin);
        std::string dst_pin_name = to_pin ? network()->name(to_pin) : "NO_PIN";

        std::string dst_str = fmt::format("{} ({}, V_ID:{}, LV:{})",
                                          dst_pin_name,
                                          dst_cell_name,
                                          g->id(to),
                                          to->level());

        lines.push_back(fmt::format("{} -> {}", src_str, dst_str));
      }

      // Incoming Edges - Check for external drivers
      sta::VertexInEdgeIterator in_iter(vertex, g);
      while (in_iter.hasNext()) {
        sta::Edge* edge = in_iter.next();
        Vertex* from = edge->from(g);
        Pin* from_pin = from->pin();

        bool is_external = false;
        if (from_pin) {
          std::string pin_name = network()->name(from_pin);
          std::string mod_prefix = db_mod_inst->getName();
          mod_prefix += "/";  // e.g., "_202_/"
          if (!pin_name.starts_with(mod_prefix)) {
            is_external = true;
          }
        } else {
          is_external = true;
        }

        if (is_external) {
          std::string from_cell_name = get_cell_type(from_pin);
          std::string from_pin_name
              = from_pin ? network()->name(from_pin) : "NO_PIN";

          std::string from_str = fmt::format("{} ({}, V_ID:{}, LV:{})",
                                             from_pin_name,
                                             from_cell_name,
                                             g->id(from),
                                             from->level());

          // Print as outgoing from the external source
          lines.push_back(fmt::format("{} -> {}", from_str, src_str));
        }
      }
    }
  }

  std::ranges::sort(lines);

  out << "DEBUG GRAPH DUMP for " << db_mod_inst->getName()
      << " (Master: " << master->getName() << ")\n";
  for (const std::string& line : lines) {
    out << line << "\n";
  }
  out.close();
  logger_->report("Dumped sorted STA graph connections to {}", filename);
}

}  // namespace sta
