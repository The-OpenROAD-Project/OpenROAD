// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2023-2025, The OpenROAD Authors

#include <array>
#include <cstddef>
#include <cstdio>
#include <memory>
#include <sstream>
#include <stdexcept>
#include <string>

#include "db_sta/dbNetwork.hh"
#include "db_sta/dbSta.hh"
#include "fmt/format.h"
#include "gtest/gtest.h"
#include "odb/PtrSetMap.h"
#include "odb/db.h"
#include "odb/dbSet.h"
#include "odb/lefin.h"
#include "sta/Liberty.hh"
#include "sta/NetworkClass.hh"
#include "tst/fixture.h"
#include "utl/Logger.h"
#include "utl/deleter.h"

namespace odb {

namespace {

constexpr const char* kPrefix = "_main/openroad/dbSta/test/";
constexpr bool kDebugMsgs = false;

/*
  Extract the hierarchical information in human readable format.
  Shows the dbNet and dbModNet view of the database.
*/

void DbStrDebugHierarchy(dbBlock* block, std::stringstream& str_db)
{
  str_db << fmt::format("Debug: Data base tables for block at {}:\n",
                        block->getName());

  str_db << "Db nets (The Flat db view)\n";

  for (auto dbnet : block->getNets()) {
    str_db << fmt::format(
        "dbnet {} (id {})\n", dbnet->getName(), dbnet->getId());

    for (auto db_iterm : dbnet->getITerms()) {
      str_db << fmt::format(
          "\t-> Db Iterm {} ({})\n", db_iterm->getId(), db_iterm->getName());
    }
    for (auto db_bterm : dbnet->getBTerms()) {
      str_db << fmt::format("\t-> Db Bterm {}\n", db_bterm->getId());
    }
  }

  // got through the ports and their owner
  str_db << "Block ports\n\t\tBTerm Ports +++\n";
  dbSet<dbBTerm> block_bterms = block->getBTerms();
  for (auto bt : block_bterms) {
    str_db << fmt::format("\t\tBterm ({}) {} Net {} ({})  Mod Net {} ({}) \n",
                          bt->getId(),
                          bt->getName(),
                          bt->getNet() ? bt->getNet()->getName() : "",
                          bt->getNet() ? bt->getNet()->getId() : 0,
                          bt->getModNet() ? bt->getModNet()->getName() : "",
                          bt->getModNet() ? bt->getModNet()->getId() : 0);
  }
  str_db << "\t\tBTerm Ports ---\n";

  str_db << "The hierarchical db view:\n";
  dbSet<dbModule> block_modules = block->getModules();
  str_db << fmt::format("Content size {} modules\n", block_modules.size());
  for (auto mi : block_modules) {
    dbModule* cur_obj = mi;
    if (cur_obj == block->getTopModule()) {
      str_db << "Top Module\n";
    }
    str_db << fmt::format(
        "\tModule {} {}\n",
        (cur_obj == block->getTopModule()) ? "(Top Module)" : "",
        cur_obj->getName());
    // in case of top level, care as the bterms double up as pins
    if (cur_obj == block->getTopModule()) {
      for (auto bterm : block->getBTerms()) {
        str_db << fmt::format(
            "Top B-term {} dbNet {} ({}) modNet {} ({})\n",
            bterm->getName(),
            bterm->getNet() ? bterm->getNet()->getName() : "",
            bterm->getNet() ? bterm->getNet()->getId() : -1,
            bterm->getModNet() ? bterm->getModNet()->getName() : "",
            bterm->getModNet() ? bterm->getModNet()->getId() : -1);
      }
    }
    // got through the module ports and their owner
    str_db << "\t\tModBTerm Ports +++\n";

    dbSet<dbModBTerm> module_ports = cur_obj->getModBTerms();
    for (auto module_port : module_ports) {
      str_db << fmt::format(
          "\t\tPort {} Net {} ({})\n",
          module_port->getName(),
          module_port->getModNet() ? module_port->getModNet()->getName()
                                   : "No-modnet",
          module_port->getModNet() ? module_port->getModNet()->getId() : -1);
      str_db << fmt::format("\t\tPort parent {}\n\n",
                            module_port->getParent()->getName());
    }
    str_db << "\t\tModBTermPorts ---\n";

    str_db << "\t\tModule instances +++\n";
    dbSet<dbModInst> module_instances = mi->getModInsts();
    for (auto module_inst : module_instances) {
      str_db << fmt::format("\t\tMod inst {} ", module_inst->getName());
      dbModule* master = module_inst->getMaster();
      str_db << fmt::format("\t\tMaster {}\n\n",
                            module_inst->getMaster()->getName());
      dbBlock* owner = master->getOwner();
      if (owner != block) {
        str_db << "\t\t\tMaster owner in wrong block\n";
      }
      str_db << "\t\tConnections\n";
      for (dbModITerm* miterm_pin : module_inst->getModITerms()) {
        str_db << fmt::format(
            "\t\t\tModIterm : {} ({}) Mod Net {} ({}) \n",
            miterm_pin->getName(),
            miterm_pin->getId(),
            miterm_pin->getModNet() ? (miterm_pin->getModNet()->getName())
                                    : "No-net",
            miterm_pin->getModNet() ? miterm_pin->getModNet()->getId() : 0);
      }
    }
    str_db << "\t\tModule instances ---\n";
    str_db << "\t\tDb instances +++\n";
    for (dbInst* db_inst : cur_obj->getInsts()) {
      str_db << fmt::format("\t\tdb inst {}\n", db_inst->getName());
      str_db << "\t\tdb iterms:\n";
      dbSet<dbITerm> iterms = db_inst->getITerms();
      for (auto iterm : iterms) {
        dbMTerm* mterm = iterm->getMTerm();
        str_db << fmt::format(
            "\t\t\t\t iterm: {} ({}) Net: {} Mod net : {} ({})\n",
            mterm->getName(),
            iterm->getId(),
            iterm->getNet() ? iterm->getNet()->getName() : "unk-dbnet",
            iterm->getModNet() ? iterm->getModNet()->getName() : "unk-modnet",
            iterm->getModNet() ? iterm->getModNet()->getId() : -1);
      }
    }
    str_db << "\t\tDb instances ---\n";
    str_db << "\tModule nets (modnets) +++ \n";
    str_db << fmt::format("\t# mod nets {} in {} \n",
                          cur_obj->getModNets().size(),
                          cur_obj->getName());

    dbSet<dbModNet> mod_nets = cur_obj->getModNets();
    for (auto mod_net : mod_nets) {
      str_db << fmt::format(
          "\t\tNet: {} ({})\n", mod_net->getName(), mod_net->getId());
      str_db << "\t\tConnections -> modIterms/modbterms/bterms/iterms:\n";
      str_db << fmt::format("\t\t -> {} moditerms\n",
                            mod_net->getModITerms().size());
      for (dbModITerm* modi_term : mod_net->getModITerms()) {
        str_db << fmt::format("\t\t\t{}\n", modi_term->getName());
      }
      str_db << fmt::format("\t\t -> {} modbterms\n",
                            mod_net->getModBTerms().size());
      for (dbModBTerm* modb_term : mod_net->getModBTerms()) {
        str_db << fmt::format("\t\t\t{}\n", modb_term->getName());
      }
      str_db << fmt::format("\t\t -> {} iterms\n", mod_net->getITerms().size());
      for (dbITerm* db_iterm : mod_net->getITerms()) {
        str_db << fmt::format("\t\t\t{}\n", db_iterm->getName());
      }
      str_db << fmt::format("\t\t -> {} bterms\n", mod_net->getBTerms().size());
      for (dbBTerm* db_bterm : mod_net->getBTerms()) {
        str_db << fmt::format("\t\t\t{}\n", db_bterm->getName());
      }
    }
  }
}

/*
   Test fixture for hierarchical connect test
   ------------------------------------------

   Two modules, 1 with 1 inverter, second with 4 inverters.

   inv1 is instantiated in the top level
   inv4 is instantiated three levels down:
   level0 -- instantiation in root
   level1
   level2 -- contains 4 inverters

   Objective of this test is to stress the hierarchical connection code.

   root {inputs: i0; outputs: o0, o1, o2,o3}
       --> inv1 (module containing 1 inverter) this drives inv1_level0_inst
       --> inv4_level0_inst  {wrapper input: i0, outputs o0,o1,o2,o3}
           --> inv4_level1_inst {wrapper input: i0, outputs o0,o1,o2,o3}
               --> inv4_level2_inst {contains 4 inverters. Has input i0, outputs
   o0,01,o2,o3}
*/

class TestHconn : public ::tst::Fixture
{
 protected:
  void SetUp() override
  {
    using namespace std::string_literals;
    // this will be so much easier with read_def
    library_ = readLiberty(kPrefix + "Nangate45/Nangate45_typ.lib"s);
    lib_ = loadTechAndLib(
        "tech", "Nangate45", kPrefix + "Nangate45/Nangate45.lef"s);

    db_network_ = sta_->getDbNetwork();
    // turn on hierarchy
    db_network_->setHierarchy();

    // create a chain consisting of 4 buffers
    odb::dbChip* chip = odb::dbChip::create(db_.get(), db_->getTech());
    block_ = odb::dbBlock::create(chip, "top");
    db_network_->setBlock(block_);
    block_->setDieArea(odb::Rect(0, 0, 1000, 1000));
    // register proper callbacks for timer like read_def
    sta_->postReadDef(block_);

    root_mod_ = block_->getTopModule();

    // The bterms are created below during wiring
    // Note a bterm without a parent is a root bterm.

    // Make the inv1 module (contains 1 inverter).
    inv1_mod_master_ = dbModule::create(block_, "inv1_master_mod");
    inv1_mod_i0_port_ = dbModBTerm::create(inv1_mod_master_, "i0");
    inv1_mod_o0_port_ = dbModBTerm::create(inv1_mod_master_, "o0");

    inv1_mod_inst_
        = dbModInst::create(root_mod_, inv1_mod_master_, "inv1_mod_inst");

    inv1_mod_inst_i0_miterm_
        = dbModITerm::create(inv1_mod_inst_, "i0", inv1_mod_i0_port_);
    inv1_mod_inst_o0_miterm_
        = dbModITerm::create(inv1_mod_inst_, "o0", inv1_mod_o0_port_);
    // correlate the iterms and bterms
    inv1_mod_inst_i0_miterm_->setChildModBTerm(inv1_mod_i0_port_);
    inv1_mod_i0_port_->setParentModITerm(inv1_mod_inst_i0_miterm_);

    inv1_mod_inst_o0_miterm_->setChildModBTerm(inv1_mod_o0_port_);
    inv1_mod_o0_port_->setParentModITerm(inv1_mod_inst_o0_miterm_);

    inv1_1_ = dbInst::create(block_,
                             lib_->findMaster("INV_X1"),
                             "inv1_mod_inst/inst1",
                             false,
                             inv1_mod_master_);

    inv1_1_inst_ip0_ = inv1_1_->findITerm("A");
    inv1_1_inst_op0_ = inv1_1_->findITerm("ZN");

    inv4_mod_level0_master_ = dbModule::create(block_, "inv4_master_level0");
    inv4_mod_level0_master_i0_port_
        = dbModBTerm::create(inv4_mod_level0_master_, "i0");
    inv4_mod_level0_master_o0_port_
        = dbModBTerm::create(inv4_mod_level0_master_, "o0");
    inv4_mod_level0_master_o1_port_
        = dbModBTerm::create(inv4_mod_level0_master_, "o1");
    inv4_mod_level0_master_o2_port_
        = dbModBTerm::create(inv4_mod_level0_master_, "o2");
    inv4_mod_level0_master_o3_port_
        = dbModBTerm::create(inv4_mod_level0_master_, "o3");

    inv4_mod_level1_master_ = dbModule::create(block_, "inv4_master_level1");
    inv4_mod_level1_master_i0_port_
        = dbModBTerm::create(inv4_mod_level1_master_, "i0");
    inv4_mod_level1_master_o0_port_
        = dbModBTerm::create(inv4_mod_level1_master_, "o0");
    inv4_mod_level1_master_o1_port_
        = dbModBTerm::create(inv4_mod_level1_master_, "o1");
    inv4_mod_level1_master_o2_port_
        = dbModBTerm::create(inv4_mod_level1_master_, "o2");
    inv4_mod_level1_master_o3_port_
        = dbModBTerm::create(inv4_mod_level1_master_, "o3");

    inv4_mod_level2_master_ = dbModule::create(block_, "inv4_master_level2");
    inv4_mod_level2_master_i0_port_
        = dbModBTerm::create(inv4_mod_level2_master_, "i0");
    inv4_mod_level2_master_o0_port_
        = dbModBTerm::create(inv4_mod_level2_master_, "o0");
    inv4_mod_level2_master_o1_port_
        = dbModBTerm::create(inv4_mod_level2_master_, "o1");
    inv4_mod_level2_master_o2_port_
        = dbModBTerm::create(inv4_mod_level2_master_, "o2");
    inv4_mod_level2_master_o3_port_
        = dbModBTerm::create(inv4_mod_level2_master_, "o3");

    // During modinst creation we set the parent.
    inv4_mod_level0_inst_ = dbModInst::create(root_mod_,  // parent
                                              inv4_mod_level0_master_,
                                              "inv4_mod_level0_inst");
    inv4_mod_level0_inst_i0_miterm_
        = dbModITerm::create(inv4_mod_level0_inst_, "i0");
    inv4_mod_level0_inst_i0_miterm_->setChildModBTerm(
        inv4_mod_level0_master_i0_port_);
    inv4_mod_level0_master_i0_port_->setParentModITerm(
        inv4_mod_level0_inst_i0_miterm_);

    inv4_mod_level0_inst_o0_miterm_
        = dbModITerm::create(inv4_mod_level0_inst_, "o0");
    inv4_mod_level0_inst_o0_miterm_->setChildModBTerm(
        inv4_mod_level0_master_o0_port_);
    inv4_mod_level0_master_o0_port_->setParentModITerm(
        inv4_mod_level0_inst_o0_miterm_);

    inv4_mod_level0_inst_o1_miterm_
        = dbModITerm::create(inv4_mod_level0_inst_, "o1");
    inv4_mod_level0_inst_o1_miterm_->setChildModBTerm(
        inv4_mod_level0_master_o1_port_);
    inv4_mod_level0_master_o1_port_->setParentModITerm(
        inv4_mod_level0_inst_o1_miterm_);

    inv4_mod_level0_inst_o2_miterm_
        = dbModITerm::create(inv4_mod_level0_inst_, "o2");
    inv4_mod_level0_inst_o2_miterm_->setChildModBTerm(
        inv4_mod_level0_master_o2_port_);
    inv4_mod_level0_master_o2_port_->setParentModITerm(
        inv4_mod_level0_inst_o2_miterm_);

    inv4_mod_level0_inst_o3_miterm_
        = dbModITerm::create(inv4_mod_level0_inst_, "o3");
    inv4_mod_level0_inst_o3_miterm_->setChildModBTerm(
        inv4_mod_level0_master_o3_port_);
    inv4_mod_level0_master_o3_port_->setParentModITerm(
        inv4_mod_level0_inst_o3_miterm_);

    inv4_mod_level1_inst_
        = dbModInst::create(inv4_mod_level0_master_,  // parent
                            inv4_mod_level1_master_,
                            "inv4_mod_level1_inst");

    inv4_mod_level1_inst_i0_miterm_
        = dbModITerm::create(inv4_mod_level1_inst_, "i0");
    inv4_mod_level1_inst_i0_miterm_->setChildModBTerm(
        inv4_mod_level1_master_i0_port_);
    inv4_mod_level1_master_i0_port_->setParentModITerm(
        inv4_mod_level1_inst_i0_miterm_);

    inv4_mod_level1_inst_o0_miterm_
        = dbModITerm::create(inv4_mod_level1_inst_, "o0");
    inv4_mod_level1_inst_o0_miterm_->setChildModBTerm(
        inv4_mod_level1_master_o0_port_);
    inv4_mod_level1_master_o0_port_->setParentModITerm(
        inv4_mod_level1_inst_o0_miterm_);

    inv4_mod_level1_inst_o1_miterm_
        = dbModITerm::create(inv4_mod_level1_inst_, "o1");
    inv4_mod_level1_inst_o1_miterm_->setChildModBTerm(
        inv4_mod_level1_master_o1_port_);
    inv4_mod_level1_master_o1_port_->setParentModITerm(
        inv4_mod_level1_inst_o1_miterm_);

    inv4_mod_level1_inst_o2_miterm_
        = dbModITerm::create(inv4_mod_level1_inst_, "o2");
    inv4_mod_level1_inst_o2_miterm_->setChildModBTerm(
        inv4_mod_level1_master_o2_port_);
    inv4_mod_level1_master_o2_port_->setParentModITerm(
        inv4_mod_level1_inst_o2_miterm_);

    inv4_mod_level1_inst_o3_miterm_
        = dbModITerm::create(inv4_mod_level1_inst_, "o3");
    inv4_mod_level1_inst_o3_miterm_->setChildModBTerm(
        inv4_mod_level1_master_o3_port_);
    inv4_mod_level1_master_o3_port_->setParentModITerm(
        inv4_mod_level1_inst_o3_miterm_);

    inv4_mod_level2_inst_
        = dbModInst::create(inv4_mod_level1_master_,  // parent
                            inv4_mod_level2_master_,
                            "inv4_mod_level2_inst");

    inv4_mod_level2_inst_i0_miterm_
        = dbModITerm::create(inv4_mod_level2_inst_, "i0");
    inv4_mod_level2_inst_i0_miterm_->setChildModBTerm(
        inv4_mod_level2_master_i0_port_);
    inv4_mod_level2_master_i0_port_->setParentModITerm(
        inv4_mod_level2_inst_i0_miterm_);

    inv4_mod_level2_inst_o0_miterm_
        = dbModITerm::create(inv4_mod_level2_inst_, "o0");
    inv4_mod_level2_inst_o0_miterm_->setChildModBTerm(
        inv4_mod_level2_master_o0_port_);
    inv4_mod_level2_master_o0_port_->setParentModITerm(
        inv4_mod_level2_inst_o0_miterm_);

    inv4_mod_level2_inst_o1_miterm_
        = dbModITerm::create(inv4_mod_level2_inst_, "o1");
    inv4_mod_level2_inst_o1_miterm_->setChildModBTerm(
        inv4_mod_level2_master_o1_port_);
    inv4_mod_level2_master_o1_port_->setParentModITerm(
        inv4_mod_level2_inst_o1_miterm_);

    inv4_mod_level2_inst_o2_miterm_
        = dbModITerm::create(inv4_mod_level2_inst_, "o2");
    inv4_mod_level2_inst_o2_miterm_->setChildModBTerm(
        inv4_mod_level2_master_o2_port_);
    inv4_mod_level2_master_o2_port_->setParentModITerm(
        inv4_mod_level2_inst_o2_miterm_);

    inv4_mod_level2_inst_o3_miterm_
        = dbModITerm::create(inv4_mod_level2_inst_, "o3");
    inv4_mod_level2_inst_o3_miterm_->setChildModBTerm(
        inv4_mod_level2_master_o3_port_);
    inv4_mod_level2_master_o3_port_->setParentModITerm(
        inv4_mod_level2_inst_o3_miterm_);

    //
    // create the low level inverter instances, for now uniquely name them in
    // the scope of a block.

    inv4_1_ = dbInst::create(
        block_,
        lib_->findMaster("INV_X1"),
        "inv4_mod_level0_inst/inv4_mod_level1_inst/inv4_mod_level2_inst/inst1");

    // get the iterm off the instance. Just give the terminal name
    // offset used to find iterm.
    inv4_1_ip_ = inv4_1_->findITerm("A");
    inv4_1_op_ = inv4_1_->findITerm("ZN");

    inv4_2_ = dbInst::create(
        block_,
        lib_->findMaster("INV_X1"),
        "inv4_mod_level0_inst/inv4_mod_level1_inst/inv4_mod_level2_inst/inst2");
    inv4_2_ip_ = inv4_2_->findITerm("A");
    inv4_2_op_ = inv4_2_->findITerm("ZN");

    inv4_3_ = dbInst::create(
        block_,
        lib_->findMaster("INV_X1"),
        "inv4_mod_level0_inst/inv4_mod_level1_inst/inv4_mod_level2_inst/inst3");
    inv4_3_ip_ = inv4_3_->findITerm("A");
    inv4_3_op_ = inv4_3_->findITerm("ZN");

    inv4_4_ = dbInst::create(
        block_,
        lib_->findMaster("INV_X1"),
        "inv4_mod_level0_inst/inv4_mod_level1_inst/inv4_mod_level2_inst/inst4");
    inv4_4_ip_ = inv4_4_->findITerm("A");
    inv4_4_op_ = inv4_4_->findITerm("ZN");

    //
    // inv4_mod_level2_master is lowest level in hierarchy
    //
    inv4_mod_level2_master_->addInst(inv4_1_);
    inv4_mod_level2_master_->addInst(inv4_2_);
    inv4_mod_level2_master_->addInst(inv4_3_);
    inv4_mod_level2_master_->addInst(inv4_4_);

    inv4_mod_level2_inst_i0_mnet_ = dbModNet::create(
        inv4_mod_level2_master_, "inv4_mod_level2_inst_i0_mnet");
    inv4_mod_level2_inst_o0_mnet_ = dbModNet::create(
        inv4_mod_level2_master_, "inv4_mod_level2_inst_o0_mnet");
    inv4_mod_level2_inst_o1_mnet_ = dbModNet::create(
        inv4_mod_level2_master_, "inv4_mod_level2_inst_o1_mnet");
    inv4_mod_level2_inst_o2_mnet_ = dbModNet::create(
        inv4_mod_level2_master_, "inv4_mod_level2_inst_o2_mnet");
    inv4_mod_level2_inst_o3_mnet_ = dbModNet::create(
        inv4_mod_level2_master_, "inv4_mod_level2_inst_o3_mnet");
    inv4_1_ip_->connect(inv4_mod_level2_inst_i0_mnet_);
    inv4_2_ip_->connect(inv4_mod_level2_inst_i0_mnet_);
    inv4_3_ip_->connect(inv4_mod_level2_inst_i0_mnet_);
    inv4_4_ip_->connect(inv4_mod_level2_inst_i0_mnet_);

    inv4_1_op_->connect(inv4_mod_level2_inst_o0_mnet_);
    inv4_2_op_->connect(inv4_mod_level2_inst_o1_mnet_);
    inv4_3_op_->connect(inv4_mod_level2_inst_o2_mnet_);
    inv4_4_op_->connect(inv4_mod_level2_inst_o3_mnet_);

    inv4_mod_level2_master_i0_port_->connect(inv4_mod_level2_inst_i0_mnet_);
    inv4_mod_level2_master_o0_port_->connect(inv4_mod_level2_inst_o0_mnet_);
    inv4_mod_level2_master_o1_port_->connect(inv4_mod_level2_inst_o1_mnet_);
    inv4_mod_level2_master_o2_port_->connect(inv4_mod_level2_inst_o2_mnet_);
    inv4_mod_level2_master_o3_port_->connect(inv4_mod_level2_inst_o3_mnet_);

    // First make the flat view connectivity
    ip0_net_ = dbNet::create(block_, "ip0_flat_net", false);
    inv_op_net_ = dbNet::create(block_, "inv_op_flat_net", false);
    op0_net_ = dbNet::create(block_, "op0_flat_net", false);
    op1_net_ = dbNet::create(block_, "op1_flat_net", false);
    op2_net_ = dbNet::create(block_, "op2_flat_net", false);
    op3_net_ = dbNet::create(block_, "op3_flat_net", false);

    //
    // connections to the primary (root) ports
    // Note: a bterm without a parent is a root port.
    //
    ip0_bterm_ = dbBTerm::create(ip0_net_, "ip0");
    op0_bterm_ = dbBTerm::create(op0_net_, "op0");
    op1_bterm_ = dbBTerm::create(op1_net_, "op1");
    op2_bterm_ = dbBTerm::create(op2_net_, "op2");
    op3_bterm_ = dbBTerm::create(op3_net_, "op3");

    op0_bterm_->connect(inv4_mod_level2_inst_o0_mnet_);
    op1_bterm_->connect(inv4_mod_level2_inst_o1_mnet_);
    op2_bterm_->connect(inv4_mod_level2_inst_o2_mnet_);
    op3_bterm_->connect(inv4_mod_level2_inst_o3_mnet_);

    // flat connections:
    // inverter 1 in module inv1_1
    inv1_1_inst_ip0_->connect(ip0_net_);
    inv1_1_inst_op0_->connect(inv_op_net_);

    // now the 4 inverters in inv4_1
    inv4_1_ip_->connect(inv_op_net_);
    inv4_2_ip_->connect(inv_op_net_);
    inv4_3_ip_->connect(inv_op_net_);
    inv4_4_ip_->connect(inv_op_net_);

    // now core to external connections
    inv4_1_op_->connect(op0_net_);
    inv4_2_op_->connect(op1_net_);
    inv4_3_op_->connect(op2_net_);
    inv4_4_op_->connect(op3_net_);

    if (kDebugMsgs) {
      std::stringstream str_str;
      DbStrDebugHierarchy(block_, str_str);
      printf("The Flat design created %s\n", str_str.str().c_str());
    }

    // Now build the hierarchical "overlay"
    // What we are doing here is adding the modnets which hook up

    // wire in hierarchy for inv1

    // Contents of inv1 (modnets from ports to internals).
    inv1_mod_i0_modnet_
        = dbModNet::create(inv1_mod_master_, "inv1_mod_i0_mnet");
    inv1_mod_o0_modnet_
        = dbModNet::create(inv1_mod_master_, "inv1_mod_o0_mnet");
    // connection from port to net in module
    inv1_mod_i0_port_->connect(inv1_mod_i0_modnet_);
    // connection to inverter ip
    inv1_1_inst_ip0_->connect(inv1_mod_i0_modnet_);
    // from inverter op to port
    inv1_1_inst_op0_->connect(inv1_mod_o0_modnet_);
    inv1_mod_o0_port_->connect(inv1_mod_o0_modnet_);

    // Instantiation of inv1 connections to top level (root bterms to modnets,
    // modnets to moditerms on inv1).
    root_inv1_i0_mnet_ = dbModNet::create(root_mod_, "inv1_inst_i0_mnet");
    root_inv1_o0_mnet_ = dbModNet::create(root_mod_, "inv1_inst_o0_mnet");
    inv1_mod_inst_i0_miterm_->connect(root_inv1_i0_mnet_);
    inv1_mod_inst_o0_miterm_->connect(root_inv1_o0_mnet_);

    // top level connections for inv1.
    // root input to instance, via a modnet.
    ip0_bterm_->connect(root_inv1_i0_mnet_);
    // note the output from out inverter module is inv1_inst_o0_mnet
    // which now needs to be hooked up the inv4 hierarchy.

    // The inv4 hierarchy connections
    // inv1 -> inv4 connection
    inv4_mod_level0_inst_i0_miterm_->connect(root_inv1_o0_mnet_);

    // level 0 is top of hierarchy, in root
    // the level 0 instance -> root connections
    root_inv4_o0_mnet_ = dbModNet::create(root_mod_, "inv4_inst_o0_mnet");
    inv4_mod_level0_inst_o0_miterm_->connect(root_inv4_o0_mnet_);
    op0_bterm_->connect(root_inv4_o0_mnet_);

    root_inv4_o1_mnet_ = dbModNet::create(root_mod_, "inv4_inst_o1_mnet");
    inv4_mod_level0_inst_o1_miterm_->connect(root_inv4_o1_mnet_);
    op1_bterm_->connect(root_inv4_o1_mnet_);

    root_inv4_o2_mnet_ = dbModNet::create(root_mod_, "inv4_inst_o2_mnet");
    inv4_mod_level0_inst_o2_miterm_->connect(root_inv4_o2_mnet_);
    op2_bterm_->connect(root_inv4_o2_mnet_);

    root_inv4_o3_mnet_ = dbModNet::create(root_mod_, "inv4_inst_o3_mnet");
    inv4_mod_level0_inst_o3_miterm_->connect(root_inv4_o3_mnet_);
    op3_bterm_->connect(root_inv4_o3_mnet_);

    // level 1 is next level down
    // The level 1 instance connections within the scope of the
    // inv4_mod_level0_master
    inv4_mod_level1_inst_i0_mnet_ = dbModNet::create(
        inv4_mod_level0_master_, "inv4_mod_level1_inst_i0_mnet");

    inv4_mod_level1_inst_i0_miterm_->connect(inv4_mod_level1_inst_i0_mnet_);
    inv4_mod_level0_master_i0_port_->connect(inv4_mod_level1_inst_i0_mnet_);

    inv4_mod_level1_inst_o0_mnet_ = dbModNet::create(
        inv4_mod_level0_master_, "inv4_mod_level1_inst_o0_mnet");
    inv4_mod_level1_inst_o0_miterm_->connect(inv4_mod_level1_inst_o0_mnet_);
    inv4_mod_level0_master_o0_port_->connect(inv4_mod_level1_inst_o0_mnet_);

    inv4_mod_level1_inst_o1_mnet_ = dbModNet::create(
        inv4_mod_level0_master_, "inv4_mod_level1_inst_o1_mnet");
    inv4_mod_level1_inst_o1_miterm_->connect(inv4_mod_level1_inst_o1_mnet_);
    inv4_mod_level0_master_o1_port_->connect(inv4_mod_level1_inst_o1_mnet_);

    inv4_mod_level1_inst_o2_mnet_ = dbModNet::create(
        inv4_mod_level0_master_, "inv4_mod_level1_inst_o2_mnet");
    inv4_mod_level1_inst_o2_miterm_->connect(inv4_mod_level1_inst_o2_mnet_);
    inv4_mod_level0_master_o2_port_->connect(inv4_mod_level1_inst_o2_mnet_);

    inv4_mod_level1_inst_o3_mnet_ = dbModNet::create(
        inv4_mod_level0_master_, "inv4_mod_level1_inst_o3_mnet");
    inv4_mod_level1_inst_o3_miterm_->connect(inv4_mod_level1_inst_o3_mnet_);
    inv4_mod_level0_master_o3_port_->connect(inv4_mod_level1_inst_o3_mnet_);

    // The level 2 instance connections within the scope of the
    // inv4_mod_level1_master level 2 is the cell which contains the 4 inverters
    inv4_mod_level2_inst_i0_mnet_ = dbModNet::create(
        inv4_mod_level1_master_, "inv4_mod_level2_inst_i0_mnet");

    inv4_mod_level2_inst_i0_miterm_->connect(inv4_mod_level2_inst_i0_mnet_);
    inv4_mod_level1_master_i0_port_->connect(inv4_mod_level2_inst_i0_mnet_);

    inv4_mod_level2_inst_o0_mnet_ = dbModNet::create(
        inv4_mod_level1_master_, "inv4_mod_level2_inst_o0_mnet");

    inv4_mod_level2_inst_o0_miterm_->connect(inv4_mod_level2_inst_o0_mnet_);
    inv4_mod_level1_master_o0_port_->connect(inv4_mod_level2_inst_o0_mnet_);

    inv4_mod_level2_inst_o1_mnet_ = dbModNet::create(
        inv4_mod_level1_master_, "inv4_mod_level2_inst_o1_mnet");

    inv4_mod_level2_inst_o1_miterm_->connect(inv4_mod_level2_inst_o1_mnet_);
    inv4_mod_level1_master_o1_port_->connect(inv4_mod_level2_inst_o1_mnet_);

    inv4_mod_level2_inst_o2_mnet_ = dbModNet::create(
        inv4_mod_level1_master_, "inv4_mod_level2_inst_o2_mnet");

    inv4_mod_level2_inst_o2_miterm_->connect(inv4_mod_level2_inst_o2_mnet_);
    inv4_mod_level1_master_o2_port_->connect(inv4_mod_level2_inst_o2_mnet_);

    inv4_mod_level2_inst_o3_mnet_ = dbModNet::create(
        inv4_mod_level1_master_, "inv4_mod_level2_inst_o3_mnet");

    inv4_mod_level2_inst_o3_miterm_->connect(inv4_mod_level2_inst_o3_mnet_);
    inv4_mod_level1_master_o3_port_->connect(inv4_mod_level2_inst_o3_mnet_);

    if (kDebugMsgs) {
      std::stringstream full_design;
      DbStrDebugHierarchy(block_, full_design);
      printf("The  design created (flat and hierarchical) %s\n",
             full_design.str().c_str());
    }
  }

  sta::LibertyLibrary* library_;

  sta::dbNetwork* db_network_;

  dbBlock* block_;
  odb::dbLib* lib_;

  dbModule* root_mod_;
  dbMTerm* root_mod_i0_mterm_;
  dbMTerm* root_mod_i1_mterm_;
  dbMTerm* root_mod_i2_mterm_;
  dbMTerm* root_mod_i3_mterm_;
  dbMTerm* root_mod_o0_mterm_;

  dbBTerm* root_mod_i0_bterm_;
  dbBTerm* root_mod_i1_bterm_;
  dbBTerm* root_mod_i2_bterm_;
  dbBTerm* root_mod_i3_bterm_;
  dbBTerm* root_mod_o0_bterm_;

  dbModule* inv1_mod_master_;
  dbModInst* inv1_mod_inst_;
  dbModITerm* inv1_mod_inst_i0_miterm_;
  dbModITerm* inv1_mod_inst_o0_miterm_;
  dbModBTerm* inv1_mod_i0_port_;
  dbModBTerm* inv1_mod_o0_port_;
  dbModNet* inv1_mod_i0_modnet_;
  dbModNet* inv1_mod_o0_modnet_;

  dbModule* inv4_mod_level0_master_;
  dbModule* inv4_mod_level1_master_;
  dbModule* inv4_mod_level2_master_;

  dbModBTerm* inv4_mod_level0_master_i0_port_;
  dbModBTerm* inv4_mod_level0_master_o0_port_;
  dbModBTerm* inv4_mod_level0_master_o1_port_;
  dbModBTerm* inv4_mod_level0_master_o2_port_;
  dbModBTerm* inv4_mod_level0_master_o3_port_;

  dbModBTerm* inv4_mod_level1_master_i0_port_;
  dbModBTerm* inv4_mod_level1_master_o0_port_;
  dbModBTerm* inv4_mod_level1_master_o1_port_;
  dbModBTerm* inv4_mod_level1_master_o2_port_;
  dbModBTerm* inv4_mod_level1_master_o3_port_;

  dbModBTerm* inv4_mod_level2_master_i0_port_;
  dbModBTerm* inv4_mod_level2_master_o0_port_;
  dbModBTerm* inv4_mod_level2_master_o1_port_;
  dbModBTerm* inv4_mod_level2_master_o2_port_;
  dbModBTerm* inv4_mod_level2_master_o3_port_;

  dbModInst* inv4_mod_level0_inst_;
  dbModInst* inv4_mod_level1_inst_;
  dbModInst* inv4_mod_level2_inst_;

  dbModITerm* inv4_mod_level0_inst_i0_miterm_;
  dbModITerm* inv4_mod_level0_inst_o0_miterm_;
  dbModITerm* inv4_mod_level0_inst_o1_miterm_;
  dbModITerm* inv4_mod_level0_inst_o2_miterm_;
  dbModITerm* inv4_mod_level0_inst_o3_miterm_;

  dbModITerm* inv4_mod_level1_inst_i0_miterm_;
  dbModITerm* inv4_mod_level1_inst_o0_miterm_;
  dbModITerm* inv4_mod_level1_inst_o1_miterm_;
  dbModITerm* inv4_mod_level1_inst_o2_miterm_;
  dbModITerm* inv4_mod_level1_inst_o3_miterm_;

  dbModITerm* inv4_mod_level2_inst_i0_miterm_;
  dbModITerm* inv4_mod_level2_inst_o0_miterm_;
  dbModITerm* inv4_mod_level2_inst_o1_miterm_;
  dbModITerm* inv4_mod_level2_inst_o2_miterm_;
  dbModITerm* inv4_mod_level2_inst_o3_miterm_;

  dbInst* inv1_1_;
  dbInst* inv4_1_;
  dbInst* inv4_2_;
  dbInst* inv4_3_;
  dbInst* inv4_4_;

  dbNet* ip0_net_;
  dbNet* inv_op_net_;
  dbNet* op0_net_;
  dbNet* op1_net_;
  dbNet* op2_net_;
  dbNet* op3_net_;

  dbBTerm* ip0_bterm_;
  dbBTerm* op0_bterm_;
  dbBTerm* op1_bterm_;
  dbBTerm* op2_bterm_;
  dbBTerm* op3_bterm_;

  dbModITerm* inv1_1_ip_;
  dbModITerm* inv1_1_op_;

  dbModNet* root_inv1_i0_mnet_;
  dbModNet* root_inv1_o0_mnet_;

  dbModNet* root_inv4_o0_mnet_;
  dbModNet* root_inv4_o1_mnet_;
  dbModNet* root_inv4_o2_mnet_;
  dbModNet* root_inv4_o3_mnet_;

  // first input inv4_mod_level_i0 comes from root_inv1_o0_modnet
  dbModNet* inv4_mod_level0_inst_o0_mnet_;
  dbModNet* inv4_mod_level0_inst_o1_mnet_;
  dbModNet* inv4_mod_level0_inst_o2_mnet_;
  dbModNet* inv4_mod_level0_inst_o3_mnet_;

  dbModNet* inv4_mod_level1_inst_i0_mnet_;
  dbModNet* inv4_mod_level1_inst_o0_mnet_;
  dbModNet* inv4_mod_level1_inst_o1_mnet_;
  dbModNet* inv4_mod_level1_inst_o2_mnet_;
  dbModNet* inv4_mod_level1_inst_o3_mnet_;

  dbModNet* inv4_mod_level2_inst_i0_mnet_;
  dbModNet* inv4_mod_level2_inst_o0_mnet_;
  dbModNet* inv4_mod_level2_inst_o1_mnet_;
  dbModNet* inv4_mod_level2_inst_o2_mnet_;
  dbModNet* inv4_mod_level2_inst_o3_mnet_;

  dbITerm* inv1_1_inst_ip0_;
  dbITerm* inv1_1_inst_op0_;

  dbITerm* inv4_1_ip_;
  dbITerm* inv4_2_ip_;
  dbITerm* inv4_3_ip_;
  dbITerm* inv4_4_ip_;
  dbITerm* inv4_1_op_;
  dbITerm* inv4_2_op_;
  dbITerm* inv4_3_op_;
  dbITerm* inv4_4_op_;
};

}  // namespace

TEST_F(TestHconn, ConnectionMade)
{
  if (kDebugMsgs) {
    std::stringstream str_str_initial;
    DbStrDebugHierarchy(block_, str_str_initial);
    printf("The initial design: %s\n", str_str_initial.str().c_str());
  }

  // ECO test: get initial state before we start modifying
  // the design. Then at end we undo everything and
  // validate initial state preserved

  size_t initial_db_net_count = block_->getNets().size();
  size_t initial_mod_net_count = block_->getModNets().size();
  odb::dbDatabase::beginEco(block_);

  //
  //
  // Hierarchical connection test case:
  //----------------------------------
  //
  // add a new inverter to inv1 and connect to the fanout of the
  // existing one.
  // remove the driver of the 4th inverter in inv4_4 leaf
  // and connect to it via hierarchy
  //
  //
  // Before
  //--inv1_1 -----------inv4_1_ip0
  //        |----------inv4_2_ip0
  //        |----------inv4_3_ip0
  //        |----------inv4_4_ip0
  //
  //
  // After:
  //
  //--inv1_1-----------inv4_1_ip0
  //        |----------inv4_2_ip0
  //        |----------inv4_3_ip0
  //
  //--inv1_2---------inv4_4_ip0
  //
  //
  //
  // Objects referenced in "before"
  //
  // inv1_1 -- dbInst in inv1_1
  // inv1_1_inst_op0 -- op iterm on inv1
  // inv1_mod_master -- dbModule parent for inv1_1
  // inv4_mod_level2_master -- dbModule parent for leaf level inverters in inv4
  // inv4_4_ip0 -- ip iterm on 4th inverter
  //
  //

  //
  // first create the new inverter in inv1_mod_master
  // and get its pins ready for connection.
  // Note we are declaring these new objects outside
  // of the test struct so it is obvious what is in the test harness
  // and what is in the test
  //
  dbInst* inv1_2 = dbInst::create(block_,
                                  lib_->findMaster("INV_X1"),
                                  "inv1_mod_inst/inst2",
                                  false,
                                  inv1_mod_master_);
  dbITerm* inv1_2_inst_ip0 = inv1_2->findITerm("A");
  dbITerm* inv1_2_inst_op0 = inv1_2->findITerm("ZN");

  // Plumb in the new input of the inverter
  // This is the ip0_net, which is hooked to the top level bterm.
  // And to the top level modnet (which connects the modbterm on
  // inv1_mod_master) to the inverter. Note the dual connection:
  // one flat, one hierarchical.

  inv1_2_inst_ip0->connect(ip0_net_);             // flat world
  inv1_2_inst_ip0->connect(inv1_mod_i0_modnet_);  // hierarchical world

  // now disconnect the 4th inverter in inv4_4 (this is in level 2, the 3rd
  // level, of the hierarchy).
  // This kills both the dbNet (flat) connection
  // and the dbModNet (hierarchical) connection.

  inv4_4_ip_->disconnect();

  //
  // Make the flat connection.
  // We keep two worlds: the modnet world
  // and the dbNet world. The modnet world
  // exists at the edges eg where a module ports
  //(dbModITerms) connect to core gates (eg dbITerms).
  //
  // The flat world is always there.
  //
  //
  std::string flat_net_name = inv1_2->getName() + inv4_4_ip_->getName('/');
  std::string hier_net_name = "test_hier_" + flat_net_name;

  dbNet* flat_net = dbNet::create(block_, flat_net_name.c_str(), false);

  inv1_2_inst_op0->connect(flat_net);

  inv4_4_ip_->connect(flat_net);

  //
  // The hierarchical test: connect the output of the inverter in
  // inv1_2_inst_op0 to the input of the inverter inv4_4_ip0;
  //

  db_network_->hierarchicalConnect(
      inv1_2_inst_op0, inv4_4_ip_, hier_net_name.c_str());

  // A full flat-net path must produce local hierarchy port names.
  EXPECT_NE(inv1_mod_master_->findModBTerm("A"), nullptr);
  EXPECT_NE(inv4_mod_level2_master_->findModBTerm("A"), nullptr);

  if (kDebugMsgs) {
    std::stringstream str_str_final;
    DbStrDebugHierarchy(block_, str_str_final);
    printf("The final design: %s\n", str_str_final.str().c_str());
  }

  // Example of how to turn on the call backs for all the bterms/iterms
  // used by the sta
  dbSet<dbModNet> mod_nets = block_->getModNets();
  for (auto mnet : mod_nets) {
    sta::NetSet visited_nets;
    // given one mod net go get all its low level objects to
    // issue call back on
    sta::Net* cur_net = db_network_->dbToSta(mnet);
    sta::NetConnectedPinIterator* npi
        = db_network_->connectedPinIterator(cur_net);
    while (npi->hasNext()) {
      const sta::Pin* cur_pin = npi->next();
      odb::dbModITerm* moditerm;
      odb::dbITerm* iterm;
      odb::dbBTerm* bterm;
      db_network_->staToDb(cur_pin, iterm, bterm, moditerm);
      if (iterm) {
        db_network_->connectPinAfter(const_cast<sta::Pin*>(cur_pin));
        sta_->connectPinAfter(const_cast<sta::Pin*>(cur_pin));
      }
      if (bterm) {
        db_network_->connectPinAfter(const_cast<sta::Pin*>(cur_pin));
        sta_->connectPinAfter(const_cast<sta::Pin*>(cur_pin));
      }
      if (moditerm) {
        ;
      }
    }
  }

  // Get the final design state statistics

  size_t final_db_net_count = block_->getNets().size();
  size_t final_mod_net_count = block_->getModNets().size();

  EXPECT_EQ(initial_db_net_count, 6);
  EXPECT_EQ(initial_mod_net_count, 23);
  EXPECT_EQ(final_mod_net_count, 28);
  EXPECT_EQ(final_db_net_count, 7);

  //
  // Journalling test.
  // Undo everything and check initial state preserved
  //
  odb::dbDatabase::undoEco(block_);

  size_t restored_db_net_count = block_->getNets().size();
  size_t restored_mod_net_count = block_->getModNets().size();

  EXPECT_EQ(restored_mod_net_count, initial_mod_net_count);
  EXPECT_EQ(restored_db_net_count, initial_db_net_count);

  // Test deletion of a dbModInst
  size_t num_mod_insts_before_delete = block_->getModInsts().size();
  size_t num_mod_iterms_before_delete = block_->getModITerms().size();
  dbModInst::destroy(inv1_mod_inst_);
  size_t num_mod_insts_after_delete = block_->getModInsts().size();
  size_t num_mod_iterms_after_delete = block_->getModITerms().size();

  // Test deletion of a dbModule
  size_t num_mods_before_delete = block_->getModules().size();
  size_t num_mod_bterms_before_delete = block_->getModBTerms().size();
  dbModule::destroy(inv1_mod_master_);
  size_t num_mods_after_delete = block_->getModules().size();
  size_t num_mod_bterms_after_delete = block_->getModBTerms().size();

  // we have killed one module instance
  EXPECT_EQ((num_mods_before_delete - num_mods_after_delete), 1);
  // we have killed one module
  EXPECT_EQ((num_mod_insts_before_delete - num_mod_insts_after_delete), 1);
  // we are deleting an inverter, so expect to delete 2 ports
  EXPECT_EQ((num_mod_bterms_before_delete - num_mod_bterms_after_delete), 2);
  // and the number of moditerms reduced should be the same (2)
  EXPECT_EQ((num_mod_iterms_before_delete - num_mod_iterms_after_delete),
            (num_mod_bterms_before_delete - num_mod_bterms_after_delete));
}

TEST_F(TestHconn, BracketedConnectionName)
{
  dbInst* source_inst = dbInst::create(block_,
                                       lib_->findMaster("INV_X1"),
                                       "inv1_mod_inst/bracket_source",
                                       false,
                                       inv1_mod_master_);
  dbITerm* source_pin = source_inst->findITerm("ZN");
  ASSERT_NE(source_pin, nullptr);
  source_inst->findITerm("A")->connect(ip0_net_);
  source_inst->findITerm("A")->connect(inv1_mod_i0_modnet_);
  inv4_4_ip_->disconnect();

  dbNet* flat_net = dbNet::create(block_, "path\\/data\\[5\\]", false);
  ASSERT_NE(flat_net, nullptr);
  source_pin->connect(flat_net);
  inv4_4_ip_->connect(flat_net);

  db_network_->hierarchicalConnect(
      source_pin, inv4_4_ip_, "path\\/data\\[5\\]");

  // A port may not have brackets in its name: it would read as one bit
  // of a bus.
  EXPECT_EQ(inv1_mod_master_->findModBTerm("path\\/data\\[5\\]"), nullptr);
  EXPECT_NE(inv1_mod_master_->findModBTerm("path\\/data_5_"), nullptr);
  EXPECT_EQ(inv4_mod_level2_master_->findModBTerm("path\\/data\\[5\\]"),
            nullptr);
  EXPECT_NE(inv4_mod_level2_master_->findModBTerm("path\\/data_5_"), nullptr);
}

TEST_F(TestHconn, SameModuleLoadsJoinSourceModNet)
{
  // The source and two of its loads are in the top module, the third
  // load in a submodule. The submodule load gives the source a
  // hierarchical net; the top-module loads, connected before and after
  // it, must be on that net too, or the hierarchical view leaves them
  // undriven.
  dbMaster* inv = lib_->findMaster("INV_X1");
  dbInst* source = dbInst::create(block_, inv, "same_mod_source");
  dbInst* before = dbInst::create(block_, inv, "same_mod_before");
  dbInst* below = dbInst::create(
      block_, inv, "inv1_mod_inst/same_mod_below", false, inv1_mod_master_);
  dbInst* after = dbInst::create(block_, inv, "same_mod_after");
  dbITerm* source_pin = source->findITerm("ZN");
  dbITerm* before_pin = before->findITerm("A");
  dbITerm* below_pin = below->findITerm("A");
  dbITerm* after_pin = after->findITerm("A");

  db_network_->hierarchicalConnect(source_pin, before_pin, "same_mod_net");
  db_network_->hierarchicalConnect(source_pin, below_pin, "same_mod_net");
  db_network_->hierarchicalConnect(source_pin, after_pin, "same_mod_net");

  dbModNet* source_mod_net = source_pin->getModNet();
  ASSERT_NE(source_mod_net, nullptr);
  EXPECT_EQ(source_mod_net->getParent(), root_mod_);
  EXPECT_EQ(before_pin->getModNet(), source_mod_net);
  EXPECT_EQ(after_pin->getModNet(), source_mod_net);
  ASSERT_NE(below_pin->getModNet(), nullptr);
  EXPECT_EQ(below_pin->getModNet()->getParent(), inv1_mod_master_);
  for (dbITerm* pin : {before_pin, below_pin, after_pin}) {
    EXPECT_EQ(pin->getNet(), source_pin->getNet());
  }
}

TEST_F(TestHconn, LoadInSecondModuleKeepsFirstLoadDriven)
{
  // The source is inside one module and its two loads are inside two
  // others. The second connection has to go up the path that the first
  // one made from the source. A new path would take the source off the
  // hierarchical net that leads to the first load, which would then have
  // no driver in the hierarchical view.
  dbMaster* inv = lib_->findMaster("INV_X1");
  dbInst* source = dbInst::create(
      block_, inv, "inv1_mod_inst/two_mod_source", false, inv1_mod_master_);
  dbInst* first = dbInst::create(block_,
                                 inv,
                                 "inv4_mod_level0_inst/two_mod_first",
                                 false,
                                 inv4_mod_level0_master_);
  dbInst* second = dbInst::create(
      block_,
      inv,
      "inv4_mod_level0_inst/inv4_mod_level1_inst/two_mod_second",
      false,
      inv4_mod_level1_master_);
  dbITerm* source_pin = source->findITerm("ZN");
  dbITerm* first_pin = first->findITerm("A");
  dbITerm* second_pin = second->findITerm("A");

  db_network_->hierarchicalConnect(source_pin, first_pin, "two_mod_net");
  db_network_->hierarchicalConnect(source_pin, second_pin, "two_mod_net");

  dbNet* flat_net = source_pin->getNet();
  ASSERT_NE(flat_net, nullptr);
  EXPECT_EQ(first_pin->getNet(), flat_net);
  EXPECT_EQ(second_pin->getNet(), flat_net);

  // The paths of the three pins meet in the top module, on one net.
  odb::PtrSet<dbModNet> mod_nets;
  flat_net->findRelatedModNets(mod_nets);
  int top_mod_net_count = 0;
  for (dbModNet* mod_net : mod_nets) {
    if (mod_net->getParent() == root_mod_) {
      top_mod_net_count++;
    }
  }
  EXPECT_EQ(top_mod_net_count, 1);

  // The check of the flat net against its hierarchical nets is clean.
  const int warning_count = getLogger()->getWarningCount();
  flat_net->checkSanityModNetConsistency();
  EXPECT_EQ(getLogger()->getWarningCount(), warning_count);
}

TEST_F(TestHconn, LoadInSiblingModuleSharesThePortAbove)
{
  // The source is in one module. Its two loads are in two modules that are
  // both inside a third. The second connection has to join the net where it
  // already enters that third module. A path of its own from the load to the
  // top would give the third module a second port for the same net.
  dbMaster* inv = lib_->findMaster("INV_X1");
  dbModule* sibling_master = dbModule::create(block_, "sibling_master");
  dbModInst::create(inv4_mod_level0_master_, sibling_master, "sibling_inst");
  dbInst* source = dbInst::create(
      block_, inv, "inv1_mod_inst/share_source", false, inv1_mod_master_);
  dbInst* first
      = dbInst::create(block_,
                       inv,
                       "inv4_mod_level0_inst/inv4_mod_level1_inst/share_first",
                       false,
                       inv4_mod_level1_master_);
  dbInst* second
      = dbInst::create(block_,
                       inv,
                       "inv4_mod_level0_inst/sibling_inst/share_second",
                       false,
                       sibling_master);
  dbITerm* source_pin = source->findITerm("ZN");
  dbITerm* first_pin = first->findITerm("A");
  dbITerm* second_pin = second->findITerm("A");

  const int ports_before = inv4_mod_level0_master_->getModBTerms().size();
  db_network_->hierarchicalConnect(source_pin, first_pin, "share_net");
  const int ports_after_first = inv4_mod_level0_master_->getModBTerms().size();
  db_network_->hierarchicalConnect(source_pin, second_pin, "share_net");
  const int ports_after_second = inv4_mod_level0_master_->getModBTerms().size();

  // The first load adds one port to the module above it, and the second
  // load adds none.
  EXPECT_EQ(ports_after_first, ports_before + 1);
  EXPECT_EQ(ports_after_second, ports_after_first);

  dbNet* flat_net = source_pin->getNet();
  ASSERT_NE(flat_net, nullptr);
  EXPECT_EQ(first_pin->getNet(), flat_net);
  EXPECT_EQ(second_pin->getNet(), flat_net);

  // Both loads are on a hierarchical net, and the nets are connected.
  EXPECT_NE(first_pin->getModNet(), nullptr);
  EXPECT_NE(second_pin->getModNet(), nullptr);
  const int warning_count = getLogger()->getWarningCount();
  flat_net->checkSanityModNetConsistency();
  EXPECT_EQ(getLogger()->getWarningCount(), warning_count);
}

TEST_F(TestHconn, OdbConnectSharesThePortsOfTheNet)
{
  // dbNet::hierarchicalConnect with a driver in one module and three loads:
  // two in one module and one in a sibling of the module above them.  A
  // module gets one port for the net, named after the connection.
  dbMaster* inv = lib_->findMaster("INV_X1");
  dbModule* sibling_master = dbModule::create(block_, "odb_sibling_master");
  dbModInst::create(
      inv4_mod_level0_master_, sibling_master, "odb_sibling_inst");
  dbInst* source = dbInst::create(
      block_, inv, "inv1_mod_inst/odb_source", false, inv1_mod_master_);
  dbInst* first
      = dbInst::create(block_,
                       inv,
                       "inv4_mod_level0_inst/inv4_mod_level1_inst/odb_first",
                       false,
                       inv4_mod_level1_master_);
  dbInst* second
      = dbInst::create(block_,
                       inv,
                       "inv4_mod_level0_inst/inv4_mod_level1_inst/odb_second",
                       false,
                       inv4_mod_level1_master_);
  dbInst* third
      = dbInst::create(block_,
                       inv,
                       "inv4_mod_level0_inst/odb_sibling_inst/odb_third",
                       false,
                       sibling_master);
  dbITerm* source_pin = source->findITerm("ZN");
  dbNet* flat_net = dbNet::create(block_, "inv1_mod_inst/odb_share_net");
  source_pin->connect(flat_net);

  auto ports = [&] {
    return std::array<int, 3>{
        static_cast<int>(inv4_mod_level0_master_->getModBTerms().size()),
        static_cast<int>(inv4_mod_level1_master_->getModBTerms().size()),
        static_cast<int>(sibling_master->getModBTerms().size()),
    };
  };
  auto connect = [&](dbInst* load) {
    dbITerm* load_pin = load->findITerm("A");
    load_pin->connect(flat_net);
    flat_net->hierarchicalConnect(source_pin, load_pin, "odb_share_net");
    return ports();
  };

  const std::array<int, 3> before = ports();
  const std::array<int, 3> after_first = connect(first);
  const std::array<int, 3> after_second = connect(second);
  const std::array<int, 3> after_third = connect(third);

  // The first load adds a port to its module and to the module above it.
  EXPECT_EQ(after_first[0], before[0] + 1);
  EXPECT_EQ(after_first[1], before[1] + 1);
  EXPECT_EQ(after_first[2], before[2]);
  // The second load is in the module of the first and adds no port.
  EXPECT_EQ(after_second, after_first);
  // The third load adds a port to its module only.
  EXPECT_EQ(after_third[0], after_second[0]);
  EXPECT_EQ(after_third[1], after_second[1]);
  EXPECT_EQ(after_third[2], after_second[2] + 1);

  // The ports are named after the connection.
  EXPECT_NE(inv4_mod_level0_master_->findModBTerm("odb_share_net"), nullptr);
  EXPECT_NE(inv4_mod_level1_master_->findModBTerm("odb_share_net"), nullptr);
  EXPECT_NE(sibling_master->findModBTerm("odb_share_net"), nullptr);

  // The loads are on the flat net and on a hierarchical net, and the two
  // views agree.
  for (dbInst* load : {first, second, third}) {
    EXPECT_EQ(load->findITerm("A")->getNet(), flat_net);
    EXPECT_NE(load->findITerm("A")->getModNet(), nullptr);
  }
  const int warning_count = getLogger()->getWarningCount();
  flat_net->checkSanityModNetConsistency();
  EXPECT_EQ(getLogger()->getWarningCount(), warning_count);
}

TEST_F(TestHconn, OdbConnectJoinsOnlyTheNetOfTheDriver)
{
  // The net already enters the module of the load for an earlier driver, and
  // the new driver is on the flat net only.  The load must not join the
  // hierarchical net left in its module and leave the driver off it: the
  // driver gets a hierarchical net, and that net reaches the load.
  dbMaster* inv = lib_->findMaster("INV_X1");
  dbInst* old_source = dbInst::create(block_, inv, "odb_old_source");
  dbInst* new_source = dbInst::create(block_, inv, "odb_new_source");
  dbInst* first = dbInst::create(block_,
                                 inv,
                                 "inv4_mod_level0_inst/odb_join_first",
                                 false,
                                 inv4_mod_level0_master_);
  dbInst* second = dbInst::create(block_,
                                  inv,
                                  "inv4_mod_level0_inst/odb_join_second",
                                  false,
                                  inv4_mod_level0_master_);
  dbITerm* old_pin = old_source->findITerm("ZN");
  dbITerm* new_pin = new_source->findITerm("ZN");
  dbITerm* first_pin = first->findITerm("A");
  dbITerm* second_pin = second->findITerm("A");

  dbNet* flat_net = dbNet::create(block_, "odb_join_net");
  old_pin->connect(flat_net);
  first_pin->connect(flat_net);
  flat_net->hierarchicalConnect(old_pin, first_pin, "odb_join_net");
  ASSERT_NE(first_pin->getModNet(), nullptr);

  old_pin->disconnect();
  new_pin->connect(flat_net);
  second_pin->connect(flat_net);
  flat_net->hierarchicalConnect(new_pin, second_pin, "odb_join_net");

  dbModNet* driver_mod_net = new_pin->getModNet();
  dbModNet* load_mod_net = second_pin->getModNet();
  ASSERT_NE(driver_mod_net, nullptr);
  ASSERT_NE(load_mod_net, nullptr);
  bool driver_reaches_load = false;
  for (dbModBTerm* port : load_mod_net->getModBTerms()) {
    dbModITerm* pin = port->getParentModITerm();
    if (pin != nullptr && pin->getModNet() == driver_mod_net) {
      driver_reaches_load = true;
    }
  }
  EXPECT_TRUE(driver_reaches_load);
}

TEST_F(TestHconn, OdbConnectWithoutHierarchyIsFlat)
{
  // In a design without hierarchy dbNet::hierarchicalConnect makes the flat
  // connection and no hierarchical net.
  db_->setHierarchy(false);
  dbMaster* inv = lib_->findMaster("INV_X1");
  dbInst* source = dbInst::create(block_, inv, "flat_source");
  dbInst* load = dbInst::create(block_, inv, "flat_load");
  dbITerm* source_pin = source->findITerm("ZN");
  dbITerm* load_pin = load->findITerm("A");
  dbNet* flat_net = dbNet::create(block_, "flat_share_net");
  source_pin->connect(flat_net);

  const int mod_nets_before = block_->getTopModule()->getModNets().size();
  flat_net->hierarchicalConnect(source_pin, load_pin, "flat_share_net");
  db_->setHierarchy(true);

  EXPECT_EQ(load_pin->getNet(), flat_net);
  EXPECT_EQ(source_pin->getModNet(), nullptr);
  EXPECT_EQ(load_pin->getModNet(), nullptr);
  EXPECT_EQ(block_->getTopModule()->getModNets().size(), mod_nets_before);
}

TEST_F(TestHconn, OdbConnectInOneModuleJoinsTheHierNet)
{
  // A driver and a load in one module.  The net of the driver has its
  // hierarchical net in that module, and the load joins both.
  dbMaster* inv = lib_->findMaster("INV_X1");
  dbInst* source = dbInst::create(
      block_, inv, "inv1_mod_inst/local_source", false, inv1_mod_master_);
  dbInst* load = dbInst::create(
      block_, inv, "inv1_mod_inst/local_load", false, inv1_mod_master_);
  dbITerm* source_pin = source->findITerm("ZN");
  dbITerm* load_pin = load->findITerm("A");
  dbNet* flat_net = dbNet::create(block_, "inv1_mod_inst/local_net");
  dbModNet* hier_net = dbModNet::create(inv1_mod_master_, flat_net);
  source_pin->connect(flat_net);
  ASSERT_EQ(source_pin->getModNet(), hier_net);

  const int mod_nets_before = inv1_mod_master_->getModNets().size();
  flat_net->hierarchicalConnect(source_pin, load_pin, "local_net");

  EXPECT_EQ(load_pin->getNet(), flat_net);
  EXPECT_EQ(source_pin->getModNet(), hier_net);
  EXPECT_EQ(load_pin->getModNet(), hier_net);
  EXPECT_EQ(inv1_mod_master_->getModNets().size(), mod_nets_before);
  const int warning_count = getLogger()->getWarningCount();
  flat_net->checkSanityModNetConsistency();
  EXPECT_EQ(getLogger()->getWarningCount(), warning_count);
}

TEST_F(TestHconn, OdbConnectInOneModuleMakesTheHierNetOfAFlatOnlyNet)
{
  // A driver and a load in one module.  The net of the driver has no
  // hierarchical net.  It gets one in that module, and every pin that the
  // net has there joins it.
  dbMaster* inv = lib_->findMaster("INV_X1");
  dbInst* source = dbInst::create(
      block_, inv, "inv1_mod_inst/local_source", false, inv1_mod_master_);
  dbInst* load = dbInst::create(
      block_, inv, "inv1_mod_inst/local_load", false, inv1_mod_master_);
  dbInst* other = dbInst::create(
      block_, inv, "inv1_mod_inst/other_load", false, inv1_mod_master_);
  dbITerm* source_pin = source->findITerm("ZN");
  dbITerm* load_pin = load->findITerm("A");
  dbITerm* other_pin = other->findITerm("A");
  dbNet* flat_net = dbNet::create(block_, "inv1_mod_inst/local_net");
  source_pin->connect(flat_net);
  other_pin->connect(flat_net);
  ASSERT_EQ(source_pin->getModNet(), nullptr);

  const int mod_nets_before = inv1_mod_master_->getModNets().size();
  flat_net->hierarchicalConnect(source_pin, load_pin, "local_net");

  EXPECT_EQ(load_pin->getNet(), flat_net);
  dbModNet* hier_net = source_pin->getModNet();
  ASSERT_NE(hier_net, nullptr);
  EXPECT_EQ(hier_net->getParent(), inv1_mod_master_);
  EXPECT_STREQ(hier_net->getConstName(), "local_net");
  EXPECT_EQ(hier_net->findRelatedNet(), flat_net);
  EXPECT_EQ(load_pin->getModNet(), hier_net);
  EXPECT_EQ(other_pin->getModNet(), hier_net);
  EXPECT_EQ(inv1_mod_master_->getModNets().size(), mod_nets_before + 1);
  const int warning_count = getLogger()->getWarningCount();
  flat_net->checkSanityModNetConsistency();
  EXPECT_EQ(getLogger()->getWarningCount(), warning_count);
}

TEST_F(TestHconn, OdbConnectInOneModuleNamesTheFlatNetAfterItsNewHierNet)
{
  // The net of the driver has no hierarchical net, and a name that is not
  // the hierarchical name of a net of the module.  The flat net takes the
  // name of the hierarchical net that it gets.
  dbMaster* inv = lib_->findMaster("INV_X1");
  dbInst* source = dbInst::create(
      block_, inv, "inv1_mod_inst/pin_source", false, inv1_mod_master_);
  dbInst* load = dbInst::create(
      block_, inv, "inv1_mod_inst/pin_load", false, inv1_mod_master_);
  dbITerm* source_pin = source->findITerm("ZN");
  dbITerm* load_pin = load->findITerm("A");
  dbNet* flat_net = dbNet::create(block_, "inv1_mod_inst/pin_source/ZN");
  source_pin->connect(flat_net);
  load_pin->connect(flat_net);
  ASSERT_EQ(source_pin->getModNet(), nullptr);

  flat_net->hierarchicalConnect(source_pin, load_pin, flat_net->getConstName());

  dbModNet* hier_net = source_pin->getModNet();
  ASSERT_NE(hier_net, nullptr);
  EXPECT_EQ(load_pin->getModNet(), hier_net);
  EXPECT_EQ(flat_net->getName(), hier_net->getHierarchicalName());
  EXPECT_FALSE(flat_net->hasNameCollision());
  const int warning_count = getLogger()->getWarningCount();
  flat_net->checkSanityModNetConsistency();
  EXPECT_EQ(getLogger()->getWarningCount(), warning_count);
}

TEST_F(TestHconn, OdbConnectOfALoadAlreadyOnTheHierNetChangesNothing)
{
  // The flat connect of a second load in a module that the net has entered
  // puts the load on the hierarchical net there.  The hierarchical connect
  // that follows finds the connection made.
  dbMaster* inv = lib_->findMaster("INV_X1");
  dbInst* source = dbInst::create(
      block_, inv, "inv1_mod_inst/made_source", false, inv1_mod_master_);
  dbInst* first = dbInst::create(block_,
                                 inv,
                                 "inv4_mod_level0_inst/made_first",
                                 false,
                                 inv4_mod_level0_master_);
  dbInst* second = dbInst::create(block_,
                                  inv,
                                  "inv4_mod_level0_inst/made_second",
                                  false,
                                  inv4_mod_level0_master_);
  dbITerm* source_pin = source->findITerm("ZN");
  dbITerm* first_pin = first->findITerm("A");
  dbITerm* second_pin = second->findITerm("A");
  db_network_->hierarchicalConnect(source_pin, first_pin, "made_net");
  dbNet* flat_net = source_pin->getNet();
  ASSERT_NE(flat_net, nullptr);
  dbModNet* hier_net = first_pin->getModNet();
  ASSERT_NE(hier_net, nullptr);

  second_pin->connect(flat_net);
  ASSERT_EQ(second_pin->getModNet(), hier_net);
  const int ports_before = inv4_mod_level0_master_->getModBTerms().size();
  const int mod_nets_before = block_->getModNets().size();
  flat_net->hierarchicalConnect(source_pin, second_pin, "made_net");

  EXPECT_EQ(second_pin->getNet(), flat_net);
  EXPECT_EQ(second_pin->getModNet(), hier_net);
  EXPECT_EQ(inv4_mod_level0_master_->getModBTerms().size(), ports_before);
  EXPECT_EQ(block_->getModNets().size(), mod_nets_before);
  const int warning_count = getLogger()->getWarningCount();
  flat_net->checkSanityModNetConsistency();
  EXPECT_EQ(getLogger()->getWarningCount(), warning_count);
}

TEST_F(TestHconn, OdbConnectPortToTopPinMakesTheHierNetOfAFlatOnlyNet)
{
  // A new design port drives a pin in the top module.  The net of the port
  // has no hierarchical net, and gets one in the top module.
  dbMaster* inv = lib_->findMaster("INV_X1");
  dbInst* load = dbInst::create(block_, inv, "top_load");
  dbITerm* load_pin = load->findITerm("A");
  dbNet* flat_net = dbNet::create(block_, "new_port");
  dbBTerm* port = dbBTerm::create(flat_net, "new_port");
  port->setIoType(dbIoType::INPUT);
  ASSERT_EQ(port->getModNet(), nullptr);
  load_pin->connect(flat_net);
  ASSERT_EQ(load_pin->getModNet(), nullptr);

  flat_net->hierarchicalConnect(port, load_pin, "new_port");

  dbModNet* hier_net = port->getModNet();
  ASSERT_NE(hier_net, nullptr);
  EXPECT_EQ(hier_net->getParent(), block_->getTopModule());
  EXPECT_STREQ(hier_net->getConstName(), "new_port");
  EXPECT_EQ(load_pin->getModNet(), hier_net);
  EXPECT_EQ(load_pin->getNet(), flat_net);
  const int warning_count = getLogger()->getWarningCount();
  flat_net->checkSanityModNetConsistency();
  EXPECT_EQ(getLogger()->getWarningCount(), warning_count);
}

TEST_F(TestHconn, LoadOnAnotherNetLeavesItsHierNetSameModule)
{
  // The load is on another net, with a hierarchical net, when it is
  // connected to a source in its own module.  The load has to leave that
  // hierarchical net.  If it stays, the source is joined to the pins of the
  // other net in the hierarchical view.
  dbMaster* inv = lib_->findMaster("INV_X1");
  dbInst* source = dbInst::create(
      block_,
      inv,
      "inv4_mod_level0_inst/inv4_mod_level1_inst/inv4_mod_level2_inst/"
      "moved_source",
      false,
      inv4_mod_level2_master_);
  dbITerm* source_pin = source->findITerm("ZN");
  dbITerm* load_pin = inv4_1_ip_;
  dbITerm* other_pin = inv4_2_ip_;
  dbNet* old_flat_net = load_pin->getNet();
  dbModNet* old_mod_net = load_pin->getModNet();
  ASSERT_NE(old_flat_net, nullptr);
  ASSERT_NE(old_mod_net, nullptr);
  ASSERT_EQ(other_pin->getModNet(), old_mod_net);

  db_network_->hierarchicalConnect(source_pin, load_pin, "moved_net");

  dbNet* flat_net = source_pin->getNet();
  ASSERT_NE(flat_net, nullptr);
  EXPECT_NE(flat_net, old_flat_net);
  EXPECT_EQ(load_pin->getNet(), flat_net);
  EXPECT_NE(load_pin->getModNet(), old_mod_net);
  EXPECT_NE(source_pin->getModNet(), old_mod_net);

  // The other pin stays where it was.
  EXPECT_EQ(other_pin->getNet(), old_flat_net);
  EXPECT_EQ(other_pin->getModNet(), old_mod_net);
  EXPECT_TRUE(db_network_->isConnected(db_network_->dbToSta(source_pin),
                                       db_network_->dbToSta(load_pin)));
  EXPECT_FALSE(db_network_->isConnected(db_network_->dbToSta(source_pin),
                                        db_network_->dbToSta(other_pin)));

  const int warning_count = getLogger()->getWarningCount();
  flat_net->checkSanityModNetConsistency();
  old_flat_net->checkSanityModNetConsistency();
  EXPECT_EQ(getLogger()->getWarningCount(), warning_count);
}

TEST_F(TestHconn, LoadOnAnotherNetLeavesItsHierNetSourceHasHierNet)
{
  // As above, and the source already has a hierarchical net, from a load in
  // another module.  The two hierarchical nets must stay apart.
  dbMaster* inv = lib_->findMaster("INV_X1");
  dbInst* source = dbInst::create(
      block_,
      inv,
      "inv4_mod_level0_inst/inv4_mod_level1_inst/inv4_mod_level2_inst/"
      "merge_source",
      false,
      inv4_mod_level2_master_);
  dbInst* first
      = dbInst::create(block_,
                       inv,
                       "inv4_mod_level0_inst/inv4_mod_level1_inst/merge_first",
                       false,
                       inv4_mod_level1_master_);
  dbITerm* source_pin = source->findITerm("ZN");
  dbITerm* first_pin = first->findITerm("A");
  dbITerm* load_pin = inv4_1_ip_;
  dbITerm* other_pin = inv4_2_ip_;
  dbNet* old_flat_net = load_pin->getNet();
  dbModNet* old_mod_net = load_pin->getModNet();
  ASSERT_NE(old_mod_net, nullptr);

  db_network_->hierarchicalConnect(source_pin, first_pin, "merge_net");
  dbModNet* source_mod_net = source_pin->getModNet();
  ASSERT_NE(source_mod_net, nullptr);
  ASSERT_NE(source_mod_net, old_mod_net);

  db_network_->hierarchicalConnect(source_pin, load_pin, "merge_net");

  dbNet* flat_net = source_pin->getNet();
  ASSERT_NE(flat_net, nullptr);
  EXPECT_EQ(source_pin->getModNet(), source_mod_net);
  EXPECT_EQ(load_pin->getNet(), flat_net);
  EXPECT_EQ(load_pin->getModNet(), source_mod_net);

  // The other pin stays where it was, on a net that still exists.
  EXPECT_EQ(other_pin->getNet(), old_flat_net);
  EXPECT_EQ(other_pin->getModNet(), old_mod_net);
  EXPECT_FALSE(db_network_->isConnected(db_network_->dbToSta(source_pin),
                                        db_network_->dbToSta(other_pin)));

  const int warning_count = getLogger()->getWarningCount();
  flat_net->checkSanityModNetConsistency();
  old_flat_net->checkSanityModNetConsistency();
  EXPECT_EQ(getLogger()->getWarningCount(), warning_count);
}

TEST_F(TestHconn, LoadOnAnotherNetLeavesItsHierNetOtherModule)
{
  // The load is on another net, with a hierarchical net, and the source is
  // in a module above it.  The load gets a path of its own up to the source.
  // The path of the net it was on, through the ports above the load, stays
  // with the pins that are still on that net.
  dbMaster* inv = lib_->findMaster("INV_X1");
  dbInst* source = dbInst::create(block_, inv, "top_moved_source");
  dbITerm* source_pin = source->findITerm("ZN");
  dbITerm* load_pin = inv4_1_ip_;
  dbITerm* other_pin = inv4_2_ip_;
  dbNet* old_flat_net = load_pin->getNet();
  dbModNet* old_mod_net = load_pin->getModNet();
  ASSERT_NE(old_flat_net, nullptr);
  ASSERT_NE(old_mod_net, nullptr);
  dbModNet* old_top_mod_net = inv4_mod_level0_inst_i0_miterm_->getModNet();
  ASSERT_NE(old_top_mod_net, nullptr);

  db_network_->hierarchicalConnect(source_pin, load_pin, "top_moved_net");

  dbNet* flat_net = source_pin->getNet();
  ASSERT_NE(flat_net, nullptr);
  EXPECT_NE(flat_net, old_flat_net);
  EXPECT_EQ(load_pin->getNet(), flat_net);
  ASSERT_NE(load_pin->getModNet(), nullptr);
  EXPECT_NE(load_pin->getModNet(), old_mod_net);
  ASSERT_NE(source_pin->getModNet(), nullptr);
  EXPECT_NE(source_pin->getModNet(), old_top_mod_net);

  // The other pin and the old path stay where they were.
  EXPECT_EQ(other_pin->getNet(), old_flat_net);
  EXPECT_EQ(other_pin->getModNet(), old_mod_net);
  EXPECT_EQ(inv4_mod_level0_inst_i0_miterm_->getModNet(), old_top_mod_net);
  EXPECT_TRUE(db_network_->isConnected(db_network_->dbToSta(source_pin),
                                       db_network_->dbToSta(load_pin)));
  EXPECT_FALSE(db_network_->isConnected(db_network_->dbToSta(source_pin),
                                        db_network_->dbToSta(other_pin)));

  const int warning_count = getLogger()->getWarningCount();
  flat_net->checkSanityModNetConsistency();
  old_flat_net->checkSanityModNetConsistency();
  EXPECT_EQ(getLogger()->getWarningCount(), warning_count);
}

TEST_F(TestHconn, OdbConnectToModulePinMovesTheLoadsBelowIt)
{
  // The load is a pin of a module instance in the module of the driver.
  // The four inverters three levels below the pin move to the flat net of
  // the driver, and the pin moves to a hierarchical net of the driver.
  dbInst* source = dbInst::create(block_, lib_->findMaster("INV_X1"), "src");
  dbITerm* source_pin = source->findITerm("ZN");
  dbNet* flat_net = dbNet::create(block_, "modpin_net");
  source_pin->connect(flat_net);
  dbModITerm* load_pin = inv4_mod_level0_inst_i0_miterm_;
  dbModNet* old_mod_net = load_pin->getModNet();
  dbNet* old_flat_net = inv4_1_ip_->getNet();
  ASSERT_NE(old_mod_net, nullptr);
  ASSERT_NE(old_flat_net, nullptr);

  flat_net->hierarchicalConnect(source_pin, load_pin, "modpin_net");

  for (dbITerm* leaf : {inv4_1_ip_, inv4_2_ip_, inv4_3_ip_, inv4_4_ip_}) {
    EXPECT_EQ(leaf->getNet(), flat_net);
    EXPECT_NE(leaf->getModNet(), nullptr);
  }
  ASSERT_NE(source_pin->getModNet(), nullptr);
  EXPECT_EQ(load_pin->getModNet(), source_pin->getModNet());
  EXPECT_NE(load_pin->getModNet(), old_mod_net);
  EXPECT_EQ(source_pin->getModNet()->getParent(), root_mod_);
  // The earlier driver keeps its nets.
  EXPECT_EQ(inv1_1_inst_op0_->getNet(), old_flat_net);
  const int warning_count = getLogger()->getWarningCount();
  flat_net->checkSanityModNetConsistency();
  old_flat_net->checkSanityModNetConsistency();
  EXPECT_EQ(getLogger()->getWarningCount(), warning_count);
}

TEST_F(TestHconn, OdbConnectToModulePinFromAnotherModule)
{
  // The driver is inside a module instance, the load is a pin of another
  // module instance at the top.  The module of the driver gets an output
  // port, and the two module pins share a hierarchical net at the top.
  dbInst* source = dbInst::create(block_,
                                  lib_->findMaster("INV_X1"),
                                  "inv1_mod_inst/modpin_source",
                                  false,
                                  inv1_mod_master_);
  dbITerm* source_pin = source->findITerm("ZN");
  dbNet* flat_net = dbNet::create(block_, "inv1_mod_inst/modpin_net");
  source_pin->connect(flat_net);
  dbModITerm* load_pin = inv4_mod_level0_inst_i0_miterm_;
  const int ports_before = inv1_mod_master_->getModBTerms().size();

  flat_net->hierarchicalConnect(source_pin, load_pin, "modpin_net");

  for (dbITerm* leaf : {inv4_1_ip_, inv4_2_ip_, inv4_3_ip_, inv4_4_ip_}) {
    EXPECT_EQ(leaf->getNet(), flat_net);
  }
  EXPECT_EQ(inv1_mod_master_->getModBTerms().size(), ports_before + 1);
  dbModNet* top_mod_net = load_pin->getModNet();
  ASSERT_NE(top_mod_net, nullptr);
  EXPECT_EQ(top_mod_net->getParent(), root_mod_);
  dbModNet* source_mod_net = source_pin->getModNet();
  ASSERT_NE(source_mod_net, nullptr);
  bool reaches_top = false;
  for (dbModBTerm* port : source_mod_net->getModBTerms()) {
    dbModITerm* pin = port->getParentModITerm();
    reaches_top |= pin != nullptr && pin->getModNet() == top_mod_net;
  }
  EXPECT_TRUE(reaches_top);
  const int warning_count = getLogger()->getWarningCount();
  flat_net->checkSanityModNetConsistency();
  EXPECT_EQ(getLogger()->getWarningCount(), warning_count);
}

TEST_F(TestHconn, ConnectToModulePinGivesTheSourceANewFlatNet)
{
  // The dbSta call for a module pin: the source has no net, and gets a new
  // flat net that takes the leaf pins below the module pin.
  dbInst* source = dbInst::create(block_, lib_->findMaster("INV_X1"), "src");
  dbITerm* source_pin = source->findITerm("ZN");
  dbModITerm* load_pin = inv4_mod_level0_inst_i0_miterm_;

  db_network_->hierarchicalConnect(source_pin, load_pin, "modpin_net");

  dbNet* flat_net = source_pin->getNet();
  ASSERT_NE(flat_net, nullptr);
  for (dbITerm* leaf : {inv4_1_ip_, inv4_2_ip_, inv4_3_ip_, inv4_4_ip_}) {
    EXPECT_EQ(leaf->getNet(), flat_net);
  }
  ASSERT_NE(source_pin->getModNet(), nullptr);
  EXPECT_EQ(load_pin->getModNet(), source_pin->getModNet());
  EXPECT_EQ(flat_net->getName(), source_pin->getModNet()->getName());
  const int warning_count = getLogger()->getWarningCount();
  flat_net->checkSanityModNetConsistency();
  EXPECT_EQ(getLogger()->getWarningCount(), warning_count);
}

TEST_F(TestHconn, OdbConnectToModulePinFollowsAFeedThrough)
{
  // A module that wires its input port to its output port.  A load on the
  // output side is below the input pin too, and moves with it.
  dbModule* ft_master = dbModule::create(block_, "ft_master");
  dbModBTerm* in_port = dbModBTerm::create(ft_master, "in");
  in_port->setIoType(dbIoType::INPUT);
  dbModBTerm* out_port = dbModBTerm::create(ft_master, "out");
  out_port->setIoType(dbIoType::OUTPUT);
  dbModNet* through_net = dbModNet::create(ft_master, "through");
  in_port->connect(through_net);
  out_port->connect(through_net);
  dbModInst* ft_inst = dbModInst::create(root_mod_, ft_master, "ft_inst");
  dbModITerm* in_pin = dbModITerm::create(ft_inst, "in", in_port);
  dbModITerm* out_pin = dbModITerm::create(ft_inst, "out", out_port);

  dbMaster* inv = lib_->findMaster("INV_X1");
  dbITerm* old_source_pin
      = dbInst::create(block_, inv, "ft_old_src")->findITerm("ZN");
  dbITerm* load_pin = dbInst::create(block_, inv, "ft_load")->findITerm("A");
  dbNet* old_flat_net = dbNet::create(block_, "ft_old_net");
  dbModNet* before_net = dbModNet::create(root_mod_, "ft_before");
  dbModNet* after_net = dbModNet::create(root_mod_, "ft_after");
  old_source_pin->connect(old_flat_net);
  old_source_pin->connect(before_net);
  in_pin->connect(before_net);
  out_pin->connect(after_net);
  load_pin->connect(old_flat_net);
  load_pin->connect(after_net);

  dbITerm* source_pin = dbInst::create(block_, inv, "ft_src")->findITerm("ZN");
  dbNet* flat_net = dbNet::create(block_, "ft_new_net");
  source_pin->connect(flat_net);
  flat_net->hierarchicalConnect(source_pin, in_pin, "ft_new_net");

  EXPECT_EQ(load_pin->getNet(), flat_net);
  EXPECT_EQ(load_pin->getModNet(), after_net);
  EXPECT_EQ(in_pin->getModNet(), source_pin->getModNet());
  EXPECT_NE(in_pin->getModNet(), before_net);
  const int warning_count = getLogger()->getWarningCount();
  flat_net->checkSanityModNetConsistency();
  EXPECT_EQ(getLogger()->getWarningCount(), warning_count);
}

TEST_F(TestHconn, ConnectToSecondModulePinKeepsTheFirstLoads)
{
  // Two dbSta calls with one source and two module pins.  The source keeps
  // the flat net that the first call made, and the leaf pins below both
  // module pins are on it.
  dbInst* source = dbInst::create(block_, lib_->findMaster("INV_X1"), "src");
  dbITerm* source_pin = source->findITerm("ZN");
  dbModITerm* first_pin = inv1_mod_inst_i0_miterm_;
  dbModITerm* second_pin = inv4_mod_level0_inst_i0_miterm_;

  db_network_->hierarchicalConnect(source_pin, first_pin, "modpin_net");
  dbNet* first_net = source_pin->getNet();
  ASSERT_NE(first_net, nullptr);
  ASSERT_EQ(inv1_1_inst_ip0_->getNet(), first_net);

  db_network_->hierarchicalConnect(source_pin, second_pin, "modpin_net");

  dbNet* flat_net = source_pin->getNet();
  ASSERT_NE(flat_net, nullptr);
  EXPECT_EQ(flat_net, first_net);
  EXPECT_EQ(inv1_1_inst_ip0_->getNet(), flat_net);
  for (dbITerm* leaf : {inv4_1_ip_, inv4_2_ip_, inv4_3_ip_, inv4_4_ip_}) {
    EXPECT_EQ(leaf->getNet(), flat_net);
  }
  ASSERT_NE(source_pin->getModNet(), nullptr);
  EXPECT_EQ(first_pin->getModNet(), source_pin->getModNet());
  EXPECT_EQ(second_pin->getModNet(), source_pin->getModNet());
  const int warning_count = getLogger()->getWarningCount();
  flat_net->checkSanityModNetConsistency();
  EXPECT_EQ(getLogger()->getWarningCount(), warning_count);
}

TEST_F(TestHconn, ConnectToModulePinKeepsTheLoadsOfTheSource)
{
  // The source has a flat net with a load next to it, and no hierarchical
  // net.  The source keeps the flat net and the load stays on it.
  dbMaster* inv = lib_->findMaster("INV_X1");
  dbITerm* source_pin = dbInst::create(block_, inv, "src")->findITerm("ZN");
  dbITerm* load_pin = dbInst::create(block_, inv, "src_load")->findITerm("A");
  dbNet* flat_net = dbNet::create(block_, "src_net");
  source_pin->connect(flat_net);
  load_pin->connect(flat_net);
  dbModITerm* mod_pin = inv4_mod_level0_inst_i0_miterm_;

  db_network_->hierarchicalConnect(source_pin, mod_pin, "modpin_net");

  EXPECT_EQ(source_pin->getNet(), flat_net);
  EXPECT_EQ(load_pin->getNet(), flat_net);
  for (dbITerm* leaf : {inv4_1_ip_, inv4_2_ip_, inv4_3_ip_, inv4_4_ip_}) {
    EXPECT_EQ(leaf->getNet(), flat_net);
  }
  ASSERT_NE(source_pin->getModNet(), nullptr);
  EXPECT_EQ(mod_pin->getModNet(), source_pin->getModNet());
  EXPECT_EQ(load_pin->getModNet(), source_pin->getModNet());
  const int warning_count = getLogger()->getWarningCount();
  flat_net->checkSanityModNetConsistency();
  EXPECT_EQ(getLogger()->getWarningCount(), warning_count);
}

TEST_F(TestHconn, OdbConnectRejectsAModulePinAsTheDriver)
{
  // Only the load may be a pin of a module instance.
  dbInst* load = dbInst::create(block_, lib_->findMaster("INV_X1"), "load");
  dbITerm* load_pin = load->findITerm("A");
  dbNet* flat_net = dbNet::create(block_, "modpin_driver_net");
  load_pin->connect(flat_net);

  EXPECT_THROW(
      flat_net->hierarchicalConnect(inv1_mod_inst_o0_miterm_, load_pin),
      std::runtime_error);
  EXPECT_EQ(load_pin->getNet(), flat_net);
  EXPECT_EQ(load_pin->getModNet(), nullptr);
}

TEST_F(TestHconn, OdbConnectRejectsAModulePinWithoutHierarchy)
{
  // A design without hierarchy has no hierarchical nets, so a pin of a
  // module instance cannot be connected in it.
  dbInst* source = dbInst::create(block_, lib_->findMaster("INV_X1"), "src");
  dbITerm* source_pin = source->findITerm("ZN");
  dbNet* flat_net = dbNet::create(block_, "modpin_net");
  source_pin->connect(flat_net);
  dbNet* old_flat_net = inv4_1_ip_->getNet();

  db_->setHierarchy(false);
  EXPECT_THROW(flat_net->hierarchicalConnect(source_pin,
                                             inv4_mod_level0_inst_i0_miterm_),
               std::runtime_error);
  db_->setHierarchy(true);

  EXPECT_EQ(inv4_1_ip_->getNet(), old_flat_net);
}

}  // namespace odb
