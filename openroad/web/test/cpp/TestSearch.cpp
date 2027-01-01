// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026, The OpenROAD Authors

#include <atomic>
#include <chrono>
#include <cstddef>
#include <functional>
#include <future>
#include <memory>
#include <set>
#include <string>
#include <string_view>
#include <thread>

#include "gtest/gtest.h"
#include "odb/PtrSetMap.h"
#include "odb/db.h"
#include "odb/dbBlockCallBackObj.h"
#include "odb/dbTypes.h"
#include "openroad/web/src/search.h"
#include "spdlog/details/log_msg.h"
#include "spdlog/details/os.h"
#include "spdlog/sinks/callback_sink.h"
#include "tst/nangate45_fixture.h"
#include "utl/Logger.h"

namespace web {
namespace {

class SearchTest : public tst::Nangate45Fixture
{
 protected:
  static constexpr int kDieSize = 100000;
  // Enough for the builds to fan out on a pool.
  static constexpr int kThreads = 4;

  // Places `count` buffers in a row in `block`.
  odb::PtrSet<odb::dbInst> placeBuffers(odb::dbBlock* block, const int count)
  {
    odb::dbMaster* buffer = lib_->findMaster("BUF_X1");
    odb::PtrSet<odb::dbInst> insts;
    for (int i = 0; i < count; ++i) {
      insts.insert(makeInst(block,
                            buffer,
                            ("u" + std::to_string(i)).c_str(),
                            {
                                .location = {i * 2000, 0},
                                .status = odb::dbPlacementStatus::PLACED,
                            }));
    }
    return insts;
  }

  // A chip of its own, with a block holding `count` placed buffers.
  odb::dbBlock* makeChip(const char* name, const int count)
  {
    odb::dbChip* chip = odb::dbChip::create(getDb(), getDb()->getTech(), name);
    odb::dbBlock* block = odb::dbBlock::create(chip, name);
    block->setDieArea(odb::Rect(0, 0, kDieSize, kDieSize));
    placeBuffers(block, count);
    return block;
  }

  odb::dbTechLayer* metal1() const
  {
    return getDb()->getTech()->findLayer("metal1");
  }

  void queryShapes(Search& search)
  {
    search.searchBoxShapes(block_, metal1(), 0, 0, kDieSize, kDieSize);
  }

  size_t countStraps(Search& search)
  {
    return search.searchSNetShapes(block_, metal1(), 0, 0, kDieSize, kDieSize)
        .size();
  }

  // A special net with one stripe on metal1 in `block_`.
  odb::dbSWire* makeStrap()
  {
    odb::dbNet* net = odb::dbNet::create(block_, "strap");
    odb::dbSWire* wire = odb::dbSWire::create(net, odb::dbWireType::ROUTED);
    odb::dbSBox::create(
        wire, metal1(), 0, 0, 1000, 140, odb::dbWireShapeType::STRIPE);
    return wire;
  }

  // Runs `body`, calling `edit` the first time a build of the shapes reads the
  // design.  Returns how many builds read it.
  int withEditOnShapesRead(const std::function<void()>& edit,
                           const std::function<void()>& body)
  {
    int reads = 0;
    const auto sink = std::make_shared<spdlog::sinks::callback_sink_mt>(
        [&](const spdlog::details::log_msg& msg) {
          const std::string_view line(msg.payload.data(), msg.payload.size());
          if (line.find("updateShapes collect") != std::string_view::npos
              && ++reads == 1) {
            edit();
          }
        });
    getLogger()->addSink(sink);
    getLogger()->setDebugLevel(utl::WEB, "timing", 1);
    body();
    getLogger()->setDebugLevel(utl::WEB, "timing", 0);
    getLogger()->removeSink(sink);
    return reads;
  }

  // Runs `body` and returns the threads that built the shapes and instances.
  std::set<size_t> buildThreads(const std::function<void()>& body)
  {
    std::set<size_t> threads;
    const auto sink = std::make_shared<spdlog::sinks::callback_sink_mt>(
        [&](const spdlog::details::log_msg& msg) {
          const std::string_view line(msg.payload.data(), msg.payload.size());
          if (line.find("updateShapes collect") != std::string_view::npos
              || line.find("updateInsts took") != std::string_view::npos) {
            threads.insert(msg.thread_id);
          }
        });
    getLogger()->addSink(sink);
    getLogger()->setDebugLevel(utl::WEB, "timing", 1);
    getLogger()->setDebugLevel(utl::WEB, "search", 1);
    body();
    getLogger()->setDebugLevel(utl::WEB, "search", 0);
    getLogger()->setDebugLevel(utl::WEB, "timing", 0);
    getLogger()->removeSink(sink);
    return threads;
  }

  // eagerInit runs to the end however small the pool is.  One that never
  // returns keeps its thread and its Search, so the test can still fail.
  void expectEagerInitFinishes(const int threads)
  {
    const auto search = std::make_shared<Search>(getLogger(), threads);
    search->setTopChip(chip_);
    const auto finished = std::make_shared<std::promise<void>>();
    const std::future<void> done = finished->get_future();
    std::thread worker([search, block = block_, finished] {
      search->eagerInit(block);
      finished->set_value();
    });
    if (done.wait_for(std::chrono::seconds(30)) == std::future_status::ready) {
      worker.join();
    } else {
      worker.detach();
      ADD_FAILURE() << "eagerInit did not finish on a pool of " << threads
                    << " threads";
    }
  }
};

// The top chip changing drops the other blocks' entries.  A query on another
// thread at that moment still finds what its block holds.
TEST_F(SearchTest, QueryKeepsItsBlockDataAcrossATopChipSwap)
{
  constexpr int kBuffers = 8;
  odb::dbBlock* other = makeChip("other", kBuffers);
  odb::dbBlock* third = makeChip("third", 0);

  Search search(getLogger(), kThreads);
  search.setTopChip(chip_);

  std::atomic_bool stop{false};
  std::thread swapper([&] {
    do {
      search.setTopChip(third->getChip());
      search.setTopChip(chip_);
    } while (!stop);
  });
  int wrong = 0;
  for (int i = 0; i < 4000; ++i) {
    if (search.searchInsts(other, 0, 0, kDieSize, kDieSize).size()
        != kBuffers) {
      ++wrong;
    }
  }
  stop = true;
  swapper.join();

  EXPECT_EQ(wrong, 0);
}

// An edit that lands while an index is built leaves it invalid, for the next
// query to build again, and clients hear of that edit once.
TEST_F(SearchTest, EditDuringARebuildLeavesTheIndexInvalid)
{
  Search search(getLogger(), kThreads);
  search.setTopChip(chip_);
  int notified = 0;
  search.setOnModified([&] { ++notified; });

  queryShapes(search);
  search.inDbWireCreate(nullptr);
  ASSERT_EQ(notified, 1);

  EXPECT_EQ(withEditOnShapesRead([&] { search.inDbWireCreate(nullptr); },
                                 [&] { queryShapes(search); }),
            1);
  EXPECT_FALSE(search.shapesReady());
  EXPECT_EQ(notified, 2);

  queryShapes(search);
  EXPECT_TRUE(search.shapesReady());
}

// An edit to the instances says nothing about the shapes, so a build of the
// shapes it lands in still counts.
TEST_F(SearchTest, AnEditToAnotherIndexKeepsTheRebuild)
{
  odb::dbInst* moved = *placeBuffers(block_, 1).begin();
  Search search(getLogger(), kThreads);
  search.setTopChip(chip_);

  EXPECT_EQ(withEditOnShapesRead([&] { search.inDbPostMoveInst(moved); },
                                 [&] { queryShapes(search); }),
            1);
  EXPECT_TRUE(search.shapesReady());
}

// A query that found the top entry before the top chip changed does not build
// its block's shapes into the entry of the new top block.
TEST_F(SearchTest, ATopChipSwapDuringARebuildLeavesTheNewTopClean)
{
  makeStrap();
  odb::dbBlock* other = makeChip("other", 0);

  Search search(getLogger(), kThreads);
  search.setTopChip(chip_);
  std::thread late;
  withEditOnShapesRead(
      [&] {
        // Finds the top entry now, then waits for this build's lock.
        late = std::thread([&] { queryShapes(search); });
        std::this_thread::sleep_for(std::chrono::milliseconds(100));
        search.setTopChip(other->getChip());
      },
      [&] {
        queryShapes(search);
        late.join();
      });

  EXPECT_FALSE(search.shapeBounds(other, metal1()).has_value());
}

// A query that found the top entry before the top chip changed finds nothing
// of the new top block, built there meanwhile.
TEST_F(SearchTest, AQueryAcrossATopChipSwapReadsNoOtherBlock)
{
  placeBuffers(block_, 2);
  odb::dbBlock* const other = makeChip("other", 3);

  Search search(getLogger(), kThreads);
  search.setTopChip(chip_);

  std::atomic_bool stop{false};
  std::thread swapper([&] {
    do {
      search.setTopChip(other->getChip());
      search.searchInsts(other, 0, 0, kDieSize, kDieSize);
      search.setTopChip(chip_);
    } while (!stop);
  });
  int foreign = 0;
  for (int i = 0; i < 4000; ++i) {
    for (odb::dbInst* inst :
         search.searchInsts(block_, 0, 0, kDieSize, kDieSize)) {
      if (inst->getBlock() != block_) {
        ++foreign;
      }
    }
  }
  stop = true;
  swapper.join();

  EXPECT_EQ(foreign, 0);
}

// A child block is on the top chip, so getData() hands it the top entry, whose
// trees hold the top block: it finds nothing there.
TEST_F(SearchTest, AChildBlockFindsNothingInTheTopEntry)
{
  placeBuffers(block_, 2);
  odb::dbBlock* const child = odb::dbBlock::create(block_, "child");
  ASSERT_EQ(child->getChip(), chip_);

  Search search(getLogger(), kThreads);
  search.setTopChip(chip_);
  ASSERT_EQ(search.searchInsts(block_, 0, 0, kDieSize, kDieSize).size(), 2U);

  EXPECT_TRUE(search.searchInsts(child, 0, 0, kDieSize, kDieSize).empty());
  EXPECT_FALSE(search.instBounds(child).has_value());
}

// A box destroyed while the shapes are built is not served, though the build
// had already read it.
TEST_F(SearchTest, ADestroyDuringABuildIsNotServed)
{
  odb::dbSWire* wire = makeStrap();
  Search search(getLogger(), kThreads);
  search.setTopChip(chip_);

  size_t served = 0;
  withEditOnShapesRead([&] { odb::dbSWire::destroy(wire); },
                       [&] { served = countStraps(search); });
  EXPECT_EQ(served, 0U);
  EXPECT_FALSE(search.shapesReady());
  EXPECT_EQ(countStraps(search), 0U);
}

// Calls `on_freed` once dbSWire::destroy() has freed the wire's boxes.
struct SBoxesFreedProbe : public odb::dbBlockCallBackObj
{
  std::function<void()> on_freed;
  void inDbSWirePostDestroySBoxes(odb::dbSWire* /*wire*/) override
  {
    on_freed();
  }
};

// dbSWire::destroy() frees the boxes before inDbSWireDestroy() fires; the
// shapes are dropped before that.  The probe must not query: it would rebuild
// from a wire still listing the freed boxes.
TEST_F(SearchTest, ShapesAreDroppedBeforeTheirBoxesAreFreed)
{
  odb::dbSWire* wire = makeStrap();
  Search search(getLogger(), kThreads);
  search.setTopChip(chip_);
  ASSERT_EQ(countStraps(search), 1U);

  bool ready_when_freed = true;
  SBoxesFreedProbe probe;
  probe.on_freed = [&] { ready_when_freed = search.shapesReady(); };
  probe.addOwner(block_);
  odb::dbSWire::destroy(wire);
  probe.removeOwner();

  EXPECT_FALSE(ready_when_freed);
}

// Edits invalidate the indices while another thread queries them.  Only the
// callbacks run; the design itself does not change.
TEST_F(SearchTest, EditsRaceQueriesWithoutADataRace)
{
  const odb::PtrSet<odb::dbInst> buffers = placeBuffers(block_, 8);
  odb::dbInst* moved = *buffers.begin();

  Search search(getLogger(), kThreads);
  search.setTopChip(chip_);

  std::atomic_bool stop{false};
  std::thread editor([&] {
    do {
      search.inDbPostMoveInst(moved);
      search.inDbWireCreate(nullptr);
    } while (!stop);
  });
  int unknown = 0;
  for (int i = 0; i < 2000; ++i) {
    for (odb::dbInst* inst :
         search.searchInsts(block_, 0, 0, kDieSize, kDieSize)) {
      if (!buffers.contains(inst)) {
        ++unknown;
      }
    }
    queryShapes(search);
  }
  stop = true;
  editor.join();

  EXPECT_EQ(unknown, 0);
}

TEST_F(SearchTest, EagerInitFinishesOnAPoolOfOneThread)
{
  placeBuffers(block_, 4);
  // A layer of fill makes the fill index wait on the pool for its tree.
  odb::dbFill::create(block_, false, 0, metal1(), 0, 0, 100, 100);
  expectEagerInitFinishes(1);
}

TEST_F(SearchTest, EagerInitFinishesOnAPoolOfZeroThreads)
{
  placeBuffers(block_, 4);
  odb::dbFill::create(block_, false, 0, metal1(), 0, 0, 100, 100);
  expectEagerInitFinishes(0);
}

// With one thread, every build runs on the thread that asked for it.
TEST_F(SearchTest, OneThreadBuildsOnTheCaller)
{
  placeBuffers(block_, 4);
  Search search(getLogger(), 1);
  search.setTopChip(chip_);

  const std::set<size_t> caller{spdlog::details::os::thread_id()};
  EXPECT_EQ(buildThreads([&] { search.eagerInit(block_); }), caller);
}

TEST_F(SearchTest, SetThreadCountAppliesToLaterBuilds)
{
  placeBuffers(block_, 4);
  Search search(getLogger(), kThreads);
  search.setTopChip(chip_);
  search.setThreadCount(1);

  const std::set<size_t> caller{spdlog::details::os::thread_id()};
  EXPECT_EQ(buildThreads([&] { search.eagerInit(block_); }), caller);
}

// A chip set as the top before it has a block, as a failed read_def leaves
// one, is indexed once a block is made on it, and that block's edits reach it.
TEST_F(SearchTest, ABlockMadeOnTheTopChipLaterIsIndexed)
{
  odb::dbChip* const chip
      = odb::dbChip::create(getDb(), getDb()->getTech(), "late");
  Search search(getLogger(), kThreads);
  search.setTopChip(chip);

  odb::dbBlock* const block = odb::dbBlock::create(chip, "late");
  block->setDieArea(odb::Rect(0, 0, kDieSize, kDieSize));
  odb::dbInst* const moved = *placeBuffers(block, 3).begin();
  search.setTopChip(chip);  // as TileGenerator::eagerInit() does
  EXPECT_EQ(search.searchInsts(block, 0, 0, kDieSize, kDieSize).size(), 3U);

  constexpr int kMid = kDieSize / 2;
  moved->setLocation(kMid, kMid);
  EXPECT_EQ(search.searchInsts(block, kMid, kMid, kDieSize, kDieSize).size(),
            1U);
}

}  // namespace
}  // namespace web
