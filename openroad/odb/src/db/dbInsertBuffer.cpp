// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2019-2025, The OpenROAD Authors

#include "dbInsertBuffer.h"

#include <fmt/format.h>

#include <algorithm>
#include <cassert>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <optional>
#include <ranges>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "dbBTerm.h"
#include "dbCore.h"
#include "dbITerm.h"
#include "dbInst.h"
#include "dbModNet.h"
#include "dbModule.h"
#include "dbNet.h"
#include "odb/PtrSetMap.h"
#include "odb/db.h"
#include "odb/dbObject.h"
#include "odb/dbTypes.h"
#include "odb/geom.h"
#include "odb/util.h"
#include "utl/Logger.h"

namespace odb {

namespace {

// Buffer insertion connects the flat net of a pin in a step of its own, so
// these connect the hierarchical net alone.
void connectModNetOnly(dbITerm* iterm, dbModNet* mod_net)
{
  impl(iterm)->connectModNetOnly(impl(mod_net));
}

void connectModNetOnly(dbBTerm* bterm, dbModNet* mod_net)
{
  impl(bterm)->connectModNetOnly(impl(mod_net));
}

// Moves a pin to a flat net.  The pin stays on its hierarchical net, which
// takes `net` as its flat net.
void connectNetOnly(dbObject* pin, dbNet* net)
{
  if (pin->getObjectType() == dbITermObj) {
    impl(static_cast<dbITerm*>(pin))->connectNetOnly(impl(net));
  } else {
    impl(static_cast<dbBTerm*>(pin))->connectNetOnly(impl(net));
  }
}

}  // namespace

dbInsertBuffer::dbInsertBuffer(dbNet* net)
    : net_(net),
      block_(net ? net->getBlock() : nullptr),
      logger_(net ? net->getImpl()->getLogger() : nullptr)
{
  assert(net_ != nullptr);
  assert(block_ != nullptr);
  assert(logger_ != nullptr);
}

void dbInsertBuffer::resetMembers()
{
  buf_input_iterm_ = nullptr;
  buf_output_iterm_ = nullptr;
  new_flat_net_ = nullptr;
  new_mod_net_ = nullptr;
  target_module_ = nullptr;
  buffer_master_ = nullptr;
  new_buf_base_name_ = kDefaultBufBaseName;
  new_net_base_name_ = kDefaultNetBaseName;
  uniquify_ = dbNameUniquifyType::ALWAYS;
  orig_drvr_pin_ = nullptr;
  is_target_only_cache_.clear();
  module_reusable_nets_.clear();
}

dbInst* dbInsertBuffer::insertBufferBeforeLoad(
    dbObject* load_input_term,
    const dbMaster* buffer_master,
    const Point* loc,
    const char* new_buf_base_name,
    const char* new_net_base_name,
    const dbNameUniquifyType& uniquify)
{
  dlogInsertBufferStart(++insert_buffer_call_count_, "BeforeLoad");

  return insertBufferSimple(load_input_term,
                            buffer_master,
                            loc,
                            new_buf_base_name,
                            new_net_base_name,
                            uniquify,
                            /* insertBefore */ true);
}

dbInst* dbInsertBuffer::insertBufferAfterDriver(
    dbObject* drvr_output_term,
    const dbMaster* buffer_master,
    const Point* loc,
    const char* new_buf_base_name,
    const char* new_net_base_name,
    const dbNameUniquifyType& uniquify)
{
  dlogInsertBufferStart(++insert_buffer_call_count_, "AfterDriver");

  return insertBufferSimple(drvr_output_term,
                            buffer_master,
                            loc,
                            new_buf_base_name,
                            new_net_base_name,
                            uniquify,
                            /* insertBefore */ false);
}

dbInst* dbInsertBuffer::insertBufferSimple(dbObject* term_obj,
                                           const dbMaster* buffer_master,
                                           const Point* loc,
                                           const char* new_buf_base_name,
                                           const char* new_net_base_name,
                                           const dbNameUniquifyType& uniquify,
                                           bool insertBefore)
{
  validateArgumentsSimple(term_obj, buffer_master);
  resetMembers();

  target_module_ = (term_obj->getObjectType() == dbITermObj)
                       ? static_cast<dbITerm*>(term_obj)->getInst()->getModule()
                       : nullptr;
  buffer_master_ = buffer_master;
  new_buf_base_name_ = (new_buf_base_name && new_buf_base_name[0] != '\0')
                           ? new_buf_base_name
                           : kDefaultBufBaseName;
  new_net_base_name_ = (new_net_base_name && new_net_base_name[0] != '\0')
                           ? new_net_base_name
                           : kDefaultNetBaseName;
  uniquify_ = uniquify;

  // Store original driver pin before buffer insertion modifies net structure
  orig_drvr_pin_ = net_->getFirstDriverTerm();

  // 1. Check terminal type and connectivity.
  dbModNet* orig_mod_net = nullptr;
  if (!validateTermAndGetModNet(term_obj, orig_mod_net)) {
    return nullptr;
  }

  // 2. Check buffer validity and create buffer instance
  dbInst* buffer_inst = checkAndCreateBuffer();
  if (buffer_inst == nullptr) {
    return nullptr;
  }

  // 3. Create new net for one side of the buffer
  odb::PtrSet<dbObject> terms;
  terms.insert(term_obj);
  createNewFlatAndHierNets(terms);

  // 4. Rewire
  rewireBufferSimple(insertBefore, orig_mod_net, term_obj);

  // 5. Place the new buffer
  if (loc) {
    placeBufferAtLocation(buffer_inst, *loc);
  } else {
    placeBufferAtPin(buffer_inst, term_obj);
  }

  // 6. Set buffer attributes
  setBufferAttributes(buffer_inst);

  checkSanity();

  return buffer_inst;
}

dbInst* dbInsertBuffer::insertBufferBeforeLoads(
    const odb::PtrSet<dbObject>& load_pins,
    const dbMaster* buffer_master,
    const Point* loc,
    const char* new_buf_base_name,
    const char* new_net_base_name,
    const dbNameUniquifyType& uniquify,
    bool loads_on_diff_nets)
{
  validateArgumentsBeforeLoads(load_pins, buffer_master);
  dlogInsertBufferStart(++insert_buffer_call_count_, "BeforeLoads");

  resetMembers();

  buffer_master_ = buffer_master;
  new_buf_base_name_ = (new_buf_base_name && new_buf_base_name[0] != '\0')
                           ? new_buf_base_name
                           : kDefaultBufBaseName;
  new_net_base_name_ = (new_net_base_name && new_net_base_name[0] != '\0')
                           ? new_net_base_name
                           : kDefaultNetBaseName;
  uniquify_ = uniquify;

  if (loc == nullptr) {
    // Store original driver pin before buffer insertion modifies net structure
    orig_drvr_pin_ = net_->getFirstDriverTerm();
  }

  dlogBeforeLoadsParams(load_pins, loc, loads_on_diff_nets);

  // 1. Validate Load Pins & Find Lowest Common Ancestor (Hierarchy)
  target_module_ = validateLoadPinsAndFindLCA(load_pins, loads_on_diff_nets);
  if (target_module_ == nullptr) {
    return nullptr;  // Validation failed
  }

  // 2. Create Buffer Instance
  dbInst* buffer_inst = checkAndCreateBuffer();
  if (buffer_inst == nullptr) {
    logger_->error(
        utl::ODB,
        1205,
        "InsertBufferBeforeLoads: Failed to create buffer instance.");
  }

  // 3. Create Buffer Net
  createNewFlatAndHierNets(load_pins);
  if (new_flat_net_ == nullptr) {
    dbInst::destroy(buffer_inst);
    return nullptr;
  }

  // 4. Rewire load pin connections
  populateReusableModNets(load_pins);
  rewireBufferLoadPins(load_pins);
  impl(new_flat_net_)->claimRelatedModNets();

  // 5. Place the Buffer
  if (loc) {
    placeBufferAtLocation(buffer_inst, *loc);
  } else {
    placeBufferAtCentroid(buffer_inst, orig_drvr_pin_, load_pins);
  }

  // 6. Set buffer attributes
  setBufferAttributes(buffer_inst);

  dlogInsertBufferSuccess(buffer_inst);
  dlogSeparator();

  checkSanity();

  return buffer_inst;
}

bool dbInsertBuffer::validateTermAndGetModNet(const dbObject* term_obj,
                                              dbModNet*& mod_net) const
{
  mod_net = nullptr;

  // Check dont_touch flag of the target net
  if (net_->isDoNotTouch()) {
    return false;
  }

  // Validate term type and connectivity
  if (term_obj->getObjectType() == dbITermObj) {
    const dbITerm* iterm = static_cast<const dbITerm*>(term_obj);
    if (iterm->getNet() != net_) {
      return false;  // Not connected to this net
    }

    // Check dont_touch attribute
    if (checkDontTouch(iterm)) {
      return false;
    }

    mod_net = iterm->getModNet();
  } else if (term_obj->getObjectType() == dbBTermObj) {
    const dbBTerm* bterm = static_cast<const dbBTerm*>(term_obj);
    if (bterm->getNet() != net_) {
      return false;  // Not connected to this net
    }
    mod_net = bterm->getModNet();
  } else {
    logger_->error(
        utl::ODB,
        1217,
        "validateTermAndGetModNet: term_obj ({}) must be dbITerm or dbBTerm",
        term_obj->getTypeName());
  }

  return true;
}

dbInst* dbInsertBuffer::checkAndCreateBuffer()
{
  dbMTerm* input_mterm = nullptr;
  dbMTerm* output_mterm = nullptr;
  for (dbMTerm* mterm : const_cast<dbMaster*>(buffer_master_)->getMTerms()) {
    if (mterm->getSigType().isSupply()) {
      continue;
    }
    if (mterm->getIoType() == dbIoType::INPUT) {
      if (input_mterm != nullptr) {
        logger_->warn(utl::ODB,
                      1207,
                      "Buffer master '{}' has more than one input.",
                      buffer_master_->getConstName());
        return nullptr;
      }
      input_mterm = mterm;
    } else if (mterm->getIoType() == dbIoType::OUTPUT) {
      if (output_mterm != nullptr) {
        logger_->warn(utl::ODB,
                      1208,
                      "Buffer master '{}' has more than one output.",
                      buffer_master_->getConstName());
        return nullptr;
      }
      output_mterm = mterm;
    }
  }
  if (input_mterm == nullptr || output_mterm == nullptr) {
    logger_->warn(utl::ODB,
                  1209,
                  "Buffer master '{}' is not a simple buffer.",
                  buffer_master_->getConstName());
    return nullptr;
  }

  // Create a new buffer instance
  dbInst* buffer_inst = dbInst::create(block_,
                                       const_cast<dbMaster*>(buffer_master_),
                                       new_buf_base_name_,
                                       uniquify_,
                                       target_module_);

  buf_input_iterm_ = buffer_inst->getITerm(input_mterm);
  buf_output_iterm_ = buffer_inst->getITerm(output_mterm);

  return buffer_inst;
}

bool dbInsertBuffer::checkDontTouch(const dbITerm* iterm) const
{
  if (iterm == nullptr) {
    return false;
  }

  if (iterm->getInst()->isDoNotTouch()) {
    return true;
  }

  dbNet* net = iterm->getNet();
  return net != nullptr && net->isDoNotTouch();
}

void dbInsertBuffer::placeBufferAtLocation(dbInst* buffer_inst,
                                           const Point& loc,
                                           const char* reason)
{
  buffer_inst->setLocation(loc.getX(), loc.getY());
  buffer_inst->setPlacementStatus(dbPlacementStatus::PLACED);
  dlogPlacedBuffer(buffer_inst, loc, reason);
}

void dbInsertBuffer::placeBufferAtPin(dbInst* buffer_inst, const dbObject* term)
{
  int x = 0;
  int y = 0;
  if (getPinLocation(term, x, y)) {
    placeBufferAtLocation(buffer_inst, Point(x, y), "pin location");
  } else {
    buffer_inst->setPlacementStatus(dbPlacementStatus::UNPLACED);
    dlogUnplacedBuffer(buffer_inst, "pin location not available");
  }
}

void dbInsertBuffer::rewireBufferSimple(bool insertBefore,
                                        dbModNet* orig_mod_net,
                                        dbObject* term)
{
  dbNet* in_net = insertBefore ? net_ : new_flat_net_;
  dbNet* out_net = insertBefore ? new_flat_net_ : net_;
  dbModNet* in_mod_net = insertBefore ? orig_mod_net : nullptr;
  dbModNet* out_mod_net = insertBefore ? nullptr : orig_mod_net;

  // Connect buffer input
  buf_input_iterm_->connect(in_net);
  if (in_mod_net) {
    connectModNetOnly(buf_input_iterm_, in_mod_net);
  }

  // Connect buffer output
  buf_output_iterm_->connect(out_net);
  if (out_mod_net) {
    connectModNetOnly(buf_output_iterm_, out_mod_net);
  }

  // Connect the original terminal (load or driver) to the new net
  if (term->getObjectType() == dbITermObj) {
    dbITerm* iterm = static_cast<dbITerm*>(term);
    iterm->disconnect();  // Disconnect both flat and mod nets
    iterm->connect(new_flat_net_);
  } else if (term->getObjectType() == dbBTermObj) {
    dbBTerm* bterm = static_cast<dbBTerm*>(term);
    bterm->disconnect();
    bterm->connect(new_flat_net_);
  }
}

bool dbInsertBuffer::getPinLocation(const dbObject* pin, int& x, int& y) const
{
  if (pin == nullptr) {
    return false;
  }

  if (pin->getObjectType() == dbITermObj) {
    const dbITerm* iterm = static_cast<const dbITerm*>(pin);
    dbInst* inst = iterm->getInst();

    // Check if instance is placed first
    if (!inst->isPlaced()) {
      return false;
    }

    if (iterm->getAvgXY(&x, &y)) {
      return true;
    }

    // Fallback to instance origin (only if placed, which is guaranteed above)
    Point origin = inst->getOrigin();
    x = origin.getX();
    y = origin.getY();
    return true;
  }

  if (pin->getObjectType() == dbBTermObj) {
    const dbBTerm* bterm = static_cast<const dbBTerm*>(pin);
    return bterm->getFirstPinLocation(x, y);
  }

  return false;
}

bool dbInsertBuffer::computeCentroid(const dbObject* drvr_pin,
                                     const odb::PtrSet<dbObject>& load_pins,
                                     Point& result) const
{
  uint64_t sum_x = 0;
  uint64_t sum_y = 0;
  int count = 0;

  // Include driver pin
  int x = 0, y = 0;
  if (getPinLocation(drvr_pin, x, y)) {
    sum_x += x;
    sum_y += y;
    count++;
  }

  // Include load pins
  for (dbObject* pin : load_pins) {
    if (getPinLocation(pin, x, y)) {
      sum_x += x;
      sum_y += y;
      count++;
    }
  }

  // If no valid pin locations found (all unplaced), return false
  if (count == 0) {
    return false;
  }

  result
      = Point(static_cast<int>(sum_x / count), static_cast<int>(sum_y / count));
  return true;
}

dbNet* dbInsertBuffer::createNewFlatNet(
    const odb::PtrSet<dbObject>& connected_terms)
{
  // Create a new net for buffering in the target module.
  //
  // Algorithm:
  // - The new net will drive the connected_terms, and the original net will be
  //   connected to the buffer terminal.
  // - If connected_terms contains a BTerm, the new net is always named after
  //   the BTerm to ensure Verilog compatibility. If the original net or its
  //   modnet has the same name, they are renamed first to avoid collision.
  //   This handles the case where remove_buffers merges two port-named nets,
  //   leaving a BTerm on a net with a different port's name.

  std::string new_net_name = new_net_base_name_ ? new_net_base_name_ : "net";
  dbNameUniquifyType new_net_uniquify = uniquify_;

  // Find the first BTerm in connected_terms (if any) to use its port name
  // as the new net name for Verilog compatibility.
  dbBTerm* bterm = nullptr;
  for (dbObject* obj : connected_terms) {
    if (obj->getObjectType() == dbBTermObj) {
      bterm = static_cast<dbBTerm*>(obj);
      break;
    }
  }

  if (bterm) {
    std::string_view bterm_name{bterm->getConstName()};

    // Helper: generate a unique name to avoid collision with the port name.
    auto make_avoidance_name = [&] {
      return block_->makeNewNetName(
          target_module_, new_net_name.c_str(), dbNameUniquifyType::ALWAYS);
    };

    // Rename the original flat net and/or modnets if they have the same name
    // as any port moving to the new net.
    for (dbObject* obj : connected_terms) {
      if (obj->getObjectType() != dbBTermObj) {
        continue;
      }
      auto* load_bterm = static_cast<dbBTerm*>(obj);
      const std::string_view load_bterm_name{load_bterm->getConstName()};
      const bool flat_net_collides
          = (load_bterm_name == block_->getBaseName(net_->getConstName()));
      dbModNet* load_mnet = load_bterm->getModNet();
      const bool mod_net_collides
          = (load_mnet
             && std::string_view{load_mnet->getConstName()} == load_bterm_name);

      if (flat_net_collides || mod_net_collides) {
        const std::string avoidance_name = make_avoidance_name();
        if (flat_net_collides) {
          net_->rename(avoidance_name.c_str());
        }
        if (mod_net_collides) {
          load_mnet->rename(avoidance_name.c_str());
        }
      }
    }

    new_net_name = bterm_name;
    new_net_uniquify = dbNameUniquifyType::IF_NEEDED;
  }

  if (bterm == nullptr) {
    // New split nets are scalar wires. Keep their generated names easy to read
    // by replacing bracket characters before ODB stores the name.
    new_net_name = replaceBracketsWithUnderscores(new_net_name);
  }

  // Create a new net
  std::string full_new_net_name = block_->makeNewNetName(
      target_module_, new_net_name.c_str(), new_net_uniquify, nullptr, bterm);
  dbNet* new_net = dbNet::create(block_, full_new_net_name.c_str());
  if (new_net == nullptr) {
    logger_->error(
        utl::ODB,
        1203,
        "Failed to create a new net '{}'. There may be a name collision.",
        new_net_name);
  }

  return new_net;
}

std::string dbInsertBuffer::makeUniqueHierName(const dbModule* module,
                                               const std::string& base_name,
                                               const char* suffix) const
{
  // insertBuffer only punches scalar hierarchy ports, never bus ports.
  std::string name = replaceBracketsWithUnderscores(base_name);
  if (suffix != nullptr) {
    name += suffix;
  }
  std::string full = block_->makeNewNetName(
      module, name.c_str(), dbNameUniquifyType::IF_NEEDED_WITH_UNDERSCORE);
  return std::string(block_->getBaseName(full.c_str()));
}

int dbInsertBuffer::getModuleDepth(const dbModule* mod) const
{
  int depth = 0;
  while (mod != nullptr) {
    mod = mod->getParentModule();
    depth++;
  }
  return depth;
}

dbModule* dbInsertBuffer::findLCA(dbModule* m1, dbModule* m2) const
{
  dbModule* top_module = block_->getTopModule();
  if (m1 == nullptr || m2 == nullptr) {
    return top_module;
  }

  if (m1->getOwner() != m2->getOwner()) {
    logger_->error(utl::ODB,
                   1212,
                   "findLCA: Two modules '{}' (block: {}) and '{}' (block: {}) "
                   "must be in the same block.",
                   m1->getName(),
                   m1->getOwner()->getName(),
                   m2->getName(),
                   m2->getOwner()->getName());
  }

  if (m1 == top_module || m2 == top_module) {
    return top_module;
  }

  int d1 = getModuleDepth(m1);
  int d2 = getModuleDepth(m2);

  // Bring m1 and m2 to the same depth
  while (d1 > d2) {
    m1 = m1->getParentModule();
    d1--;
  }
  while (d2 > d1) {
    m2 = m2->getParentModule();
    d2--;
  }

  // Move up until they meet
  while (m1 != m2) {
    m1 = m1->getParentModule();
    m2 = m2->getParentModule();
  }
  return m1;
}

std::optional<bool> dbInsertBuffer::getCachedReusability(dbModNet* net) const
{
  auto it = is_target_only_cache_.find(net);
  if (it != is_target_only_cache_.end()) {
    return it->second;
  }
  return std::nullopt;
}

bool dbInsertBuffer::checkAllLoadsAreTargets(
    dbModNet* start_net,
    const odb::PtrSet<dbObject>& load_pins) const
{
  if (start_net == nullptr) {
    return true;
  }

  // Check cache first
  if (std::optional<bool> result = getCachedReusability(start_net)) {
    return *result;
  }

  odb::PtrSet<dbModNet> visited;

  std::function<bool(dbModNet*)> worker = [&](dbModNet* net) -> bool {
    if (net == nullptr) {
      return true;
    }

    // Check cache
    if (std::optional<bool> result = getCachedReusability(net)) {
      return *result;
    }

    // Cycle detection
    if (visited.contains(net)) {
      return true;
    }
    visited.insert(net);

    bool result = true;

    // 1. Check ITerms
    for (dbITerm* iterm : net->getITerms()) {
      if (!load_pins.contains(iterm)) {
        result = false;
        break;
      }
    }

    if (result) {
      // 1.1. Check BTerms.  A port of the block is a load too, reached when
      // the net feeds through a module to an output of the block.
      for (dbBTerm* bterm : net->getBTerms()) {
        if (!load_pins.contains(bterm)) {
          result = false;
          break;
        }
      }
    }

    if (result) {
      // 2. ModITerms (down)
      for (dbModITerm* miterm : net->getModITerms()) {
        if (dbModBTerm* child_bterm = miterm->getChildModBTerm();
            child_bterm
            && (child_bterm->getIoType() == dbIoType::INPUT
                || child_bterm->getIoType() == dbIoType::INOUT)) {
          if (dbModNet* child_net = child_bterm->getModNet();
              child_net && !worker(child_net)) {
            result = false;
            break;
          }
        }
      }
    }

    if (result) {
      // 3. Upward
      for (dbModBTerm* modbterm : net->getModBTerms()) {
        if (modbterm->getIoType() == dbIoType::OUTPUT
            || modbterm->getIoType() == dbIoType::INOUT) {
          if (dbModITerm* parent_moditerm = modbterm->getParentModITerm()) {
            if (dbModNet* parent_net = parent_moditerm->getModNet();
                parent_net && !worker(parent_net)) {
              result = false;
              break;
            }
          }
        }
      }
    }

    // Cache result
    markModNetReusability(net, result);
    return result;
  };

  return worker(start_net);
}

void dbInsertBuffer::populateReusableModNets(
    const odb::PtrSet<dbObject>& load_pins)
{
  // Algorithm:
  // 1. Iterate through each leaf-level load pin.
  // 2. Trace the hierarchy upwards from the load pin towards the target (LCA)
  //    module.
  // 3. At each hierarchical boundary, verify if the current dbModNet drives
  //    ONLY target loads.
  // 4. If isolated, cache the net as reusable; if not, stop tracing up for this
  //    path.

  // Iterate through all target load pins
  for (dbObject* load_obj : load_pins) {
    if (load_obj->getObjectType() != dbITermObj) {
      continue;
    }

    // Initialize tracing from the leaf terminal's module
    dbObject* trace_obj = load_obj;
    dbModule* trace_module = getModule(trace_obj);

    // Climb the hierarchy until the target common ancestor module is reached
    while (trace_module != target_module_) {
      // Find the hierarchical net connected to the current terminal
      dbModNet* modnet = getModNet(trace_obj);

      if (modnet == nullptr) {
        break;
      }

      // Check if this hierarchical net is isolated to target loads
      if (checkAllLoadsAreTargets(modnet, load_pins)) {
        // Cache the net as reusable for this module
        module_reusable_nets_[trace_module].insert(modnet);
      } else {
        // If this net drives non-target loads, any parent net driving this
        // will also be "dirty", so we stop traversing up this path.
        break;
      }

      // Find the input port (BTerm) of the current module to continue moving up
      dbModBTerm* modbterm = nullptr;
      for (dbModBTerm* mbterm : modnet->getModBTerms()) {
        if (mbterm->getIoType() == dbIoType::INPUT) {
          modbterm = mbterm;
          break;
        }
      }

      if (modbterm == nullptr) {
        break;
      }

      // Retrieve the pin on the instance of this module in the parent module
      dbModITerm* parent_pin = modbterm->getParentModITerm();
      if (parent_pin == nullptr) {
        break;
      }

      // Update trace module and object to continue upward traversal
      // dbModITerm -> dbModInst -> parent dbModule
      trace_module = parent_pin->getParent()->getParent();
      trace_obj = parent_pin;
    }
  }
}

void dbInsertBuffer::advanceToParentModule(dbObject*& load_obj,
                                           dbModule*& current_module,
                                           dbModITerm*& top_mod_iterm,
                                           dbModITerm* next_mod_iterm)
{
  load_obj = static_cast<dbObject*>(next_mod_iterm);
  current_module = current_module->getModInst()->getParent();
  top_mod_iterm = next_mod_iterm;
}

bool dbInsertBuffer::tryReuseParentPath(dbObject*& load_obj,
                                        dbModule*& current_module,
                                        dbModITerm*& top_mod_iterm,
                                        const odb::PtrSet<dbObject>& load_pins)
{
  // Check if there's an existing hierarchical connection to reuse.
  dbModNet* existing_mod_net = getModNet(load_obj);

  if (!existing_mod_net) {
    return false;
  }

  if (checkAllLoadsAreTargets(existing_mod_net, load_pins)) {
    // Check if it goes up (connected to ModBTerm)
    for (dbModBTerm* modbterm : existing_mod_net->getModBTerms()) {
      if (modbterm->getIoType() != dbIoType::INPUT) {
        continue;
      }
      dbModITerm* parent_iterm = modbterm->getParentModITerm();
      if (!parent_iterm) {
        continue;
      }

      // Found a reusable path. Move up the hierarchy.
      debugPrint(logger_,
                 utl::ODB,
                 "insert_buffer",
                 1,
                 "Reusing existing hierarchical pin '{}'",
                 parent_iterm->getHierarchicalName());

      // Add to cache BEFORE updating current_module
      module_reusable_nets_[current_module].insert(existing_mod_net);

      // Prepare for next iteration (moving up)
      advanceToParentModule(
          load_obj, current_module, top_mod_iterm, parent_iterm);
      return true;
    }
  }
  return false;
}

bool dbInsertBuffer::tryReuseModNetInModule(dbObject*& load_obj,
                                            dbModule*& current_module,
                                            dbModITerm*& top_mod_iterm)
{
  auto it = module_reusable_nets_.find(current_module);
  if (it == module_reusable_nets_.end()) {
    return false;
  }

  for (dbModNet* candidate_net : it->second) {
    // Check if this net has been tainted (marked as fan-in of the buffer)
    if (isMarkedAsNotReusable(candidate_net)) {
      continue;
    }

    dbModBTerm* modbterm = nullptr;
    for (dbModBTerm* bterm : candidate_net->getModBTerms()) {
      if (bterm->getIoType() == dbIoType::INPUT) {
        modbterm = bterm;
        break;
      }
    }

    if (modbterm) {
      dbModITerm* parent_moditerm = modbterm->getParentModITerm();
      if (parent_moditerm) {
        connect(load_obj, candidate_net);

        // Prepare for next iteration (moving up)
        advanceToParentModule(
            load_obj, current_module, top_mod_iterm, parent_moditerm);
        return true;
      }
    }
  }
  return false;
}

void dbInsertBuffer::createNewHierConnection(dbObject*& load_obj,
                                             dbModule*& current_module,
                                             dbModITerm*& top_mod_iterm,
                                             const std::string& base_name)
{
  // Name generation
  std::string unique_name = makeUniqueHierName(current_module, base_name);

  // Create Port (ModBTerm) on current module
  dbModBTerm* mod_bterm
      = dbModBTerm::create(current_module, unique_name.c_str());
  mod_bterm->setIoType(dbIoType::INPUT);

  // Create Net (ModNet) inside current module
  dbModNet* mod_net = dbModNet::create(current_module, unique_name.c_str());
  mod_bterm->connect(mod_net);

  // Register this new net as reusable for subsequent loads
  markModNetReusability(mod_net, true);
  module_reusable_nets_[current_module].insert(mod_net);

  // Connect lower level object (either leaf ITerm or previous ModITerm)
  connect(load_obj, mod_net);

  // Create Pin (ModITerm) on the instance of current module in the parent
  dbModInst* parent_mod_inst = current_module->getModInst();
  dbModITerm* mod_iterm
      = dbModITerm::create(parent_mod_inst, unique_name.c_str(), mod_bterm);

  // Prepare for next iteration (moving up)
  advanceToParentModule(load_obj, current_module, top_mod_iterm, mod_iterm);
}

void dbInsertBuffer::performFinalConnections(dbITerm* load_pin,
                                             dbITerm* drvr_term,
                                             dbModITerm* top_mod_iterm)
{
  // 4.1. Disconnect the load from the original net
  if (top_mod_iterm) {
    // If we established a hierarchical connection, we only want to disconnect
    // the flat net, preserving the ModNet connection we just made (or reused).
    load_pin->disconnectDbNet();
  } else {
    // If no hierarchical connection (same module), disconnect everything
    // as we will connect to a new ModNet (if applicable) in this module.
    load_pin->disconnect();
  }

  // 4.2. Connect load to the new ModNet
  // - IMPORTANT: dbSta prioritizes hier net connection over flat net
  //   connection. So hier net connection should be edited first.
  //   otherwise, STA caches may not be updated correctly.
  if (dbModNet* drvr_mod_net = drvr_term->getModNet()) {
    if (top_mod_iterm) {
      // Connect the top-most hierarchical pin to the buffer's output ModNet
      top_mod_iterm->disconnect();  // Disconnect both flat and hier nets
      top_mod_iterm->connect(drvr_mod_net);
    } else {
      // Load is in the same module as buffer, connect to ModNet if it exists
      load_pin->disconnect();
      connectModNetOnly(load_pin, drvr_mod_net);
    }
  }

  // 4.3. Connect load to the new flat net
  connectNetOnly(load_pin, drvr_term->getNet());
}

bool dbInsertBuffer::stitchLoadToDriver(dbITerm* load_pin,
                                        dbITerm* drvr_term,
                                        const odb::PtrSet<dbObject>& load_pins)
{
  dbModule* target_module = drvr_term->getInst()->getModule();
  dbModule* current_module = load_pin->getInst()->getModule();
  dbModITerm* top_mod_iterm = nullptr;

  if (current_module == target_module || !block_->getDb()->hasHierarchy()) {
    top_mod_iterm = nullptr;  // Already in same module, no hierarchy handling
  } else {
    dbObject* load_obj = static_cast<dbObject*>(load_pin);
    dbNet* load_net = load_pin->getNet();
    std::string base_name = block_->getBaseName(
        load_net ? load_net->getConstName() : net_->getConstName());

    while (current_module != target_module && current_module != nullptr) {
      if (current_module->getModInst()
          == nullptr) {  // current_module is top module
        logger_->error(
            utl::ODB,
            1206,
            "Cannot create hierarchical connection: '{}' is not a descendant "
            "of '{}'.",
            load_pin->getInst()->getName(),
            target_module->getName());
        break;
      }

      // 1. Check if the current net is reusable (using cache)
      if (tryReuseParentPath(
              load_obj, current_module, top_mod_iterm, load_pins)) {
        continue;
      }

      // 2. Check if there is ANY other ModNet in this module that we can reuse.
      if (tryReuseModNetInModule(load_obj, current_module, top_mod_iterm)) {
        continue;
      }

      // 3. Create ports & modnet
      createNewHierConnection(
          load_obj, current_module, top_mod_iterm, base_name);
    }
  }

  // 4. Perform connections
  performFinalConnections(load_pin, drvr_term, top_mod_iterm);

  return top_mod_iterm != nullptr;
}

dbModNet* dbInsertBuffer::getFirstDriverModNetInTargetModule(
    const odb::PtrSet<dbModNet>& modnets_in_target_module) const
{
  // 1. Find the driver terminal of this flat net
  dbObject* driver_term = net_->getFirstDriverTerm();
  if (driver_term == nullptr) {
    return nullptr;
  }

  // 2. Get the driver's modnet
  dbModNet* curr_modnet = getModNet(driver_term);

  // 3. Traverse fanout from driver's modnet to find target module's modnet
  return curr_modnet->findInHierarchy(
      [&](dbModNet* modnet) {
        return modnets_in_target_module.contains(modnet);
      },
      dbHierSearchDir::FANOUT);
}

dbModNet* dbInsertBuffer::getModNet(const dbObject* obj) const
{
  if (obj->getObjectType() == dbITermObj) {
    return static_cast<const dbITerm*>(obj)->getModNet();
  }
  if (obj->getObjectType() == dbModITermObj) {
    return static_cast<const dbModITerm*>(obj)->getModNet();
  }
  if (obj->getObjectType() == dbBTermObj) {
    return static_cast<const dbBTerm*>(obj)->getModNet();
  }
  assert(false);
  return nullptr;
}

dbNet* dbInsertBuffer::getNet(const dbObject* obj) const
{
  if (obj->getObjectType() == dbITermObj) {
    return static_cast<const dbITerm*>(obj)->getNet();
  }
  if (obj->getObjectType() == dbBTermObj) {
    return static_cast<const dbBTerm*>(obj)->getNet();
  }
  return nullptr;
}

dbModule* dbInsertBuffer::getModule(const dbObject* obj) const
{
  if (obj->getObjectType() == dbITermObj) {
    return static_cast<const dbITerm*>(obj)->getInst()->getModule();
  }
  if (obj->getObjectType() == dbBTermObj) {
    return block_->getTopModule();
  }
  if (obj->getObjectType() == dbModITermObj) {
    // The module that the module instance of the pin is in.
    return static_cast<const dbModITerm*>(obj)->getParent()->getParent();
  }
  return nullptr;
}

std::string dbInsertBuffer::getName(const dbObject* obj) const
{
  if (obj->getObjectType() == dbITermObj) {
    return static_cast<const dbITerm*>(obj)->getMTerm()->getName();
  }
  if (obj->getObjectType() == dbBTermObj) {
    return static_cast<const dbBTerm*>(obj)->getName();
  }
  assert(false);
  return "";
}

void dbInsertBuffer::connect(dbObject* obj, dbNet* net)
{
  if (obj->getObjectType() == dbITermObj) {
    static_cast<dbITerm*>(obj)->connect(net);
  } else if (obj->getObjectType() == dbBTermObj) {
    static_cast<dbBTerm*>(obj)->connect(net);
  } else {
    assert(false);
  }
}

void dbInsertBuffer::connect(dbObject* obj, dbModNet* net)
{
  if (obj->getObjectType() == dbITermObj) {
    connectModNetOnly(static_cast<dbITerm*>(obj), net);
  } else if (obj->getObjectType() == dbModITermObj) {
    static_cast<dbModITerm*>(obj)->connect(net);
  } else if (obj->getObjectType() == dbBTermObj) {
    connectModNetOnly(static_cast<dbBTerm*>(obj), net);
  } else {
    assert(false);
  }
}

void dbInsertBuffer::ensureFlatNetConnection(dbObject* driver, dbObject* load)
{
  dbNet* driver_net = getNet(driver);
  dbNet* load_net = getNet(load);

  if (driver_net && load_net) {
    if (driver_net != load_net) {
      driver_net->mergeNet(load_net);
    }
  } else if (driver_net) {
    connect(load, driver_net);
  } else if (load_net) {
    connect(driver, load_net);
  } else {
    const char* base_name = hier_net_base_name_.c_str();
    dbModNet* driver_modnet = getModNet(driver);
    dbModNet* load_modnet = getModNet(load);

    if (driver_modnet) {
      base_name = driver_modnet->getConstName();
    } else if (load_modnet) {
      base_name = load_modnet->getConstName();
    }

    dbNet* new_net = nullptr;
    if (driver_modnet == nullptr && load_modnet == nullptr
        && block_->getDb()->hasHierarchy()) {
      // The two pins are in one module.  The new net is a net of that
      // module, with its hierarchical net.
      dbModule* mod = getModule(driver);
      new_net = dbNet::create(block_, base_name, hier_uniquify_, mod);
      if (new_net) {
        dbModNet::create(mod, new_net);
      }
    } else {
      new_net = dbNet::create(block_, base_name, hier_uniquify_);
    }
    if (new_net) {
      connect(driver, new_net);
      connect(load, new_net);
    }
  }
}

void dbInsertBuffer::matchFlatNetName(dbObject* driver, dbObject* load)
{
  dbNet* flat_net = getNet(driver);
  if (flat_net == nullptr) {
    return;
  }

  // The name is already that of a hierarchical net with a pin of the flat
  // net on it.
  if (const dbModNet* mod_net = block_->findModNet(flat_net->getConstName())) {
    for (const dbITerm* iterm : mod_net->getITerms()) {
      if (iterm->getNet() == flat_net) {
        return;
      }
    }
    for (const dbBTerm* bterm : mod_net->getBTerms()) {
      if (bterm->getNet() == flat_net) {
        return;
      }
    }
  }

  // Rename to the modnet name connected to the driver
  if (const dbModNet* driver_mod_net = getModNet(driver)) {
    flat_net->rename(driver_mod_net->getHierarchicalName().c_str());
  } else if (const dbModNet* load_mod_net = getModNet(load)) {
    flat_net->rename(load_mod_net->getHierarchicalName().c_str());
  }
}

void dbInsertBuffer::connectSameModule(dbObject* driver, dbObject* load)
{
  dbModNet* driver_net = getModNet(driver);
  dbModNet* load_net = getModNet(load);

  if (driver_net && load_net) {
    if (driver_net != load_net) {
      driver_net->mergeModNet(load_net);
    }
  } else if (driver_net) {
    connect(load, driver_net);
  } else if (load_net) {
    connect(driver, load_net);
  }
  // With no hierarchical net on either pin, the flat net connects them.
  // ensureFlatNetConnection() makes the hierarchical net of a new flat net,
  // and hierarchicalConnect() that of a flat net that has none.
}

dbModNet* dbInsertBuffer::ensureModNet(dbObject* obj,
                                       dbModule* mod,
                                       dbNet* corresponding_flat_net,
                                       const char* suffix)
{
  dbModNet* mod_net = getModNet(obj);
  if (!mod_net) {
    mod_net = dbModNet::create(mod,
                               hier_net_base_name_.c_str(),
                               hier_uniquify_,
                               corresponding_flat_net);
    connect(obj, mod_net);
  }

  // Connect peer ITerms/BTerms on the same flat net in the same module scope.
  // This handles cases where obj is dbModITerm and we still need to connect
  // leaf ITerms to the modnet.
  connectPeerITerms(mod, mod_net, corresponding_flat_net);
  return mod_net;
}

void dbInsertBuffer::connectPeerITerms(dbModule* mod,
                                       dbModNet* mod_net,
                                       dbNet* corresponding_flat_net)
{
  if (corresponding_flat_net == nullptr) {
    return;
  }

  debugPrint(logger_,
             utl::ODB,
             "insert_buffer",
             3,
             "connectPeerITerms: mod='{}' flat_net='{}' iterms={}",
             mod->getName(),
             corresponding_flat_net->getConstName(),
             corresponding_flat_net->getITerms().size());

  for (dbITerm* peer_iterm : corresponding_flat_net->getITerms()) {
    if ((peer_iterm->getInst()->getModule() == mod)
        && (peer_iterm->getModNet() == nullptr)) {
      debugPrint(logger_,
                 utl::ODB,
                 "insert_buffer",
                 3,
                 "connectPeerITerms: connecting peer_iterm '{}'",
                 peer_iterm->getName());
      connectModNetOnly(peer_iterm, mod_net);
    }
  }

  // Connect BTerms if this is the top module
  if (mod == block_->getTopModule()) {
    for (dbBTerm* peer_bterm : corresponding_flat_net->getBTerms()) {
      if (peer_bterm->getModNet() == nullptr) {
        connectModNetOnly(peer_bterm, mod_net);
      }
    }
  }
}

dbModBTerm* dbInsertBuffer::findOrCreateTracePort(dbModule* current_mod,
                                                  dbModNet* mod_net,
                                                  dbIoType io_type,
                                                  const char* suffix,
                                                  dbNet* corresponding_flat_net)
{
  for (dbModBTerm* bterm : mod_net->getModBTerms()) {
    if (bterm->getIoType() == io_type) {
      return bterm;
    }
  }

  dbModule* parent_module = mod_net->getParent();
  assert(parent_module == current_mod);

  const std::string mod_net_name = mod_net->getName();
  std::string port_name = replaceBracketsWithUnderscores(mod_net_name);
  dbModInst* mod_inst = current_mod->getModInst();
  if (parent_module->findModBTerm(port_name.c_str()) != nullptr
      || (mod_inst != nullptr
          && mod_inst->findModITerm(port_name.c_str()) != nullptr)) {
    port_name = makeUniqueHierName(current_mod, port_name, suffix);
  } else if (port_name != mod_net_name) {
    // Sanitized port names must be unique in the Verilog module scope.
    const std::string full_port_name
        = block_->makeNewNetName(current_mod,
                                 port_name.c_str(),
                                 dbNameUniquifyType::IF_NEEDED_WITH_UNDERSCORE,
                                 corresponding_flat_net);
    port_name = block_->getBaseName(full_port_name.c_str());
  }

  assert(parent_module->findModBTerm(port_name.c_str()) == nullptr);
  dbModBTerm* port = dbModBTerm::create(parent_module, port_name.c_str());
  assert(port != nullptr);

  port->setIoType(io_type);
  port->connect(mod_net);

  if (mod_inst != nullptr) {
    dbModITerm* existing_mod_iterm = mod_inst->findModITerm(port_name.c_str());
    if (existing_mod_iterm == nullptr) {
      dbModITerm::create(mod_inst, port_name.c_str(), port);
    } else if (existing_mod_iterm->getChildModBTerm() != port) {
      logger_->error(
          utl::ODB,
          1218,
          "Parent moditerm '{}' already exists on modinst '{}' and is bound "
          "to a different modbterm while creating a trace port for modnet "
          "'{}'.",
          port_name,
          mod_inst->getName(),
          mod_net->getName());
    }
  }

  return port;
}

dbObject* dbInsertBuffer::traceUp(dbObject* current_obj,
                                  dbModule* current_mod,
                                  dbModule* target_mod,
                                  dbIoType io_type,
                                  const char* suffix,
                                  dbNet* corresponding_flat_net)
{
  while (current_mod != target_mod) {
    dbModNet* mod_net
        = ensureModNet(current_obj, current_mod, corresponding_flat_net);

    dbModBTerm* port = findOrCreateTracePort(
        current_mod, mod_net, io_type, suffix, corresponding_flat_net);

    current_obj = port->getParentModITerm();
    current_mod = current_mod->getModInst()->getParent();
  }
  return current_obj;
}

void dbInsertBuffer::connectDifferentModule(dbObject* driver,
                                            dbObject* load,
                                            dbModule* driver_mod,
                                            dbModule* load_mod)
{
  // Find the LCA of the driver and load modules.
  dbModule* lca = findLCA(driver_mod, load_mod);

  dbNet* driver_net = getNet(driver);
  dbNet* load_net = getNet(load);
  dbNet* corresponding_flat_net = driver_net ? driver_net : load_net;

  // The net of the driver may already enter the module of the load, or a
  // module above it, for an earlier load.  The load joins the net there.  A
  // path of its own up to the LCA would give each module on the way one more
  // port for the same net.
  if (driver_net != nullptr && (load_net == nullptr || load_net == driver_net)
      && getModNet(load) == nullptr
      && joinExistingHierNet(
          driver, driver_mod, load, load_mod, lca, driver_net)) {
    return;
  }

  // A load on the flat net of the driver may already be on the hierarchical
  // net that the driver reaches in its module: a flat connect puts it there.
  if (driver_net != nullptr && load_net == driver_net
      && meetInHierarchy(driver, driver_mod, load, load_mod, lca)) {
    return;
  }

  // Trace UP from driver to LCA
  dbObject* driver_lca_obj = traceUp(
      driver, driver_mod, lca, dbIoType::OUTPUT, "out", corresponding_flat_net);

  // Trace UP from load to LCA
  dbObject* load_lca_obj = traceUp(
      load, load_mod, lca, dbIoType::INPUT, "in", corresponding_flat_net);

  // Connect at LCA
  dbModNet* driver_modnet = getModNet(driver_lca_obj);
  dbModNet* load_modnet = getModNet(load_lca_obj);
  dbModNet* lca_modnet = nullptr;

  if (driver_modnet) {
    lca_modnet = driver_modnet;
  } else if (load_modnet) {
    lca_modnet = load_modnet;
  } else {
    dbNet* flat_net = getNet(driver);
    if (flat_net == nullptr) {
      flat_net = getNet(load);
    }
    lca_modnet = dbModNet::create(
        lca, hier_net_base_name_.c_str(), hier_uniquify_, flat_net);
  }

  connect(driver_lca_obj, lca_modnet);
  connect(load_lca_obj, lca_modnet);

  connectPeerITerms(lca, lca_modnet, corresponding_flat_net);
}

odb::PtrSet<dbModNet> dbInsertBuffer::hierNetsAbove(dbModNet* mod_net,
                                                    const dbModule* mod,
                                                    const dbModule* ancestor)
{
  odb::PtrSet<dbModNet> nets{mod_net};
  for (; mod != ancestor && !nets.empty();
       mod = mod->getModInst()->getParent()) {
    odb::PtrSet<dbModNet> nets_above;
    for (const dbModNet* net : nets) {
      for (const dbModBTerm* port : net->getModBTerms()) {
        const dbModITerm* pin = port->getParentModITerm();
        if (pin != nullptr && pin->getModNet() != nullptr) {
          nets_above.insert(pin->getModNet());
        }
      }
    }
    nets = std::move(nets_above);
  }
  return nets;
}

bool dbInsertBuffer::meetInHierarchy(const dbObject* driver,
                                     const dbModule* driver_mod,
                                     const dbObject* load,
                                     const dbModule* load_mod,
                                     const dbModule* lca) const
{
  dbModNet* driver_mod_net = getModNet(driver);
  dbModNet* load_mod_net = getModNet(load);
  if (driver_mod_net == nullptr || load_mod_net == nullptr) {
    return false;
  }
  const odb::PtrSet<dbModNet> driver_nets
      = hierNetsAbove(driver_mod_net, driver_mod, lca);
  const odb::PtrSet<dbModNet> load_nets
      = hierNetsAbove(load_mod_net, load_mod, lca);
  return std::ranges::any_of(load_nets, [&](dbModNet* mod_net) {
    return driver_nets.contains(mod_net);
  });
}

bool dbInsertBuffer::joinExistingHierNet(dbObject* driver,
                                         dbModule* driver_mod,
                                         dbObject* load,
                                         dbModule* load_mod,
                                         dbModule* lca,
                                         dbNet* driver_net)
{
  // Follow the hierarchical net of the driver itself, through the pins of
  // the module instances.  A hierarchical net of the same flat net that the
  // driver does not reach is not a place for the load to join.
  dbModNet* driver_mod_net = getModNet(driver);
  if (driver_mod_net == nullptr) {
    return false;
  }

  odb::PtrSet<dbModNet> nets = hierNetsAbove(driver_mod_net, driver_mod, lca);
  if (nets.empty()) {
    return false;
  }

  // Down from the LCA toward the module of the load, as far as the net goes.
  std::vector<dbModInst*> path_to_load;
  for (dbModule* mod = load_mod; mod != lca;
       mod = mod->getModInst()->getParent()) {
    path_to_load.push_back(mod->getModInst());
  }
  dbModule* join_mod = nullptr;
  dbModNet* join_net = nullptr;
  for (dbModInst* mod_inst : std::views::reverse(path_to_load)) {
    odb::PtrSet<dbModNet> nets_below;
    for (dbModNet* mod_net : nets) {
      for (dbModITerm* pin : mod_net->getModITerms()) {
        if (pin->getParent() != mod_inst) {
          continue;
        }
        dbModBTerm* port = pin->getChildModBTerm();
        if (port != nullptr && port->getModNet() != nullptr) {
          nets_below.insert(port->getModNet());
        }
      }
    }
    if (nets_below.empty()) {
      break;
    }
    nets = std::move(nets_below);
    join_mod = mod_inst->getMaster();
    join_net = *nets.begin();
  }
  if (join_net == nullptr) {
    return false;
  }

  // Make the ports from the module of the load up to that module, and
  // connect the pin of the highest one, or the load itself, to the net.
  dbObject* join_obj
      = traceUp(load, load_mod, join_mod, dbIoType::INPUT, "in", driver_net);
  connect(join_obj, join_net);
  return true;
}

void dbInsertBuffer::leafTermsBelow(const dbModITerm* mod_pin,
                                    std::vector<dbITerm*>& iterms,
                                    std::vector<dbBTerm*>& bterms) const
{
  const dbModBTerm* port = mod_pin->getChildModBTerm();
  dbModNet* inner_net = port != nullptr ? port->getModNet() : nullptr;
  if (inner_net == nullptr) {
    return;
  }

  // Every hierarchical net that the net inside the module leads to: down
  // through the pins of module instances and up through the ports of the
  // module, but not back out through mod_pin.
  odb::PtrSet<dbModNet> seen{inner_net};
  std::vector<dbModNet*> to_visit{inner_net};
  auto visit = [&](dbModNet* mod_net) {
    if (mod_net != nullptr && seen.insert(mod_net).second) {
      to_visit.push_back(mod_net);
    }
  };
  while (!to_visit.empty()) {
    dbModNet* mod_net = to_visit.back();
    to_visit.pop_back();
    for (dbITerm* iterm : mod_net->getITerms()) {
      iterms.push_back(iterm);
    }
    for (dbBTerm* bterm : mod_net->getBTerms()) {
      bterms.push_back(bterm);
    }
    for (dbModITerm* pin_below : mod_net->getModITerms()) {
      if (pin_below == mod_pin) {
        continue;
      }
      if (const dbModBTerm* port_below = pin_below->getChildModBTerm()) {
        visit(port_below->getModNet());
      }
    }
    for (dbModBTerm* port_above : mod_net->getModBTerms()) {
      const dbModITerm* pin_above = port_above->getParentModITerm();
      if (pin_above != nullptr && pin_above != mod_pin) {
        visit(pin_above->getModNet());
      }
    }
  }
}

void dbInsertBuffer::connectModulePin(dbObject* driver,
                                      dbModITerm* load,
                                      dbModule* driver_mod,
                                      dbModule* load_mod)
{
  // The flat net of the driver takes the leaf pins that the module pin
  // leads to.  They leave the flat net they are on.
  dbNet* driver_net = getNet(driver);
  dbNet* flat_net = driver_net != nullptr ? driver_net : net_;
  auto move_to_flat_net = [&](dbObject* leaf) {
    if (leaf != driver && getNet(leaf) != flat_net) {
      connectNetOnly(leaf, flat_net);
    }
  };

  // The order of the pins on a net changes the results of the tools that
  // read it.  This is the order dbSta connected them in before this code
  // took over: the pins on the net just inside the module by id, then the
  // driver, then the pins further away.
  const dbModBTerm* port = load->getChildModBTerm();
  if (port != nullptr && port->getModNet() != nullptr) {
    odb::PtrSet<dbITerm> pins_inside;
    for (dbITerm* iterm : port->getModNet()->getITerms()) {
      pins_inside.insert(iterm);
    }
    for (dbITerm* iterm : pins_inside) {
      move_to_flat_net(iterm);
    }
  }
  if (driver_net == nullptr) {
    connect(driver, flat_net);
  }
  std::vector<dbITerm*> iterms;
  std::vector<dbBTerm*> bterms;
  leafTermsBelow(load, iterms, bterms);
  for (dbITerm* iterm : iterms) {
    move_to_flat_net(iterm);
  }
  for (dbBTerm* bterm : bterms) {
    move_to_flat_net(bterm);
  }

  // The module pin leaves the hierarchical net it is on, unless that is
  // the net of the driver already.
  dbModNet* driver_mod_net = getModNet(driver);
  dbModNet* load_mod_net = load->getModNet();
  if (load_mod_net != nullptr && driver_mod == load_mod
      && load_mod_net == driver_mod_net) {
    return;
  }
  if (load_mod_net != nullptr) {
    load->disconnect();
  }

  if (driver_mod == load_mod) {
    // A module pin needs a hierarchical net, also when the driver is next
    // to it.
    load->connect(ensureModNet(driver, driver_mod, flat_net));
  } else {
    connectDifferentModule(driver, load, driver_mod, load_mod);
  }
}

void dbInsertBuffer::removeUnusedPortsAbove(const dbObject* driver,
                                            const dbObject* load)
{
  if (!block_->getDb()->hasHierarchy()) {
    return;
  }

  // The module instances above the two pins, with their depth.
  std::vector<std::pair<int, dbModInst*>> mod_insts;
  odb::PtrSet<dbModInst> seen;
  for (const dbObject* pin : {driver, load}) {
    std::vector<dbModInst*> above;
    for (dbModule* mod = getModule(pin);
         mod != nullptr && mod->getModInst() != nullptr;
         mod = mod->getModInst()->getParent()) {
      above.push_back(mod->getModInst());
    }
    for (size_t i = 0; i < above.size(); i++) {
      if (seen.insert(above[i]).second) {
        mod_insts.emplace_back(static_cast<int>(above.size() - i), above[i]);
      }
    }
  }

  // The deepest first: a port that is removed can leave the port above it
  // without a use.
  std::ranges::stable_sort(mod_insts, [](const auto& a, const auto& b) {
    return a.first > b.first;
  });
  for (const auto& [depth, mod_inst] : mod_insts) {
    mod_inst->removeUnusedPortsAndPins();
  }
}

void dbInsertBuffer::hierarchicalConnect(dbObject* driver,
                                         dbObject* load,
                                         const char* connection_name)
{
  dbModule* driver_mod = getModule(driver);
  dbModule* load_mod = getModule(load);

  // A pin of a module instance can be the load, in a design with
  // hierarchy.  It cannot be the driver.
  const bool load_is_mod_pin = load->getObjectType() == dbModITermObj;
  if (driver_mod == nullptr || load_mod == nullptr
      || driver->getObjectType() == dbModITermObj
      || (load_is_mod_pin && !block_->getDb()->hasHierarchy())) {
    logger_->error(
        utl::ODB, 1210, "hierarchicalConnect: Invalid driver or load object.");
    return;
  }

  // The name of the hierarchical nets and ports that this call creates.
  if (connection_name != nullptr && connection_name[0] != '\0') {
    hier_net_base_name_ = block_->getBaseName(connection_name);
    hier_uniquify_ = dbNameUniquifyType::IF_NEEDED_WITH_UNDERSCORE;
  } else {
    hier_net_base_name_ = kDefaultNetBaseName;
    hier_uniquify_ = uniquify_;
  }

  // A design without hierarchy has no hierarchical nets.
  if (!block_->getDb()->hasHierarchy()) {
    ensureFlatNetConnection(driver, load);
    return;
  }

  // A module pin as the load: the leaf pins it leads to are the loads of
  // the flat net.
  if (load_is_mod_pin) {
    connectModulePin(
        driver, static_cast<dbModITerm*>(load), driver_mod, load_mod);
    impl(getNet(driver))->claimRelatedModNets();
    return;
  }

  // Simple case (driver and load are in the same module)
  // - Connect the modnet.
  if (driver_mod == load_mod) {
    connectSameModule(driver, load);
  } else {
    // Complex case (driver and load are in different modules)
    // - Find the LCA of the driver and load modules.
    // - Connect the modnet of the driver to the modnet of the load.
    connectDifferentModule(driver, load, driver_mod, load_mod);
  }

  ensureFlatNetConnection(driver, load);

  // Two pins of one module on a flat net with no hierarchical net there: the
  // flat net gets one, and its pins in the module join it.
  if (driver_mod == load_mod && getModNet(driver) == nullptr) {
    ensureModNet(driver, driver_mod, getNet(driver));
  }

  matchFlatNetName(driver, load);
}

dbModule* dbInsertBuffer::validateLoadPinsAndFindLCA(
    const odb::PtrSet<dbObject>& load_pins,
    bool loads_on_diff_nets) const
{
  odb::PtrSet<dbNet> other_dbnets;
  dbModule* target_module = nullptr;
  bool first = true;

  // Check dont_touch flag of the target net
  if (net_->isDoNotTouch()) {
    logger_->warn(utl::ODB,
                  1202,
                  "InsertBufferBeforeLoads: Target net '{}' is dont_touch. "
                  "Cannot insert a buffer.",
                  net_->getName());
    return nullptr;
  }

  for (dbObject* load_obj : load_pins) {
    dlogTargetLoadPin(load_obj);

    if (load_obj == nullptr) {
      continue;
    }

    dbModule* curr_mod = nullptr;
    dbNet* load_net = nullptr;
    std::string load_name;

    // 1. Extract type-specific values
    if (load_obj->getObjectType() == dbITermObj) {
      dbITerm* iterm = static_cast<dbITerm*>(load_obj);
      load_net = iterm->getNet();
      load_name = iterm->getName();
      curr_mod = iterm->getInst()->getModule();

      // dont_touch check for term and net
      if (checkDontTouch(iterm)) {
        logger_->warn(utl::ODB,
                      1211,
                      "InsertBufferBeforeLoads: Load pin '{}' is dont_touch. "
                      "Cannot insert a buffer.",
                      load_name);
        return nullptr;
      }
    } else if (load_obj->getObjectType() == dbBTermObj) {
      dbBTerm* bterm = static_cast<dbBTerm*>(load_obj);
      load_net = bterm->getNet();
      load_name = bterm->getName();
      curr_mod = block_->getTopModule();

      // dont_touch check for net
      if (load_net && load_net->isDoNotTouch()) {
        logger_->warn(utl::ODB,
                      1201,
                      "InsertBufferBeforeLoads: Load pin '{}' is dont_touch. "
                      "Cannot insert a buffer.",
                      load_name);
        return nullptr;
      }
    } else {
      logger_->error(
          utl::ODB,
          1204,
          "InsertBufferBeforeLoads: Load object ({}) is not an ITerm or BTerm.",
          load_obj->getTypeName());
      return nullptr;
    }

    // 2. Common logic: connectivity check
    if (load_net != net_) {
      if (load_net) {
        other_dbnets.insert(load_net);
      }
      dlogDifferentDbNet(load_net);

      if (!loads_on_diff_nets) {
        logger_->error(utl::ODB,
                       1200,
                       "InsertBufferBeforeLoads: Load pin '{}' is "
                       "not connected to net '{}'.",
                       load_name,
                       net_->getName());
        return nullptr;
      }
    }

    // 3. Find LCA (Lowest Common Ancestor)
    if (first) {
      target_module = curr_mod;
      first = false;
    } else {
      target_module = findLCA(target_module, curr_mod);
    }
  }

  dlogLCAModule(target_module);
  dlogDumpNets(other_dbnets);

  return target_module;
}

void dbInsertBuffer::createNewFlatAndHierNets(
    const odb::PtrSet<dbObject>& connected_terms)
{
  new_flat_net_ = createNewFlatNet(connected_terms);

  // In a design with hierarchy the new net has a hierarchical net in the
  // module of the buffer.  A pin of that module that is connected to the flat
  // net joins it.
  new_mod_net_ = nullptr;
  if (block_->getDb()->hasHierarchy()) {
    dbModule* module
        = target_module_ != nullptr ? target_module_ : block_->getTopModule();
    dlogCreatingNewHierNet(module, new_flat_net_);
    new_mod_net_ = dbModNet::create(module, new_flat_net_);
  }
}

void dbInsertBuffer::rewireBufferLoadPins(
    const odb::PtrSet<dbObject>& load_pins)
{
  // 1.1. Connect Buffer Input to the Original Net
  buf_input_iterm_->connect(net_);
  dlogConnectedBufferInputFlat();

  // 1.2. Also connect to ModNet
  if (block_->getDb()->hasHierarchy()) {
    odb::PtrSet<dbModNet> related_modnets;
    net_->findRelatedModNets(related_modnets);
    dbModNet* orig_mod_net = nullptr;
    odb::PtrSet<dbModNet> modnets_in_target_module;
    for (dbModNet* modnet : related_modnets) {
      if (modnet->getParent() == target_module_) {
        modnets_in_target_module.insert(modnet);
      }
    }

    if (modnets_in_target_module.size() > 1) {
      orig_mod_net
          = getFirstDriverModNetInTargetModule(modnets_in_target_module);
    } else if (modnets_in_target_module.size() == 1) {
      orig_mod_net = *modnets_in_target_module.begin();
    }

    if (orig_mod_net) {
      // 1.2.1. Connect to the existing modnet
      connectModNetOnly(buf_input_iterm_, orig_mod_net);
      dlogConnectedBufferInputHier(orig_mod_net);
    } else {
      // 1.2.2. Connect to a new modnet if driver & buf hiers are different
      dbObject* drvr = net_->getFirstDriverTerm();
      if (drvr) {
        dbModule* drvr_mod = getModule(drvr);
        if (drvr_mod != target_module_) {
          hierarchicalConnect(drvr, buf_input_iterm_);
          dlogConnectedBufferInputViaHierConnect(drvr);
        }
      }
    }

    // Mark all nets in the fanin cone of the buffer input as non-reusable
    // to prevent creating loops when connecting the buffer output.
    if (dbModNet* input_mod_net = buf_input_iterm_->getModNet()) {
      markFaninModNetsNotReusable(input_mod_net);
    }
  }

  // 2. Connect Buffer Output to the New Net (Flat & Hier)
  buf_output_iterm_->connect(new_flat_net_);
  dlogConnectedBufferOutput();

  // 3. Move Target Loads to the New Net
  int num_loads = load_pins.size();
  int load_idx = 0;
  for (dbObject* load_obj : load_pins) {
    if (load_obj->getObjectType() == dbITermObj) {
      dbITerm* load = static_cast<dbITerm*>(load_obj);
      dlogCreatingHierConn(load_idx, num_loads, load);
      stitchLoadToDriver(load, buf_output_iterm_, load_pins);
    } else {
      assert(load_obj->getObjectType() == dbBTermObj);
      assert(target_module_ == block_->getTopModule());
      dbBTerm* load = static_cast<dbBTerm*>(load_obj);
      load->disconnect();  // Disconnect both flat and hier nets
      load->connect(new_flat_net_, new_mod_net_);
      dlogMovedBTermLoad(load_idx, num_loads, load);
    }
    load_idx++;
  }
}

bool dbInsertBuffer::isMarkedAsNotReusable(dbModNet* net) const
{
  std::optional<bool> result = getCachedReusability(net);
  return result && !*result;
}

void dbInsertBuffer::markModNetReusability(dbModNet* net,
                                           bool is_reusable) const
{
  is_target_only_cache_[net] = is_reusable;
}

void dbInsertBuffer::checkSanity() const
{
  if (logger_->debugCheck(utl::ODB, "insert_buffer_check_sanity", 1)) {
    net_->checkSanity();
    new_flat_net_->checkSanity();
  }
}

void dbInsertBuffer::markFaninModNetsNotReusable(dbModNet* net)
{
  if (!net) {
    return;
  }

  // If already marked as false, stop (already visited).
  if (isMarkedAsNotReusable(net)) {
    return;
  }
  markModNetReusability(net, false);

  // 1. Child Instances (Down hierarchy, but Upstream signal flow)
  // Look for Child OUTPUT ports driving this net.
  for (dbModITerm* miterm : net->getModITerms()) {
    dbModBTerm* child_bterm = miterm->getChildModBTerm();
    if (child_bterm
        && (child_bterm->getIoType() == dbIoType::OUTPUT
            || child_bterm->getIoType() == dbIoType::INOUT)) {
      if (dbModNet* child_net = child_bterm->getModNet()) {
        markFaninModNetsNotReusable(child_net);
      }
    }
  }

  // 2. Parent Module (Up hierarchy, but Upstream signal flow)
  // Look for Parent INPUT ports driving this net.
  for (dbModBTerm* mbterm : net->getModBTerms()) {
    if (mbterm->getIoType() == dbIoType::INPUT
        || mbterm->getIoType() == dbIoType::INOUT) {
      if (dbModITerm* parent_miterm = mbterm->getParentModITerm()) {
        if (dbModNet* parent_net = parent_miterm->getModNet()) {
          markFaninModNetsNotReusable(parent_net);
        }
      }
    }
  }
}

void dbInsertBuffer::placeBufferAtCentroid(
    dbInst* buffer_inst,
    const dbObject* drvr_pin,
    const odb::PtrSet<dbObject>& load_pins)
{
  Point placement_loc;
  if (computeCentroid(drvr_pin, load_pins, placement_loc)) {
    placeBufferAtLocation(buffer_inst, placement_loc, "centroid");
  } else {
    buffer_inst->setPlacementStatus(dbPlacementStatus::UNPLACED);
    dlogUnplacedBuffer(buffer_inst,
                       "centroid computation failed (no placed pins)");
  }
}

void dbInsertBuffer::setBufferAttributes(dbInst* buffer_inst)
{
  new_flat_net_->setSigType(net_->getSigType());
  buffer_inst->setSourceType(dbSourceType::TIMING);

  if (dbTechNonDefaultRule* ndr = net_->getNonDefaultRule()) {
    new_flat_net_->setNonDefaultRule(ndr);
  }
}

void dbInsertBuffer::dlogBeforeLoadsParams(
    const odb::PtrSet<dbObject>& load_pins,
    const Point* loc,
    bool loads_on_diff_nets) const
{
  debugPrint(
      logger_,
      utl::ODB,
      "insert_buffer",
      1,
      "BeforeLoads: Try inserting a buffer on dbNet={}, load_pins_size={}, "
      "buffer_master={}, loc=({}, {}), new_buf_base_name={}, "
      "new_net_base_name={}, uniquify={}, loads_on_diff_nets={}",
      net_->getName(),
      load_pins.size(),
      buffer_master_->getName(),
      loc ? loc->getX() : -1,
      loc ? loc->getY() : -1,
      new_buf_base_name_,
      new_net_base_name_,
      static_cast<int>(uniquify_),
      loads_on_diff_nets);
}

void dbInsertBuffer::dlogTargetLoadPin(const dbObject* load_obj) const
{
  debugPrint(logger_,
             utl::ODB,
             "insert_buffer",
             1,
             "BeforeLoads:   target load pin: {}",
             load_obj->getName());
}

void dbInsertBuffer::dlogDifferentDbNet(const dbNet* net) const
{
  debugPrint(logger_,
             utl::ODB,
             "insert_buffer",
             1,
             "BeforeLoads:   * is on different dbNet '{}'",
             net ? net->getName() : "<null>");
}

void dbInsertBuffer::dlogLCAModule(const dbModule* target_module) const
{
  if (logger_->debugCheck(utl::ODB, "insert_buffer", 1)) {
    dbModInst* target_mod_inst
        = target_module ? target_module->getModInst() : nullptr;
    debugPrint(logger_,
               utl::ODB,
               "insert_buffer",
               1,
               "BeforeLoads: LCA module: {} '{}'",
               target_module ? target_module->getName() : "null_module",
               target_mod_inst ? target_mod_inst->getHierarchicalName()
                               : "<top_or_null_mod_inst>");
  }
}

void dbInsertBuffer::dlogDumpNets(const odb::PtrSet<dbNet>& other_dbnets) const
{
  if (logger_->debugCheck(utl::ODB, "insert_buffer", 2)) {
    debugPrint(logger_, utl::ODB, "insert_buffer", 2, "[Dump this dbNet]");
    net_->dump(true);

    int other_dbnet_idx = 0;
    for (dbNet* other_dbnet : other_dbnets) {
      debugPrint(logger_,
                 utl::ODB,
                 "insert_buffer",
                 2,
                 "[Dump other dbNet {}]",
                 other_dbnet_idx++);
      other_dbnet->dump(true);
    }
  }
}

void dbInsertBuffer::dlogCreatingNewHierNet(const dbModule* module,
                                            const dbNet* flat_net) const
{
  debugPrint(logger_,
             utl::ODB,
             "insert_buffer",
             1,
             "Creating new hierarchical net (dbModNet) with base name '{}' "
             "in module '{}'",
             block_->getBaseName(flat_net->getConstName()),
             module->getName());
}

void dbInsertBuffer::dlogConnectedBufferInputFlat() const
{
  debugPrint(logger_,
             utl::ODB,
             "insert_buffer",
             1,
             "BeforeLoads: Connected buffer input '{}' to original "
             "flat net '{}'",
             buf_input_iterm_->getName(),
             net_->getName());
}

void dbInsertBuffer::dlogConnectedBufferInputHier(
    const dbModNet* orig_mod_net) const
{
  debugPrint(logger_,
             utl::ODB,
             "insert_buffer",
             1,
             "BeforeLoads: Connected buffer input '{}' to "
             "original hierarchical net '{}'",
             buf_input_iterm_->getName(),
             orig_mod_net->getHierarchicalName());
}

void dbInsertBuffer::dlogConnectedBufferInputViaHierConnect(
    const dbObject* drvr_term) const
{
  debugPrint(logger_,
             utl::ODB,
             "insert_buffer",
             1,
             "BeforeLoads: Connected buffer input '{}' to "
             "original hierarchical net '{}' via hierarchicalConnect",
             buf_input_iterm_->getName(),
             drvr_term->getName());
}

void dbInsertBuffer::dlogConnectedBufferOutput() const
{
  debugPrint(logger_,
             utl::ODB,
             "insert_buffer",
             1,
             "BeforeLoads: Connected buffer output '{}' to new "
             "flat net '{}'{}",
             buf_output_iterm_->getName(),
             new_flat_net_->getName(),
             new_mod_net_ ? fmt::format(" and new hierarchical net '{}'",
                                        new_mod_net_->getHierarchicalName())
                          : "");
}

void dbInsertBuffer::dlogCreatingHierConn(int load_idx,
                                          int num_loads,
                                          const dbITerm* load) const
{
  debugPrint(logger_,
             utl::ODB,
             "insert_buffer",
             1,
             "BeforeLoads: [load {}/{}] Creating hierarchical "
             "connection for load '{}'",
             load_idx + 1,
             num_loads,
             load->getName());
}

void dbInsertBuffer::dlogMovedBTermLoad(int load_idx,
                                        int num_loads,
                                        const dbBTerm* load) const
{
  debugPrint(logger_,
             utl::ODB,
             "insert_buffer",
             1,
             "BeforeLoads: [load {}/{}] Moved BTerm load '{}' "
             "to new flat net '{}'{}",
             load_idx + 1,
             num_loads,
             load->getName(),
             new_flat_net_->getName(),
             new_mod_net_ ? fmt::format(" and new hierarchical net '{}'",
                                        new_mod_net_->getHierarchicalName())
                          : "");
}

void dbInsertBuffer::dlogPlacedBuffer(const dbInst* buffer_inst,
                                      const Point& loc,
                                      const char* reason) const
{
  debugPrint(logger_,
             utl::ODB,
             "insert_buffer",
             1,
             "Placed the new buffer '{}' at ({}, {}) using {}",
             buffer_inst->getName(),
             loc.getX(),
             loc.getY(),
             reason);
}

void dbInsertBuffer::dlogUnplacedBuffer(const dbInst* buffer_inst,
                                        const char* reason) const
{
  debugPrint(logger_,
             utl::ODB,
             "insert_buffer",
             1,
             "Buffer '{}' set to UNPLACED: {}",
             buffer_inst->getName(),
             reason);
}

void dbInsertBuffer::dlogInsertBufferSuccess(const dbInst* buffer_inst) const
{
  debugPrint(logger_,
             utl::ODB,
             "insert_buffer",
             1,
             "BeforeLoads: Successfully inserted a new buffer '{}'",
             buffer_inst->getName());
}

void dbInsertBuffer::validateArgumentsSimple(
    const dbObject* term_obj,
    const dbMaster* buffer_master) const
{
  if (term_obj == nullptr) {
    logger_->error(
        utl::ODB, 1213, "insertBufferSimple: term_obj must not be null.");
  }

  if (buffer_master == nullptr) {
    logger_->error(
        utl::ODB, 1214, "insertBufferSimple: buffer_master must not be null.");
  }
}

void dbInsertBuffer::validateArgumentsBeforeLoads(
    const odb::PtrSet<dbObject>& load_pins,
    const dbMaster* buffer_master) const
{
  if (load_pins.empty()) {
    logger_->error(utl::ODB,
                   1215,
                   "insertBufferBeforeLoads: load_pins must not be empty.");
  }

  if (buffer_master == nullptr) {
    logger_->error(utl::ODB,
                   1216,
                   "insertBufferBeforeLoads: buffer_master must not be null.");
  }
}

void dbInsertBuffer::dlogSeparator() const
{
  debugPrint(logger_,
             utl::ODB,
             "insert_buffer",
             1,
             "-------------------------------------------------------");
}

void dbInsertBuffer::dlogInsertBufferStart(int count, const char* mode) const
{
  debugPrint(logger_,
             utl::ODB,
             "insert_buffer",
             1,
             "insert_buffer {}#{}",
             mode,
             count);
}

}  // namespace odb
