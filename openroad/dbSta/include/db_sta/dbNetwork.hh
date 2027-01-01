// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2019-2025, The OpenROAD Authors

#pragma once

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <mutex>
#include <set>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

#include "odb/PtrSetMap.h"
#include "odb/db.h"
#include "odb/dbObject.h"
#include "odb/dbSet.h"
#include "odb/dbTypes.h"
#include "odb/geom.h"
#include "sta/ConcreteNetwork.hh"
#include "sta/GraphClass.hh"
#include "sta/Liberty.hh"
#include "sta/Network.hh"
#include "sta/NetworkClass.hh"
#include "utl/Logger.h"

namespace sta {

class dbNetwork;

// This class handles callbacks from the network to the listeners
class dbNetworkObserver
{
 public:
  virtual ~dbNetworkObserver();

  virtual void postReadLiberty() = 0;
  virtual void postReadDb() {}

 private:
  dbNetwork* owner_ = nullptr;
  friend class dbNetwork;
};

// This adapter implements the network api for OpenDB.
// ConcreteNetwork is used for library/cell/port functions only.
class dbNetwork : public ConcreteNetwork
{
 public:
  dbNetwork();
  ~dbNetwork() override;

  void init(odb::dbDatabase* db, utl::Logger* logger);
  void setBlock(odb::dbBlock* block);
  void clear() override;
  CellPortIterator* portIterator(const Cell* cell) const override;

  // Sanity checkers
  // Checks the hierarchy consistency rules, for the whole design or for the
  // nets around obj, and raises an error if any rule is violated.
  // If none is, constructs that are legal but suspect (a net with no driver,
  // several drivers or one connection; a module that is empty or never
  // instantiated) are reported as warnings.  Returns the number of those.
  int checkAxioms(odb::dbObject* obj = nullptr) const;
  // The consistency rule checks of checkAxioms alone.  Reports each violation
  // as a warning and returns the number of warnings.  Raises no error.
  int checkConsistencyRules(odb::dbObject* obj = nullptr) const;

  void readLefAfter(odb::dbLib* lib);
  void readDefAfter(odb::dbBlock* block);
  void readDbAfter(odb::dbDatabase* db);
  void readLibertyAfter(LibertyLibrary* lib) override;

  // Pins synthesized for Liberty internal ports that have no LEF MTERM.
  // Such ports have a concrete Port but no ODB term/pin.
  bool hasInternalLibertyPins(const LibertyCell* cell) const;
  // Lazily create and return the internal pins of an instance.
  PinSeq internalPins(const Instance* instance) const;
  // Return already-created internal pins without creating any.
  PinSeq cachedInternalPins(const Instance* instance) const;
  // Drop an instance's active internal pins. Objects stay alive until clear()
  // so graph/query pointers into them cannot dangle.
  void invalidateInternalPins(const Instance* instance);

  void addObserver(dbNetworkObserver* observer);
  void removeObserver(dbNetworkObserver* observer);

  odb::dbBlock* block() const { return block_; }
  utl::Logger* getLogger() const { return logger_; }
  void location(const Pin* pin,
                // Return values.
                double& x,
                double& y,
                bool& exists) const override;
  odb::Point location(const Pin* pin) const;
  bool isPlaced(const Pin* pin) const;

  LibertyCell* libertyCell(Cell* cell) const override;
  const LibertyCell* libertyCell(const Cell* cell) const override;
  const LibertyCell* testCell(const Cell* cell) const;
  LibertyCell* libertyCell(odb::dbInst* inst);
  LibertyPort* libertyPort(const Pin*) const override;
  odb::dbInst* staToDb(const Instance* instance) const;
  void staToDb(const Instance* instance,
               odb::dbInst*& db_inst,
               odb::dbModInst*& mod_inst) const;
  void staToDb(const Pin* pin,
               odb::dbITerm*& iterm,
               odb::dbBTerm*& bterm,
               odb::dbModITerm*& moditerm) const;
  odb::dbObject* staToDb(const Pin* pin) const;

  odb::dbNet* staToDb(const Net* net) const;
  void staToDb(const Net* net, odb::dbNet*& dnet, odb::dbModNet*& modnet) const;

  odb::dbMaster* staToDb(const Cell* cell) const;
  odb::dbMaster* staToDb(const LibertyCell* cell) const;
  odb::dbMTerm* staToDb(const Port* port) const;
  odb::dbMTerm* staToDb(const LibertyPort* port) const;
  void staToDb(const Port* port,
               odb::dbBTerm*& bterm,
               odb::dbMTerm*& mterm,
               odb::dbModBTerm*& modbterm) const;

  Pin* dbToSta(odb::dbBTerm* bterm) const;
  Term* dbToStaTerm(odb::dbBTerm* bterm) const;
  Pin* dbToSta(odb::dbITerm* iterm) const;

  ///
  /// Convert odb::dbObject* to Pin* if it's a terminal type (odb::dbITerm or
  /// odb::dbBTerm or odb::dbModITerm)
  ///
  Pin* dbToSta(odb::dbObject* term_obj) const;
  Instance* dbToSta(odb::dbInst* inst) const;
  Net* dbToSta(odb::dbNet* net) const;
  const Net* dbToSta(const odb::dbNet* net) const;
  const Net* dbToSta(const odb::dbModNet* net) const;
  Cell* dbToSta(odb::dbMaster* master) const;
  Port* dbToSta(odb::dbMTerm* mterm) const;

  Instance* dbToSta(odb::dbModInst* inst) const;
  Cell* dbToSta(odb::dbModule* master) const;
  Pin* dbToSta(odb::dbModITerm* mod_iterm) const;
  Net* dbToSta(odb::dbModNet* net) const;
  Port* dbToSta(odb::dbModBTerm* modbterm) const;

  // ---- 3DIC (3DBlox) cross-chiplet STA ----
  // Top dbChip when a 3Dbx design is active; null otherwise.
  odb::dbChip* topChip() const { return top_chip_; }
  // Timing preconditions for building the 3DIC network (read-only; warns
  // STA-3001..3006 per problem and returns the verdict). Callers decline the
  // network on false rather than aborting -- the checks also run in pure-odb
  // structural flows via the read_3dbx observer callback.
  bool isChipSupportedForTiming(odb::dbChip* chip) const;
  // Install the (validated) top chip: build the per-block maps, index the
  // unfolded model, synthesize the top/master cells. Pure mechanism -- no
  // policy checks; callers gate on isChipSupportedForTiming first.
  void setTopChip(odb::dbChip* chip);
  // True when top_chip_ is a hierarchical chip (no own dbBlock, owns
  // dbChipInsts). Chip-aware iterators/accessors gate on this first.
  bool has3DicChip() const;
  // The one definition of "a 3DIC top": a block-less chip that owns
  // chip-insts. Usable before setTopChip (e.g. on the read_db restore path).
  static bool is3DicTopChip(odb::dbChip* chip);
  // Master block of a chiplet instance; null if the master chip is itself
  // hierarchical (no own dbBlock).
  odb::dbBlock* blockOf(odb::dbChipInst* chip_inst) const;
  // Inverse of blockOf: the chiplet instance that placed `block`, or null if
  // the block is not a chiplet master of the installed top chip.
  odb::dbChipInst* chipInstOf(odb::dbBlock* block) const;

  // Port for a bterm created after linking, placed ahead of the bus ports as
  // groupBusPorts places scalar ports. dbStaCbk::inDbBTermCreate
  Port* makeTopPortBeforeBusPorts(odb::dbBTerm* bterm);
  void setTopPortDirection(odb::dbBTerm* bterm, const odb::dbIoType& io_type);
  ObjectId id(const Port* port) const override;
  ObjectId id(const Cell* cell) const override;

  // generic connect pin -> net, supports all pin/net types
  void connectPin(Pin* pin, Net* net);
  // generic connect pin -> flat_net, hier_net.
  void connectPin(Pin* pin,
                  Net* flat_net,
                  Net* hier_net,
                  bool reassociate_hier_flat = true);
  // hierarchical support functions
  odb::dbModule* getNetDriverParentModule(Net* net,
                                          Pin*& driver_pin,
                                          bool hier = false);
  Instance* getOwningInstanceParent(Pin* pin);

  bool isSpecial(Net* net);
  void visitConnectedPins(const Net* net,
                          PinVisitor& visitor,
                          NetSet& visited_nets) const override;

  using Network::isConnected;
  bool isConnected(const Net* net, const Pin* pin) const override;
  bool isConnected(const Net* net1, const Net* net2) const override;
  bool isConnected(const Pin* source_pin, const Pin* dest_pin) const;
  // Connect source_pin to dest_pin through the hierarchy.  Both make the
  // flat net when the source has none, and call
  // odb::dbNet::hierarchicalConnect() for the ports and hierarchical nets.
  // A dest pin that is on another net is moved off it, in the flat view and
  // in the hierarchical view.
  // A caller that has the flat net can call the odb function directly; it
  // also takes a dbBTerm.
  void hierarchicalConnect(odb::dbITerm* source_pin,
                           odb::dbITerm* dest_pin,
                           const char* connection_name = "net");
  // The source keeps its flat net, or gets a new one.  That net takes the
  // leaf pins that the pin of the module instance leads to.
  void hierarchicalConnect(odb::dbITerm* source_pin,
                           odb::dbModITerm* dest_pin,
                           const char* connection_name = "net");
  void replaceHierModule(odb::dbModInst* mod_inst, odb::dbModule* module);
  void removeUnusedPortsAndPinsOnModuleInstances();

  ////////////////////////////////////////////////////////////////
  //
  // Implement network API
  //
  ////////////////////////////////////////////////////////////////

  bool linkNetwork(std::string_view top_cell_name,
                   bool make_black_boxes,
                   Report* report) override;
  bool isLinked() const override;

  ////////////////////////////////////////////////////////////////
  // Instance functions
  // Top level instance of the design (defined after link).
  Instance* topInstance() const override;
  // Name local to containing cell/instance.
  std::string name(const Instance* instance) const override;
  std::string name(const Port* port) const override;
  // Path name functions needed hierarchical verilog netlists.
  using ConcreteNetwork::pathName;
  std::string pathName(const Net* net) const override;

  std::string busName(const Port* port) const override;
  ObjectId id(const Instance* instance) const override;
  Cell* cell(const Instance* instance) const override;
  Instance* parent(const Instance* instance) const override;
  using ConcreteNetwork::isLeaf;
  bool isLeaf(const Instance* instance) const override;
  bool isLeaf(const Pin* pin) const override;
  Port* findPort(const Cell* cell, std::string_view name) const override;
  Instance* findInstance(std::string_view path_name) const override;
  Instance* findChild(const Instance* parent,
                      std::string_view name) const override;
  InstanceChildIterator* childIterator(const Instance* instance) const override;
  InstancePinIterator* pinIterator(const Instance* instance) const override;
  InstanceNetIterator* netIterator(const Instance* instance) const override;
  odb::dbModInst* getModInst(Instance* inst) const;

  ////////////////////////////////////////////////////////////////
  // Pin functions
  ObjectId id(const Pin* pin) const override;
  Pin* findPin(const Instance* instance,
               std::string_view port_name) const override;
  Pin* findPin(const Instance* instance, const Port* port) const override;
  Port* port(const Pin* pin) const override;
  Instance* instance(const Pin* pin) const override;
  Net* net(const Pin* pin) const override;
  void net(const Pin* pin,
           odb::dbNet*& db_net,
           odb::dbModNet*& db_modnet) const;

  ///
  /// Get a odb::dbNet connected to the input pin.
  /// - If both odb::dbNet and odb::dbModNet are connected to the input pin,
  ///   this function returns the odb::dbNet.
  /// - NOTE: If only odb::dbModNet is connected to the input pin, this
  ///   function returns nullptr. If you need to get the odb::dbNet
  ///   corresponding to the odb::dbModNet, use findFlatDbNet() instead.
  ///
  odb::dbNet* flatNet(const Pin* pin) const;

  ///
  /// Get a odb::dbModNet connected to the input pin.
  /// - If both odb::dbNet and odb::dbModNet are connected to the input pin,
  ///   this function returns the odb::dbModNet.
  /// - If only odb::dbNet is connected to the input pin, this function returns
  ///   nullptr.
  ///
  odb::dbModNet* hierNet(const Pin* pin) const;

  odb::dbITerm* flatPin(const Pin* pin) const;

  bool isFlat(const Pin* pin) const;
  bool isFlat(const Net* net) const;

  Term* term(const Pin* pin) const override;
  const PortDirection* direction(const Pin* pin) const override;
  VertexId vertexId(const Pin* pin) const override;
  void setVertexId(Pin* pin, VertexId id) override;
  // Find the connected odb::dbModITerm in the parent module of the input pin.
  odb::dbModITerm* findInputModITermInParent(const Pin* input_pin) const;

  ////////////////////////////////////////////////////////////////
  // Terminal functions
  Net* net(const Term* term) const override;
  odb::dbNet* flatNet(const Term* term) const;
  Pin* pin(const Term* term) const override;
  ObjectId id(const Term* term) const override;

  ////////////////////////////////////////////////////////////////
  // Cell functions
  std::string name(const Cell* cell) const override;

  void registerHierModule(const Cell* cell);
  void unregisterHierModule(const Cell* cell);

  ////////////////////////////////////////////////////////////////
  // Port functions
  Cell* cell(const Port* port) const override;

  bool isConcretePort(const Port*) const;

  LibertyPort* libertyPort(const Port* port) const override;
  const PortDirection* direction(const Port* port) const override;

  ////////////////////////////////////////////////////////////////
  // Net functions
  ObjectId id(const Net* net) const override;
  Net* findNet(const Instance* instance,
               std::string_view net_name) const override;
  void findInstNetsMatching(const Instance* instance,
                            const PatternMatch* pattern,
                            // Return value.
                            NetSeq& nets) const override;
  std::string name(const Net* net) const override;
  Instance* instance(const Net* net) const override;
  bool isPower(const Net* net) const override;
  bool isGround(const Net* net) const override;
  NetPinIterator* pinIterator(const Net* net) const override;
  NetTermIterator* termIterator(const Net* net) const override;
  const Net* highestConnectedNet(const Net* net) const override;

  // Get the flat net (odb::dbNet) with the Net*.
  // If the net is a hierarchical net (odb::dbModNet), return nullptr
  odb::dbNet* flatNet(const Net* net) const;

  // Given a net or pin that may be hierarchical, find the corresponding flat
  // odb::dbNet by traversing the netlist.
  // If the net is already a flat net (odb::dbNet), it is returned as is.
  // If the net is a hierarchical net (odb::dbModNet), find the associated
  // odb::dbNet.
  odb::dbNet* findFlatDbNet(const Net* net) const;
  odb::dbNet* findFlatDbNet(const Pin* pin) const;

  // Given a net that may be hierarchical, find the corresponding flat
  // odb::dbNet by traversing the netlist and return it as Net*. If the net is
  // already a flat net, it is returned as is. If the net is a hierarchical net
  // (odb::dbModNet), find the associated odb::dbNet and return it as Net*.
  Net* findFlatNet(const Net* net) const;
  Net* findFlatNet(const Pin* pin) const;

  bool hasPort(const Net* net) const;

  // Return the highest net above the given net.
  // - If the net is a flat net, return it.
  // - If the net is a hier net (dbModNet), return the associated flat dbNet.
  // This ensures parasitic externality checks in ensureParasiticNode work
  // correctly: net_ is always a flat net, so the comparison net != net_
  // must also operate on flat nets.
  const Net* highestNetAbove(const Net* net) const override;

  ////////////////////////////////////////////////////////////////
  // Edit functions
  Instance* makeInstance(LibertyCell* cell,
                         std::string_view name,
                         Instance* parent) override;
  void makePins(Instance* inst) override;
  void replaceCell(Instance* inst, Cell* cell) override;
  // Deleting instance also deletes instance pins.
  void deleteInstance(Instance* inst) override;

  // Connect the port on an instance to a net.
  Pin* connect(Instance* inst, Port* port, Net* net) override;
  Pin* connect(Instance* inst, LibertyPort* port, Net* net) override;
  void connectPinAfter(Pin* pin);
  void disconnectPin(Pin* pin) override;
  void disconnectPinBefore(const Pin* pin);
  void deletePin(Pin* pin) override;
  // Each makeNet() returns a new flat net named in parent.  In a design with
  // hierarchy the net also gets its hierarchical net in the module of
  // parent, which a pin of that module joins when it is connected to the
  // flat net.
  Net* makeNet(Instance* parent = nullptr);
  Net* makeNet(std::string_view name, Instance* parent) override;
  Net* makeNet(std::string_view base_name,
               Instance* parent,
               const odb::dbNameUniquifyType& uniquify);
  Pin* makePin(Instance* inst, Port* port, Net* net) override;
  Port* makePort(Cell* cell, std::string_view name) override;
  void deleteNet(Net* net) override;
  void deleteNetBefore(const Net* net);
  void mergeInto(Net* net, Net* into_net) override;
  Net* mergedInto(Net* net) override;

  ////////////////////////////////////////////////////////////////
  // Sequential / Flop / Scan flop utility functions
  // clock pin functions
  bool isClockPin(odb::dbITerm* iterm) const;
  bool clockOn(odb::dbInst* inst) const;

  // d pin functions
  bool isDPin(odb::dbITerm* iterm) const;
  int getNumD(odb::dbInst* inst) const;

  // q(n) pin functions
  bool isQPin(odb::dbITerm* iterm) const;
  bool isInvertingQPin(odb::dbITerm* iterm) const;

  // clear/preset pin functions
  bool hasClear(odb::dbInst* inst) const;
  bool isClearPin(odb::dbITerm* iterm) const;
  bool hasPreset(odb::dbInst* inst) const;
  bool isPresetPin(odb::dbITerm* iterm) const;

  // scan cell/pin functions
  bool isScanCell(odb::dbInst* inst) const;
  bool isScanIn(odb::dbITerm* iterm) const;
  bool isScanEnable(odb::dbITerm* iterm) const;
  LibertyPort* getLibertyScanEnable(const LibertyCell* lib_cell) const;
  LibertyPort* getLibertyScanIn(const LibertyCell* lib_cell) const;
  LibertyPort* getLibertyScanOut(const LibertyCell* lib_cell) const;

  // supply pin functions
  bool isSupplyPin(odb::dbITerm* iterm) const;
  bool isValidFlop(odb::dbInst* FF) const;

  ////////////////////////////////////////////////////////////////

  // hierarchy handler, set in openroad tested in network child traverserser

  void setHierarchy() { db_->setHierarchy(true); }
  void disableHierarchy() { db_->setHierarchy(false); }
  bool hasHierarchy() const { return db_->hasHierarchy(); }
  void reassociatePinConnection(Pin* pin);

  int fromIndex(const Port* port) const override;
  int toIndex(const Port* port) const override;
  bool isBus(const Port*) const override;
  bool hasMembers(const Port* port) const override;
  Port* findMember(const Port* port, int index) const override;
  PortMemberIterator* memberIterator(const Port* port) const override;
  PinSet* drivers(const Pin* pin) override;
  PinSet* drivers(const Net* net) override;

  using Network::cell;
  using Network::direction;
  using Network::findCellsMatching;
  using Network::findInstNetsMatching;
  using Network::findNet;
  using Network::findNetsMatching;
  using Network::findPin;
  using Network::findPortsMatching;
  using Network::libertyCell;
  using Network::libertyLibrary;
  using Network::libertyPort;
  using Network::name;
  using Network::netIterator;
  using NetworkReader::makeCell;
  using NetworkReader::makeLibrary;

 private:
  class DbInstanceChildIterator;
  class DbInstanceNetIterator;
  class DbInstancePinIterator;
  class DbNetPinIterator;
  class DbNetTermIterator;
  class ModDbNetAssociation;
  class DbModNetAssociation;

  // Reset the block, 3DIC and cache state built from the database. Call only
  // after the non-Liberty libraries are deleted: it drops the handles to them.
  void resetDbState();
  // Delete the concrete libraries built from the database (LEF libraries and
  // the synthetic top cell libraries). Liberty libraries are kept.
  void deleteDbLibraries();
  // Unlink every Liberty cell and port from its dbMaster and dbMTerm. Leaves
  // dont-use attributes alone.
  void clearLibertyDbLinks();
  void readDbNetlistAfter();
  void checkLibertyCellsWithoutLef() const;
  void makeTopCell();
  Port* makeTopPort(odb::dbBTerm* bterm);
  void makeLibrary(odb::dbLib* lib);
  void makeCell(Library* library, odb::dbMaster* master);
  void findConstantNets();
  bool portMsbFirst(std::string_view port_name, std::string_view cell_name);
  ObjectId getDbNwkObjectId(const odb::dbObject* object) const;
  // The flat net or the hierarchical net that net is, for connect(); errors
  // if it is neither.
  void netsForConnect(const Net* net,
                      odb::dbNet*& flat_net,
                      odb::dbModNet*& mod_net) const;
  // Connects term to mod_net, which also puts it on the flat net of mod_net,
  // or to flat_net when mod_net is null.
  template <typename Term>
  void connectToNets(Term* term,
                     odb::dbNet* flat_net,
                     odb::dbModNet* mod_net) const;
  // A new top-level port on flat_net, or on mod_net and its flat net when
  // mod_net is not null.
  odb::dbBTerm* makeBTermForConnect(const char* port_name,
                                    odb::dbNet* flat_net,
                                    odb::dbModNet* mod_net) const;
  // A new flat net for a connection from pin, named in its parent instance.
  odb::dbNet* makeFlatNetOf(odb::dbITerm* pin, const char* base_name);
  double dbuToMeters(int dist) const;

  bool isTopInstanceOrNull(const Instance* instance) const;
  bool isConcreteCell(const Cell*) const;
  void registerConcretePort(const Port*);
  void disconnectPin(Pin* pin, Net*);
  void reassociateHierFlatNet(odb::dbModNet* mod_net,
                              odb::dbNet* new_flat_net,
                              odb::dbNet* orig_flat_net);

  odb::dbBTerm* staToDb(const Term* term) const;
  void staToDb(const Term* term,
               odb::dbITerm*& iterm,
               odb::dbBTerm*& bterm,
               odb::dbModBTerm*& modbterm) const;
  void staToDb(const Cell* cell,
               odb::dbMaster*& master,
               odb::dbModule*& module) const;
  void staToDb(const PortDirection* dir,
               odb::dbSigType& sig_type,
               odb::dbIoType& io_type) const;
  Term* dbToStaTerm(odb::dbModBTerm* modbterm) const;
  const PortDirection* dbToSta(const odb::dbSigType& sig_type,
                               const odb::dbIoType& io_type) const;

  bool isPGSupply(odb::dbITerm* iterm) const;
  bool isPGSupply(odb::dbNet* net) const;
  // True when the only thing making bterm look like supply is the net it sits
  // on, i.e. it is a signal-typed port connected to a supply net.  Used to
  // hide those while keeping real (POWER/GROUND) supply ports visible.
  bool isSupplyOnlyByNet(odb::dbBTerm* bterm) const;

  // Sanity checkers
  odb::dbNet* checkRelatedDbNet(const odb::dbModNet*) const;
  void checkSanityModBTerms() const;
  void checkSanityModITerms() const;
  void checkSanityModuleInsts() const;
  void checkSanityEmptyModules() const;
  void checkSanityModInstTerms() const;
  void checkSanityUnusedModules() const;
  void checkSanityTermConnectivity() const;
  void checkSanityNetConnectivity(odb::dbObject* obj = nullptr) const;
  void checkSanityNameCollision(const odb::dbNet* net) const;
  void checkSanityNetLint(odb::dbObject* obj = nullptr) const;
  void checkSanityInstNames() const;
  void checkSanityNetNames() const;
  void checkSanityModNetNamesInModule(odb::dbModule* module) const;

  // 3DIC internal helpers
  // Encode/decode chip db objects as STA handles. A bump's Pin is its pad
  // inst's single dbITerm (ordinary iterm encoding). A dbChipInst (Instance)
  // / dbChipNet (Net) is a plain reinterpret_cast, discriminated at decode
  // by dbObject::getObjectType().
  Instance* dbToSta(odb::dbChipInst* chip_inst) const;
  Net* dbToSta(odb::dbChipNet* chip_net) const;
  odb::dbChipInst* staToDbChipInst(const Instance* instance) const;
  odb::dbChipNet* staToDbChipNet(const Net* net) const;
  // A bump's timing pin is its pad inst's single dbITerm (flat model);
  // nullptr for spare (unbound) bumps.
  odb::dbITerm* bumpPadITerm(odb::dbUnfoldedChipBumpInst* bump) const;
  // The chip-net above a chiplet boundary, reached from the boundary port, the
  // die-side net, or the bump's pad iterm. Null if the boundary is unbonded.
  // This is the net a cross-die parasitic network is keyed on, and the net the
  // 3D RCX bonds SPEF is written at.
  //
  // Read the bonds SPEF before the per-die SPEFs. A top-scope read replaces a
  // net's parasitic network where a -path read merges into it, so the other
  // order discards the die contributions without warning.
  odb::dbChipNet* chipNetAbove(odb::dbBTerm* bterm) const;
  odb::dbChipNet* chipNetAboveNet(const Net* net) const;
  odb::dbChipNet* chipNetOfPadITerm(odb::dbITerm* iterm) const;
  // Raw chip-net -> its per-unfold-path object (built in setTopChip).
  // Used by the chip-aware iterators to enumerate unfolded bumps.
  odb::dbUnfoldedChipNet* unfoldedChipNet(odb::dbChipNet* chip_net) const;
  // Synthesize the top Cell for a hierarchical chip plus one plain Cell per
  // chiplet master (a descriptive Port per bound chip-bump bterm), so
  // cell(chip_inst) is non-null for naming, and as the binding point for a
  // vendor ETM LibertyCell later. Bump timing pins are the bumps' pad
  // iterms, not these ports.
  void makeTopCellForChip(odb::dbChip* chip);

  // Stamp the per-block discriminator into the top bits of an ObjectId for
  // iterm/bterm/inst/net so identically-numbered objects in different chiplet
  // blocks don't collide as NetSet/PinSet keys. 0 when not in 3DIC mode.
  ObjectId blockDiscBits(const odb::dbObject* obj, odb::dbObjectType typ) const;

  void addDriverToCacheIfPresent(const Net* net, const Pin* drvr);
  void removeDriverFromCache(const Net* net, const Pin* drvr);

  // Strip the parent-instance prefix from a hierarchical name, treating
  // backslash-escaped slashes (\/) as literal name characters rather than
  // hierarchy separators.  Used to recover an in-module name from a
  // path-qualified one stored in ODB.
  static std::string stripParentPrefix(const std::string& name);
  // Length of the path of `module`'s instance plus the divider after it
  // when db_name starts with it, 0 for the top module, std::string::npos
  // otherwise. Matches dbModInst::getHierarchicalName() without building
  // it, as this runs for every name() of a dbInst or dbNet.
  size_t modulePrefixLength(std::string_view db_name,
                            const odb::dbModule* module) const;

  struct InternalPin
  {
    odb::dbInst* db_inst{nullptr};
    odb::dbMaster* master{nullptr};
    ConcretePort* port{nullptr};
    LibertyPort* liberty_port{nullptr};
    ObjectId id{0};
    VertexId vertex_id{0};
  };
  struct InternalPinCache
  {
    odb::dbMaster* master{nullptr};
    std::vector<InternalPin*> pins;
  };
  void addInternalLibertyPorts(Cell* cell, LibertyCell* liberty_cell);
  std::vector<InternalPin*> internalPinsForInst(odb::dbInst* db_inst) const;
  InternalPin* internalPin(const Pin* pin) const;
  Pin* internalPinToSta(InternalPin* pin) const;

  odb::dbDatabase* db_ = nullptr;
  utl::Logger* logger_ = nullptr;
  odb::dbBlock* block_ = nullptr;
  Instance* top_instance_;
  Cell* top_cell_ = nullptr;
  std::set<dbNetworkObserver*> observers_;

  // unique addresses for the db objects
  static constexpr unsigned DBITERM_ID = 0x0;
  static constexpr unsigned DBBTERM_ID = 0x1;
  static constexpr unsigned DBINST_ID = 0x2;
  static constexpr unsigned DBNET_ID = 0x3;
  static constexpr unsigned DBMODITERM_ID = 0x4;
  static constexpr unsigned DBMODBTERM_ID = 0x5;
  static constexpr unsigned DBMODINST_ID = 0x6;
  static constexpr unsigned DBMODNET_ID = 0x7;
  static constexpr unsigned DBMODULE_ID = 0x8;
  static constexpr unsigned DBCHIPINST_ID = 0x9;
  static constexpr unsigned DBCHIPBUMP_INST_ID = 0xA;
  static constexpr unsigned DBCHIPNET_ID = 0xB;
  static constexpr unsigned DBINTERNALPIN_ID = 0xC;
  static constexpr unsigned CONCRETE_OBJECT_ID = 0xF;
  // Number of lower bits used
  static constexpr unsigned DBIDTAG_WIDTH = 0x4;
  // 3DIC: width of the per-chiplet-block discriminator stamped into the upper
  // bits of an encoded ObjectId. With DBIDTAG_WIDTH=4 tag bits and a 20-bit
  // per-block db_id, this leaves 8 bits -> up to 256 unique chiplet blocks
  // (discriminators 0..255).
  static constexpr unsigned kBlockTagWidth = 8;
  static constexpr unsigned kBlockTagShift = 32 - kBlockTagWidth;        // 24
  static constexpr uint32_t kBlockTagMask = (1U << kBlockTagWidth) - 1;  // 0xFF

  std::set<const Cell*> hier_modules_;
  std::set<const Port*> concrete_ports_;
  // Returned by drivers() for a dbModNet with no flat dbNet.
  std::unique_ptr<PinSet> no_drivers_;

  // ---- 3DIC (3DBlox) state ----
  // Top dbChip of a 3Dbx design (hierarchical chip, no own dbBlock).
  odb::dbChip* top_chip_ = nullptr;
  // Chiplet master dbBlock -> the chip-inst that placed it. Duplicated
  // masters (a block placed by >1 chip-inst) are rejected in setTopChip
  // (STA-3004), so every entry here is a uniquely-placed master.
  odb::PtrMap<odb::dbBlock, odb::dbChipInst*> block_to_chip_inst_;
  // Per-block 0..N-1 discriminator stamped into upper ObjectId bits so
  // iterms/bterms/insts/nets from different chiplet blocks (each numbered
  // from 1) don't collide in NetSet/PinSet keys. Starts at 0 so a single
  // chiplet block stamps nothing (no-op, same as 2D).
  odb::PtrMap<odb::dbBlock, uint32_t> block_disc_;
  // One synthetic (non-Liberty) Cell per chiplet master, backing
  // cell()/port()/name() for chip-inst and chip-bump pins. Owned by
  // chip_master_lib_. Reset in resetDbState(), after the owning libraries are
  // deleted.
  odb::PtrMap<odb::dbChip, Cell*> chip_master_cells_;
  Library* chip_master_lib_ = nullptr;
  // Reverse lookups derived from the unfolded model (lazily refreshed by
  // ensureUnfoldedMapsFresh when the top chip-net count changes — picks up
  // Tcl-created chip-nets after read_3dbx):
  //   bump pad iterm -> owning chip-net (the ascent key: an inner-net walk
  //     that meets a connected pad iterm crosses into its chip-net)
  //   raw chip-net  -> its unfolded chip-net  (for the net-pin iterator)
  mutable odb::PtrMap<odb::dbITerm, odb::dbChipNet*> bump_to_chip_net_;
  // Die-side net -> the chip-net it reaches through one of its bump pads.
  mutable odb::PtrMap<odb::dbNet, odb::dbChipNet*> net_to_chip_net_;
  mutable odb::PtrMap<odb::dbChipNet, odb::dbUnfoldedChipNet*>
      chip_net_to_unfolded_;
  mutable std::atomic<size_t> unfolded_cache_net_count_{0};
  // Whether the maps above have been built at least once. Distinct from
  // (count == 0): a design legitimately with zero chip-nets is "built" with
  // empty maps and must not rebuild on every accessor call.
  mutable std::atomic<bool> unfolded_built_{false};
  // Serializes rebuilds in ensureUnfoldedMapsFresh.
  mutable std::mutex unfolded_mutex_;
  // (Re)build the unfolded model if the chip-net count changed, then rebuild
  // the lookup maps above. const so the chip-aware accessors can call it.
  void ensureUnfoldedMapsFresh() const;
  void buildUnfoldedMaps() const;

  // Synthesized internal pin state. Objects in all_internal_pins_ are kept
  // until clear() so Pin* references held by the timing graph stay valid.
  mutable ObjectId next_internal_pin_id_{1};
  mutable std::mutex internal_pins_mutex_;
  // Per concrete cell: Liberty internal ports synthesized as ConcretePorts
  // (missing from the LEF macro). Usually empty; avoids scanning all liberty
  // ports per instance when building the timing graph.
  std::unordered_map<const Cell*, std::vector<LibertyPort*>>
      internal_ports_by_cell_;
  mutable std::unordered_map<odb::dbInst*, InternalPinCache> internal_pins_;
  mutable std::vector<std::unique_ptr<InternalPin>> all_internal_pins_;
};

}  // namespace sta
