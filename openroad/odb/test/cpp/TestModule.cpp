#include <cstdio>
#include <sstream>
#include <string>
#include <string_view>
#include <vector>

#include "gmock/gmock.h"
#include "gtest/gtest.h"
#include "odb/db.h"
#include "odb/dbBlockCallBackObj.h"
#include "odb/dbSet.h"
#include "odb/util.h"
#include "openroad/odb/test/cpp/helper/helper.h"

namespace odb {
namespace {

using testing::ElementsAre;

/*
  Extract the hierarchical information in human readable format.
  Shows the dbNet and dbModNet view of the database.
*/

void DbStrDebugHierarchy(dbBlock* block, std::stringstream& str_db)
{
  char tmp_str[10000];
  sprintf(tmp_str,
          "Debug: Data base tables for block at %s:\n",
          block->getName().c_str());
  str_db << tmp_str;

  sprintf(tmp_str, "Db nets (The Flat db view)\n");
  str_db << tmp_str;

  for (auto dbnet : block->getNets()) {
    sprintf(tmp_str,
            "dbnet %s (id %u)\n",
            dbnet->getName().c_str(),
            dbnet->getId());
    str_db << tmp_str;

    for (auto db_iterm : dbnet->getITerms()) {
      sprintf(tmp_str,
              "\t-> Db Iterm %u (%s)\n",
              db_iterm->getId(),
              db_iterm->getName().c_str());
      str_db << tmp_str;
    }
    for (auto db_bterm : dbnet->getBTerms()) {
      sprintf(tmp_str, "\t-> Db Bterm %u\n", db_bterm->getId());
      str_db << tmp_str;
    }
  }

  sprintf(tmp_str, "Block ports\n");
  // got through the ports and their owner
  sprintf(tmp_str, "\t\tBTerm Ports +++\n");
  str_db << tmp_str;
  dbSet<dbBTerm> block_bterms = block->getBTerms();
  for (auto bt : block_bterms) {
    sprintf(tmp_str,
            "\t\tBterm (%u) %s Net %s (%u)  Mod Net %s (%u) \n",
            bt->getId(),
            bt->getName().c_str(),
            bt->getNet() ? bt->getNet()->getName().c_str() : "",
            bt->getNet() ? bt->getNet()->getId() : 0,
            bt->getModNet() ? bt->getModNet()->getName().c_str() : "",
            bt->getModNet() ? bt->getModNet()->getId() : 0);
    str_db << tmp_str;
  }
  sprintf(tmp_str, "\t\tBTerm Ports ---\n");
  str_db << tmp_str;

  sprintf(tmp_str, "The hierarchical db view:\n");
  str_db << tmp_str;
  dbSet<dbModule> block_modules = block->getModules();
  sprintf(tmp_str, "Content size %u modules\n", block_modules.size());
  str_db << tmp_str;
  for (auto mi : block_modules) {
    dbModule* cur_obj = mi;
    if (cur_obj == block->getTopModule()) {
      sprintf(tmp_str, "Top Module\n");
      str_db << tmp_str;
    }
    sprintf(tmp_str,
            "\tModule %s %s\n",
            (cur_obj == block->getTopModule()) ? "(Top Module)" : "",
            cur_obj->getName());
    str_db << tmp_str;
    // in case of top level, care as the bterms double up as pins
    if (cur_obj == block->getTopModule()) {
      for (auto bterm : block->getBTerms()) {
        sprintf(tmp_str,
                "Top B-term %s dbNet %s (%d) modNet %s (%d)\n",
                bterm->getName().c_str(),
                bterm->getNet() ? bterm->getNet()->getName().c_str() : "",
                bterm->getNet() ? bterm->getNet()->getId() : -1,
                bterm->getModNet() ? bterm->getModNet()->getName().c_str() : "",
                bterm->getModNet() ? bterm->getModNet()->getId() : -1);
        str_db << tmp_str;
      }
    }
    // got through the module ports and their owner
    sprintf(tmp_str, "\t\tModBTerm Ports +++\n");
    str_db << tmp_str;

    dbSet<dbModBTerm> module_ports = cur_obj->getModBTerms();
    for (auto module_port : module_ports) {
      sprintf(
          tmp_str,
          "\t\tPort %s Net %s (%d)\n",
          module_port->getName(),
          module_port->getModNet() ? module_port->getModNet()->getName().c_str()
                                   : "No-modnet",
          module_port->getModNet() ? module_port->getModNet()->getId() : -1);
      str_db << tmp_str;
      sprintf(tmp_str,
              "\t\tPort parent %s\n\n",
              module_port->getParent()->getName());
      str_db << tmp_str;
    }
    sprintf(tmp_str, "\t\tModBTermPorts ---\n");
    str_db << tmp_str;

    sprintf(tmp_str, "\t\tModule instances +++\n");
    str_db << tmp_str;
    dbSet<dbModInst> module_instances = mi->getModInsts();
    for (auto module_inst : module_instances) {
      sprintf(tmp_str, "\t\tMod inst %s ", module_inst->getName());
      str_db << tmp_str;
      dbModule* master = module_inst->getMaster();
      sprintf(
          tmp_str, "\t\tMaster %s\n\n", module_inst->getMaster()->getName());
      str_db << tmp_str;
      dbBlock* owner = master->getOwner();
      if (owner != block) {
        sprintf(tmp_str, "\t\t\tMaster owner in wrong block\n");
        str_db << tmp_str;
      }
      sprintf(tmp_str, "\t\tConnections\n");
      str_db << tmp_str;
      for (dbModITerm* miterm_pin : module_inst->getModITerms()) {
        sprintf(tmp_str,
                "\t\t\tModIterm : %s (%u) Mod Net %s (%u) \n",
                miterm_pin->getName(),
                miterm_pin->getId(),
                miterm_pin->getModNet()
                    ? miterm_pin->getModNet()->getName().c_str()
                    : "No-net",
                miterm_pin->getModNet() ? miterm_pin->getModNet()->getId() : 0);
        str_db << tmp_str;
      }
    }
    sprintf(tmp_str, "\t\tModule instances ---\n");
    str_db << tmp_str;
    sprintf(tmp_str, "\t\tDb instances +++\n");
    str_db << tmp_str;
    for (dbInst* db_inst : cur_obj->getInsts()) {
      sprintf(tmp_str, "\t\tdb inst %s\n", db_inst->getName().c_str());
      str_db << tmp_str;
      sprintf(tmp_str, "\t\tdb iterms:\n");
      str_db << tmp_str;
      dbSet<dbITerm> iterms = db_inst->getITerms();
      dbSet<dbITerm>::iterator iterm_itr;
      for (iterm_itr = iterms.begin(); iterm_itr != iterms.end(); ++iterm_itr) {
        dbITerm* iterm = *iterm_itr;
        dbMTerm* mterm = iterm->getMTerm();
        sprintf(
            tmp_str,
            "\t\t\t\t iterm: %s (%u) Net: %s Mod net : %s (%d)\n",
            mterm->getName().c_str(),
            iterm->getId(),
            iterm->getNet() ? iterm->getNet()->getName().c_str() : "unk-dbnet",
            iterm->getModNet() ? iterm->getModNet()->getName().c_str()
                               : "unk-modnet",
            iterm->getModNet() ? iterm->getModNet()->getId() : -1);
        str_db << tmp_str;
      }
    }
    sprintf(tmp_str, "\t\tDb instances ---\n");
    str_db << tmp_str;
    sprintf(tmp_str, "\tModule nets (modnets) +++ \n");
    str_db << tmp_str;
    sprintf(tmp_str,
            "\t# mod nets %u in %s \n",
            cur_obj->getModNets().size(),
            cur_obj->getName());

    str_db << tmp_str;
    dbSet<dbModNet> mod_nets = cur_obj->getModNets();
    for (auto mod_net : mod_nets) {
      sprintf(tmp_str,
              "\t\tNet: %s (%u)\n",
              mod_net->getName().c_str(),
              mod_net->getId());
      str_db << tmp_str;
      sprintf(tmp_str,
              "\t\tConnections -> modIterms/modbterms/bterms/iterms:\n");
      str_db << tmp_str;
      sprintf(
          tmp_str, "\t\t -> %u moditerms\n", mod_net->getModITerms().size());
      str_db << tmp_str;
      for (dbModITerm* modi_term : mod_net->getModITerms()) {
        sprintf(tmp_str, "\t\t\t%s\n", modi_term->getName());
        str_db << tmp_str;
      }
      sprintf(
          tmp_str, "\t\t -> %u modbterms\n", mod_net->getModBTerms().size());
      str_db << tmp_str;
      for (dbModBTerm* modb_term : mod_net->getModBTerms()) {
        sprintf(tmp_str, "\t\t\t%s\n", modb_term->getName());
        str_db << tmp_str;
      }
      sprintf(tmp_str, "\t\t -> %u iterms\n", mod_net->getITerms().size());
      str_db << tmp_str;
      for (dbITerm* db_iterm : mod_net->getITerms()) {
        sprintf(tmp_str, "\t\t\t%s\n", db_iterm->getName().c_str());
        str_db << tmp_str;
      }
      sprintf(tmp_str, "\t\t -> %u bterms\n", mod_net->getBTerms().size());
      str_db << tmp_str;
      for (dbBTerm* db_bterm : mod_net->getBTerms()) {
        sprintf(tmp_str, "\t\t\t%s\n", db_bterm->getName().c_str());
        str_db << tmp_str;
      }
    }
  }
}

class ModuleFixture : public SimpleDbFixture
{
 protected:
  ModuleFixture()
  {
    createSimpleDB();
    block_ = db_->getChip()->getBlock();
    lib_ = db_->findLib("lib1");
  }
  dbLib* lib_;
  dbBlock* block_;
};

TEST(UtilTest, replaceBracketsPreservesBackslashPairs)
{
  EXPECT_EQ(replaceBracketsWithUnderscores(R"(foo\[3\])"), "foo_3_");
  EXPECT_EQ(replaceBracketsWithUnderscores(R"(foo\\[0])"), R"(foo\\_0_)");
}

TEST_F(ModuleFixture, getBaseNamePreservesEscapedDelimiters)
{
  EXPECT_STREQ(block_->getBaseName(R"(parent/path\/leaf)"), R"(path\/leaf)");
  EXPECT_STREQ(block_->getBaseName(R"(parent/path\\/leaf)"), "leaf");
}

class ParentChangeCallback : public dbBlockCallBackObj
{
 public:
  void inDbInstCreate(dbInst* inst) override
  {
    creates++;
    observed_module = inst->getModule();
  }

  void inDbPostInstParentChange(dbInst* inst) override
  {
    calls++;
    observed_module = inst->getModule();
    observed_modules.push_back(observed_module);
    for (dbModule* module : checked_modules) {
      EXPECT_EQ(module->findDbInst(inst->getConstName()),
                module == observed_module ? inst : nullptr);
      bool found = false;
      for (dbInst* member : module->getInsts()) {
        found |= member == inst;
      }
      EXPECT_EQ(found, module == observed_module);
    }
  }

  int creates = 0;
  int calls = 0;
  dbModule* observed_module = nullptr;
  std::vector<dbModule*> observed_modules;
  std::vector<dbModule*> checked_modules;
};

TEST_F(ModuleFixture, InitialModuleAssignmentUsesCreateCallback)
{
  dbModule* top = block_->getTopModule();
  dbModule* child = dbModule::create(block_, "child");
  ParentChangeCallback callback;
  callback.addOwner(block_);

  dbInst* top_inst
      = dbInst::create(block_, lib_->findMaster("and2"), "top_inst");
  ASSERT_NE(top_inst, nullptr);
  EXPECT_EQ(callback.creates, 1);
  EXPECT_EQ(callback.calls, 0);
  EXPECT_EQ(callback.observed_module, top);
  EXPECT_EQ(top->findDbInst("top_inst"), top_inst);

  dbInst* child_inst = dbInst::create(
      block_, lib_->findMaster("and2"), "child_inst", false, child);
  ASSERT_NE(child_inst, nullptr);
  EXPECT_EQ(callback.creates, 2);
  EXPECT_EQ(callback.calls, 0);
  EXPECT_EQ(callback.observed_module, child);
  EXPECT_EQ(child->findDbInst("child_inst"), child_inst);
}

TEST_F(ModuleFixture, ReparentUpdatesIndexAndFiresCallback)
{
  dbModule* top = block_->getTopModule();
  dbModule* child = dbModule::create(block_, "child");
  dbInst* inst = dbInst::create(block_, lib_->findMaster("and2"), "inst");
  ASSERT_NE(inst, nullptr);
  ASSERT_EQ(top->findDbInst("inst"), inst);

  ParentChangeCallback callback;
  callback.checked_modules = {top, child};
  callback.addOwner(block_);

  child->addInst(inst);
  EXPECT_EQ(callback.calls, 1);
  EXPECT_THAT(callback.observed_modules, ElementsAre(child));
  EXPECT_EQ(callback.observed_module, child);
  EXPECT_EQ(inst->getModule(), child);
  EXPECT_EQ(top->findDbInst("inst"), nullptr);
  EXPECT_EQ(child->findDbInst("inst"), inst);

  child->addInst(inst);
  EXPECT_EQ(callback.calls, 1);

  top->addInst(inst);
  EXPECT_EQ(callback.calls, 2);
  EXPECT_THAT(callback.observed_modules, ElementsAre(child, top));
  EXPECT_EQ(callback.observed_module, top);
  EXPECT_EQ(child->findDbInst("inst"), nullptr);
  EXPECT_EQ(top->findDbInst("inst"), inst);
}

TEST_F(ModuleFixture, RemovingModuleFiresCallback)
{
  dbModule* child = dbModule::create(block_, "child");
  dbInst* inst = dbInst::create(block_, lib_->findMaster("and2"), "inst");
  ASSERT_NE(inst, nullptr);

  ParentChangeCallback callback;
  callback.checked_modules = {block_->getTopModule(), child};
  callback.addOwner(block_);

  child->addInst(inst);
  ASSERT_EQ(callback.calls, 1);
  ASSERT_EQ(inst->getModule(), child);

  dbInst::destroy(inst);
  EXPECT_EQ(callback.calls, 2);
  EXPECT_THAT(callback.observed_modules, ElementsAre(child, nullptr));
  EXPECT_EQ(callback.observed_module, nullptr);
  EXPECT_EQ(child->findDbInst("inst"), nullptr);
}

TEST_F(ModuleFixture, RenameUpdatesModuleIndex)
{
  dbModule* child = dbModule::create(block_, "child");
  dbInst* inst = dbInst::create(block_, lib_->findMaster("and2"), "old_name");
  ASSERT_NE(inst, nullptr);
  child->addInst(inst);
  ASSERT_EQ(child->findDbInst("old_name"), inst);

  ASSERT_TRUE(inst->rename("new_name"));
  EXPECT_EQ(child->findDbInst("old_name"), nullptr);
  EXPECT_EQ(child->findDbInst("new_name"), inst);

  dbInst::destroy(inst);
  EXPECT_EQ(child->findDbInst("old_name"), nullptr);
  EXPECT_EQ(child->findDbInst("new_name"), nullptr);
}

// Splitting a flattened instance name into its path segments is how the web
// viewer recovers a browsable hierarchy from a DEF-only design, where defin
// creates no dbModules.  Splitting on the raw delimiter would silently
// mis-cluster any name holding an escaped one, so getPathSegments() shares
// getBaseName()'s escape rule -- see the last-segment invariant below.
class PathSegmentsFixture : public ModuleFixture
{
 protected:
  std::vector<std::string_view> split(const char* full_name)
  {
    std::vector<std::string_view> segments;
    block_->getPathSegments(full_name, segments);
    // The whole point of sharing the rule: the leaf getBaseName() reports is
    // the leaf this splitter reports.  Asserted on every case below.
    EXPECT_EQ(segments.back(), block_->getBaseName(full_name));
    return segments;
  }
};

TEST_F(PathSegmentsFixture, getPathSegmentsSplitsPlainPaths)
{
  EXPECT_THAT(split("leaf"), ElementsAre("leaf"));
  EXPECT_THAT(split("parent/leaf"), ElementsAre("parent", "leaf"));
  EXPECT_THAT(split("riscv/dp/_1234_"), ElementsAre("riscv", "dp", "_1234_"));
}

TEST_F(PathSegmentsFixture, getPathSegmentsPreservesEscapedDelimiters)
{
  // An escaped delimiter belongs to the local identifier: one segment, not
  // two, and the escape stays in place so the segment reads as it does in
  // the full name.
  EXPECT_THAT(split(R"(parent/path\/leaf)"),
              ElementsAre("parent", R"(path\/leaf)"));
  // An escaped backslash does not escape the delimiter that follows it.
  EXPECT_THAT(split(R"(parent/path\\/leaf)"),
              ElementsAre("parent", R"(path\\)", "leaf"));
  // Runs longer than two: parity decides, as in getBaseName().
  EXPECT_THAT(split(R"(a/b\\\/c)"), ElementsAre("a", R"(b\\\/c)"));
  EXPECT_THAT(split(R"(a/b\\\\/c)"), ElementsAre("a", R"(b\\\\)", "c"));
  // A backslash that escapes something else leaves the delimiter alone --
  // the run resets, which is what makes macro-style names like
  // mem_bank\[0\]/leaf split where they should.
  EXPECT_THAT(split(R"(mem_bank\[0\]/leaf)"),
              ElementsAre(R"(mem_bank\[0\])", "leaf"));
}

TEST_F(PathSegmentsFixture, getPathSegmentsSplitsTextually)
{
  // Every unescaped delimiter separates two segments, empty or not.  Callers
  // that treat an empty segment as meaningless drop it themselves.
  EXPECT_THAT(split(""), ElementsAre(""));
  EXPECT_THAT(split("a/"), ElementsAre("a", ""));
  EXPECT_THAT(split("/a"), ElementsAre("", "a"));
  EXPECT_THAT(split("a//b"), ElementsAre("a", "", "b"));
}

TEST_F(ModuleFixture, getPathSegmentsClearsAndToleratesNull)
{
  std::vector<std::string_view> segments{"stale"};
  block_->getPathSegments(nullptr, segments);
  EXPECT_TRUE(segments.empty());

  block_->getPathSegments("a/b", segments);
  EXPECT_THAT(segments, ElementsAre("a", "b"));
  // Reused across calls without reallocating -- the synthesis pass runs this
  // once per instance.
  block_->getPathSegments("c", segments);
  EXPECT_THAT(segments, ElementsAre("c"));
}

TEST_F(ModuleFixture, test_default)
{
  // dbModule::create() Succeed
  EXPECT_NE(dbModule::create(block_, "parent_mod"), nullptr);
  dbModule* master_mod = dbModule::create(block_, "master_mod");
  // dbModule::create() rejected
  EXPECT_EQ(dbModule::create(block_, "parent_mod"), nullptr);
  // dbBlock::findModule()
  dbModule* parent_mod = block_->findModule("parent_mod");
  ASSERT_NE(parent_mod, nullptr);
  // dbModule::getName()
  EXPECT_EQ(std::string(parent_mod->getName()), "parent_mod");
  // dbModInst::create() Succeed
  EXPECT_NE(dbModInst::create(parent_mod, master_mod, "i1"), nullptr);
  // dbModInst::create() rejected duplicate name
  EXPECT_EQ(dbModInst::create(parent_mod, master_mod, "i1"), nullptr);
  // dbModInst::create() rejected master already has a modinst
  EXPECT_EQ(dbModInst::create(parent_mod, master_mod, "i2"), nullptr);
  // dbModule::findModInst()1
  dbModInst* modInst = parent_mod->findModInst("i1");
  // dbModule getModInst()
  EXPECT_EQ(master_mod->getModInst(), modInst);
  // dbModInst::getName()
  EXPECT_EQ(std::string(modInst->getName()), "i1");
  // dbModule::getChildren()
  EXPECT_EQ(parent_mod->getChildren().size(), 1);
  // dbBlock::getModInsts()
  EXPECT_EQ(block_->getModInsts().size(), 1);
  // dbInst <--> dbModule
  auto inst1 = dbInst::create(block_, lib_->findMaster("and2"), "inst1");
  auto inst2 = dbInst::create(block_, lib_->findMaster("and2"), "inst2");
  // dbModule::addInst()
  parent_mod->addInst(inst1);
  parent_mod->addInst(inst2);
  // dbModule::getInsts()
  EXPECT_EQ(parent_mod->getInsts().size(), 2);
  // dbInst::getModule()
  EXPECT_EQ(std::string(inst1->getModule()->getName()), "parent_mod");
  // dbModule::addInst() new parent
  block_->getTopModule()->addInst(inst2);
  EXPECT_EQ(parent_mod->getInsts().size(), 1);
  EXPECT_EQ(inst2->getModule(), block_->getTopModule());
  // dbInst::destroy -> dbModule insts
  dbInst::destroy(inst1);
  EXPECT_EQ(parent_mod->getInsts().size(), 0);
}

TEST_F(ModuleFixture, test_find_modinst)
{
  auto top = block_->getTopModule();
  ASSERT_NE(top, nullptr);
  auto master1 = odb::dbModule::create(block_, "master1");
  odb::dbModInst::create(top, master1, "minst1");
  auto master2 = odb::dbModule::create(block_, "master2");
  auto minst2 = odb::dbModInst::create(master1, master2, "minst2");
  EXPECT_EQ(block_->findModInst("minst1/minst2"), minst2);
}

// makeNewNetName must not hand out a name that already belongs to an
// instance in the scope: a net/port and an instance cannot share a name in
// one Verilog scope.  OpenROAD promotes anonymous nets ("_NNNNN_") to
// module boundary ports, and yosys/ABC name anonymous cells "_NNNNN_" too,
// so without an instance-name check the promoted port collides with a leaf
// or hierarchical instance -- illegal Verilog ("Instance has the same name
// as port").
TEST_F(ModuleFixture, makeNewNetName_avoids_instance_collision)
{
  dbModule* top = block_->getTopModule();
  ASSERT_NE(top, nullptr);

  // Leaf (dbInst) collision: an instance named "_42_" exists in scope.
  dbInst::create(block_, lib_->findMaster("and2"), "_42_");
  std::string leaf = block_->makeNewNetName(
      top, "_42_", dbNameUniquifyType::IF_NEEDED_WITH_UNDERSCORE);
  EXPECT_STRNE(block_->getBaseName(leaf.c_str()), "_42_")
      << "net name must not collide with leaf instance '_42_'";

  // Hierarchical (dbModInst) collision: a module instance named "_99_".
  dbModule* master = dbModule::create(block_, "anon_master");
  dbModInst::create(top, master, "_99_");
  std::string hier = block_->makeNewNetName(
      top, "_99_", dbNameUniquifyType::IF_NEEDED_WITH_UNDERSCORE);
  EXPECT_STRNE(block_->getBaseName(hier.c_str()), "_99_")
      << "net name must not collide with module instance '_99_'";

  // Escaped identifier collision: the local instance name contains '/'.
  dbInst::create(block_, lib_->findMaster("and2"), "path\\/leaf");
  std::string escaped_leaf = block_->makeNewNetName(
      top, "path\\/leaf", dbNameUniquifyType::IF_NEEDED_WITH_UNDERSCORE);
  EXPECT_NE(escaped_leaf, "path\\/leaf")
      << "net name must not collide with escaped instance 'path\\/leaf'";

  // Parsed hierarchical instances retain their full block-level names.
  dbModule* parsed_master = dbModule::create(block_, "parsed_master");
  dbModInst::create(top, parsed_master, "h0");
  dbInst::create(
      block_, lib_->findMaster("and2"), "h0/drvr", false, parsed_master);
  std::string parsed_leaf = block_->makeNewNetName(
      parsed_master, "drvr", dbNameUniquifyType::IF_NEEDED_WITH_UNDERSCORE);
  EXPECT_NE(parsed_leaf, "h0/drvr")
      << "net name must not collide with parsed leaf instance 'h0/drvr'";

  // A concrete top port collides unless it belongs to the candidate net.
  dbNet* top_port_net = dbNet::create(block_, "top_port_net");
  ASSERT_NE(top_port_net, nullptr);
  dbBTerm* top_port = dbBTerm::create(top_port_net, "top_port");
  ASSERT_NE(top_port, nullptr);
  std::string top_port_name = block_->makeNewNetName(
      top, "top_port", dbNameUniquifyType::IF_NEEDED_WITH_UNDERSCORE);
  EXPECT_NE(top_port_name, "top_port")
      << "net name must not collide with concrete top port 'top_port'";
  std::string associated_port_name
      = block_->makeNewNetName(top,
                               "top_port",
                               dbNameUniquifyType::IF_NEEDED_WITH_UNDERSCORE,
                               top_port_net);
  EXPECT_EQ(associated_port_name, "top_port");
  std::string migrating_port_name
      = block_->makeNewNetName(top,
                               "top_port",
                               dbNameUniquifyType::IF_NEEDED_WITH_UNDERSCORE,
                               nullptr,
                               top_port);
  EXPECT_EQ(migrating_port_name, "top_port");
  dbNet* unrelated_net = dbNet::create(block_, "unrelated_net");
  std::string unrelated_port_name
      = block_->makeNewNetName(top,
                               "top_port",
                               dbNameUniquifyType::IF_NEEDED_WITH_UNDERSCORE,
                               unrelated_net);
  EXPECT_NE(unrelated_port_name, "top_port");
  dbNet* unrelated_same_base_net = dbNet::create(block_, "child/top_port");
  ASSERT_NE(unrelated_same_base_net, nullptr);
  std::string unrelated_same_base_port_name
      = block_->makeNewNetName(top,
                               "top_port",
                               dbNameUniquifyType::IF_NEEDED_WITH_UNDERSCORE,
                               unrelated_same_base_net);
  EXPECT_NE(unrelated_same_base_port_name, "top_port");

  // An escaped local delimiter must not fall back to an unrelated port.
  dbModBTerm* escaped_port = dbModBTerm::create(top, "escaped_port");
  ASSERT_NE(escaped_port, nullptr);
  std::string escaped_port_name
      = block_->makeNewNetName(top,
                               "path\\/escaped_port",
                               dbNameUniquifyType::IF_NEEDED_WITH_UNDERSCORE);
  EXPECT_EQ(escaped_port_name, "path\\/escaped_port");

  // No collision: a fresh name is returned unchanged.
  std::string fresh = block_->makeNewNetName(
      top, "no_collision_here", dbNameUniquifyType::IF_NEEDED_WITH_UNDERSCORE);
  EXPECT_STREQ(block_->getBaseName(fresh.c_str()), "no_collision_here");
}

// Mirror of makeNewNetName_avoids_instance_collision: makeNewInstName must
// not hand out a name that already belongs to a net or port in the scope,
// because a net/port and an instance cannot share a name in one Verilog
// module scope ("Instance has the same name as port").
TEST_F(ModuleFixture, makeNewInstName_avoids_net_collision)
{
  dbModule* top = block_->getTopModule();
  ASSERT_NE(top, nullptr);

  // Flat net collision: a net named "n1" exists in scope.
  dbNet::create(block_, "n1");
  std::string flat = block_->makeNewInstName(
      nullptr, "n1", dbNameUniquifyType::IF_NEEDED_WITH_UNDERSCORE);
  EXPECT_STRNE(block_->getBaseName(flat.c_str()), "n1")
      << "instance name must not collide with flat net 'n1'";

  // ModNet collision: a modnet named "mn1" in the top module.
  dbModNet::create(top, "mn1");
  std::string hier_net = block_->makeNewInstName(
      nullptr, "mn1", dbNameUniquifyType::IF_NEEDED_WITH_UNDERSCORE);
  EXPECT_STRNE(block_->getBaseName(hier_net.c_str()), "mn1")
      << "instance name must not collide with modnet 'mn1'";

  // Escaped identifier collision: the local ModNet name contains '/'.
  dbModNet::create(top, "path\\/net");
  std::string escaped_net = block_->makeNewInstName(
      nullptr, "path\\/net", dbNameUniquifyType::IF_NEEDED_WITH_UNDERSCORE);
  EXPECT_NE(escaped_net, "path\\/net")
      << "instance name must not collide with escaped ModNet 'path\\/net'";

  // Escaped identifier collision: the local module instance contains '/'.
  dbModule* escaped_master = dbModule::create(block_, "escaped_master");
  dbModInst::create(top, escaped_master, "path\\/mod");
  std::string escaped_hier = block_->makeNewInstName(
      nullptr, "path\\/mod", dbNameUniquifyType::IF_NEEDED_WITH_UNDERSCORE);
  EXPECT_NE(escaped_hier, "path\\/mod")
      << "instance name must not collide with escaped module instance "
         "'path\\/mod'";

  // Parsed hierarchical instances retain their full block-level names.
  dbModule* parsed_master = dbModule::create(block_, "parsed_master");
  dbModInst* parsed_parent = dbModInst::create(top, parsed_master, "h0");
  dbInst::create(
      block_, lib_->findMaster("and2"), "h0/drvr", false, parsed_master);
  std::string parsed_leaf = block_->makeNewInstName(
      parsed_parent, "drvr", dbNameUniquifyType::IF_NEEDED_WITH_UNDERSCORE);
  EXPECT_NE(parsed_leaf, "h0/drvr")
      << "instance name must not collide with parsed leaf instance 'h0/drvr'";

  // Module port collision: a modbterm named "p1" on the top module.
  dbModBTerm::create(top, "p1");
  std::string port = block_->makeNewInstName(
      nullptr, "p1", dbNameUniquifyType::IF_NEEDED_WITH_UNDERSCORE);
  EXPECT_STRNE(block_->getBaseName(port.c_str()), "p1")
      << "instance name must not collide with port 'p1'";

  // Top port collision: the bterm name differs from its backing net.
  dbNet* top_port_net = dbNet::create(block_, "top_port_net");
  ASSERT_NE(top_port_net, nullptr);
  dbBTerm* top_port = dbBTerm::create(top_port_net, "top_port");
  ASSERT_NE(top_port, nullptr);
  std::string top_port_name = block_->makeNewInstName(
      nullptr, "top_port", dbNameUniquifyType::IF_NEEDED_WITH_UNDERSCORE);
  EXPECT_STRNE(block_->getBaseName(top_port_name.c_str()), "top_port")
      << "instance name must not collide with top port 'top_port'";

  // No collision: a fresh name is returned unchanged.
  std::string fresh = block_->makeNewInstName(
      nullptr, "fresh_inst", dbNameUniquifyType::IF_NEEDED_WITH_UNDERSCORE);
  EXPECT_STREQ(block_->getBaseName(fresh.c_str()), "fresh_inst");
}

// dbModule::findDbInst finds the instances of that module by name, follows
// renames and removals, and does not find an instance of another module.
TEST_F(ModuleFixture, FindDbInstFollowsInstanceEdits)
{
  dbModule* top = block_->getTopModule();
  dbModule* child = dbModule::create(block_, "child");
  dbModInst::create(top, child, "u");
  dbMaster* and2 = lib_->findMaster("and2");

  dbInst* a = dbInst::create(block_, and2, "a");
  dbInst* b = dbInst::create(block_, and2, "u/b", false, child);
  EXPECT_EQ(top->findDbInst("a"), a);
  EXPECT_EQ(child->findDbInst("u/b"), b);
  EXPECT_EQ(top->findDbInst("missing"), nullptr);
  // An instance of another module is not found.
  EXPECT_EQ(top->findDbInst("u/b"), nullptr);
  EXPECT_EQ(child->findDbInst("a"), nullptr);

  ASSERT_TRUE(a->rename("a2"));
  EXPECT_EQ(top->findDbInst("a"), nullptr);
  EXPECT_EQ(top->findDbInst("a2"), a);

  // Moving an instance to another module moves where it is found.
  child->addInst(a);
  EXPECT_EQ(top->findDbInst("a2"), nullptr);
  EXPECT_EQ(child->findDbInst("a2"), a);
  top->addInst(a);
  EXPECT_EQ(top->findDbInst("a2"), a);
  EXPECT_EQ(child->findDbInst("a2"), nullptr);

  dbInst::destroy(b);
  EXPECT_EQ(child->findDbInst("u/b"), nullptr);
  // The name is free again, and a new instance under it is found.
  dbInst* c = dbInst::create(block_, and2, "u/b", false, child);
  EXPECT_EQ(child->findDbInst("u/b"), c);

  // A database read back finds the same instances.
  std::stringstream stream;
  db_->write(stream);
  dbDatabase* db = dbDatabase::create();
  db->read(stream);
  dbBlock* block = db->getChip()->getBlock();
  dbModule* top2 = block->getTopModule();
  dbModule* child2 = block->findModule("child");
  ASSERT_NE(child2, nullptr);
  EXPECT_EQ(top2->findDbInst("a2"), block->findInst("a2"));
  EXPECT_NE(top2->findDbInst("a2"), nullptr);
  EXPECT_EQ(child2->findDbInst("u/b"), block->findInst("u/b"));
  EXPECT_NE(child2->findDbInst("u/b"), nullptr);
  EXPECT_EQ(top2->findDbInst("u/b"), nullptr);
  EXPECT_EQ(child2->findDbInst("a2"), nullptr);
  dbDatabase::destroy(db);
}

// removeUnusedPortsAndPins removes the ports of a module instance that have
// no connection inside the module, except the elements of a bus port, which
// stay so that the bus keeps its width.
TEST_F(ModuleFixture, RemoveUnusedPortsKeepsBusElements)
{
  dbModule* child = dbModule::create(block_, "child");
  dbModInst* child_inst = dbModInst::create(block_->getTopModule(), child, "u");
  ASSERT_NE(child_inst, nullptr);

  auto make_port = [&](const char* name) {
    dbModBTerm* port = dbModBTerm::create(child, name);
    port->setIoType(dbIoType::INPUT);
    return port;
  };
  // Ports in the order the Verilog reader leaves them: a bus head is
  // followed by its elements.
  dbModBTerm* used = make_port("used");
  make_port("unused_a");
  dbModBTerm* bus = make_port("bus");
  dbBusPort* bus_port = dbBusPort::create(child, bus, 1, 0);
  bus->setBusPort(bus_port);
  dbModBTerm* bus1 = make_port("bus[1]");
  dbModBTerm* bus0 = make_port("bus[0]");
  bus_port->setMembers(bus1);
  bus_port->setLast(bus0);
  make_port("unused_b");
  dbModBTerm* feed_in = make_port("feed_in");
  dbModBTerm* feed_out = make_port("feed_out");
  // create() prepends; the Verilog reader reverses the list once done.
  child->getModBTerms().reverse();

  // "used" drives a cell inside the module; "feed_in" and "feed_out" are
  // joined by a net that runs through it.
  dbInst* cell = dbInst::create(
      block_, lib_->findMaster("and2"), "u/cell", false, child);
  dbModNet* used_net = dbModNet::create(child, "used");
  used->connect(used_net);
  cell->findITerm("a")->connect(used_net);
  dbModNet* feed_net = dbModNet::create(child, "feed");
  feed_in->connect(feed_net);
  feed_out->connect(feed_net);

  for (dbModBTerm* port : child->getModBTerms()) {
    if (port->isBusPort()) {
      continue;
    }
    // One instance pin is made without its port, as when it is found by
    // name only.
    const bool by_name = std::string_view(port->getName()) == "unused_b";
    dbModITerm::create(child_inst, port->getName(), by_name ? nullptr : port);
  }

  child_inst->removeUnusedPortsAndPins();

  std::vector<std::string> pins;
  for (dbModITerm* pin : child_inst->getModITerms()) {
    pins.emplace_back(pin->getName());
  }
  EXPECT_THAT(pins,
              testing::UnorderedElementsAre(
                  "used", "bus[1]", "bus[0]", "feed_in", "feed_out"));
  std::vector<std::string> ports;
  for (dbModBTerm* port : child->getModBTerms()) {
    ports.emplace_back(port->getName());
  }
  EXPECT_THAT(ports,
              testing::ElementsAre(
                  "used", "bus", "bus[1]", "bus[0]", "feed_in", "feed_out"));
}

// The net outside a removed port stays when it still has a pin, and is
// removed when the port was its only connection.
TEST_F(ModuleFixture, RemoveUnusedPortsKeepsNetWithPins)
{
  dbModule* top = block_->getTopModule();
  dbModule* child = dbModule::create(block_, "child");
  dbModInst* child_inst = dbModInst::create(top, child, "u");
  ASSERT_NE(child_inst, nullptr);

  auto make_pin = [&](const char* name) {
    dbModBTerm* port = dbModBTerm::create(child, name);
    port->setIoType(dbIoType::INPUT);
    return dbModITerm::create(child_inst, name, port);
  };
  dbModITerm* beside_a_pin = make_pin("beside_a_pin");
  dbModITerm* alone = make_pin("alone");

  dbInst* cell = dbInst::create(block_, lib_->findMaster("and2"), "cell");
  dbITerm* cell_pin = cell->findITerm("a");
  dbModNet* net_with_pin = dbModNet::create(top, "net_with_pin");
  cell_pin->connect(net_with_pin);
  beside_a_pin->connect(net_with_pin);
  dbModNet* net_of_port_only = dbModNet::create(top, "net_of_port_only");
  alone->connect(net_of_port_only);

  child_inst->removeUnusedPortsAndPins();

  EXPECT_TRUE(child_inst->getModITerms().empty());
  EXPECT_TRUE(child->getModBTerms().empty());
  EXPECT_EQ(top->getModNet("net_with_pin"), net_with_pin);
  EXPECT_EQ(cell_pin->getModNet(), net_with_pin);
  EXPECT_EQ(top->getModNet("net_of_port_only"), nullptr);
}

class DetailedFixture : public SimpleDbFixture
{
 protected:
  DetailedFixture()
  {
    createSimpleDB();
    block = db_->getChip()->getBlock();
    lib = db_->findLib("lib1");
    master_mod1 = dbModule::create(block, "master_mod1");
    master_mod2 = dbModule::create(block, "master_mod2");
    master_mod3 = dbModule::create(block, "master_mod3");
    parent_mod = dbModule::create(block, "parent_mod");
    i1 = dbModInst::create(parent_mod, master_mod1, "i1");
    i2 = dbModInst::create(parent_mod, master_mod2, "i2");
    i3 = dbModInst::create(parent_mod, master_mod3, "i3");
    inst1 = dbInst::create(block, lib->findMaster("and2"), "inst1");
    inst2 = dbInst::create(block, lib->findMaster("and2"), "inst2");
    inst3 = dbInst::create(block, lib->findMaster("and2"), "inst3");
    parent_mod->addInst(inst1);
    parent_mod->addInst(inst2);
    parent_mod->addInst(inst3);
  }

  dbLib* lib;
  dbBlock* block;
  dbModule* master_mod1;
  dbModule* master_mod2;
  dbModule* master_mod3;
  dbModule* parent_mod;
  dbModInst* i1;
  dbModInst* i2;
  dbModInst* i3;
  dbInst* inst1;
  dbInst* inst2;
  dbInst* inst3;
};

TEST_F(DetailedFixture, test_destroy)
{
  EXPECT_EQ(block->getModInsts().size(), 3);

  // We now require that the module instance be deleted
  dbModInst::destroy(i1);
  dbModule::destroy(master_mod1);
  EXPECT_EQ(parent_mod->findModInst("i1"), nullptr);

  EXPECT_EQ(block->getModInsts().size(), 2);
  dbModInst::destroy(i2);
  dbModule::destroy(master_mod2);

  EXPECT_EQ(parent_mod->findModInst("i2"), nullptr);
  EXPECT_EQ(block->getModInsts().size(), 1);

  dbModule::destroy(parent_mod);
  EXPECT_EQ(block->findModule("parent_mod"), nullptr);
  EXPECT_EQ(block->getModInsts().size(), 0);
}

TEST_F(DetailedFixture, test_iterators)
{
  int i;
  dbSet<dbModInst> children = parent_mod->getChildren();
  dbSet<dbModInst>::iterator modinst_itr;
  EXPECT_EQ(children.size(), 3);
  EXPECT_TRUE(children.reversible());
  for (int j = 0; j < 2; j++) {
    if (j == 1) {
      children.reverse();
    }
    for (modinst_itr = children.begin(), i = j ? 1 : 3;
         modinst_itr != children.end();
         ++modinst_itr, i = i + (j ? 1 : -1)) {
      switch (i) {
        case 1:
          EXPECT_EQ(*modinst_itr, i1);
          break;
        case 2:
          EXPECT_EQ(*modinst_itr, i2);
          break;
        case 3:
          EXPECT_EQ(*modinst_itr, i3);
          break;
        default:
          FAIL();
          break;
      }
    }
  }

  dbSet<dbInst> insts = parent_mod->getInsts();
  dbSet<dbInst>::iterator inst_itr;
  EXPECT_EQ(insts.size(), 3);
  EXPECT_TRUE(insts.reversible());
  for (int j = 0; j < 2; j++) {
    if (j == 1) {
      insts.reverse();
    }
    for (inst_itr = insts.begin(), i = j ? 1 : 3; inst_itr != insts.end();
         ++inst_itr, i = i + (j ? 1 : -1)) {
      switch (i) {
        case 1:
          EXPECT_EQ(*inst_itr, inst1);
          break;
        case 2:
          EXPECT_EQ(*inst_itr, inst2);
          break;
        case 3:
          EXPECT_EQ(*inst_itr, inst3);
          break;
        default:
          FAIL();
          break;
      }
    }
  }
}

struct HierarchyFixture : public SimpleDbFixture
{
 protected:
  HierarchyFixture()
  {
    createSimpleDB();
    block = db_->getChip()->getBlock();
    lib = db_->findLib("lib1");

    odb::dbDatabase::beginEco(block);

    // Top level object
    parent_mod = dbModule::create(block, "parent_mod");
    // Top level ports
    parent_modbterm_ip1 = dbModBTerm::create(parent_mod, "ip1");
    parent_modbterm_ip2 = dbModBTerm::create(parent_mod, "ip2");
    parent_modbterm_ip3 = dbModBTerm::create(parent_mod, "ip3");
    parent_modbterm_ip4 = dbModBTerm::create(parent_mod, "ip4");
    parent_modbterm_op1 = dbModBTerm::create(parent_mod, "op1");
    // Top level nets
    mod_net_ip1 = dbModNet::create(parent_mod, "ip1");
    mod_net_ip2 = dbModNet::create(parent_mod, "ip2");
    mod_net_ip3 = dbModNet::create(parent_mod, "ip3");
    mod_net_ip4 = dbModNet::create(parent_mod, "ip4");
    mod_net_int1 = dbModNet::create(parent_mod, "int1");
    mod_net_int2 = dbModNet::create(parent_mod, "int2");
    mod_net_op1 = dbModNet::create(parent_mod, "op1");

    parent_modbterm_ip1->connect(mod_net_ip1);
    parent_modbterm_ip2->connect(mod_net_ip2);
    parent_modbterm_ip3->connect(mod_net_ip3);
    parent_modbterm_ip4->connect(mod_net_ip4);
    parent_modbterm_op1->connect(mod_net_op1);

    // child instances
    master_mod1 = dbModule::create(block, "master_mod1");
    master_mod2 = dbModule::create(block, "master_mod2");
    master_mod3 = dbModule::create(block, "master_mod3");

    i1 = dbModInst::create(parent_mod, master_mod1, "i1");
    mod_i1_a1 = dbModITerm::create(i1, "a1");
    mod_i1_a2 = dbModITerm::create(i1, "a2");
    mod_i1_z = dbModITerm::create(i1, "z");

    // hook up i1
    mod_i1_a1->connect(mod_net_ip1);
    mod_i1_a2->connect(mod_net_ip2);
    mod_i1_z->connect(mod_net_int1);

    i2 = dbModInst::create(parent_mod, master_mod2, "i2");
    mod_i2_a1 = dbModITerm::create(i2, "a1");
    mod_i2_a2 = dbModITerm::create(i2, "a2");
    mod_i2_z = dbModITerm::create(i2, "z");

    // hook up i2
    mod_i2_a1->connect(mod_net_ip3);
    mod_i2_a2->connect(mod_net_ip4);
    mod_i2_z->connect(mod_net_int2);

    i3 = dbModInst::create(parent_mod, master_mod3, "i3");
    mod_i3_a1 = dbModITerm::create(i3, "a1");
    mod_i3_a2 = dbModITerm::create(i3, "a2");
    mod_i3_z = dbModITerm::create(i3, "z");

    // hook up i3
    mod_i3_a1->connect(mod_net_int1);
    mod_i3_a2->connect(mod_net_int2);
    mod_i3_z->connect(mod_net_op1);

    inst1 = dbInst::create(block, lib->findMaster("and2"), "inst1");
    inst2 = dbInst::create(block, lib->findMaster("and2"), "inst2");
    inst3 = dbInst::create(block, lib->findMaster("and2"), "inst4");

    parent_mod->addInst(inst1);
    parent_mod->addInst(inst2);
    parent_mod->addInst(inst3);
    std::stringstream str_str;
    DbStrDebugHierarchy(block, str_str);
    unsigned signature = 0;
    const std::string str = str_str.str();
    for (const char* p = str.c_str(); p && *p != '\0'; p++) {
      signature += ((*p) * 5);
    }
    (void) signature;
  }

  dbLib* lib;
  dbBlock* block;

  // 2 and gates -> and gate -> op1
  dbModBTerm* parent_modbterm_ip1;
  dbModBTerm* parent_modbterm_ip2;
  dbModBTerm* parent_modbterm_ip3;
  dbModBTerm* parent_modbterm_ip4;
  dbModBTerm* parent_modbterm_op1;

  dbModITerm* mod_i1_a1;
  dbModITerm* mod_i1_a2;
  dbModITerm* mod_i1_z;

  dbModITerm* mod_i2_a1;
  dbModITerm* mod_i2_a2;
  dbModITerm* mod_i2_z;

  dbModITerm* mod_i3_a1;
  dbModITerm* mod_i3_a2;
  dbModITerm* mod_i3_z;

  dbModNet* mod_net_ip1;
  dbModNet* mod_net_ip2;
  dbModNet* mod_net_ip3;
  dbModNet* mod_net_ip4;
  dbModNet* mod_net_int1;
  dbModNet* mod_net_int2;
  dbModNet* mod_net_op1;

  dbModule* master_mod1;
  dbModule* master_mod2;
  dbModule* master_mod3;
  dbModule* parent_mod;

  dbModInst* i1;
  dbModInst* i2;
  dbModInst* i3;

  dbInst* inst1;
  dbInst* inst2;
  dbInst* inst3;
};

TEST_F(HierarchyFixture, test_hierarchy)
{
  dbSet<dbModNet> parent_modnets = parent_mod->getModNets();
  EXPECT_EQ(parent_modnets.size(), 7);
  dbSet<dbModBTerm> parent_modbterms = parent_mod->getModBTerms();
  EXPECT_EQ(parent_modbterms.size(), 5);
  dbSet<dbModITerm> i1_moditerms = i1->getModITerms();
  EXPECT_EQ(i1_moditerms.size(), 3);
  dbSet<dbModITerm> i2_moditerms = i2->getModITerms();
  EXPECT_EQ(i2_moditerms.size(), 3);
  dbSet<dbModITerm> i3_moditerms = i3->getModITerms();
  EXPECT_EQ(i3_moditerms.size(), 3);

  int i;
  dbSet<dbModInst> children = parent_mod->getChildren();
  dbSet<dbModInst>::iterator modinst_itr;
  EXPECT_EQ(children.size(), 3);
  EXPECT_TRUE(children.reversible());
  for (int j = 0; j < 2; j++) {
    if (j == 1) {
      children.reverse();
    }
    for (modinst_itr = children.begin(), i = j ? 1 : 3;
         modinst_itr != children.end();
         ++modinst_itr, i = i + (j ? 1 : -1)) {
      switch (i) {
        case 1:
          EXPECT_EQ(*modinst_itr, i1);
          break;
        case 2:
          EXPECT_EQ(*modinst_itr, i2);
          break;
        case 3:
          EXPECT_EQ(*modinst_itr, i3);
          break;
        default:
          FAIL();
          break;
      }
    }
  }

  dbSet<dbInst> insts = parent_mod->getInsts();
  dbSet<dbInst>::iterator inst_itr;
  EXPECT_EQ(insts.size(), 3);
  EXPECT_TRUE(insts.reversible());
  for (int j = 0; j < 2; j++) {
    if (j == 1) {
      insts.reverse();
    }
    for (inst_itr = insts.begin(), i = j ? 1 : 3; inst_itr != insts.end();
         ++inst_itr, i = i + (j ? 1 : -1)) {
      switch (i) {
        case 1:
          EXPECT_EQ(*inst_itr, inst1);
          break;
        case 2:
          EXPECT_EQ(*inst_itr, inst2);
          break;
        case 3:
          EXPECT_EQ(*inst_itr, inst3);
          break;
        default:
          FAIL();
          break;
      }
    }
  }
}

/*
Test the hierarchical journalling
*/

TEST_F(HierarchyFixture, test_hierarchy_journalling)
{
  // undo the construction
  odb::dbDatabase::undoEco(block);
  // sanity check nothing left.
  dbSet<dbModNet> parent_modnets = parent_mod->getModNets();
  EXPECT_EQ(parent_modnets.size(), 0);
  dbSet<dbModBTerm> parent_modbterms = parent_mod->getModBTerms();
  EXPECT_EQ(parent_modbterms.size(), 0);
  dbSet<dbModITerm> i1_moditerms = i1->getModITerms();
  EXPECT_EQ(i1_moditerms.size(), 0);
  dbSet<dbModITerm> i2_moditerms = i2->getModITerms();
  EXPECT_EQ(i2_moditerms.size(), 0);
  dbSet<dbModITerm> i3_moditerms = i3->getModITerms();
  EXPECT_EQ(i3_moditerms.size(), 0);
}

}  // namespace
}  // namespace odb
