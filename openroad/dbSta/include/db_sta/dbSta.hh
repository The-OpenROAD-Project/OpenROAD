// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2019-2025, The OpenROAD Authors

#pragma once

#include <cstdint>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <string>
#include <vector>

#include "db_sta/DelayFmt.hh"  // IWYU pragma: keep
#include "db_sta/dbNetwork.hh"
#include "odb/PtrSetMap.h"
#include "odb/db.h"
#include "odb/dbBlockCallBackObj.h"
#include "odb/dbDatabaseObserver.h"
#include "odb/dbObject.h"
#include "sta/Clock.hh"
#include "sta/Delay.hh"
#include "sta/GraphClass.hh"
#include "sta/Liberty.hh"
#include "sta/MinMax.hh"
#include "sta/Mode.hh"
#include "sta/PowerClass.hh"
#include "sta/Sta.hh"
#include "utl/Logger.h"

namespace ord {
class OpenRoad;
}

namespace sta {

// std::any and typeid do not work on incomplete types
// talking to the OpenSTA author about implementing these
// upstream instead. https://github.com/llvm/llvm-project/issues/36746
// for llvm bug.
//
// Deleting all the constructors to preserve behavior as opaque pointers.
// This should let RTTI based constructs like std::any to work on these
// types. See
// https://github.com/The-OpenROAD-Project/OpenROAD/pull/7725#discussion_r2201423922
// for more information.
class Library
{
 public:
  Library() = delete;
};
class Cell
{
 public:
  Cell() = delete;
};
class Port
{
 public:
  Port() = delete;
};
class Instance
{
 public:
  Instance() = delete;
};
class Pin
{
 public:
  Pin() = delete;
};
class Term
{
 public:
  Term() = delete;
};
class Net
{
 public:
  Net() = delete;
};
class ViewType
{
 public:
  ViewType() = delete;
};

class dbSta;
class dbNetwork;
class dbStaReport;
class dbStaCbk;
class DbStaLevelizeObserver;
class PatternMatch;
class TestCell;

// Handles registering and unregistering with dbSta
class dbStaState : public sta::StaState
{
 public:
  void init(dbSta* sta);
  ~dbStaState() override;

 protected:
  dbSta* sta_ = nullptr;
};

class dbSta : public Sta, public odb::dbDatabaseObserver
{
 public:
  dbSta(Tcl_Interp* tcl_interp, odb::dbDatabase* db, utl::Logger* logger);
  ~dbSta() override;

  enum InstType
  {
    BLOCK,
    PAD,
    PAD_INPUT,
    PAD_OUTPUT,
    PAD_INOUT,
    PAD_POWER,
    PAD_SPACER,
    PAD_AREAIO,
    ENDCAP,
    FILL,
    TAPCELL,
    BUMP,
    COVER,
    ANTENNA,
    TIE,
    LEF_OTHER,
    STD_CELL,
    STD_BUF,
    STD_BUF_CLK_TREE,
    STD_BUF_TIMING_REPAIR,
    STD_INV,
    STD_INV_CLK_TREE,
    STD_INV_TIMING_REPAIR,
    STD_CLOCK_GATE,
    STD_LEVEL_SHIFT,
    STD_SEQUENTIAL,
    STD_PHYSICAL,
    STD_COMBINATIONAL,
    STD_OTHER
  };

  // Report Instances Type
  struct TypeStats
  {
    int count{0};
    int64_t area{0};
  };
  using InstTypeMap = std::map<InstType, TypeStats>;

  void initVars(Tcl_Interp* tcl_interp,
                odb::dbDatabase* db,
                utl::Logger* logger);

  // Creates a dbSta instance for the given dbBlock using the same context as
  // this dbSta instance (e.g. TCL interpreter, units, etc.)
  std::unique_ptr<dbSta> makeBlockSta(odb::dbBlock* block);

  odb::dbDatabase* db() { return db_; }
  dbNetwork* getDbNetwork() { return db_network_; }
  dbStaReport* getDbReport() { return db_report_; }

  float slack(const odb::dbNet* net, const MinMax* min_max);

  // Copy the activity annotated on from to to, for netlist edits that
  // replace a pin with an equivalent one.
  // - overwrite true: any annotation on from, including a cached
  //   ActivitySim entry, replaces the one on to.
  // - overwrite false: only explicit (user/SAIF/VCD) activity is copied,
  //   and only onto a pin without explicit activity. Cached ActivitySim
  //   entries are not copied.
  void copyUserActivity(odb::dbITerm* from, odb::dbITerm* to);
  void copyUserActivity(const Pin* from, const Pin* to, bool overwrite = true);
  // Swap explicit (non-simulation) user activity annotations between two pins
  // (e.g. pin swap).
  void swapUserActivity(const Pin* pin1, const Pin* pin2);
  // Activity annotated on pin, including a cached ActivitySim entry, or
  // nullopt when pin has none.
  std::optional<PwrActivity> userActivity(const Pin* pin);
  // Set the activity annotated on pin.
  void setUserActivity(const Pin* pin, const PwrActivity& activity);

  // Pin-level activity is not part of the odb ECO journal, and undoEco()
  // recreates deleted instances with new pins. Mirror each beginEco(),
  // commitEco() and undoEco() with these so explicit (non-simulation)
  // activity changed or deleted inside the journal is put back on undo.
  // Entries are keyed by instance and terminal name, so instances must not
  // be renamed inside a journal.
  void beginActivityJournal();
  void commitActivityJournal();
  // Call after odb::dbDatabase::undoEco().
  void restoreActivityJournal();

  // Move the SDC constraints on a replaced iterm or instance to the one
  // that replaces it. Call before the replaced one is destroyed.
  using Sta::moveConstraints;
  void moveConstraints(odb::dbITerm* from, odb::dbITerm* to);
  void moveConstraints(odb::dbInst* from, odb::dbInst* to);

  // From ord::OpenRoad::Observer
  void postReadLef(odb::dbTech* tech, odb::dbLib* library) override;
  void postReadDef(odb::dbBlock* block) override;
  void postReadDb(odb::dbDatabase* db) override;
  void postRead3Dbx(odb::dbChip* chip) override;

  // Find clock nets connected by combinational gates from the clock roots.
  odb::PtrSet<odb::dbNet> findClkNets();
  odb::PtrSet<odb::dbNet> findClkNets(Mode* mode);
  odb::PtrSet<odb::dbNet> findClkNets(const Clock* clk);

  void deleteInstance(Instance* inst) override;
  void deleteNet(Net* net) override;
  void connectPin(Instance* inst, Port* port, Net* net) override;
  void connectPin(Instance* inst, LibertyPort* port, Net* net) override;
  void disconnectPin(Pin* pin) override;
  void disconnectPinBefore(const Pin* pin) override;
  void deletePinBefore(const Pin* pin) override;
  void connectModNetPinAfter(const Pin* pin);
  // Either the instance's cell or to_cell may lack a liberty cell.
  void replaceCellBefore(const Instance* inst,
                         const LibertyCell* to_cell) override;
  void replaceCellAfter(const Instance* inst) override;

  void updateComponentsState() override;
  void registerStaState(dbStaState* state);
  void unregisterStaState(dbStaState* state);

  std::string getInstanceTypeText(InstType type) const;
  InstType getInstanceType(odb::dbInst* inst);
  void reportCellUsage(odb::dbModule* module,
                       bool verbose,
                       const char* file_name,
                       const char* stage_name);
  void countInstancesByType(odb::dbModule* module,
                            InstTypeMap& inst_type_stats,
                            std::vector<odb::dbInst*>& insts);
  void countPhysicalOnlyInstancesByType(InstTypeMap& inst_type_stats,
                                        std::vector<odb::dbInst*>& insts);
  void addInstanceByTypeInstance(odb::dbInst* inst,
                                 InstTypeMap& inst_type_stats);

  // bin_size: fixed bin width in user time units (e.g., ns).
  //           If 0.0, num_bins is used to determine bin width automatically.
  void reportTimingHistogram(int num_bins,
                             const MinMax* min_max,
                             float bin_size = 0.0) const;

  // Create a logic depth histogram report.
  void reportLogicDepthHistogram(int num_bins,
                                 bool exclude_buffers,
                                 bool exclude_inverters) const;

  // Get the levels of logic for all endpoints.
  std::vector<int> levelsOfLogic(bool exclude_buffers,
                                 bool exclude_inverters) const;

  utl::Logger* getLogger() { return logger_; }

  // Sanity checkers
  // Checks the timing graph against the database and raises an error if
  // they disagree.
  int checkSanity();
  void checkSanityNetlistConsistency() const;
  void checkSanityDrvrVertexEdges(const Pin* pin) const;
  void checkSanityDrvrVertexEdges(const odb::dbObject* term) const;
  void checkSanityDrvrVertexEdges() const;

  // Debugging utilities
  void dumpModInstPinSlacks(const char* mod_inst_name,
                            const char* filename,
                            const MinMax* min_max = MinMax::max());
  void dumpModInstGraphConnections(const char* mod_inst_name,
                                   const char* filename);

  using Sta::replaceCell;
  using Sta::slack;

  // Drivers sorted by (level, name) for determinism.
  const VertexSeq& levelizedDrvrVertices();
  // Discard the cached driver-vertex list. Callers that mutate the timing
  // graph outside the LevelizeObserver path (e.g. dbStaCbk on dbInst
  // create/destroy) must invalidate so the next query rebuilds.
  void invalidateLevelizedDrvrVertices();

 private:
  // User activity of pin unless it is a cached ActivitySim entry.
  std::optional<PwrActivity> explicitUserActivity(const Pin* pin);

  struct ActivityJournalEntry
  {
    odb::dbBlock* block = nullptr;
    // Empty for a block terminal.
    std::string inst_name;
    std::string term_name;
    // Unset when the pin had no explicit activity.
    std::optional<PwrActivity> activity;
  };

  // Record the explicit activity of pin before it changes. With
  // annotated_only, a pin without explicit activity is not recorded, since a
  // disconnected or deleted pin then needs no restore.
  void journalUserActivity(const Pin* pin, bool annotated_only = false);

  void makeReport() override;
  void makeNetwork() override;
  void makeSdcNetwork() override;
  void makeObservers() override;

  void replaceCell(Instance* inst,
                   Cell* to_cell,
                   LibertyCell* to_lib_cell) override;

  odb::dbDatabase* db_ = nullptr;
  utl::Logger* logger_ = nullptr;

  dbNetwork* db_network_ = nullptr;
  dbStaReport* db_report_ = nullptr;
  std::unique_ptr<dbStaCbk> db_cbk_;
  // dbBlockCallBackObj has set-semantics (one owner per object). For 3DIC the
  // top has no own dbBlock; callbacks must hook every chiplet's dbBlock, so
  // allocate one dbStaCbk per chiplet block here.
  std::vector<std::unique_ptr<dbStaCbk>> chiplet_cbks_;
  std::set<dbStaState*> sta_states_;

  VertexSeq levelized_drvr_vertices_;
  bool drvr_vertices_level_valid_ = false;

  // One level per open ECO journal.
  std::vector<std::vector<ActivityJournalEntry>> activity_journal_;
};

}  // namespace sta
