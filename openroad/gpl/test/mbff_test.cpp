// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2025-, The OpenROAD Authors

#include "openroad/gpl/src/mbff.h"

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <map>
#include <memory>
#include <random>
#include <set>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

#include "absl/strings/str_cat.h"
#include "ant/AntennaChecker.hh"
#include "db_sta/dbNetwork.hh"
#include "db_sta/dbReadVerilog.hh"
#include "db_sta/dbSta.hh"
#include "dpl/Opendp.h"
#include "est/EstimateParasitics.h"
#include "gpl/Replace.h"
#include "grt/GlobalRouter.h"
#include "gtest/gtest.h"
#include "odb/db.h"
#include "odb/geom.h"
#include "openroad/gpl/src/graphicsNone.h"
#include "power/Power.hh"
#include "rsz/Resizer.hh"
#include "sta/MinMax.hh"
#include "sta/NetworkClass.hh"
#include "sta/Parasitics.hh"
#include "sta/ParasiticsClass.hh"
#include "sta/PowerClass.hh"
#include "sta/Scene.hh"
#include "sta/SdcClass.hh"
#include "sta/Transition.hh"
#include "stt/SteinerTreeBuilder.h"
#include "tst/fixture.h"
#include "tst/loaded_design.h"
#include "utl/ServiceRegistry.h"

namespace gpl {

class MBFFTestPeer
{
 public:
  static bool IsValidTray(MBFF* uut, odb::dbInst* tray)
  {
    return uut->IsValidTray(tray);
  }

  static bool HaveSameMask(MBFF* uut, odb::dbInst* first, odb::dbInst* second)
  {
    const MBFF::Mask first_mask = uut->GetArrayMask(first, true);
    const MBFF::Mask second_mask = uut->GetArrayMask(second, true);
    return !(first_mask < second_mask) && !(second_mask < first_mask);
  }

  static void ReadLibs(MBFF* uut) { uut->ReadLibs(); }

  static void KMeans(MBFF* uut,
                     const std::vector<Flop>& flops,
                     int knn,
                     std::vector<std::vector<Flop>>& clusters,
                     const std::vector<int>& rand_nums)
  {
    uut->KMeans(flops, knn, clusters, rand_nums);
  }

  static float GetSilh(MBFF* uut,
                       const std::vector<Flop>& flops,
                       const std::vector<Tray>& trays,
                       const std::vector<std::pair<int, int>>& clusters)
  {
    return uut->GetSilh(flops, trays, clusters);
  }

  static float GetKSilh(MBFF* uut,
                        const std::vector<std::vector<Flop>>& clusters,
                        const std::vector<Point>& centers)
  {
    return uut->GetKSilh(clusters, centers);
  }

  static void KMeansDecomp(MBFF* uut,
                           const std::vector<Flop>& flops,
                           int max_sz,
                           std::vector<std::vector<Flop>>& pointsets)
  {
    uut->KMeansDecomp(flops, max_sz, pointsets);
  }

  static const auto& TraySizes(const MBFF* m) { return m->tray_sizes_used_; }
};

namespace {

// The tools MBFF needs, without libraries.
class MBFFToolsFixture : public tst::Fixture
{
 protected:
  void SetUp() override
  {
    logger_ = getLogger();
    service_registry_ = std::make_unique<utl::ServiceRegistry>(logger_);
    verilog_network_ = std::make_unique<ord::dbVerilogNetwork>(getSta());
    stt_builder_ = std::make_unique<stt::SteinerTreeBuilder>(logger_);
    antenna_checker_ = std::make_unique<ant::AntennaChecker>(getDb(), logger_);
    opendp_ = std::make_unique<dpl::Opendp>(getDb(), logger_);
    global_router_
        = std::make_unique<grt::GlobalRouter>(logger_,
                                              service_registry_.get(),
                                              stt_builder_.get(),
                                              getDb(),
                                              getSta(),
                                              antenna_checker_.get(),
                                              opendp_.get());
    estimate_parasitics_
        = std::make_unique<est::EstimateParasitics>(logger_,
                                                    service_registry_.get(),
                                                    getDb(),
                                                    getSta(),
                                                    stt_builder_.get(),
                                                    global_router_.get());

    resizer_ = std::make_unique<rsz::Resizer>(getLogger(),
                                              getDb(),
                                              getSta(),
                                              stt_builder_.get(),
                                              global_router_.get(),
                                              opendp_.get(),
                                              estimate_parasitics_.get());
  }

  utl::Logger* logger_;
  std::unique_ptr<utl::ServiceRegistry> service_registry_;
  std::unique_ptr<ord::dbVerilogNetwork> verilog_network_;
  std::unique_ptr<stt::SteinerTreeBuilder> stt_builder_;
  std::unique_ptr<ant::AntennaChecker> antenna_checker_;
  std::unique_ptr<dpl::Opendp> opendp_;
  std::unique_ptr<grt::GlobalRouter> global_router_;
  std::unique_ptr<est::EstimateParasitics> estimate_parasitics_;
  std::unique_ptr<rsz::Resizer> resizer_;
};

class MBFFTestFixture : public MBFFToolsFixture
{
 protected:
  void SetUp() override
  {
    MBFFToolsFixture::SetUp();

    loadTechAndLib(
        "test0",
        "test0",
        getFilePath("openroad/openroad/gpl/test/library/test/test0.lef"));
    readLiberty(
        getFilePath("openroad/openroad/gpl/test/library/test/test0.lib"));

    chip_ = odb::dbChip::create(db_.get(), db_->getTech());
    block_ = odb::dbBlock::create(chip_, "top");
    block_->setDefUnits(1000);
    block_->setDieArea(odb::Rect(0, 0, 10000, 10000));

    mbff_
        = std::make_unique<MBFF>(getDb(),
                                 getSta(),
                                 logger_,
                                 resizer_.get(),
                                 /*threads=*/1,
                                 /*multistart=*/20,
                                 /*num_paths=*/0,
                                 /*debug_graphics=*/false,
                                 /*graphics=*/std::make_unique<GraphicsNone>());
  }

  // Create a cell insidde the main block of database db.
  odb::dbInst* CreateTmpCell(const char* name,
                             const char* lib_name,
                             const char* master_name)
  {
    // Find a unique name.
    int64_t idx = 0;
    std::string cell_name = name;

    while (block_->findInst(cell_name.c_str()) != nullptr) {
      cell_name = absl::StrCat(name, ++idx);
    }

    odb::dbLib* lib = db_->findLib(lib_name);
    odb::dbMaster* master = lib->findMaster(master_name);
    return odb::dbInst::create(block_, master, cell_name.c_str());
  }

  std::unique_ptr<MBFF> mbff_;

  odb::dbLib* lib_;
  odb::dbChip* chip_;
  odb::dbBlock* block_;
};

TEST_F(MBFFTestFixture, FlopsCanBeIdentifiedAsATrayAndNot)
{
  // Retreive masters, create a test cell, and assert that they are correctly
  // identified as either a tray or not a tray.
  EXPECT_EQ(db_->findLib("test0")->getMasters().size(), 7);

  EXPECT_FALSE(MBFFTestPeer::IsValidTray(
      mbff_.get(), CreateTmpCell("test_tray", "test0", "INV")));
  EXPECT_FALSE(MBFFTestPeer::IsValidTray(
      mbff_.get(), CreateTmpCell("test_tray", "test0", "DFF")));
  EXPECT_TRUE(MBFFTestPeer::IsValidTray(
      mbff_.get(), CreateTmpCell("test_tray", "test0", "MBFF2")));
  EXPECT_TRUE(MBFFTestPeer::IsValidTray(
      mbff_.get(), CreateTmpCell("test_tray", "test0", "MBFF2SE")));
  EXPECT_TRUE(MBFFTestPeer::IsValidTray(
      mbff_.get(), CreateTmpCell("test_tray", "test0", "MBFF2CLPS")));
  EXPECT_TRUE(MBFFTestPeer::IsValidTray(
      mbff_.get(), CreateTmpCell("test_tray", "test0", "MBFF2SECLPS")));
  EXPECT_TRUE(MBFFTestPeer::IsValidTray(
      mbff_.get(), CreateTmpCell("test_tray", "test0", "MBLATCH2")));
}

TEST_F(MBFFTestFixture, RegisterAndLatchTraysUseDifferentMasks)
{
  // Given equivalent register-bank and latch-bank tray interfaces.
  odb::dbInst* register_tray = CreateTmpCell("register_tray", "test0", "MBFF2");
  odb::dbInst* latch_tray = CreateTmpCell("latch_tray", "test0", "MBLATCH2");

  // Then their sequential behavior must keep them in separate candidate pools.
  EXPECT_FALSE(
      MBFFTestPeer::HaveSameMask(mbff_.get(), register_tray, latch_tray));
}

TEST_F(MBFFTestFixture, ReadLibsSuccessfullyProcessesTestCells)
{
  // In test0.lib, cells like MBFF2SE have their sequential definition
  // nested inside a test_cell block. Without consistent Liberty cell views,
  // GetPinMapping returns empty vectors and triggers an out-of-bounds crash.
  EXPECT_NO_FATAL_FAILURE(MBFFTestPeer::ReadLibs(mbff_.get()));
}

TEST_F(MBFFTestFixture, KMeansHandlesColocatedFlopsWithoutCrashing)
{
  // Prior to legalization (dpl), flip-flops in global placement can sit on
  // top of each other at identical (x, y) coordinates (or have fewer than knn
  // unique locations), making tot_sum == 0 in KMeans. This must not crash.
  std::vector<Flop> flops = {
      Flop{.pt = Point{.x = 100.0, .y = 100.0}, .idx = 0, .prob = 0.0},
      Flop{.pt = Point{.x = 100.0, .y = 100.0}, .idx = 1, .prob = 0.0},
      Flop{.pt = Point{.x = 100.0, .y = 100.0}, .idx = 2, .prob = 0.0},
      Flop{.pt = Point{.x = 100.0, .y = 100.0}, .idx = 3, .prob = 0.0},
  };
  std::vector<std::vector<Flop>> clusters;
  std::vector<int> rand_nums = {0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10};

  EXPECT_NO_FATAL_FAILURE(
      MBFFTestPeer::KMeans(mbff_.get(), flops, /*knn=*/2, clusters, rand_nums));
  ASSERT_EQ(clusters.size(), 2);
  // KMeans appends the cluster center to the back of each cluster vector.
  int total_assigned = 0;
  for (auto& cluster : clusters) {
    ASSERT_FALSE(cluster.empty());
    cluster.pop_back();  // remove center
    total_assigned += cluster.size();
  }
  EXPECT_EQ(total_assigned, flops.size());
}

TEST_F(MBFFTestFixture, KMeansHandlesColocatedFlopsWithMultipleClusters)
{
  std::vector<Flop> flops = {
      Flop{.pt = Point{.x = 50.0, .y = 50.0}, .idx = 0, .prob = 0.0},
      Flop{.pt = Point{.x = 50.0, .y = 50.0}, .idx = 1, .prob = 0.0},
      Flop{.pt = Point{.x = 50.0, .y = 50.0}, .idx = 2, .prob = 0.0},
      Flop{.pt = Point{.x = 50.0, .y = 50.0}, .idx = 3, .prob = 0.0},
      Flop{.pt = Point{.x = 50.0, .y = 50.0}, .idx = 4, .prob = 0.0},
  };
  std::vector<std::vector<Flop>> clusters;
  std::vector<int> rand_nums = {10, 20, 30, 40, 50, 60, 70, 80, 90, 100};

  EXPECT_NO_FATAL_FAILURE(
      MBFFTestPeer::KMeans(mbff_.get(), flops, /*knn=*/3, clusters, rand_nums));
  ASSERT_EQ(clusters.size(), 3);
  int total_assigned = 0;
  for (auto& cluster : clusters) {
    ASSERT_FALSE(cluster.empty());
    cluster.pop_back();
    total_assigned += cluster.size();
  }
  EXPECT_EQ(total_assigned, flops.size());
}

TEST_F(MBFFTestFixture,
       KMeansHandlesLargeDistancesWithoutOverflowOrSamplingBias)
{
  // Place flop 0 at origin and flops 1..3 far enough away that
  // tot_sum * 100.0 exceeds INT_MAX (2,147,483,647):
  //   d[1]^2 = 1e8, d[2]^2 = 1e8, d[3]^2 = 1e8 -> tot_sum = 3e8,
  //   raw_scaled_sum = 3e10 > INT_MAX.
  // With rand_hi = 25 and rand_lo = 13456 (both < 32767),
  // safe_val = (25 << 15) ^ 13456 = 831200 (fraction = 0.8312, prob
  // = 2.4936e8), so KMeans++ samples past cum_sum = 2e8 and selects flop 3 at
  // (0, 10000).
  const std::vector<Flop> flops = {
      Flop{.pt = Point{.x = 0.0f, .y = 0.0f}, .idx = 0, .prob = 0.0f},
      Flop{.pt = Point{.x = 10000.0f, .y = 0.0f}, .idx = 1, .prob = 0.0f},
      Flop{.pt = Point{.x = 10000.0f, .y = 0.0f}, .idx = 2, .prob = 0.0f},
      Flop{.pt = Point{.x = 0.0f, .y = 10000.0f}, .idx = 3, .prob = 0.0f},
  };
  const std::vector<int> rand_nums = {0, 25, 13456};
  std::vector<std::vector<Flop>> clusters;

  MBFFTestPeer::KMeans(mbff_.get(), flops, /*knn=*/2, clusters, rand_nums);

  ASSERT_EQ(clusters.size(), 2);
  EXPECT_GT(clusters[1].back().pt.y, 0.0f);
}

TEST_F(MBFFTestFixture, KMeansHandlesNegativeRandNums)
{
  // Verify next_rand() masks the sign bit (& 0x7FFFFFFF) so INT_MIN
  // (-2147483648) does not trigger std::abs(INT_MIN) UB and negative entries
  // preserve the lower 31 bits.
  const std::vector<Flop> flops = {
      Flop{.pt = Point{.x = 0.0f, .y = 0.0f}, .idx = 0, .prob = 0.0f},
      Flop{.pt = Point{.x = 100.0f, .y = 0.0f}, .idx = 1, .prob = 0.0f},
      Flop{.pt = Point{.x = 100.0f, .y = 0.0f}, .idx = 2, .prob = 0.0f},
      Flop{.pt = Point{.x = 0.0f, .y = 100.0f}, .idx = 3, .prob = 0.0f},
  };
  const std::vector<int> rand_nums
      = {std::numeric_limits<int>::min(), -2147483648 + 2500000};
  std::vector<std::vector<Flop>> clusters;

  MBFFTestPeer::KMeans(mbff_.get(), flops, /*knn=*/2, clusters, rand_nums);

  ASSERT_EQ(clusters.size(), 2);
  EXPECT_GT(clusters[1].back().pt.y, 0.0f);
}

TEST_F(MBFFTestFixture, KMeansHandlesKnnGreaterThanNumFlopsAndEmptyInput)
{
  const std::vector<int> rand_nums(20, 3);
  std::vector<std::vector<Flop>> clusters;

  // Empty input should return immediately without division by zero.
  MBFFTestPeer::KMeans(mbff_.get(), {}, /*knn=*/4, clusters, rand_nums);
  EXPECT_TRUE(clusters.empty());

  // When knn > num_flops, KMeans must cap centers at actual_knn = num_flops
  // instead of spinning in while (chosen.size() < knn).
  const std::vector<Flop> small_flops = {
      Flop{.pt = Point{.x = 0.0f, .y = 0.0f}, .idx = 0, .prob = 0.0f},
      Flop{.pt = Point{.x = 10.0f, .y = 0.0f}, .idx = 1, .prob = 0.0f},
      Flop{.pt = Point{.x = 20.0f, .y = 0.0f}, .idx = 2, .prob = 0.0f},
  };
  MBFFTestPeer::KMeans(
      mbff_.get(), small_flops, /*knn=*/8, clusters, rand_nums);
  ASSERT_EQ(clusters.size(), 3);

  // KMeansDecomp with num_flops < 8 and max_sz < num_flops must also succeed.
  const std::vector<Flop> five_flops = {
      Flop{.pt = Point{.x = 0.0f, .y = 0.0f}, .idx = 0, .prob = 0.0f},
      Flop{.pt = Point{.x = 1.0f, .y = 0.0f}, .idx = 1, .prob = 0.0f},
      Flop{.pt = Point{.x = 100.0f, .y = 0.0f}, .idx = 2, .prob = 0.0f},
      Flop{.pt = Point{.x = 101.0f, .y = 0.0f}, .idx = 3, .prob = 0.0f},
      Flop{.pt = Point{.x = 200.0f, .y = 0.0f}, .idx = 4, .prob = 0.0f},
  };
  std::vector<std::vector<Flop>> pointsets;
  MBFFTestPeer::KMeansDecomp(mbff_.get(), five_flops, /*max_sz=*/2, pointsets);
  int total_decomposed = 0;
  for (const auto& ps : pointsets) {
    EXPECT_LE(ps.size(), 2);
    total_decomposed += ps.size();
  }
  EXPECT_EQ(total_decomposed, 5);
}

TEST_F(MBFFTestFixture,
       KMeansHandlesExtremeDistancesExceedingInt64MaxAndShortRandNums)
{
  // Place flops at 1e10 so d^2 = 1e20 and tot_sum * 100 > INT64_MAX (~9.22e18).
  // Checking raw_scaled_sum in double before casting avoids float-to-integer
  // overflow UB even for extreme unnormalized coordinates.
  const std::vector<Flop> extreme_flops = {
      Flop{.pt = Point{.x = 0.0f, .y = 0.0f}, .idx = 0, .prob = 0.0f},
      Flop{.pt = Point{.x = 1e10f, .y = 0.0f}, .idx = 1, .prob = 0.0f},
      Flop{.pt = Point{.x = 0.0f, .y = 1e10f}, .idx = 2, .prob = 0.0f},
  };
  // Also test short and empty rand_nums vectors to verify wrap-around safety.
  std::vector<std::vector<Flop>> clusters;
  MBFFTestPeer::KMeans(mbff_.get(),
                       extreme_flops,
                       /*knn=*/3,
                       clusters,
                       /*rand_nums=*/{1});
  ASSERT_EQ(clusters.size(), 3);

  MBFFTestPeer::KMeans(mbff_.get(),
                       extreme_flops,
                       /*knn=*/2,
                       clusters,
                       /*rand_nums=*/{});
  ASSERT_EQ(clusters.size(), 2);
}

TEST_F(MBFFTestFixture, GetKSilhHandlesColocatedFlopsWithoutNaN)
{
  // Co-located flops across multiple clusters yield a_j == 0 and b_j == 0.
  const std::vector<std::vector<Flop>> clusters = {
      {
          Flop{.pt = Point{.x = 10.0f, .y = 10.0f}, .idx = 0, .prob = 0.0f},
          Flop{.pt = Point{.x = 10.0f, .y = 10.0f}, .idx = 1, .prob = 0.0f},
      },
      {
          Flop{.pt = Point{.x = 10.0f, .y = 10.0f}, .idx = 2, .prob = 0.0f},
          Flop{.pt = Point{.x = 10.0f, .y = 10.0f}, .idx = 3, .prob = 0.0f},
      },
  };
  const std::vector<Point> centers = {
      Point{.x = 10.0f, .y = 10.0f},
      Point{.x = 10.0f, .y = 10.0f},
  };

  const float silh = MBFFTestPeer::GetKSilh(mbff_.get(), clusters, centers);
  EXPECT_FALSE(std::isnan(silh));
  EXPECT_TRUE(std::isfinite(silh));
  EXPECT_FLOAT_EQ(silh, 0.0f);
}

TEST_F(MBFFTestFixture, GetSilhHandlesColocatedSlotsAndSingleTrayWithoutNaN)
{
  const std::vector<Flop> flops = {
      Flop{.pt = Point{.x = 5.0f, .y = 5.0f}, .idx = 0, .prob = 0.0f},
      Flop{.pt = Point{.x = 5.0f, .y = 5.0f}, .idx = 1, .prob = 0.0f},
  };
  const Tray colocated_tray{
      .pt = Point{.x = 5.0f, .y = 5.0f},
      .slots = {Point{.x = 5.0f, .y = 5.0f}, Point{.x = 5.0f, .y = 5.0f}},
      .cand = {0, 1},
  };

  // Case 1: Multiple trays with co-located slots (max_den == 0.0f).
  const std::vector<Tray> two_trays = {colocated_tray, colocated_tray};
  const std::vector<std::pair<int, int>> two_tray_clusters = {{0, 0}, {1, 0}};
  const float silh_zero_den
      = MBFFTestPeer::GetSilh(mbff_.get(), flops, two_trays, two_tray_clusters);
  EXPECT_FALSE(std::isnan(silh_zero_den));
  EXPECT_TRUE(std::isfinite(silh_zero_den));
  EXPECT_FLOAT_EQ(silh_zero_den, 0.0f);

  // Case 2: Single tray (num_trays == 1, min_num remains float::max()).
  const std::vector<Tray> single_tray = {
      Tray{
          .pt = Point{.x = 0.0f, .y = 0.0f},
          .slots = {Point{.x = 0.0f, .y = 0.0f}, Point{.x = 10.0f, .y = 0.0f}},
          .cand = {0, 1},
      },
  };
  const std::vector<std::pair<int, int>> single_tray_clusters
      = {{0, 1}, {0, 0}};
  const float silh_single_tray = MBFFTestPeer::GetSilh(
      mbff_.get(), flops, single_tray, single_tray_clusters);
  EXPECT_FALSE(std::isnan(silh_single_tray));
  EXPECT_TRUE(std::isfinite(silh_single_tray));
  EXPECT_FLOAT_EQ(silh_single_tray, 0.0f);
}

TEST_F(MBFFTestFixture, RunDoesNotProduceUnderfilledTrays)
{
  // In test0.lib, a 2-bit MBFF2SE cell has lower total leakage (1000) than a
  // single 1-bit DFF (2000), and -clock_power_weight further discounts trays.
  // With 3 DFFs, an unconstrained tray_used <= slots_used ILP would instantiate
  // two MBFF2SE trays (one full 2/2 and one underfilled 1/2). Ensure every
  // instantiated tray has all of its slots connected.
  odb::dbNet* clk_net = odb::dbNet::create(block_, "clk");
  clk_net->setSigType(odb::dbSigType::CLOCK);

  for (int i = 0; i < 3; ++i) {
    odb::dbInst* ff = CreateTmpCell("ff", "test0", "DFF");
    ff->setLocation(i * 1000, 0);
    ff->setPlacementStatus(odb::dbPlacementStatus::PLACED);
    ff->findITerm("CP")->connect(clk_net);
    ff->findITerm("D")->connect(
        odb::dbNet::create(block_, absl::StrCat("d_", i).c_str()));
    ff->findITerm("Q")->connect(
        odb::dbNet::create(block_, absl::StrCat("q_", i).c_str()));
    ff->findITerm("SE")->connect(
        odb::dbNet::create(block_, absl::StrCat("se_", i).c_str()));
    ff->findITerm("SI")->connect(
        odb::dbNet::create(block_, absl::StrCat("si_", i).c_str()));
  }
  sta_->postReadDef(block_);

  mbff_->Run(/*mx_sz=*/-1,
             /*alpha=*/40.0f,
             /*beta=*/0.0f,
             /*clock_power_weight=*/1.0f);

  int single_bit_count = 0;
  int two_bit_count = 0;
  for (odb::dbInst* inst : block_->getInsts()) {
    const std::string master_name = inst->getMaster()->getName();
    if (master_name == "DFF") {
      ++single_bit_count;
    } else if (master_name == "MBFF2SE") {
      ++two_bit_count;
      EXPECT_NE(inst->findITerm("D0")->getNet(), nullptr);
      EXPECT_NE(inst->findITerm("D1")->getNet(), nullptr);
      EXPECT_NE(inst->findITerm("Q0")->getNet(), nullptr);
      EXPECT_NE(inst->findITerm("Q1")->getNet(), nullptr);
    }
  }
  EXPECT_EQ(two_bit_count, 1);
  EXPECT_EQ(single_bit_count, 1);
}

TEST_F(MBFFTestFixture, RunParallelMultiChunkDeterministicAndRaceFree)
{
  struct Env : MBFFTestFixture
  {
    auto RunCase(const int threads)
    {
      SetUp();
      for (int c = 0; c < 2; ++c) {
        odb::dbNet* clk = odb::dbNet::create(block_, c == 0 ? "clk0" : "clk1");
        clk->setSigType(odb::dbSigType::CLOCK);
        for (int i = 0; i < 8; ++i) {
          odb::dbInst* ff = CreateTmpCell("ff_par", "test0", "DFF");
          ff->setLocation(i * 1000, c * 4000);
          ff->setPlacementStatus(odb::dbPlacementStatus::PLACED);
          ff->findITerm("CP")->connect(clk);
          for (const char* pin : {"D", "Q", "SE", "SI"}) {
            ff->findITerm(pin)->connect(odb::dbNet::create(
                block_, absl::StrCat(pin, c, "_", i).c_str()));
          }
        }
      }
      sta_->postReadDef(block_);
      MBFF mbff(getDb(),
                getSta(),
                logger_,
                resizer_.get(),
                threads,
                20,
                0,
                false,
                std::make_unique<GraphicsNone>());
      mbff.Run(4, 40.0f, 0.0f, 1.0f);
      std::map<std::string, std::string> state;
      for (odb::dbInst* inst : block_->getInsts()) {
        const odb::Point p = inst->getLocation();
        std::string& d = state[inst->getName()];
        d = absl::StrCat(inst->getMaster()->getName(), "@", p.x(), ",", p.y());
        for (odb::dbITerm* it : inst->getITerms()) {
          if (odb::dbNet* n = it->getNet()) {
            d += absl::StrCat(
                ";", it->getMTerm()->getName(), "=", n->getName());
          }
        }
      }
      return std::make_pair(MBFFTestPeer::TraySizes(&mbff), std::move(state));
    }
    void TestBody() override {}
  };
  const auto ref = Env().RunCase(1);
  // Seven 2-bit trays and two flops left alone.
  EXPECT_EQ(ref.first, (std::map<int, int>{{1, 2}, {2, 7}}));
  EXPECT_EQ(ref.second.size(), 9);
  for (const int threads : {8, 16, 8}) {
    EXPECT_EQ(Env().RunCase(threads), ref) << "threads=" << threads;
  }
}

// cluster_flops on asap7 single-bit flops (DFFHQNx1: D, CLK, QN), run through
// Replace as the Tcl command does.
class ClusterFlopsTest : public MBFFToolsFixture
{
 protected:
  void SetUp() override
  {
    MBFFToolsFixture::SetUp();
    tech_ = loadTechLef("asap7", path("asap7/asap7_tech_1x_201209.lef"));
    lib_ = loadLibaryLef(
        tech_, "SingleBit", path("SingleBit/asap7sc7p5t_28_L_1x_220121a.lef"));
    readLiberty(path("SingleBit/asap7sc7p5t_SEQ_LVT_TT_nldm_220123.lib"));
  }

  std::string path(const std::string& file) const
  {
    return getFilePath("_main/openroad/gpl/test/" + file);
  }

  // Loads the 2-bit tray and the 4-bit tray four rows high.
  void loadTrays()
  {
    loadLibaryLef(tech_, "2Bit", path("2BitTrayH2/asap7sc7p5t_DFFHQNV2X.lef"));
    readLiberty(path("2BitTrayH2/asap7sc7p5t_DFFHQNV2X_LVT_TT_nldm_FAKE.lib"));
    loadLibaryLef(tech_, "4Bit", path("4BitTrayH4/asap7sc7p5t_DFFHQNV4X.lef"));
    readLiberty(path("4BitTrayH4/asap7sc7p5t_DFFHQNV4X_LVT_TT_nldm_FAKE.lib"));
  }

  int um(const int microns) const
  {
    return microns * tech_->getDbUnitsPerMicron();
  }

  // Adds a second 4-bit tray, two rows high and two slots wide.
  void loadSquareTray()
  {
    loadLibaryLef(
        tech_, "4BitH2W2", path("4BitTrayH2W2/asap7sc7p5t_DFFHQNH2V2X.lef"));
    readLiberty(
        path("4BitTrayH2W2/asap7sc7p5t_DFFHQNH2V2X_LVT_TT_nldm_FAKE.lib"));
  }

  // A 1 ns clock on the given port, so clustering weighs clock power.
  void makeClock(const char* port)
  {
    sta::dbNetwork* network = sta_->getDbNetwork();
    sta::PinSet pins(network);
    pins.insert(network->dbToSta(block_->findBTerm(port)));
    sta::FloatSeq waveform = {0.0f, 0.5e-9f};
    sta_->makeClock("clk", pins, false, 1e-9f, waveform, "", sta_->cmdMode());
  }

  // Four flops in a 2 um square, each between its own input and output port.
  void readFourFlops()
  {
    block_ = tst::readVerilogAndLink(path("mbff_orig_name.v"),
                                     "tray_test",
                                     /*hierarchy=*/false,
                                     db_.get(),
                                     sta_.get(),
                                     logger_,
                                     lib_);
    block_->setDieArea(odb::Rect(0, 0, um(10), um(10)));
    place("ff1", um(6), um(6));
    place("ff2", um(4), um(6));
    place("ff3", um(4), um(4));
    place("ff4", um(6), um(4));
    makeClock("clk1");
  }

  // Eight flops, four in each of two leaf modules under one mid module, placed
  // on a 2 um grid.
  void readHierarchicalFlops()
  {
    block_ = tst::readVerilogAndLink(path("mbff_hier.v"),
                                     "mbff_hier",
                                     /*hierarchy=*/true,
                                     db_.get(),
                                     sta_.get(),
                                     logger_,
                                     lib_);
    block_->setDieArea(odb::Rect(0, 0, um(10), um(10)));
    int i = 0;
    for (odb::dbInst* inst : block_->getInsts()) {
      inst->setLocation(um(2 + (i % 4) * 2), um(2 + (i / 4) * 2));
      inst->setPlacementStatus(odb::dbPlacementStatus::PLACED);
      ++i;
    }
    makeClock("clk1");
  }

  // Flops scattered over a 100 um die, sharing a clock, each with its own D
  // net.
  void makeScatteredFlops(const int count)
  {
    odb::dbChip* chip = odb::dbChip::create(db_.get(), tech_);
    block_ = odb::dbBlock::create(chip, "top");
    block_->setDieArea(odb::Rect(0, 0, um(100), um(100)));
    odb::dbNet* clk = odb::dbNet::create(block_, "clk");
    clk->setSigType(odb::dbSigType::CLOCK);
    odb::dbBTerm::create(clk, "clk")->setIoType(odb::dbIoType::INPUT);
    odb::dbMaster* master = lib_->findMaster("DFFHQNx1_ASAP7_75t_L");
    std::mt19937 rng(17);  // NOLINT(bugprone-random-generator-seed)
    std::uniform_int_distribution<int> coord(0, um(100) - 1);
    for (int i = 0; i < count; ++i) {
      const std::string name = absl::StrCat("ff", i);
      odb::dbInst* inst = odb::dbInst::create(block_, master, name.c_str());
      inst->setLocation(coord(rng), coord(rng));
      inst->setPlacementStatus(odb::dbPlacementStatus::PLACED);
      inst->findITerm("CLK")->connect(clk);
      inst->findITerm("D")->connect(
          odb::dbNet::create(block_, absl::StrCat("d", i).c_str()));
    }
    sta_->postReadDef(block_);
    makeClock("clk");
  }

  void place(const char* name, const int x, const int y)
  {
    odb::dbInst* inst = block_->findInst(name);
    inst->setLocation(x, y);
    inst->setPlacementStatus(odb::dbPlacementStatus::PLACED);
  }

  // Runs cluster_flops and returns what it logged.
  std::string clusterFlops(const int max_split_size,
                           const float tray_weight,
                           const float timing_weight,
                           const float clock_power_weight = 0)
  {
    Replace replace(db_.get(),
                    sta_.get(),
                    resizer_.get(),
                    global_router_.get(),
                    nullptr,
                    nullptr,
                    logger_);
    logger_->redirectStringBegin();
    try {
      replace.runMBFF(max_split_size,
                      tray_weight,
                      timing_weight,
                      /*threads=*/1,
                      /*num_paths=*/0,
                      clock_power_weight);
    } catch (...) {
      logger_->redirectStringEnd();
      throw;
    }
    return logger_->redirectStringEnd();
  }

  // A single-bit flop and what its pins connect to.
  struct Flop
  {
    std::string name;
    odb::dbNet* d;
    odb::dbNet* qn;
    odb::dbNet* clk;
    odb::dbModNet* d_mod;
    odb::dbModNet* qn_mod;
    odb::dbModNet* clk_mod;
    odb::dbModule* module;
    bool operator==(const Flop& other) const = default;
  };

  std::vector<Flop> flops() const
  {
    std::vector<Flop> result;
    for (odb::dbInst* inst : block_->getInsts()) {
      if (inst->getMaster()->getLib() == lib_) {
        odb::dbITerm* d = inst->findITerm("D");
        odb::dbITerm* qn = inst->findITerm("QN");
        odb::dbITerm* clk = inst->findITerm("CLK");
        result.push_back({
            .name = inst->getName(),
            .d = d->getNet(),
            .qn = qn->getNet(),
            .clk = clk->getNet(),
            .d_mod = d->getModNet(),
            .qn_mod = qn->getModNet(),
            .clk_mod = clk->getModNet(),
            .module = inst->getModule(),
        });
      }
    }
    return result;
  }

  std::vector<odb::dbInst*> trays() const
  {
    std::vector<odb::dbInst*> result;
    for (odb::dbInst* inst : block_->getInsts()) {
      if (inst->getMaster()->getLib() != lib_) {
        result.push_back(inst);
      }
    }
    return result;
  }

  static int bits(odb::dbInst* tray)
  {
    int count = 0;
    for (odb::dbITerm* iterm : tray->getITerms()) {
      if (iterm->getMTerm()->getName().starts_with('D')) {
        ++count;
      }
    }
    return count;
  }

  static std::string origName(odb::dbITerm* iterm)
  {
    odb::dbStringProperty* prop
        = odb::dbStringProperty::find(iterm, "orig_name");
    return prop ? prop->getValue() : "";
  }

  // The one instance pin on a net, or null if it doesn't have exactly one.
  static odb::dbITerm* onlyITerm(odb::dbNet* net)
  {
    auto iterms = net->getITerms();
    return iterms.size() == 1 ? *iterms.begin() : nullptr;
  }

  // Each flop that is gone has moved into one tray: its D and QN nets (flat
  // and hierarchical) reach
  // the D and QN pins of one slot of a tray in the flop's module, those pins
  // name the flop, and the tray's clock is the flop's clock. Every tray D pin
  // is connected, so the trays hold exactly the flops that are gone.
  void expectClusteredFrom(const std::vector<Flop>& before)
  {
    const std::vector<Flop> after = flops();
    int moved = 0;
    for (const Flop& flop : before) {
      SCOPED_TRACE(flop.name);
      if (block_->findInst(flop.name.c_str()) != nullptr) {
        EXPECT_TRUE(std::ranges::find(after, flop) != after.end());
        continue;
      }
      ++moved;
      odb::dbITerm* d = onlyITerm(flop.d);
      ASSERT_NE(d, nullptr);
      odb::dbInst* tray = d->getInst();
      const std::string slot = d->getMTerm()->getName().substr(1);
      EXPECT_EQ(d->getMTerm()->getName(), "D" + slot);
      EXPECT_EQ(origName(d), flop.name + "/D");
      EXPECT_EQ(d->getModNet(), flop.d_mod);
      if (flop.qn) {
        odb::dbITerm* qn = tray->findITerm(("QN" + slot).c_str());
        ASSERT_NE(qn, nullptr);
        EXPECT_EQ(qn->getNet(), flop.qn);
        EXPECT_EQ(qn->getModNet(), flop.qn_mod);
        EXPECT_EQ(origName(qn), flop.name + "/QN");
      }
      odb::dbITerm* clk = tray->findITerm("CLK");
      ASSERT_NE(clk, nullptr);
      EXPECT_EQ(clk->getNet(), flop.clk);
      EXPECT_EQ(clk->getModNet(), flop.clk_mod);
      EXPECT_EQ(tray->getModule(), flop.module);
      EXPECT_EQ(tray->getPlacementStatus(), odb::dbPlacementStatus::PLACED);
    }

    int slots = 0;
    for (odb::dbInst* tray : trays()) {
      for (odb::dbITerm* iterm : tray->getITerms()) {
        if (iterm->getMTerm()->getName().starts_with('D')) {
          EXPECT_NE(iterm->getNet(), nullptr)
              << tray->getName() << "/" << iterm->getMTerm()->getName();
        }
      }
      slots += bits(tray);
    }
    EXPECT_EQ(slots, moved);
  }

  odb::dbTech* tech_ = nullptr;
  odb::dbLib* lib_ = nullptr;
  odb::dbBlock* block_ = nullptr;
};

TEST_F(ClusterFlopsTest, FourFlopsMoveIntoTrays)
{
  loadTrays();
  loadSquareTray();
  readFourFlops();
  const std::vector<Flop> before = flops();

  clusterFlops(/*max_split_size=*/-1, /*tray_weight=*/40, /*timing_weight=*/1);

  EXPECT_TRUE(flops().empty());
  EXPECT_FALSE(trays().empty());
  expectClusteredFrom(before);
}

TEST_F(ClusterFlopsTest, ActivityMovesToTheTrayPins)
{
  loadTrays();
  readFourFlops();
  const std::vector<Flop> before = flops();
  sta::dbNetwork* network = sta_->getDbNetwork();
  sta::Power* power = sta_->power();
  // A distinct density and duty on each flop's D and QN pins.
  auto density = [](const int flop, const bool qn) {
    return 0.01f * (flop + 1) + (qn ? 0.5f : 0.0f);
  };
  auto duty = [](const int flop, const bool qn) {
    return 0.1f * (flop + 1) + (qn ? 0.05f : 0.0f);
  };
  for (int i = 0; i < std::ssize(before); ++i) {
    odb::dbInst* inst = block_->findInst(before[i].name.c_str());
    power->setUserActivity(network->dbToSta(inst->findITerm("D")),
                           density(i, false),
                           duty(i, false),
                           sta::PwrActivityOrigin::user);
    power->setUserActivity(network->dbToSta(inst->findITerm("QN")),
                           density(i, true),
                           duty(i, true),
                           sta::PwrActivityOrigin::user);
  }

  clusterFlops(/*max_split_size=*/-1, /*tray_weight=*/40, /*timing_weight=*/1);

  ASSERT_TRUE(flops().empty());
  for (int i = 0; i < std::ssize(before); ++i) {
    SCOPED_TRACE(before[i].name);
    odb::dbITerm* d = onlyITerm(before[i].d);
    odb::dbITerm* qn = onlyITerm(before[i].qn);
    ASSERT_NE(d, nullptr);
    ASSERT_NE(qn, nullptr);
    for (const auto [iterm, qn_pin] :
         {std::pair{d, false}, std::pair{qn, true}}) {
      const sta::Pin* pin = network->dbToSta(iterm);
      ASSERT_TRUE(power->hasUserActivity(pin)) << iterm->getName();
      const sta::PwrActivity activity = power->userActivity(pin);
      EXPECT_FLOAT_EQ(activity.density(), density(i, qn_pin));
      EXPECT_FLOAT_EQ(activity.duty(), duty(i, qn_pin));
      EXPECT_EQ(activity.origin(), sta::PwrActivityOrigin::user);
    }
  }
}

TEST_F(ClusterFlopsTest, ScatteredFlopsMostlyMoveIntoTrays)
{
  loadTrays();
  loadSquareTray();
  makeScatteredFlops(100);
  const std::vector<Flop> before = flops();

  clusterFlops(/*max_split_size=*/50, /*tray_weight=*/60, /*timing_weight=*/1);

  // Measured: 16 flops stay single, in 8 2-bit and 17 4-bit trays.
  EXPECT_LT(flops().size() + trays().size(), 60);
  EXPECT_TRUE(std::ranges::any_of(
      trays(), [](odb::dbInst* tray) { return bits(tray) == 4; }));
  expectClusteredFrom(before);
}

TEST_F(ClusterFlopsTest, FlopsWithoutTraysStay)
{
  makeScatteredFlops(100);
  const std::vector<Flop> before = flops();

  const std::string log = clusterFlops(
      /*max_split_size=*/50, /*tray_weight=*/60, /*timing_weight=*/1);

  EXPECT_NE(log.find("GPL-0137"), std::string::npos) << log;
  EXPECT_NE(log.find("GPL-0138"), std::string::npos) << log;
  EXPECT_TRUE(flops() == before);
  EXPECT_TRUE(trays().empty());
}

TEST_F(ClusterFlopsTest, TraysStayInTheModulesOfTheirFlops)
{
  loadTrays();
  readHierarchicalFlops();
  const std::vector<Flop> before = flops();
  std::set<uint32_t> modules;
  for (const Flop& flop : before) {
    modules.insert(flop.module->getId());
  }
  ASSERT_EQ(modules.size(), 2);

  clusterFlops(/*max_split_size=*/-1, /*tray_weight=*/40, /*timing_weight=*/0);

  EXPECT_TRUE(flops().empty());
  expectClusteredFrom(before);
  std::set<uint32_t> tray_modules;
  for (odb::dbInst* tray : trays()) {
    tray_modules.insert(tray->getModule()->getId());
  }
  EXPECT_EQ(tray_modules, modules);

  // The nets on the tray pins are consistent enough to build Steiner trees
  // and wire parasitics. Estimation skips nets with unplaced pins, so the
  // ports get pins on the die edge.
  odb::dbTechLayer* m2 = tech_->findLayer("M2");
  int y = 0;
  for (odb::dbBTerm* bterm : block_->getBTerms()) {
    odb::dbBPin* bpin = odb::dbBPin::create(bterm);
    odb::dbBox::create(bpin, m2, 0, y, 100, y + 100);
    bpin->setPlacementStatus(odb::dbPlacementStatus::PLACED);
    y += 500;
  }
  // The asap7 tech LEF has no layer RC: 1 ohm/um, 0.1 fF/um.
  const sta::Scene* scene = sta_->cmdScene();
  const double res = 1e6;
  const double cap = 1e-10;
  estimate_parasitics_->setHWireSignalRC(tech_, scene, res, cap);
  estimate_parasitics_->setVWireSignalRC(tech_, scene, res, cap);
  estimate_parasitics_->estimateParasitics(est::ParasiticsSrc::kPlacement);

  sta::dbNetwork* network = sta_->getDbNetwork();
  sta::Parasitics* parasitics = scene->parasitics(sta::MinMax::max());
  // Each data net gets a wire model on its driver; the clock is ideal and
  // gets none.
  for (odb::dbInst* tray : trays()) {
    for (odb::dbITerm* iterm : tray->getITerms()) {
      if (iterm->getNet() == nullptr || iterm->getMTerm()->getName() == "CLK"
          || iterm->getSigType().isSupply()) {
        continue;
      }
      const sta::PinSet* drivers
          = network->drivers(network->dbToSta(iterm->getNet()));
      ASSERT_TRUE(drivers != nullptr && drivers->size() == 1)
          << iterm->getName();
      const sta::Parasitic* parasitic = parasitics->findPiElmore(
          *drivers->begin(), sta::RiseFall::rise(), sta::MinMax::max());
      ASSERT_NE(parasitic, nullptr) << iterm->getName();
      float c2 = 0;
      float rpi = 0;
      float c1 = 0;
      parasitics->piModel(parasitic, c2, rpi, c1);
      EXPECT_GT(c1 + c2, 0) << iterm->getName();
    }
  }
}

TEST_F(ClusterFlopsTest, NegativeClockPowerWeightIsRejected)
{
  loadTrays();
  readFourFlops();
  const std::vector<Flop> before = flops();

  EXPECT_THROW(clusterFlops(/*max_split_size=*/-1,
                            /*tray_weight=*/40,
                            /*timing_weight=*/0,
                            /*clock_power_weight=*/-1),
               std::runtime_error);
  EXPECT_TRUE(flops() == before);
}

// The clock-tree power that banking saves outweighs a moderate tray weight:
// without it the eight flops go into 2-bit trays, with it into 4-bit trays.
class ClockPowerWeightTest
    : public ClusterFlopsTest,
      public ::testing::WithParamInterface<std::pair<float, int>>
{
};

INSTANTIATE_TEST_SUITE_P(Weights,
                         ClockPowerWeightTest,
                         ::testing::Values(std::pair{0.0f, 2},
                                           std::pair{3.0f, 4}));

TEST_P(ClockPowerWeightTest, SetsTheTraySize)
{
  const auto [weight, tray_bits] = GetParam();
  loadTrays();
  readHierarchicalFlops();
  const std::vector<Flop> before = flops();

  clusterFlops(/*max_split_size=*/-1,
               /*tray_weight=*/8,
               /*timing_weight=*/0,
               weight);

  EXPECT_TRUE(flops().empty());
  expectClusteredFrom(before);
  ASSERT_FALSE(trays().empty());
  for (odb::dbInst* tray : trays()) {
    EXPECT_EQ(bits(tray), tray_bits) << tray->getName();
  }
}

// Three tight groups of `per_group` flops around far-apart corners, with
// repeated coordinates inside each group.  Flop idx / per_group is the group.
std::vector<Flop> threeGroups(const int per_group)
{
  const Point corners[] = {
      {.x = 0.0f, .y = 0.0f},
      {.x = 1000.0f, .y = 0.0f},
      {.x = 0.0f, .y = 1000.0f},
  };
  std::vector<Flop> flops;
  for (const Point& corner : corners) {
    for (int i = 0; i < per_group; ++i) {
      const Point pt{
          .x = corner.x + static_cast<float>((i * 7) % 5),
          .y = corner.y + static_cast<float>((i * 3) % 4),
      };
      flops.push_back(
          Flop{.pt = pt, .idx = static_cast<int>(flops.size()), .prob = 0.0f});
    }
  }
  return flops;
}

// The groups of the flops in each cluster, which must all be one group.
std::set<int> clusterGroups(const std::vector<std::vector<Flop>>& clusters,
                            const int per_group)
{
  std::set<int> groups;
  for (const std::vector<Flop>& cluster : clusters) {
    std::set<int> in_cluster;
    for (const Flop& flop : cluster) {
      in_cluster.insert(flop.idx / per_group);
    }
    EXPECT_EQ(in_cluster.size(), 1);
    EXPECT_EQ(cluster.size(), per_group);
    groups.insert(in_cluster.begin(), in_cluster.end());
  }
  return groups;
}

// GetKSilh's prefix-sum silhouette matches the definition summed directly:
// for each flop in a cluster of two or more, a is its mean distance to the
// other flops in its cluster and b its distance to the nearest other center,
// and it scores (b - a) / max(a, b); a lone flop scores -1.  The score is the
// mean over all flops, wherever the flops are, negative coordinates included.
TEST_F(MBFFTestFixture, KSilhouetteMatchesDefinition)
{
  for (const float offset : {0.0f, -50.0f}) {
    SCOPED_TRACE(offset);
    std::mt19937 rng(7);  // NOLINT(bugprone-random-generator-seed)
    std::uniform_int_distribution<int> coord(0, 9);
    std::vector<std::vector<Flop>> clusters(4);
    const std::vector<Point> centers = {
        {.x = 5.0f + offset, .y = 5.0f + offset},
        {.x = 20.0f + offset, .y = 6.0f + offset},
        {.x = 6.0f + offset, .y = 25.0f + offset},
        {.x = 30.0f + offset, .y = 30.0f + offset},
    };
    const int sizes[] = {7, 9, 6, 1};
    int idx = 0;
    for (int c = 0; c < 4; ++c) {
      for (int i = 0; i < sizes[c]; ++i) {
        // Coordinates repeat within a cluster: 0 to 9 around its center.
        const Point pt{
            .x = centers[c].x - 4.5f + coord(rng),
            .y = centers[c].y - 4.5f + coord(rng),
        };
        clusters[c].push_back(Flop{.pt = pt, .idx = idx++, .prob = 0.0f});
      }
    }

    const auto dist = [](const Point& a, const Point& b) {
      return std::abs(a.x - b.x) + std::abs(a.y - b.y);
    };
    double total = 0;
    int count = 0;
    for (std::size_t c = 0; c < clusters.size(); ++c) {
      const std::vector<Flop>& cluster = clusters[c];
      count += cluster.size();
      if (cluster.size() < 2) {
        total -= 1;
        continue;
      }
      for (const Flop& flop : cluster) {
        double a = 0;
        for (const Flop& other : cluster) {
          a += dist(flop.pt, other.pt);
        }
        a /= cluster.size() - 1;
        double b = std::numeric_limits<double>::max();
        for (std::size_t k = 0; k < centers.size(); ++k) {
          if (k != c) {
            b = std::min<double>(b, dist(flop.pt, centers[k]));
          }
        }
        total += (b - a) / std::max(a, b);
      }
    }

    EXPECT_NEAR(MBFFTestPeer::GetKSilh(mbff_.get(), clusters, centers),
                total / count,
                1e-5);
  }
}

// Three far-apart groups split into one cluster each, centered on the
// group's mean.
TEST_F(MBFFTestFixture, KMeansSeparatesFarApartGroups)
{
  constexpr int kPerGroup = 6;
  const std::vector<Flop> flops = threeGroups(kPerGroup);
  const std::vector<int> rand_nums = {5, 123456789, 987654321, 42, 31337};
  std::vector<std::vector<Flop>> clusters;
  MBFFTestPeer::KMeans(mbff_.get(), flops, /*knn=*/3, clusters, rand_nums);

  ASSERT_EQ(clusters.size(), 3);
  for (std::vector<Flop>& cluster : clusters) {
    const Point center = cluster.back().pt;
    cluster.pop_back();
    float sum_x = 0;
    float sum_y = 0;
    for (const Flop& flop : cluster) {
      sum_x += flop.pt.x;
      sum_y += flop.pt.y;
    }
    EXPECT_FLOAT_EQ(center.x, sum_x / cluster.size());
    EXPECT_FLOAT_EQ(center.y, sum_y / cluster.size());
  }
  EXPECT_EQ(clusterGroups(clusters, kPerGroup), (std::set<int>{0, 1, 2}));
}

// Decomposing three far-apart groups of 8 into sets of at most 8 flops gives
// back the groups: the silhouette picks 3 clusters, and no two fit together.
TEST_F(MBFFTestFixture, KMeansDecompSplitsFarApartGroups)
{
  constexpr int kPerGroup = 8;
  std::vector<std::vector<Flop>> pointsets;
  MBFFTestPeer::KMeansDecomp(
      mbff_.get(), threeGroups(kPerGroup), /*max_sz=*/kPerGroup, pointsets);

  ASSERT_EQ(pointsets.size(), 3);
  EXPECT_EQ(clusterGroups(pointsets, kPerGroup), (std::set<int>{0, 1, 2}));
}

}  // namespace
}  // namespace gpl
