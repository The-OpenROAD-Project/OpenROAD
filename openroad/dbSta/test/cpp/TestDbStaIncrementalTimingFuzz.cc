// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026, The OpenROAD Authors

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <map>
#include <memory>
#include <queue>
#include <set>
#include <sstream>
#include <string>
#include <utility>
#include <variant>
#include <vector>

#include "ant/AntennaChecker.hh"
#include "db_sta/dbNetwork.hh"
#include "db_sta/dbSta.hh"
#include "dpl/Opendp.h"
#include "est/EstimateParasitics.h"
#include "fuzztest/fuzztest.h"
#include "fuzztest/googletest_fixture_adapter.h"
#include "grt/GlobalRouter.h"
#include "gtest/gtest.h"
#include "odb/db.h"
#include "odb/dbTypes.h"
#include "odb/geom.h"
#include "sta/Clock.hh"
#include "sta/Delay.hh"
#include "sta/Fuzzy.hh"
#include "sta/Graph.hh"
#include "sta/Liberty.hh"
#include "sta/MinMax.hh"
#include "sta/Mode.hh"
#include "sta/NetworkClass.hh"
#include "sta/Scene.hh"
#include "sta/Sdc.hh"
#include "sta/SdcClass.hh"
#include "sta/Transition.hh"
#include "sta/Units.hh"
#include "stt/SteinerTreeBuilder.h"
#include "tst/fixture.h"
#include "utl/ServiceRegistry.h"

namespace sta {
namespace {

constexpr int kDbuPerMicron = 2000;
constexpr int kDieMaxDbu = 100 * kDbuPerMicron;  // 100 um x 100 um die

// ---------------------------------------------------------------------------
// Custom FuzzTest domain: circuit mutation moves
// ---------------------------------------------------------------------------

// Resize or change logic function of an existing instance to a pin-compatible
// Nangate45 master (covers both arc-equivalent and non-arc-equivalent swaps).
struct SwapMasterMove
{
  uint16_t inst_index;
  uint8_t variant_index;
};

// Insert a buffer or inverter on a non-clock signal net, moving a non-empty
// subset of its load pins onto the newly created output net.
struct InsertBufferMove
{
  uint16_t net_index;
  uint8_t master_index;
  uint8_t load_mask;
  int32_t dx;
  int32_t dy;
};

// Bypass and destroy an existing 1-input buffer/inverter whose output net does
// not drive a primary output port.
struct RemoveBufferMove
{
  uint16_t inst_index;
};

// Swap the A1 and A2 input net connections of a 2-input combinational gate.
struct SwapInputPinsMove
{
  uint16_t inst_index;
};

// Disconnect an input pin of a combinational gate and reconnect it to another
// acyclic signal net.
struct RewireLoadPinMove
{
  uint16_t inst_index;
  uint8_t input_pin_index;
  uint16_t target_net_index;
};

// Attach a new hanging load gate to an existing signal net (changes load cap
// without adding a timing path).
struct AddLoadGateMove
{
  uint16_t net_index;
  uint8_t master_index;
  int32_t x;
  int32_t y;
};

// Relocate an instance and incrementally invalidate/re-estimate parasitics on
// its incident nets.
struct MoveInstMove
{
  uint16_t inst_index;
  int32_t x;
  int32_t y;
};

// Move a combinational leaf instance into another dbModule (top, sub_a, sub_b)
// to exercise hierarchical reparenting and dbSdcNetwork path-cache updates.
struct ReparentInstMove
{
  uint16_t inst_index;
  uint8_t module_index;
};

// Trigger an intermediate incremental timing update mid-sequence to test
// interleaved mutation + incremental query patterns.
struct QueryTimingMove
{
  bool query_requireds;
};

using CircuitMove = std::variant<SwapMasterMove,
                                 InsertBufferMove,
                                 RemoveBufferMove,
                                 SwapInputPinsMove,
                                 RewireLoadPinMove,
                                 AddLoadGateMove,
                                 MoveInstMove,
                                 ReparentInstMove,
                                 QueryTimingMove>;

auto SwapMasterMoveDomain()
{
  return fuzztest::StructOf<SwapMasterMove>(fuzztest::InRange<uint16_t>(0, 64),
                                            fuzztest::InRange<uint8_t>(0, 15));
}

auto InsertBufferMoveDomain()
{
  return fuzztest::StructOf<InsertBufferMove>(
      fuzztest::InRange<uint16_t>(0, 64),
      fuzztest::InRange<uint8_t>(0, 4),
      fuzztest::InRange<uint8_t>(1, 255),
      fuzztest::InRange<int32_t>(-20000, 20000),
      fuzztest::InRange<int32_t>(-20000, 20000));
}

auto RemoveBufferMoveDomain()
{
  return fuzztest::StructOf<RemoveBufferMove>(
      fuzztest::InRange<uint16_t>(0, 64));
}

auto SwapInputPinsMoveDomain()
{
  return fuzztest::StructOf<SwapInputPinsMove>(
      fuzztest::InRange<uint16_t>(0, 64));
}

auto RewireLoadPinMoveDomain()
{
  return fuzztest::StructOf<RewireLoadPinMove>(
      fuzztest::InRange<uint16_t>(0, 64),
      fuzztest::InRange<uint8_t>(0, 1),
      fuzztest::InRange<uint16_t>(0, 64));
}

auto AddLoadGateMoveDomain()
{
  return fuzztest::StructOf<AddLoadGateMove>(
      fuzztest::InRange<uint16_t>(0, 64),
      fuzztest::InRange<uint8_t>(0, 4),
      fuzztest::InRange<int32_t>(0, kDieMaxDbu),
      fuzztest::InRange<int32_t>(0, kDieMaxDbu));
}

auto MoveInstMoveDomain()
{
  return fuzztest::StructOf<MoveInstMove>(
      fuzztest::InRange<uint16_t>(0, 64),
      fuzztest::InRange<int32_t>(0, kDieMaxDbu),
      fuzztest::InRange<int32_t>(0, kDieMaxDbu));
}

auto ReparentInstMoveDomain()
{
  return fuzztest::StructOf<ReparentInstMove>(
      fuzztest::InRange<uint16_t>(0, 64), fuzztest::InRange<uint8_t>(0, 2));
}

auto QueryTimingMoveDomain()
{
  return fuzztest::StructOf<QueryTimingMove>(fuzztest::Arbitrary<bool>());
}

auto CircuitMoveDomain()
{
  return fuzztest::VariantOf(SwapMasterMoveDomain(),
                             InsertBufferMoveDomain(),
                             RemoveBufferMoveDomain(),
                             SwapInputPinsMoveDomain(),
                             RewireLoadPinMoveDomain(),
                             AddLoadGateMoveDomain(),
                             MoveInstMoveDomain(),
                             ReparentInstMoveDomain(),
                             QueryTimingMoveDomain());
}

auto MoveSequenceDomain()
{
  return fuzztest::VectorOf(CircuitMoveDomain()).WithMinSize(1).WithMaxSize(25);
}

// ---------------------------------------------------------------------------
// Timing snapshot & comparison helpers
// ---------------------------------------------------------------------------

struct VertexKey
{
  std::string pin_name;
  bool is_driver;

  auto operator<=>(const VertexKey&) const = default;
};

struct VertexTiming
{
  // Indexed by [rf_idx][mm_idx] where rf: 0=rise, 1=fall; mm: 0=min, 1=max.
  float slew[2][2]{};
  float arrival[2][2]{};
  float required[2][2]{};
  float slack[2][2]{};
};

struct TimingSnapshot
{
  float wns_min = 0.0f;
  float wns_max = 0.0f;
  float tns_min = 0.0f;
  float tns_max = 0.0f;
  // Per-scene WNS/TNS keyed by scene name.
  std::map<std::string, std::array<float, 4>> scene_summary;
  std::map<VertexKey, VertexTiming> vertices;
};

// OpenSTA uses seconds internally; fuzzyEqual checks 1e-6 relative error on
// non-zero values, which can flag sub-femtosecond float/pruning noise after
// multi-stage propagation or near-zero slack subtraction. Pairing fuzzyEqual
// with a 10 fs (0.01 ps) absolute floor eliminates noise while still catching
// any real incremental timing bug.
constexpr float kAbsTolSec = 1e-14f;

bool isFiniteTiming(float v)
{
  return std::isfinite(v) && !fuzzyInf(v);
}

bool timingValuesMatch(float inc, float full)
{
  if (std::isnan(inc) || std::isnan(full)) {
    return false;
  }
  const bool inc_fin = isFiniteTiming(inc);
  const bool full_fin = isFiniteTiming(full);
  if (inc_fin != full_fin) {
    return false;
  }
  if (!inc_fin) {
    // Both are +/- INF; check they have the same sign.
    return (inc > 0.0f) == (full > 0.0f);
  }
  return fuzzyEqual(inc, full) || std::abs(inc - full) <= kAbsTolSec;
}

std::string formatTimingPs(float sec)
{
  std::ostringstream oss;
  if (std::isnan(sec)) {
    oss << "NaN";
  } else if (!isFiniteTiming(sec)) {
    oss << (sec >= 0.0f ? "+INF" : "-INF");
  } else {
    oss << (sec * 1e12f) << " ps";
  }
  return oss.str();
}

// ---------------------------------------------------------------------------
// Base fixture (reuses loaded Nangate45 technology/liberty across iterations)
// ---------------------------------------------------------------------------

class DbStaIncrementalTimingBase : public tst::Fixture
{
 public:
  DbStaIncrementalTimingBase()
      : stt_(&logger_),
        service_registry_(&logger_),
        dp_(db_.get(), &logger_),
        ant_(db_.get(), &logger_),
        grt_(&logger_,
             &service_registry_,
             &stt_,
             db_.get(),
             sta_.get(),
             &ant_,
             &dp_)
  {
    const std::string fast_lib
        = getFilePath("_main/openroad/dbSta/test/Nangate45/Nangate45_fast.lib");
    const std::string slow_lib
        = getFilePath("_main/openroad/dbSta/test/Nangate45/Nangate45_slow.lib");
    sta_->readLiberty(fast_lib, /*infer_latches=*/false);
    sta_->readLiberty(slow_lib, /*infer_latches=*/false);
    sta_->makeScene("fast", "default", {fast_lib}, {fast_lib}, "", "");
    sta_->makeScene("slow", "default", {slow_lib}, {slow_lib}, "", "");
    sta_->setCmdScene(sta_->findScene("slow"));
    loadTechAndLib("Nangate45",
                   "Nangate45",
                   "_main/openroad/dbSta/test/Nangate45/Nangate45.lef");
    db_->setLogger(&logger_);
    db_network_ = sta_->getDbNetwork();
    db_network_->setHierarchy();
  }

  void IncrementalMatchesFullTiming(const std::vector<CircuitMove>& moves);

 protected:
  void resetBaseCircuit();
  void bindStaToBlock();
  void applySdcConstraints();
  void initParasitics();
  void applyMove(const CircuitMove& move);
  void applySwapMaster(const SwapMasterMove& move);
  void applyInsertBuffer(const InsertBufferMove& move);
  void applyRemoveBuffer(const RemoveBufferMove& move);
  void applySwapInputPins(const SwapInputPinsMove& move);
  void applyRewireLoadPin(const RewireLoadPinMove& move);
  void applyAddLoadGate(const AddLoadGateMove& move);
  void applyMoveInst(const MoveInstMove& move);
  void applyReparentInst(const ReparentInstMove& move);
  void applyQueryTiming(const QueryTimingMove& move);

  TimingSnapshot captureTimingSnapshot();
  void compareSnapshots(const TimingSnapshot& inc,
                        const TimingSnapshot& full,
                        const std::vector<CircuitMove>& moves);

  bool isClockNet(const odb::dbNet* net) const;
  bool isClockInst(const odb::dbInst* inst) const;
  bool isSequential(const odb::dbInst* inst) const;
  bool wouldCreateCombinationalLoop(const odb::dbInst* target_inst,
                                    const odb::dbNet* candidate_net) const;
  std::vector<odb::dbInst*> sortedInstances() const;
  std::vector<odb::dbNet*> sortedAllNets() const;
  std::vector<odb::dbNet*> sortedSignalNets() const;
  odb::dbObject* findNetDriver(odb::dbNet* net) const;
  odb::dbInst* createPlacedInst(const char* master_name,
                                const std::string& name,
                                int x,
                                int y,
                                odb::dbModule* parent_mod = nullptr);
  void createPlacedBTerm(const char* name,
                         odb::dbIoType io_type,
                         odb::dbNet* net,
                         int x,
                         int y);
  void invalidateIncidentNetParasitics(odb::dbInst* inst);

  odb::dbBlock* block_ = nullptr;
  odb::dbModule* sub_a_mod_ = nullptr;
  odb::dbModule* sub_b_mod_ = nullptr;
  dbNetwork* db_network_ = nullptr;
  stt::SteinerTreeBuilder stt_;
  utl::ServiceRegistry service_registry_;
  dpl::Opendp dp_;
  ant::AntennaChecker ant_;
  grt::GlobalRouter grt_;
  std::unique_ptr<est::EstimateParasitics> ep_;
  int unique_id_ = 0;
};

odb::dbInst* DbStaIncrementalTimingBase::createPlacedInst(
    const char* master_name,
    const std::string& name,
    int x,
    int y,
    odb::dbModule* parent_mod)
{
  odb::dbMaster* master = db_->findMaster(master_name);
  EXPECT_NE(master, nullptr) << "Missing master " << master_name;
  if (master == nullptr) {
    return nullptr;
  }
  odb::dbInst* inst = odb::dbInst::create(
      block_, master, name.c_str(), /*physical_only=*/false, parent_mod);
  inst->setLocation(std::clamp(x, 0, kDieMaxDbu), std::clamp(y, 0, kDieMaxDbu));
  inst->setPlacementStatus(odb::dbPlacementStatus::PLACED);
  return inst;
}

void DbStaIncrementalTimingBase::createPlacedBTerm(const char* name,
                                                   odb::dbIoType io_type,
                                                   odb::dbNet* net,
                                                   int x,
                                                   int y)
{
  odb::dbBTerm* bterm = odb::dbBTerm::create(net, name);
  bterm->setIoType(io_type);
  odb::dbBPin* bpin = odb::dbBPin::create(bterm);
  odb::dbTechLayer* metal2 = db_->getTech()->findLayer("metal2");
  odb::dbBox::create(bpin, metal2, x, y, x + 200, y + 200);
  bpin->setPlacementStatus(odb::dbPlacementStatus::PLACED);
}

void DbStaIncrementalTimingBase::resetBaseCircuit()
{
  unique_id_ = 0;
  ep_.reset();
  if (block_ != nullptr) {
    for (odb::dbModule* mod : block_->getModules()) {
      if (mod != block_->getTopModule()) {
        db_network_->unregisterHierModule(db_network_->dbToSta(mod));
      }
    }
  }
  sta_->clear();

  if (odb::dbChip* old_chip = db_->getChip()) {
    odb::dbChip::destroy(old_chip);
  }
  block_ = nullptr;
  sub_a_mod_ = nullptr;
  sub_b_mod_ = nullptr;

  odb::dbChip* chip = odb::dbChip::create(db_.get(), db_->getTech());
  block_ = odb::dbBlock::create(chip, "top");
  block_->setDefUnits(kDbuPerMicron);
  block_->setDieArea(odb::Rect(0, 0, kDieMaxDbu, kDieMaxDbu));

  odb::dbModule* top_mod = block_->getTopModule();
  sub_a_mod_ = odb::dbModule::create(block_, "sub_a_mod");
  sub_b_mod_ = odb::dbModule::create(block_, "sub_b_mod");
  odb::dbModInst* sub_a = odb::dbModInst::create(top_mod, sub_a_mod_, "sub_a");
  odb::dbModInst* sub_b = odb::dbModInst::create(top_mod, sub_b_mod_, "sub_b");

  // Helper to create a flat dbNet + paired dbModNet in a given module.
  auto make_hier_net
      = [&](const char* flat_name,
            odb::dbModule* mod,
            const char* mod_name) -> std::pair<odb::dbNet*, odb::dbModNet*> {
    odb::dbNet* net = odb::dbNet::create(block_, flat_name);
    odb::dbModNet* mnet = odb::dbModNet::create(mod, mod_name);
    return {net, mnet};
  };

  // Primary ports & nets (each has a top-level dbModNet, matching
  // read_verilog).
  auto [clk, m_clk] = make_hier_net("clk", top_mod, "clk");
  auto [clk_mid, m_clk_mid] = make_hier_net("clk_mid", top_mod, "clk_mid");
  auto [clk_launch, m_clk_launch]
      = make_hier_net("clk_launch", top_mod, "clk_launch");
  auto [clk_capture, m_clk_capture]
      = make_hier_net("clk_capture", top_mod, "clk_capture");
  auto [in0, m_in0] = make_hier_net("in0", top_mod, "in0");
  auto [in1, m_in1] = make_hier_net("in1", top_mod, "in1");
  auto [in2, m_in2] = make_hier_net("in2", top_mod, "in2");
  auto [in3, m_in3] = make_hier_net("in3", top_mod, "in3");
  auto [out0, m_out0] = make_hier_net("out0", top_mod, "out0");
  auto [out1, m_out1] = make_hier_net("out1", top_mod, "out1");
  auto [out2, m_out2] = make_hier_net("out2", top_mod, "out2");
  auto [out3, m_out3] = make_hier_net("out3", top_mod, "out3");

  auto make_bterm = [&](const char* name,
                        odb::dbIoType io_type,
                        odb::dbNet* net,
                        odb::dbModNet* mnet,
                        int x,
                        int y) {
    createPlacedBTerm(name, io_type, net, x, y);
    block_->findBTerm(name)->connect(mnet);
  };
  make_bterm("clk", odb::dbIoType::INPUT, clk, m_clk, 0, 50000);
  make_bterm("in0", odb::dbIoType::INPUT, in0, m_in0, 0, 20000);
  make_bterm("in1", odb::dbIoType::INPUT, in1, m_in1, 0, 40000);
  make_bterm("in2", odb::dbIoType::INPUT, in2, m_in2, 0, 60000);
  make_bterm("in3", odb::dbIoType::INPUT, in3, m_in3, 0, 80000);
  make_bterm("out0", odb::dbIoType::OUTPUT, out0, m_out0, kDieMaxDbu, 20000);
  make_bterm("out1", odb::dbIoType::OUTPUT, out1, m_out1, kDieMaxDbu, 40000);
  make_bterm("out2", odb::dbIoType::OUTPUT, out2, m_out2, kDieMaxDbu, 60000);
  make_bterm("out3", odb::dbIoType::OUTPUT, out3, m_out3, kDieMaxDbu, 80000);

  // 2-level propagated clock buffer tree.
  auto make_1in = [&](const char* master,
                      const char* name,
                      odb::dbNet* a_net,
                      odb::dbModNet* a_mnet,
                      const char* out_pin,
                      odb::dbNet* out_net,
                      odb::dbModNet* out_mnet,
                      int x,
                      int y,
                      odb::dbModule* parent_mod = nullptr) {
    odb::dbInst* g = createPlacedInst(master, name, x, y, parent_mod);
    g->findITerm("A")->connect(a_net);
    g->findITerm("A")->connect(a_mnet);
    g->findITerm(out_pin)->connect(out_net);
    g->findITerm(out_pin)->connect(out_mnet);
    return g;
  };
  make_1in(
      "BUF_X4", "clk_buf0", clk, m_clk, "Z", clk_mid, m_clk_mid, 10000, 50000);
  make_1in("BUF_X2",
           "clk_buf_launch",
           clk_mid,
           m_clk_mid,
           "Z",
           clk_launch,
           m_clk_launch,
           12000,
           30000);
  make_1in("BUF_X2",
           "clk_buf_capture",
           clk_mid,
           m_clk_mid,
           "Z",
           clk_capture,
           m_clk_capture,
           85000,
           35000);

  // Internal signal nets.
  auto [q0, m_q0] = make_hier_net("q0", top_mod, "q0");
  auto [q1, m_q1] = make_hier_net("q1", top_mod, "q1");
  auto [q2, m_q2] = make_hier_net("q2", top_mod, "q2");
  auto [q3, m_q3] = make_hier_net("q3", top_mod, "q3");
  auto [n_b0, m_b0] = make_hier_net("sub_a/n_b0", sub_a_mod_, "n_b0");
  auto [n_b1, m_b1] = make_hier_net("sub_a/n_b1", sub_a_mod_, "n_b1");
  auto [n_i0, m_i0] = make_hier_net("sub_a/n_i0", sub_a_mod_, "n_i0");
  auto [n_i1, m_i1] = make_hier_net("sub_a/n_i1", sub_a_mod_, "n_i1");
  auto [n_g0, m_g0] = make_hier_net("n_g0", top_mod, "n_g0");
  auto [n_g1, m_g1] = make_hier_net("n_g1", top_mod, "n_g1");
  auto [n_g2, m_g2] = make_hier_net("n_g2", top_mod, "n_g2");
  auto [n_g3, m_g3] = make_hier_net("n_g3", top_mod, "n_g3");
  auto [n_s0, m_s0] = make_hier_net("n_s0", top_mod, "n_s0");
  auto [n_s1, m_s1] = make_hier_net("n_s1", top_mod, "n_s1");

  // Helper to wire a hierarchical port boundary (dbModBTerm/dbModITerm +
  // dbModNet on both parent and child modules).
  auto wire_hier_port = [&](odb::dbModInst* mod_inst,
                            odb::dbModule* child_mod,
                            const char* port_name,
                            odb::dbIoType io_type,
                            odb::dbModNet* top_mnet) -> odb::dbModNet* {
    odb::dbModBTerm* mbt = odb::dbModBTerm::create(child_mod, port_name);
    mbt->setIoType(io_type);
    odb::dbModITerm* mit = odb::dbModITerm::create(mod_inst, port_name, mbt);
    mit->setChildModBTerm(mbt);
    mbt->setParentModITerm(mit);
    mit->connect(top_mnet);
    odb::dbModNet* child_mnet = odb::dbModNet::create(child_mod, port_name);
    mbt->connect(child_mnet);
    return child_mnet;
  };

  odb::dbModNet* sub_a_i0
      = wire_hier_port(sub_a, sub_a_mod_, "i0", odb::dbIoType::INPUT, m_q0);
  odb::dbModNet* sub_a_i1
      = wire_hier_port(sub_a, sub_a_mod_, "i1", odb::dbIoType::INPUT, m_q1);
  odb::dbModNet* sub_a_i2
      = wire_hier_port(sub_a, sub_a_mod_, "i2", odb::dbIoType::INPUT, m_q2);
  odb::dbModNet* sub_a_i3
      = wire_hier_port(sub_a, sub_a_mod_, "i3", odb::dbIoType::INPUT, m_q3);
  odb::dbModNet* sub_a_o0
      = wire_hier_port(sub_a, sub_a_mod_, "o0", odb::dbIoType::OUTPUT, m_g0);
  odb::dbModNet* sub_a_o1
      = wire_hier_port(sub_a, sub_a_mod_, "o1", odb::dbIoType::OUTPUT, m_g1);
  odb::dbModNet* sub_a_o2
      = wire_hier_port(sub_a, sub_a_mod_, "o2", odb::dbIoType::OUTPUT, m_g2);
  odb::dbModNet* sub_a_o3
      = wire_hier_port(sub_a, sub_a_mod_, "o3", odb::dbIoType::OUTPUT, m_g3);

  odb::dbModNet* sub_b_g0
      = wire_hier_port(sub_b, sub_b_mod_, "g0", odb::dbIoType::INPUT, m_g0);
  odb::dbModNet* sub_b_g1
      = wire_hier_port(sub_b, sub_b_mod_, "g1", odb::dbIoType::INPUT, m_g1);
  odb::dbModNet* sub_b_g2
      = wire_hier_port(sub_b, sub_b_mod_, "g2", odb::dbIoType::INPUT, m_g2);
  odb::dbModNet* sub_b_g3
      = wire_hier_port(sub_b, sub_b_mod_, "g3", odb::dbIoType::INPUT, m_g3);
  odb::dbModNet* sub_b_s0
      = wire_hier_port(sub_b, sub_b_mod_, "s0", odb::dbIoType::OUTPUT, m_s0);
  odb::dbModNet* sub_b_s1
      = wire_hier_port(sub_b, sub_b_mod_, "s1", odb::dbIoType::OUTPUT, m_s1);
  odb::dbModNet* sub_b_o2
      = wire_hier_port(sub_b, sub_b_mod_, "o2", odb::dbIoType::OUTPUT, m_out2);
  odb::dbModNet* sub_b_o3
      = wire_hier_port(sub_b, sub_b_mod_, "o3", odb::dbIoType::OUTPUT, m_out3);

  // Stage 0: Launch flops (in top module, clocked by clk_launch).
  auto make_dff = [&](const char* name,
                      odb::dbNet* clk_net,
                      odb::dbModNet* clk_mnet,
                      odb::dbNet* d_net,
                      odb::dbModNet* d_mnet,
                      odb::dbNet* q_net,
                      odb::dbModNet* q_mnet,
                      int x,
                      int y) {
    odb::dbInst* ff = createPlacedInst("DFF_X1", name, x, y);
    ff->findITerm("CK")->connect(clk_net);
    ff->findITerm("CK")->connect(clk_mnet);
    ff->findITerm("D")->connect(d_net);
    ff->findITerm("D")->connect(d_mnet);
    ff->findITerm("Q")->connect(q_net);
    ff->findITerm("Q")->connect(q_mnet);
    return ff;
  };
  make_dff(
      "ff_in0", clk_launch, m_clk_launch, in0, m_in0, q0, m_q0, 15000, 20000);
  make_dff(
      "ff_in1", clk_launch, m_clk_launch, in1, m_in1, q1, m_q1, 15000, 40000);
  make_dff(
      "ff_in2", clk_launch, m_clk_launch, in2, m_in2, q2, m_q2, 15000, 60000);
  make_dff(
      "ff_in3", clk_launch, m_clk_launch, in3, m_in3, q3, m_q3, 15000, 80000);

  // Stage 1: Buffers and inverters inside sub_a.
  make_1in("BUF_X1",
           "sub_a/buf0",
           q0,
           sub_a_i0,
           "Z",
           n_b0,
           m_b0,
           35000,
           20000,
           sub_a_mod_);
  make_1in("BUF_X2",
           "sub_a/buf1",
           q1,
           sub_a_i1,
           "Z",
           n_b1,
           m_b1,
           35000,
           40000,
           sub_a_mod_);
  make_1in("INV_X1",
           "sub_a/inv0",
           q2,
           sub_a_i2,
           "ZN",
           n_i0,
           m_i0,
           35000,
           60000,
           sub_a_mod_);
  make_1in("INV_X2",
           "sub_a/inv1",
           q3,
           sub_a_i3,
           "ZN",
           n_i1,
           m_i1,
           35000,
           80000,
           sub_a_mod_);

  // Stage 2: 2-input gates with reconvergent fanout inside sub_a.
  auto make_2in = [&](const char* master,
                      const char* name,
                      odb::dbNet* a1_net,
                      odb::dbModNet* a1_mnet,
                      odb::dbNet* a2_net,
                      odb::dbModNet* a2_mnet,
                      odb::dbNet* zn_net,
                      odb::dbModNet* zn_mnet,
                      int x,
                      int y,
                      odb::dbModule* parent_mod = nullptr) {
    odb::dbInst* g = createPlacedInst(master, name, x, y, parent_mod);
    g->findITerm("A1")->connect(a1_net);
    g->findITerm("A1")->connect(a1_mnet);
    g->findITerm("A2")->connect(a2_net);
    g->findITerm("A2")->connect(a2_mnet);
    g->findITerm("ZN")->connect(zn_net);
    g->findITerm("ZN")->connect(zn_mnet);
    return g;
  };
  make_2in("NAND2_X1",
           "sub_a/nand0",
           n_b0,
           m_b0,
           n_b1,
           m_b1,
           n_g0,
           sub_a_o0,
           55000,
           20000,
           sub_a_mod_);
  make_2in("NOR2_X1",
           "sub_a/nor0",
           n_b1,
           m_b1,
           n_i0,
           m_i0,
           n_g1,
           sub_a_o1,
           55000,
           40000,
           sub_a_mod_);
  make_2in("AND2_X1",
           "sub_a/and0",
           n_i0,
           m_i0,
           n_i1,
           m_i1,
           n_g2,
           sub_a_o2,
           55000,
           60000,
           sub_a_mod_);
  make_2in("OR2_X1",
           "sub_a/or0",
           n_b0,
           m_b0,
           n_i1,
           m_i1,
           n_g3,
           sub_a_o3,
           55000,
           80000,
           sub_a_mod_);

  // Stage 3: Second combinational level inside sub_b.
  make_2in("NAND2_X2",
           "sub_b/nand1",
           n_g0,
           sub_b_g0,
           n_g1,
           sub_b_g1,
           n_s0,
           sub_b_s0,
           75000,
           30000,
           sub_b_mod_);
  make_2in("NOR2_X2",
           "sub_b/nor1",
           n_g2,
           sub_b_g2,
           n_g3,
           sub_b_g3,
           n_s1,
           sub_b_s1,
           75000,
           70000,
           sub_b_mod_);
  make_1in("BUF_X1",
           "sub_b/buf2",
           n_g1,
           sub_b_g1,
           "Z",
           out2,
           sub_b_o2,
           85000,
           55000,
           sub_b_mod_);
  make_1in("INV_X1",
           "sub_b/inv2",
           n_g3,
           sub_b_g3,
           "ZN",
           out3,
           sub_b_o3,
           85000,
           80000,
           sub_b_mod_);

  // Stage 4: Capture flops in top module (clocked by clk_capture).
  make_dff("ff_out0",
           clk_capture,
           m_clk_capture,
           n_s0,
           m_s0,
           out0,
           m_out0,
           90000,
           25000);
  make_dff("ff_out1",
           clk_capture,
           m_clk_capture,
           n_s1,
           m_s1,
           out1,
           m_out1,
           90000,
           45000);

  // Bind dbSta to the freshly created block.
  bindStaToBlock();
  applySdcConstraints();
  sta_->ensureGraph();
  sta_->ensureLevelized();
  initParasitics();

  // Compute baseline full timing before applying incremental moves.
  sta_->updateTiming(/*full=*/true);
  sta_->findRequireds();
}

void DbStaIncrementalTimingBase::bindStaToBlock()
{
  sta_->postReadDef(block_);
  db_network_->setHierarchy();
  for (odb::dbModule* mod : block_->getModules()) {
    if (mod != block_->getTopModule()) {
      db_network_->registerHierModule(db_network_->dbToSta(mod));
    }
  }
}

void DbStaIncrementalTimingBase::applySdcConstraints()
{
  // SDC constraints: clock, varied input/output delays, slews, output loads.
  Cell* top_cell = db_network_->cell(db_network_->topInstance());
  Port* clk_port = db_network_->findPort(top_cell, "clk");
  Pin* clk_pin = db_network_->findPin(db_network_->topInstance(), clk_port);
  PinSet clk_pins(db_network_);
  clk_pins.insert(clk_pin);

  const double period = sta_->units()->timeUnit()->userToSta(0.5);  // 0.5 ns
  FloatSeq waveform;
  waveform.push_back(0.0f);
  waveform.push_back(static_cast<float>(period / 2.0));
  sta_->makeClock("clk",
                  clk_pins,
                  /*add_to_pins=*/false,
                  static_cast<float>(period),
                  waveform,
                  /*comment=*/"",
                  sta_->cmdMode());

  Sdc* sdc = sta_->cmdMode()->sdc();
  Clock* sdc_clk = sdc->findClock("clk");
  sta_->setPropagatedClock(sdc_clk, sta_->cmdMode());
  const RiseFallBoth* rf = RiseFallBoth::riseFall();
  const RiseFall* clk_rf = RiseFall::rise();

  int io_idx = 0;
  for (odb::dbBTerm* bterm : block_->getBTerms()) {
    Pin* pin = db_network_->dbToSta(bterm);
    if (pin == nullptr || sdc->isClock(pin)) {
      continue;
    }
    Port* port = db_network_->port(pin);
    const float delay_ns = 0.04f + 0.02f * static_cast<float>(io_idx % 4);
    const float delay_sta
        = static_cast<float>(sta_->units()->timeUnit()->userToSta(delay_ns));
    if (bterm->getIoType() == odb::dbIoType::INPUT) {
      sta_->setInputDelay(pin,
                          rf,
                          sdc_clk,
                          clk_rf,
                          nullptr,
                          false,
                          false,
                          MinMaxAll::all(),
                          true,
                          delay_sta,
                          sdc);
      const float slew_sta
          = static_cast<float>(sta_->units()->timeUnit()->userToSta(0.03));
      sta_->setInputSlew(port, rf, MinMaxAll::all(), slew_sta, sdc);
    } else if (bterm->getIoType() == odb::dbIoType::OUTPUT) {
      sta_->setOutputDelay(pin,
                           rf,
                           sdc_clk,
                           clk_rf,
                           nullptr,
                           false,
                           false,
                           MinMaxAll::all(),
                           true,
                           delay_sta,
                           sdc);
      // 5 fF external output pin load.
      sta_->setPortExtPinCap(port, rf, MinMaxAll::all(), 5e-15f, sdc);
    }
    ++io_idx;
  }
}

void DbStaIncrementalTimingBase::initParasitics()
{
  // Configure realistic Nangate45 metal2/metal3 wire RC per corner scene
  // (fast scene gets lower RC, slow scene gets higher RC).
  ep_ = std::make_unique<est::EstimateParasitics>(
      &logger_, &service_registry_, db_.get(), sta_.get(), &stt_, &grt_);
  odb::dbTech* tech = db_->getTech();
  for (Scene* scene : sta_->scenes()) {
    const double scale = (scene->name() == "fast") ? 0.8 : 1.2;
    ep_->setHWireSignalRC(tech, scene, 3.574e6 * scale, 8.081e-11 * scale);
    ep_->setVWireSignalRC(tech, scene, 3.574e6 * scale, 7.516e-11 * scale);
    ep_->setHWireClkRC(tech, scene, 1.502e6 * scale, 9.663e-11 * scale);
    ep_->setVWireClkRC(tech, scene, 1.502e6 * scale, 8.394e-11 * scale);
  }
  ep_->setIncrementalParasiticsEnabled(true);
  ep_->estimateWireParasitics();
}

bool DbStaIncrementalTimingBase::isClockNet(const odb::dbNet* net) const
{
  if (net == nullptr) {
    return false;
  }
  auto clk_nets = sta_->findClkNets();
  return clk_nets.find(const_cast<odb::dbNet*>(net)) != clk_nets.end();
}

bool DbStaIncrementalTimingBase::isClockInst(const odb::dbInst* inst) const
{
  if (inst == nullptr || isSequential(inst)) {
    return false;
  }
  for (odb::dbITerm* it : inst->getITerms()) {
    if (it->getIoType() == odb::dbIoType::INPUT && isClockNet(it->getNet())) {
      return true;
    }
  }
  return false;
}

bool DbStaIncrementalTimingBase::isSequential(const odb::dbInst* inst) const
{
  if (inst == nullptr) {
    return false;
  }
  const std::string master_name = inst->getMaster()->getName();
  return master_name.rfind("DFF_", 0) == 0;
}

std::vector<odb::dbInst*> DbStaIncrementalTimingBase::sortedInstances() const
{
  std::vector<odb::dbInst*> insts;
  for (odb::dbInst* inst : block_->getInsts()) {
    insts.push_back(inst);
  }
  std::sort(insts.begin(),
            insts.end(),
            [](const odb::dbInst* a, const odb::dbInst* b) {
              return a->getName() < b->getName();
            });
  return insts;
}

std::vector<odb::dbNet*> DbStaIncrementalTimingBase::sortedAllNets() const
{
  std::vector<odb::dbNet*> nets;
  for (odb::dbNet* net : block_->getNets()) {
    nets.push_back(net);
  }
  std::sort(
      nets.begin(), nets.end(), [](const odb::dbNet* a, const odb::dbNet* b) {
        return a->getName() < b->getName();
      });
  return nets;
}

std::vector<odb::dbNet*> DbStaIncrementalTimingBase::sortedSignalNets() const
{
  std::vector<odb::dbNet*> nets;
  for (odb::dbNet* net : block_->getNets()) {
    if (!isClockNet(net)) {
      nets.push_back(net);
    }
  }
  std::sort(
      nets.begin(), nets.end(), [](const odb::dbNet* a, const odb::dbNet* b) {
        return a->getName() < b->getName();
      });
  return nets;
}

odb::dbObject* DbStaIncrementalTimingBase::findNetDriver(odb::dbNet* net) const
{
  if (net == nullptr) {
    return nullptr;
  }
  for (odb::dbBTerm* bt : net->getBTerms()) {
    if (bt->getIoType() == odb::dbIoType::INPUT) {
      return bt;
    }
  }
  for (odb::dbITerm* it : net->getITerms()) {
    if (it->getIoType() == odb::dbIoType::OUTPUT) {
      return it;
    }
  }
  return nullptr;
}

void DbStaIncrementalTimingBase::invalidateIncidentNetParasitics(
    odb::dbInst* inst)
{
  for (odb::dbITerm* iterm : inst->getITerms()) {
    if (odb::dbNet* net = iterm->getNet()) {
      ep_->parasiticsInvalid(net);
    }
  }
}

bool DbStaIncrementalTimingBase::wouldCreateCombinationalLoop(
    const odb::dbInst* target_inst,
    const odb::dbNet* candidate_net) const
{
  if (target_inst == nullptr || candidate_net == nullptr) {
    return true;
  }
  // BFS forward from target_inst's output nets through combinational gates.
  std::queue<const odb::dbNet*> q;
  std::set<const odb::dbNet*> visited;
  for (odb::dbITerm* iterm : target_inst->getITerms()) {
    if (iterm->getIoType() == odb::dbIoType::OUTPUT) {
      if (odb::dbNet* out_net = iterm->getNet()) {
        if (out_net == candidate_net) {
          return true;
        }
        if (visited.insert(out_net).second) {
          q.push(out_net);
        }
      }
    }
  }

  while (!q.empty()) {
    const odb::dbNet* cur = q.front();
    q.pop();
    for (odb::dbITerm* load : cur->getITerms()) {
      if (load->getIoType() != odb::dbIoType::INPUT) {
        continue;
      }
      odb::dbInst* load_inst = load->getInst();
      if (isSequential(load_inst)) {
        continue;
      }
      if (load_inst == target_inst) {
        return true;
      }
      for (odb::dbITerm* out_it : load_inst->getITerms()) {
        if (out_it->getIoType() == odb::dbIoType::OUTPUT) {
          if (odb::dbNet* next_net = out_it->getNet()) {
            if (next_net == candidate_net) {
              return true;
            }
            if (visited.insert(next_net).second) {
              q.push(next_net);
            }
          }
        }
      }
    }
  }
  return false;
}

void DbStaIncrementalTimingBase::applySwapMaster(const SwapMasterMove& move)
{
  auto insts = sortedInstances();
  if (insts.empty()) {
    return;
  }
  odb::dbInst* inst = insts[move.inst_index % insts.size()];
  const std::string cur = inst->getMaster()->getName();

  static constexpr std::array<const char*, 4> kBufFamily
      = {"BUF_X1", "BUF_X2", "BUF_X4", "BUF_X8"};
  static constexpr std::array<const char*, 4> kInvFamily
      = {"INV_X1", "INV_X2", "INV_X4", "INV_X8"};
  // All 12 cells share identical pin names (A1, A2, ZN), covering both
  // arc-equivalent and polarity-inverting swaps.
  static constexpr std::array<const char*, 12> kTwoInputFamily = {"NAND2_X1",
                                                                  "NAND2_X2",
                                                                  "NAND2_X4",
                                                                  "NOR2_X1",
                                                                  "NOR2_X2",
                                                                  "NOR2_X4",
                                                                  "AND2_X1",
                                                                  "AND2_X2",
                                                                  "AND2_X4",
                                                                  "OR2_X1",
                                                                  "OR2_X2",
                                                                  "OR2_X4"};
  static constexpr std::array<const char*, 2> kDffFamily = {"DFF_X1", "DFF_X2"};

  const char* new_master_name = nullptr;
  if (cur.rfind("BUF_", 0) == 0) {
    new_master_name = kBufFamily[move.variant_index % kBufFamily.size()];
  } else if (cur.rfind("INV_", 0) == 0) {
    new_master_name = kInvFamily[move.variant_index % kInvFamily.size()];
  } else if (cur.rfind("NAND2_", 0) == 0 || cur.rfind("NOR2_", 0) == 0
             || cur.rfind("AND2_", 0) == 0 || cur.rfind("OR2_", 0) == 0) {
    new_master_name
        = kTwoInputFamily[move.variant_index % kTwoInputFamily.size()];
  } else if (cur.rfind("DFF_", 0) == 0) {
    new_master_name = kDffFamily[move.variant_index % kDffFamily.size()];
  } else {
    return;
  }

  odb::dbMaster* new_master = db_->findMaster(new_master_name);
  if (new_master == nullptr || new_master == inst->getMaster()) {
    return;
  }
  inst->swapMaster(new_master);
  invalidateIncidentNetParasitics(inst);
}

void DbStaIncrementalTimingBase::applyInsertBuffer(const InsertBufferMove& move)
{
  // Allow inserting buffers on both signal nets and clock-tree nets (excluding
  // only the root "clk" port net so clock-tree edits hit clk_mid/clk_launch/
  // clk_capture).
  auto nets = sortedAllNets();
  // Filter to nets that have a driver and at least one load ITerm.
  std::vector<odb::dbNet*> eligible;
  for (odb::dbNet* net : nets) {
    if (net->getName() == "clk") {
      continue;
    }
    bool has_driver = false;
    bool has_load_iterm = false;
    for (odb::dbBTerm* bt : net->getBTerms()) {
      if (bt->getIoType() == odb::dbIoType::INPUT) {
        has_driver = true;
      }
    }
    for (odb::dbITerm* it : net->getITerms()) {
      if (it->getIoType() == odb::dbIoType::OUTPUT) {
        has_driver = true;
      } else if (it->getIoType() == odb::dbIoType::INPUT) {
        has_load_iterm = true;
      }
    }
    if (has_driver && has_load_iterm) {
      eligible.push_back(net);
    }
  }
  if (eligible.empty()) {
    return;
  }

  odb::dbNet* net = eligible[move.net_index % eligible.size()];
  odb::dbObject* driver = findNetDriver(net);
  if (driver == nullptr) {
    return;
  }

  std::vector<odb::dbITerm*> loads;
  int drvr_x = kDieMaxDbu / 2;
  int drvr_y = kDieMaxDbu / 2;
  odb::dbModule* drvr_mod = block_->getTopModule();
  for (odb::dbITerm* it : net->getITerms()) {
    if (it->getIoType() == odb::dbIoType::INPUT) {
      loads.push_back(it);
    } else if (it->getIoType() == odb::dbIoType::OUTPUT) {
      it->getInst()->getLocation(drvr_x, drvr_y);
      if (it->getInst()->getModule() != nullptr) {
        drvr_mod = it->getInst()->getModule();
      }
    }
  }
  std::sort(loads.begin(),
            loads.end(),
            [](const odb::dbITerm* a, const odb::dbITerm* b) {
              return a->getName() < b->getName();
            });
  if (loads.empty()) {
    return;
  }

  static constexpr std::array<std::pair<const char*, const char*>, 5>
      kBufMasters = {{{"BUF_X1", "Z"},
                      {"BUF_X2", "Z"},
                      {"BUF_X4", "Z"},
                      {"INV_X1", "ZN"},
                      {"INV_X2", "ZN"}}};
  const auto& [master_name, out_pin_name]
      = kBufMasters[move.master_index % kBufMasters.size()];

  const int id = unique_id_++;
  odb::dbNet* new_net
      = odb::dbNet::create(block_, ("fuzz_net_" + std::to_string(id)).c_str());
  odb::dbInst* buf = createPlacedInst(master_name,
                                      "fuzz_buf_" + std::to_string(id),
                                      drvr_x + move.dx,
                                      drvr_y + move.dy,
                                      drvr_mod);
  odb::dbITerm* buf_in = buf->findITerm("A");
  odb::dbITerm* buf_out = buf->findITerm(out_pin_name);
  net->hierarchicalConnect(driver, buf_in);
  buf_out->connect(new_net);

  // Move a non-empty subset of load ITerms onto new_net.
  std::vector<odb::dbITerm*> moved_loads;
  for (size_t i = 0; i < loads.size(); ++i) {
    if ((move.load_mask & (1u << (i % 8))) != 0) {
      moved_loads.push_back(loads[i]);
    }
  }
  if (moved_loads.empty()) {
    moved_loads.push_back(loads.front());
  }
  for (odb::dbITerm* load : moved_loads) {
    load->disconnect();
    new_net->hierarchicalConnect(buf_out, load);
  }

  ep_->parasiticsInvalid(net);
  ep_->parasiticsInvalid(new_net);
}

void DbStaIncrementalTimingBase::applyRemoveBuffer(const RemoveBufferMove& move)
{
  auto insts = sortedInstances();
  std::vector<odb::dbInst*> removable;
  for (odb::dbInst* inst : insts) {
    const std::string master = inst->getMaster()->getName();
    if (master.rfind("BUF_", 0) != 0 && master.rfind("INV_", 0) != 0) {
      continue;
    }
    odb::dbITerm* in_it = inst->findITerm("A");
    odb::dbITerm* out_it = (master.rfind("BUF_", 0) == 0)
                               ? inst->findITerm("Z")
                               : inst->findITerm("ZN");
    if (in_it == nullptr || out_it == nullptr) {
      continue;
    }
    odb::dbNet* in_net = in_it->getNet();
    odb::dbNet* out_net = out_it->getNet();
    if (in_net == nullptr || out_net == nullptr || in_net == out_net
        || !out_net->getBTerms().empty()) {
      continue;
    }
    removable.push_back(inst);
  }
  if (removable.empty()) {
    return;
  }

  odb::dbInst* inst = removable[move.inst_index % removable.size()];
  const std::string master = inst->getMaster()->getName();
  odb::dbITerm* in_it = inst->findITerm("A");
  odb::dbITerm* out_it = (master.rfind("BUF_", 0) == 0) ? inst->findITerm("Z")
                                                        : inst->findITerm("ZN");
  odb::dbNet* in_net = in_it->getNet();
  odb::dbNet* out_net = out_it->getNet();
  odb::dbObject* in_driver = findNetDriver(in_net);
  if (in_driver == nullptr) {
    return;
  }

  std::vector<odb::dbITerm*> loads;
  for (odb::dbITerm* it : out_net->getITerms()) {
    if (it != out_it) {
      loads.push_back(it);
    }
  }
  for (odb::dbITerm* load : loads) {
    load->disconnect();
    in_net->hierarchicalConnect(in_driver, load);
  }

  in_it->disconnect();
  out_it->disconnect();
  odb::dbInst::destroy(inst);
  ep_->eraseParasitics(db_network_->dbToSta(out_net));
  odb::dbNet::destroy(out_net);
  ep_->parasiticsInvalid(in_net);
}

void DbStaIncrementalTimingBase::applySwapInputPins(
    const SwapInputPinsMove& move)
{
  auto insts = sortedInstances();
  std::vector<odb::dbInst*> two_in;
  for (odb::dbInst* inst : insts) {
    if (inst->findITerm("A1") != nullptr && inst->findITerm("A2") != nullptr) {
      two_in.push_back(inst);
    }
  }
  if (two_in.empty()) {
    return;
  }

  odb::dbInst* inst = two_in[move.inst_index % two_in.size()];
  odb::dbITerm* a1 = inst->findITerm("A1");
  odb::dbITerm* a2 = inst->findITerm("A2");
  odb::dbNet* n1 = a1->getNet();
  odb::dbNet* n2 = a2->getNet();
  odb::dbModNet* m1 = a1->getModNet();
  odb::dbModNet* m2 = a2->getModNet();
  if (n1 == nullptr || n2 == nullptr || n1 == n2) {
    return;
  }
  a1->disconnect();
  a2->disconnect();
  a1->connect(n2);
  if (m2 != nullptr) {
    a1->connect(m2);
  }
  a2->connect(n1);
  if (m1 != nullptr) {
    a2->connect(m1);
  }
  ep_->parasiticsInvalid(n1);
  ep_->parasiticsInvalid(n2);
}

void DbStaIncrementalTimingBase::applyRewireLoadPin(
    const RewireLoadPinMove& move)
{
  auto insts = sortedInstances();
  std::vector<odb::dbInst*> comb_insts;
  for (odb::dbInst* inst : insts) {
    if (!isSequential(inst) && !isClockInst(inst)) {
      comb_insts.push_back(inst);
    }
  }
  if (comb_insts.empty()) {
    return;
  }

  odb::dbInst* inst = comb_insts[move.inst_index % comb_insts.size()];
  std::vector<odb::dbITerm*> input_pins;
  for (odb::dbITerm* it : inst->getITerms()) {
    if (it->getIoType() == odb::dbIoType::INPUT) {
      input_pins.push_back(it);
    }
  }
  if (input_pins.empty()) {
    return;
  }
  odb::dbITerm* target_pin
      = input_pins[move.input_pin_index % input_pins.size()];
  odb::dbNet* old_net = target_pin->getNet();

  // Gather candidate driven signal nets that do not form a combinational loop.
  auto nets = sortedSignalNets();
  std::vector<odb::dbNet*> valid_nets;
  for (odb::dbNet* net : nets) {
    if (net == old_net) {
      continue;
    }
    bool has_driver = false;
    for (odb::dbBTerm* bt : net->getBTerms()) {
      if (bt->getIoType() == odb::dbIoType::INPUT) {
        has_driver = true;
      }
    }
    for (odb::dbITerm* it : net->getITerms()) {
      if (it->getIoType() == odb::dbIoType::OUTPUT) {
        has_driver = true;
      }
    }
    if (has_driver && !wouldCreateCombinationalLoop(inst, net)) {
      valid_nets.push_back(net);
    }
  }
  if (valid_nets.empty()) {
    return;
  }

  odb::dbNet* new_net = valid_nets[move.target_net_index % valid_nets.size()];
  odb::dbObject* new_driver = findNetDriver(new_net);
  if (new_driver == nullptr) {
    return;
  }
  if (old_net != nullptr) {
    target_pin->disconnect();
    ep_->parasiticsInvalid(old_net);
  }
  new_net->hierarchicalConnect(new_driver, target_pin);
  ep_->parasiticsInvalid(new_net);
}

void DbStaIncrementalTimingBase::applyAddLoadGate(const AddLoadGateMove& move)
{
  auto nets = sortedSignalNets();
  if (nets.empty()) {
    return;
  }
  odb::dbNet* net = nets[move.net_index % nets.size()];
  odb::dbObject* driver = findNetDriver(net);
  if (driver == nullptr) {
    return;
  }

  static constexpr std::array<const char*, 5> kLoadMasters
      = {"BUF_X1", "BUF_X4", "INV_X1", "INV_X4", "NAND2_X2"};
  const char* master_name
      = kLoadMasters[move.master_index % kLoadMasters.size()];

  const int id = unique_id_++;
  odb::dbInst* gate = createPlacedInst(
      master_name, "fuzz_load_" + std::to_string(id), move.x, move.y);
  odb::dbNet* sink_net
      = odb::dbNet::create(block_, ("fuzz_sink_" + std::to_string(id)).c_str());

  if (odb::dbITerm* a = gate->findITerm("A")) {
    net->hierarchicalConnect(driver, a);
  } else {
    net->hierarchicalConnect(driver, gate->findITerm("A1"));
    net->hierarchicalConnect(driver, gate->findITerm("A2"));
  }
  if (odb::dbITerm* z = gate->findITerm("Z")) {
    z->connect(sink_net);
  } else if (odb::dbITerm* zn = gate->findITerm("ZN")) {
    zn->connect(sink_net);
  }

  ep_->parasiticsInvalid(net);
  ep_->parasiticsInvalid(sink_net);
}

void DbStaIncrementalTimingBase::applyMoveInst(const MoveInstMove& move)
{
  auto insts = sortedInstances();
  if (insts.empty()) {
    return;
  }
  odb::dbInst* inst = insts[move.inst_index % insts.size()];
  inst->setLocation(std::clamp(move.x, 0, kDieMaxDbu),
                    std::clamp(move.y, 0, kDieMaxDbu));
  invalidateIncidentNetParasitics(inst);
}

void DbStaIncrementalTimingBase::applyReparentInst(const ReparentInstMove& move)
{
  auto insts = sortedInstances();
  std::vector<odb::dbInst*> movable;
  for (odb::dbInst* inst : insts) {
    if (!isSequential(inst) && !isClockInst(inst)) {
      movable.push_back(inst);
    }
  }
  if (movable.empty()) {
    return;
  }

  odb::dbInst* inst = movable[move.inst_index % movable.size()];
  const std::array<odb::dbModule*, 3> modules
      = {block_->getTopModule(), sub_a_mod_, sub_b_mod_};
  odb::dbModule* target_mod = modules[move.module_index % modules.size()];
  if (target_mod == nullptr || inst->getModule() == target_mod) {
    return;
  }

  // Record connected flat nets & peers so we can re-establish valid
  // hierarchical connectivity after moving the leaf to target_mod.
  struct SavedInput
  {
    odb::dbITerm* pin;
    odb::dbNet* net;
    odb::dbObject* driver;
  };
  struct SavedOutput
  {
    odb::dbITerm* pin;
    odb::dbNet* net;
    std::vector<odb::dbObject*> loads;
  };
  std::vector<SavedInput> saved_inputs;
  std::vector<SavedOutput> saved_outputs;

  for (odb::dbITerm* iterm : inst->getITerms()) {
    odb::dbNet* net = iterm->getNet();
    if (net == nullptr) {
      continue;
    }
    if (iterm->getIoType() == odb::dbIoType::INPUT) {
      odb::dbObject* drv = findNetDriver(net);
      if (drv == nullptr) {
        return;
      }
      saved_inputs.push_back({iterm, net, drv});
    } else if (iterm->getIoType() == odb::dbIoType::OUTPUT) {
      SavedOutput out{iterm, net, {}};
      for (odb::dbITerm* peer : net->getITerms()) {
        if (peer != iterm) {
          out.loads.push_back(peer);
        }
      }
      for (odb::dbBTerm* bt : net->getBTerms()) {
        out.loads.push_back(bt);
      }
      saved_outputs.push_back(std::move(out));
    }
  }

  for (const auto& in : saved_inputs) {
    in.pin->disconnect();
  }
  for (const auto& out : saved_outputs) {
    for (odb::dbObject* load : out.loads) {
      if (load->getObjectType() == odb::dbITermObj) {
        static_cast<odb::dbITerm*>(load)->disconnect();
      } else if (load->getObjectType() == odb::dbBTermObj) {
        static_cast<odb::dbBTerm*>(load)->disconnect();
      }
    }
    out.pin->disconnect();
  }

  target_mod->addInst(inst);

  for (const auto& in : saved_inputs) {
    in.net->hierarchicalConnect(in.driver, in.pin);
    ep_->parasiticsInvalid(in.net);
  }
  for (const auto& out : saved_outputs) {
    out.pin->connect(out.net);
    for (odb::dbObject* load : out.loads) {
      out.net->hierarchicalConnect(out.pin, load);
    }
    ep_->parasiticsInvalid(out.net);
  }
}

void DbStaIncrementalTimingBase::applyQueryTiming(const QueryTimingMove& move)
{
  ep_->updateParasitics();
  sta_->updateTiming(/*full=*/false);
  if (move.query_requireds) {
    sta_->findRequireds();
  }
  (void) sta_->worstSlack(MinMax::max());
  (void) sta_->worstSlack(MinMax::min());
}

void DbStaIncrementalTimingBase::applyMove(const CircuitMove& move)
{
  std::visit(
      [this](const auto& m) {
        using T = std::decay_t<decltype(m)>;
        if constexpr (std::is_same_v<T, SwapMasterMove>) {
          applySwapMaster(m);
        } else if constexpr (std::is_same_v<T, InsertBufferMove>) {
          applyInsertBuffer(m);
        } else if constexpr (std::is_same_v<T, RemoveBufferMove>) {
          applyRemoveBuffer(m);
        } else if constexpr (std::is_same_v<T, SwapInputPinsMove>) {
          applySwapInputPins(m);
        } else if constexpr (std::is_same_v<T, RewireLoadPinMove>) {
          applyRewireLoadPin(m);
        } else if constexpr (std::is_same_v<T, AddLoadGateMove>) {
          applyAddLoadGate(m);
        } else if constexpr (std::is_same_v<T, MoveInstMove>) {
          applyMoveInst(m);
        } else if constexpr (std::is_same_v<T, ReparentInstMove>) {
          applyReparentInst(m);
        } else if constexpr (std::is_same_v<T, QueryTimingMove>) {
          applyQueryTiming(m);
        }
      },
      move);
}

TimingSnapshot DbStaIncrementalTimingBase::captureTimingSnapshot()
{
  TimingSnapshot snap;
  snap.wns_min = delayAsFloat(sta_->worstSlack(MinMax::min()));
  snap.wns_max = delayAsFloat(sta_->worstSlack(MinMax::max()));
  snap.tns_min = delayAsFloat(sta_->totalNegativeSlack(MinMax::min()));
  snap.tns_max = delayAsFloat(sta_->totalNegativeSlack(MinMax::max()));

  const SceneSeq& scenes = sta_->scenes();
  for (Scene* scene : scenes) {
    Slack wns_min_s = 0.0f;
    Slack wns_max_s = 0.0f;
    Vertex* worst_v = nullptr;
    sta_->worstSlack(scene, MinMax::min(), wns_min_s, worst_v);
    sta_->worstSlack(scene, MinMax::max(), wns_max_s, worst_v);
    snap.scene_summary[scene->name()] = {
        delayAsFloat(wns_min_s),
        delayAsFloat(wns_max_s),
        delayAsFloat(sta_->totalNegativeSlack(scene, MinMax::min())),
        delayAsFloat(sta_->totalNegativeSlack(scene, MinMax::max())),
    };
  }
  Graph* graph = sta_->graph();
  VertexIterator v_iter(graph);
  while (v_iter.hasNext()) {
    Vertex* v = v_iter.next();
    const Pin* pin = v->pin();
    VertexKey key{db_network_->pathName(pin), v->isDriver(db_network_)};
    VertexTiming vt;
    const std::array<const RiseFallBoth*, 2> rfs
        = {RiseFallBoth::rise(), RiseFallBoth::fall()};
    const std::array<const MinMax*, 2> mms = {MinMax::min(), MinMax::max()};
    for (int ri = 0; ri < 2; ++ri) {
      for (int mi = 0; mi < 2; ++mi) {
        vt.slew[ri][mi] = delayAsFloat(sta_->slew(v, rfs[ri], scenes, mms[mi]));
        vt.arrival[ri][mi]
            = delayAsFloat(sta_->arrival(v, rfs[ri], scenes, mms[mi]));
        vt.required[ri][mi]
            = delayAsFloat(sta_->required(v, rfs[ri], scenes, mms[mi]));
        vt.slack[ri][mi]
            = delayAsFloat(sta_->slack(v, rfs[ri], scenes, mms[mi]));
      }
    }
    snap.vertices.emplace(std::move(key), vt);
  }
  return snap;
}

void DbStaIncrementalTimingBase::compareSnapshots(
    const TimingSnapshot& inc,
    const TimingSnapshot& full,
    const std::vector<CircuitMove>& moves)
{
  EXPECT_TRUE(timingValuesMatch(inc.wns_max, full.wns_max))
      << "WNS(max) mismatch after " << moves.size()
      << " moves: incremental=" << formatTimingPs(inc.wns_max)
      << " full=" << formatTimingPs(full.wns_max);
  EXPECT_TRUE(timingValuesMatch(inc.wns_min, full.wns_min))
      << "WNS(min) mismatch after " << moves.size()
      << " moves: incremental=" << formatTimingPs(inc.wns_min)
      << " full=" << formatTimingPs(full.wns_min);
  EXPECT_TRUE(timingValuesMatch(inc.tns_max, full.tns_max))
      << "TNS(max) mismatch after " << moves.size()
      << " moves: incremental=" << formatTimingPs(inc.tns_max)
      << " full=" << formatTimingPs(full.tns_max);
  EXPECT_TRUE(timingValuesMatch(inc.tns_min, full.tns_min))
      << "TNS(min) mismatch after " << moves.size()
      << " moves: incremental=" << formatTimingPs(inc.tns_min)
      << " full=" << formatTimingPs(full.tns_min);

  ASSERT_EQ(inc.scene_summary.size(), full.scene_summary.size());
  static constexpr std::array<const char*, 4> kSummaryLabels
      = {"WNS(min)", "WNS(max)", "TNS(min)", "TNS(max)"};
  for (const auto& [scene_name, inc_vals] : inc.scene_summary) {
    auto it = full.scene_summary.find(scene_name);
    ASSERT_NE(it, full.scene_summary.end())
        << "Missing scene in full timing: " << scene_name;
    for (int i = 0; i < 4; ++i) {
      EXPECT_TRUE(timingValuesMatch(inc_vals[i], it->second[i]))
          << "Scene " << scene_name << " " << kSummaryLabels[i]
          << " mismatch: incremental=" << formatTimingPs(inc_vals[i])
          << " full=" << formatTimingPs(it->second[i]);
    }
  }

  ASSERT_EQ(inc.vertices.size(), full.vertices.size())
      << "Vertex count mismatch between incremental and full timing";

  static constexpr std::array<const char*, 2> kRfNames = {"rise", "fall"};
  static constexpr std::array<const char*, 2> kMmNames = {"min", "max"};

  for (const auto& [key, inc_vt] : inc.vertices) {
    auto it = full.vertices.find(key);
    ASSERT_NE(it, full.vertices.end())
        << "Vertex missing in full timing: " << key.pin_name;
    const VertexTiming& full_vt = it->second;

    for (int ri = 0; ri < 2; ++ri) {
      for (int mi = 0; mi < 2; ++mi) {
        auto check_metric = [&](const char* metric, float a, float b) {
          EXPECT_TRUE(timingValuesMatch(a, b))
              << metric << " mismatch on pin " << key.pin_name
              << (key.is_driver ? " (drvr)" : " (load)") << " [" << kRfNames[ri]
              << "/" << kMmNames[mi] << "]: incremental=" << formatTimingPs(a)
              << " full=" << formatTimingPs(b)
              << " delta=" << formatTimingPs(a - b);
        };
        check_metric("slew", inc_vt.slew[ri][mi], full_vt.slew[ri][mi]);
        check_metric(
            "arrival", inc_vt.arrival[ri][mi], full_vt.arrival[ri][mi]);
        check_metric(
            "required", inc_vt.required[ri][mi], full_vt.required[ri][mi]);
        check_metric("slack", inc_vt.slack[ri][mi], full_vt.slack[ri][mi]);
      }
    }
  }
}

void DbStaIncrementalTimingBase::IncrementalMatchesFullTiming(
    const std::vector<CircuitMove>& moves)
{
  resetBaseCircuit();

  for (const CircuitMove& move : moves) {
    applyMove(move);
  }

  // 1. Incremental parasitic + timing update.
  ep_->updateParasitics();
  sta_->updateTiming(/*full=*/false);
  sta_->findRequireds();
  const TimingSnapshot inc_snap = captureTimingSnapshot();

  // Verify netlist/graph structural consistency.
  EXPECT_EQ(sta_->checkSanity(), 0)
      << "dbSta::checkSanity() reported warnings after incremental edits";

  // 2. Fresh-graph full chip oracle: tear down all STA/graph/parasitic state
  //    while keeping the mutated dbBlock intact, then rebuild from scratch.
  ep_.reset();
  sta_->clear();
  bindStaToBlock();
  applySdcConstraints();
  sta_->ensureGraph();
  sta_->ensureLevelized();
  initParasitics();
  sta_->updateTiming(/*full=*/true);
  sta_->findRequireds();
  const TimingSnapshot full_snap = captureTimingSnapshot();

  compareSnapshots(inc_snap, full_snap, moves);
}

class DbStaIncrementalTimingFuzz
    : public fuzztest::PerFuzzTestFixtureAdapter<DbStaIncrementalTimingBase>
{
};

FUZZ_TEST_F(DbStaIncrementalTimingFuzz, IncrementalMatchesFullTiming)
    .WithDomains(MoveSequenceDomain())
    .WithSeeds({
        // Seed 1: Resize + query + buffer insert + pin swap.
        {std::vector<CircuitMove>{
            SwapMasterMove{0, 2},
            QueryTimingMove{true},
            InsertBufferMove{4, 1, 0x3, 4000, -2000},
            SwapInputPinsMove{1},
        }},
        // Seed 2: Insert buffer, query, then remove it.
        {std::vector<CircuitMove>{
            InsertBufferMove{2, 3, 0x1, 2000, 2000},
            QueryTimingMove{true},
            RemoveBufferMove{0},
        }},
        // Seed 3: Polarity-flipping master swap + rewire + physical move.
        {std::vector<CircuitMove>{
            SwapMasterMove{4, 6},
            RewireLoadPinMove{2, 0, 5},
            MoveInstMove{3, 70000, 10000},
            AddLoadGateMove{1, 4, 25000, 75000},
        }},
        // Seed 4: Clock-tree buffer swap/move + hierarchical reparent + query.
        {std::vector<CircuitMove>{
            SwapMasterMove{0, 3},
            MoveInstMove{1, 60000, 40000},
            ReparentInstMove{2, 0},
            QueryTimingMove{true},
            InsertBufferMove{1, 2, 0x1, 3000, 3000},
        }},
    });

}  // namespace
}  // namespace sta
