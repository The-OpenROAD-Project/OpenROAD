#include <cstdint>
#include <functional>
#include <string>
#include <vector>

#include "gtest/gtest.h"
#include "odb/db.h"
#include "odb/dbBlockCallBackObj.h"
#include "odb/dbTypes.h"
#include "odb/geom.h"
#include "openroad/odb/test/cpp/helper/helper.h"
#include "utl/Logger.h"

namespace odb {
namespace {

class JournalFixture : public SimpleDbFixture
{
 protected:
  JournalFixture()
  {
    // Tag each journal value with its type so a writer/reader mismatch fails.
    getLogger()->setDebugLevel(utl::ODB, "journal_check", 1);
    createSimpleDB();
    block = db_->getChip()->getBlock();
    lib = db_->findLib("lib1");
    and2 = lib->findMaster("and2");
    or2 = lib->findMaster("or2");
  }
  void in_eco(const std::function<void(void)>& func)
  {
    dbDatabase::beginEco(block);
    func();
    dbDatabase::undoEco(block);
  }
  dbLib* lib;
  dbBlock* block;
  dbMaster* and2;
  dbMaster* or2;
};

// Records the transform an observer sees on each move callback, as
// "<pre|post> <orient> <x> <y>".
class MoveRecorder : public dbBlockCallBackObj
{
 public:
  void inDbPreMoveInst(dbInst* inst) override { record("pre", inst); }
  void inDbPostMoveInst(dbInst* inst) override { record("post", inst); }

  std::vector<std::string> events;

 private:
  void record(const std::string& when, dbInst* inst)
  {
    const Point origin = inst->getOrigin();
    events.push_back(when + " " + inst->getOrient().getString() + " "
                     + std::to_string(origin.x()) + " "
                     + std::to_string(origin.y()));
  }
};

TEST_F(JournalFixture, test_undo_inst_create)
{
  in_eco([&]() { dbInst::create(block, and2, "a"); });
  EXPECT_EQ(block->findInst("a"), nullptr);
}

TEST_F(JournalFixture, test_undo_inst_destroy)
{
  auto module = dbModule::create(block, "m");
  auto inst = dbInst::create(block, and2, "a", false, module);
  inst->setOrigin(100, 200);
  // Ensure non-default values are restored
  inst->setPlacementStatus(dbPlacementStatus::PLACED);
  auto group = dbGroup::create(block, "g");
  group->addInst(inst);
  auto region = dbRegion::create(block, "r");
  region->addInst(inst);

  in_eco([&]() { dbInst::destroy(inst); });

  EXPECT_EQ(block->findInst("a"), inst);
  EXPECT_EQ(inst->getPlacementStatus(), dbPlacementStatus::PLACED);
  EXPECT_EQ(inst->getGroup(), group);
  EXPECT_EQ(inst->getModule(), module);
  EXPECT_EQ(inst->getRegion(), region);
  EXPECT_EQ(inst->getLocation(), Point(100, 200));
}

TEST_F(JournalFixture, test_undo_mod_inst_destroy)
{
  auto flat_net = dbNet::create(block, "n");
  // Make module and contents
  auto module = dbModule::create(block, "test");
  auto mod_net = dbModNet::create(module, "lower_net");
  auto mod_bterm = dbModBTerm::create(module, "bterm");
  mod_bterm->connect(mod_net);
  auto leaf_inst = dbInst::create(block, and2, "i1", false, module);
  auto iterm = leaf_inst->findITerm("b");
  iterm->connect(flat_net, mod_net);

  // Instantiate the module and connect it
  auto top = block->getTopModule();
  dbModNet* top_net = dbModNet::create(top, "top_net");
  auto inst = dbModInst::create(top, module, "mod_inst");
  auto mod_iterm = dbModITerm::create(inst, "b", mod_bterm);
  mod_iterm->connect(top_net);

  auto group = dbGroup::create(block, "g");
  group->addModInst(inst);

  in_eco([&]() {
    dbModInst::destroy(inst);
    EXPECT_EQ(block->getModInsts().size(), 0);
  });

  EXPECT_EQ(block->findModInst("mod_inst"), inst);
  EXPECT_EQ(inst->getGroup(), group);
  EXPECT_EQ(inst->getParent(), top);
  EXPECT_EQ(inst->getMaster(), module);
  EXPECT_EQ(inst->getModITerms().size(), 1);
  EXPECT_EQ(*inst->getModITerms().begin(), mod_iterm);
  EXPECT_EQ(mod_iterm->getModNet(), top_net);
  EXPECT_EQ(block->getInsts().size(), 1);
  EXPECT_EQ(*block->getInsts().begin(), leaf_inst);
  EXPECT_EQ(block->getModInsts().size(), 1);
  EXPECT_EQ(*block->getModInsts().begin(), inst);
}

TEST_F(JournalFixture, test_undo_net_create)
{
  in_eco([&]() {
    auto net = dbNet::create(block, "n");
    net->setSigType(dbSigType::SIGNAL);
  });
  EXPECT_EQ(block->findNet("n"), nullptr);
}

TEST_F(JournalFixture, test_undo_net_destroy)
{
  auto net = dbNet::create(block, "n");
  // Ensure non-default values are restored
  net->setSourceType(dbSourceType::TIMING);
  auto ndr = dbTechNonDefaultRule::create(block, "ndr");
  net->setNonDefaultRule(ndr);

  in_eco([&]() { dbNet::destroy(net); });

  EXPECT_EQ(block->findNet("n"), net);
  EXPECT_EQ(net->getSourceType(), dbSourceType::TIMING);
  EXPECT_EQ(net->getNonDefaultRule(), ndr);
}

TEST_F(JournalFixture, test_undo_net_destroy_guides)
{
  // Ensure guides are restored on undo of dbNet destroy
  auto net = dbNet::create(block, "n");
  auto l1 = db_->getTech()->findLayer("L1");
  const Rect box{0, 0, 100, 100};
  dbGuide::create(net, l1, l1, box, false);

  in_eco([&]() { dbNet::destroy(net); });

  EXPECT_EQ(net->getGuides().size(), 1);
  const auto guide = *net->getGuides().begin();
  EXPECT_EQ(guide->getLayer(), l1);
  EXPECT_EQ(guide->getBox(), box);
  EXPECT_EQ(guide->getViaLayer(), l1);
}

TEST_F(JournalFixture, test_undo_guide_create)
{
  auto net = dbNet::create(block, "n");
  auto l1 = db_->getTech()->findLayer("L1");
  const Rect box{0, 0, 100, 100};

  in_eco([&]() { dbGuide::create(net, l1, l1, box, false); });

  EXPECT_EQ(net->getGuides().size(), 0);
}

TEST_F(JournalFixture, test_undo_inst_swap)
{
  auto inst = dbInst::create(block, and2, "a");
  in_eco([&]() { inst->swapMaster(or2); });
  EXPECT_EQ(inst->getMaster(), and2);
}

TEST_F(JournalFixture, test_undo_inst_swap_restores_access_points)
{
  dbMPin* pin = dbMPin::create(and2->findMTerm("a"));
  dbAccessPoint* ap = dbAccessPoint::create(block, pin, 0);
  auto inst = dbInst::create(block, and2, "i1");
  dbITerm* iterm = inst->findITerm("a");
  inst->setPinAccessIdx(0);
  iterm->setAccessPoint(pin, ap);

  in_eco([&]() { inst->swapMaster(or2); });

  EXPECT_EQ(inst->getMaster(), and2);
  EXPECT_EQ(inst->getPinAccessIdx(), 0);
  const std::vector<dbAccessPoint*> aps
      = inst->findITerm("a")->getPrefAccessPoints();
  ASSERT_EQ(aps.size(), 1);
  EXPECT_EQ(aps[0], ap);
}

TEST_F(JournalFixture, test_undo_inst_destroy_restores_access_points)
{
  dbMPin* pin = dbMPin::create(and2->findMTerm("a"));
  dbAccessPoint* ap = dbAccessPoint::create(block, pin, 0);
  auto inst = dbInst::create(block, and2, "i1");
  inst->setPinAccessIdx(0);
  inst->findITerm("a")->setAccessPoint(pin, ap);

  in_eco([&]() { dbInst::destroy(inst); });

  dbInst* restored = block->findInst("i1");
  ASSERT_NE(restored, nullptr);
  EXPECT_EQ(restored->getPinAccessIdx(), 0);
  const std::vector<dbAccessPoint*> aps
      = restored->findITerm("a")->getPrefAccessPoints();
  ASSERT_EQ(aps.size(), 1);
  EXPECT_EQ(aps[0], ap);
}

TEST_F(JournalFixture, test_undo_inst_swap_skips_stale_access_points)
{
  dbMPin* pin_a = dbMPin::create(and2->findMTerm("a"));
  dbMPin* pin_b = dbMPin::create(and2->findMTerm("b"));
  dbAccessPoint* ap = dbAccessPoint::create(block, pin_a, 0);
  auto inst = dbInst::create(block, and2, "i1");
  inst->setPinAccessIdx(0);
  inst->findITerm("a")->setAccessPoint(pin_a, ap);

  // Regenerating pin access while the swap is pending can free the access
  // point and reuse its id for another pin.
  in_eco([&]() {
    inst->swapMaster(or2);
    dbAccessPoint::destroy(ap);
    dbAccessPoint::create(block, pin_b, 0);
  });

  EXPECT_EQ(inst->getMaster(), and2);
  EXPECT_EQ(inst->getPinAccessIdx(), static_cast<uint32_t>(-1));
  EXPECT_TRUE(inst->findITerm("a")->getPrefAccessPoints().empty());
}

TEST_F(JournalFixture, test_undo_inst_place)
{
  auto inst = dbInst::create(block, and2, "a");
  in_eco([&]() { inst->setPlacementStatus(dbPlacementStatus::PLACED); });
  EXPECT_EQ(inst->getPlacementStatus(), dbPlacementStatus::NONE);
}

TEST_F(JournalFixture, test_undo_inst_move)
{
  auto inst = dbInst::create(block, and2, "a");
  inst->setPlacementStatus(dbPlacementStatus::PLACED);
  const Point point(1000, 2000);
  inst->setLocation(point.x(), point.y());
  auto bbox = inst->getBBox()->getBox();

  in_eco([&]() { inst->setLocation(3000, 4000); });

  EXPECT_EQ(inst->getLocation(), point);
  EXPECT_EQ(inst->getBBox()->getBox(), bbox);
}

TEST_F(JournalFixture, test_undo_inst_flip)
{
  auto inst = dbInst::create(block, and2, "a");
  inst->setPlacementStatus(dbPlacementStatus::PLACED);
  const Point point(1000, 2000);
  inst->setLocation(point.x(), point.y());
  const auto bbox = inst->getBBox()->getBox();

  in_eco([&]() { inst->setOrient(dbOrientType::MX); });

  EXPECT_EQ(inst->getLocation(), point);
  EXPECT_EQ(inst->getBBox()->getBox(), bbox);
}

// Undoing a flip moves the instance's shapes, so observers that index them
// by transform must be told, as they are for the flip itself.
TEST_F(JournalFixture, test_undo_inst_flip_notifies_move)
{
  auto inst = dbInst::create(block, and2, "a");
  inst->setPlacementStatus(dbPlacementStatus::PLACED);
  inst->setOrigin(1000, 2000);
  MoveRecorder recorder;
  recorder.addOwner(block);

  in_eco([&]() { inst->setOrient(dbOrientType::MX); });

  const std::vector<std::string> expected = {
      "pre R0 1000 2000",   // flip
      "post MX 1000 2000",  // flip
      "pre MX 1000 2000",   // undo flip
      "post R0 1000 2000",  // undo flip
  };
  EXPECT_EQ(recorder.events, expected);
}

// Detailed placement flips a cell and then moves it. Every pre-move
// callback must see the transform of the previous post-move callback, or an
// observer removing the old shapes misses the ones it added.
TEST_F(JournalFixture, test_undo_inst_flip_and_move_notifies_move)
{
  auto inst = dbInst::create(block, and2, "a");
  inst->setPlacementStatus(dbPlacementStatus::PLACED);
  inst->setOrigin(1000, 2000);
  MoveRecorder recorder;
  recorder.addOwner(block);

  in_eco([&]() {
    inst->setOrient(dbOrientType::MX);
    inst->setOrigin(3000, 4000);
  });

  const std::vector<std::string> expected = {
      "pre R0 1000 2000",   // flip
      "post MX 1000 2000",  // flip
      "pre MX 1000 2000",   // move
      "post MX 3000 4000",  // move
      "pre MX 3000 4000",   // undo move
      "post MX 1000 2000",  // undo move
      "pre MX 1000 2000",   // undo flip
      "post R0 1000 2000",  // undo flip
  };
  EXPECT_EQ(recorder.events, expected);
}

// Changing only the placement status leaves the shapes in place.
TEST_F(JournalFixture, test_undo_inst_place_does_not_notify_move)
{
  auto inst = dbInst::create(block, and2, "a");
  MoveRecorder recorder;
  recorder.addOwner(block);

  in_eco([&]() { inst->setPlacementStatus(dbPlacementStatus::PLACED); });

  EXPECT_TRUE(recorder.events.empty());
}

// Replaying an ECO that flips an instance notifies observers like the flip.
TEST_F(JournalFixture, test_redo_inst_flip_notifies_move)
{
  auto inst = dbInst::create(block, and2, "a");
  inst->setPlacementStatus(dbPlacementStatus::PLACED);
  inst->setOrigin(1000, 2000);
  const std::string eco_file = testing::TempDir() + "/redo_inst_flip.eco";
  dbDatabase::beginEco(block);
  inst->setOrient(dbOrientType::MX);
  dbDatabase::writeEco(block, eco_file.c_str());
  dbDatabase::undoEco(block);
  MoveRecorder recorder;
  recorder.addOwner(block);

  dbDatabase::readEco(block, eco_file.c_str());

  EXPECT_EQ(inst->getOrient(), dbOrientType::MX);
  const std::vector<std::string> expected = {
      "pre R0 1000 2000",
      "post MX 1000 2000",
  };
  EXPECT_EQ(recorder.events, expected);
}

TEST_F(JournalFixture, test_undo_bterm_connect)
{
  auto net1 = dbNet::create(block, "n1");
  auto net2 = dbNet::create(block, "n2");
  auto bterm = dbBTerm::create(net1, "b");
  in_eco([&]() { bterm->connect(net2); });
  EXPECT_EQ(bterm->getNet(), net1);
}

TEST_F(JournalFixture, test_undo_bterm_disconnect)
{
  auto net = dbNet::create(block, "n");
  auto bterm = dbBTerm::create(net, "b");
  in_eco([&]() { bterm->disconnect(); });
  EXPECT_EQ(bterm->getNet(), net);
}

TEST_F(JournalFixture, test_undo_iterm_connect)
{
  auto inst = dbInst::create(block, and2, "a");
  auto net1 = dbNet::create(block, "n1");
  auto net2 = dbNet::create(block, "n2");
  auto iterm = inst->findITerm("b");
  iterm->connect(net1);
  in_eco([&]() { iterm->connect(net2); });
  EXPECT_EQ(iterm->getNet(), net1);
}

TEST_F(JournalFixture, test_undo_iterm_disconnect)
{
  auto inst = dbInst::create(block, and2, "a");
  auto net = dbNet::create(block, "n");
  auto iterm = inst->findITerm("b");
  iterm->connect(net);
  in_eco([&]() { iterm->disconnect(); });
  EXPECT_EQ(iterm->getNet(), net);
}

TEST_F(JournalFixture, RenameNet)
{
  dbNet* net = dbNet::create(block, "original_net_name");
  ASSERT_NE(net, nullptr);
  EXPECT_EQ(net->getName(), "original_net_name");

  in_eco([&]() {
    net->rename("new_net_name");
    EXPECT_EQ(net->getName(), "new_net_name");
  });

  EXPECT_EQ(net->getName(), "original_net_name");

  dbNet::destroy(net);
}

TEST_F(JournalFixture, RenameInst)
{
  dbMaster* master = lib->findMaster("and2");
  ASSERT_NE(master, nullptr);
  dbInst* inst = dbInst::create(block, master, "original_inst_name");
  ASSERT_NE(inst, nullptr);
  EXPECT_EQ(inst->getName(), "original_inst_name");

  in_eco([&]() {
    inst->rename("new_inst_name");
    EXPECT_EQ(inst->getName(), "new_inst_name");
  });

  EXPECT_EQ(inst->getName(), "original_inst_name");

  dbInst::destroy(inst);
}

TEST_F(JournalFixture, RenameModNet)
{
  dbModule* module = dbModule::create(block, "original_module_name");
  ASSERT_NE(module, nullptr);

  dbModNet* mod_net = dbModNet::create(module, "original_mod_net_name");
  ASSERT_NE(mod_net, nullptr);
  EXPECT_EQ(mod_net->getName(), "original_mod_net_name");

  in_eco([&]() {
    mod_net->rename("new_mod_net_name");
    EXPECT_EQ(mod_net->getName(), "new_mod_net_name");
  });

  EXPECT_EQ(mod_net->getName(), "original_mod_net_name");

  dbModNet::destroy(mod_net);
  dbModule::destroy(module);
}

TEST_F(JournalFixture, NestedUndoThenEditIsUndoneByOuter)
{
  dbInst::create(block, and2, "a");

  dbDatabase::beginEco(block);  // outer
  dbDatabase::beginEco(block);  // inner
  dbInst::destroy(block->findInst("a"));
  dbDatabase::undoEco(block);  // inner undo recreates "a"
  ASSERT_NE(block->findInst("a"), nullptr);

  // The outer ECO must record edits made after the inner one ends.
  dbInst::destroy(block->findInst("a"));
  dbInst::create(block, or2, "b");
  EXPECT_FALSE(dbDatabase::ecoEmpty(block));
  dbDatabase::undoEco(block);  // outer undo

  EXPECT_NE(block->findInst("a"), nullptr);
  EXPECT_EQ(block->findInst("b"), nullptr);
  EXPECT_TRUE(dbDatabase::ecoStackEmpty(block));
}

TEST_F(JournalFixture, NestedCommitThenEditIsUndoneByOuter)
{
  dbDatabase::beginEco(block);  // outer
  dbDatabase::beginEco(block);  // inner
  dbInst::create(block, and2, "a");
  dbDatabase::commitEco(block);  // inner merges into outer

  dbInst::create(block, or2, "b");
  dbDatabase::undoEco(block);  // outer undo

  EXPECT_EQ(block->findInst("a"), nullptr);
  EXPECT_EQ(block->findInst("b"), nullptr);
  EXPECT_TRUE(dbDatabase::ecoStackEmpty(block));
}

TEST_F(JournalFixture, EndedEcoStaysStoppedAfterNestedCommit)
{
  dbDatabase::beginEco(block);
  dbDatabase::endEco(block);  // stop recording the first ECO
  dbDatabase::beginEco(block);
  dbInst::create(block, and2, "a");
  dbDatabase::commitEco(block);  // merges into the stopped ECO

  // The stopped ECO does not resume recording.
  EXPECT_FALSE(dbDatabase::ecoStackEmpty(block));
  dbInst::create(block, or2, "b");
  dbDatabase::undoEco(block);

  EXPECT_EQ(block->findInst("a"), nullptr);
  EXPECT_NE(block->findInst("b"), nullptr);
  EXPECT_TRUE(dbDatabase::ecoStackEmpty(block));
}

TEST_F(JournalFixture, test_undo_redo_net_non_default_rule)
{
  auto net = dbNet::create(block, "n");
  auto rule = dbTechNonDefaultRule::create(block, "ndr");
  const std::string eco_file = testing::TempDir() + "/net_ndr.eco";
  dbDatabase::beginEco(block);
  net->setNonDefaultRule(rule);
  dbDatabase::writeEco(block, eco_file.c_str());
  dbDatabase::undoEco(block);
  EXPECT_EQ(net->getNonDefaultRule(), nullptr);

  dbDatabase::readEco(block, eco_file.c_str());
  EXPECT_EQ(net->getNonDefaultRule(), rule);

  // Clearing the rule journals a null rule.
  in_eco([&]() { net->setNonDefaultRule(nullptr); });
  EXPECT_EQ(net->getNonDefaultRule(), rule);
}

// A net with parasitics stored for two corners. Ground caps live either on
// foreign cap nodes (as read from SPEF) or on the rsegs (as extracted), never
// both: the two share c_val_tbl_ slots indexed by their own ids.
class ParasiticsJournalFixture : public JournalFixture
{
 protected:
  ParasiticsJournalFixture() : ParasiticsJournalFixture(/*rseg_caps=*/false) {}

  explicit ParasiticsJournalFixture(const bool rseg_caps)
      : rseg_caps_(rseg_caps)
  {
    block->setCornerCount(2, 2, "c1 c2");
    net = dbNet::create(block, "pn");
    node1 = dbCapNode::create(net, 1, /*foreign=*/!rseg_caps);
    node2 = dbCapNode::create(net, 2, /*foreign=*/!rseg_caps);
    node3 = dbCapNode::create(net, 3, /*foreign=*/!rseg_caps);
    rseg1 = dbRSeg::create(net, 0, 0, 0, /*allocate_cap=*/rseg_caps);
    rseg2 = dbRSeg::create(net, 0, 0, 0, /*allocate_cap=*/rseg_caps);
    for (int corner = 0; corner < 2; corner++) {
      rseg1->setResistance(5.0 + corner, corner);
      rseg2->setResistance(9.0 + corner, corner);
      if (rseg_caps) {
        rseg1->setCapacitance(7.0 + corner, corner);
        rseg2->setCapacitance(11.0 + corner, corner);
      } else {
        node1->setCapacitance(1.0 + corner, corner);
        node2->setCapacitance(3.0 + corner, corner);
      }
    }
  }

  // Every parasitic value on the net, in a fixed order.
  std::vector<double> values() const
  {
    std::vector<double> result;
    for (int corner = 0; corner < 2; corner++) {
      for (dbCapNode* node : {node1, node2, node3}) {
        result.push_back(node->getCapacitance(corner));
      }
      for (dbRSeg* rseg : {rseg1, rseg2}) {
        result.push_back(rseg->getResistance(corner));
        if (rseg_caps_) {
          result.push_back(rseg->getGroundCapacitance(corner));
        }
      }
      for (dbCCSeg* seg : block->getCCSegs()) {
        result.push_back(seg->getCapacitance(corner));
      }
    }
    return result;
  }

  // The cc segs on node, in list order.
  static std::vector<dbCCSeg*> ccSegs(dbCapNode* node)
  {
    std::vector<dbCCSeg*> result;
    for (dbCCSeg* seg : node->getCCSegs()) {
      result.push_back(seg);
    }
    return result;
  }

  // Records func in an ECO and checks that undo restores every value and
  // that replaying the ECO gives the values func produced.
  void checkUndoRedo(const std::function<void(void)>& func)
  {
    const std::vector<double> before = values();
    const std::string eco_file = testing::TempDir() + "/parasitics.eco";
    dbDatabase::beginEco(block);
    func();
    const std::vector<double> after = values();
    dbDatabase::writeEco(block, eco_file.c_str());
    dbDatabase::undoEco(block);
    EXPECT_EQ(values(), before);

    dbDatabase::readEco(block, eco_file.c_str());
    EXPECT_EQ(values(), after);
  }

  dbNet* net;
  dbCapNode* node1;
  dbCapNode* node2;
  dbCapNode* node3;
  dbRSeg* rseg1;
  dbRSeg* rseg2;

 private:
  const bool rseg_caps_;
};

// Ground caps stored on the rsegs, as extraction does.
class RSegCapJournalFixture : public ParasiticsJournalFixture
{
 protected:
  RSegCapJournalFixture() : ParasiticsJournalFixture(/*rseg_caps=*/true) {}
};

TEST_F(RSegCapJournalFixture, test_undo_redo_rseg_values)
{
  checkUndoRedo([&]() {
    rseg1->setResistance(20.0, 1);
    rseg1->adjustResistance(2.0, 0);
    rseg1->setCapacitance(21.0, 0);
    rseg1->adjustCapacitance(3.0, 1);
    rseg2->addRSegResistance(rseg1);
    rseg2->addRSegCapacitance(rseg1);
  });
}

TEST_F(RSegCapJournalFixture, test_undo_rseg_coords_and_update_cap)
{
  rseg1->setCoords(10, 20);
  rseg1->setCapacitance(0.0, 0);
  EXPECT_FALSE(rseg1->updatedCap());
  in_eco([&]() {
    rseg1->setCoords(30, 40);
    rseg1->setCapacitance(5.0, 0);
    EXPECT_TRUE(rseg1->updatedCap());
  });
  int x;
  int y;
  rseg1->getCoords(x, y);
  EXPECT_EQ(x, 10);
  EXPECT_EQ(y, 20);
  EXPECT_FALSE(rseg1->updatedCap());
}

TEST_F(ParasiticsJournalFixture, test_undo_redo_cap_node_values)
{
  checkUndoRedo([&]() {
    node1->setCapacitance(30.0, 1);
    node1->addCapacitance(1.5, 0);
    node2->adjustCapacitance(2.0, 1);
    node3->addCapnCapacitance(node2);
  });
}

TEST_F(ParasiticsJournalFixture, test_undo_redo_cc_seg_values)
{
  dbCCSeg* seg1 = dbCCSeg::create(node1, node2);
  dbCCSeg* seg2 = dbCCSeg::create(node1, node3);
  for (int corner = 0; corner < 2; corner++) {
    seg1->setCapacitance(0.5 + corner, corner);
    seg2->setCapacitance(1.5 + corner, corner);
  }
  checkUndoRedo([&]() {
    seg1->setCapacitance(40.0, 0);
    seg1->addCapacitance(1.0, 1);
    seg2->adjustCapacitance(2.0, 1);
    double caps[2] = {41.0, 42.0};
    seg2->setAllCcCap(caps);
    seg1->addCcCapacitance(seg2);
  });
}

TEST_F(ParasiticsJournalFixture, test_undo_cc_seg_list_edits)
{
  dbCCSeg* seg1 = dbCCSeg::create(node1, node2);
  dbCCSeg* seg2 = dbCCSeg::create(node1, node3);
  dbCCSeg* seg3 = dbCCSeg::create(node1, node2);
  const std::vector<dbCCSeg*> node1_segs = ccSegs(node1);
  const std::vector<dbCCSeg*> node2_segs = ccSegs(node2);
  const std::vector<dbCCSeg*> node3_segs = ccSegs(node3);
  ASSERT_EQ(node1_segs.size(), 3);

  in_eco([&]() {
    // seg2 sits in the middle of node1's list.
    seg2->unLink_cc_seg(node1);
    seg3->swapCapnode(node2, node3);
    dbCCSeg::disconnect(seg1);
    dbCCSeg::connect(seg1);
  });

  EXPECT_EQ(ccSegs(node1), node1_segs);
  EXPECT_EQ(ccSegs(node2), node2_segs);
  EXPECT_EQ(ccSegs(node3), node3_segs);
  EXPECT_EQ(seg3->getTargetCapNode(), node2);
}

TEST_F(ParasiticsJournalFixture, test_undo_cc_seg_swap_onto_other_end)
{
  dbCCSeg* seg = dbCCSeg::create(node1, node2);
  const std::vector<dbCCSeg*> node1_segs = ccSegs(node1);
  const std::vector<dbCCSeg*> node2_segs = ccSegs(node2);

  // Both ends end up on node1, so undo can't tell which end changed.
  in_eco([&]() { seg->swapCapnode(node2, node1); });

  EXPECT_EQ(seg->getSourceCapNode(), node1);
  EXPECT_EQ(seg->getTargetCapNode(), node2);
  EXPECT_EQ(ccSegs(node1), node1_segs);
  EXPECT_EQ(ccSegs(node2), node2_segs);
}

TEST_F(ParasiticsJournalFixture, test_undo_parasitic_links_and_flags)
{
  dbNet* other_net = dbNet::create(block, "other");
  rseg1->setSourceNode(1);
  rseg1->setTargetNode(2);
  in_eco([&]() {
    rseg1->setSourceNode(3);
    rseg1->setTargetNode(4);
    node1->setBTermFlag();
    node1->setNode(7);
    node1->setNet(other_net->getId());
    node1->setNext(node2->getId());
  });
  EXPECT_EQ(rseg1->getSourceNode(), 1);
  EXPECT_EQ(rseg1->getTargetNode(), 2);
  EXPECT_FALSE(node1->isBTerm());
  EXPECT_EQ(node1->getNode(), 1);
  EXPECT_EQ(node1->getNet(), net);
}

}  // namespace
}  // namespace odb
