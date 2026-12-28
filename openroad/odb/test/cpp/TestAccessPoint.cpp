#include <cstdint>
#include <filesystem>
#include <fstream>
#include <ios>
#include <sstream>
#include <string>
#include <vector>

#include "gtest/gtest.h"
#include "odb/db.h"
#include "odb/dbTypes.h"
#include "openroad/odb/test/cpp/helper/helper.h"

namespace odb {
namespace {

TEST_F(SimpleDbFixture, test_default)
{
  createSimpleDB();
  auto block = db_->getChip()->getBlock();
  auto and2 = db_->findMaster("and2");
  auto term = and2->findMTerm("a");
  auto layer = db_->getTech()->findLayer("L1");
  auto pin = dbMPin::create(term);
  auto ap = dbAccessPoint::create(block, pin, 0);
  auto inst = dbInst::create(db_->getChip()->getBlock(), and2, "i1");
  auto iterm = inst->getITerm(term);
  ap->addSegment(Rect(10, 20, 30, 40), true, false);
  ap->setPoint(Point(10, 250));
  ap->setLayer(layer);
  ap->setHighType(dbAccessType::HalfGrid);
  ap->setAccess(true, dbDirection::DOWN);
  iterm->setAccessPoint(pin, ap);
  std::filesystem::create_directory("results");
  std::string path = "results/TestAccessPointDbRW";
  std::ofstream write;
  write.exceptions(std::ifstream::failbit | std::ifstream::badbit
                   | std::ios::eofbit);
  write.open(path, std::ios::binary);
  db_->write(write);

  dbDatabase* db2 = dbDatabase::create();
  std::ifstream read;
  read.exceptions(std::ifstream::failbit | std::ifstream::badbit
                  | std::ios::eofbit);
  read.open(path.c_str(), std::ios::binary);
  db2->read(read);
  auto aps = db2->getChip()
                 ->getBlock()
                 ->findInst("i1")
                 ->findITerm("a")
                 ->getPrefAccessPoints();
  EXPECT_EQ(aps.size(), 1);
  ap = aps[0];
  EXPECT_EQ(ap->getPoint().x(), 10);
  EXPECT_EQ(ap->getPoint().y(), 250);
  EXPECT_EQ(ap->getMPin()->getMTerm()->getName(), "a");
  EXPECT_EQ(ap->getLayer()->getName(), "L1");
  EXPECT_TRUE(ap->hasAccess());
  EXPECT_EQ(ap->getHighType(), dbAccessType::HalfGrid);
  EXPECT_TRUE(ap->hasAccess(dbDirection::DOWN));
  auto path_segs = ap->getSegments();
  EXPECT_EQ(path_segs.size(), 1);
  EXPECT_EQ(std::get<0>(path_segs[0]), Rect(10, 20, 30, 40));
  EXPECT_EQ(std::get<1>(path_segs[0]), true);
  EXPECT_EQ(std::get<2>(path_segs[0]), false);
  std::vector<dbDirection> dirs;
  ap->getAccesses(dirs);
  EXPECT_EQ(dirs.size(), 1);
  EXPECT_EQ(dirs[0], dbDirection::DOWN);
  odb::dbAccessPoint::destroy(ap);
  aps = db2->getChip()
            ->getBlock()
            ->findInst("i1")
            ->findITerm("a")
            ->getPrefAccessPoints();
  EXPECT_EQ(aps.size(), 0);
  dbDatabase::destroy(db2);
}

TEST_F(SimpleDbFixture, SwapMasterClearsAndInvalidatesAccessPoints)
{
  createSimpleDB();
  dbBlock* block = db_->getChip()->getBlock();
  dbLib* lib = db_->findLib("lib1");
  ASSERT_NE(lib, nullptr);
  dbMaster* old_master = db_->findMaster("and2");
  ASSERT_NE(old_master, nullptr);
  dbMaster* new_master
      = createMaster2X1(lib, "and2_x4", 2000, 1000, "a", "b", "o");
  ASSERT_NE(new_master, nullptr);
  dbMTerm* old_term = old_master->findMTerm("a");
  ASSERT_NE(old_term, nullptr);
  dbMTerm* new_term = new_master->findMTerm("a");
  ASSERT_NE(new_term, nullptr);

  // Create APs on both masters so a stale pin-access index would be visible.
  dbMPin* old_pin = dbMPin::create(old_term);
  ASSERT_NE(old_pin, nullptr);
  dbAccessPoint* old_ap = dbAccessPoint::create(block, old_pin, 0);
  ASSERT_NE(old_ap, nullptr);
  dbMPin* new_pin = dbMPin::create(new_term);
  ASSERT_NE(new_pin, nullptr);
  dbAccessPoint* new_ap = dbAccessPoint::create(block, new_pin, 0);
  ASSERT_NE(new_ap, nullptr);

  dbInst* inst = dbInst::create(block, old_master, "i1");
  ASSERT_NE(inst, nullptr);
  dbITerm* iterm = inst->getITerm(old_term);
  ASSERT_NE(iterm, nullptr);
  inst->setPinAccessIdx(0);
  iterm->setAccessPoint(old_pin, old_ap);
  ASSERT_EQ(iterm->getPrefAccessPoints().size(), 1);
  ASSERT_EQ(iterm->getAccessPoints().at(old_pin).size(), 1);

  ASSERT_TRUE(inst->swapMaster(new_master));
  dbITerm* swapped_iterm = inst->findITerm("a");
  ASSERT_NE(swapped_iterm, nullptr);

  EXPECT_EQ(inst->getPinAccessIdx(), static_cast<uint32_t>(-1));
  EXPECT_TRUE(swapped_iterm->getPrefAccessPoints().empty());
  EXPECT_TRUE(swapped_iterm->getAccessPoints().empty());
}

// Each instance terminal keeps its own preferred access points: setting,
// clearing and destroying them on one terminal leaves the others as they
// were, and a database read back has the same ones.
TEST_F(SimpleDbFixture, PrefAccessPointsPerITerm)
{
  createSimpleDB();
  dbBlock* block = db_->getChip()->getBlock();
  dbMaster* and2 = db_->findMaster("and2");
  dbMPin* pin_a = dbMPin::create(and2->findMTerm("a"));
  dbMPin* pin_b = dbMPin::create(and2->findMTerm("b"));
  dbAccessPoint* ap_a = dbAccessPoint::create(block, pin_a, 0);
  dbAccessPoint* ap_b = dbAccessPoint::create(block, pin_b, 0);
  dbInst* i1 = dbInst::create(block, and2, "i1");
  dbInst* i2 = dbInst::create(block, and2, "i2");
  dbInst* i3 = dbInst::create(block, and2, "i3");

  using Aps = std::vector<dbAccessPoint*>;
  auto aps = [](dbInst* inst, const char* term) {
    return inst->findITerm(term)->getPrefAccessPoints();
  };
  EXPECT_EQ(aps(i1, "a"), Aps{});

  i1->findITerm("a")->setAccessPoint(pin_a, ap_a);
  i2->findITerm("a")->setAccessPoint(pin_a, ap_a);
  i2->findITerm("b")->setAccessPoint(pin_b, ap_b);
  EXPECT_EQ(aps(i1, "a"), Aps{ap_a});
  EXPECT_EQ(aps(i2, "a"), Aps{ap_a});
  EXPECT_EQ(aps(i2, "b"), Aps{ap_b});
  EXPECT_EQ(aps(i3, "a"), Aps{});

  // Clearing one terminal leaves the others, and a terminal set afterwards
  // does not see what was cleared.
  i1->findITerm("a")->clearPrefAccessPoints();
  EXPECT_EQ(aps(i1, "a"), Aps{});
  i3->findITerm("b")->setAccessPoint(pin_b, ap_b);
  EXPECT_EQ(aps(i3, "b"), Aps{ap_b});
  EXPECT_EQ(aps(i3, "a"), Aps{});
  EXPECT_EQ(aps(i2, "a"), Aps{ap_a});
  EXPECT_EQ(aps(i2, "b"), Aps{ap_b});

  // Destroying an instance leaves the others.
  dbInst::destroy(i2);
  i1->findITerm("b")->setAccessPoint(pin_b, ap_b);
  EXPECT_EQ(aps(i1, "a"), Aps{});
  EXPECT_EQ(aps(i1, "b"), Aps{ap_b});
  EXPECT_EQ(aps(i3, "b"), Aps{ap_b});
  EXPECT_EQ(aps(i3, "a"), Aps{});

  // Read back, every terminal has the same access points.
  std::stringstream stream;
  db_->write(stream);
  dbDatabase* db2 = dbDatabase::create();
  db2->read(stream);
  dbBlock* block2 = db2->getChip()->getBlock();
  auto point = [](const Aps& aps) {
    std::vector<Point> points;
    for (dbAccessPoint* ap : aps) {
      points.push_back(ap->getPoint());
    }
    return points;
  };
  for (const char* inst : {"i1", "i3"}) {
    for (const char* term : {"a", "b"}) {
      EXPECT_EQ(point(aps(block2->findInst(inst), term)),
                point(aps(block->findInst(inst), term)))
          << inst << "/" << term;
    }
  }
  EXPECT_EQ(aps(block2->findInst("i1"), "b").size(), 1);

  // Destroying an access point removes it from every terminal that has it.
  dbAccessPoint* ap_b2 = aps(block2->findInst("i1"), "b")[0];
  dbAccessPoint::destroy(ap_b2);
  EXPECT_EQ(aps(block2->findInst("i1"), "b"), Aps{});
  EXPECT_EQ(aps(block2->findInst("i3"), "b"), Aps{});
  EXPECT_EQ(aps(block2->findInst("i1"), "a"), Aps{});
  dbDatabase::destroy(db2);
}

// Clearing a pin's access point leaves the same state, and writes the same
// database, whether or not the terminal has access points for other pins.
TEST_F(SimpleDbFixture, ClearAccessPointIsOrderIndependent)
{
  createSimpleDB();
  dbBlock* block = db_->getChip()->getBlock();
  dbMaster* and2 = db_->findMaster("and2");
  dbMPin* pin_a = dbMPin::create(and2->findMTerm("a"));
  dbMPin* pin_a2 = dbMPin::create(and2->findMTerm("a"));
  dbAccessPoint* ap_a = dbAccessPoint::create(block, pin_a, 0);
  dbInst* i1 = dbInst::create(block, and2, "i1");
  dbITerm* iterm = i1->findITerm("a");

  auto written = [this] {
    std::stringstream stream;
    db_->write(stream);
    return stream.str();
  };

  // No access points: clearing one stores nothing.
  const std::string none = written();
  iterm->setAccessPoint(pin_a2, nullptr);
  EXPECT_EQ(written(), none);

  // An access point for another pin: clearing this one stores nothing either.
  iterm->setAccessPoint(pin_a, ap_a);
  const std::string one = written();
  iterm->setAccessPoint(pin_a2, nullptr);
  EXPECT_EQ(written(), one);
  EXPECT_EQ(iterm->getPrefAccessPoints(), std::vector<dbAccessPoint*>{ap_a});

  // Clearing the last one empties the terminal and the access point's
  // terminal list: "set then clear" writes the same database as "never set".
  iterm->setAccessPoint(pin_a, nullptr);
  EXPECT_TRUE(iterm->getPrefAccessPoints().empty());
  EXPECT_EQ(written(), none);
}

}  // namespace
}  // namespace odb
