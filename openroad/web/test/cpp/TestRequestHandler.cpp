// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026, The OpenROAD Authors

#include <algorithm>
#include <any>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <fstream>
#include <functional>
#include <future>
#include <iterator>
#include <limits>
#include <map>
#include <memory>
#include <mutex>
#include <set>
#include <shared_mutex>
#include <stdexcept>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

#include "boost/asio/io_context.hpp"
#include "boost/asio/ip/address.hpp"
#include "boost/asio/ip/host_name.hpp"
#include "boost/asio/post.hpp"
#include "boost/beast/http/field.hpp"
#include "boost/beast/http/message.hpp"
#include "boost/beast/http/status.hpp"
#include "boost/beast/http/string_body.hpp"
#include "boost/json/object.hpp"
#include "boost/json/parse.hpp"
#include "boost/json/serialize.hpp"
#include "color.h"
#include "dbDescriptors.h"
#include "db_sta/dbNetwork.hh"
#include "gtest/gtest.h"
#include "odb/PtrSetMap.h"
#include "odb/db.h"
#include "odb/dbTypes.h"
#include "odb/geom.h"
#include "request_handler.h"
#include "shape_collector.h"
#include "sta/FuncExpr.hh"
#include "sta/Liberty.hh"
#include "sta/NetworkClass.hh"
#include "sta/SdcClass.hh"
#include "sta/Sequential.hh"
#include "tile_generator.h"
#include "timing_report.h"
#include "tst/db_fixture.h"
#include "tst/nangate45_fixture.h"
#include "utl/Logger.h"
#include "web/core.h"
#include "web/descriptor_registry.h"
#include "web/heatMap.h"
#include "web/web.h"
#include "web_assets.h"
#include "web_viewer_hook.h"

namespace web {
namespace {

// Shared fixture helpers.  Three fixtures need a placed instance and two need
// the shape MPL's -keep_clustering_data leaves behind; a copy per fixture means
// a change in how those are modelled has to be made more than once.
odb::dbInst* placeInstIn(odb::dbBlock* block,
                         odb::dbLib* lib,
                         const char* master_name,
                         const char* inst_name,
                         const int x,
                         const int y)
{
  odb::dbMaster* master = lib->findMaster(master_name);
  EXPECT_NE(master, nullptr) << master_name;
  odb::dbInst* inst = odb::dbInst::create(block, master, inst_name);
  inst->setLocation(x, y);
  inst->setPlacementStatus(odb::dbPlacementStatus::PLACED);
  return inst;
}

// A root cluster holding one instance, with a nested cluster holding more —
// what MPL writes for a design with glue logic under the top module.
struct ClusterTree
{
  odb::dbGroup* root = nullptr;
  odb::dbGroup* child = nullptr;
};

ClusterTree makeClusterTreeIn(odb::dbBlock* block,
                              odb::dbLib* lib,
                              const int child_insts)
{
  ClusterTree tree;
  tree.root = odb::dbGroup::create(block, "root");
  tree.root->setType(odb::dbGroupType::VISUAL_DEBUG);
  tree.root->addInst(placeInstIn(block, lib, "BUF_X16", "top_buf", 0, 0));

  tree.child = odb::dbGroup::create(tree.root, "(root)_glue_logic");
  tree.child->setType(odb::dbGroupType::VISUAL_DEBUG);
  for (int i = 0; i < child_insts; ++i) {
    const std::string name = "leaf_buf" + std::to_string(i);
    tree.child->addInst(placeInstIn(
        block, lib, "BUF_X16", name.c_str(), 20000 + 20000 * i, 20000));
  }
  return tree;
}

struct FakeInspectable
{
  std::string name;
  std::string type;
  odb::Rect bbox;
  web::Descriptor::Properties properties;
};

class FakeDescriptor : public web::Descriptor
{
 public:
  std::string getName(const std::any& object) const override
  {
    return std::any_cast<FakeInspectable*>(object)->name;
  }

  std::string getTypeName() const override { return "Fake"; }

  std::string getTypeName(const std::any& object) const override
  {
    return std::any_cast<FakeInspectable*>(object)->type;
  }

  bool getBBox(const std::any& object, odb::Rect& bbox) const override
  {
    bbox = std::any_cast<FakeInspectable*>(object)->bbox;
    return true;
  }

  void visitAllObjects(
      const std::function<void(const web::Selected&)>&) const override
  {
  }

  Properties getProperties(const std::any& object) const override
  {
    return std::any_cast<FakeInspectable*>(object)->properties;
  }

  web::Selected makeSelected(const std::any& object) const override
  {
    return web::Selected(object, this);
  }

  bool lessThan(const std::any& l, const std::any& r) const override
  {
    return std::any_cast<FakeInspectable*>(l)
           < std::any_cast<FakeInspectable*>(r);
  }

  void highlight(const std::any& object, web::Painter& painter) const override
  {
    painter.drawRect(std::any_cast<FakeInspectable*>(object)->bbox);
  }
};

// Highlights with a flight line instead of a rect — exercises
// ShapeCollector::drawLine (unrouted nets / net-to-sink paths).
class LineFakeDescriptor : public FakeDescriptor
{
 public:
  void highlight(const std::any& object, web::Painter& painter) const override
  {
    const odb::Rect& b = std::any_cast<FakeInspectable*>(object)->bbox;
    painter.drawLine(b.ll(), b.ur());
  }
};

// Highlights with `count` one-DBU rects (or lines) laid out from the bbox's
// corner -- one object with as many shapes as a root cluster holding every
// instance.
class ManyShapesFakeDescriptor : public FakeDescriptor
{
 public:
  ManyShapesFakeDescriptor(const int count, const bool lines)
      : count_(count), lines_(lines)
  {
  }

  void highlight(const std::any& object, web::Painter& painter) const override
  {
    const odb::Rect& b = std::any_cast<FakeInspectable*>(object)->bbox;
    for (int i = 0; i < count_; ++i) {
      const odb::Point p(b.xMin() + (i % b.dx()), b.yMin() + (i / b.dx()));
      if (lines_) {
        painter.drawLine(p, odb::Point(p.x() + 1, p.y() + 1));
      } else {
        painter.drawRect(odb::Rect(p.x(), p.y(), p.x() + 1, p.y() + 1));
      }
    }
  }

 private:
  const int count_;
  const bool lines_;
};

// Minimal odb descriptors so DescriptorRegistry::makeSelected() works on
// real dbInst/dbNet objects inside the unit tests — the production set
// lives in the full gui library, which the web test does not link.
class TestInstDescriptor : public web::Descriptor
{
 public:
  std::string getName(const std::any& object) const override
  {
    return std::any_cast<odb::dbInst*>(object)->getName();
  }
  std::string getTypeName() const override { return "Inst"; }
  bool getBBox(const std::any& object, odb::Rect& bbox) const override
  {
    bbox = std::any_cast<odb::dbInst*>(object)->getBBox()->getBox();
    return true;
  }
  bool isInst(const std::any&) const override { return true; }
  void visitAllObjects(
      const std::function<void(const web::Selected&)>&) const override
  {
  }
  Properties getProperties(const std::any&) const override { return {}; }
  web::Selected makeSelected(const std::any& object) const override
  {
    return web::Selected(std::any_cast<odb::dbInst*>(object), this);
  }
  bool lessThan(const std::any& l, const std::any& r) const override
  {
    return std::any_cast<odb::dbInst*>(l)->getId()
           < std::any_cast<odb::dbInst*>(r)->getId();
  }
  void highlight(const std::any& object, web::Painter& painter) const override
  {
    painter.drawRect(std::any_cast<odb::dbInst*>(object)->getBBox()->getBox());
  }
};

class TestNetDescriptor : public web::Descriptor
{
 public:
  std::string getName(const std::any& object) const override
  {
    return std::any_cast<odb::dbNet*>(object)->getName();
  }
  std::string getTypeName() const override { return "Net"; }
  bool getBBox(const std::any&, odb::Rect&) const override { return false; }
  bool isNet(const std::any&) const override { return true; }
  void visitAllObjects(
      const std::function<void(const web::Selected&)>&) const override
  {
  }
  Properties getProperties(const std::any&) const override { return {}; }
  web::Selected makeSelected(const std::any& object) const override
  {
    return web::Selected(std::any_cast<odb::dbNet*>(object), this);
  }
  bool lessThan(const std::any& l, const std::any& r) const override
  {
    return std::any_cast<odb::dbNet*>(l)->getId()
           < std::any_cast<odb::dbNet*>(r)->getId();
  }
  void highlight(const std::any&, web::Painter&) const override {}
};

// Minimal dbNet descriptor so tests can build a web::Selected whose
// isNet() is true; highlight() stands in for the wire-shape drawing of
// the real NetDescriptor (a big rect the flywire mode must suppress).
class FakeNetDescriptor : public web::Descriptor
{
 public:
  static constexpr int kWireRectSize = 90000;

  std::string getName(const std::any& object) const override
  {
    return std::any_cast<odb::dbNet*>(object)->getName();
  }

  std::string getTypeName() const override { return "Net"; }

  std::string getTypeName(const std::any&) const override { return "Net"; }

  bool getBBox(const std::any&, odb::Rect& bbox) const override
  {
    bbox = odb::Rect(0, 0, kWireRectSize, kWireRectSize);
    return true;
  }

  bool isNet(const std::any&) const override { return true; }

  void visitAllObjects(
      const std::function<void(const web::Selected&)>&) const override
  {
  }

  Properties getProperties(const std::any&) const override { return {}; }

  web::Selected makeSelected(const std::any& object) const override
  {
    return web::Selected(object, this);
  }

  bool lessThan(const std::any& l, const std::any& r) const override
  {
    return std::any_cast<odb::dbNet*>(l) < std::any_cast<odb::dbNet*>(r);
  }

  void highlight(const std::any&, web::Painter& painter) const override
  {
    painter.drawRect(odb::Rect(0, 0, kWireRectSize, kWireRectSize));
  }
};

// Minimal dbInst descriptor reporting the instance bbox in its OWN block's
// coordinates, which is what every real web::Descriptor does.  Registering it
// lets a select request reach writeInspectPayload without a dbSta (the real
// DbInstDescriptor dereferences one in getProperties).
class LocalBBoxInstDescriptor : public web::Descriptor
{
 public:
  std::string getName(const std::any& object) const override
  {
    return std::any_cast<odb::dbInst*>(object)->getName();
  }

  std::string getTypeName() const override { return "Inst"; }

  std::string getTypeName(const std::any&) const override { return "Inst"; }

  bool getBBox(const std::any& object, odb::Rect& bbox) const override
  {
    bbox = std::any_cast<odb::dbInst*>(object)->getBBox()->getBox();
    return true;
  }

  bool isInst(const std::any&) const override { return true; }

  void visitAllObjects(
      const std::function<void(const web::Selected&)>&) const override
  {
  }

  Properties getProperties(const std::any&) const override { return {}; }

  web::Selected makeSelected(const std::any& object) const override
  {
    return web::Selected(object, this);
  }

  bool lessThan(const std::any& l, const std::any& r) const override
  {
    return std::any_cast<odb::dbInst*>(l) < std::any_cast<odb::dbInst*>(r);
  }

  void highlight(const std::any& object, web::Painter& painter) const override
  {
    painter.drawRect(std::any_cast<odb::dbInst*>(object)->getBBox()->getBox());
  }
};

// Stand-in for web::DbGroupDescriptor, which lives in a library this test
// binary does not link.  Mirrors what the handlers rely on: the type name
// "Group", no bbox of its own, a highlight built from the member instances,
// and visitAllObjects over the block's groups.
class FakeGroupDescriptor : public web::Descriptor
{
 public:
  explicit FakeGroupDescriptor(odb::dbBlock* block) : block_(block) {}

  std::string getName(const std::any& object) const override
  {
    return std::any_cast<odb::dbGroup*>(object)->getName();
  }

  std::string getTypeName() const override { return "Group"; }

  // Matching web::DbGroupDescriptor: a dbGroup only reports a box when it has a
  // region, which MPL's clusters do not.
  bool getBBox(const std::any& /* object */,
               odb::Rect& /* bbox */) const override
  {
    return false;
  }

  void visitAllObjects(
      const std::function<void(const web::Selected&)>& func) const override
  {
    if (block_ == nullptr) {
      return;
    }
    for (odb::dbGroup* group : block_->getGroups()) {
      func(makeSelected(group));
    }
  }

  Properties getProperties(const std::any& /* object */) const override
  {
    return {};
  }

  web::Selected makeSelected(const std::any& object) const override
  {
    return web::Selected(object, this);
  }

  bool lessThan(const std::any& l, const std::any& r) const override
  {
    return std::any_cast<odb::dbGroup*>(l) < std::any_cast<odb::dbGroup*>(r);
  }

  void highlight(const std::any& object, web::Painter& painter) const override
  {
    auto* group = std::any_cast<odb::dbGroup*>(object);
    for (odb::dbInst* inst : group->getInsts()) {
      painter.drawRect(inst->getBBox()->getBox());
    }
    for (odb::dbGroup* child : group->getGroups()) {
      highlight(child, painter);
    }
  }

 private:
  odb::dbBlock* block_;
};

class LazyMetadataHeatMap : public web::HeatMapDataSource
{
 public:
  explicit LazyMetadataHeatMap(utl::Logger* logger, int* populate_calls)
      : web::HeatMapDataSource(logger,
                               "Lazy Metadata Heat Map",
                               "LazyMeta",
                               "LazyMeta"),
        populate_calls_(populate_calls)
  {
  }

 protected:
  bool populateMap() override
  {
    ++(*populate_calls_);
    return false;
  }

  void combineMapData(bool, double&, double, double, double, double) override {}

 private:
  int* populate_calls_;
};

// Unlike LazyMetadataHeatMap its data builds, so only an invalidated map is
// built again.
class OptionHeatMap : public web::HeatMapDataSource
{
 public:
  explicit OptionHeatMap(utl::Logger* logger)
      : web::HeatMapDataSource(logger, "Option Heat Map", "Option", "Option")
  {
    addMultipleChoiceSetting(
        "Layer",
        "Layer:",
        [] { return std::vector<std::string>{"metal1", "metal2"}; },
        [this] { return layer_; },
        [this](const std::string& value) { layer_ = value; });
  }

  int populate_calls = 0;

 protected:
  bool populateMap() override
  {
    ++populate_calls;
    return true;
  }

  void combineMapData(bool, double&, double, double, double, double) override {}

 private:
  std::string layer_ = "metal1";
};

// One bin at 0 and the rest at 2 milli-units, so the legend has units; counts
// its builds and hides, and can hold a tile inside getVisibleMap(), which reads
// the grid size after ensureMap().
class GatedHeatMap : public web::RealValueHeatMapDataSource
{
 public:
  explicit GatedHeatMap(utl::Logger* logger)
      : web::RealValueHeatMapDataSource(logger,
                                        "W",
                                        "Gated Heat Map",
                                        "Gated",
                                        "Gated")
  {
  }

  // The next getGridXSize() call waits for `release`; the future returned is
  // ready once that call is waiting.
  std::future<void> holdNextGridRead(std::shared_future<void> release)
  {
    entered_ = std::promise<void>();
    release_ = std::move(release);
    held_ = true;
    return entered_.get_future();
  }

  double getGridXSize() const override
  {
    if (held_.exchange(false)) {
      entered_.set_value();
      release_.wait();
    }
    return web::RealValueHeatMapDataSource::getGridXSize();
  }

  void onHide() override
  {
    ++hide_calls;
    web::RealValueHeatMapDataSource::onHide();
  }

  std::atomic<int> populate_calls = 0;
  std::atomic<int> hide_calls = 0;

 protected:
  bool populateMap() override
  {
    ++populate_calls;
    addToMap(getBounds(), 2e-3);
    addToMap(odb::Rect(1, 1, 2, 2), 0.0);
    return true;
  }

  void combineMapData(bool,
                      double& base,
                      const double new_data,
                      double,
                      double,
                      double) override
  {
    base = new_data;
  }

  bool destroyMapOnNotVisible() const override { return true; }

 private:
  mutable std::atomic<bool> held_ = false;
  mutable std::promise<void> entered_;
  std::shared_future<void> release_;
};

// Helper to extract payload as string.
std::string payloadStr(const WebSocketResponse& resp)
{
  return std::string(resp.payload.begin(), resp.payload.end());
}

// Helper to parse a JSON literal into a boost::json::object for tests.
boost::json::object parseObj(std::string_view json)
{
  return boost::json::parse(json).as_object();
}

// A tile of a GatedHeatMap rendering on its own thread, held inside
// getVisibleMap() until release() or destruction.
class HeldTile
{
 public:
  HeldTile(TileHandler& handler, SessionState& state, GatedHeatMap& source)
  {
    entered_ = source.holdNextGridRead(release_.get_future().share());
    request_.type = WebSocketRequest::kHeatmapTile;
    request_.json = parseObj(R"({"name":"Gated","z":0,"x":0,"y":0})");
    tile_ = std::async(std::launch::async, [this, &handler, &state] {
      return handler.handleHeatMapTile(request_, state);
    });
  }

  // Lets the tile go before tile_ joins its thread.
  ~HeldTile()
  {
    if (tile_.valid()) {
      release_.set_value();
    }
  }

  // Whether the tile reached the hold.
  bool held() const
  {
    return entered_.wait_for(std::chrono::seconds(10))
           == std::future_status::ready;
  }

  WebSocketResponse release()
  {
    release_.set_value();
    return tile_.get();
  }

 private:
  std::promise<void> release_;
  std::future<void> entered_;
  WebSocketRequest request_;
  std::future<WebSocketResponse> tile_;
};

//------------------------------------------------------------------------------
// jsonOr<T> template tests (optional-field accessor)
//------------------------------------------------------------------------------

TEST(JsonOrTest, MissingKeyReturnsDefault)
{
  auto obj = parseObj(R"({"a":1})");
  EXPECT_EQ(jsonOr<int>(obj, "missing", 42), 42);
  EXPECT_EQ(jsonOr<std::string>(obj, "missing", "default"), "default");
  EXPECT_DOUBLE_EQ(jsonOr<double>(obj, "missing", 3.14), 3.14);
  EXPECT_TRUE(jsonOr<bool>(obj, "missing", true));
}

TEST(JsonOrTest, PresentKeyReturnsValue)
{
  auto obj = parseObj(R"({"i":7,"d":2.5,"s":"hi","b":true})");
  EXPECT_EQ(jsonOr<int>(obj, "i", 0), 7);
  EXPECT_DOUBLE_EQ(jsonOr<double>(obj, "d", 0.0), 2.5);
  EXPECT_EQ(jsonOr<std::string>(obj, "s", ""), "hi");
  EXPECT_TRUE(jsonOr<bool>(obj, "b", false));
}

// jsonOr is intentionally strict on type: a present-but-wrongly-typed
// value is a contract violation, not an "use the default" case.
TEST(JsonOrTest, WrongTypePresentValueThrows)
{
  auto obj = parseObj(R"({"i":"not an int"})");
  EXPECT_THROW(jsonOr<int>(obj, "i", 0), std::exception);
}

//------------------------------------------------------------------------------
// list_dir
//------------------------------------------------------------------------------

TEST(ListDirTest, NamesTheServerHost)
{
  WebSocketRequest req;
  req.id = 9;
  req.type = WebSocketRequest::kListDir;
  req.json = parseObj(R"({"path":""})");

  const WebSocketResponse resp = handleListDir(req);
  ASSERT_EQ(resp.type, WebSocketResponse::kJson);
  boost::system::error_code ec;
  const std::string host = boost::asio::ip::host_name(ec);
  ASSERT_FALSE(ec);
  EXPECT_EQ(parseObj(payloadStr(resp)).at("host").as_string(), host);
}

//------------------------------------------------------------------------------
// TclEvaluator: when the debug renderers may draw
//------------------------------------------------------------------------------

// A command paused in the debugger stops where its state is stable, so the
// renderers draw while it waits; it counts as running again once it resumes.
TEST(TclEvaluatorTest, PausedCommandIsNotRunning)
{
  TclEvaluator tcl(/*interp=*/nullptr, /*logger=*/nullptr);
  tcl.setRunning(true);
  tcl.pauseBegin();
  EXPECT_FALSE(tcl.running);
  tcl.pauseEnd();
  EXPECT_TRUE(tcl.running);
  tcl.setRunning(false);
  EXPECT_FALSE(tcl.running);
}

// A startup script pauses with no command running.  One typed in the browser
// during that pause can change the renderers, so it counts as running.
TEST(TclEvaluatorTest, CommandDuringScriptPauseIsRunning)
{
  TclEvaluator tcl(/*interp=*/nullptr, /*logger=*/nullptr);
  tcl.pauseBegin();
  EXPECT_FALSE(tcl.running);
  tcl.setRunning(true);
  EXPECT_TRUE(tcl.running);
  tcl.setRunning(false);
  tcl.pauseEnd();
  EXPECT_FALSE(tcl.running);
}

// That command can pause in turn; the script's pause ending after it does not
// leave it counted as running.
TEST(TclEvaluatorTest, CommandPausedDuringScriptPause)
{
  TclEvaluator tcl(/*interp=*/nullptr, /*logger=*/nullptr);
  tcl.pauseBegin();
  tcl.setRunning(true);
  tcl.pauseBegin();
  EXPECT_FALSE(tcl.running);
  tcl.pauseEnd();
  EXPECT_TRUE(tcl.running);
  tcl.setRunning(false);
  tcl.pauseEnd();
  EXPECT_FALSE(tcl.running);
}

// Two threads of one command paused at once: the command counts as running
// again from the first resume.  That holds the draws back early, but never
// lets one run under the command.
TEST(TclEvaluatorTest, OverlappingPausesNeverDropTheCommand)
{
  TclEvaluator tcl(/*interp=*/nullptr, /*logger=*/nullptr);
  tcl.setRunning(true);
  tcl.pauseBegin();
  tcl.pauseBegin();
  EXPECT_FALSE(tcl.running);
  tcl.pauseEnd();
  EXPECT_TRUE(tcl.running);
  tcl.pauseEnd();
  EXPECT_TRUE(tcl.running);
}

// A draw skipped while a command ran is reported once, when it is done.
TEST(TclEvaluatorTest, SkippedDrawIsReportedOnce)
{
  TclEvaluator tcl(/*interp=*/nullptr, /*logger=*/nullptr);
  tcl.setRunning(true);
  {
    const std::shared_lock<std::shared_mutex> draw(tcl.renderer_mutex);
    tcl.draw_skipped = true;
  }
  EXPECT_TRUE(tcl.setRunning(false));
  EXPECT_FALSE(tcl.setRunning(false));
}

//------------------------------------------------------------------------------
// TileHandler tests
//------------------------------------------------------------------------------

class TileHandlerTest : public tst::Nangate45Fixture
{
 protected:
  void SetUp() override
  {
    block_->setDieArea(odb::Rect(0, 0, 100000, 100000));
    block_->setCoreArea(odb::Rect(0, 0, 100000, 100000));
    gen_ = std::make_shared<TileGenerator>(
        getDb(), /*sta=*/nullptr, getLogger());
    handler_ = std::make_unique<TileHandler>(gen_);
  }

  // Driver (buf1.Z) and sink (buf2.A) placed buffers on a new net.
  odb::dbNet* makeConnectedNet(const char* net_name)
  {
    odb::dbMaster* master = lib_->findMaster("BUF_X16");
    if (!master) {
      return nullptr;
    }
    const std::string base = net_name;
    odb::dbInst* buf1
        = odb::dbInst::create(block_, master, (base + "_drv").c_str());
    buf1->setLocation(10000, 10000);
    buf1->setPlacementStatus(odb::dbPlacementStatus::PLACED);
    odb::dbInst* buf2
        = odb::dbInst::create(block_, master, (base + "_snk").c_str());
    buf2->setLocation(60000, 60000);
    buf2->setPlacementStatus(odb::dbPlacementStatus::PLACED);
    odb::dbNet* net = odb::dbNet::create(block_, net_name);
    buf1->findITerm("Z")->connect(net);
    buf2->findITerm("A")->connect(net);
    return net;
  }

  // Prime the highlight state the way an inspect would, so an overlay request
  // can exercise a "Flywires only" flip against it.
  void primeInspected(const web::Selected& sel)
  {
    std::scoped_lock<std::mutex> lock(state_.selection_mutex);
    state_.current_inspected = sel;
    state_.highlight_source = SessionState::HighlightSource::kInspected;
  }

  // Serves the tile request `json`; returns how many tiles are cached after.
  size_t cachedAfterTile(const std::string& json)
  {
    WebSocketRequest req;
    req.id = 1;
    req.type = WebSocketRequest::kTile;
    req.json = parseObj(json);
    handler_->handleTile(req, state_);
    return gen_->tileCacheSize();
  }

  // An overlay-tile request with the "Flywires only" toggle in a given
  // position.
  static WebSocketRequest overlayRequest(uint32_t id, bool flywires_only)
  {
    WebSocketRequest req;
    req.id = id;
    req.type = WebSocketRequest::kOverlayTile;
    req.json = parseObj(flywires_only
                            ? R"({"z":0,"x":0,"y":0,"flywires_only":true})"
                            : R"({"z":0,"x":0,"y":0,"flywires_only":false})");
    return req;
  }

  // Adds a GatedHeatMap to the session and shows it, which builds its map.
  std::shared_ptr<GatedHeatMap> showGatedHeatMap()
  {
    auto source = std::make_shared<GatedHeatMap>(getLogger());
    source->setChip(chip_);
    {
      std::scoped_lock<std::mutex> lock(state_.heatmap_mutex);
      state_.heatmaps["Gated"] = source;
    }
    WebSocketRequest show_req;
    show_req.type = WebSocketRequest::kSetActiveHeatmap;
    show_req.json = parseObj(R"({"name":"Gated"})");
    EXPECT_EQ(handler_->handleSetActiveHeatMap(show_req, state_).type,
              WebSocketResponse::kJson);
    return source;
  }

  // Runs `request` while a tile of `source` is held inside getVisibleMap(),
  // and checks that it waits for the tile: `calls` moves only once the tile
  // is released.
  void expectWaitsForAHeldTile(
      GatedHeatMap& source,
      const std::function<WebSocketResponse()>& request,
      const std::atomic<int>& calls)
  {
    const int before = calls.load();
    // Declared before `tile`, so it is destroyed after the tile lets the
    // request go.
    std::future<WebSocketResponse> waiting;
    HeldTile tile(*handler_, state_, source);
    ASSERT_TRUE(tile.held());

    waiting = std::async(std::launch::async, request);
    EXPECT_EQ(waiting.wait_for(std::chrono::milliseconds(200)),
              std::future_status::timeout);
    EXPECT_EQ(calls.load(), before) << "the request ran under the tile";

    EXPECT_EQ(tile.release().type, WebSocketResponse::kPng);
    EXPECT_EQ(waiting.get().type, WebSocketResponse::kJson);
    EXPECT_EQ(calls.load(), before + 1);
  }

  std::shared_ptr<TileGenerator> gen_;
  std::unique_ptr<TileHandler> handler_;
  SessionState state_;
};

TEST_F(TileHandlerTest, BoundsReturnsJson)
{
  WebSocketRequest req;
  req.id = 42;
  req.type = WebSocketRequest::kBounds;

  auto resp = handler_->handleTile(req, state_);
  EXPECT_EQ(resp.id, 42u);
  EXPECT_EQ(resp.type, WebSocketResponse::kJson);

  std::string json = payloadStr(resp);
  EXPECT_NE(json.find("\"bounds\""), std::string::npos);
}

TEST_F(TileHandlerTest, LayerExtentsReturnsJson)
{
  WebSocketRequest req;
  req.id = 43;
  req.type = WebSocketRequest::kLayerExtents;

  auto resp = handler_->handleTile(req, state_);
  EXPECT_EQ(resp.id, 43u);
  EXPECT_EQ(resp.type, WebSocketResponse::kJson);

  const boost::json::object json
      = boost::json::parse(payloadStr(resp)).as_object();
  EXPECT_EQ(boost::json::serialize(json),
            boost::json::serialize(serializeLayerExtentsResponse(*gen_)));
}

TEST_F(TileHandlerTest, TechReturnsJson)
{
  WebSocketRequest req;
  req.id = 7;
  req.type = WebSocketRequest::kTech;

  auto resp = handler_->handleTile(req, state_);
  EXPECT_EQ(resp.id, 7u);
  EXPECT_EQ(resp.type, WebSocketResponse::kJson);

  std::string json = payloadStr(resp);
  EXPECT_NE(json.find("\"layers\""), std::string::npos);
  EXPECT_NE(json.find("\"metal1\""), std::string::npos);
  EXPECT_NE(json.find("\"sites\""), std::string::npos);
  EXPECT_NE(json.find("\"has_liberty\""), std::string::npos);
}

TEST_F(TileHandlerTest, TechIncludesHighlightPalette)
{
  WebSocketRequest req;
  req.id = 8;
  req.type = WebSocketRequest::kTech;

  auto resp = handler_->handleTile(req, state_);
  auto root = parseObj(payloadStr(resp));
  ASSERT_TRUE(root.if_contains("highlight_colors"));
  const auto& colors = root.at("highlight_colors").as_array();
  ASSERT_EQ(colors.size(), static_cast<size_t>(web::kNumHighlightSet));
  // Group 0 is kGreen with the Qt highlight alpha (100).
  const auto& first = colors[0].as_array();
  EXPECT_EQ(first[0].as_int64(), 0);
  EXPECT_EQ(first[1].as_int64(), 255);
  EXPECT_EQ(first[2].as_int64(), 0);
  EXPECT_EQ(first[3].as_int64(), 100);
}

// PNG dimensions live in the IHDR chunk: 8-byte signature, 4-byte length,
// 4-byte type, then width and height as big-endian uint32.  Read directly so
// this test needs no PNG decoder dependency.
static uint32_t pngWidth(const std::vector<unsigned char>& png)
{
  if (png.size() < 24) {
    return 0;
  }
  return (static_cast<uint32_t>(png[16]) << 24)
         | (static_cast<uint32_t>(png[17]) << 16)
         | (static_cast<uint32_t>(png[18]) << 8)
         | static_cast<uint32_t>(png[19]);
}

// The device pixel ratio comes from the client — only the browser can know the
// display's ratio — and the server honours it rather than snapping it to a
// fixed ladder.  A snapped ratio renders a tile of the wrong size that the
// browser then rescales, which is the moiré beat the tile pipeline exists to
// avoid, and 1.75 and 2.5 are ordinary Windows scale factors.
//
// The client mirrors this in quantizeDpr() in tile-request.js and sizes its
// merged canvas from its own copy, so a divergence here resamples every tile.
// The viewer's options are query parameters, so the asset lookup must never
// see them.  Without this the whole page 404s with "Resource not found." the
// moment any option is used -- which is how ?mergetiles=0 shipped unusable.
TEST(AssetPathFromTarget, StripsTheQueryString)
{
  EXPECT_EQ(assetPathFromTarget("/?mergetiles=0"), "/index.html");
  EXPECT_EQ(assetPathFromTarget("/?tilebudget=256&mergegroups=8"),
            "/index.html");
  EXPECT_EQ(assetPathFromTarget("/main.js?v=2"), "/main.js");
}

TEST(AssetPathFromTarget, StripsAFragment)
{
  EXPECT_EQ(assetPathFromTarget("/#anchor"), "/index.html");
  EXPECT_EQ(assetPathFromTarget("/main.js#top"), "/main.js");
  // Query before fragment, and a '#' inside the query is still a fragment.
  EXPECT_EQ(assetPathFromTarget("/main.js?a=1#top"), "/main.js");
}

TEST(AssetPathFromTarget, MapsRootOntoTheIndexDocument)
{
  EXPECT_EQ(assetPathFromTarget("/"), "/index.html");
  EXPECT_EQ(assetPathFromTarget(""), "/index.html");
}

TEST(AssetPathFromTarget, LeavesAnOrdinaryPathAlone)
{
  EXPECT_EQ(assetPathFromTarget("/style.css"), "/style.css");
  EXPECT_EQ(assetPathFromTarget("/tile-merge.js"), "/tile-merge.js");
}

// The embedded assets are stored gzipped, so this decides between handing the
// stored bytes over as they are and inflating them first.
TEST(AcceptsGzip, TakesThePlainAndTheListedForms)
{
  EXPECT_TRUE(acceptsGzip("gzip"));
  EXPECT_TRUE(acceptsGzip("gzip, deflate, br"));
  EXPECT_TRUE(acceptsGzip("deflate, gzip"));
  EXPECT_TRUE(acceptsGzip("  gzip  "));
  EXPECT_TRUE(acceptsGzip("x-gzip"));
}

TEST(AcceptsGzip, RefusesWhenGzipIsAbsent)
{
  // Silence is not permission: a client that sends no Accept-Encoding gets
  // the inflated bytes.
  EXPECT_FALSE(acceptsGzip(""));
  EXPECT_FALSE(acceptsGzip("deflate"));
  EXPECT_FALSE(acceptsGzip("identity"));
  // "gzipped" is a different coding; a prefix match would accept it.
  EXPECT_FALSE(acceptsGzip("gzipped"));
}

TEST(AcceptsGzip, HonoursQValues)
{
  EXPECT_TRUE(acceptsGzip("gzip;q=1"));
  EXPECT_TRUE(acceptsGzip("gzip;q=0.5"));
  EXPECT_TRUE(acceptsGzip("deflate;q=0, gzip;q=0.001"));
  // q=0 means "not acceptable", in every spelling.
  EXPECT_FALSE(acceptsGzip("gzip;q=0"));
  EXPECT_FALSE(acceptsGzip("gzip;q=0.0"));
  EXPECT_FALSE(acceptsGzip("gzip;q=0.000, deflate"));
}

TEST(AcceptsGzip, HandlesTheWildcard)
{
  EXPECT_TRUE(acceptsGzip("*"));
  EXPECT_TRUE(acceptsGzip("deflate, *"));
  EXPECT_FALSE(acceptsGzip("*;q=0"));
  // An explicit gzip wins over the wildcard, whichever way it points.
  EXPECT_FALSE(acceptsGzip("*, gzip;q=0"));
  EXPECT_TRUE(acceptsGzip("*;q=0, gzip"));
}

// Codings and parameter names are case-insensitive.
TEST(AcceptsGzip, IgnoresCase)
{
  EXPECT_TRUE(acceptsGzip("GZIP"));
  EXPECT_TRUE(acceptsGzip("X-Gzip"));
  EXPECT_FALSE(acceptsGzip("gzip;Q=0"));
  EXPECT_FALSE(acceptsGzip("*;Q=0"));
}

// Only q counts, and only its own value: level=1 is not a nonzero q.
TEST(AcceptsGzip, ReadsOnlyTheQParameter)
{
  EXPECT_FALSE(acceptsGzip("gzip;q=0;level=1"));
  EXPECT_FALSE(acceptsGzip("gzip;level=1;q=0"));
  EXPECT_TRUE(acceptsGzip("gzip;level=0"));
  // Each coding keeps its own parameters, the last one included.
  EXPECT_TRUE(acceptsGzip("br;q=0, gzip"));
}

TEST(AcceptsGzip, AllowsSpacesAndQuotedValues)
{
  EXPECT_FALSE(acceptsGzip("gzip ; q = 0"));
  EXPECT_TRUE(acceptsGzip("deflate , gzip ; q=0.5"));
  EXPECT_FALSE(acceptsGzip("gzip;q=\"0\""));
  EXPECT_TRUE(acceptsGzip("gzip;q=\"0.5\""));
  EXPECT_FALSE(acceptsGzip("gzip;foo=\"a,b\";q=0"));
}

// x-gzip is an alias of gzip, so entries naming either are weighed together,
// and an explicit refusal wins in either order.
TEST(AcceptsGzip, ConflictingEntriesDoNotDependOnOrder)
{
  EXPECT_FALSE(acceptsGzip("x-gzip;q=1, gzip;q=0"));
  EXPECT_FALSE(acceptsGzip("gzip;q=0, x-gzip;q=1"));
  EXPECT_FALSE(acceptsGzip("gzip, gzip;q=0"));
  EXPECT_FALSE(acceptsGzip("gzip;q=0, gzip"));
  EXPECT_FALSE(acceptsGzip("*, *;q=0"));
  EXPECT_FALSE(acceptsGzip("*;q=0, *"));
  EXPECT_TRUE(acceptsGzip("gzip, x-gzip;q=0.5"));
}

using StringResponse
    = boost::beast::http::response<boost::beast::http::string_body>;

// The response a browser actually receives for an embedded asset.
TEST(ServeEmbeddedAsset, SendsTheStoredBytesWhenGzipIsAccepted)
{
  const EmbeddedAsset* asset = findEmbeddedAsset("/index.html");
  ASSERT_NE(asset, nullptr);
  ASSERT_TRUE(asset->gzipped);
  StringResponse res{boost::beast::http::status::ok, 11};
  serveEmbeddedAsset(*asset, "gzip, deflate, br", res);
  EXPECT_EQ(res.result(), boost::beast::http::status::ok);
  EXPECT_EQ(res[boost::beast::http::field::content_encoding], "gzip");
  EXPECT_EQ(res[boost::beast::http::field::vary], "Accept-Encoding");
  EXPECT_EQ(res.body(), asset->content());
}

TEST(ServeEmbeddedAsset, InflatesWhenGzipIsRefused)
{
  const EmbeddedAsset* asset = findEmbeddedAsset("/index.html");
  ASSERT_NE(asset, nullptr);
  for (const char* accept : {"", "identity", "x-gzip;q=1, gzip;q=0"}) {
    SCOPED_TRACE(accept);
    StringResponse res{boost::beast::http::status::ok, 11};
    serveEmbeddedAsset(*asset, accept, res);
    EXPECT_EQ(res.result(), boost::beast::http::status::ok);
    EXPECT_EQ(res.count(boost::beast::http::field::content_encoding), 0u);
    EXPECT_EQ(res[boost::beast::http::field::vary], "Accept-Encoding");
    EXPECT_EQ(res.body(), assetText(*asset));
  }
}

// The cache stores blank tiles as an empty entry, so a hit has to come back as
// kEmpty too rather than as a zero-byte image the client would fail to decode.
TEST_F(TileHandlerTest, BlankTileStaysEmptyThroughTheCache)
{
  WebSocketRequest req;
  req.id = 1;
  req.type = WebSocketRequest::kTile;
  req.json
      = parseObj(R"({"layer":"metal1","z":0,"x":0,"y":0,"visible_layers":[]})");

  ASSERT_EQ(handler_->handleTile(req, state_).type, WebSocketResponse::kEmpty);
  const auto hit = handler_->handleTile(req, state_);
  EXPECT_EQ(hit.type, WebSocketResponse::kEmpty);
  EXPECT_TRUE(hit.payload.empty());
}

// The converse: a tile that did draw something must still arrive as an image.
// The die outline puts content on every _instances tile.
TEST_F(TileHandlerTest, DrawnTileIsStillAPngResponse)
{
  WebSocketRequest req;
  req.id = 1;
  req.type = WebSocketRequest::kTile;
  req.json = parseObj(
      R"({"layer":"_instances","z":0,"x":0,"y":0,"visible_layers":[]})");

  const auto resp = handler_->handleTile(req, state_);
  EXPECT_EQ(resp.type, WebSocketResponse::kPng);
  EXPECT_FALSE(resp.payload.empty());
}

// The highlight overlay is one of the panes that never merges, and it holds
// nothing at all until something is selected -- so it is the single tile layer
// most worth not sending an image for.
TEST_F(TileHandlerTest, OverlayTileWithNothingSelectedIsEmpty)
{
  const auto resp
      = handler_->handleOverlayTile(overlayRequest(1, false), state_);
  EXPECT_EQ(resp.type, WebSocketResponse::kEmpty);
  EXPECT_TRUE(resp.payload.empty());
}

// Origin validation for the WebSocket handshake (issue #11167, anti-CSWSH).
TEST(WebSocketOriginAllowed, AbsentOriginIsAllowed)
{
  // Non-browser clients (local tooling, tests) send no Origin.
  EXPECT_TRUE(webSocketOriginAllowed("", "localhost:8080"));
}

TEST(WebSocketOriginAllowed, SameOriginIsAllowed)
{
  EXPECT_TRUE(
      webSocketOriginAllowed("http://localhost:8080", "localhost:8080"));
}

TEST(WebSocketOriginAllowed, SameOriginComparisonIsCaseInsensitive)
{
  // A host is case-insensitive; a proxy or client may vary its casing.
  EXPECT_TRUE(
      webSocketOriginAllowed("http://localhost:8080", "LocalHost:8080"));
  EXPECT_TRUE(
      webSocketOriginAllowed("http://LOCALHOST:8080", "localhost:8080"));
}

TEST(WebSocketOriginAllowed, DifferentLoopbackSpellingIsRejected)
{
  // Strict same-origin: a loopback Origin whose spelling differs from the Host
  // the request targeted is rejected (closes the cross-port-localhost vector).
  EXPECT_FALSE(
      webSocketOriginAllowed("http://127.0.0.1:8080", "localhost:8080"));
  EXPECT_FALSE(webSocketOriginAllowed("http://[::1]:8080", "localhost:8080"));
}

TEST(WebSocketOriginAllowed, SameOriginWorksForAnyLoopbackSpelling)
{
  // Any spelling is fine as long as Origin authority and Host match exactly.
  EXPECT_TRUE(
      webSocketOriginAllowed("http://127.0.0.1:8080", "127.0.0.1:8080"));
}

TEST(WebSocketOriginAllowed, CrossOriginIsRejected)
{
  // The F-01 vector: a foreign page opening the loopback socket.
  EXPECT_FALSE(
      webSocketOriginAllowed("https://evil.example", "localhost:8080"));
}

TEST(WebSocketOriginAllowed, LoopbackSuffixIsNotConfusedForLoopback)
{
  EXPECT_FALSE(
      webSocketOriginAllowed("http://localhost.evil.com", "localhost:8080"));
}

TEST(WebSocketOriginAllowed, OpaqueOriginIsRejected)
{
  // A sandboxed iframe / file:// page serializes its Origin as "null".
  EXPECT_FALSE(webSocketOriginAllowed("null", "localhost:8080"));
}

// Browsers before CSP Level 3 do not let 'self' match ws: or wss:.
TEST(ContentSecurityPolicy, NamesTheSameHostWebSocket)
{
  for (const char* host : {"localhost:8080", "127.0.0.1:8080", "viewer-host"}) {
    const std::string policy = contentSecurityPolicy(host);
    EXPECT_NE(policy.find(std::string("connect-src 'self' ws://") + host
                          + " wss://" + host + " data:;"),
              std::string::npos)
        << policy;
  }
}

// A Host a host-source cannot spell must not reach the header: ';' or a
// space would end the directive and let the client add its own sources.
TEST(ContentSecurityPolicy, UnspellableHostGetsSelfOnly)
{
  for (const char* host : {
           "",
           "[::1]:8080",
           "a; script-src *",
           "a b",
           "localhost:",
           "localhost:80a",
           ":8080",
       }) {
    const std::string policy = contentSecurityPolicy(host);
    EXPECT_NE(policy.find("connect-src 'self' data:;"), std::string::npos)
        << host << ": " << policy;
    EXPECT_EQ(policy.find("ws:"), std::string::npos) << host << ": " << policy;
    EXPECT_NE(policy.find("script-src 'self';"), std::string::npos) << policy;
  }
}

// Bind-address classification for web_server -bind (issue #11167).
TEST(ClassifyBindAddress, LoopbackIsRecognised)
{
  EXPECT_EQ(classifyBindAddress("127.0.0.1"), BindAddressKind::kLoopback);
  EXPECT_EQ(classifyBindAddress("::1"), BindAddressKind::kLoopback);
}

TEST(ClassifyBindAddress, NonLoopbackIsExposed)
{
  // 0.0.0.0 was the old hard-coded default: listens on every interface.
  EXPECT_EQ(classifyBindAddress("0.0.0.0"), BindAddressKind::kExposed);
  EXPECT_EQ(classifyBindAddress("::"), BindAddressKind::kExposed);
  EXPECT_EQ(classifyBindAddress("192.168.1.5"), BindAddressKind::kExposed);
}

TEST(ClassifyBindAddress, IPv4MappedIsClassifiedByItsIPv4Part)
{
  // ::ffff:a.b.c.d is an IPv4 bind in v6 clothing; is_loopback() alone would
  // call the loopback one exposed and raise a spurious warning.
  EXPECT_EQ(classifyBindAddress("::ffff:127.0.0.1"),
            BindAddressKind::kLoopback);
  EXPECT_EQ(classifyBindAddress("::ffff:192.168.1.5"),
            BindAddressKind::kExposed);
}

TEST(ClassifyBindAddress, NonLiteralsAreInvalid)
{
  // IP literals only, never resolved — pins the documented contract.
  EXPECT_EQ(classifyBindAddress("localhost"), BindAddressKind::kInvalid);
  EXPECT_EQ(classifyBindAddress(""), BindAddressKind::kInvalid);
  EXPECT_EQ(classifyBindAddress("not-an-ip"), BindAddressKind::kInvalid);
  EXPECT_EQ(classifyBindAddress("999.999.999.999"), BindAddressKind::kInvalid);
}

// The URL the browser is pointed at has to name where the listener actually is.
static std::string browserHost(const std::string& literal)
{
  return browserHostForBind(boost::asio::ip::make_address(literal));
}

TEST(BrowserHostForBind, CanonicalLoopbackAndWildcardBecomeLocalhost)
{
  // localhost resolves to these, and it is inside the wildcard, which is not
  // an address a browser can connect to.
  EXPECT_EQ(browserHost("127.0.0.1"), "localhost");
  EXPECT_EQ(browserHost("::1"), "localhost");
  EXPECT_EQ(browserHost("0.0.0.0"), "localhost");
  EXPECT_EQ(browserHost("::"), "localhost");
}

TEST(BrowserHostForBind, OtherLoopbackAddressesKeepTheirLiteral)
{
  // The bug this pins: localhost resolves to 127.0.0.1, so naming it for the
  // rest of 127.0.0.0/8 sends the browser to a port nobody is listening on.
  EXPECT_EQ(browserHost("127.0.0.2"), "127.0.0.2");
  EXPECT_EQ(browserHost("::ffff:127.0.0.1"), "[::ffff:127.0.0.1]");
}

TEST(BrowserHostForBind, RoutableAddressesKeepTheirLiteral)
{
  EXPECT_EQ(browserHost("192.168.1.5"), "192.168.1.5");
  EXPECT_EQ(browserHost("fd00::1"), "[fd00::1]");  // URLs bracket v6
}

TEST(JoinUnlessSelf, JoinsFromAnotherThread)
{
  std::thread t([] {});
  joinUnlessSelf(t);
  EXPECT_FALSE(t.joinable());
}

TEST(JoinUnlessSelf, IsANoOpOnANonJoinableThread)
{
  std::thread t;
  joinUnlessSelf(t);
  EXPECT_FALSE(t.joinable());
}

TEST(JoinUnlessSelf, DetachesWhenCalledFromTheThreadItself)
{
  // A session's init thread can drop the last reference, and so run the
  // destructor, and this call, on itself.
  std::thread t;
  std::promise<void> assigned;
  // Shared: the thread may still be inside set_value() when the test returns.
  auto detached = std::make_shared<std::promise<void>>();
  auto assigned_done = assigned.get_future();
  auto detached_done = detached->get_future();

  t = std::thread([&t, &assigned_done, detached] {
    // Touching `t` before the assignment completes would race the constructor.
    assigned_done.wait();
    joinUnlessSelf(t);
    detached->set_value();
  });
  assigned.set_value();

  detached_done.wait();
  EXPECT_FALSE(t.joinable());
}

TEST(RunIoContext, LogsAThrowingHandlerAndKeepsRunning)
{
  boost::asio::io_context ioc;
  utl::Logger logger;
  bool ran_after = false;
  boost::asio::post(ioc, [] { throw std::runtime_error("handler failed"); });
  boost::asio::post(ioc, [&ran_after] { ran_after = true; });
  runIoContext(ioc, &logger);
  EXPECT_TRUE(ran_after);
}

// A local session: nothing says the browser lives elsewhere.
static BrowserEnv localEnv()
{
  BrowserEnv env;
  env.display = ":0";
  env.host_name = "workstation";
  return env;
}

TEST(DisplayIsRemote, LocalSpellingsStayLocal)
{
  EXPECT_FALSE(displayIsRemote(":0", "workstation"));
  EXPECT_FALSE(displayIsRemote(":10.0", "workstation"));
  EXPECT_FALSE(displayIsRemote("unix:0", "workstation"));
  EXPECT_FALSE(displayIsRemote("localhost:0", "workstation"));
  EXPECT_FALSE(displayIsRemote("", "workstation"));
}

TEST(DisplayIsRemote, SshForwardedDisplayIsRemote)
{
  // sshd numbers forwarded displays from 10, over TCP to this machine.
  EXPECT_TRUE(displayIsRemote("localhost:10.0", "workstation"));
  EXPECT_TRUE(displayIsRemote("127.0.0.1:10.0", "workstation"));
  EXPECT_TRUE(displayIsRemote("[::1]:10", "workstation"));
  // X11UseLocalhost no: this host's own name.
  EXPECT_TRUE(displayIsRemote("farm-42:10.0", "farm-42"));
}

TEST(DisplayIsRemote, ThisMachineByEitherName)
{
  // $DISPLAY and gethostname() need not agree on short vs fully qualified.
  EXPECT_FALSE(displayIsRemote("workstation:0", "workstation"));
  EXPECT_FALSE(displayIsRemote("workstation:0", "workstation.example.com"));
  EXPECT_FALSE(displayIsRemote("workstation.example.com:0", "workstation"));
}

TEST(DisplayIsRemote, AnotherMachineIsRemote)
{
  // The farm case (issue #11389): a scheduler copied the submitting shell's
  // $DISPLAY onto a compute host.
  EXPECT_TRUE(displayIsRemote("workstation:0", "farm-42"));
  EXPECT_TRUE(displayIsRemote("workstation.example.com:0", "farm-42"));
}

TEST(DisplayIsRemote, HostNamesIgnoreCase)
{
  EXPECT_FALSE(displayIsRemote("LOCALHOST:0", "farm-42"));
  EXPECT_FALSE(displayIsRemote("Workstation:0", "workstation.example.com"));
}

TEST(DisplayIsRemote, IpLiteralIsJudgedByAddress)
{
  const std::vector<boost::asio::ip::address> mine
      = {boost::asio::ip::make_address("10.0.0.5")};
  EXPECT_FALSE(displayIsRemote("10.0.0.5:0", "farm-42", mine));
  EXPECT_TRUE(displayIsRemote("10.0.0.5:0", "farm-42"));
  EXPECT_FALSE(displayIsRemote("127.0.0.2:0", "farm-42"));
  // Never cut at the first dot as a name would be.
  EXPECT_TRUE(displayIsRemote("10.0.0.5:0", "10"));
}

TEST(DisplayIsRemote, BracketedIpv6)
{
  EXPECT_FALSE(displayIsRemote("[::1]:0", "farm-42"));
  EXPECT_TRUE(displayIsRemote("[fd00::5]:0", "farm-42"));
}

TEST(LocalDisplaySocket, ParsesBareDisplaysOnly)
{
  EXPECT_EQ(localDisplaySocket(":1"), "/tmp/.X11-unix/X1");
  EXPECT_EQ(localDisplaySocket(":1.0"), "/tmp/.X11-unix/X1");
  EXPECT_EQ(localDisplaySocket("unix:12"), "/tmp/.X11-unix/X12");
  EXPECT_EQ(localDisplaySocket("localhost:10.0"), "");
  EXPECT_EQ(localDisplaySocket("workstation:0"), "");
  EXPECT_EQ(localDisplaySocket(":-1"), "");
  EXPECT_EQ(localDisplaySocket(":"), "");
  EXPECT_EQ(localDisplaySocket(""), "");
}

// A plain ssh session: no display forwarded.
static BrowserEnv sshEnv()
{
  BrowserEnv env;
  env.ssh_session = true;
  env.host_name = "farm-42";
  env.has_display = false;
  return env;
}

// A VS Code terminal over ssh: the editor's IPC socket and $BROWSER helper.
static BrowserEnv vsCodeEnv()
{
  BrowserEnv env = sshEnv();
  env.vscode_ipc_hook = "/run/user/1000/vscode-ipc-1.sock";
  env.browser = "/home/u/.vscode-server/bin/abc/bin/helpers/browser.sh";
  return env;
}

static LaunchSkip autoSkip(const BrowserEnv& env)
{
  return browserLaunchSkipReason(BrowserLaunch::kAuto, env);
}

TEST(BrowserLaunchSkipReason, VsCodeTerminalOverSshLaunches)
{
  const BrowserEnv env = vsCodeEnv();
  EXPECT_EQ(autoSkip(env), LaunchSkip::kNone);
  EXPECT_TRUE(launchesThroughBrowserEnv(env));
}

TEST(BrowserLaunchSkipReason, VsCodeNeedsBothVariables)
{
  BrowserEnv hook_only = vsCodeEnv();
  hook_only.browser.clear();
  EXPECT_EQ(autoSkip(hook_only), LaunchSkip::kSshSession);

  // A $BROWSER from a shell profile is a browser on this host, not the
  // editor's helper; with a shared home it is the one #11389 is about.
  BrowserEnv browser_only = sshEnv();
  browser_only.browser = "firefox";
  EXPECT_EQ(autoSkip(browser_only), LaunchSkip::kSshSession);
  EXPECT_FALSE(launchesThroughBrowserEnv(browser_only));

  // Even in a VS Code terminal, a profile's $BROWSER is not the helper.
  BrowserEnv profile_browser = vsCodeEnv();
  profile_browser.browser = "firefox";
  EXPECT_EQ(autoSkip(profile_browser), LaunchSkip::kSshSession);
  EXPECT_FALSE(launchesThroughBrowserEnv(profile_browser));
}

TEST(BrowserLaunchCommand, KeepsTheUrlOneArgument)
{
  const std::string url = "http://localhost:1/?ticket=a' b; $(id) `id`";
#ifdef __APPLE__
  const std::string opener = "open";
#else
  const std::string opener = "xdg-open";
#endif
  EXPECT_EQ(browserLaunchCommand(localEnv(), url),
            (std::vector<std::string>{opener, url}));
  const BrowserEnv vscode = vsCodeEnv();
  EXPECT_EQ(browserLaunchCommand(vscode, url),
            (std::vector<std::string>{vscode.browser, url}));
}

TEST(BrowserLaunchSkipReason, WslDisplayIsTheUsersOwn)
{
  // VcXsrv or X410 on the Windows side of WSL: another IP, the same user.
  BrowserEnv env = localEnv();
  env.display = "172.20.0.1:0.0";
  env.wsl = true;
  EXPECT_EQ(autoSkip(env), LaunchSkip::kNone);
}

TEST(BrowserLaunchSkipReason, WslLaunchesWithoutAnXServer)
{
  // The Windows browser needs no display on the Linux side.
  BrowserEnv env = localEnv();
  env.display = "";
  env.has_display = false;
  env.wsl = true;
  EXPECT_EQ(autoSkip(env), LaunchSkip::kNone);
}

TEST(BrowserLaunchSkipReason, BatchJobBeatsEveryException)
{
  BrowserEnv env = vsCodeEnv();
  env.batch_job = true;
  env.display = ":1";
  env.own_local_display = true;
  env.has_display = true;
  EXPECT_EQ(autoSkip(env), LaunchSkip::kBatchJob);
}

TEST(BrowserLaunchSkipReason, OwnDesktopOverSshLaunches)
{
  // A VNC or x2go desktop started from an ssh shell: its X server is ours.
  BrowserEnv env = sshEnv();
  env.display = ":1";
  env.has_display = true;
  env.own_local_display = true;
  EXPECT_EQ(autoSkip(env), LaunchSkip::kNone);
}

TEST(BrowserLaunchSkipReason, ForeignOrForwardedDisplayOverSshSkips)
{
  // Another user's X server would get our browser and the live ticket.
  BrowserEnv foreign = sshEnv();
  foreign.display = ":0";
  foreign.has_display = true;
  EXPECT_EQ(autoSkip(foreign), LaunchSkip::kSshSession);

  BrowserEnv forwarded = sshEnv();
  forwarded.display = "localhost:10.0";
  forwarded.has_display = true;
  EXPECT_EQ(autoSkip(forwarded), LaunchSkip::kSshSession);
}

TEST(BrowserLaunchSkipReason, ForwardedDisplayWithoutSshVariablesSkips)
{
  // docker_shell and sudo pass $DISPLAY on, but not SSH_CONNECTION.
  BrowserEnv env = localEnv();
  env.display = "localhost:10.0";
  env.has_display = true;
  EXPECT_EQ(autoSkip(env), LaunchSkip::kRemoteDisplay);
}

TEST(BrowserLaunchSkipReason, LocalSessionLaunches)
{
  EXPECT_EQ(autoSkip(localEnv()), LaunchSkip::kNone);
}

TEST(BrowserLaunchSkipReason, NamesTheClauseThatDecided)
{
  BrowserEnv ssh = localEnv();
  ssh.ssh_session = true;
  EXPECT_EQ(autoSkip(ssh), LaunchSkip::kSshSession);

  // A batch job runs wherever the scheduler put it, and inherits the
  // submitting shell's $DISPLAY.
  BrowserEnv batch = localEnv();
  batch.batch_job = true;
  EXPECT_EQ(autoSkip(batch), LaunchSkip::kBatchJob);

  BrowserEnv remote_display = localEnv();
  remote_display.display = "workstation:0";
  remote_display.host_name = "farm-42";
  EXPECT_EQ(autoSkip(remote_display), LaunchSkip::kRemoteDisplay);

  BrowserEnv headless = localEnv();
  headless.has_display = false;
  headless.display = "";
  EXPECT_EQ(autoSkip(headless), LaunchSkip::kNoDisplay);

  BrowserEnv opted_out = localEnv();
  opted_out.no_browser = true;
  EXPECT_EQ(autoSkip(opted_out), LaunchSkip::kOptOut);

  EXPECT_EQ(browserLaunchSkipReason(BrowserLaunch::kNever, localEnv()),
            LaunchSkip::kFlag);
}

TEST(BrowserLaunchSkipReason, AlwaysBeatsEveryClause)
{
  BrowserEnv hostile = localEnv();
  hostile.ssh_session = true;
  hostile.batch_job = true;
  hostile.display = "workstation:0";
  hostile.host_name = "farm-42";
  hostile.no_browser = true;
  hostile.has_display = false;
  EXPECT_EQ(browserLaunchSkipReason(BrowserLaunch::kAlways, hostile),
            LaunchSkip::kNone);
}

TEST(BrowserSkipReasonText, EveryReasonReadsInsideTheMessage)
{
  EXPECT_TRUE(browserSkipReasonText(LaunchSkip::kNone).empty());
  for (const LaunchSkip reason : {
           LaunchSkip::kFlag,
           LaunchSkip::kOptOut,
           LaunchSkip::kSshSession,
           LaunchSkip::kBatchJob,
           LaunchSkip::kRemoteDisplay,
           LaunchSkip::kNoDisplay,
       }) {
    EXPECT_FALSE(browserSkipReasonText(reason).empty());
  }
}

TEST(BrowserLaunchFromString, KnownModesAndFallback)
{
  EXPECT_EQ(browserLaunchFromString("never"), BrowserLaunch::kNever);
  EXPECT_EQ(browserLaunchFromString("always"), BrowserLaunch::kAlways);
  EXPECT_EQ(browserLaunchFromString("auto"), BrowserLaunch::kAuto);
  // Never a reason to fail starting the server.
  EXPECT_EQ(browserLaunchFromString(""), BrowserLaunch::kAuto);
  EXPECT_EQ(browserLaunchFromString("maybe"), BrowserLaunch::kAuto);
}

TEST(ReachabilityHint, LoopbackNamesTheHostAndBothEndsOfThePort)
{
  EXPECT_EQ(reachabilityHint(BindAddressKind::kLoopback,
                             boost::asio::ip::make_address("127.0.0.1"),
                             "farm-42",
                             8080,
                             "/?token=abc"),
            "To reach it from another machine, forward the port: ssh -L "
            "8080:localhost:8080 farm-42");
}

TEST(ReachabilityHint, LoopbackTunnelNamesTheAddressItListensOn)
{
  // 127.0.0.0/8 is all loopback: a tunnel to "localhost" would land on
  // 127.0.0.1, where nothing is bound.  Its near end is localhost, though,
  // so the url to open there is not the 127.0.0.2 one reported.
  EXPECT_EQ(reachabilityHint(BindAddressKind::kLoopback,
                             boost::asio::ip::make_address("127.0.0.2"),
                             "farm-42",
                             8080,
                             "/?token=abc"),
            "To reach it from another machine, forward the port: ssh -L "
            "8080:127.0.0.2:8080 farm-42, then open "
            "http://localhost:8080/?token=abc");
}

TEST(ReachabilityHint, WildcardNamesThisHostInsteadOfATunnel)
{
  // With -bind 0.0.0.0 the port is open to the network, but the reported url
  // says "localhost", and a tunnel to it would be pointless.
  const std::string hint
      = reachabilityHint(BindAddressKind::kExposed,
                         boost::asio::ip::make_address("0.0.0.0"),
                         "farm-42",
                         8080,
                         "/?token=abc");
  // The url the user is told to open elsewhere has to carry the token, or it
  // is refused on arrival.
  EXPECT_NE(hint.find("http://farm-42:8080/?token=abc"), std::string::npos);
  EXPECT_EQ(hint.find("ssh -L"), std::string::npos);
}

TEST(ReachabilityHint, ConcreteAddressNeedsNeitherTunnelNorHostName)
{
  // -bind 10.0.0.5: the address is already in the url the user was given.
  const std::string hint
      = reachabilityHint(BindAddressKind::kExposed,
                         boost::asio::ip::make_address("10.0.0.5"),
                         "farm-42",
                         8080,
                         "/?token=abc");
  EXPECT_EQ(hint.find("ssh -L"), std::string::npos);
  EXPECT_EQ(hint.find("farm-42"), std::string::npos);
}

TEST(OtherMachineUrl, IsTheUrlTheHintNames)
{
  // serve() prints these with the token, and the hint only with it redacted.
  EXPECT_EQ(otherMachineUrl(BindAddressKind::kLoopback,
                            boost::asio::ip::make_address("127.0.0.2"),
                            "farm-42",
                            8080,
                            "/?token=abc"),
            "http://localhost:8080/?token=abc");
  EXPECT_EQ(otherMachineUrl(BindAddressKind::kExposed,
                            boost::asio::ip::make_address("0.0.0.0"),
                            "farm-42",
                            8080,
                            "/?token=abc"),
            "http://farm-42:8080/?token=abc");
}

TEST(OtherMachineUrl, IsEmptyWhenTheReportedUrlServes)
{
  // Through a tunnel to localhost, or at an address already in the url.
  EXPECT_EQ(otherMachineUrl(BindAddressKind::kLoopback,
                            boost::asio::ip::make_address("127.0.0.1"),
                            "farm-42",
                            8080,
                            "/?token=abc"),
            "");
  EXPECT_EQ(otherMachineUrl(BindAddressKind::kExposed,
                            boost::asio::ip::make_address("10.0.0.5"),
                            "farm-42",
                            8080,
                            "/?token=abc"),
            "");
}

TEST(GenerateAuthToken, IsHexAndUnpredictable)
{
  const std::string token = generateAuthToken();
  EXPECT_EQ(token.size(), 32u);  // 128 bits
  EXPECT_TRUE(std::ranges::all_of(token, [](const char c) {
    return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f');
  }));
  // Not proof of entropy, but a token minted from a clock-free source must
  // not repeat between two calls in the same process.
  EXPECT_NE(token, generateAuthToken());
}

TEST(RequestTokenAllowed, AcceptsTheExactToken)
{
  EXPECT_TRUE(requestTokenAllowed("/ws?token=abc123", "abc123"));
  EXPECT_TRUE(requestTokenAllowed("/?token=abc123", "abc123"));
  // Other parameters may sit on either side of it.
  EXPECT_TRUE(requestTokenAllowed("/?mergetiles=0&token=abc123&x=1", "abc123"));
}

TEST(RequestTokenAllowed, RejectsAnythingElse)
{
  EXPECT_FALSE(requestTokenAllowed("/ws", "abc123"));
  EXPECT_FALSE(requestTokenAllowed("/ws?token=", "abc123"));
  EXPECT_FALSE(requestTokenAllowed("/ws?token=wrong", "abc123"));
  // A prefix and an extension of the real token are both wrong: a length
  // check is part of the comparison, not an optimization skipped for it.
  EXPECT_FALSE(requestTokenAllowed("/ws?token=abc12", "abc123"));
  EXPECT_FALSE(requestTokenAllowed("/ws?token=abc1234", "abc123"));
  // The parameter name is exact; "tokens" is not "token".
  EXPECT_FALSE(requestTokenAllowed("/ws?tokens=abc123", "abc123"));
}

TEST(RequestTokenAllowed, DecodesThePercentEncodedValue)
{
  EXPECT_TRUE(requestTokenAllowed("/ws?token=a%2Bb", "a+b"));
}

TEST(RequestTokenAllowed, AnEmptyExpectedTokenMatchesNothing)
{
  // Fail closed: with no token minted there is nothing to present.
  EXPECT_FALSE(requestTokenAllowed("/ws", ""));
  EXPECT_FALSE(requestTokenAllowed("/ws?token=", ""));
}

TEST(AuthRedirectTarget, SwapsTheTicketForTheToken)
{
  EXPECT_EQ(authRedirectTarget("/?ticket=abc", "tok"), "/?token=tok");
  EXPECT_EQ(authRedirectTarget("/index.html?ticket=abc", "tok"),
            "/index.html?token=tok");
}

TEST(AuthRedirectTarget, KeepsTheViewerOptionsAroundIt)
{
  // ?mergetiles=0 and friends are how the viewer is A/B tested; losing them
  // in the redirect would silently ignore what the user asked for.
  EXPECT_EQ(authRedirectTarget("/?ticket=abc&mergetiles=0", "tok"),
            "/?token=tok&mergetiles=0");
  EXPECT_EQ(
      authRedirectTarget("/?mergetiles=0&ticket=abc&tilebudget=500", "tok"),
      "/?token=tok&mergetiles=0&tilebudget=500");
}

TEST(AuthRedirectTarget, PassesEncodedValuesThroughUntouched)
{
  // The query is copied byte for byte; decoding and re-encoding here would
  // be a chance to mangle a value for no gain.
  EXPECT_EQ(authRedirectTarget("/?ticket=abc&vis=%7B%22a%22%3A1%7D", "tok"),
            "/?token=tok&vis=%7B%22a%22%3A1%7D");
}

TEST(AuthRedirectTarget, HandlesATargetWithNoQueryAtAll)
{
  EXPECT_EQ(authRedirectTarget("/", "tok"), "/?token=tok");
}

TEST(SessionAuth, RedeemsTheTicketExactlyOnce)
{
  SessionAuth auth("tok", "tik", std::chrono::seconds(300));
  EXPECT_EQ(auth.token(), "tok");
  EXPECT_EQ(auth.ticket(), "tik");

  EXPECT_EQ(auth.redeemTicket("tik"), TicketUse::kRedeemed);
  // The whole point: what `ps` saw on the browser's command line stops
  // working as soon as the browser has used it, and says it was used.
  EXPECT_EQ(auth.redeemTicket("tik"), TicketUse::kReused);
  EXPECT_EQ(auth.redeemTicket("tik"), TicketUse::kReused);
  EXPECT_EQ(auth.token(), "tok");
}

TEST(SessionAuth, RejectsAWrongOrEmptyTicket)
{
  SessionAuth auth("tok", "tik", std::chrono::seconds(300));
  EXPECT_EQ(auth.redeemTicket("nope"), TicketUse::kRefused);
  EXPECT_EQ(auth.redeemTicket(""), TicketUse::kRefused);
  EXPECT_EQ(auth.redeemTicket("ti"), TicketUse::kRefused);
  EXPECT_EQ(auth.redeemTicket("tikk"), TicketUse::kRefused);
  // None of those consumed it.
  EXPECT_EQ(auth.redeemTicket("tik"), TicketUse::kRedeemed);
  // Nor does a wrong one pass for a reuse afterwards.
  EXPECT_EQ(auth.redeemTicket("nope"), TicketUse::kRefused);
}

TEST(SessionAuth, RejectsAnExpiredTicket)
{
  SessionAuth auth("tok", "tik", std::chrono::seconds(0));
  EXPECT_EQ(auth.redeemTicket("tik"), TicketUse::kRefused);
}

TEST(SessionAuth, RevokedTicketIsRefused)
{
  // Not kReused: a launch reported as failed may still have opened a browser,
  // and that one is not someone else.
  SessionAuth auth("tok", "tik", std::chrono::seconds(300));
  auth.revokeTicket();
  EXPECT_EQ(auth.redeemTicket("tik"), TicketUse::kRefused);
}

TEST(SessionAuth, RevokingARedeemedTicketKeepsItRedeemed)
{
  // The browser can redeem it before launchBrowser() reports a failure.
  SessionAuth auth("tok", "tik", std::chrono::seconds(300));
  EXPECT_EQ(auth.redeemTicket("tik"), TicketUse::kRedeemed);
  auth.revokeTicket();
  EXPECT_EQ(auth.redeemTicket("tik"), TicketUse::kReused);
}

TEST(SessionAuth, ReportsOnlyTheFirstReuse)
{
  SessionAuth auth("tok", "tik", std::chrono::seconds(300));
  EXPECT_TRUE(auth.firstReuse());
  EXPECT_FALSE(auth.firstReuse());
  // Independent of the WebSocket rejections.
  EXPECT_TRUE(auth.firstRejection());
}

TEST(SessionAuth, ReportsOnlyTheFirstRejection)
{
  SessionAuth auth("tok", "tik", std::chrono::seconds(300));
  EXPECT_TRUE(auth.firstRejection());
  EXPECT_FALSE(auth.firstRejection());
  EXPECT_FALSE(auth.firstRejection());
}

TEST(ParseQuery, DecodesValuesAndIgnoresValuelessKeys)
{
  const auto params = parseQuery("/download/image?type=entire&filename=a%20b");
  EXPECT_EQ(params.at("type"), "entire");
  EXPECT_EQ(params.at("filename"), "a b");

  EXPECT_TRUE(parseQuery("/index.html").empty());
  EXPECT_TRUE(parseQuery("/ws?flag").empty());
}

TEST(UrlDecode, ASignIsNotAHexDigit)
{
  // Read as signed hex these would turn into a NUL byte and 0xff.
  EXPECT_EQ(urlDecode("%-0"), "%-0");
  EXPECT_EQ(urlDecode("%-1x"), "%-1x");
}

TEST_F(TileHandlerTest, HonoursTheClientReportedDpr)
{
  struct Case
  {
    double requested;
    uint32_t expected_px;
  };
  // 256 * dpr, rounded — matching renderTileBuffer.
  const Case cases[] = {
      {.requested = 1.0, .expected_px = 256},
      {.requested = 1.25, .expected_px = 320},
      // 1.75 was snapped to 1.5 (384 px) by the old ladder.
      {.requested = 1.75, .expected_px = 448},
      {.requested = 2.0, .expected_px = 512},
      // 2.5 was snapped to 2.0 (512 px).
      {.requested = 2.5, .expected_px = 640},
  };
  for (const Case& c : cases) {
    WebSocketRequest req;
    req.id = 1;
    req.type = WebSocketRequest::kTile;
    req.json = parseObj(
        R"({"layer":"_instances","z":0,"x":0,"y":0,"visible_layers":[],"dpr":)"
        + std::to_string(c.requested) + "}");
    auto resp = handler_->handleTile(req, state_);
    ASSERT_EQ(resp.type, WebSocketResponse::kPng) << "dpr " << c.requested;
    EXPECT_EQ(pngWidth(resp.payload), c.expected_px)
        << "dpr " << c.requested << " must render at 256*dpr";
  }
}

TEST_F(TileHandlerTest, RoundsDprToBoundTheCacheKeySpace)
{
  // dpr is part of the tile-cache key, so an unrounded ratio would fork its own
  // set of cached tiles for every trailing digit.  Two decimals is the bound.
  WebSocketRequest req;
  req.id = 1;
  req.type = WebSocketRequest::kTile;
  req.json = parseObj(
      R"({"layer":"_instances","z":0,"x":0,"y":0,"visible_layers":[],)"
      R"("dpr":1.3333333})");
  auto resp = handler_->handleTile(req, state_);
  ASSERT_EQ(resp.type, WebSocketResponse::kPng);
  // 1.33, not 1.3333333: round(256 * 1.33) = 340.
  EXPECT_EQ(pngWidth(resp.payload), 340u);
}

TEST_F(TileHandlerTest, ClampsDprIntoRange)
{
  for (const auto& [requested, expected] :
       std::vector<std::pair<std::string, uint32_t>>{
           {"0.5", 256},
           {"-1", 256},
           {"8", 768},
       }) {
    WebSocketRequest req;
    req.id = 1;
    req.type = WebSocketRequest::kTile;
    req.json = parseObj(
        R"({"layer":"_instances","z":0,"x":0,"y":0,"visible_layers":[],"dpr":)"
        + requested + "}");
    auto resp = handler_->handleTile(req, state_);
    ASSERT_EQ(resp.type, WebSocketResponse::kPng) << "dpr " << requested;
    EXPECT_EQ(pngWidth(resp.payload), expected) << "dpr " << requested;
  }
}

// The client names the exact device-pixel square the tile will be displayed in,
// because neither end can derive it: a tile's CSS box is a whole number of
// device pixels only when tileSize*dpr is, and at a 1.6667 display scale
// 256*dpr is 426.67 -- a size no image can have.  A tile that is not the size
// of its box is resampled by the browser, which fades its edges into its
// neighbours: the tile seams this replaced.
TEST_F(TileHandlerTest, HonoursTheClientRequestedPixelCount)
{
  // The sizes a 240 CSS px tile works out to across real display ratios.
  for (const uint32_t px : {240u, 300u, 320u, 360u, 400u, 420u, 480u, 720u}) {
    WebSocketRequest req;
    req.id = 1;
    req.type = WebSocketRequest::kTile;
    req.json = parseObj(
        R"({"layer":"_instances","z":0,"x":0,"y":0,"visible_layers":[],)"
        R"("dpr":1.67,"tile_px":)"
        + std::to_string(px) + "}");
    auto resp = handler_->handleTile(req, state_);
    ASSERT_EQ(resp.type, WebSocketResponse::kPng) << px;
    EXPECT_EQ(pngWidth(resp.payload), px)
        << "asked for " << px << " px and must not get 256*dpr";
  }
}

TEST_F(TileHandlerTest, PixelCountOverridesWhateverDprWouldHaveDerived)
{
  // The two are independent inputs: the count sizes the tile, the ratio scales
  // what is authored in CSS px (fonts, stroke widths, the sub-resolution cull).
  for (const char* dpr : {"1", "1.25", "1.67", "3"}) {
    WebSocketRequest req;
    req.id = 1;
    req.type = WebSocketRequest::kTile;
    req.json = parseObj(
        R"({"layer":"_instances","z":0,"x":0,"y":0,"visible_layers":[],"dpr":)"
        + std::string(dpr) + R"(,"tile_px":400})");
    auto resp = handler_->handleTile(req, state_);
    ASSERT_EQ(resp.type, WebSocketResponse::kPng) << dpr;
    EXPECT_EQ(pngWidth(resp.payload), 400u) << "dpr " << dpr;
  }
}

TEST_F(TileHandlerTest, ClampsThePixelCountIntoRange)
{
  // A render allocates about tile_px^2 * 4 bytes, so a malformed or
  // hostile count must not be taken at face value.  0 and negatives mean "not
  // specified" and fall back to 256*dpr.
  const std::vector<std::pair<std::string, uint32_t>> cases = {
      {"0", 256},        // unspecified -> 256 * dpr(1)
      {"-5", 256},       // nonsense -> same
      {"16", 32},        // below the floor
      {"100000", 2048},  // above the ceiling
  };
  for (const auto& [requested, expected] : cases) {
    WebSocketRequest req;
    req.id = 1;
    req.type = WebSocketRequest::kTile;
    req.json = parseObj(
        R"({"layer":"_instances","z":0,"x":0,"y":0,"visible_layers":[],)"
        R"("dpr":1,"tile_px":)"
        + requested + "}");
    auto resp = handler_->handleTile(req, state_);
    ASSERT_EQ(resp.type, WebSocketResponse::kPng) << requested;
    EXPECT_EQ(pngWidth(resp.payload), expected) << "tile_px " << requested;
  }
}

TEST_F(TileHandlerTest, PixelCountIsPartOfTheTileCacheKey)
{
  // Two clients on different displays ask for different pixel counts of the
  // same tile, and they are different images.  Without this in the key the
  // second one is served the first one's size and the browser rescales it.
  const auto render = [&](const std::string& px) {
    WebSocketRequest req;
    req.id = 1;
    req.type = WebSocketRequest::kTile;
    req.json = parseObj(
        R"({"layer":"_instances","z":0,"x":0,"y":0,"visible_layers":[],)"
        R"("dpr":1.67,"tile_px":)"
        + px + "}");
    auto resp = handler_->handleTile(req, state_);
    EXPECT_EQ(resp.type, WebSocketResponse::kPng);
    return pngWidth(resp.payload);
  };
  EXPECT_EQ(render("400"), 400u);
  EXPECT_EQ(render("480"), 480u);
  // ...and back, which must come from the cache at its own size, not the last
  // one rendered.
  EXPECT_EQ(render("400"), 400u);
}

// A tech-layer tile does not read visible_layers, so a toggle of another layer
// must not cost it its cache entry; the tiles that do read it keep it keyed.
TEST_F(TileHandlerTest, LayerTileCacheIgnoresVisibleLayers)
{
  const auto cached_after
      = [&](const std::string& layer, const std::string& visible) {
          return cachedAfterTile(R"({"layer":")" + layer
                                 + R"(","z":0,"x":0,"y":0,"visible_layers":)"
                                 + visible + "}");
        };
  const size_t after_metal1 = cached_after("metal1", R"(["metal1"])");
  EXPECT_EQ(cached_after("metal1", R"(["metal1","metal2"])"), after_metal1)
      << "a metal1 tile missed the cache because another layer was toggled";

  const size_t after_pins = cached_after("_pins", R"(["metal1"])");
  EXPECT_EQ(cached_after("_pins", R"(["metal1","metal2"])"), after_pins + 1)
      << "_pins filters by visible_layers, so it must stay in its key";
}

// Two dies' rows of one layer name differ only in `chiplet`, so it keys the
// cache; hiding another die must not cost a row its entry, hiding its own must.
TEST_F(TileHandlerTest, ScopedTileCacheIgnoresOtherChiplets)
{
  // Only the key is under test, so the dies need not exist (the fixture's
  // single chip has an empty path, which scopes nothing).
  const auto cached_after = [&](const std::string& die,
                                const std::string& visible_chiplets) {
    return cachedAfterTile(R"({"layer":"metal1","chiplet":")" + die
                           + R"(","z":0,"x":0,"y":0,"visible_layers":[],)"
                           + R"("visible_chiplets":)" + visible_chiplets + "}");
  };
  const std::string both = R"(["top/die0","top/die1"])";
  const size_t first = cached_after("top/die0", both);
  EXPECT_EQ(cached_after("top/die1", both), first + 1)
      << "one die's row was served the other die's tile";
  EXPECT_EQ(cached_after("top/die0", R"(["top/die0"])"), first + 1)
      << "another die's visibility moved this die's cache key";
  EXPECT_EQ(cached_after("top/die0", R"(["top/die1"])"), first + 2)
      << "the die's own visibility must stay in its key";
}

TEST_F(TileHandlerTest, TileReturnsPng)
{
  // _instances rather than a tech layer: the die outline puts content on it, so
  // there is an image to check the framing of.  A layer with nothing in it
  // comes back as kEmpty instead (see EmptyTile).
  WebSocketRequest req;
  req.id = 99;
  req.type = WebSocketRequest::kTile;
  req.json = parseObj(
      R"({"layer":"_instances","z":0,"x":0,"y":0,"visible_layers":[]})");

  auto resp = handler_->handleTile(req, state_);
  EXPECT_EQ(resp.id, 99u);
  EXPECT_EQ(resp.type, WebSocketResponse::kPng);
  EXPECT_FALSE(resp.payload.empty());
  // PNG magic bytes
  EXPECT_GE(resp.payload.size(), 8u);
  EXPECT_EQ(resp.payload[0], 0x89);
  EXPECT_EQ(resp.payload[1], 'P');
  EXPECT_EQ(resp.payload[2], 'N');
  EXPECT_EQ(resp.payload[3], 'G');
}

// A layer with nothing in the tile comes back carrying nothing.  Sending the
// transparent PNG instead would make the client decode it and hold a full-size
// bitmap for an image with nothing in it, and most of the tiles in a viewport
// are exactly this one.
TEST_F(TileHandlerTest, EmptyTile)
{
  WebSocketRequest req;
  req.id = 1;
  req.type = WebSocketRequest::kTile;
  req.json
      = parseObj(R"({"layer":"metal1","z":0,"x":0,"y":0,"visible_layers":[]})");

  auto resp = handler_->handleTile(req, state_);
  EXPECT_EQ(resp.type, WebSocketResponse::kEmpty);
  EXPECT_TRUE(resp.payload.empty());
}

TEST_F(TileHandlerTest, BaseTileExcludesHighlights)
{
  // Put a highlight rect in the state — base tiles should NOT include it.
  {
    std::scoped_lock<std::mutex> lock(state_.selection_mutex);
    state_.highlight_rects.emplace_back(0, 0, 50000, 50000);
  }

  WebSocketRequest req;
  req.id = 2;
  req.type = WebSocketRequest::kTile;
  req.json = parseObj(
      R"({"layer":"_instances","z":0,"x":0,"y":0,"visible_layers":[]})");

  // Should not crash and should return valid PNG (without highlights)
  auto resp = handler_->handleTile(req, state_);
  EXPECT_EQ(resp.type, WebSocketResponse::kPng);
  EXPECT_FALSE(resp.payload.empty());
}

TEST_F(TileHandlerTest, OverlayTileReturnsPng)
{
  // The overlay draws nothing until something is highlighted, and then comes
  // back as kEmpty (see OverlayTileWithNothingSelectedIsEmpty).  Give it a
  // highlight so there is an image to check the framing of.
  {
    std::scoped_lock<std::mutex> lock(state_.selection_mutex);
    state_.highlight_rects.emplace_back(0, 0, 50000, 50000);
  }
  WebSocketRequest req;
  req.id = 10;
  req.type = WebSocketRequest::kOverlayTile;
  req.json = parseObj(R"({"z":0,"x":0,"y":0})");

  auto resp = handler_->handleOverlayTile(req, state_);
  EXPECT_EQ(resp.id, 10u);
  EXPECT_EQ(resp.type, WebSocketResponse::kPng);
  EXPECT_FALSE(resp.payload.empty());
  // PNG magic bytes
  EXPECT_GE(resp.payload.size(), 8u);
  EXPECT_EQ(resp.payload[0], 0x89);
  EXPECT_EQ(resp.payload[1], 'P');
  EXPECT_EQ(resp.payload[2], 'N');
  EXPECT_EQ(resp.payload[3], 'G');
}

// The overlay is composited over the layer tiles in the browser, so it has to
// come back at the same pixel count they do; a 256 px overlay stretched over a
// 400 px layer tile is blurry and no longer sits on the shapes it annotates.
TEST_F(TileHandlerTest, OverlayTileHonoursTheRequestedPixelCount)
{
  {
    std::scoped_lock<std::mutex> lock(state_.selection_mutex);
    state_.highlight_rects.emplace_back(0, 0, 50000, 50000);
  }
  for (const uint32_t px : {240u, 320u, 400u, 480u}) {
    WebSocketRequest req;
    req.id = 10;
    req.type = WebSocketRequest::kOverlayTile;
    req.json = parseObj(R"({"z":0,"x":0,"y":0,"dpr":1.67,"tile_px":)"
                        + std::to_string(px) + "}");
    auto resp = handler_->handleOverlayTile(req, state_);
    ASSERT_EQ(resp.type, WebSocketResponse::kPng) << px;
    EXPECT_EQ(pngWidth(resp.payload), px) << "asked for " << px << " px";
  }
}

TEST_F(TileHandlerTest, OverlayTileClampsAndFallsBack)
{
  // Sizing is read off the returned PNG, so the overlay has to have something
  // to draw; with nothing highlighted it comes back empty and carries no image.
  {
    std::scoped_lock<std::mutex> lock(state_.selection_mutex);
    state_.highlight_rects.emplace_back(0, 0, 50000, 50000);
  }
  const std::vector<std::pair<std::string, uint32_t>> cases = {
      {R"("dpr":1)", 256},                    // unspecified -> 256 * dpr
      {R"("dpr":2)", 512},                    // ...which follows dpr
      {R"("dpr":1,"tile_px":0)", 256},        // explicit "not specified"
      {R"("dpr":1,"tile_px":100000)", 2048},  // above the ceiling
  };
  for (const auto& [fields, expected] : cases) {
    WebSocketRequest req;
    req.id = 10;
    req.type = WebSocketRequest::kOverlayTile;
    req.json = parseObj(R"({"z":0,"x":0,"y":0,)" + fields + "}");
    auto resp = handler_->handleOverlayTile(req, state_);
    ASSERT_EQ(resp.type, WebSocketResponse::kPng) << fields;
    EXPECT_EQ(pngWidth(resp.payload), expected) << fields;
  }
}

TEST_F(TileHandlerTest, OverlayTileUsesHighlightState)
{
  // Put a highlight rect in the state
  {
    std::scoped_lock<std::mutex> lock(state_.selection_mutex);
    state_.highlight_rects.emplace_back(0, 0, 50000, 50000);
  }

  WebSocketRequest req;
  req.id = 11;
  req.type = WebSocketRequest::kOverlayTile;
  req.json = parseObj(R"({"z":0,"x":0,"y":0})");

  // Should not crash and should return valid PNG with highlights
  auto resp = handler_->handleOverlayTile(req, state_);
  EXPECT_EQ(resp.type, WebSocketResponse::kPng);
  EXPECT_FALSE(resp.payload.empty());
}

//------------------------------------------------------------------------------
// "Flywires only" (Misc toggle) — selection flywires on the overlay
//------------------------------------------------------------------------------

TEST_F(TileHandlerTest, FlywiresOnlySuppressesWireShapes)
{
  odb::dbNet* net = makeConnectedNet("sig");
  ASSERT_NE(net, nullptr);

  static FakeNetDescriptor net_descriptor;
  primeInspected(net_descriptor.makeSelected(std::any(net)));

  // Toggle ON via overlay request: highlight re-derived as flywires.
  WebSocketRequest req = overlayRequest(20, /*flywires_only=*/true);
  auto resp = handler_->handleOverlayTile(req, state_);
  EXPECT_EQ(resp.type, WebSocketResponse::kPng);

  {
    std::scoped_lock<std::mutex> lock(state_.selection_mutex);
    EXPECT_FALSE(state_.highlight_lines.empty())
        << "flywires_only should produce driver->sink lines";
    for (const auto& r : state_.highlight_rects) {
      EXPECT_LT(r.dx(), FakeNetDescriptor::kWireRectSize)
          << "wire shapes must be suppressed in flywire mode";
    }
  }

  // Toggle back OFF: unrouted net keeps its flywires (GUI fallback) and
  // the descriptor's wire shapes are collected again.
  req = overlayRequest(21, /*flywires_only=*/false);
  resp = handler_->handleOverlayTile(req, state_);
  EXPECT_EQ(resp.type, WebSocketResponse::kPng);
  {
    std::scoped_lock<std::mutex> lock(state_.selection_mutex);
    EXPECT_FALSE(state_.highlight_lines.empty())
        << "unrouted net keeps flywires with the toggle off (GUI parity)";
    bool has_wire_rect = false;
    for (const auto& r : state_.highlight_rects) {
      has_wire_rect
          = has_wire_rect || r.dx() == FakeNetDescriptor::kWireRectSize;
    }
    EXPECT_TRUE(has_wire_rect)
        << "descriptor wire shapes should return when the toggle is off";
  }
}

// A net descriptor that draws the driver->sink fan itself, the way the real
// DbNetDescriptor does for an unrouted net (draw_flywires stays true when
// there is no wire and no guides).  FakeNetDescriptor draws only a wire rect,
// so on its own it cannot catch the fan being collected twice.
class FlywireDrawingNetDescriptor : public FakeNetDescriptor
{
 public:
  void highlight(const std::any& object, web::Painter& painter) const override
  {
    FakeNetDescriptor::highlight(object, painter);
    painter.drawLine(odb::Point(0, 0), odb::Point(1000, 1000));
  }
};

// ShapeCollector captures drawLine, so the descriptor's own fan and the fan
// collectNetFlightLines derives are the same lines.  Taking both drew every
// flywire twice and let a large net exceed the kMaxFlywires budget.
TEST_F(TileHandlerTest, UnroutedNetFlywiresAreNotCollectedTwice)
{
  odb::dbNet* net = makeConnectedNet("dup");
  ASSERT_NE(net, nullptr);
  ASSERT_EQ(net->getWire(), nullptr);
  ASSERT_TRUE(net->getGuides().empty());

  static FlywireDrawingNetDescriptor net_descriptor;
  primeInspected(net_descriptor.makeSelected(std::any(net)));

  // Toggle off: one driver and one sink, so exactly one flywire.
  WebSocketRequest req = overlayRequest(30, /*flywires_only=*/false);
  // A flip is what re-derives the highlight, so start from the other state.
  {
    std::scoped_lock<std::mutex> lock(state_.selection_mutex);
    state_.flywires_only = true;
  }
  auto resp = handler_->handleOverlayTile(req, state_);
  EXPECT_EQ(resp.type, WebSocketResponse::kPng);

  std::scoped_lock<std::mutex> lock(state_.selection_mutex);
  EXPECT_EQ(state_.highlight_lines.size(), 1u)
      << "one driver x one sink is one flywire, not one per collector";
}

// A net parked in a persistent highlight group is derived the same way the
// selection is, so "Flywires only" has to reach it too.
TEST_F(TileHandlerTest, HighlightGroupsHonourFlywiresOnly)
{
  odb::dbNet* net = makeConnectedNet("grp");
  ASSERT_NE(net, nullptr);

  static FakeNetDescriptor net_descriptor;
  {
    std::scoped_lock<std::mutex> lock(state_.selection_mutex);
    state_.highlight_groups[0].insert(
        net_descriptor.makeSelected(std::any(net)));
  }

  WebSocketRequest req = overlayRequest(31, /*flywires_only=*/true);
  auto resp = handler_->handleOverlayTile(req, state_);
  EXPECT_EQ(resp.type, WebSocketResponse::kPng);

  std::scoped_lock<std::mutex> lock(state_.selection_mutex);
  EXPECT_FALSE(state_.highlight_group_lines.empty())
      << "the group member's flywires should be drawn in the group colour";
  for (const auto& colored : state_.highlight_group_rects) {
    EXPECT_LT(colored.rect.dx(), FakeNetDescriptor::kWireRectSize)
        << "a group member's wire shapes must be suppressed in flywire mode";
  }
}

// An edit that moves a group member invalidates the rectangles derived from
// its old placement.  The editing client rebuilds its own; every OTHER
// session learns only through the odb callback that raises this flag, since
// the edit broadcast just asks them to redraw -- from this stale cache.
TEST_F(TileHandlerTest, GeometryChangeRebuildsHighlightGroupShapes)
{
  odb::dbMaster* master = db_->findMaster("BUF_X1");
  ASSERT_NE(master, nullptr);
  odb::dbInst* inst = odb::dbInst::create(block_, master, "moved_inst");
  inst->setLocation(1000, 1000);
  inst->setPlacementStatus(odb::dbPlacementStatus::PLACED);

  static LocalBBoxInstDescriptor inst_descriptor;
  {
    std::scoped_lock<std::mutex> lock(state_.selection_mutex);
    state_.highlight_groups[0].insert(
        inst_descriptor.makeSelected(std::any(inst)));
  }

  // Build the cache at the original placement.
  WebSocketRequest req = overlayRequest(32, /*flywires_only=*/true);
  ASSERT_EQ(handler_->handleOverlayTile(req, state_).type,
            WebSocketResponse::kPng);
  odb::Rect before;
  {
    std::scoped_lock<std::mutex> lock(state_.selection_mutex);
    ASSERT_EQ(state_.highlight_group_rects.size(), 1u);
    before = state_.highlight_group_rects.front().rect;
  }

  // Move it and raise the flag the session's inDbPostMoveInst would.
  inst->setLocation(40000, 40000);
  state_.highlight_geometry_stale = true;

  // Same toggle position, so only the staleness can trigger the rebuild.
  req = overlayRequest(33, /*flywires_only=*/true);
  ASSERT_EQ(handler_->handleOverlayTile(req, state_).type,
            WebSocketResponse::kPng);

  std::scoped_lock<std::mutex> lock(state_.selection_mutex);
  ASSERT_EQ(state_.highlight_group_rects.size(), 1u);
  EXPECT_NE(state_.highlight_group_rects.front().rect, before)
      << "the group rectangle must follow the instance to its new placement";
  EXPECT_FALSE(state_.highlight_geometry_stale)
      << "the flag is consumed so the next overlay does not rebuild again";
}

//------------------------------------------------------------------------------
// Options > "Show polygon decomposition" (2.15) — a server-global setting that
// travels on the request, so a session has to notice the value moved and
// re-derive its highlight shapes.
//------------------------------------------------------------------------------

// An overlay-tile request carrying the polygon-decomposition setting, with
// "Flywires only" held off so only this toggle can trigger a re-derivation.
WebSocketRequest polyDecompRequest(uint32_t id, bool poly_decomp)
{
  WebSocketRequest req;
  req.id = id;
  req.type = WebSocketRequest::kOverlayTile;
  req.json
      = parseObj(poly_decomp ? R"({"z":0,"x":0,"y":0,"poly_decomp":true})"
                             : R"({"z":0,"x":0,"y":0,"poly_decomp":false})");
  return req;
}

TEST_F(TileHandlerTest, PolyDecompFlipRederivesHighlights)
{
  odb::dbNet* net = makeConnectedNet("poly");
  ASSERT_NE(net, nullptr);
  static FakeNetDescriptor net_descriptor;
  primeInspected(net_descriptor.makeSelected(std::any(net)));

  // Nothing moved yet, so this request must not derive anything: it is the
  // control for the assertion below.  Nothing derived means nothing drawn,
  // which markEmptyIfBlank reports as an empty response rather than a PNG.
  WebSocketRequest req = polyDecompRequest(40, /*poly_decomp=*/false);
  ASSERT_EQ(handler_->handleOverlayTile(req, state_).type,
            WebSocketResponse::kEmpty);
  {
    std::scoped_lock<std::mutex> lock(state_.selection_mutex);
    EXPECT_TRUE(state_.highlight_rects.empty())
        << "an unchanged setting must not re-derive on every tile";
    EXPECT_FALSE(state_.poly_decomp);
  }

  // Flip it the way another client's toggle would, then ask for the same
  // tile: the handler has to spot the change on its own.
  req = polyDecompRequest(41, /*poly_decomp=*/true);
  ASSERT_EQ(handler_->handleOverlayTile(req, state_).type,
            WebSocketResponse::kPng);

  std::scoped_lock<std::mutex> lock(state_.selection_mutex);
  EXPECT_FALSE(state_.highlight_rects.empty())
      << "the highlight shapes must be re-derived under the new setting";
  EXPECT_TRUE(state_.poly_decomp)
      << "the session records what it derived under, so the next tile is a "
         "no-op";
}

TEST_F(TileHandlerTest, PolyDecompFlipDoesNotResurrectClearedHighlights)
{
  odb::dbNet* net = makeConnectedNet("poly2");
  ASSERT_NE(net, nullptr);
  static FakeNetDescriptor net_descriptor;
  {
    // An explicit "clear highlights" keeps the inspected object but leaves
    // the source at kNone.
    std::scoped_lock<std::mutex> lock(state_.selection_mutex);
    state_.current_inspected = net_descriptor.makeSelected(std::any(net));
  }

  // Nothing to draw, so the response is empty rather than a blank PNG.
  WebSocketRequest req = polyDecompRequest(42, /*poly_decomp=*/true);
  ASSERT_EQ(handler_->handleOverlayTile(req, state_).type,
            WebSocketResponse::kEmpty);

  std::scoped_lock<std::mutex> lock(state_.selection_mutex);
  EXPECT_TRUE(state_.highlight_rects.empty())
      << "a toggle must not bring back highlights the user cleared";
}

TEST_F(TileHandlerTest, FlywiresToggleDoesNotResurrectClearedHighlights)
{
  odb::dbNet* net = makeConnectedNet("sig2");
  ASSERT_NE(net, nullptr);

  static FakeNetDescriptor net_descriptor;
  {
    std::scoped_lock<std::mutex> lock(state_.selection_mutex);
    state_.current_inspected = net_descriptor.makeSelected(std::any(net));
    // Simulate an explicit "clear highlights" that kept the inspected
    // object (e.g. DRC clear): vectors empty, highlights inactive.
  }

  WebSocketRequest req = overlayRequest(23, /*flywires_only=*/true);
  auto resp = handler_->handleOverlayTile(req, state_);
  // Nothing was resurrected, so the overlay drew nothing and carries no image.
  EXPECT_EQ(resp.type, WebSocketResponse::kEmpty);

  std::scoped_lock<std::mutex> lock(state_.selection_mutex);
  EXPECT_TRUE(state_.highlight_lines.empty())
      << "toggle flip must not resurrect cleared highlights";
  EXPECT_TRUE(state_.highlight_rects.empty());
}

TEST_F(TileHandlerTest, NonNetPayloadWithIsNetDoesNotThrow)
{
  // A descriptor may report isNet()==true while its payload is NOT a
  // plain dbNet* (e.g. DbNetDescriptor::NetWithSink).  The collector
  // must fall back to the generic highlight path instead of throwing
  // std::bad_any_cast.
  class FakeNetWithSinkDescriptor : public FakeNetDescriptor
  {
   public:
    std::string getName(const std::any&) const override { return "nws"; }
    void highlight(const std::any&, web::Painter& painter) const override
    {
      painter.drawRect(odb::Rect(0, 0, 1000, 1000));
    }
  };
  static FakeNetWithSinkDescriptor descriptor;
  // Payload is an int — any_cast<odb::dbNet*> by value would throw.
  primeInspected(descriptor.makeSelected(std::any(42)));

  WebSocketRequest req = overlayRequest(24, /*flywires_only=*/true);
  auto resp = handler_->handleOverlayTile(req, state_);
  EXPECT_EQ(resp.type, WebSocketResponse::kPng);

  std::scoped_lock<std::mutex> lock(state_.selection_mutex);
  EXPECT_TRUE(state_.highlight_lines.empty());
  EXPECT_FALSE(state_.highlight_rects.empty())
      << "non-dbNet payload should use the generic highlight path";
}

TEST_F(TileHandlerTest, FlywiresSkipSupplyNets)
{
  odb::dbMaster* master = lib_->findMaster("BUF_X16");
  ASSERT_NE(master, nullptr);
  odb::dbInst* buf1 = odb::dbInst::create(block_, master, "buf1");
  buf1->setLocation(10000, 10000);
  buf1->setPlacementStatus(odb::dbPlacementStatus::PLACED);
  odb::dbNet* pwr = odb::dbNet::create(block_, "VDD");
  pwr->setSigType(odb::dbSigType::POWER);
  buf1->findITerm("A")->connect(pwr);

  static FakeNetDescriptor net_descriptor;
  primeInspected(net_descriptor.makeSelected(std::any(pwr)));

  WebSocketRequest req = overlayRequest(22, /*flywires_only=*/true);
  auto resp = handler_->handleOverlayTile(req, state_);
  // A supply net gets no flywires, so the overlay drew nothing.
  EXPECT_EQ(resp.type, WebSocketResponse::kEmpty);

  std::scoped_lock<std::mutex> lock(state_.selection_mutex);
  EXPECT_TRUE(state_.highlight_lines.empty())
      << "supply nets must not get flywires (GUI parity)";
}

// A "Flywires only" flip must re-derive the highlight from the SAME selection
// it came from.  Preferring current_inspected (which a click sets to the LAST
// object hit) silently dropped every other member of a shift+click
// multi-selection on the first flip, and flipping back did not restore them
// (reported on the PR #10806 review).
TEST_F(TileHandlerTest, FlywiresFlipPreservesMultiSelection)
{
  odb::dbNet* net_a = makeConnectedNet("multi_a");
  odb::dbNet* net_b = makeConnectedNet("multi_b");
  ASSERT_NE(net_a, nullptr);
  ASSERT_NE(net_b, nullptr);

  static FakeNetDescriptor net_descriptor;
  {
    std::scoped_lock<std::mutex> lock(state_.selection_mutex);
    // As after two shift+clicks: both nets selected, the second one inspected.
    state_.selection_set.insert(net_descriptor.makeSelected(std::any(net_a)));
    state_.selection_set.insert(net_descriptor.makeSelected(std::any(net_b)));
    state_.selection_itr = state_.selection_set.begin();
    state_.current_inspected = net_descriptor.makeSelected(std::any(net_b));
    state_.highlight_source = SessionState::HighlightSource::kSelectionSet;
  }

  // Each net has one driver and one sink, so one flywire per net.
  WebSocketRequest req = overlayRequest(25, /*flywires_only=*/true);
  ASSERT_EQ(handler_->handleOverlayTile(req, state_).type,
            WebSocketResponse::kPng);
  {
    std::scoped_lock<std::mutex> lock(state_.selection_mutex);
    EXPECT_EQ(state_.highlight_lines.size(), 2u)
        << "both selected nets must keep their flywires across the flip";
  }

  // ... and flipping back keeps both, too (the unrouted-net fallback).
  req = overlayRequest(26, /*flywires_only=*/false);
  ASSERT_EQ(handler_->handleOverlayTile(req, state_).type,
            WebSocketResponse::kPng);
  std::scoped_lock<std::mutex> lock(state_.selection_mutex);
  EXPECT_EQ(state_.highlight_lines.size(), 2u)
      << "un-toggling must not narrow the selection either";
}

// The other half of the invariant: when the user followed an inspector link out
// of the selection set, handleInspect deliberately narrowed the highlight to
// that one object, so a flip must NOT widen it back to the whole set.
TEST_F(TileHandlerTest, FlywiresFlipAfterLinkFollowKeepsSingleObject)
{
  odb::dbNet* net_a = makeConnectedNet("link_a");
  odb::dbNet* net_b = makeConnectedNet("link_b");
  odb::dbNet* linked = makeConnectedNet("link_target");
  ASSERT_NE(net_a, nullptr);
  ASSERT_NE(net_b, nullptr);
  ASSERT_NE(linked, nullptr);

  static FakeNetDescriptor net_descriptor;
  {
    std::scoped_lock<std::mutex> lock(state_.selection_mutex);
    state_.selection_set.insert(net_descriptor.makeSelected(std::any(net_a)));
    state_.selection_set.insert(net_descriptor.makeSelected(std::any(net_b)));
    state_.selection_itr = state_.selection_set.end();
    state_.current_inspected = net_descriptor.makeSelected(std::any(linked));
    state_.highlight_source = SessionState::HighlightSource::kInspected;
  }

  WebSocketRequest req = overlayRequest(27, /*flywires_only=*/true);
  ASSERT_EQ(handler_->handleOverlayTile(req, state_).type,
            WebSocketResponse::kPng);

  std::scoped_lock<std::mutex> lock(state_.selection_mutex);
  EXPECT_EQ(state_.highlight_lines.size(), 1u)
      << "the link target's highlight must not grow into the selection set";
}

// "Flywires only" suppresses the routed wire/guide shapes, NOT the special
// (geometric) routing: the GUI draws SWires at the tail of
// DbNetDescriptor::highlight regardless of the mode.
TEST_F(TileHandlerTest, FlywiresOnlyKeepsSpecialWireShapes)
{
  odb::dbNet* net = makeConnectedNet("special_sig");
  ASSERT_NE(net, nullptr);
  net->setSpecial();
  odb::dbTechLayer* metal1 = getDb()->getTech()->findLayer("metal1");
  ASSERT_NE(metal1, nullptr);
  odb::dbSWire* swire = odb::dbSWire::create(net, odb::dbWireType::ROUTED);
  ASSERT_NE(swire, nullptr);
  odb::dbSBox::create(
      swire, metal1, 20000, 20000, 30000, 21000, odb::dbWireShapeType::NONE);

  static FakeNetDescriptor net_descriptor;
  primeInspected(net_descriptor.makeSelected(std::any(net)));

  WebSocketRequest req = overlayRequest(28, /*flywires_only=*/true);
  ASSERT_EQ(handler_->handleOverlayTile(req, state_).type,
            WebSocketResponse::kPng);

  std::scoped_lock<std::mutex> lock(state_.selection_mutex);
  EXPECT_TRUE(state_.highlight_lines.empty())
      << "a routed special net gets no flywires (GUI parity)";
  const auto& rects = state_.highlight_rects;
  EXPECT_NE(std::ranges::find(rects, odb::Rect(20000, 20000, 30000, 21000)),
            rects.end())
      << "the SWire shape must survive flywires-only mode";
}

// Same for supply nets, which is the worst case of the bug: their flywires AND
// their ITerm boxes are suppressed by GUI parity, so before the fix a selected
// power net came back with no highlight at all.
TEST_F(TileHandlerTest, FlywiresOnlySupplyNetKeepsShapes)
{
  odb::dbNet* pwr = odb::dbNet::create(block_, "VDD_swire");
  pwr->setSigType(odb::dbSigType::POWER);
  pwr->setSpecial();
  odb::dbTechLayer* metal1 = getDb()->getTech()->findLayer("metal1");
  ASSERT_NE(metal1, nullptr);
  odb::dbSWire* swire = odb::dbSWire::create(pwr, odb::dbWireType::ROUTED);
  ASSERT_NE(swire, nullptr);
  odb::dbSBox::create(
      swire, metal1, 0, 40000, 100000, 41000, odb::dbWireShapeType::NONE);

  static FakeNetDescriptor net_descriptor;
  primeInspected(net_descriptor.makeSelected(std::any(pwr)));

  WebSocketRequest req = overlayRequest(29, /*flywires_only=*/true);
  ASSERT_EQ(handler_->handleOverlayTile(req, state_).type,
            WebSocketResponse::kPng);

  std::scoped_lock<std::mutex> lock(state_.selection_mutex);
  EXPECT_TRUE(state_.highlight_lines.empty())
      << "supply nets must not get flywires (GUI parity)";
  EXPECT_FALSE(state_.highlight_rects.empty())
      << "a selected supply net must still be highlighted by its SWires";
}

// Helper: create a placed BUF_X16 to anchor getBounds(), plus a signal net
// carrying one route guide on metal1 across most of the die.  Returns the net.
static odb::dbNet* makeNetWithGuide(odb::dbBlock* block,
                                    odb::dbLib* lib,
                                    odb::dbDatabase* db)
{
  odb::dbMaster* master = lib->findMaster("BUF_X16");
  odb::dbInst* ll = odb::dbInst::create(block, master, "anchor_ll");
  ll->setLocation(0, 0);
  ll->setPlacementStatus(odb::dbPlacementStatus::PLACED);
  odb::dbInst* ur = odb::dbInst::create(block, master, "anchor_ur");
  ur->setLocation(90000, 90000);
  ur->setPlacementStatus(odb::dbPlacementStatus::PLACED);

  odb::dbNet* net = odb::dbNet::create(block, "guided");
  odb::dbTechLayer* metal1 = db->getTech()->findLayer("metal1");
  odb::dbGuide::create(net,
                       metal1,
                       metal1,
                       odb::Rect(10000, 10000, 90000, 90000),
                       /*is_congested=*/false);
  return net;
}

TEST_F(TileHandlerTest, FocusedNetsGuidesTogglesGuides)
{
  odb::dbNet* net = makeNetWithGuide(block_, lib_, getDb());
  {
    std::scoped_lock<std::mutex> lock(state_.focus_nets_mutex);
    state_.focus_net_names.insert(net->getName());  // net is focused
  }
  gen_->eagerInit();

  // Baseline: nothing drawn on the overlay.
  WebSocketRequest empty_req;
  empty_req.id = 30;
  empty_req.type = WebSocketRequest::kOverlayTile;
  empty_req.json = parseObj(R"({"z":0,"x":0,"y":0})");
  SessionState empty_state;
  const auto blank
      = handler_->handleOverlayTile(empty_req, empty_state).payload;

  // Toggle OFF: focused net has no per-net guide selection → no guides.
  WebSocketRequest off_req;
  off_req.id = 31;
  off_req.type = WebSocketRequest::kOverlayTile;
  off_req.json = parseObj(R"({"z":0,"x":0,"y":0,"focused_nets_guides":false})");
  const auto off = handler_->handleOverlayTile(off_req, state_).payload;
  EXPECT_EQ(off, blank)
      << "guides must not draw when the toggle is off and no per-net selection";

  // Toggle ON: the focused net's guides are drawn.
  WebSocketRequest on_req;
  on_req.id = 32;
  on_req.type = WebSocketRequest::kOverlayTile;
  on_req.json = parseObj(R"({"z":0,"x":0,"y":0,"focused_nets_guides":true})");
  const auto on = handler_->handleOverlayTile(on_req, state_).payload;
  EXPECT_NE(on, blank)
      << "focused nets' guides should be drawn when the toggle is on";
}

TEST_F(TileHandlerTest, PerNetGuidesIgnoreGlobalToggle)
{
  odb::dbNet* net = makeNetWithGuide(block_, lib_, getDb());
  {
    std::scoped_lock<std::mutex> lock(state_.route_guides_mutex);
    state_.route_guide_net_names.insert(net->getName());  // explicit per-net
  }
  gen_->eagerInit();

  WebSocketRequest empty_req;
  empty_req.id = 33;
  empty_req.type = WebSocketRequest::kOverlayTile;
  empty_req.json = parseObj(R"({"z":0,"x":0,"y":0})");
  SessionState empty_state;
  const auto blank
      = handler_->handleOverlayTile(empty_req, empty_state).payload;

  // Global toggle off, but the per-net selection still draws its guides.
  WebSocketRequest req;
  req.id = 34;
  req.type = WebSocketRequest::kOverlayTile;
  req.json = parseObj(R"({"z":0,"x":0,"y":0,"focused_nets_guides":false})");
  const auto out = handler_->handleOverlayTile(req, state_).payload;
  EXPECT_NE(out, blank)
      << "per-net route guides must render regardless of the global toggle";
}

// The client still holds a focus whose nets are all gone, so the tiles keep
// filtering: no net is drawn, not even one that took a gone net's ID.
TEST_F(TileHandlerTest, FocusOnAVanishedNetHidesEveryNet)
{
  odb::dbNet::create(block_, "idle");
  odb::dbNet* gone = odb::dbNet::create(block_, "gone");
  const uint32_t gone_id = gone->getId();
  odb::dbNet::destroy(gone);
  odb::dbNet* b = odb::dbNet::create(block_, "b");
  ASSERT_EQ(b->getId(), gone_id);
  b->setSpecial();
  b->setSigType(odb::dbSigType::POWER);
  odb::dbSWire* swire = odb::dbSWire::create(b, odb::dbWireType::ROUTED);
  odb::dbSBox::create(swire,
                      getDb()->getTech()->findLayer("metal1"),
                      10000,
                      10000,
                      90000,
                      20000,
                      odb::dbWireShapeType::STRIPE);
  gen_->eagerInit();

  const auto tile = [&](const std::set<std::string>& focus) {
    SessionState state;
    state.focus_net_names = focus;
    WebSocketRequest req;
    req.id = 35;
    req.type = WebSocketRequest::kTile;
    req.json = parseObj(R"({"layer":"metal1","z":0,"x":0,"y":0})");
    return handler_->handleTile(req, state).payload;
  };
  const auto focused_elsewhere = tile({"idle"});
  ASSERT_NE(tile({}), focused_elsewhere) << "the strap is drawn with no focus";
  EXPECT_EQ(tile({"gone"}), focused_elsewhere);
}

TEST_F(TileHandlerTest, HighlightSelectedTogglesSelectionHighlight)
{
  // Anchor bounds with an instance, then put a selection highlight rect.
  odb::dbMaster* master = lib_->findMaster("BUF_X16");
  odb::dbInst* inst = odb::dbInst::create(block_, master, "anchor");
  inst->setLocation(0, 0);
  inst->setPlacementStatus(odb::dbPlacementStatus::PLACED);
  {
    std::scoped_lock<std::mutex> lock(state_.selection_mutex);
    state_.highlight_rects.emplace_back(10000, 10000, 90000, 90000);
  }
  gen_->eagerInit();

  WebSocketRequest empty_req;
  empty_req.id = 40;
  empty_req.type = WebSocketRequest::kOverlayTile;
  empty_req.json = parseObj(R"({"z":0,"x":0,"y":0})");
  SessionState empty_state;
  const auto blank
      = handler_->handleOverlayTile(empty_req, empty_state).payload;

  // Toggle ON (default): selection highlight is drawn.
  WebSocketRequest on_req;
  on_req.id = 41;
  on_req.type = WebSocketRequest::kOverlayTile;
  on_req.json = parseObj(R"({"z":0,"x":0,"y":0,"highlight_selected":true})");
  const auto on = handler_->handleOverlayTile(on_req, state_).payload;
  EXPECT_NE(on, blank) << "selection highlight should draw when toggle is on";

  // Toggle OFF: selection highlight suppressed.
  WebSocketRequest off_req;
  off_req.id = 42;
  off_req.type = WebSocketRequest::kOverlayTile;
  off_req.json = parseObj(R"({"z":0,"x":0,"y":0,"highlight_selected":false})");
  const auto off = handler_->handleOverlayTile(off_req, state_).payload;
  EXPECT_EQ(off, blank)
      << "selection highlight must be hidden when the toggle is off";
}

// The two Misc toggles meet here: "Flywires only" turns the selection's
// highlight into driver->sink lines, and "Highlight selected" must hide the
// selection's highlight as a whole.  Gating only the rects and polys would
// leave the flywires on screen — half a highlight for a toggle that promises
// none.
TEST_F(TileHandlerTest, HighlightSelectedAlsoGatesSelectionFlywires)
{
  odb::dbNet* net = makeConnectedNet("gated_sig");
  ASSERT_NE(net, nullptr);

  static FakeNetDescriptor net_descriptor;
  primeInspected(net_descriptor.makeSelected(std::any(net)));

  // Flywires on: the selection is now carried by highlight_lines.
  WebSocketRequest fly_req = overlayRequest(45, /*flywires_only=*/true);
  const auto with_flywires
      = handler_->handleOverlayTile(fly_req, state_).payload;
  {
    std::scoped_lock<std::mutex> lock(state_.selection_mutex);
    ASSERT_FALSE(state_.highlight_lines.empty())
        << "precondition: flywires_only must produce driver->sink lines";
  }

  WebSocketRequest empty_req;
  empty_req.id = 46;
  empty_req.type = WebSocketRequest::kOverlayTile;
  empty_req.json = parseObj(R"({"z":0,"x":0,"y":0})");
  SessionState empty_state;
  const auto blank
      = handler_->handleOverlayTile(empty_req, empty_state).payload;
  ASSERT_NE(with_flywires, blank)
      << "precondition: the flywires must actually draw something";

  // "Highlight selected" off: the flywires go with the rest of the highlight.
  WebSocketRequest off_req;
  off_req.id = 47;
  off_req.type = WebSocketRequest::kOverlayTile;
  off_req.json = parseObj(
      R"({"z":0,"x":0,"y":0,"flywires_only":true,"highlight_selected":false})");
  const auto off = handler_->handleOverlayTile(off_req, state_).payload;
  EXPECT_EQ(off, blank)
      << "selection flywires must be hidden when the toggle is off";

  // The selection itself survives, so turning the toggle back on restores it.
  WebSocketRequest on_req = overlayRequest(48, /*flywires_only=*/true);
  const auto back_on = handler_->handleOverlayTile(on_req, state_).payload;
  EXPECT_NE(back_on, blank)
      << "the flywires must come back when the toggle is on again";
}

TEST_F(TileHandlerTest, OverlayTileMalformedFlagReturnsError)
{
  // Overlay requests run on a bare io_context thread, so a malformed flag
  // type must come back as a kError response, not an exception (which
  // would terminate the whole server).
  WebSocketRequest req;
  req.id = 43;
  req.type = WebSocketRequest::kOverlayTile;
  req.json = parseObj(R"({"z":0,"x":0,"y":0,"highlight_selected":1})");

  WebSocketResponse resp;
  EXPECT_NO_THROW(resp = handler_->handleOverlayTile(req, state_));
  EXPECT_EQ(resp.id, 43u);
  EXPECT_EQ(resp.type, WebSocketResponse::kError);
}

// A zoom that is not an integer is the shape a non-finite client-side number
// arrives in: JSON.stringify writes NaN and Infinity as `null`.  Reaching
// as_int64() with one of those threw, and with no try/catch between the
// handler and io_context::run() that killed the whole openroad process --
// observed as the design vanishing and the session dropping after zooming in
// to the limit and pressing F.  Each case must now be an error response.
TEST_F(TileHandlerTest, TileRejectsNonIntegerZoomInsteadOfThrowing)
{
  struct Case
  {
    const char* what;
    const char* json;
  };
  const Case cases[] = {
      {
          .what = "null zoom (a non-finite number after JSON.stringify)",
          .json = R"({"layer":"metal1","z":null,"x":0,"y":0})",
      },
      {
          .what = "fractional zoom",
          .json = R"({"layer":"metal1","z":1.5,"x":0,"y":0})",
      },
      {
          .what = "null x",
          .json = R"({"layer":"metal1","z":1,"x":null,"y":0})",
      },
      {
          .what = "zoom past the tile-grid ceiling",
          .json = R"({"layer":"metal1","z":60,"x":0,"y":0})",
      },
      {
          .what = "missing zoom",
          .json = R"({"layer":"metal1","x":0,"y":0})",
      },
  };

  uint32_t id = 700;
  for (const Case& c : cases) {
    WebSocketRequest req;
    req.id = id++;
    req.type = WebSocketRequest::kTile;
    req.json = parseObj(c.json);

    WebSocketResponse resp;
    EXPECT_NO_THROW(resp = handler_->handleTile(req, state_)) << c.what;
    EXPECT_EQ(resp.type, WebSocketResponse::kError) << c.what;
    EXPECT_EQ(resp.id, req.id) << c.what;
  }
}

// Leaflet asks for tiles beyond the 2^z grid whenever the design is smaller
// than the viewport or while panning at the border, and the renderers answer
// those with a transparent tile.  A range check here would turn ordinary
// panning into a stream of errors, so off-grid coordinates must still render.
TEST_F(TileHandlerTest, TileStillServesOffGridCoordinates)
{
  gen_->eagerInit();

  for (const char* json : {
           R"({"layer":"metal1","z":0,"x":-1,"y":0})",
           R"({"layer":"metal1","z":0,"x":3,"y":7})",
           R"({"layer":"metal1","z":2,"x":9999,"y":0})",
       }) {
    WebSocketRequest req;
    req.id = 710;
    req.type = WebSocketRequest::kTile;
    req.json = parseObj(json);

    WebSocketResponse resp;
    EXPECT_NO_THROW(resp = handler_->handleTile(req, state_)) << json;
    EXPECT_EQ(resp.type, WebSocketResponse::kEmpty)
        << "off-grid tiles are empty, not errors: " << json;
  }
}

TEST_F(TileHandlerTest, HoverNotGatedByHighlightSelected)
{
  odb::dbMaster* master = lib_->findMaster("BUF_X16");
  odb::dbInst* inst = odb::dbInst::create(block_, master, "anchor");
  inst->setLocation(0, 0);
  inst->setPlacementStatus(odb::dbPlacementStatus::PLACED);
  {
    std::scoped_lock<std::mutex> lock(state_.selection_mutex);
    state_.hover_rects.emplace_back(10000, 10000, 90000, 90000);
  }
  gen_->eagerInit();

  WebSocketRequest empty_req;
  empty_req.id = 43;
  empty_req.type = WebSocketRequest::kOverlayTile;
  empty_req.json = parseObj(R"({"z":0,"x":0,"y":0})");
  SessionState empty_state;
  const auto blank
      = handler_->handleOverlayTile(empty_req, empty_state).payload;

  // Hover must still render even with the selection highlight toggled off.
  WebSocketRequest req;
  req.id = 44;
  req.type = WebSocketRequest::kOverlayTile;
  req.json = parseObj(R"({"z":0,"x":0,"y":0,"highlight_selected":false})");
  const auto out = handler_->handleOverlayTile(req, state_).payload;
  EXPECT_NE(out, blank)
      << "hover highlight is independent of the Highlight selected toggle";
}

// The heat map registry keeps the first registration for the whole process,
// so the logger its factories capture has to live as long.
utl::Logger* processLogger()
{
  static utl::Logger logger;
  return &logger;
}

TEST_F(TileHandlerTest, HeatMapsReturnsMetadata)
{
  web::registerBuiltinHeatMapSources(/*sta=*/nullptr, processLogger());
  handler_->initializeHeatMaps(state_);

  WebSocketRequest req;
  req.id = 3;
  req.type = WebSocketRequest::kHeatmaps;

  auto resp = handler_->handleHeatMaps(req, state_);
  EXPECT_EQ(resp.type, WebSocketResponse::kJson);
  const std::string json = payloadStr(resp);
  EXPECT_NE(json.find("\"heatmaps\""), std::string::npos);
  EXPECT_NE(json.find("\"Pin\""), std::string::npos);
  EXPECT_NE(json.find("\"Placement\""), std::string::npos);
}

TEST_F(TileHandlerTest, HeatMapSettingsAreSessionLocal)
{
  web::registerBuiltinHeatMapSources(/*sta=*/nullptr, processLogger());
  SessionState state1;
  SessionState state2;
  handler_->initializeHeatMaps(state1);
  handler_->initializeHeatMaps(state2);

  WebSocketRequest active_req;
  active_req.type = WebSocketRequest::kSetActiveHeatmap;
  active_req.json = parseObj(R"({"name":"Pin"})");

  EXPECT_EQ(handler_->handleSetActiveHeatMap(active_req, state1).type, 0);
  EXPECT_EQ(handler_->handleSetActiveHeatMap(active_req, state2).type, 0);

  WebSocketRequest set_req;
  set_req.id = 4;
  set_req.type = WebSocketRequest::kSetHeatmap;
  set_req.json
      = parseObj(R"({"name":"Pin","option":"DisplayMin","value":12.5})");

  auto set_resp = handler_->handleSetHeatMap(set_req, state1);
  EXPECT_EQ(set_resp.type, WebSocketResponse::kJson);

  WebSocketRequest meta_req;
  meta_req.id = 5;
  meta_req.type = WebSocketRequest::kHeatmaps;

  const std::string json1
      = payloadStr(handler_->handleHeatMaps(meta_req, state1));
  const std::string json2
      = payloadStr(handler_->handleHeatMaps(meta_req, state2));

  EXPECT_NE(json1, json2);
}

TEST_F(TileHandlerTest, HeatMapShowNumbersCanBeUpdated)
{
  web::registerBuiltinHeatMapSources(/*sta=*/nullptr, processLogger());
  handler_->initializeHeatMaps(state_);

  WebSocketRequest set_req;
  set_req.id = 8;
  set_req.type = WebSocketRequest::kSetHeatmap;
  set_req.json
      = parseObj(R"({"name":"Pin","option":"ShowNumbers","value":true})");

  auto set_resp = handler_->handleSetHeatMap(set_req, state_);
  EXPECT_EQ(set_resp.type, WebSocketResponse::kJson);
  {
    std::scoped_lock<std::mutex> lock(state_.heatmap_mutex);
    ASSERT_TRUE(state_.heatmaps.count("Pin"));
    EXPECT_TRUE(state_.heatmaps.at("Pin")->getShowNumbers());
  }
}

// The placement density grid defaults to the bin size global placement
// publishes, but stays adjustable: a grid the user picked is kept.
TEST_F(TileHandlerTest, PlacementHeatMapGridDefaultsToGplBinSize)
{
  web::registerBuiltinHeatMapSources(/*sta=*/nullptr, getLogger());
  handler_->initializeHeatMaps(state_);
  const int dbu = block_->getDbUnitsPerMicron();
  odb::dbIntProperty::create(block_, "gpl_bin_size_x", 4 * dbu);
  odb::dbIntProperty::create(block_, "gpl_bin_size_y", 5 * dbu);

  std::scoped_lock<std::mutex> lock(state_.heatmap_mutex);
  auto& source = *state_.heatmaps.at("Placement");
  EXPECT_TRUE(source.canAdjustGrid());
  // A grid saved by an earlier session does not override the default.
  source.restoreSettings({{"GridX", 31.0}, {"GridY", 25.0}});
  source.ensureMap();
  EXPECT_DOUBLE_EQ(source.getGridXSize(), 4.0);
  EXPECT_DOUBLE_EQ(source.getGridYSize(), 5.0);

  source.setGridSizes(20.0, 20.0);
  source.ensureMap();
  EXPECT_DOUBLE_EQ(source.getGridXSize(), 20.0);
  EXPECT_DOUBLE_EQ(source.getGridYSize(), 20.0);
}

// Bins too fine for the core are coarsened by powers of two until the default
// grid has at most 1024 bins per side.
TEST_F(TileHandlerTest, PlacementHeatMapDefaultGridIsBounded)
{
  web::registerBuiltinHeatMapSources(/*sta=*/nullptr, getLogger());
  handler_->initializeHeatMaps(state_);
  // 1000000 DBU core: 600 DBU bins would be 1667 per side, 1200 DBU gives 834.
  block_->setDieArea(odb::Rect(0, 0, 1000000, 1000000));
  block_->setCoreArea(odb::Rect(0, 0, 1000000, 1000000));
  odb::dbIntProperty::create(block_, "gpl_bin_size_x", 600);
  odb::dbIntProperty::create(block_, "gpl_bin_size_y", 600);

  std::scoped_lock<std::mutex> lock(state_.heatmap_mutex);
  auto& source = *state_.heatmaps.at("Placement");
  source.ensureMap();
  const double expected = block_->dbuToMicrons(1200);
  EXPECT_DOUBLE_EQ(source.getGridXSize(), expected);
  EXPECT_DOUBLE_EQ(source.getGridYSize(), expected);
  EXPECT_LE(source.getMap().shape()[0], 1024);
  EXPECT_LE(source.getMap().shape()[1], 1024);
}

// Qt's HeatMapSetup ends with a "use selected only" checkbox for the sources
// that name one.  It is not one of getSettings()' entries, so the handler has
// to special-case it the way Qt's dialog wires the setter directly.
TEST_F(TileHandlerTest, HeatMapUseSelectedOnlyIsExposedAndSettable)
{
  web::registerBuiltinHeatMapSources(/*sta=*/nullptr, processLogger());
  handler_->initializeHeatMaps(state_);

  WebSocketRequest meta_req;
  meta_req.id = 20;
  meta_req.type = WebSocketRequest::kHeatmaps;
  const std::string before
      = payloadStr(handler_->handleHeatMaps(meta_req, state_));
  EXPECT_NE(before.find("\"selection_filter_label\""), std::string::npos)
      << "the client needs the label to know whether to offer the control";
  EXPECT_NE(before.find("\"use_selected_only\":false"), std::string::npos);

  WebSocketRequest set_req;
  set_req.id = 21;
  set_req.type = WebSocketRequest::kSetHeatmap;
  set_req.json
      = parseObj(R"({"name":"Pin","option":"use_selected_only","value":true})");
  EXPECT_EQ(handler_->handleSetHeatMap(set_req, state_).type,
            WebSocketResponse::kJson);

  {
    std::scoped_lock<std::mutex> lock(state_.heatmap_mutex);
    ASSERT_TRUE(state_.heatmaps.count("Pin"));
    EXPECT_TRUE(state_.heatmaps.at("Pin")->useSelectedOnly());
  }
  const std::string after
      = payloadStr(handler_->handleHeatMaps(meta_req, state_));
  EXPECT_NE(after.find("\"use_selected_only\":true"), std::string::npos);
}

// The browser's number input runs every value through parseFloat, so an
// int-typed setting like Alpha can arrive as a JSON double (e.g. user typed
// 150.5).  The handler must round to int rather than rejecting the request.
// Regression test for the click-to-select breakage's heatmap-side cousin.
TEST_F(TileHandlerTest, HeatMapIntSettingAcceptsFractional)
{
  web::registerBuiltinHeatMapSources(/*sta=*/nullptr, processLogger());
  handler_->initializeHeatMaps(state_);

  WebSocketRequest set_req;
  set_req.id = 9;
  set_req.type = WebSocketRequest::kSetHeatmap;
  set_req.json = parseObj(R"({"name":"Pin","option":"Alpha","value":150.5})");

  auto set_resp = handler_->handleSetHeatMap(set_req, state_);
  EXPECT_EQ(set_resp.type, WebSocketResponse::kJson) << payloadStr(set_resp);
  {
    std::scoped_lock<std::mutex> lock(state_.heatmap_mutex);
    ASSERT_TRUE(state_.heatmaps.count("Pin"));
    // 150.5 rounds to 151 (std::round half-away-from-zero).
    EXPECT_EQ(state_.heatmaps.at("Pin")->getColorAlpha(), 151);
  }
}

// The converse: JS serializes whole numbers without a decimal point, so a
// double-typed setting like DisplayMin arrives as a JSON integer when the user
// types 90.  The handler must accept it rather than failing as_double().
TEST_F(TileHandlerTest, HeatMapDoubleSettingAcceptsInteger)
{
  web::registerBuiltinHeatMapSources(/*sta=*/nullptr, processLogger());
  handler_->initializeHeatMaps(state_);

  WebSocketRequest set_req;
  set_req.id = 10;
  set_req.type = WebSocketRequest::kSetHeatmap;
  set_req.json = parseObj(R"({"name":"Pin","option":"DisplayMin","value":90})");

  auto set_resp = handler_->handleSetHeatMap(set_req, state_);
  EXPECT_EQ(set_resp.type, WebSocketResponse::kJson) << payloadStr(set_resp);
  {
    std::scoped_lock<std::mutex> lock(state_.heatmap_mutex);
    ASSERT_TRUE(state_.heatmaps.count("Pin"));
    EXPECT_DOUBLE_EQ(state_.heatmaps.at("Pin")->getDisplayRangeMin(), 90.0);
  }
}

TEST_F(TileHandlerTest, HeatMapsMetadataIsLazyForInactiveSources)
{
  static int populate_calls = 0;
  populate_calls = 0;

  web::registerHeatMapSource(
      "Lazy Metadata Heat Map", "LazyMeta", "LazyMeta", [] {
        return std::make_shared<LazyMetadataHeatMap>(processLogger(),
                                                     &populate_calls);
      });

  handler_->initializeHeatMaps(state_);

  WebSocketRequest meta_req;
  meta_req.id = 6;
  meta_req.type = WebSocketRequest::kHeatmaps;

  auto meta_resp = handler_->handleHeatMaps(meta_req, state_);
  EXPECT_EQ(meta_resp.type, WebSocketResponse::kJson);
  EXPECT_EQ(populate_calls, 0);

  WebSocketRequest active_req;
  active_req.id = 7;
  active_req.type = WebSocketRequest::kSetActiveHeatmap;
  active_req.json = parseObj(R"({"name":"LazyMeta"})");

  auto active_resp = handler_->handleSetActiveHeatMap(active_req, state_);
  EXPECT_EQ(active_resp.type, WebSocketResponse::kJson);
  EXPECT_EQ(populate_calls, 1);
}

// A new value for one of the source's own options rebuilds the map without
// "rebuild"; a setting that only recolors it does not.
TEST_F(TileHandlerTest, HeatMapOptionChangeRebuildsMap)
{
  auto source = std::make_shared<OptionHeatMap>(getLogger());
  source->setChip(chip_);
  {
    // Not registered: the registry outlives this fixture and its logger.
    std::scoped_lock<std::mutex> lock(state_.heatmap_mutex);
    state_.heatmaps["Option"] = source;
  }

  WebSocketRequest active_req;
  active_req.type = WebSocketRequest::kSetActiveHeatmap;
  active_req.json = parseObj(R"({"name":"Option"})");
  auto active_resp = handler_->handleSetActiveHeatMap(active_req, state_);
  EXPECT_EQ(active_resp.type, WebSocketResponse::kJson)
      << payloadStr(active_resp);
  EXPECT_EQ(source->populate_calls, 1);

  WebSocketRequest set_req;
  set_req.type = WebSocketRequest::kSetHeatmap;
  set_req.json
      = parseObj(R"({"name":"Option","option":"Layer","value":"metal2"})");
  auto set_resp = handler_->handleSetHeatMap(set_req, state_);
  EXPECT_EQ(set_resp.type, WebSocketResponse::kJson) << payloadStr(set_resp);
  EXPECT_EQ(source->populate_calls, 2);

  set_req.json = parseObj(R"({"name":"Option","option":"Alpha","value":200})");
  set_resp = handler_->handleSetHeatMap(set_req, state_);
  EXPECT_EQ(set_resp.type, WebSocketResponse::kJson) << payloadStr(set_resp);
  EXPECT_EQ(source->populate_calls, 2);
}

// A set_heatmap waits for a tile that is reading the same source, so the map
// isn't rebuilt under the tile.
TEST_F(TileHandlerTest, HeatMapSettingWaitsForATileReadingTheMap)
{
  const auto source = showGatedHeatMap();
  EXPECT_EQ(source->populate_calls.load(), 1);

  WebSocketRequest set_req;
  set_req.type = WebSocketRequest::kSetHeatmap;
  set_req.json = parseObj(R"({"name":"Gated","option":"rebuild"})");
  expectWaitsForAHeldTile(
      *source,
      [&] { return handler_->handleSetHeatMap(set_req, state_); },
      source->populate_calls);
}

// Hiding a heat map waits for a tile that is reading it.
TEST_F(TileHandlerTest, HeatMapHideWaitsForATileReadingTheMap)
{
  const auto source = showGatedHeatMap();

  WebSocketRequest hide_req;
  hide_req.type = WebSocketRequest::kSetActiveHeatmap;
  hide_req.json = parseObj(R"({"name":""})");
  expectWaitsForAHeldTile(
      *source,
      [&] { return handler_->handleSetActiveHeatMap(hide_req, state_); },
      source->hide_calls);
}

// Tiles, settings, showing and hiding, and invalidations from another thread
// all use one source.  Under TSan this catches any access that skips its lock.
TEST_F(TileHandlerTest, HeatMapTilesAndSettingsShareTheSource)
{
  const auto source = showGatedHeatMap();

  constexpr int kRounds = 100;
  std::atomic<int> errors = 0;
  const auto count_error = [&errors](const WebSocketResponse& resp) {
    if (resp.type == WebSocketResponse::kError) {
      ++errors;
    }
  };

  std::thread tiles([&] {
    WebSocketRequest req;
    req.type = WebSocketRequest::kHeatmapTile;
    // The name is explicit: the source is hidden every other round.
    req.json = parseObj(R"({"name":"Gated","z":1,"x":0,"y":0})");
    for (int i = 0; i < kRounds; ++i) {
      count_error(handler_->handleHeatMapTile(req, state_));
    }
  });
  std::thread settings([&] {
    const std::vector<std::string_view> changes = {
        R"({"name":"Gated","option":"Alpha","value":120})",
        R"({"name":"Gated","option":"DisplayMin","value":10})",
        R"({"name":"Gated","option":"LogScale","value":true})",
        R"({"name":"Gated","option":"ShowNumbers","value":true})",
        R"({"name":"Gated","option":"GridX","value":5})",
        R"({"name":"Gated","option":"rebuild"})",
        R"({"name":"Gated","option":"Alpha","value":200})",
        R"({"name":"Gated","option":"DisplayMin","value":0})",
        R"({"name":"Gated","option":"LogScale","value":false})",
        R"({"name":"Gated","option":"ShowNumbers","value":false})",
        R"({"name":"Gated","option":"GridX","value":10})",
    };
    WebSocketRequest set_req;
    set_req.type = WebSocketRequest::kSetHeatmap;
    WebSocketRequest show_req;
    show_req.type = WebSocketRequest::kSetActiveHeatmap;
    for (int i = 0; i < kRounds; ++i) {
      set_req.json = parseObj(changes[i % changes.size()]);
      count_error(handler_->handleSetHeatMap(set_req, state_));
      show_req.json
          = parseObj(i % 2 == 0 ? R"({"name":""})" : R"({"name":"Gated"})");
      count_error(handler_->handleSetActiveHeatMap(show_req, state_));
    }
  });
  // As the global router or the IR drop solver do after a run, for as long as
  // the other threads run.
  std::atomic<bool> done = false;
  std::thread invalidations([&] {
    while (!done) {
      source->update();
      std::this_thread::yield();
    }
  });
  tiles.join();
  settings.join();
  done = true;
  invalidations.join();
  EXPECT_EQ(errors.load(), 0);
}

//------------------------------------------------------------------------------
// Cluster (dbGroup) tests
//------------------------------------------------------------------------------

class GroupHandlerTest : public tst::Nangate45Fixture
{
 protected:
  void SetUp() override
  {
    block_->setDieArea(odb::Rect(0, 0, 100000, 100000));
    block_->setCoreArea(odb::Rect(0, 0, 100000, 100000));
    gen_ = std::make_shared<TileGenerator>(
        getDb(), /*sta=*/nullptr, getLogger());
    handler_ = std::make_unique<TileHandler>(gen_);
  }

  // Overlay slots by layer name, so these tests read like the wire messages.
  SessionState::OwnerColors& slotOf(const char* layer)
  {
    return std::string_view(layer) == "_modules" ? state_.module_colors
                                                 : state_.group_colors;
  }

  const std::map<uint32_t, Color>& ownerColors(const char* layer)
  {
    static const std::map<uint32_t, Color> kNone;
    const auto& colors = slotOf(layer).colors;
    return colors ? *colors : kNone;
  }

  void setOwnerColors(const char* layer, std::map<uint32_t, Color> colors)
  {
    slotOf(layer).colors
        = std::make_shared<const std::map<uint32_t, Color>>(std::move(colors));
  }

  void makeClusterTree()
  {
    const ClusterTree tree = makeClusterTreeIn(block_, lib_, /*child_insts=*/2);
    root_ = tree.root;
    child_ = tree.child;
  }

  boost::json::object groupHierarchy()
  {
    WebSocketRequest req;
    req.id = 1;
    req.type = WebSocketRequest::kGroupHierarchy;
    auto resp = handler_->handleGroupHierarchy(req);
    EXPECT_EQ(resp.type, WebSocketResponse::kJson);
    return parseObj(payloadStr(resp));
  }

  std::shared_ptr<TileGenerator> gen_;
  std::unique_ptr<TileHandler> handler_;
  SessionState state_;
  odb::dbGroup* root_ = nullptr;
  odb::dbGroup* child_ = nullptr;
};

TEST_F(GroupHandlerTest, GroupHierarchyIsEmptyWithoutGroups)
{
  auto obj = groupHierarchy();
  EXPECT_TRUE(obj.at("nodes").as_array().empty());
}

// dbBlock::getGroups() is a flat table that also lists child groups, so the
// report must recurse from the roots only — otherwise every nested cluster
// would appear twice, once as a root.
TEST_F(GroupHandlerTest, GroupHierarchyNestsChildGroupsOnce)
{
  makeClusterTree();
  auto obj = groupHierarchy();
  const auto& nodes = obj.at("nodes").as_array();
  ASSERT_EQ(nodes.size(), 2u);

  const auto& root = nodes[0].as_object();
  EXPECT_EQ(root.at("name").as_string(), "root");
  EXPECT_EQ(root.at("type").as_string(), "VISUAL_DEBUG");
  EXPECT_EQ(root.at("parent_id").as_int64(), -1);
  EXPECT_EQ(root.at("odb_id").as_int64(), root_->getId());

  const auto& child = nodes[1].as_object();
  EXPECT_EQ(child.at("name").as_string(), "(root)_glue_logic");
  EXPECT_EQ(child.at("parent_id").as_int64(), root.at("id").as_int64());
}

TEST_F(GroupHandlerTest, GroupHierarchyCountsHierarchically)
{
  makeClusterTree();
  auto obj = groupHierarchy();
  const auto& nodes = obj.at("nodes").as_array();
  ASSERT_EQ(nodes.size(), 2u);

  const auto& root = nodes[0].as_object();
  // 1 of its own + 2 in the child cluster.
  EXPECT_EQ(root.at("insts").as_int64(), 3);
  EXPECT_EQ(root.at("local_insts").as_int64(), 1);
  EXPECT_EQ(root.at("groups").as_int64(), 1);
  EXPECT_EQ(root.at("local_groups").as_int64(), 1);
  EXPECT_GT(root.at("area").as_double(), 0.0);

  const auto& child = nodes[1].as_object();
  EXPECT_EQ(child.at("insts").as_int64(), 2);
  EXPECT_EQ(child.at("groups").as_int64(), 0);
}

// The bbox drives "double-click to zoom" in the Clusters panel and the
// cluster outlines in the tile renderer, so it must cover the child clusters
// too, not just the group's own instances.
TEST_F(GroupHandlerTest, GroupBBoxCoversNestedInstances)
{
  makeClusterTree();
  auto obj = groupHierarchy();
  const auto& nodes = obj.at("nodes").as_array();
  const auto& root_bbox = nodes[0].as_object().at("bbox").as_array();
  const auto& child_bbox = nodes[1].as_object().at("bbox").as_array();

  EXPECT_EQ(root_bbox[0].as_int64(), 0);
  EXPECT_EQ(root_bbox[1].as_int64(), 0);
  EXPECT_GE(root_bbox[2].as_int64(), child_bbox[2].as_int64());
  EXPECT_GE(root_bbox[3].as_int64(), child_bbox[3].as_int64());
  // The child holds no instance at the origin, so its box starts further in.
  EXPECT_GT(child_bbox[0].as_int64(), 0);
}

// Right after rtl_macro_placer the standard cells are still unplaced, sitting
// at the origin: counted, but kept out of the box the panel zooms to.
TEST_F(GroupHandlerTest, UnplacedInstancesStayOutOfTheGroupBBox)
{
  makeClusterTree();
  odb::dbMaster* master = lib_->findMaster("BUF_X16");
  ASSERT_NE(master, nullptr);
  child_->addInst(odb::dbInst::create(block_, master, "unplaced_a"));
  odb::dbGroup* loose = odb::dbGroup::create(block_, "loose");
  loose->addInst(odb::dbInst::create(block_, master, "unplaced_b"));

  auto obj = groupHierarchy();
  const auto& nodes = obj.at("nodes").as_array();
  const boost::json::object* child = nullptr;
  const boost::json::object* only_unplaced = nullptr;
  for (const auto& node : nodes) {
    const auto& o = node.as_object();
    if (o.at("name").as_string() == child_->getName()) {
      child = &o;
    } else if (o.at("name").as_string() == "loose") {
      only_unplaced = &o;
    }
  }
  ASSERT_NE(child, nullptr);
  ASSERT_NE(only_unplaced, nullptr);

  EXPECT_EQ(child->at("insts").as_int64(), 3);
  EXPECT_GT(child->at("bbox").as_array()[0].as_int64(), 0);
  for (const auto& coord : only_unplaced->at("bbox").as_array()) {
    EXPECT_EQ(coord.as_int64(), 0);
  }
}

// Each cluster gets its own palette color, which the widget then shows in its
// swatch and the `_clusters` layer paints with.
TEST_F(GroupHandlerTest, GroupHierarchyAssignsDistinctColors)
{
  makeClusterTree();
  auto obj = groupHierarchy();
  const auto& nodes = obj.at("nodes").as_array();
  const auto& c0 = nodes[0].as_object().at("color").as_array();
  const auto& c1 = nodes[1].as_object().at("color").as_array();
  ASSERT_EQ(c0.size(), 3u);
  ASSERT_EQ(c1.size(), 3u);
  const bool same = c0[0].as_int64() == c1[0].as_int64()
                    && c0[1].as_int64() == c1[1].as_int64()
                    && c0[2].as_int64() == c1[2].as_int64();
  EXPECT_FALSE(same);
}

TEST_F(GroupHandlerTest, SetGroupColorsStoresTheMap)
{
  WebSocketRequest req;
  req.id = 5;
  req.type = WebSocketRequest::kSetGroupColors;
  req.json = parseObj(R"({"colors":"7:255,0,0,100;9:0,255,0,100"})");

  auto resp = handler_->handleSetOwnerColors(req, state_, slotOf("_clusters"));
  EXPECT_EQ(resp.type, WebSocketResponse::kJson);
  EXPECT_NE(payloadStr(resp).find("\"count\":2"), std::string::npos);

  ASSERT_EQ(ownerColors("_clusters").size(), 2u);
  EXPECT_EQ(ownerColors("_clusters").at(7).r, 255);
  EXPECT_EQ(ownerColors("_clusters").at(9).g, 255);
  EXPECT_EQ(ownerColors("_clusters").at(9).a, 100);
  // Module colors are a separate map: the two overlays must not clobber each
  // other.
  EXPECT_TRUE(ownerColors("_modules").empty());
}

// Color maps are not part of the tile cache key, so a color-overlay tile that
// is actually drawing must not be cached.  Only that one: caching is what keeps
// the routing tiles, and the same layer with its flag off is always empty.
TEST_F(GroupHandlerTest, OnlyADrawingColorOverlayBypassesTheTileCache)
{
  odb::dbGroup* group = odb::dbGroup::create(block_, "cluster_1");
  group->setType(odb::dbGroupType::VISUAL_DEBUG);
  setOwnerColors("_clusters",
                 {{group->getId(), Color{.r = 255, .g = 0, .b = 0, .a = 100}}});

  WebSocketRequest req;
  req.id = 1;
  req.type = WebSocketRequest::kTile;
  req.json = parseObj(
      R"({"layer":"metal1","z":0,"x":0,"y":0,"visible_layers":["metal1"]})");
  handler_->handleTile(req, state_);
  const size_t after_metal = gen_->tileCacheSize();
  EXPECT_GT(after_metal, 0u);

  // Overlay off: the tile is empty no matter what colors the session holds, so
  // it is cacheable like any other.
  req.id = 2;
  req.json = parseObj(
      R"({"layer":"_clusters","z":0,"x":0,"y":0,"visible_layers":[]})");
  handler_->handleTile(req, state_);
  const size_t after_off = gen_->tileCacheSize();
  EXPECT_EQ(after_off, after_metal + 1)
      << "an inactive color-overlay tile is a constant and should cache";

  // Overlay on: the content now depends on session state that the key does not
  // carry, so it must not be cached.
  req.id = 3;
  req.json = parseObj(
      R"({"layer":"_clusters","z":0,"x":0,"y":0,"visible_layers":[],)"
      R"("cluster_view":true})");
  handler_->handleTile(req, state_);
  EXPECT_EQ(gen_->tileCacheSize(), after_off)
      << "a drawing color-overlay tile must not enter the cache";
}

// The Hierarchy tab is not the only way to switch the overlay on: the Display
// Controls checkbox works with the tab closed, and a reconnect starts a session
// with no color map at all.  With nothing synced the layer paints the palette
// the panel would have started from, which is also what `save_image -web`
// produces -- otherwise the checkbox is on over an unpainted layout.
TEST_F(GroupHandlerTest, ColorOverlayPaintsDefaultsWithNothingSynced)
{
  makeClusterTree();

  WebSocketRequest req;
  req.id = 1;
  req.type = WebSocketRequest::kTile;
  req.json = parseObj(
      R"({"layer":"_clusters","z":0,"x":0,"y":0,"visible_layers":[],)"
      R"("cluster_view":true})");

  const size_t before = gen_->tileCacheSize();
  const auto resp = handler_->handleTile(req, state_);
  EXPECT_EQ(resp.type, WebSocketResponse::kPng)
      << "an overlay with no session colors must fall back to the defaults";
  EXPECT_FALSE(resp.payload.empty());
  // Unlike a session's map, the defaults are derived from the design and are
  // invalidated with it, so this tile is as cacheable as any other.
  EXPECT_EQ(gen_->tileCacheSize(), before + 1);
}

// Both cacheable states of one overlay layer -- the default palette and the
// user having unchecked every row -- must not share a cache entry, or clearing
// the view serves the painted tile back.
TEST_F(GroupHandlerTest, ClearedColorsDoNotHitTheDefaultPaletteTile)
{
  makeClusterTree();

  WebSocketRequest req;
  req.id = 1;
  req.type = WebSocketRequest::kTile;
  req.json = parseObj(
      R"({"layer":"_clusters","z":0,"x":0,"y":0,"visible_layers":[],)"
      R"("cluster_view":true})");
  ASSERT_EQ(handler_->handleTile(req, state_).type, WebSocketResponse::kPng);

  WebSocketRequest clear;
  clear.id = 2;
  clear.type = WebSocketRequest::kSetGroupColors;
  clear.json = parseObj(R"({"colors":""})");
  handler_->handleSetOwnerColors(clear, state_, slotOf("_clusters"));

  req.id = 3;
  EXPECT_EQ(handler_->handleTile(req, state_).type, WebSocketResponse::kEmpty)
      << "the cached default-palette tile must not answer a cleared view";
}

// A tile painted from the default palette is cacheable, so a group edit has to
// reach the cache: otherwise `rtl_macro_placer -keep_clustering_data` writes a
// new cluster tree and the viewer keeps serving the picture of the old one.
// The instance is placed BEFORE the first tile, because placing one invalidates
// the cache through inDbInstPlacementStatusBefore and would hide the bug.
TEST_F(GroupHandlerTest, AGroupEditDropsTheCachedDefaultPaletteTile)
{
  makeClusterTree();
  odb::dbInst* loose
      = placeInstIn(block_, lib_, "BUF_X16", "loose_buf", 60000, 60000);

  WebSocketRequest req;
  req.id = 1;
  req.type = WebSocketRequest::kTile;
  req.json = parseObj(
      R"({"layer":"_clusters","z":0,"x":0,"y":0,"visible_layers":[],)"
      R"("cluster_view":true})");
  const auto first = handler_->handleTile(req, state_);
  ASSERT_EQ(first.type, WebSocketResponse::kPng);
  ASSERT_GT(gen_->tileCacheSize(), 0u) << "the tile should have been cached";

  // Only the group tree moves from here on.
  odb::dbGroup* late = odb::dbGroup::create(block_, "cluster_late");
  late->setType(odb::dbGroupType::VISUAL_DEBUG);
  late->addInst(loose);

  req.id = 2;
  const auto second = handler_->handleTile(req, state_);
  ASSERT_EQ(second.type, WebSocketResponse::kPng);
  EXPECT_NE(second.payload, first.payload)
      << "the cached tile outlived the group edit that changed it";
}

// The other side of that rule, and the one a careless fallback would break:
// an empty map is not "nothing synced", it is the user unchecking every row.
TEST_F(GroupHandlerTest, ColorOverlayStaysEmptyWhenTheUserClearsEveryRow)
{
  makeClusterTree();

  WebSocketRequest clear;
  clear.id = 1;
  clear.type = WebSocketRequest::kSetGroupColors;
  clear.json = parseObj(R"({"colors":""})");
  handler_->handleSetOwnerColors(clear, state_, slotOf("_clusters"));

  WebSocketRequest req;
  req.id = 2;
  req.type = WebSocketRequest::kTile;
  req.json = parseObj(
      R"({"layer":"_clusters","z":0,"x":0,"y":0,"visible_layers":[],)"
      R"("cluster_view":true})");

  const auto resp = handler_->handleTile(req, state_);
  EXPECT_EQ(resp.type, WebSocketResponse::kEmpty)
      << "clearing every row must not be answered with the default palette";
  EXPECT_TRUE(resp.payload.empty());
}

TEST_F(GroupHandlerTest, SetGroupColorsWithEmptyStringClears)
{
  setOwnerColors("_clusters", {{3, Color{.r = 1, .g = 2, .b = 3, .a = 4}}});

  WebSocketRequest req;
  req.id = 6;
  req.type = WebSocketRequest::kSetGroupColors;
  req.json = parseObj(R"({"colors":""})");

  auto resp = handler_->handleSetOwnerColors(req, state_, slotOf("_clusters"));
  EXPECT_NE(payloadStr(resp).find("\"count\":0"), std::string::npos);
  EXPECT_TRUE(ownerColors("_clusters").empty());
}

//------------------------------------------------------------------------------
// SelectHandler tests
//------------------------------------------------------------------------------

class SelectHandlerTest : public tst::Nangate45Fixture
{
 protected:
  void SetUp() override
  {
    block_->setDieArea(odb::Rect(0, 0, 100000, 100000));
    block_->setCoreArea(odb::Rect(0, 0, 100000, 100000));
    placeInst("BUF_X16", "buf1", 0, 0);
    fake_current_ = {
        .name = "current",
        .type = "FakeCurrent",
        .bbox = {0, 0, 100, 100},
        .properties = {},
    };
    fake_previous_ = {
        .name = "previous",
        .type = "FakePrevious",
        .bbox = {100, 100, 200, 200},
        .properties = {},
    };
    gen_ = std::make_shared<TileGenerator>(
        getDb(), /*sta=*/nullptr, getLogger());
    tcl_eval_ = std::make_shared<TclEvaluator>(/*interp=*/nullptr, getLogger());
    handler_ = std::make_unique<SelectHandler>(gen_, tcl_eval_);
    // The registry owns registered descriptors (unique_ptr) — heap-only.
    auto* registry = web::DescriptorRegistry::instance();
    registry->registerDescriptor<odb::dbInst*>(new TestInstDescriptor);
    registry->registerDescriptor<odb::dbNet*>(new TestNetDescriptor);
  }

  void TearDown() override
  {
    auto* registry = web::DescriptorRegistry::instance();
    registry->unregisterDescriptor<odb::dbInst*>();
    registry->unregisterDescriptor<odb::dbNet*>();
    tst::Nangate45Fixture::TearDown();
  }

  web::Selected makeFakeSelected(FakeInspectable* object)
  {
    return web::Selected(object, &fake_descriptor_);
  }

  odb::dbInst* placeInst(const char* master_name,
                         const char* inst_name,
                         int x,
                         int y)
  {
    return placeInstIn(block_, lib_, master_name, inst_name, x, y);
  }

  std::shared_ptr<TileGenerator> gen_;
  std::shared_ptr<TclEvaluator> tcl_eval_;
  std::unique_ptr<SelectHandler> handler_;
  SessionState state_;
  FakeDescriptor fake_descriptor_;
  FakeInspectable fake_current_;
  FakeInspectable fake_previous_;
};

// Tests that select a dbGroup.  They go through the descriptor registry, so the
// fixture registers FakeGroupDescriptor for dbGroup* and removes it again
// afterwards (the registry is a process-wide singleton).
class GroupSelectTest : public tst::Nangate45Fixture
{
 protected:
  void SetUp() override
  {
    block_->setDieArea(odb::Rect(0, 0, 100000, 100000));
    block_->setCoreArea(odb::Rect(0, 0, 100000, 100000));

    root_ = makeClusterTreeIn(block_, lib_, /*child_insts=*/1).root;

    gen_ = std::make_shared<TileGenerator>(
        getDb(), /*sta=*/nullptr, getLogger());
    tcl_eval_ = std::make_shared<TclEvaluator>(/*interp=*/nullptr, getLogger());
    handler_ = std::make_unique<SelectHandler>(gen_, tcl_eval_);

    web::DescriptorRegistry::instance()->registerDescriptor<odb::dbGroup*>(
        new FakeGroupDescriptor(block_));
  }

  void TearDown() override
  {
    web::DescriptorRegistry::instance()->unregisterDescriptor(
        typeid(odb::dbGroup*));
  }

  std::shared_ptr<TileGenerator> gen_;
  std::shared_ptr<TclEvaluator> tcl_eval_;
  std::unique_ptr<SelectHandler> handler_;
  SessionState state_;
  odb::dbGroup* root_ = nullptr;
};

// A descriptor can emit one shape per leaf, so the budget has to bound what ONE
// object accumulates, not only the total.  Driven on the collector: reaching
// the real cap through a handler would need 20 000 instances.
TEST(ShapeCollectorBudget, DroppedShapesStillCountTowardTheUnion)
{
  const odb::Rect kept1(0, 0, 10, 10);
  const odb::Rect kept2(20, 20, 30, 30);
  const odb::Rect dropped(100, 0, 110, 10);
  const odb::Oct dropped_oct(odb::Point(200, 200), odb::Point(200, 260), 40);

  ShapeCollector collector(/*budget=*/2);
  collector.drawRect(kept1, 0, 0);
  collector.drawRect(kept2, 0, 0);
  EXPECT_FALSE(collector.overflowed());

  // Third and fourth shapes exceed the budget: dropped, but not forgotten.
  collector.drawRect(dropped, 0, 0);
  collector.drawOctagon(dropped_oct);

  EXPECT_EQ(collector.rects.size(), 2u) << "budget must bound what is stored";
  EXPECT_TRUE(collector.polys.empty());
  EXPECT_TRUE(collector.overflowed());

  odb::Rect expected = kept1;
  expected.merge(kept2);
  expected.merge(dropped);
  expected.merge(odb::Polygon(dropped_oct).getEnclosingRect());
  EXPECT_EQ(collector.unionBBox(), expected)
      << "the union must span every shape drawn, kept or dropped";
}

// reset() is what lets a caller reuse one collector across objects (two vector
// allocations per object otherwise) without leaking the previous object's
// overflow state into the next one's union.
TEST(ShapeCollectorBudget, ResetClearsShapesAndOverflow)
{
  ShapeCollector collector(/*budget=*/1);
  collector.drawRect(odb::Rect(0, 0, 10, 10), 0, 0);
  collector.drawRect(odb::Rect(500, 500, 600, 600), 0, 0);
  ASSERT_TRUE(collector.overflowed());

  collector.reset(/*budget=*/8);
  EXPECT_TRUE(collector.rects.empty());
  EXPECT_FALSE(collector.overflowed());
  collector.drawRect(odb::Rect(0, 0, 5, 5), 0, 0);
  EXPECT_EQ(collector.unionBBox(), odb::Rect(0, 0, 5, 5));
}

// Clearing highlights leaves the selection alone: the two are separate state,
// and the Find dialog's "Clear highlights" button is not a deselect.
TEST_F(GroupSelectTest, ClearHighlightsKeepsTheSelection)
{
  const web::Selected sel
      = web::DescriptorRegistry::instance()->makeSelected(root_);
  state_.selection_set.insert(sel);
  state_.current_inspected = sel;

  WebSocketRequest highlight;
  highlight.id = 11;
  highlight.type = WebSocketRequest::kHighlight;
  highlight.json = parseObj(R"({"group":1})");
  ASSERT_EQ(handler_->handleHighlight(highlight, state_).type,
            WebSocketResponse::kJson);
  ASSERT_FALSE(state_.highlight_group_rects.empty());
  ASSERT_FALSE(state_.selection_set.empty());

  WebSocketRequest req;
  req.id = 12;
  req.type = WebSocketRequest::kClearHighlights;
  req.json = parseObj("{}");
  auto resp = handler_->handleClearHighlights(req, state_);
  EXPECT_EQ(resp.type, WebSocketResponse::kJson);
  EXPECT_TRUE(state_.highlight_group_rects.empty());
  EXPECT_TRUE(state_.highlight_groups[1].empty());
  EXPECT_FALSE(state_.selection_set.empty());
}

TEST_F(SelectHandlerTest, SelectAtOriginFindsInstance)
{
  WebSocketRequest req;
  req.id = 10;
  req.type = WebSocketRequest::kSelect;
  req.json
      = parseObj(R"({"dbu_x":1000,"dbu_y":1000,"zoom":0,"visible_layers":[]})");

  auto resp = handler_->handleSelect(req, state_);
  EXPECT_EQ(resp.id, 10u);
  EXPECT_EQ(resp.type, WebSocketResponse::kJson);

  std::string json = payloadStr(resp);
  EXPECT_NE(json.find("\"selected\""), std::string::npos);
}

TEST_F(SelectHandlerTest, SelectAtEmptyAreaReturnsEmptyList)
{
  WebSocketRequest req;
  req.id = 11;
  req.type = WebSocketRequest::kSelect;
  req.json = parseObj(
      R"({"dbu_x":99000,"dbu_y":99000,"zoom":10,"visible_layers":[]})");

  auto resp = handler_->handleSelect(req, state_);
  EXPECT_EQ(resp.type, WebSocketResponse::kJson);

  std::string json = payloadStr(resp);
  EXPECT_NE(json.find("\"selected\":[]"), std::string::npos);
}

// Leaflet's zoomSnap=0 lets the client send fractional zoom values; the
// handler must accept them without erroring out.  Regression test for the
// click-to-select breakage after strict-typing the request fields.
TEST_F(SelectHandlerTest, SelectAcceptsFractionalZoom)
{
  WebSocketRequest req;
  req.id = 12;
  req.type = WebSocketRequest::kSelect;
  req.json = parseObj(
      R"({"dbu_x":1000,"dbu_y":1000,"zoom":1.5,"visible_layers":[]})");

  auto resp = handler_->handleSelect(req, state_);
  EXPECT_EQ(resp.type, WebSocketResponse::kJson) << payloadStr(resp);
}

// A missing required field surfaces as kError (the handler's catch block
// turns the boost::json exception into an error response) rather than UB.
TEST_F(SelectHandlerTest, SelectWithMissingFieldReturnsError)
{
  WebSocketRequest req;
  req.id = 13;
  req.type = WebSocketRequest::kSelect;
  // dbu_x is required but missing.
  req.json = parseObj(R"({"dbu_y":1000,"zoom":1,"visible_layers":[]})");

  auto resp = handler_->handleSelect(req, state_);
  EXPECT_EQ(resp.type, WebSocketResponse::kError);
  EXPECT_NE(payloadStr(resp).find("server error"), std::string::npos);
}

// Ctrl+click parity (Qt selectHighlightConnectedNets): show_connectivity
// expands the selection with the SIGNAL nets on the picked instance's
// ITerms and reports how many were added.
TEST_F(SelectHandlerTest, SelectWithConnectivityAddsSignalNets)
{
  odb::dbInst* inst = block_->findInst("buf1");
  ASSERT_NE(inst, nullptr);
  odb::dbNet* in_net = odb::dbNet::create(block_, "n_in");
  odb::dbNet* out_net = odb::dbNet::create(block_, "n_out");
  ASSERT_NE(inst->findITerm("A"), nullptr);
  ASSERT_NE(inst->findITerm("Z"), nullptr);
  inst->findITerm("A")->connect(in_net);
  inst->findITerm("Z")->connect(out_net);

  WebSocketRequest req;
  req.id = 20;
  req.type = WebSocketRequest::kSelect;
  req.json
      = parseObj(R"({"dbu_x":1000,"dbu_y":1000,"zoom":0,"visible_layers":[],)"
                 R"("show_connectivity":true})");

  auto resp = handler_->handleSelect(req, state_);
  ASSERT_EQ(resp.type, WebSocketResponse::kJson) << payloadStr(resp);
  auto root = parseObj(payloadStr(resp));
  EXPECT_EQ(root.at("connected_added").as_int64(), 2) << payloadStr(resp);
  EXPECT_EQ(root.at("selection_count").as_int64(), 3);
  {
    std::scoped_lock<std::mutex> lock(state_.selection_mutex);
    EXPECT_EQ(state_.selection_set.size(), 3u);
  }
}

// Non-SIGNAL nets (power/ground) are never pulled into the selection.
TEST_F(SelectHandlerTest, SelectConnectivityIgnoresNonSignalNets)
{
  odb::dbInst* inst = block_->findInst("buf1");
  ASSERT_NE(inst, nullptr);
  odb::dbNet* in_net = odb::dbNet::create(block_, "n_pwr");
  in_net->setSigType(odb::dbSigType::POWER);
  odb::dbNet* out_net = odb::dbNet::create(block_, "n_sig");
  inst->findITerm("A")->connect(in_net);
  inst->findITerm("Z")->connect(out_net);

  WebSocketRequest req;
  req.id = 21;
  req.type = WebSocketRequest::kSelect;
  req.json
      = parseObj(R"({"dbu_x":1000,"dbu_y":1000,"zoom":0,"visible_layers":[],)"
                 R"("show_connectivity":true})");

  auto root = parseObj(payloadStr(handler_->handleSelect(req, state_)));
  EXPECT_EQ(root.at("connected_added").as_int64(), 1)
      << boost::json::serialize(root);
  EXPECT_EQ(root.at("selection_count").as_int64(), 2);
}

// Without the flag a plain click never expands the selection, and the
// response carries no connected_added field.
TEST_F(SelectHandlerTest, SelectWithoutConnectivityFlagAddsNothing)
{
  odb::dbInst* inst = block_->findInst("buf1");
  ASSERT_NE(inst, nullptr);
  odb::dbNet* out_net = odb::dbNet::create(block_, "n_out");
  inst->findITerm("Z")->connect(out_net);

  WebSocketRequest req;
  req.id = 22;
  req.type = WebSocketRequest::kSelect;
  req.json
      = parseObj(R"({"dbu_x":1000,"dbu_y":1000,"zoom":0,"visible_layers":[]})");

  auto root = parseObj(payloadStr(handler_->handleSelect(req, state_)));
  EXPECT_FALSE(root.contains("connected_added"))
      << boost::json::serialize(root);
  EXPECT_EQ(root.at("selection_count").as_int64(), 1);
}

// Flight lines emitted by a descriptor's highlight() are collected into
// the session so the overlay can render them alongside timing lines.
TEST_F(SelectHandlerTest, InspectCollectsHighlightLines)
{
  LineFakeDescriptor line_descriptor;
  {
    std::scoped_lock<std::mutex> lock(state_.selectables_mutex);
    state_.selectables = {web::Selected(&fake_current_, &line_descriptor)};
  }

  WebSocketRequest req;
  req.id = 23;
  req.type = WebSocketRequest::kInspect;
  req.json = parseObj(R"({"select_id":0})");

  auto resp = handler_->handleInspect(req, state_);
  ASSERT_EQ(resp.type, WebSocketResponse::kJson) << payloadStr(resp);
  {
    std::scoped_lock<std::mutex> lock(state_.selection_mutex);
    ASSERT_EQ(state_.highlight_lines.size(), 1u);
    EXPECT_EQ(state_.highlight_lines[0].p1, fake_current_.bbox.ll());
    EXPECT_EQ(state_.highlight_lines[0].p2, fake_current_.bbox.ur());
    EXPECT_TRUE(state_.highlight_rects.empty());
  }
}

TEST_F(SelectHandlerTest, InspectInvalidIdReturnsError)
{
  WebSocketRequest req;
  req.id = 12;
  req.type = WebSocketRequest::kInspect;
  req.json = parseObj(R"({"select_id":999})");

  auto resp = handler_->handleInspect(req, state_);
  EXPECT_EQ(resp.type, WebSocketResponse::kJson);

  std::string json = payloadStr(resp);
  EXPECT_NE(json.find("\"error\""), std::string::npos);
}

// An inspect that resolves to nothing clears the highlight vectors, so it must
// also clear the source tag.  Leaving it set let a later "Flywires only" flip
// re-derive the highlight from the stale current_inspected — resurrecting
// exactly what the tag exists to keep dismissed.
TEST_F(SelectHandlerTest, InvalidInspectDoesNotPrimeHighlights)
{
  {
    std::scoped_lock<std::mutex> lock(state_.selection_mutex);
    state_.current_inspected = makeFakeSelected(&fake_current_);
    state_.highlight_source = SessionState::HighlightSource::kInspected;
  }

  WebSocketRequest req;
  req.id = 30;
  req.type = WebSocketRequest::kInspect;
  req.json = parseObj(R"({"select_id":999})");
  ASSERT_EQ(handler_->handleInspect(req, state_).type,
            WebSocketResponse::kJson);

  std::scoped_lock<std::mutex> lock(state_.selection_mutex);
  EXPECT_TRUE(state_.highlight_rects.empty());
  EXPECT_EQ(state_.highlight_source, SessionState::HighlightSource::kNone)
      << "an empty selection must not leave the highlights primed";
}

TEST_F(SelectHandlerTest, HoverInvalidIdReturnsOkZeroCount)
{
  WebSocketRequest req;
  req.id = 13;
  req.type = WebSocketRequest::kHover;
  req.json = parseObj(R"({"select_id":999})");

  auto resp = handler_->handleHover(req, state_);
  EXPECT_EQ(resp.type, WebSocketResponse::kJson);

  std::string json = payloadStr(resp);
  EXPECT_NE(json.find("\"ok\":1"), std::string::npos);
  EXPECT_NE(json.find("\"count\":0"), std::string::npos);
}

// Hovering an Inspector link to a root cluster sent one rect per instance,
// each an SVG element in the browser.  Past the cap it is one box.
TEST_F(SelectHandlerTest, HoverOverAHugeObjectSendsOneBox)
{
  ManyShapesFakeDescriptor many(100000, /*lines=*/false);
  {
    std::scoped_lock<std::mutex> lock(state_.selectables_mutex);
    state_.selectables = {web::Selected(&fake_current_, &many)};
  }

  WebSocketRequest req;
  req.id = 15;
  req.type = WebSocketRequest::kHover;
  req.json = parseObj(R"({"select_id":0})");
  const auto root = parseObj(payloadStr(handler_->handleHover(req, state_)));

  EXPECT_EQ(root.at("count").as_int64(), 1);
  const auto& rect = root.at("rects").as_array().at(0).as_array();
  EXPECT_EQ(rect.at(0).as_int64(), fake_current_.bbox.xMin());
  EXPECT_EQ(rect.at(1).as_int64(), fake_current_.bbox.yMin());
  EXPECT_EQ(rect.at(2).as_int64(), fake_current_.bbox.xMax());
  EXPECT_EQ(rect.at(3).as_int64(), fake_current_.bbox.yMax());
}

// The inspected object is capped like a selection set: a root cluster put one
// shape per instance on the overlay, which every tile render walks.
TEST_F(SelectHandlerTest, InspectOfAHugeObjectIsCoarsened)
{
  ManyShapesFakeDescriptor many(100000, /*lines=*/false);
  {
    std::scoped_lock<std::mutex> lock(state_.selectables_mutex);
    state_.selectables = {web::Selected(&fake_current_, &many)};
  }

  WebSocketRequest req;
  req.id = 16;
  req.type = WebSocketRequest::kInspect;
  req.json = parseObj(R"({"select_id":0})");
  ASSERT_EQ(handler_->handleInspect(req, state_).type,
            WebSocketResponse::kJson);

  std::scoped_lock<std::mutex> lock(state_.selection_mutex);
  ASSERT_EQ(state_.highlight_rects.size(), 1u);
  EXPECT_EQ(state_.highlight_rects[0], fake_current_.bbox);
}

// Lines count against the same cap as rects.
TEST_F(SelectHandlerTest, InspectOfAHugeLineObjectIsCoarsened)
{
  ManyShapesFakeDescriptor many(100000, /*lines=*/true);
  {
    std::scoped_lock<std::mutex> lock(state_.selectables_mutex);
    state_.selectables = {web::Selected(&fake_current_, &many)};
  }

  WebSocketRequest req;
  req.id = 17;
  req.type = WebSocketRequest::kInspect;
  req.json = parseObj(R"({"select_id":0})");
  ASSERT_EQ(handler_->handleInspect(req, state_).type,
            WebSocketResponse::kJson);

  std::scoped_lock<std::mutex> lock(state_.selection_mutex);
  EXPECT_TRUE(state_.highlight_lines.empty());
  ASSERT_EQ(state_.highlight_rects.size(), 1u);
  EXPECT_EQ(state_.highlight_rects[0], fake_current_.bbox);
}

// A pending staleness flag left set here wiped the fresh layer selection on
// the next request, and kept dangling highlight-group members around.
TEST_F(SelectHandlerTest, SelectLayerConsumesAStaleSelection)
{
  {
    std::scoped_lock<std::mutex> lock(state_.selection_mutex);
    state_.highlight_groups[3].insert(makeFakeSelected(&fake_current_));
  }
  state_.selection_stale = true;

  WebSocketRequest req;
  req.id = 52;
  req.type = WebSocketRequest::kSelectLayer;
  req.json = parseObj(R"({"layer":"metal1"})");
  ASSERT_EQ(handler_->handleSelectLayer(req, state_).type,
            WebSocketResponse::kJson);

  EXPECT_FALSE(state_.selection_stale.load());
  std::scoped_lock<std::mutex> lock(state_.selection_mutex);
  EXPECT_TRUE(state_.highlight_groups[3].empty());
}

// "Select connected" walks the current selection, so a stale one has to go
// before the walk.
TEST_F(SelectHandlerTest, ContextActionDropsAStaleSelection)
{
  {
    std::scoped_lock<std::mutex> lock(state_.selection_mutex);
    state_.selection_set.insert(makeFakeSelected(&fake_current_));
  }
  state_.selection_stale = true;

  WebSocketRequest req;
  req.id = 53;
  req.type = WebSocketRequest::kContextAction;
  req.json = parseObj(R"({"action":"clear_highlights"})");
  const auto root
      = parseObj(payloadStr(handler_->handleContextAction(req, state_)));

  EXPECT_EQ(root.at("selection_count").as_int64(), 0);
  EXPECT_FALSE(state_.selection_stale.load());
}

TEST_F(SelectHandlerTest, SelectClearsTimingState)
{
  // Populate timing state
  {
    std::scoped_lock<std::mutex> lock(state_.selection_mutex);
    state_.timing_rects.push_back({
        .rect = odb::Rect(0, 0, 1, 1),
        .color = {.r = 255, .g = 0, .b = 0, .a = 255},
        .layer = "",
    });
    state_.timing_lines.push_back({
        .p1 = odb::Point(0, 0),
        .p2 = odb::Point(1, 1),
        .color = {.r = 0, .g = 255, .b = 0, .a = 255},
    });
  }

  WebSocketRequest req;
  req.id = 14;
  req.type = WebSocketRequest::kSelect;
  req.json
      = parseObj(R"({"dbu_x":1000,"dbu_y":1000,"zoom":0,"visible_layers":[]})");

  handler_->handleSelect(req, state_);

  // Timing state should be cleared after select
  std::scoped_lock<std::mutex> lock(state_.selection_mutex);
  EXPECT_TRUE(state_.timing_rects.empty());
  EXPECT_TRUE(state_.timing_lines.empty());
}

TEST_F(SelectHandlerTest, SelectClearsInspectorHistoryWhenNothingIsPicked)
{
  {
    std::scoped_lock<std::mutex> lock(state_.selection_mutex);
    state_.current_inspected = makeFakeSelected(&fake_current_);
    state_.navigation_history.push_back(
        {.sel = makeFakeSelected(&fake_previous_), .xfm = {}});
  }

  WebSocketRequest req;
  req.id = 15;
  req.type = WebSocketRequest::kSelect;
  req.json = parseObj(
      R"({"dbu_x":99000,"dbu_y":99000,"zoom":10,"visible_layers":[]})");

  auto resp = handler_->handleSelect(req, state_);
  EXPECT_EQ(resp.type, WebSocketResponse::kJson);

  const std::string json = payloadStr(resp);
  EXPECT_NE(json.find("\"can_navigate_back\":0"), std::string::npos);
  EXPECT_NE(json.find("\"selected\":[]"), std::string::npos);

  std::scoped_lock<std::mutex> lock(state_.selection_mutex);
  EXPECT_FALSE(state_.current_inspected);
  EXPECT_TRUE(state_.navigation_history.empty());
}

TEST_F(SelectHandlerTest, InspectBackRestoresPreviousObject)
{
  const web::Selected initial_selected = makeFakeSelected(&fake_current_);
  const web::Selected block_selected = makeFakeSelected(&fake_previous_);
  ASSERT_TRUE(initial_selected);
  ASSERT_TRUE(block_selected);

  {
    std::scoped_lock<std::mutex> lock(state_.selection_mutex);
    state_.current_inspected = initial_selected;
  }
  {
    std::scoped_lock<std::mutex> lock(state_.selectables_mutex);
    state_.selectables = {block_selected};
  }

  WebSocketRequest inspect_req;
  inspect_req.id = 17;
  inspect_req.type = WebSocketRequest::kInspect;
  inspect_req.json = parseObj(R"({"select_id":0})");

  auto inspect_resp = handler_->handleInspect(inspect_req, state_);
  EXPECT_EQ(inspect_resp.type, WebSocketResponse::kJson);
  EXPECT_NE(payloadStr(inspect_resp).find("\"can_navigate_back\":1"),
            std::string::npos);

  {
    std::scoped_lock<std::mutex> lock(state_.selection_mutex);
    EXPECT_TRUE(state_.current_inspected);
    EXPECT_NE(state_.current_inspected, initial_selected);
    ASSERT_EQ(state_.navigation_history.size(), 1u);
    EXPECT_EQ(state_.navigation_history.back().sel, initial_selected);
  }

  WebSocketRequest back_req;
  back_req.id = 18;
  back_req.type = WebSocketRequest::kInspectBack;

  auto back_resp = handler_->handleInspectBack(back_req, state_);
  EXPECT_EQ(back_resp.type, WebSocketResponse::kJson);
  EXPECT_NE(payloadStr(back_resp).find("\"can_navigate_back\":0"),
            std::string::npos);
  EXPECT_NE(payloadStr(back_resp).find(initial_selected.getName()),
            std::string::npos);

  {
    std::scoped_lock<std::mutex> lock(state_.selection_mutex);
    EXPECT_EQ(state_.current_inspected, initial_selected);
    EXPECT_TRUE(state_.navigation_history.empty());
  }
}

TEST_F(SelectHandlerTest, InspectBackWithoutHistoryKeepsCurrentObject)
{
  const web::Selected initial_selected = makeFakeSelected(&fake_current_);
  ASSERT_TRUE(initial_selected);
  {
    std::scoped_lock<std::mutex> lock(state_.selection_mutex);
    state_.current_inspected = initial_selected;
  }

  WebSocketRequest back_req;
  back_req.id = 20;
  back_req.type = WebSocketRequest::kInspectBack;

  auto back_resp = handler_->handleInspectBack(back_req, state_);
  EXPECT_EQ(back_resp.type, WebSocketResponse::kJson);
  EXPECT_NE(payloadStr(back_resp).find("\"can_navigate_back\":0"),
            std::string::npos);
  EXPECT_NE(payloadStr(back_resp).find(initial_selected.getName()),
            std::string::npos);

  {
    std::scoped_lock<std::mutex> lock(state_.selection_mutex);
    EXPECT_EQ(state_.current_inspected, initial_selected);
    EXPECT_TRUE(state_.navigation_history.empty());
  }
}

TEST_F(SelectHandlerTest, InspectRespectsDbuToggle)
{
  fake_current_.bbox = odb::Rect(2000, 4000, 6000, 8000);
  const web::Selected block_selected = makeFakeSelected(&fake_current_);

  {
    std::scoped_lock<std::mutex> lock(state_.selectables_mutex);
    state_.selectables = {block_selected};
  }

  // 1. inspect with use_dbu: true
  WebSocketRequest inspect_req_dbu;
  inspect_req_dbu.id = 21;
  inspect_req_dbu.type = WebSocketRequest::kInspect;
  inspect_req_dbu.json = parseObj(R"({"select_id":0,"use_dbu":true})");

  auto resp_dbu = handler_->handleInspect(inspect_req_dbu, state_);
  EXPECT_EQ(resp_dbu.type, WebSocketResponse::kJson);
  std::string json_dbu = payloadStr(resp_dbu);
  EXPECT_NE(json_dbu.find("\"value\":\"(2000, 4000), (6000, 8000)\""),
            std::string::npos)
      << json_dbu;

  // 2. inspect with use_dbu: false, using select_id: -1 to re-inspect current
  WebSocketRequest inspect_req_um;
  inspect_req_um.id = 22;
  inspect_req_um.type = WebSocketRequest::kInspect;
  inspect_req_um.json = parseObj(R"({"select_id":-1,"use_dbu":false})");

  auto resp_um = handler_->handleInspect(inspect_req_um, state_);
  EXPECT_EQ(resp_um.type, WebSocketResponse::kJson);
  std::string json_um = payloadStr(resp_um);
  EXPECT_NE(json_um.find("\"value\":\"(1, 2), (3, 4)\""), std::string::npos)
      << json_um;
}

// A multi-die design's top chip is hierarchical and owns no dbBlock, so the
// micron conversion has to come from the database rather than from a block --
// otherwise every inspected value (including a tech layer's pitch, width and
// spacing) would fall back to unlabelled raw DBU integers.
TEST_F(SelectHandlerTest, InspectConvertsToMicronsWithoutABlock)
{
  fake_current_.bbox = odb::Rect(2000, 4000, 6000, 8000);

  {
    std::scoped_lock<std::mutex> lock(state_.selectables_mutex);
    state_.selectables = {makeFakeSelected(&fake_current_)};
  }

  odb::dbBlock::destroy(block_);
  block_ = nullptr;
  ASSERT_EQ(gen_->getBlock(), nullptr);
  ASSERT_NE(getDb()->getDbuPerMicron(), 0u);

  WebSocketRequest req;
  req.id = 23;
  req.type = WebSocketRequest::kInspect;
  req.json = parseObj(R"({"select_id":0,"use_dbu":false})");

  auto resp = handler_->handleInspect(req, state_);
  EXPECT_EQ(resp.type, WebSocketResponse::kJson);
  const std::string json = payloadStr(resp);
  EXPECT_NE(json.find("\"value\":\"(1, 2), (3, 4)\""), std::string::npos)
      << json;
}

// A PropertyTable (e.g. a layer's two-widths spacing table) is serialized as a
// grid the client draws as a table, not flattened to Property::toString()'s
// "<unknown>".
TEST_F(SelectHandlerTest, InspectSerializesPropertyTable)
{
  web::PropertyTable table(/*rows=*/2, /*columns=*/2);
  table.setColumnHeader(0, "0 \xC2\xB5m");
  table.setColumnHeader(1, "0.2 \xC2\xB5m\nPRL 0.1 \xC2\xB5m");
  table.setRowHeader(0, "0 \xC2\xB5m");
  table.setRowHeader(1, "0.2 \xC2\xB5m\nPRL 0.1 \xC2\xB5m");
  table.setData(0, 0, "0.065 \xC2\xB5m");
  table.setData(0, 1, "0.1 \xC2\xB5m");
  table.setData(1, 0, "0.1 \xC2\xB5m");
  table.setData(1, 1, "0.2 \xC2\xB5m");
  fake_current_.properties
      = {{.name = "Two width spacing rules", .value = table}};

  {
    std::scoped_lock<std::mutex> lock(state_.selectables_mutex);
    state_.selectables = {makeFakeSelected(&fake_current_)};
  }

  WebSocketRequest req;
  req.id = 30;
  req.type = WebSocketRequest::kInspect;
  req.json = parseObj(R"({"select_id":0,"use_dbu":true})");

  const std::string json = payloadStr(handler_->handleInspect(req, state_));
  EXPECT_EQ(json.find("<unknown>"), std::string::npos) << json;
  EXPECT_NE(json.find("\"table\""), std::string::npos) << json;
  EXPECT_NE(json.find("\"column_headers\""), std::string::npos) << json;
  EXPECT_NE(json.find("\"row_headers\""), std::string::npos) << json;
  // Newlines inside a header survive as real newlines for the client to
  // render as separate lines.
  EXPECT_NE(json.find("0.2 \xC2\xB5m\\nPRL 0.1 \xC2\xB5m"), std::string::npos)
      << json;
  EXPECT_NE(json.find("[[\"0.065 \xC2\xB5m\",\"0.1 \xC2\xB5m\"],"
                      "[\"0.1 \xC2\xB5m\",\"0.2 \xC2\xB5m\"]]"),
            std::string::npos)
      << json;
}

// An unkeyed list value (a layer's width table) becomes numbered children,
// mirroring the Qt inspector's indexed list rows.
TEST_F(SelectHandlerTest, InspectSerializesValueList)
{
  const std::vector<std::any> widths
      = {std::string("0.018 \xC2\xB5m"), std::string("0.09 \xC2\xB5m")};
  fake_current_.properties = {{.name = "Width table", .value = widths}};

  {
    std::scoped_lock<std::mutex> lock(state_.selectables_mutex);
    state_.selectables = {makeFakeSelected(&fake_current_)};
  }

  WebSocketRequest req;
  req.id = 31;
  req.type = WebSocketRequest::kInspect;
  req.json = parseObj(R"({"select_id":0,"use_dbu":true})");

  const std::string json = payloadStr(handler_->handleInspect(req, state_));
  EXPECT_EQ(json.find("<unknown>"), std::string::npos) << json;
  EXPECT_NE(json.find("\"children\":[{\"name\":\"1\","
                      "\"value\":\"0.018 \xC2\xB5m\"},"
                      "{\"name\":\"2\",\"value\":\"0.09 \xC2\xB5m\"}]"),
            std::string::npos)
      << json;
}

// A set lists only its non-empty selections.
TEST_F(SelectHandlerTest, InspectSkipsEmptySelectionsInASet)
{
  const web::SelectionSet selections
      = {web::Selected(), makeFakeSelected(&fake_previous_)};
  fake_current_.properties = {{.name = "Objects", .value = selections}};

  {
    std::scoped_lock<std::mutex> lock(state_.selectables_mutex);
    state_.selectables = {makeFakeSelected(&fake_current_)};
  }

  WebSocketRequest req;
  req.id = 32;
  req.type = WebSocketRequest::kInspect;
  req.json = parseObj(R"({"select_id":0})");

  const auto root = parseObj(payloadStr(handler_->handleInspect(req, state_)));
  const auto& props = root.at("properties").as_array();
  const auto objects = std::ranges::find_if(props, [](const auto& p) {
    return p.as_object().at("name").as_string() == "Objects";
  });
  ASSERT_NE(objects, props.end()) << boost::json::serialize(root);
  const auto& children = objects->as_object().at("children").as_array();
  ASSERT_EQ(children.size(), 1U) << boost::json::serialize(root);
  EXPECT_EQ(children[0].as_object().at("name").as_string(), "previous");
}

//------------------------------------------------------------------------------
// Focus nets tests
//------------------------------------------------------------------------------

TEST_F(SelectHandlerTest, FocusNetAddValid)
{
  // Create a net in the block
  odb::dbNet::create(block_, "clk");

  WebSocketRequest req;
  req.id = 20;
  req.type = WebSocketRequest::kSetFocusNets;
  req.json = parseObj(R"({"action":"add","net_name":"clk"})");

  auto resp = handler_->handleSetFocusNets(req, state_);
  EXPECT_EQ(resp.id, 20u);
  EXPECT_EQ(resp.type, WebSocketResponse::kJson);

  std::string json = payloadStr(resp);
  EXPECT_NE(json.find("\"ok\":1"), std::string::npos);
  EXPECT_NE(json.find("\"count\":1"), std::string::npos);

  std::scoped_lock<std::mutex> lock(state_.focus_nets_mutex);
  EXPECT_EQ(state_.focus_net_names.size(), 1u);
}

TEST_F(SelectHandlerTest, FocusNetAddInvalidNetReturnsZeroCount)
{
  WebSocketRequest req;
  req.id = 21;
  req.type = WebSocketRequest::kSetFocusNets;
  req.json = parseObj(R"({"action":"add","net_name":"nonexistent_net"})");

  auto resp = handler_->handleSetFocusNets(req, state_);
  EXPECT_EQ(resp.type, WebSocketResponse::kJson);

  std::string json = payloadStr(resp);
  EXPECT_NE(json.find("\"count\":0"), std::string::npos);

  std::scoped_lock<std::mutex> lock(state_.focus_nets_mutex);
  EXPECT_TRUE(state_.focus_net_names.empty());
}

TEST_F(SelectHandlerTest, FocusNetRemove)
{
  odb::dbNet* net = odb::dbNet::create(block_, "data");

  // Add first
  {
    std::scoped_lock<std::mutex> lock(state_.focus_nets_mutex);
    state_.focus_net_names.insert(net->getName());
  }

  WebSocketRequest req;
  req.id = 22;
  req.type = WebSocketRequest::kSetFocusNets;
  req.json = parseObj(R"({"action":"remove","net_name":"data"})");

  auto resp = handler_->handleSetFocusNets(req, state_);
  EXPECT_EQ(resp.type, WebSocketResponse::kJson);

  std::string json = payloadStr(resp);
  EXPECT_NE(json.find("\"count\":0"), std::string::npos);

  std::scoped_lock<std::mutex> lock(state_.focus_nets_mutex);
  EXPECT_TRUE(state_.focus_net_names.empty());
}

// The client can still drop a focus on a net that has been destroyed.
TEST_F(SelectHandlerTest, FocusNetRemovesANetThatNoLongerExists)
{
  odb::dbNet* net = odb::dbNet::create(block_, "data");
  WebSocketRequest req;
  req.id = 22;
  req.type = WebSocketRequest::kSetFocusNets;
  req.json = parseObj(R"({"action":"add","net_name":"data"})");
  EXPECT_NE(payloadStr(handler_->handleSetFocusNets(req, state_))
                .find(R"("count":1)"),
            std::string::npos);

  odb::dbNet::destroy(net);
  req.json = parseObj(R"({"action":"remove","net_name":"data"})");
  EXPECT_NE(payloadStr(handler_->handleSetFocusNets(req, state_))
                .find(R"("count":0)"),
            std::string::npos);
}

// A name cut short by a NUL finds a net, but is not that net's name.
TEST_F(SelectHandlerTest, RouteGuidesTakeOnlyAnExactNetName)
{
  odb::dbNet::create(block_, "clk");
  WebSocketRequest req;
  req.id = 22;
  req.type = WebSocketRequest::kSetRouteGuides;
  req.json = parseObj(R"({"action":"add","net_name":"clk\u0000x"})");
  EXPECT_NE(payloadStr(handler_->handleSetRouteGuides(req, state_))
                .find(R"("count":0)"),
            std::string::npos);

  req.json = parseObj(R"({"action":"add","net_name":"clk"})");
  EXPECT_NE(payloadStr(handler_->handleSetRouteGuides(req, state_))
                .find(R"("count":1)"),
            std::string::npos);
}

TEST_F(SelectHandlerTest, FocusNetClear)
{
  odb::dbNet* n1 = odb::dbNet::create(block_, "net1");
  odb::dbNet* n2 = odb::dbNet::create(block_, "net2");

  {
    std::scoped_lock<std::mutex> lock(state_.focus_nets_mutex);
    state_.focus_net_names.insert(n1->getName());
    state_.focus_net_names.insert(n2->getName());
  }

  WebSocketRequest req;
  req.id = 23;
  req.type = WebSocketRequest::kSetFocusNets;
  req.json = parseObj(R"({"action":"clear","net_name":""})");

  auto resp = handler_->handleSetFocusNets(req, state_);
  EXPECT_EQ(resp.type, WebSocketResponse::kJson);

  std::string json = payloadStr(resp);
  EXPECT_NE(json.find("\"count\":0"), std::string::npos);

  std::scoped_lock<std::mutex> lock(state_.focus_nets_mutex);
  EXPECT_TRUE(state_.focus_net_names.empty());
}

TEST_F(SelectHandlerTest, FocusNetAddMultiple)
{
  odb::dbNet::create(block_, "clk");
  odb::dbNet::create(block_, "reset");

  WebSocketRequest req1;
  req1.id = 24;
  req1.type = WebSocketRequest::kSetFocusNets;
  req1.json = parseObj(R"({"action":"add","net_name":"clk"})");
  handler_->handleSetFocusNets(req1, state_);

  WebSocketRequest req2;
  req2.id = 25;
  req2.type = WebSocketRequest::kSetFocusNets;
  req2.json = parseObj(R"({"action":"add","net_name":"reset"})");
  auto resp = handler_->handleSetFocusNets(req2, state_);

  std::string json = payloadStr(resp);
  EXPECT_NE(json.find("\"count\":2"), std::string::npos);

  std::scoped_lock<std::mutex> lock(state_.focus_nets_mutex);
  EXPECT_EQ(state_.focus_net_names.size(), 2u);
}

TEST_F(SelectHandlerTest, FocusNetAddDuplicateNoop)
{
  odb::dbNet::create(block_, "clk");

  WebSocketRequest req;
  req.id = 26;
  req.type = WebSocketRequest::kSetFocusNets;
  req.json = parseObj(R"({"action":"add","net_name":"clk"})");

  handler_->handleSetFocusNets(req, state_);
  auto resp = handler_->handleSetFocusNets(req, state_);

  std::string json = payloadStr(resp);
  EXPECT_NE(json.find("\"count\":1"), std::string::npos);
}

TEST_F(SelectHandlerTest, TileHandlerSnapshotsFocusNets)
{
  // Verify that TileHandler passes focus net state through to tiles.
  odb::dbNet* net = odb::dbNet::create(block_, "focused_net");
  {
    std::scoped_lock<std::mutex> lock(state_.focus_nets_mutex);
    state_.focus_net_names.insert(net->getName());
  }

  auto tile_handler = std::make_unique<TileHandler>(gen_);
  WebSocketRequest req;
  req.id = 27;
  req.type = WebSocketRequest::kTile;
  req.json
      = parseObj(R"({"layer":"metal1","z":0,"x":0,"y":0,"visible_layers":[]})");

  // Should not crash and should return valid PNG
  auto resp = tile_handler->handleTile(req, state_);
  EXPECT_EQ(resp.type, WebSocketResponse::kPng);  // PNG
  EXPECT_FALSE(resp.payload.empty());
}

//------------------------------------------------------------------------------
// Multi-selection tests
//------------------------------------------------------------------------------

// Helper: populate selection_set with two fake objects and point the
// iterator at whichever position (0 = begin, 1 = second).
// Because SelectionSet is std::set, iteration order is by operator<
// (FakeDescriptor::lessThan compares pointer addresses).
void populateSelectionSet(SessionState& st,
                          const web::Selected& a,
                          const web::Selected& b,
                          int itr_pos)
{
  std::scoped_lock<std::mutex> lock(st.selection_mutex);
  st.selection_set.insert(a);
  st.selection_set.insert(b);
  st.selection_itr = st.selection_set.begin();
  if (itr_pos > 0) {
    std::advance(st.selection_itr, itr_pos);
  }
  st.current_inspected = *st.selection_itr;
}

// Verify that a select response always includes selection metadata.
TEST_F(SelectHandlerTest, SelectResponseIncludesSelectionMetadata)
{
  WebSocketRequest req;
  req.id = 30;
  req.type = WebSocketRequest::kSelect;
  req.json
      = parseObj(R"({"dbu_x":1000,"dbu_y":1000,"zoom":0,"visible_layers":[]})");

  auto resp = handler_->handleSelect(req, state_);
  EXPECT_EQ(resp.type, WebSocketResponse::kJson);

  const std::string json = payloadStr(resp);
  EXPECT_NE(json.find("\"selection_count\""), std::string::npos);
  EXPECT_NE(json.find("\"selection_index\""), std::string::npos);
}

TEST_F(SelectHandlerTest, SelectEmptyAreaClearsSelectionSet)
{
  // Pre-populate selection set
  {
    std::scoped_lock<std::mutex> lock(state_.selection_mutex);
    state_.selection_set.insert(makeFakeSelected(&fake_current_));
    state_.selection_itr = state_.selection_set.begin();
  }

  WebSocketRequest req;
  req.id = 31;
  req.type = WebSocketRequest::kSelect;
  req.json = parseObj(
      R"({"dbu_x":99000,"dbu_y":99000,"zoom":10,"visible_layers":[]})");

  auto resp = handler_->handleSelect(req, state_);
  EXPECT_EQ(resp.type, WebSocketResponse::kJson);

  const std::string json = payloadStr(resp);
  EXPECT_NE(json.find("\"selection_count\":0"), std::string::npos);

  std::scoped_lock<std::mutex> lock(state_.selection_mutex);
  EXPECT_TRUE(state_.selection_set.empty());
}

// Normal click (no add_to_selection) clears any pre-existing selection set.
TEST_F(SelectHandlerTest, SelectNormalClickClearsPreviousSelectionSet)
{
  populateSelectionSet(state_,
                       makeFakeSelected(&fake_current_),
                       makeFakeSelected(&fake_previous_),
                       1);

  // Normal click at empty area should clear the set
  WebSocketRequest req;
  req.id = 32;
  req.type = WebSocketRequest::kSelect;
  req.json = parseObj(
      R"({"dbu_x":99000,"dbu_y":99000,"zoom":10,"visible_layers":[]})");

  handler_->handleSelect(req, state_);

  std::scoped_lock<std::mutex> lock(state_.selection_mutex);
  EXPECT_TRUE(state_.selection_set.empty());
}

// Shift+click on empty space should preserve the existing selection set.
TEST_F(SelectHandlerTest, AddToSelectionEmptyHitPreservesSet)
{
  {
    std::scoped_lock<std::mutex> lock(state_.selection_mutex);
    state_.selection_set.insert(makeFakeSelected(&fake_current_));
    state_.selection_itr = state_.selection_set.begin();
  }

  WebSocketRequest req;
  req.id = 33;
  req.type = WebSocketRequest::kSelect;
  req.json = parseObj(
      R"({"dbu_x":99000,"dbu_y":99000,"zoom":10,"visible_layers":[],"add_to_selection":true})");

  handler_->handleSelect(req, state_);

  std::scoped_lock<std::mutex> lock(state_.selection_mutex);
  EXPECT_EQ(state_.selection_set.size(), 1u);
}

// Verify SelectionSet deduplicates (std::set property).
TEST_F(SelectHandlerTest, SelectionSetDeduplicates)
{
  const auto sel = makeFakeSelected(&fake_current_);
  {
    std::scoped_lock<std::mutex> lock(state_.selection_mutex);
    state_.selection_set.insert(sel);
    state_.selection_set.insert(sel);  // duplicate
  }
  EXPECT_EQ(state_.selection_set.size(), 1u);
}

TEST_F(SelectHandlerTest, SelectNextCyclesForward)
{
  populateSelectionSet(state_,
                       makeFakeSelected(&fake_current_),
                       makeFakeSelected(&fake_previous_),
                       0);

  WebSocketRequest req;
  req.id = 37;
  req.type = WebSocketRequest::kSelectNext;

  auto resp = handler_->handleSelectNext(req, state_);
  EXPECT_EQ(resp.type, WebSocketResponse::kJson);

  const std::string json = payloadStr(resp);
  EXPECT_NE(json.find("\"selection_count\":2"), std::string::npos);
  EXPECT_NE(json.find("\"selection_index\":1"), std::string::npos);

  std::scoped_lock<std::mutex> lock(state_.selection_mutex);
  auto expected = std::next(state_.selection_set.begin());
  EXPECT_EQ(state_.selection_itr, expected);
}

TEST_F(SelectHandlerTest, SelectNextWrapsAround)
{
  populateSelectionSet(state_,
                       makeFakeSelected(&fake_current_),
                       makeFakeSelected(&fake_previous_),
                       1);  // at the end

  WebSocketRequest req;
  req.id = 38;
  req.type = WebSocketRequest::kSelectNext;

  auto resp = handler_->handleSelectNext(req, state_);
  const std::string json = payloadStr(resp);
  EXPECT_NE(json.find("\"selection_index\":0"), std::string::npos);

  std::scoped_lock<std::mutex> lock(state_.selection_mutex);
  EXPECT_EQ(state_.selection_itr, state_.selection_set.begin());
}

TEST_F(SelectHandlerTest, SelectPrevCyclesBackward)
{
  populateSelectionSet(state_,
                       makeFakeSelected(&fake_current_),
                       makeFakeSelected(&fake_previous_),
                       1);

  WebSocketRequest req;
  req.id = 39;
  req.type = WebSocketRequest::kSelectPrev;

  auto resp = handler_->handleSelectPrev(req, state_);
  const std::string json = payloadStr(resp);
  EXPECT_NE(json.find("\"selection_index\":0"), std::string::npos);

  std::scoped_lock<std::mutex> lock(state_.selection_mutex);
  EXPECT_EQ(state_.selection_itr, state_.selection_set.begin());
}

TEST_F(SelectHandlerTest, SelectPrevWrapsAround)
{
  populateSelectionSet(state_,
                       makeFakeSelected(&fake_current_),
                       makeFakeSelected(&fake_previous_),
                       0);  // at the start

  WebSocketRequest req;
  req.id = 40;
  req.type = WebSocketRequest::kSelectPrev;

  auto resp = handler_->handleSelectPrev(req, state_);
  const std::string json = payloadStr(resp);
  EXPECT_NE(json.find("\"selection_index\":1"), std::string::npos);

  std::scoped_lock<std::mutex> lock(state_.selection_mutex);
  EXPECT_EQ(state_.selection_itr, std::next(state_.selection_set.begin()));
}

TEST_F(SelectHandlerTest, SelectNextEmptySetReturnsError)
{
  WebSocketRequest req;
  req.id = 41;
  req.type = WebSocketRequest::kSelectNext;

  auto resp = handler_->handleSelectNext(req, state_);
  EXPECT_EQ(resp.type, WebSocketResponse::kJson);

  const std::string json = payloadStr(resp);
  EXPECT_NE(json.find("\"selection_count\":0"), std::string::npos);
  EXPECT_NE(json.find("\"error\""), std::string::npos);
}

TEST_F(SelectHandlerTest, SelectNextClearsNavigationHistory)
{
  populateSelectionSet(state_,
                       makeFakeSelected(&fake_current_),
                       makeFakeSelected(&fake_previous_),
                       0);
  {
    std::scoped_lock<std::mutex> lock(state_.selection_mutex);
    state_.navigation_history.push_back(
        {.sel = makeFakeSelected(&fake_previous_), .xfm = {}});
  }

  WebSocketRequest req;
  req.id = 42;
  req.type = WebSocketRequest::kSelectNext;

  handler_->handleSelectNext(req, state_);

  std::scoped_lock<std::mutex> lock(state_.selection_mutex);
  EXPECT_TRUE(state_.navigation_history.empty());
}

//------------------------------------------------------------------------------
// select_layer tests
//
// Backs the Display Control panel's click-to-select, mirroring the Qt GUI's
// DisplayControls::displayItemSelected.  These exercise layer resolution and
// the selection-state replacement; the inspect payload's contents come from
// DbTechLayerDescriptor, which this binary does not register (see
// FakeDescriptor above), so a resolved layer is asserted via the response
// being kJson rather than the not-found kError.
//------------------------------------------------------------------------------

TEST_F(SelectHandlerTest, SelectLayerResolvesLayerByName)
{
  ASSERT_NE(getDb()->getTech()->findLayer("metal1"), nullptr);

  WebSocketRequest req;
  req.id = 50;
  req.type = WebSocketRequest::kSelectLayer;
  req.json = parseObj(R"({"layer":"metal1"})");

  auto resp = handler_->handleSelectLayer(req, state_);
  EXPECT_EQ(resp.id, 50u);
  EXPECT_EQ(resp.type, WebSocketResponse::kJson) << payloadStr(resp);

  const std::string json = payloadStr(resp);
  EXPECT_NE(json.find("\"selection_count\""), std::string::npos) << json;
  EXPECT_NE(json.find("\"selection_index\""), std::string::npos) << json;
}

TEST_F(SelectHandlerTest, SelectLayerUnknownNameReturnsError)
{
  WebSocketRequest req;
  req.id = 51;
  req.type = WebSocketRequest::kSelectLayer;
  req.json = parseObj(R"({"layer":"no_such_layer"})");

  auto resp = handler_->handleSelectLayer(req, state_);
  EXPECT_EQ(resp.type, WebSocketResponse::kError);
  EXPECT_NE(payloadStr(resp).find("Layer not found: no_such_layer"),
            std::string::npos)
      << payloadStr(resp);
}

TEST_F(SelectHandlerTest, SelectLayerMissingFieldReturnsError)
{
  WebSocketRequest req;
  req.id = 52;
  req.type = WebSocketRequest::kSelectLayer;
  req.json = parseObj(R"({"use_dbu":true})");

  auto resp = handler_->handleSelectLayer(req, state_);
  EXPECT_EQ(resp.type, WebSocketResponse::kError);
  EXPECT_NE(payloadStr(resp).find("server error"), std::string::npos);
}

// A chiplet path that matches no ChipletNode falls back to the design's
// default tech rather than failing, so a stale path in the frontend (e.g.
// after the hierarchy changed) still resolves the layer.
TEST_F(SelectHandlerTest, SelectLayerUnknownChipletFallsBackToDefaultTech)
{
  WebSocketRequest req;
  req.id = 53;
  req.type = WebSocketRequest::kSelectLayer;
  req.json = parseObj(R"({"layer":"metal1","chiplet":"top/nonexistent"})");

  auto resp = handler_->handleSelectLayer(req, state_);
  EXPECT_EQ(resp.type, WebSocketResponse::kJson) << payloadStr(resp);
}

// Selecting a layer is a plain (non-shift) selection: it replaces whatever
// was selected before and drops the hover/timing overlays, so the canvas
// does not keep painting the previous object's highlight.
TEST_F(SelectHandlerTest, SelectLayerReplacesPreviousSelection)
{
  populateSelectionSet(state_,
                       makeFakeSelected(&fake_current_),
                       makeFakeSelected(&fake_previous_),
                       0);
  {
    std::scoped_lock<std::mutex> lock(state_.selection_mutex);
    state_.hover_rects.emplace_back(0, 0, 10, 10);
    state_.timing_rects.push_back({
        .rect = odb::Rect(0, 0, 10, 10),
        .color = {.r = 255, .g = 0, .b = 0, .a = 255},
        .layer = "",
    });
    state_.highlight_rects.emplace_back(0, 0, 10, 10);
    state_.navigation_history.push_back(
        {.sel = makeFakeSelected(&fake_previous_), .xfm = {}});
  }

  WebSocketRequest req;
  req.id = 54;
  req.type = WebSocketRequest::kSelectLayer;
  req.json = parseObj(R"({"layer":"metal1"})");

  auto resp = handler_->handleSelectLayer(req, state_);
  ASSERT_EQ(resp.type, WebSocketResponse::kJson) << payloadStr(resp);

  std::scoped_lock<std::mutex> lock(state_.selection_mutex);
  EXPECT_TRUE(state_.hover_rects.empty());
  EXPECT_TRUE(state_.timing_rects.empty());
  EXPECT_TRUE(state_.navigation_history.empty());
  // A tech layer has no geometry of its own, so the previous object's
  // highlight must be gone rather than replaced.
  EXPECT_TRUE(state_.highlight_rects.empty());
  EXPECT_EQ(state_.selection_set.count(makeFakeSelected(&fake_current_)), 0u);
}

// An error path must not leave the session half-updated: the layer lookup
// throws before any state is touched.
TEST_F(SelectHandlerTest, SelectLayerErrorKeepsPreviousSelection)
{
  populateSelectionSet(state_,
                       makeFakeSelected(&fake_current_),
                       makeFakeSelected(&fake_previous_),
                       0);

  WebSocketRequest req;
  req.id = 55;
  req.type = WebSocketRequest::kSelectLayer;
  req.json = parseObj(R"({"layer":"no_such_layer"})");

  auto resp = handler_->handleSelectLayer(req, state_);
  ASSERT_EQ(resp.type, WebSocketResponse::kError);

  std::scoped_lock<std::mutex> lock(state_.selection_mutex);
  EXPECT_EQ(state_.selection_set.size(), 2u);
}

TEST_F(SelectHandlerTest, InspectResponseIncludesSelectionMetadata)
{
  populateSelectionSet(state_,
                       makeFakeSelected(&fake_current_),
                       makeFakeSelected(&fake_previous_),
                       0);
  {
    std::scoped_lock<std::mutex> lock(state_.selectables_mutex);
    state_.selectables = {makeFakeSelected(&fake_previous_)};
  }

  WebSocketRequest req;
  req.id = 43;
  req.type = WebSocketRequest::kInspect;
  req.json = parseObj(R"({"select_id":0})");

  auto resp = handler_->handleInspect(req, state_);
  const std::string json = payloadStr(resp);
  EXPECT_NE(json.find("\"selection_count\":2"), std::string::npos);
  EXPECT_NE(json.find("\"selection_index\":1"), std::string::npos);
}

TEST_F(SelectHandlerTest, InspectBackResponseIncludesSelectionMetadata)
{
  populateSelectionSet(state_,
                       makeFakeSelected(&fake_current_),
                       makeFakeSelected(&fake_previous_),
                       1);
  {
    std::scoped_lock<std::mutex> lock(state_.selection_mutex);
    state_.navigation_history.push_back(
        {.sel = makeFakeSelected(&fake_current_), .xfm = {}});
  }

  WebSocketRequest req;
  req.id = 44;
  req.type = WebSocketRequest::kInspectBack;

  auto resp = handler_->handleInspectBack(req, state_);
  const std::string json = payloadStr(resp);
  EXPECT_NE(json.find("\"selection_count\":2"), std::string::npos);
}

TEST_F(SelectHandlerTest, SelectNextRestoresSelectionSetHighlights)
{
  const auto sel_a = makeFakeSelected(&fake_current_);
  const auto sel_b = makeFakeSelected(&fake_previous_);

  populateSelectionSet(state_, sel_a, sel_b, 0);

  const odb::Rect stale_rect(9999, 9999, 10000, 10000);
  {
    std::scoped_lock<std::mutex> lock(state_.selection_mutex);
    state_.highlight_rects = {stale_rect};
    state_.highlight_polys.clear();
  }

  WebSocketRequest req;
  req.id = 50;
  req.type = WebSocketRequest::kSelectNext;
  handler_->handleSelectNext(req, state_);

  std::scoped_lock<std::mutex> lock(state_.selection_mutex);
  EXPECT_EQ(state_.highlight_rects.size(), 2u);
  bool found_current = false;
  bool found_previous = false;
  for (const auto& r : state_.highlight_rects) {
    EXPECT_FALSE(r == stale_rect);
    found_current |= r == fake_current_.bbox;
    found_previous |= r == fake_previous_.bbox;
  }
  EXPECT_TRUE(found_current);
  EXPECT_TRUE(found_previous);
}

//------------------------------------------------------------------------------
// Find (name/glob search) tests.  The gui descriptors are not registered in
// this unit context, so makeSelected() yields empty Selecteds and inserting
// more than one into the SelectionSet would dereference a null descriptor in
// the comparator.  We therefore assert the match `count` for patterns matching
// at most one object — enough to exercise the glob (*, ?), exact-match and
// case-folding logic plus the error path.  Multi-match selection and the
// sel_has_inst/sel_has_net flags are covered by the WebSocket end-to-end tests.
//------------------------------------------------------------------------------

class FindHandlerTest : public tst::Nangate45Fixture
{
 protected:
  void SetUp() override
  {
    block_->setDieArea(odb::Rect(0, 0, 100000, 100000));
    gen_ = std::make_shared<TileGenerator>(
        getDb(), /*sta=*/nullptr, getLogger());
    tcl_eval_ = std::make_shared<TclEvaluator>(/*interp=*/nullptr, getLogger());
    handler_ = std::make_unique<SelectHandler>(gen_, tcl_eval_);
  }

  void placeInst(const char* master_name, const char* inst_name, int x, int y)
  {
    odb::dbMaster* master = lib_->findMaster(master_name);
    ASSERT_NE(master, nullptr) << master_name;
    odb::dbInst* inst = odb::dbInst::create(block_, master, inst_name);
    inst->setLocation(x, y);
    inst->setPlacementStatus(odb::dbPlacementStatus::PLACED);
  }

  void runFind(const std::string& obj_type,
               const std::string& pattern,
               bool match_case = false)
  {
    WebSocketRequest req;
    req.id = 1;
    req.type = WebSocketRequest::kFind;
    boost::json::object json;
    json["obj_type"] = obj_type;
    json["pattern"] = pattern;
    json["match_case"] = match_case;
    req.json = std::move(json);
    last_resp_ = handler_->handleFind(req, state_);
  }

  // Pattern-matching assertions only.  Drops the previous find's selection
  // first: a find ADDS to the selection (Qt parity), and two of this
  // fixture's null-descriptor Selecteds cannot be ordered against each other
  // -- Selected::operator< dereferences the descriptor once the payload types
  // match.  Accumulation is covered by FindAddsToTheExistingSelection, which
  // pre-seeds a differently-typed payload so the comparison stays safe.
  int64_t findCount(const std::string& obj_type,
                    const std::string& pattern,
                    bool match_case = false)
  {
    {
      std::scoped_lock<std::mutex> lock(state_.selection_mutex);
      state_.selection_set.clear();
      state_.selection_itr = state_.selection_set.end();
    }
    runFind(obj_type, pattern, match_case);
    return parseObj(payloadStr(last_resp_)).at("count").as_int64();
  }

  web::Selected makeFakeSelected(FakeInspectable* object)
  {
    return web::Selected(object, &fake_descriptor_);
  }

  std::shared_ptr<TileGenerator> gen_;
  std::shared_ptr<TclEvaluator> tcl_eval_;
  std::unique_ptr<SelectHandler> handler_;
  SessionState state_;
  WebSocketResponse last_resp_;
  FakeDescriptor fake_descriptor_;
  FakeInspectable fake_preselected_{
      .name = "preselected",
      .type = "FakePreselected",
      .bbox = {0, 0, 10, 10},
      .properties = {},
  };
};

TEST_F(FindHandlerTest, InstGlobExactAndNoMatch)
{
  placeInst("BUF_X16", "u_buf0", 0, 0);
  placeInst("BUF_X16", "reg_a", 1000, 0);

  EXPECT_EQ(findCount("inst", "u_*"), 1);     // glob '*'
  EXPECT_EQ(findCount("inst", "u_bu?0"), 1);  // glob '?'
  EXPECT_EQ(findCount("inst", "u_buf0"), 1);  // exact
  EXPECT_EQ(findCount("inst", "zzz*"), 0);    // no match
}

TEST_F(FindHandlerTest, RespectsMatchCase)
{
  placeInst("BUF_X16", "MixedCase", 0, 0);

  EXPECT_EQ(findCount("inst", "mixedcase", /*match_case=*/false), 1);
  EXPECT_EQ(findCount("inst", "mixedcase", /*match_case=*/true), 0);
}

TEST_F(FindHandlerTest, NetByName)
{
  odb::dbNet::create(block_, "clk");

  EXPECT_EQ(findCount("net", "cl*"), 1);
  EXPECT_EQ(findCount("net", "nope"), 0);
}

TEST_F(FindHandlerTest, UnknownTypeReturnsError)
{
  runFind("bogus", "*");
  EXPECT_EQ(last_resp_.type, WebSocketResponse::kError);
}

// Qt parity: Gui::select() passes its matches to MainWindow::addSelected, so
// a search must not discard a selection the user already had.
//
// The pre-existing entry is FakeDescriptor-backed on purpose.  Its payload
// type (FakeInspectable*) differs from the one an unregistered dbInst
// descriptor yields, and Selected::operator< compares differing payload types
// by type_info alone -- so the set stays ordered without dereferencing the
// null descriptor that makes multi-match asserts impossible here (see the
// comment above this fixture).
TEST_F(FindHandlerTest, FindAddsToTheExistingSelection)
{
  placeInst("BUF_X16", "u_buf0", 0, 0);
  {
    std::scoped_lock<std::mutex> lock(state_.selection_mutex);
    state_.selection_set.insert(makeFakeSelected(&fake_preselected_));
  }

  runFind("inst", "u_buf0");

  const auto root = parseObj(payloadStr(last_resp_));
  EXPECT_EQ(root.at("count").as_int64(), 1);
  // 2, not 1: the found instance joined the pre-existing selection.
  EXPECT_EQ(root.at("selection_count").as_int64(), 2);
  std::scoped_lock<std::mutex> lock(state_.selection_mutex);
  EXPECT_TRUE(
      state_.selection_set.contains(makeFakeSelected(&fake_preselected_)))
      << "the pre-existing selection must survive a find";
}

// Unless a destroy has made it stale: a find adds to the selection and
// highlights all of it, so the stale part has to go first.
TEST_F(FindHandlerTest, FindDropsAStaleSelection)
{
  placeInst("BUF_X16", "u_buf0", 0, 0);
  {
    std::scoped_lock<std::mutex> lock(state_.selection_mutex);
    state_.selection_set.insert(makeFakeSelected(&fake_preselected_));
  }
  state_.selection_stale = true;

  runFind("inst", "u_buf0");

  const auto root = parseObj(payloadStr(last_resp_));
  EXPECT_EQ(root.at("selection_count").as_int64(), 1);
  EXPECT_FALSE(state_.selection_stale.load());
  std::scoped_lock<std::mutex> lock(state_.selection_mutex);
  EXPECT_FALSE(
      state_.selection_set.contains(makeFakeSelected(&fake_preselected_)));
}

// The real port and net descriptors, so a find reaches the inspector payload
// as it does in the viewer.
class FindPortTest : public FindHandlerTest
{
 protected:
  void SetUp() override
  {
    FindHandlerTest::SetUp();
    auto* const registry = web::DescriptorRegistry::instance();
    registry->registerDescriptor<odb::dbBTerm*>(
        new web::DbBTermDescriptor(getDb()));
    registry->registerDescriptor<odb::dbNet*>(new web::DbNetDescriptor(
        getDb(), getSta(), no_nets_, no_nets_, no_nets_));
  }

  void TearDown() override
  {
    auto* const registry = web::DescriptorRegistry::instance();
    registry->unregisterDescriptor<odb::dbBTerm*>();
    registry->unregisterDescriptor<odb::dbNet*>();
    FindHandlerTest::TearDown();
  }

  const odb::PtrSet<odb::dbNet> no_nets_;
};

// A port inspects with its net as a link, and with "<none>" once
// disconnect_pin leaves it without one.
TEST_F(FindPortTest, UnconnectedPortHasNoNet)
{
  odb::dbBTerm* const port = makeBTerm(block_, "open");
  const auto net_property = [&] {
    runFind("port", "open");
    EXPECT_EQ(last_resp_.type, WebSocketResponse::kJson);
    const auto root = parseObj(payloadStr(last_resp_));
    EXPECT_EQ(root.at("count").as_int64(), 1);
    for (const auto& prop : root.at("properties").as_array()) {
      if (prop.as_object().at("name").as_string() == "Net") {
        return prop.as_object();
      }
    }
    ADD_FAILURE() << "no Net property";
    return boost::json::object{};
  };

  const auto connected = net_property();
  EXPECT_EQ(connected.at("value").as_string(), "open");
  EXPECT_TRUE(connected.contains("value_select_id"));

  port->disconnect();
  const auto open = net_property();
  EXPECT_EQ(open.at("value").as_string(), "<none>");
  EXPECT_FALSE(open.contains("value_select_id"));
}

// set_property tests (descriptor editors)
//------------------------------------------------------------------------------

// FakeDescriptor with descriptor editors, mirroring the shapes found in
// dbDescriptors.cpp: a string editor (Name), a bool editor (Dont Touch),
// a number editor (Weight), an option-list editor (Orientation), and a
// string editor that exercises Property::convert_string (Location).
class EditableFakeDescriptor : public FakeDescriptor
{
 public:
  enum class EditMode
  {
    kAccept,
    kReject,
    kThrow,
  };
  EditMode edit_mode = EditMode::kAccept;
  mutable std::any last_value;
  mutable int edit_calls = 0;
  mutable int location_dbu = -1;
  mutable bool location_ok = false;

  Properties getProperties(const std::any& object) const override
  {
    auto* fake = std::any_cast<FakeInspectable*>(object);
    return {
        {.name = "Name", .value = fake->name},
        {.name = "Dont Touch", .value = false},
        {.name = "Weight", .value = 42},
        {.name = "Orientation", .value = std::string("R0")},
        {.name = "Location", .value = std::string("0")},
    };
  }

  // Action test hooks: "Jump" selects jump_target, "Refresh" keeps the
  // selection, "Explode" throws, "Delete" simulates an odb destroy by
  // raising *stale_flag (what the session's inDb*Destroy callback does),
  // "Insert Buffer" must be suppressed, and "deselect" is the reserved
  // lifecycle callback.
  FakeInspectable* jump_target = nullptr;
  std::atomic<bool>* stale_flag = nullptr;
  mutable int deselect_calls = 0;

  Actions getActions(const std::any& object) const override
  {
    Actions actions;
    actions.push_back({
        .name = std::string(web::Descriptor::kDeselectAction),
        .callback = [this]() -> web::Selected {
          ++deselect_calls;
          return {};
        },
    });
    actions.push_back({
        .name = "Jump",
        .callback = [this]() -> web::Selected {
          return web::Selected(jump_target, this);
        },
    });
    actions.push_back({
        .name = "Refresh",
        .callback = [this, object]() -> web::Selected {
          return web::Selected(object, this);
        },
    });
    actions.push_back({
        .name = "Explode",
        .callback = []() -> web::Selected {
          throw std::runtime_error("action exploded");
        },
    });
    actions.push_back({
        .name = "Insert Buffer",
        .callback = []() -> web::Selected { return {}; },
    });
    actions.push_back({
        .name = "Delete",
        .callback = [this]() -> web::Selected {
          if (stale_flag != nullptr) {
            *stale_flag = true;
          }
          return {};
        },
    });
    return actions;
  }

  Editors getEditors(const std::any& object) const override
  {
    auto* fake = std::any_cast<FakeInspectable*>(object);
    Editors editors;
    editors.emplace("Name", makeEditor([this, fake](const std::any& value) {
                      return commit(value, [&] {
                        fake->name = std::any_cast<std::string>(value);
                      });
                    }));
    editors.emplace("Dont Touch", makeEditor([this](const std::any& value) {
                      return commit(value);
                    }));
    editors.emplace("Weight", makeEditor([this](const std::any& value) {
                      return commit(value);
                    }));
    editors.emplace(
        "Orientation",
        makeEditor([this](const std::any& value) { return commit(value); },
                   {
                       {.name = "R0", .value = 0},
                       {.name = "R90", .value = 90},
                       {.name = "R180", .value = 180},
                   }));
    editors.emplace(
        "Location", makeEditor([this](const std::any& value) {
          return commit(value, [&] {
            location_dbu = web::Descriptor::Property::convert_string(
                std::any_cast<std::string>(value), &location_ok);
          });
        }));
    return editors;
  }

 private:
  bool commit(const std::any& value,
              const std::function<void()>& apply = nullptr) const
  {
    ++edit_calls;
    last_value = value;
    if (edit_mode == EditMode::kThrow) {
      throw std::runtime_error("edit exploded");
    }
    if (edit_mode == EditMode::kReject) {
      return false;
    }
    if (apply) {
      apply();
    }
    return true;
  }
};

class SetPropertyTest : public SelectHandlerTest
{
 protected:
  void SetUp() override
  {
    SelectHandlerTest::SetUp();
    handler_->setBroadcastFn(
        [this](const std::string& json) { broadcasts_.push_back(json); });
    editable_descriptor_.jump_target = &fake_previous_;
    editable_descriptor_.stale_flag = &state_.selection_stale;
    std::scoped_lock<std::mutex> lock(state_.selection_mutex);
    state_.current_inspected
        = web::Selected(&fake_current_, &editable_descriptor_);
  }

  boost::json::object setProperty(const std::string& request_json)
  {
    WebSocketRequest req;
    req.id = 77;
    req.type = WebSocketRequest::kSetProperty;
    req.json = parseObj(request_json);
    auto resp = handler_->handleSetProperty(req, state_);
    EXPECT_EQ(resp.type, WebSocketResponse::kJson) << payloadStr(resp);
    return parseObj(payloadStr(resp));
  }

  EditableFakeDescriptor editable_descriptor_;
  std::vector<std::string> broadcasts_;
};

TEST_F(SetPropertyTest, InspectPayloadCarriesEditors)
{
  WebSocketRequest req;
  req.id = 70;
  req.type = WebSocketRequest::kInspect;
  req.json = parseObj(R"({"select_id":-1})");
  auto root = parseObj(payloadStr(handler_->handleInspect(req, state_)));

  std::map<std::string, boost::json::object> by_name;
  for (const auto& p : root.at("properties").as_array()) {
    const auto& obj = p.as_object();
    by_name[std::string(obj.at("name").as_string())] = obj;
  }
  ASSERT_TRUE(by_name.count("Name"));
  EXPECT_TRUE(by_name["Name"].at("editable").as_bool());
  EXPECT_EQ(by_name["Name"].at("editor").as_object().at("type").as_string(),
            "string");
  EXPECT_EQ(
      by_name["Dont Touch"].at("editor").as_object().at("type").as_string(),
      "bool");
  EXPECT_EQ(by_name["Weight"].at("editor").as_object().at("type").as_string(),
            "number");
  const auto& orient = by_name["Orientation"].at("editor").as_object();
  EXPECT_EQ(orient.at("type").as_string(), "list");
  const auto& options = orient.at("options").as_array();
  ASSERT_EQ(options.size(), 3u);
  EXPECT_EQ(options[1].as_string(), "R90");
}

TEST_F(SetPropertyTest, StringEditAcceptedAndBroadcast)
{
  auto root = setProperty(R"({"name":"Name","value":"renamed"})");
  EXPECT_EQ(root.at("ok").as_int64(), 1);
  EXPECT_EQ(fake_current_.name, "renamed");
  // Payload is rebuilt after the edit, reflecting the new value.
  EXPECT_EQ(root.at("name").as_string(), "renamed");
  ASSERT_EQ(broadcasts_.size(), 1u);
  auto push = parseObj(broadcasts_[0]);
  EXPECT_EQ(push.at("type").as_string(), "refresh");
  // Edits can change the design bounds (and with them the tile
  // georeference); the push carries the current bounds so clients can
  // resync their coordinate transforms without an extra round-trip.
  ASSERT_TRUE(push.if_contains("bounds"));
  const auto expected = serializeBoundsResponse(*gen_, gen_->shapesReady());
  EXPECT_EQ(boost::json::serialize(push.at("bounds")),
            boost::json::serialize(expected.at("bounds")));
  // The framing rect travels with it: an edit moves both.
  ASSERT_TRUE(push.if_contains("fit_bounds"));
  EXPECT_EQ(boost::json::serialize(push.at("fit_bounds")),
            boost::json::serialize(expected.at("fit_bounds")));
}

// The bounds response carries two rects: `bounds` georeferences the tile grid
// and `fit_bounds` is what the client frames.  They differ by the pin-label
// margin, so the framing rect is always inside the georeference one.
TEST_F(SetPropertyTest, BoundsResponseCarriesTheFramingRect)
{
  const auto resp = serializeBoundsResponse(*gen_, true);
  ASSERT_TRUE(resp.if_contains("fit_bounds"));
  const auto& geo = resp.at("bounds").as_array();
  const auto& fit = resp.at("fit_bounds").as_array();
  // Wire order is [[yMin, xMin], [yMax, xMax]].
  EXPECT_GE(fit.at(0).as_array().at(0).as_int64(),
            geo.at(0).as_array().at(0).as_int64());
  EXPECT_GE(fit.at(0).as_array().at(1).as_int64(),
            geo.at(0).as_array().at(1).as_int64());
  EXPECT_LE(fit.at(1).as_array().at(0).as_int64(),
            geo.at(1).as_array().at(0).as_int64());
  EXPECT_LE(fit.at(1).as_array().at(1).as_int64(),
            geo.at(1).as_array().at(1).as_int64());
}

// Documents the dynamic-bounds behavior the client resync exists for:
// content added or moved outside the current block bbox changes the
// served bounds (block bbox + pin-label margin).
TEST_F(SetPropertyTest, BoundsFollowBlockBBoxChanges)
{
  const auto before = boost::json::serialize(
      serializeBoundsResponse(*gen_, true).at("bounds"));
  placeInst("BUF_X16", "far_away", -200000, -200000);
  const auto after = boost::json::serialize(
      serializeBoundsResponse(*gen_, true).at("bounds"));
  EXPECT_NE(before, after);
}

TEST_F(SetPropertyTest, RejectedEditReportsErrorWithoutBroadcast)
{
  editable_descriptor_.edit_mode = EditableFakeDescriptor::EditMode::kReject;
  auto root = setProperty(R"({"name":"Name","value":"renamed"})");
  EXPECT_EQ(root.at("ok").as_int64(), 0);
  EXPECT_NE(std::string(root.at("error").as_string()).find("rejected"),
            std::string::npos);
  EXPECT_EQ(fake_current_.name, "current");
  EXPECT_TRUE(broadcasts_.empty());
}

TEST_F(SetPropertyTest, ThrowingEditIsContained)
{
  editable_descriptor_.edit_mode = EditableFakeDescriptor::EditMode::kThrow;
  auto root = setProperty(R"({"name":"Name","value":"renamed"})");
  EXPECT_EQ(root.at("ok").as_int64(), 0);
  EXPECT_EQ(root.at("error").as_string(), "edit exploded");
  EXPECT_TRUE(broadcasts_.empty());
}

TEST_F(SetPropertyTest, ListEditCommitsOptionValueByIndex)
{
  auto root = setProperty(
      R"({"name":"Orientation","option_index":1,"option_name":"R90"})");
  EXPECT_EQ(root.at("ok").as_int64(), 1);
  // The callback must receive the option's exact std::any (int 90 here).
  EXPECT_EQ(std::any_cast<int>(editable_descriptor_.last_value), 90);
}

TEST_F(SetPropertyTest, ListEditRejectsBadIndexAndStaleName)
{
  auto root = setProperty(
      R"({"name":"Orientation","option_index":7,"option_name":"R270"})");
  EXPECT_EQ(root.at("ok").as_int64(), 0);
  EXPECT_NE(std::string(root.at("error").as_string()).find("option index"),
            std::string::npos);

  root = setProperty(
      R"({"name":"Orientation","option_index":1,"option_name":"R180"})");
  EXPECT_EQ(root.at("ok").as_int64(), 0);
  EXPECT_NE(std::string(root.at("error").as_string()).find("options changed"),
            std::string::npos);
  EXPECT_EQ(editable_descriptor_.edit_calls, 0);
}

TEST_F(SetPropertyTest, BoolAndNumberMarshalling)
{
  setProperty(R"({"name":"Dont Touch","value":true})");
  const bool* flag = std::any_cast<bool>(&editable_descriptor_.last_value);
  ASSERT_NE(flag, nullptr) << "a bool editor must be handed a bool";
  EXPECT_TRUE(*flag);

  // JSON integers arrive at the callback as double (Qt delegate parity).
  setProperty(R"({"name":"Weight","value":5})");
  const double* weight
      = std::any_cast<double>(&editable_descriptor_.last_value);
  ASSERT_NE(weight, nullptr) << "a number editor must be handed a double";
  EXPECT_DOUBLE_EQ(*weight, 5.0);
}

TEST_F(SetPropertyTest, UnknownPropertyOrNothingInspected)
{
  auto root = setProperty(R"({"name":"Nope","value":"x"})");
  EXPECT_EQ(root.at("ok").as_int64(), 0);
  EXPECT_NE(std::string(root.at("error").as_string()).find("not editable"),
            std::string::npos);

  {
    std::scoped_lock<std::mutex> lock(state_.selection_mutex);
    state_.current_inspected = web::Selected();
  }
  root = setProperty(R"({"name":"Name","value":"x"})");
  EXPECT_EQ(root.at("ok").as_int64(), 0);
  EXPECT_NE(std::string(root.at("error").as_string()).find("nothing"),
            std::string::npos);
  EXPECT_TRUE(broadcasts_.empty());
}

// The scoped unit format must install a working Property::convert_string
// for the duration of the edit: in micron mode "1.5" is 1.5 µm (Nangate45:
// 2000 DBU/µm → 3000); in DBU mode only integers parse.  The library
// default (restored afterwards) returns 0 without setting the ok flag.
TEST_F(SetPropertyTest, ConvertStringInstalledDuringEdit)
{
  auto root = setProperty(R"({"name":"Location","value":"1.5"})");
  EXPECT_EQ(root.at("ok").as_int64(), 1);
  EXPECT_TRUE(editable_descriptor_.location_ok);
  EXPECT_EQ(editable_descriptor_.location_dbu, 3000);

  root = setProperty(
      R"({"name":"Location","value":"12.34 µm","use_dbu":false})");
  EXPECT_TRUE(editable_descriptor_.location_ok);
  EXPECT_EQ(editable_descriptor_.location_dbu, 24680);

  root = setProperty(R"({"name":"Location","value":"1.5","use_dbu":true})");
  EXPECT_FALSE(editable_descriptor_.location_ok);
  root = setProperty(R"({"name":"Location","value":"150","use_dbu":true})");
  EXPECT_TRUE(editable_descriptor_.location_ok);
  EXPECT_EQ(editable_descriptor_.location_dbu, 150);

  // Restored default after the handler: returns 0, never touches ok.
  bool ok = false;
  EXPECT_EQ(web::Descriptor::Property::convert_string("5", &ok), 0);
  EXPECT_FALSE(ok);
}

//------------------------------------------------------------------------------
// trigger_action tests (descriptor actions)
//------------------------------------------------------------------------------

class TriggerActionTest : public SetPropertyTest
{
 protected:
  boost::json::object triggerAction(const std::string& request_json)
  {
    WebSocketRequest req;
    req.id = 88;
    req.type = WebSocketRequest::kTriggerAction;
    req.json = parseObj(request_json);
    auto resp = handler_->handleTriggerAction(req, state_);
    EXPECT_EQ(resp.type, WebSocketResponse::kJson) << payloadStr(resp);
    return parseObj(payloadStr(resp));
  }
};

TEST_F(TriggerActionTest, PayloadFiltersSuppressedAndReservedActions)
{
  WebSocketRequest req;
  req.id = 80;
  req.type = WebSocketRequest::kInspect;
  req.json = parseObj(R"({"select_id":-1})");
  auto root = parseObj(payloadStr(handler_->handleInspect(req, state_)));

  ASSERT_TRUE(root.if_contains("actions"));
  std::set<std::string> names;
  for (const auto& a : root.at("actions").as_array()) {
    names.emplace(a.as_string());
  }
  EXPECT_EQ(names,
            (std::set<std::string>{"Jump", "Refresh", "Explode", "Delete"}));
  // "Insert Buffer" (Qt dialog), "deselect" (reserved), and the universal
  // "Zoom to" (client-side button exists) must not be offered.
}

TEST_F(TriggerActionTest, ActionChangingSelectionUpdatesStateAndHistory)
{
  auto root = triggerAction(R"({"name":"Jump"})");
  EXPECT_EQ(root.at("ok").as_int64(), 1);
  EXPECT_EQ(root.at("deleted").as_int64(), 0);
  EXPECT_EQ(root.at("name").as_string(), "previous");
  EXPECT_EQ(root.at("can_navigate_back").as_int64(), 1);
  // The old object's reserved deselect callback ran.
  EXPECT_EQ(editable_descriptor_.deselect_calls, 1);
  {
    std::scoped_lock<std::mutex> lock(state_.selection_mutex);
    EXPECT_TRUE(state_.current_inspected
                == web::Selected(&fake_previous_, &editable_descriptor_));
    ASSERT_EQ(state_.navigation_history.size(), 1u);
  }
  ASSERT_EQ(broadcasts_.size(), 1u);
  EXPECT_NE(broadcasts_[0].find("refresh"), std::string::npos);
}

TEST_F(TriggerActionTest, ActionKeepingSelectionRefreshesPayload)
{
  auto root = triggerAction(R"({"name":"Refresh"})");
  EXPECT_EQ(root.at("ok").as_int64(), 1);
  EXPECT_EQ(root.at("name").as_string(), "current");
  EXPECT_EQ(editable_descriptor_.deselect_calls, 0);
  std::scoped_lock<std::mutex> lock(state_.selection_mutex);
  EXPECT_TRUE(state_.current_inspected
              == web::Selected(&fake_current_, &editable_descriptor_));
}

TEST_F(TriggerActionTest, DeleteClearsSelectionStateAndReportsDeleted)
{
  {
    std::scoped_lock<std::mutex> lock(state_.selection_mutex);
    state_.navigation_history.push_back({
        .sel = web::Selected(&fake_previous_, &editable_descriptor_),
        .xfm = {},
    });
    state_.selection_set.insert(state_.current_inspected);
    state_.selection_itr = state_.selection_set.begin();
    state_.highlight_rects.push_back(fake_current_.bbox);
  }

  auto root = triggerAction(R"({"name":"Delete"})");
  EXPECT_EQ(root.at("ok").as_int64(), 1);
  EXPECT_EQ(root.at("deleted").as_int64(), 1);
  EXPECT_EQ(root.at("can_navigate_back").as_int64(), 0);
  EXPECT_EQ(root.at("selection_count").as_int64(), 0);
  EXPECT_FALSE(root.if_contains("properties"));
  {
    std::scoped_lock<std::mutex> lock(state_.selection_mutex);
    EXPECT_FALSE(state_.current_inspected);
    EXPECT_TRUE(state_.navigation_history.empty());
    EXPECT_TRUE(state_.selection_set.empty());
    EXPECT_TRUE(state_.highlight_rects.empty());
  }
  EXPECT_FALSE(state_.selection_stale.load());
  ASSERT_EQ(broadcasts_.size(), 1u);
  EXPECT_NE(broadcasts_[0].find("refresh"), std::string::npos);
}

TEST_F(TriggerActionTest, ThrowingActionIsContained)
{
  auto root = triggerAction(R"({"name":"Explode"})");
  EXPECT_EQ(root.at("ok").as_int64(), 0);
  EXPECT_EQ(root.at("error").as_string(), "action exploded");
  EXPECT_TRUE(broadcasts_.empty());
}

TEST_F(TriggerActionTest, UnknownSuppressedAndReservedNamesAreRefused)
{
  auto root = triggerAction(R"({"name":"Nope"})");
  EXPECT_EQ(root.at("ok").as_int64(), 0);
  EXPECT_NE(std::string(root.at("error").as_string()).find("no longer"),
            std::string::npos);

  root = triggerAction(R"({"name":"Insert Buffer"})");
  EXPECT_EQ(root.at("ok").as_int64(), 0);
  EXPECT_NE(std::string(root.at("error").as_string()).find("not available"),
            std::string::npos);

  root = triggerAction(R"({"name":"deselect"})");
  EXPECT_EQ(root.at("ok").as_int64(), 0);
  EXPECT_TRUE(broadcasts_.empty());
}

TEST_F(TriggerActionTest, StaleSelectionIsDroppedBeforeUse)
{
  // Simulate a destroy from another session / a Tcl command.
  state_.selection_stale = true;

  // set_property refuses with a specific reason.
  auto root = setProperty(R"({"name":"Name","value":"x"})");
  EXPECT_EQ(root.at("ok").as_int64(), 0);
  EXPECT_NE(std::string(root.at("error").as_string()).find("invalidated"),
            std::string::npos);
  {
    std::scoped_lock<std::mutex> lock(state_.selection_mutex);
    EXPECT_FALSE(state_.current_inspected);
  }

  // Inspect of the (now cleared) state degrades to the empty payload.
  state_.selection_stale = true;
  WebSocketRequest req;
  req.id = 81;
  req.type = WebSocketRequest::kInspect;
  req.json = parseObj(R"({"select_id":-1})");
  root = parseObj(payloadStr(handler_->handleInspect(req, state_)));
  EXPECT_TRUE(root.if_contains("error"));
  EXPECT_FALSE(state_.selection_stale.load());
}

//------------------------------------------------------------------------------
// Highlight-group tests (16 color-coded groups, Qt GUI parity)
//------------------------------------------------------------------------------

class HighlightGroupTest : public SelectHandlerTest
{
 protected:
  void SetUp() override
  {
    SelectHandlerTest::SetUp();
    std::scoped_lock<std::mutex> lock(state_.selection_mutex);
    state_.current_inspected = makeFakeSelected(&fake_current_);
  }

  boost::json::object send(WebSocketRequest::Type type,
                           const std::string& request_json)
  {
    WebSocketRequest req;
    req.id = 90;
    req.type = type;
    req.json = parseObj(request_json);
    WebSocketResponse resp;
    switch (type) {
      case WebSocketRequest::kHighlight:
        resp = handler_->handleHighlight(req, state_);
        break;
      case WebSocketRequest::kUnhighlight:
        resp = handler_->handleUnhighlight(req, state_);
        break;
      default:
        resp = handler_->handleClearHighlights(req, state_);
        break;
    }
    EXPECT_EQ(resp.type, WebSocketResponse::kJson) << payloadStr(resp);
    return parseObj(payloadStr(resp));
  }

  size_t groupSize(int group)
  {
    std::scoped_lock<std::mutex> lock(state_.selection_mutex);
    return state_.highlight_groups[group].size();
  }
};

TEST_F(HighlightGroupTest, HighlightAddsToGroupAndReportsIt)
{
  auto root = send(WebSocketRequest::kHighlight, R"({"group":4})");
  EXPECT_EQ(root.at("ok").as_int64(), 1);
  EXPECT_EQ(root.at("highlight_group").as_int64(), 4);
  EXPECT_EQ(groupSize(4), 1u);

  // Overlay shapes carry group 4's palette color (kRed, alpha 100).
  std::scoped_lock<std::mutex> lock(state_.selection_mutex);
  ASSERT_EQ(state_.highlight_group_rects.size(), 1u);
  const auto& cr = state_.highlight_group_rects[0];
  EXPECT_TRUE(cr.filled);
  EXPECT_EQ(cr.rect, fake_current_.bbox);
  EXPECT_EQ(cr.color.r, 255);
  EXPECT_EQ(cr.color.g, 0);
  EXPECT_EQ(cr.color.b, 0);
  EXPECT_EQ(cr.color.a, 100);
}

TEST_F(HighlightGroupTest, HighlightCollectsGroupFlightLines)
{
  // A member whose highlight() draws lines (e.g. an unrouted net) must
  // still appear in the overlay, tinted with the group color.
  LineFakeDescriptor line_descriptor;
  {
    std::scoped_lock<std::mutex> lock(state_.selection_mutex);
    state_.current_inspected = web::Selected(&fake_current_, &line_descriptor);
  }
  auto root = send(WebSocketRequest::kHighlight, R"({"group":4})");
  EXPECT_EQ(root.at("ok").as_int64(), 1);

  std::scoped_lock<std::mutex> lock(state_.selection_mutex);
  EXPECT_TRUE(state_.highlight_group_rects.empty());
  ASSERT_EQ(state_.highlight_group_lines.size(), 1u);
  const auto& line = state_.highlight_group_lines[0];
  EXPECT_EQ(line.p1, fake_current_.bbox.ll());
  EXPECT_EQ(line.p2, fake_current_.bbox.ur());
  EXPECT_EQ(line.color.r, 255);
  EXPECT_EQ(line.color.g, 0);
  EXPECT_EQ(line.color.b, 0);
  EXPECT_EQ(line.color.a, 100);
}

TEST_F(HighlightGroupTest, HighlightMovesBetweenGroupsUniquely)
{
  send(WebSocketRequest::kHighlight, R"({"group":2})");
  auto root = send(WebSocketRequest::kHighlight, R"({"group":7})");
  EXPECT_EQ(root.at("highlight_group").as_int64(), 7);
  EXPECT_EQ(groupSize(2), 0u);
  EXPECT_EQ(groupSize(7), 1u);
}

TEST_F(HighlightGroupTest, UnhighlightRemovesFromAnyGroup)
{
  send(WebSocketRequest::kHighlight, R"({"group":3})");
  auto root = send(WebSocketRequest::kUnhighlight, R"({})");
  EXPECT_EQ(root.at("ok").as_int64(), 1);
  EXPECT_EQ(root.at("highlight_group").as_int64(), -1);
  EXPECT_EQ(groupSize(3), 0u);
  std::scoped_lock<std::mutex> lock(state_.selection_mutex);
  EXPECT_TRUE(state_.highlight_group_rects.empty());
}

TEST_F(HighlightGroupTest, InvalidGroupIsRejected)
{
  auto root = send(WebSocketRequest::kHighlight, R"({"group":16})");
  EXPECT_EQ(root.at("ok").as_int64(), 0);
  EXPECT_NE(std::string(root.at("error").as_string()).find("invalid"),
            std::string::npos);
  root = send(WebSocketRequest::kHighlight, R"({"group":-1})");
  EXPECT_EQ(root.at("ok").as_int64(), 0);

  root = send(WebSocketRequest::kClearHighlights, R"({"group":16})");
  EXPECT_EQ(root.at("ok").as_int64(), 0);
}

TEST_F(HighlightGroupTest, HighlightWithNothingInspectedFails)
{
  {
    std::scoped_lock<std::mutex> lock(state_.selection_mutex);
    state_.current_inspected = web::Selected();
  }
  auto root = send(WebSocketRequest::kHighlight, R"({"group":0})");
  EXPECT_EQ(root.at("ok").as_int64(), 0);
  EXPECT_NE(std::string(root.at("error").as_string()).find("nothing"),
            std::string::npos);
}

TEST_F(HighlightGroupTest, ClearOneGroupOrAll)
{
  send(WebSocketRequest::kHighlight, R"({"group":2})");
  {
    // A second object in another group, inserted directly.
    std::scoped_lock<std::mutex> lock(state_.selection_mutex);
    state_.highlight_groups[5].insert(makeFakeSelected(&fake_previous_));
  }

  auto root = send(WebSocketRequest::kClearHighlights, R"({"group":2})");
  EXPECT_EQ(root.at("ok").as_int64(), 1);
  EXPECT_EQ(root.at("cleared").as_int64(), 1);
  EXPECT_EQ(groupSize(2), 0u);
  EXPECT_EQ(groupSize(5), 1u);

  // Default group (-1) clears everything left.
  root = send(WebSocketRequest::kClearHighlights, R"({})");
  EXPECT_EQ(root.at("cleared").as_int64(), 1);
  EXPECT_EQ(groupSize(5), 0u);
  std::scoped_lock<std::mutex> lock(state_.selection_mutex);
  EXPECT_TRUE(state_.highlight_group_rects.empty());
}

TEST_F(HighlightGroupTest, InspectPayloadCarriesHighlightGroup)
{
  send(WebSocketRequest::kHighlight, R"({"group":9})");

  WebSocketRequest req;
  req.id = 91;
  req.type = WebSocketRequest::kInspect;
  req.json = parseObj(R"({"select_id":-1})");
  auto root = parseObj(payloadStr(handler_->handleInspect(req, state_)));
  EXPECT_EQ(root.at("highlight_group").as_int64(), 9);
}

TEST_F(HighlightGroupTest, OverlayRendersGroupShapes)
{
  send(WebSocketRequest::kHighlight, R"({"group":0})");

  TileHandler tile_handler(gen_);
  WebSocketRequest req;
  req.id = 92;
  req.type = WebSocketRequest::kOverlayTile;
  req.json = parseObj(R"({"z":0,"x":0,"y":0})");
  auto resp = tile_handler.handleOverlayTile(req, state_);
  EXPECT_EQ(resp.type, WebSocketResponse::kPng);
  EXPECT_FALSE(resp.payload.empty());
}

TEST_F(HighlightGroupTest, StalenessClearsHighlightGroups)
{
  send(WebSocketRequest::kHighlight, R"({"group":6})");
  state_.selection_stale = true;

  WebSocketRequest req;
  req.id = 93;
  req.type = WebSocketRequest::kInspect;
  req.json = parseObj(R"({"select_id":-1})");
  handler_->handleInspect(req, state_);

  EXPECT_EQ(groupSize(6), 0u);
  std::scoped_lock<std::mutex> lock(state_.selection_mutex);
  EXPECT_TRUE(state_.highlight_group_rects.empty());
}

//------------------------------------------------------------------------------
// Selection-browser tests (list_selection / inspect_* / deselect)
//------------------------------------------------------------------------------

class SelectionBrowserTest : public HighlightGroupTest
{
 protected:
  boost::json::object listSelection()
  {
    WebSocketRequest req;
    req.id = 95;
    req.type = WebSocketRequest::kListSelection;
    req.json = parseObj(R"({})");
    auto resp = handler_->handleListSelection(req, state_);
    EXPECT_EQ(resp.type, WebSocketResponse::kJson) << payloadStr(resp);
    return parseObj(payloadStr(resp));
  }
};

TEST_F(SelectionBrowserTest, ListEmptyState)
{
  {
    std::scoped_lock<std::mutex> lock(state_.selection_mutex);
    state_.current_inspected = web::Selected();
  }
  auto root = listSelection();
  EXPECT_EQ(root.at("ok").as_int64(), 1);
  EXPECT_EQ(root.at("selection").as_array().size(), 0u);
  ASSERT_EQ(root.at("groups").as_array().size(),
            static_cast<size_t>(web::kNumHighlightSet));
  EXPECT_FALSE(root.at("truncated").as_bool());
}

TEST_F(SelectionBrowserTest, ListSelectionAndGroups)
{
  populateSelectionSet(state_,
                       makeFakeSelected(&fake_current_),
                       makeFakeSelected(&fake_previous_),
                       0);
  {
    // populateSelectionSet points current_inspected at whichever object
    // sorts first (pointer order); pin it so the highlight is
    // deterministic.
    std::scoped_lock<std::mutex> lock(state_.selection_mutex);
    state_.current_inspected = makeFakeSelected(&fake_current_);
  }
  // fake_current_ into group 4 via the real handler.
  send(WebSocketRequest::kHighlight, R"({"group":4})");

  auto root = listSelection();
  const auto& selection = root.at("selection").as_array();
  ASSERT_EQ(selection.size(), 2u);
  std::set<std::string> names;
  std::set<std::string> types;
  for (const auto& row : selection) {
    names.emplace(row.as_object().at("name").as_string());
    types.emplace(row.as_object().at("type").as_string());
    EXPECT_TRUE(row.as_object().if_contains("bbox"));
  }
  EXPECT_EQ(names, (std::set<std::string>{"current", "previous"}));
  EXPECT_EQ(types, (std::set<std::string>{"FakeCurrent", "FakePrevious"}));

  const auto& groups = root.at("groups").as_array();
  ASSERT_EQ(groups[4].as_array().size(), 1u);
  EXPECT_EQ(groups[4].as_array()[0].as_object().at("name").as_string(),
            "current");
  EXPECT_EQ(groups[0].as_array().size(), 0u);
}

TEST_F(SelectionBrowserTest, InspectSelectionRowByIndex)
{
  populateSelectionSet(state_,
                       makeFakeSelected(&fake_current_),
                       makeFakeSelected(&fake_previous_),
                       0);

  WebSocketRequest req;
  req.id = 96;
  req.type = WebSocketRequest::kInspectSelection;
  req.json = parseObj(R"({"index":1})");
  auto root
      = parseObj(payloadStr(handler_->handleInspectSelection(req, state_)));
  EXPECT_EQ(root.at("ok").as_int64(), 1);
  // Row 1 = second element in set order; verify state followed the payload.
  {
    std::scoped_lock<std::mutex> lock(state_.selection_mutex);
    EXPECT_EQ(std::string(root.at("name").as_string()),
              state_.current_inspected.getName());
    EXPECT_TRUE(state_.selection_itr != state_.selection_set.end());
  }
  EXPECT_EQ(root.at("selection_index").as_int64(), 1);
  EXPECT_EQ(root.at("selection_count").as_int64(), 2);

  req.json = parseObj(R"({"index":7})");
  root = parseObj(payloadStr(handler_->handleInspectSelection(req, state_)));
  EXPECT_EQ(root.at("ok").as_int64(), 0);
  EXPECT_NE(std::string(root.at("error").as_string()).find("row index"),
            std::string::npos);
}

TEST_F(SelectionBrowserTest, InspectGroupRowByIndex)
{
  send(WebSocketRequest::kHighlight, R"({"group":9})");
  {
    // Move inspection elsewhere so the row click has to switch it back.
    std::scoped_lock<std::mutex> lock(state_.selection_mutex);
    state_.current_inspected = makeFakeSelected(&fake_previous_);
  }

  WebSocketRequest req;
  req.id = 97;
  req.type = WebSocketRequest::kInspectGroup;
  req.json = parseObj(R"({"group":9,"index":0})");
  auto root = parseObj(payloadStr(handler_->handleInspectGroup(req, state_)));
  EXPECT_EQ(root.at("ok").as_int64(), 1);
  EXPECT_EQ(root.at("name").as_string(), "current");
  EXPECT_EQ(root.at("highlight_group").as_int64(), 9);

  req.json = parseObj(R"({"group":16,"index":0})");
  root = parseObj(payloadStr(handler_->handleInspectGroup(req, state_)));
  EXPECT_EQ(root.at("ok").as_int64(), 0);

  req.json = parseObj(R"({"group":9,"index":3})");
  root = parseObj(payloadStr(handler_->handleInspectGroup(req, state_)));
  EXPECT_EQ(root.at("ok").as_int64(), 0);
}

TEST_F(SelectionBrowserTest, DeselectRemovesRowAndRederivesHighlights)
{
  populateSelectionSet(state_,
                       makeFakeSelected(&fake_current_),
                       makeFakeSelected(&fake_previous_),
                       1);

  WebSocketRequest req;
  req.id = 98;
  req.type = WebSocketRequest::kDeselect;
  req.json = parseObj(R"({"index":0})");
  auto root = parseObj(payloadStr(handler_->handleDeselect(req, state_)));
  EXPECT_EQ(root.at("ok").as_int64(), 1);
  EXPECT_EQ(root.at("selection_count").as_int64(), 1);
  {
    std::scoped_lock<std::mutex> lock(state_.selection_mutex);
    EXPECT_EQ(state_.selection_set.size(), 1u);
    EXPECT_TRUE(state_.selection_itr != state_.selection_set.end());
    // Multi-highlight shapes re-derived from the remaining member.
    EXPECT_EQ(state_.highlight_rects.size(), 1u);
  }

  req.json = parseObj(R"({"index":5})");
  root = parseObj(payloadStr(handler_->handleDeselect(req, state_)));
  EXPECT_EQ(root.at("ok").as_int64(), 0);
}

TEST_F(SelectionBrowserTest, StalenessClearsBeforeListing)
{
  populateSelectionSet(state_,
                       makeFakeSelected(&fake_current_),
                       makeFakeSelected(&fake_previous_),
                       0);
  send(WebSocketRequest::kHighlight, R"({"group":2})");
  state_.selection_stale = true;

  auto root = listSelection();
  EXPECT_EQ(root.at("ok").as_int64(), 1);
  EXPECT_EQ(root.at("selection").as_array().size(), 0u);
  EXPECT_EQ(root.at("groups").as_array()[2].as_array().size(), 0u);
}

//------------------------------------------------------------------------------
// DRCHandler tests
//------------------------------------------------------------------------------

class DRCHandlerTest : public tst::Nangate45Fixture
{
 protected:
  void SetUp() override
  {
    block_->setDieArea(odb::Rect(0, 0, 100000, 100000));
    block_->setCoreArea(odb::Rect(0, 0, 100000, 100000));
    gen_ = std::make_shared<TileGenerator>(
        getDb(), /*sta=*/nullptr, getLogger());
    handler_ = std::make_unique<DRCHandler>(gen_);
  }

  // Create a simple DRC category with markers for testing.
  odb::dbMarkerCategory* createTestCategory(const char* name, int num_markers)
  {
    auto* top = odb::dbMarkerCategory::create(chip_, name);
    auto* sub = odb::dbMarkerCategory::create(top, "MinSpacing");
    for (int i = 0; i < num_markers; ++i) {
      auto* marker = odb::dbMarker::create(sub);
      marker->addShape(odb::Rect(i * 1000, 0, i * 1000 + 500, 500));
    }
    return top;
  }

  odb::dbMarkerCategory* createDirectMarkerCategory(const char* name,
                                                    int num_markers)
  {
    auto* top = odb::dbMarkerCategory::create(chip_, name);
    for (int i = 0; i < num_markers; ++i) {
      auto* marker = odb::dbMarker::create(top);
      marker->addShape(odb::Rect(i * 1000, 0, i * 1000 + 500, 500));
    }
    return top;
  }

  // The drc_markers request the viewer sends when it opens or reloads a
  // category.
  void openCategory(std::string_view category, bool reset_visibility = false)
  {
    WebSocketRequest req;
    req.type = WebSocketRequest::kDrcMarkers;
    req.json = {{"category", category}, {"reset_visibility", reset_visibility}};
    handler_->handleDRCMarkers(req, state_);
  }

  std::shared_ptr<TileGenerator> gen_;
  std::unique_ptr<DRCHandler> handler_;
  SessionState state_;
};

TEST_F(DRCHandlerTest, CategoriesEmpty)
{
  WebSocketRequest req;
  req.id = 100;
  req.type = WebSocketRequest::kDrcCategories;

  auto resp = handler_->handleDRCCategories(req);
  EXPECT_EQ(resp.id, 100u);
  EXPECT_EQ(resp.type, WebSocketResponse::kJson);

  std::string json = payloadStr(resp);
  EXPECT_NE(json.find("\"categories\""), std::string::npos);
  // Should be an empty array
  EXPECT_NE(json.find("\"categories\":[]"), std::string::npos);
}

// The viewer requests categories on connect, before any design exists; that
// must answer with an empty list rather than an error the server logs.
TEST(DRCHandlerNoDesignTest, CategoriesWithoutChipIsNotAnError)
{
  std::unique_ptr<odb::dbDatabase, void (*)(odb::dbDatabase*)> db(
      odb::dbDatabase::create(), odb::dbDatabase::destroy);
  auto gen = std::make_shared<TileGenerator>(
      db.get(), /*sta=*/nullptr, /*logger=*/nullptr);
  DRCHandler handler(gen);

  WebSocketRequest req;
  req.id = 1;
  req.type = WebSocketRequest::kDrcCategories;

  auto resp = handler.handleDRCCategories(req);
  EXPECT_EQ(resp.id, 1u);
  EXPECT_EQ(resp.type, WebSocketResponse::kJson);
  EXPECT_NE(payloadStr(resp).find("\"categories\":[]"), std::string::npos);
}

TEST_F(DRCHandlerTest, CategoriesWithMarkers)
{
  createTestCategory("DRC", 3);
  createTestCategory("LVS", 2);

  WebSocketRequest req;
  req.id = 101;
  req.type = WebSocketRequest::kDrcCategories;

  auto resp = handler_->handleDRCCategories(req);
  EXPECT_EQ(resp.type, WebSocketResponse::kJson);

  std::string json = payloadStr(resp);
  EXPECT_NE(json.find("\"DRC\""), std::string::npos);
  EXPECT_NE(json.find("\"LVS\""), std::string::npos);
}

TEST_F(DRCHandlerTest, MarkersForCategory)
{
  createTestCategory("DRC", 3);

  WebSocketRequest req;
  req.id = 102;
  req.type = WebSocketRequest::kDrcMarkers;
  req.json = parseObj(R"({"category":"DRC"})");

  auto resp = handler_->handleDRCMarkers(req, state_);
  EXPECT_EQ(resp.type, WebSocketResponse::kJson);

  std::string json = payloadStr(resp);
  EXPECT_NE(json.find("\"MinSpacing\""), std::string::npos);
  EXPECT_NE(json.find("\"markers\""), std::string::npos);
  // Should have set active category
  EXPECT_EQ(state_.active_drc_category, "DRC");
}

TEST_F(DRCHandlerTest, MarkersDirectlyUnderCategory)
{
  createDirectMarkerCategory("DRC", 2);

  WebSocketRequest req;
  req.id = 109;
  req.type = WebSocketRequest::kDrcMarkers;
  req.json = parseObj(R"({"category":"DRC"})");

  auto resp = handler_->handleDRCMarkers(req, state_);
  EXPECT_EQ(resp.type, WebSocketResponse::kJson);

  std::string json = payloadStr(resp);
  EXPECT_NE(json.find("\"name\":\"DRC\""), std::string::npos);
  EXPECT_NE(json.find("\"markers\""), std::string::npos);
  EXPECT_NE(json.find("\"total_count\":2"), std::string::npos);
}

TEST_F(DRCHandlerTest, MarkersForEmptyCategory)
{
  WebSocketRequest req;
  req.id = 103;
  req.type = WebSocketRequest::kDrcMarkers;
  req.json = parseObj(R"({"category":""})");

  auto resp = handler_->handleDRCMarkers(req, state_);
  EXPECT_EQ(resp.type, WebSocketResponse::kJson);

  std::string json = payloadStr(resp);
  EXPECT_NE(json.find("\"subcategories\":[]"), std::string::npos);
}

TEST_F(DRCHandlerTest, MarkersForNonExistentCategory)
{
  WebSocketRequest req;
  req.id = 104;
  req.type = WebSocketRequest::kDrcMarkers;
  req.json = parseObj(R"({"category":"NonExistent"})");

  auto resp = handler_->handleDRCMarkers(req, state_);
  EXPECT_EQ(resp.type, WebSocketResponse::kJson);

  std::string json = payloadStr(resp);
  EXPECT_NE(json.find("\"error\""), std::string::npos);
}

TEST_F(DRCHandlerTest, UpdateMarkerVisited)
{
  auto* top = createTestCategory("DRC", 1);
  auto all_markers = top->getAllMarkers();
  ASSERT_EQ(all_markers.size(), 1u);
  odb::dbMarker* marker = *all_markers.begin();
  EXPECT_FALSE(marker->isVisited());

  WebSocketRequest req;
  req.id = 105;
  req.type = WebSocketRequest::kDrcUpdateMarker;
  req.json = parseObj(R"({"path":["DRC","MinSpacing"],"marker_id":)"
                      + std::to_string(marker->getId())
                      + R"(,"field":"visited","value":true})");

  auto resp = handler_->handleDRCUpdateMarker(req, state_);
  EXPECT_EQ(resp.type, WebSocketResponse::kJson);

  std::string json = payloadStr(resp);
  EXPECT_NE(json.find("\"ok\":1"), std::string::npos);
  EXPECT_TRUE(marker->isVisited());
}

TEST_F(DRCHandlerTest, UpdateMarkerVisible)
{
  auto* top = createTestCategory("DRC", 1);
  auto all_markers = top->getAllMarkers();
  odb::dbMarker* marker = *all_markers.begin();
  EXPECT_TRUE(marker->isVisible());  // default is visible

  // First select the category
  openCategory("DRC");

  WebSocketRequest req;
  req.id = 106;
  req.type = WebSocketRequest::kDrcUpdateMarker;
  req.json = parseObj(R"({"path":["DRC","MinSpacing"],"marker_id":)"
                      + std::to_string(marker->getId())
                      + R"(,"field":"visible","value":false})");

  auto resp = handler_->handleDRCUpdateMarker(req, state_);
  EXPECT_EQ(resp.type, WebSocketResponse::kJson);
  EXPECT_FALSE(marker->isVisible());

  // DRC overlay should now be empty since the only marker is hidden
  std::scoped_lock<std::mutex> lock(state_.drc_mutex);
  EXPECT_TRUE(state_.drc_rects.empty());
}

TEST_F(DRCHandlerTest, HighlightMarker)
{
  auto* top = createTestCategory("DRC", 1);
  auto all_markers = top->getAllMarkers();
  odb::dbMarker* marker = *all_markers.begin();

  WebSocketRequest req;
  req.id = 107;
  req.type = WebSocketRequest::kDrcHighlight;
  req.json = parseObj(R"({"path":["DRC","MinSpacing"],"marker_id":)"
                      + std::to_string(marker->getId()) + "}");

  auto resp = handler_->handleDRCHighlight(req, state_);
  EXPECT_EQ(resp.type, WebSocketResponse::kJson);

  std::string json = payloadStr(resp);
  EXPECT_NE(json.find("\"ok\":1"), std::string::npos);
  EXPECT_NE(json.find("\"bbox\""), std::string::npos);

  // Marker should now be visited
  EXPECT_TRUE(marker->isVisited());

  // Highlight rects should contain the marker bbox
  std::scoped_lock<std::mutex> lock(state_.selection_mutex);
  EXPECT_EQ(state_.highlight_rects.size(), 1u);
}

// Opening a marker in the Inspector runs the outgoing object's deselect
// action, so a stale current_inspected has to be dropped first.
TEST_F(DRCHandlerTest, HighlightDropsAStaleSelection)
{
  FakeDescriptor descriptor;
  FakeInspectable stale{
      .name = "stale",
      .type = "FakeStale",
      .bbox = {0, 0, 10, 10},
      .properties = {},
  };
  {
    std::scoped_lock<std::mutex> lock(state_.selection_mutex);
    state_.current_inspected = web::Selected(&stale, &descriptor);
  }
  state_.selection_stale = true;

  WebSocketRequest req;
  req.id = 109;
  req.type = WebSocketRequest::kDrcHighlight;
  req.json = parseObj(R"({"marker_id":-1})");
  handler_->handleDRCHighlight(req, state_);

  EXPECT_FALSE(state_.selection_stale.load());
  std::scoped_lock<std::mutex> lock(state_.selection_mutex);
  EXPECT_FALSE(state_.current_inspected);
}

TEST_F(DRCHandlerTest, HighlightClear)
{
  // Put some existing highlights
  {
    std::scoped_lock<std::mutex> lock(state_.selection_mutex);
    state_.highlight_rects.emplace_back(0, 0, 100, 100);
  }

  WebSocketRequest req;
  req.id = 108;
  req.type = WebSocketRequest::kDrcHighlight;
  req.json = parseObj(R"({"marker_id":-1})");

  auto resp = handler_->handleDRCHighlight(req, state_);
  EXPECT_EQ(resp.type, WebSocketResponse::kJson);

  std::string json = payloadStr(resp);
  EXPECT_NE(json.find("\"ok\":0"), std::string::npos);

  // Highlights should be cleared
  std::scoped_lock<std::mutex> lock(state_.selection_mutex);
  EXPECT_TRUE(state_.highlight_rects.empty());
}

TEST_F(DRCHandlerTest, SelectCategoryStartsWithEmptyOverlay)
{
  auto* top = createTestCategory("DRC", 3);

  openCategory("DRC", /*reset_visibility=*/true);

  // Choosing a category clears all markers' visibility — the user must
  // explicitly check individual markers (or use the batch toggle) to see them.
  for (odb::dbMarker* m : top->getAllMarkers()) {
    EXPECT_FALSE(m->isVisible());
  }
  std::scoped_lock<std::mutex> lock(state_.drc_mutex);
  EXPECT_TRUE(state_.drc_rects.empty());
}

// The viewer reloads the active category after every command and every marker
// change, so a reload must keep the markers the user checked.
TEST_F(DRCHandlerTest, MarkersKeepVisibilityWithoutReset)
{
  auto* top = createTestCategory("DRC", 2);

  openCategory("DRC");

  for (odb::dbMarker* m : top->getAllMarkers()) {
    EXPECT_TRUE(m->isVisible());
  }
  std::scoped_lock<std::mutex> lock(state_.drc_mutex);
  EXPECT_EQ(state_.drc_rects.size(), 2u);
}

// Marker ids restart in each category, so the first markers of "A" and "B"
// share an id; only the category path tells them apart.
class DRCHandlerSameIdTest : public DRCHandlerTest
{
 protected:
  void SetUp() override
  {
    DRCHandlerTest::SetUp();
    auto* top = odb::dbMarkerCategory::create(chip_, "DRC");
    marker_a_ = odb::dbMarker::create(odb::dbMarkerCategory::create(top, "A"));
    marker_a_->addShape(odb::Rect(0, 0, 500, 500));
    marker_b_ = odb::dbMarker::create(odb::dbMarkerCategory::create(top, "B"));
    marker_b_->addShape(odb::Rect(1000, 0, 1500, 500));
    ASSERT_EQ(marker_a_->getId(), marker_b_->getId());

    // The viewer has the category open.
    openCategory("DRC");
  }

  std::string markerB() const { return std::to_string(marker_b_->getId()); }

  odb::dbMarker* marker_a_ = nullptr;
  odb::dbMarker* marker_b_ = nullptr;
};

TEST_F(DRCHandlerSameIdTest, UpdateMarkerAddressesItsSubcategory)
{
  WebSocketRequest req;
  req.type = WebSocketRequest::kDrcUpdateMarker;
  req.json = parseObj(R"({"path":["DRC","B"],"marker_id":)" + markerB()
                      + R"(,"field":"visited","value":true})");

  auto resp = handler_->handleDRCUpdateMarker(req, state_);
  ASSERT_EQ(resp.type, WebSocketResponse::kJson) << payloadStr(resp);

  EXPECT_TRUE(marker_b_->isVisited());
  EXPECT_FALSE(marker_a_->isVisited());
}

TEST_F(DRCHandlerSameIdTest, HighlightAddressesItsSubcategory)
{
  WebSocketRequest req;
  req.type = WebSocketRequest::kDrcHighlight;
  req.json = parseObj(R"({"path":["DRC","B"],"marker_id":)" + markerB() + "}");

  auto resp = handler_->handleDRCHighlight(req, state_);
  ASSERT_EQ(resp.type, WebSocketResponse::kJson);

  const boost::json::object root = parseObj(payloadStr(resp));
  ASSERT_EQ(root.at("ok").as_int64(), 1);
  const auto& bbox = root.at("bbox").as_array();
  ASSERT_EQ(bbox.size(), 4u);
  EXPECT_EQ(bbox[0].to_number<int>(), 1000);
  EXPECT_EQ(bbox[2].to_number<int>(), 1500);
  EXPECT_TRUE(marker_b_->isVisited());
  EXPECT_FALSE(marker_a_->isVisited());
}

TEST_F(DRCHandlerSameIdTest, UpdateMarkerWithoutPathErrors)
{
  WebSocketRequest req;
  req.type = WebSocketRequest::kDrcUpdateMarker;
  req.json = parseObj(R"({"marker_id":)" + markerB()
                      + R"(,"field":"visited","value":true})");

  auto resp = handler_->handleDRCUpdateMarker(req, state_);
  EXPECT_EQ(resp.type, WebSocketResponse::kError);
  EXPECT_FALSE(marker_a_->isVisited());
  EXPECT_FALSE(marker_b_->isVisited());
}

// The top of a 3DBlox design is a HIER chip with no block or tech to read a
// report against: loading one is an error, not a crash.
TEST_F(DRCHandlerTest, LoadReportIntoHierTopIsAnError)
{
  odb::dbChip* master = getDb()->getChip();
  odb::dbChip* root = odb::dbChip::create(
      getDb(), /*tech=*/nullptr, "root", odb::dbChip::ChipType::HIER);
  odb::dbChipInst::create(root, master, "die0");
  getDb()->setTopChip(root);

  const std::string path = testing::TempDir() + "/hier_top.rpt";
  {
    std::ofstream report(path);
    report << "violation type: Short\n"
              "    srcs: net:a net:b\n"
              "    bbox = ( 0.1, 0.1 ) - ( 0.2, 0.2 ) on Layer metal1\n";
  }

  WebSocketRequest req;
  req.type = WebSocketRequest::kDrcLoadReport;
  req.json = parseObj(R"({"path":")" + path + R"("})");

  auto resp = handler_->handleDRCLoadReport(req, state_);
  EXPECT_EQ(resp.type, WebSocketResponse::kError);
  EXPECT_NE(payloadStr(resp).find("ODB-1225"), std::string::npos)
      << payloadStr(resp);
  EXPECT_EQ(root->findMarkerCategory("DRC"), nullptr);
}

TEST_F(DRCHandlerTest, SelectEmptyCategoryClearsOverlay)
{
  createTestCategory("DRC", 3);

  // Select category first
  {
    WebSocketRequest req;
    req.type = WebSocketRequest::kDrcMarkers;
    req.json = parseObj(R"({"category":"DRC"})");
    handler_->handleDRCMarkers(req, state_);
  }

  // Now deselect
  {
    WebSocketRequest req;
    req.type = WebSocketRequest::kDrcMarkers;
    req.json = parseObj(R"({"category":""})");
    handler_->handleDRCMarkers(req, state_);
  }

  std::scoped_lock<std::mutex> lock(state_.drc_mutex);
  EXPECT_TRUE(state_.drc_rects.empty());
  EXPECT_TRUE(state_.active_drc_category.empty());
}

TEST_F(DRCHandlerTest, UpdateCategoryVisibilityBatch)
{
  auto* top = createTestCategory("DRC", 3);

  // Choose the category, which starts every marker invisible.
  openCategory("DRC", /*reset_visibility=*/true);

  // Overlay starts empty (all markers invisible by design).
  {
    std::scoped_lock<std::mutex> lock(state_.drc_mutex);
    EXPECT_TRUE(state_.drc_rects.empty());
  }
  for (odb::dbMarker* m : top->getAllMarkers()) {
    EXPECT_FALSE(m->isVisible());
  }

  // Show all markers in one batch request
  {
    WebSocketRequest req;
    req.id = 200;
    req.type = WebSocketRequest::kDrcUpdateCategoryVisibility;
    req.json = parseObj(R"({"category":"DRC","visible":true})");

    auto resp = handler_->handleDRCUpdateCategoryVisibility(req, state_);
    EXPECT_EQ(resp.type, WebSocketResponse::kJson);

    std::string json = payloadStr(resp);
    EXPECT_NE(json.find("\"ok\":1"), std::string::npos);
    EXPECT_NE(json.find("\"count\":3"), std::string::npos);
  }

  // All markers should now be visible
  for (odb::dbMarker* m : top->getAllMarkers()) {
    EXPECT_TRUE(m->isVisible());
  }

  // Overlay should hold all 3 rects
  {
    std::scoped_lock<std::mutex> lock(state_.drc_mutex);
    EXPECT_EQ(state_.drc_rects.size(), 3u);
  }

  // Hide them again
  {
    WebSocketRequest req;
    req.id = 201;
    req.type = WebSocketRequest::kDrcUpdateCategoryVisibility;
    req.json = parseObj(R"({"category":"DRC","visible":false})");

    auto resp = handler_->handleDRCUpdateCategoryVisibility(req, state_);
    EXPECT_EQ(resp.type, WebSocketResponse::kJson);
  }

  for (odb::dbMarker* m : top->getAllMarkers()) {
    EXPECT_FALSE(m->isVisible());
  }

  {
    std::scoped_lock<std::mutex> lock(state_.drc_mutex);
    EXPECT_TRUE(state_.drc_rects.empty());
  }
}

// check_power_grid builds PSM/<net>/<check>, so the same subcategory name
// appears under every net. Toggling one must address it by its full path.
TEST_F(DRCHandlerTest, UpdateCategoryVisibilityByPath)
{
  auto* psm = odb::dbMarkerCategory::create(chip_, "PSM");
  auto* vdd = odb::dbMarkerCategory::create(psm, "VDD");
  auto* vdd_check = odb::dbMarkerCategory::create(vdd, "Unconnected shape");
  auto* vss = odb::dbMarkerCategory::create(psm, "VSS");
  auto* vss_check = odb::dbMarkerCategory::create(vss, "Unconnected shape");
  for (int i = 0; i < 2; ++i) {
    odb::dbMarker::create(vdd_check)->addShape(odb::Rect(0, i, 500, i + 500));
    odb::dbMarker::create(vss_check)->addShape(odb::Rect(0, i, 500, i + 500));
  }

  // Choosing the top-level category starts every marker invisible.
  openCategory("PSM", /*reset_visibility=*/true);

  WebSocketRequest req;
  req.id = 202;
  req.type = WebSocketRequest::kDrcUpdateCategoryVisibility;
  req.json = parseObj(
      R"({"path":["PSM","VDD","Unconnected shape"],"visible":true})");

  auto resp = handler_->handleDRCUpdateCategoryVisibility(req, state_);
  EXPECT_EQ(resp.type, WebSocketResponse::kJson);

  const std::string json = payloadStr(resp);
  EXPECT_NE(json.find("\"ok\":1"), std::string::npos);
  EXPECT_NE(json.find("\"count\":2"), std::string::npos);
  EXPECT_NE(json.find("\"category\":\"Unconnected shape\""), std::string::npos);

  // Only the VDD markers flipped; the same-named VSS subcategory is untouched.
  for (odb::dbMarker* m : vdd_check->getAllMarkers()) {
    EXPECT_TRUE(m->isVisible());
  }
  for (odb::dbMarker* m : vss_check->getAllMarkers()) {
    EXPECT_FALSE(m->isVisible());
  }

  std::scoped_lock<std::mutex> lock(state_.drc_mutex);
  EXPECT_EQ(state_.drc_rects.size(), 2u);
}

// The viewer lists the markers directly on a category under a node of their
// own, whose toggle leaves the subcategories alone.
TEST_F(DRCHandlerTest, UpdateCategoryVisibilityDirectOnly)
{
  auto* top = createDirectMarkerCategory("DRC", 1);
  odb::dbMarker* direct = *top->getMarkers().begin();
  odb::dbMarker* nested
      = odb::dbMarker::create(odb::dbMarkerCategory::create(top, "A"));
  nested->addShape(odb::Rect(1000, 0, 1500, 500));
  openCategory("DRC", /*reset_visibility=*/true);

  WebSocketRequest req;
  req.type = WebSocketRequest::kDrcUpdateCategoryVisibility;
  req.json = parseObj(R"({"path":["DRC"],"visible":true,"direct_only":true})");

  auto resp = handler_->handleDRCUpdateCategoryVisibility(req, state_);
  ASSERT_EQ(resp.type, WebSocketResponse::kJson) << payloadStr(resp);

  EXPECT_NE(payloadStr(resp).find("\"count\":1"), std::string::npos);
  EXPECT_TRUE(direct->isVisible());
  EXPECT_FALSE(nested->isVisible());
  std::scoped_lock<std::mutex> lock(state_.drc_mutex);
  EXPECT_EQ(state_.drc_rects.size(), 1u);
}

TEST_F(DRCHandlerTest, UpdateCategoryVisibilityUnknownPathErrors)
{
  createTestCategory("DRC", 1);

  WebSocketRequest req;
  req.id = 203;
  req.type = WebSocketRequest::kDrcUpdateCategoryVisibility;
  req.json = parseObj(R"({"path":["DRC","NoSuchSubcat"],"visible":true})");

  auto resp = handler_->handleDRCUpdateCategoryVisibility(req, state_);
  EXPECT_EQ(resp.type, WebSocketResponse::kError);
  EXPECT_NE(payloadStr(resp).find("Category not found: DRC/NoSuchSubcat"),
            std::string::npos);
}

//------------------------------------------------------------------------------
// Schematic handler tests — verify leaf cells are classified into standard
// logic-gate schematic symbols (Yosys primitives understood by netlistsvg)
// instead of anonymous boxes.
//------------------------------------------------------------------------------

class SchematicHandlerTest : public tst::Nangate45Fixture
{
 protected:
  void SetUp() override
  {
    readLiberty("_main/test/Nangate45/Nangate45_typ.lib");
    block_->setDieArea(odb::Rect(0, 0, 100000, 100000));
    sta_->postReadDef(block_);
    sta_->getDbNetwork()->setBlock(block_);

    gen_ = std::make_shared<TileGenerator>(getDb(), getSta(), getLogger());
    tcl_eval_ = std::make_shared<TclEvaluator>(/*interp=*/nullptr, getLogger());
    handler_ = std::make_unique<SelectHandler>(gen_, tcl_eval_);
  }

  // Instantiate a gate, wiring its named pins to fresh nets so the cell shows
  // up with connections in the schematic JSON.
  void makeGate(const char* master_name,
                const char* inst_name,
                const std::vector<tst::InstOptions::ITermInfo>& iterms)
  {
    odb::dbMaster* master = lib_->findMaster(master_name);
    ASSERT_NE(master, nullptr) << master_name;
    tst::InstOptions opts;
    opts.iterms = iterms;
    makeInst(block_, master, inst_name, opts);
  }

  // Returns modules.top from a schematic response.
  static boost::json::object schematicTop(const WebSocketResponse& resp)
  {
    return boost::json::parse(payloadStr(resp))
        .as_object()
        .at("modules")
        .as_object()
        .at("top")
        .as_object();
  }

  // Returns modules.top.cells from a schematic_full response.
  boost::json::object fullCells()
  {
    WebSocketRequest req;
    req.id = 1;
    req.type = WebSocketRequest::kSchematicFull;
    req.json = parseObj("{}");
    auto resp = handler_->handleSchematicFull(req);
    EXPECT_EQ(resp.type, WebSocketResponse::kJson) << payloadStr(resp);
    return schematicTop(resp).at("cells").as_object();
  }

  std::shared_ptr<TileGenerator> gen_;
  std::shared_ptr<TclEvaluator> tcl_eval_;
  std::unique_ptr<SelectHandler> handler_;
};

TEST_F(SchematicHandlerTest, LeafGatesGetKindHint)
{
  makeGate("BUF_X1",
           "g_buf",
           {
               {.net_name = "i", .term_name = "A"},
               {.net_name = "o", .term_name = "Z"},
           });
  makeGate("INV_X1",
           "g_inv",
           {
               {.net_name = "i", .term_name = "A"},
               {.net_name = "o", .term_name = "ZN"},
           });
  makeGate("AND2_X1",
           "g_and",
           {
               {.net_name = "a", .term_name = "A1"},
               {.net_name = "b", .term_name = "A2"},
               {.net_name = "o", .term_name = "ZN"},
           });
  makeGate("OR2_X1",
           "g_or",
           {
               {.net_name = "a", .term_name = "A1"},
               {.net_name = "b", .term_name = "A2"},
               {.net_name = "o", .term_name = "ZN"},
           });
  makeGate("NAND2_X1",
           "g_nand",
           {
               {.net_name = "a", .term_name = "A1"},
               {.net_name = "b", .term_name = "A2"},
               {.net_name = "o", .term_name = "ZN"},
           });
  makeGate("NOR2_X1",
           "g_nor",
           {
               {.net_name = "a", .term_name = "A1"},
               {.net_name = "b", .term_name = "A2"},
               {.net_name = "o", .term_name = "ZN"},
           });
  makeGate("XOR2_X1",
           "g_xor",
           {
               {.net_name = "a", .term_name = "A"},
               {.net_name = "b", .term_name = "B"},
               {.net_name = "o", .term_name = "Z"},
           });
  makeGate("XNOR2_X1",
           "g_xnor",
           {
               {.net_name = "a", .term_name = "A"},
               {.net_name = "b", .term_name = "B"},
               {.net_name = "o", .term_name = "ZN"},
           });

  boost::json::object cells = fullCells();

  auto kind = [&](const char* inst) {
    return std::string(cells.at(inst).as_object().at("gate_kind").as_string());
  };
  EXPECT_EQ(kind("g_buf"), "buf");
  EXPECT_EQ(kind("g_inv"), "not");
  EXPECT_EQ(kind("g_and"), "and");
  EXPECT_EQ(kind("g_or"), "or");
  EXPECT_EQ(kind("g_nand"), "nand");
  EXPECT_EQ(kind("g_nor"), "nor");
  EXPECT_EQ(kind("g_xor"), "xor");
  EXPECT_EQ(kind("g_xnor"), "xnor");
}

TEST_F(SchematicHandlerTest, MultiInputGatesGetKindHint)
{
  // Gates with more than two inputs (a flat AND/OR of ports) classify as the
  // basic kind; the viewer derives the input count from the ports, so no
  // gate_terms are emitted (those are only for compound AOI/OAI).
  makeGate("NAND3_X1",
           "g_nand3",
           {
               {.net_name = "a", .term_name = "A1"},
               {.net_name = "b", .term_name = "A2"},
               {.net_name = "c", .term_name = "A3"},
               {.net_name = "o", .term_name = "ZN"},
           });
  makeGate("NAND4_X1",
           "g_nand4",
           {
               {.net_name = "a", .term_name = "A1"},
               {.net_name = "b", .term_name = "A2"},
               {.net_name = "c", .term_name = "A3"},
               {.net_name = "d", .term_name = "A4"},
               {.net_name = "o", .term_name = "ZN"},
           });
  makeGate("AND3_X1",
           "g_and3",
           {
               {.net_name = "a", .term_name = "A1"},
               {.net_name = "b", .term_name = "A2"},
               {.net_name = "c", .term_name = "A3"},
               {.net_name = "o", .term_name = "ZN"},
           });
  makeGate("NOR4_X1",
           "g_nor4",
           {
               {.net_name = "a", .term_name = "A1"},
               {.net_name = "b", .term_name = "A2"},
               {.net_name = "c", .term_name = "A3"},
               {.net_name = "d", .term_name = "A4"},
               {.net_name = "o", .term_name = "ZN"},
           });

  boost::json::object cells = fullCells();
  auto& nand3 = cells.at("g_nand3").as_object();
  EXPECT_EQ(std::string(nand3.at("gate_kind").as_string()), "nand");
  EXPECT_FALSE(nand3.contains("gate_terms"));
  EXPECT_EQ(
      std::string(cells.at("g_nand4").as_object().at("gate_kind").as_string()),
      "nand");
  EXPECT_EQ(
      std::string(cells.at("g_and3").as_object().at("gate_kind").as_string()),
      "and");
  EXPECT_EQ(
      std::string(cells.at("g_nor4").as_object().at("gate_kind").as_string()),
      "nor");
}

TEST_F(SchematicHandlerTest, GateKeepsMasterNameAndRealPins)
{
  makeGate("AND2_X1",
           "g_and",
           {
               {.net_name = "a", .term_name = "A1"},
               {.net_name = "b", .term_name = "A2"},
               {.net_name = "o", .term_name = "ZN"},
           });

  boost::json::object cells = fullCells();
  auto& cell = cells.at("g_and").as_object();

  // The hint must not replace the real type or pin names — netlistsvg still
  // needs them to draw the instance and port labels.
  EXPECT_EQ(std::string(cell.at("type").as_string()), "AND2_X1");

  auto& conns = cell.at("connections").as_object();
  EXPECT_TRUE(conns.contains("A1"));
  EXPECT_TRUE(conns.contains("A2"));
  EXPECT_TRUE(conns.contains("ZN"));

  auto& dirs = cell.at("port_directions").as_object();
  EXPECT_EQ(std::string(dirs.at("A1").as_string()), "input");
  EXPECT_EQ(std::string(dirs.at("ZN").as_string()), "output");
}

TEST_F(SchematicHandlerTest, RegistersGetKindAndGatePorts)
{
  makeGate("DFF_X1",
           "g_dff",
           {
               {.net_name = "d", .term_name = "D"},
               {.net_name = "clk", .term_name = "CK"},
               {.net_name = "q", .term_name = "Q"},
               {.net_name = "qn", .term_name = "QN"},
           });
  makeGate("DFF_X1",
           "g_dff_dangling",
           {
               {.net_name = "d2", .term_name = "D"},
               {.net_name = "clk2", .term_name = "CK"},
               {.net_name = "q2", .term_name = "Q"},
           });
  makeGate("DFFR_X1",
           "g_dffr",
           {
               {.net_name = "d", .term_name = "D"},
               {.net_name = "clk", .term_name = "CK"},
               {.net_name = "rst", .term_name = "RN"},
               {.net_name = "q", .term_name = "Q"},
               {.net_name = "qn", .term_name = "QN"},
           });
  makeGate("DFFS_X1",
           "g_dffs",
           {
               {.net_name = "d", .term_name = "D"},
               {.net_name = "clk", .term_name = "CK"},
               {.net_name = "set", .term_name = "SN"},
               {.net_name = "q", .term_name = "Q"},
               {.net_name = "qn", .term_name = "QN"},
           });
  makeGate("DFFRS_X1",
           "g_dffrs",
           {
               {.net_name = "d", .term_name = "D"},
               {.net_name = "clk", .term_name = "CK"},
               {.net_name = "rst", .term_name = "RN"},
               {.net_name = "set", .term_name = "SN"},
               {.net_name = "q", .term_name = "Q"},
               {.net_name = "qn", .term_name = "QN"},
           });

  boost::json::object cells = fullCells();
  auto check = [&](const char* inst, const char* kind, const char* control) {
    auto& cell = cells.at(inst).as_object();
    EXPECT_EQ(std::string(cell.at("gate_kind").as_string()), kind);
    auto& ports = cell.at("gate_ports").as_object();
    EXPECT_EQ(std::string(ports.at("D").as_string()), "D");
    EXPECT_EQ(std::string(ports.at("CK").as_string()), "CK");
    EXPECT_EQ(std::string(ports.at("Q").as_string()), "Q");
    EXPECT_EQ(std::string(ports.at("QN").as_string()), "QN");
    if (control != nullptr) {
      EXPECT_EQ(std::string(ports.at(control).as_string()), control);
    }
  };
  check("g_dff", "dff", nullptr);
  check("g_dff_dangling", "dff", nullptr);
  EXPECT_TRUE(cells.at("g_dff_dangling")
                  .as_object()
                  .at("connections")
                  .as_object()
                  .contains("QN"));
  check("g_dffr", "dffr", "RN");
  check("g_dffs", "dffs", "SN");
  EXPECT_FALSE(cells.at("g_dffrs").as_object().contains("gate_kind"));
}

TEST_F(SchematicHandlerTest, RegistersWithBidirectionalSignalsStayBoxes)
{
  auto make_unsupported_register =
      [&](const char* lib_name, const char* inst_name, odb::dbIoType io_type) {
        odb::dbLib* test_lib
            = odb::dbLib::create(getDb(), lib_name, getDb()->getTech());
        odb::dbMaster* master = odb::dbMaster::create(test_lib, "DFF_X1");
        master->setWidth(1000);
        master->setHeight(1000);
        master->setType(odb::dbMasterType::CORE);
        odb::dbMTerm::create(
            master, "D", odb::dbIoType::INPUT, odb::dbSigType::SIGNAL);
        odb::dbMTerm::create(
            master, "CK", odb::dbIoType::INPUT, odb::dbSigType::CLOCK);
        odb::dbMTerm::create(
            master, "Q", odb::dbIoType::OUTPUT, odb::dbSigType::SIGNAL);
        odb::dbMTerm::create(
            master, "QN", odb::dbIoType::OUTPUT, odb::dbSigType::SIGNAL);
        odb::dbMTerm::create(master, "EXTRA", io_type, odb::dbSigType::SIGNAL);
        master->setFrozen();

        // Link this synthetic LEF master to Nangate45's DFF_X1 Liberty cell.
        sta_->getDbNetwork()->readLefAfter(test_lib);
        makeInst(block_, master, inst_name, {});
      };

  make_unsupported_register(
      "dff_inout_lib", "g_dff_inout", odb::dbIoType::INOUT);
  make_unsupported_register(
      "dff_feedthru_lib", "g_dff_feedthru", odb::dbIoType::FEEDTHRU);

  boost::json::object cells = fullCells();
  for (const char* inst : {"g_dff_inout", "g_dff_feedthru"}) {
    auto& cell = cells.at(inst).as_object();
    EXPECT_FALSE(cell.contains("gate_kind")) << inst;
    EXPECT_TRUE(cell.at("connections").as_object().contains("EXTRA")) << inst;
  }
}

TEST_F(SchematicHandlerTest, RegistersMatchInvertedStateExpressions)
{
  makeGate("DFF_X1",
           "g_dff",
           {
               {.net_name = "d", .term_name = "D"},
               {.net_name = "clk", .term_name = "CK"},
               {.net_name = "q", .term_name = "Q"},
               {.net_name = "qn", .term_name = "QN"},
           });
  sta::LibertyCell* liberty_cell
      = sta_->getDbNetwork()->libertyCell(block_->findInst("g_dff"));
  ASSERT_NE(liberty_cell, nullptr);
  ASSERT_EQ(liberty_cell->sequentials().size(), 1);
  const sta::Sequential& sequential = liberty_cell->sequentials().front();

  for (const bool invert_q : {false, true}) {
    SCOPED_TRACE(invert_q);
    delete liberty_cell->findLibertyPort("Q")->function();
    liberty_cell->findLibertyPort("Q")->setFunction(
        invert_q ? sta::FuncExpr::makeNot(
                       sta::FuncExpr::makePort(sequential.outputInv()))
                 : sta::FuncExpr::makePort(sequential.output()));
    delete liberty_cell->findLibertyPort("QN")->function();
    liberty_cell->findLibertyPort("QN")->setFunction(
        invert_q ? sta::FuncExpr::makePort(sequential.outputInv())
                 : sta::FuncExpr::makeNot(
                       sta::FuncExpr::makePort(sequential.output())));

    const auto cells = fullCells();
    const auto& cell = cells.at("g_dff").as_object();
    ASSERT_TRUE(cell.contains("gate_kind"));
    EXPECT_EQ(cell.at("gate_kind").as_string(), "dff");
    const auto& ports = cell.at("gate_ports").as_object();
    EXPECT_EQ(ports.at("Q").as_string(), "Q");
    EXPECT_EQ(ports.at("QN").as_string(), "QN");
  }
}

TEST_F(SchematicHandlerTest, InvertingOnlyRegisterOutputUsesQnPort)
{
  odb::dbLib* test_lib
      = odb::dbLib::create(getDb(), "qn_only_lib", getDb()->getTech());
  odb::dbMaster* master = odb::dbMaster::create(test_lib, "DFF_X1");
  master->setWidth(1000);
  master->setHeight(1000);
  master->setType(odb::dbMasterType::CORE);
  odb::dbMTerm::create(
      master, "D", odb::dbIoType::INPUT, odb::dbSigType::SIGNAL);
  odb::dbMTerm::create(
      master, "CK", odb::dbIoType::INPUT, odb::dbSigType::CLOCK);
  odb::dbMTerm::create(
      master, "QN", odb::dbIoType::OUTPUT, odb::dbSigType::SIGNAL);
  master->setFrozen();
  sta_->getDbNetwork()->readLefAfter(test_lib);
  odb::dbInst* inst = makeInst(block_, master, "g_qn", {});
  sta::LibertyCell* liberty_cell = sta_->getDbNetwork()->libertyCell(inst);
  ASSERT_NE(liberty_cell, nullptr);
  ASSERT_EQ(liberty_cell->sequentials().size(), 1);
  delete liberty_cell->findLibertyPort("QN")->function();
  liberty_cell->findLibertyPort("QN")->setFunction(sta::FuncExpr::makeNot(
      sta::FuncExpr::makePort(liberty_cell->sequentials().front().output())));

  const auto cells = fullCells();
  const auto& cell = cells.at("g_qn").as_object();
  ASSERT_TRUE(cell.contains("gate_kind"));
  EXPECT_EQ(cell.at("gate_kind").as_string(), "dff");
  const auto& ports = cell.at("gate_ports").as_object();
  EXPECT_FALSE(ports.contains("Q"));
  EXPECT_EQ(ports.at("QN").as_string(), "QN");
}

TEST_F(SchematicHandlerTest, RegistersWithCompoundStateOutputsStayBoxes)
{
  makeGate("DFF_X1",
           "g_dff",
           {
               {.net_name = "d", .term_name = "D"},
               {.net_name = "clk", .term_name = "CK"},
               {.net_name = "q", .term_name = "Q"},
               {.net_name = "qn", .term_name = "QN"},
           });
  sta::LibertyCell* liberty_cell
      = sta_->getDbNetwork()->libertyCell(block_->findInst("g_dff"));
  ASSERT_NE(liberty_cell, nullptr);
  ASSERT_EQ(liberty_cell->sequentials().size(), 1);
  delete liberty_cell->findLibertyPort("Q")->function();
  liberty_cell->findLibertyPort("Q")->setFunction(sta::FuncExpr::makeAnd(
      sta::FuncExpr::makePort(liberty_cell->sequentials().front().output()),
      sta::FuncExpr::makePort(liberty_cell->findLibertyPort("D"))));

  const auto cells = fullCells();
  EXPECT_FALSE(cells.at("g_dff").as_object().contains("gate_kind"));
  EXPECT_TRUE(cells.at("g_dff")
                  .as_object()
                  .at("connections")
                  .as_object()
                  .contains("Q"));
}

TEST_F(SchematicHandlerTest, SchematicPathUsesRequestedInstances)
{
  makeGate("BUF_X1",
           "g_buf",
           {
               {.net_name = "i", .term_name = "A"},
               {.net_name = "o", .term_name = "Z"},
           });
  makeGate("INV_X1",
           "g_inv",
           {
               {.net_name = "i", .term_name = "A"},
               {.net_name = "o", .term_name = "ZN"},
           });

  WebSocketRequest req;
  req.id = 2;
  req.type = WebSocketRequest::kSchematicPath;
  req.json = parseObj(R"({"inst_names":["g_buf","missing"]})");
  auto resp = handler_->handleSchematicPath(req);
  ASSERT_EQ(resp.type, WebSocketResponse::kJson) << payloadStr(resp);
  const boost::json::object top = schematicTop(resp);
  const auto& cells = top.at("cells").as_object();
  EXPECT_EQ(cells.size(), 1);
  EXPECT_TRUE(cells.contains("g_buf"));
}

// emitSchematicCell draws no supply pins, so cones and paths must not emit
// their nets or ports either: they would show with nothing attached.
TEST_F(SchematicHandlerTest, SupplyNetsStayOutOfConesAndPaths)
{
  makeGate("INV_X1",
           "g_inv",
           {
               {.net_name = "in", .term_name = "A"},
               {.net_name = "out", .term_name = "ZN"},
               {.net_name = "VDD", .term_name = "VDD"},
               {.net_name = "VSS", .term_name = "VSS"},
           });
  makeBTerm(block_, "VDD");
  makeBTerm(block_, "VSS");

  WebSocketRequest cone;
  cone.id = 1;
  cone.type = WebSocketRequest::kSchematicCone;
  cone.json
      = parseObj(R"({"inst_name":"g_inv","fanin_depth":0,"fanout_depth":0})");
  WebSocketRequest path;
  path.id = 2;
  path.type = WebSocketRequest::kSchematicPath;
  path.json = parseObj(R"({"inst_names":["g_inv"]})");
  for (const WebSocketResponse& resp : {
           handler_->handleSchematicCone(cone),
           handler_->handleSchematicPath(path),
       }) {
    ASSERT_EQ(resp.type, WebSocketResponse::kJson) << payloadStr(resp);
    const boost::json::object top = schematicTop(resp);
    const auto& nets = top.at("netnames").as_object();
    EXPECT_EQ(nets.size(), 2);
    EXPECT_TRUE(nets.contains("in"));
    EXPECT_TRUE(nets.contains("out"));
    EXPECT_TRUE(top.at("ports").as_object().empty());
  }
}

class TimingHighlightHandlerTest : public SchematicHandlerTest
{
 protected:
  void SetUp() override
  {
    SchematicHandlerTest::SetUp();
    std::vector<odb::dbInst*> flops;
    for (int path = 0; path < 3; ++path) {
      const std::string prefix = "path" + std::to_string(path);
      const std::string input = prefix + "_in";
      std::string net = prefix + "_0";
      tst::InstOptions options;
      options.status = odb::dbPlacementStatus::PLACED;
      options.location = odb::Point(1000, 10000 * (path + 1));
      options.iterms = {
          {.net_name = input.c_str(), .term_name = "D"},
          {.net_name = "clk", .term_name = "CK"},
          {.net_name = net.c_str(), .term_name = "Q"},
      };
      flops.push_back(makeInst(block_,
                               lib_->findMaster("DFF_X1"),
                               (prefix + "_launch").c_str(),
                               options));
      // Independent chains have distinct slack and layout locations, so a
      // wrong path index cannot accidentally produce the same overlay.
      const int buffers = 1 + 2 * path;
      for (int buffer = 0; buffer < buffers; ++buffer) {
        const std::string output = prefix + "_" + std::to_string(buffer + 1);
        options.location = odb::Point(5000 * (buffer + 1), 10000 * (path + 1));
        options.iterms = {
            {.net_name = net.c_str(), .term_name = "A"},
            {.net_name = output.c_str(), .term_name = "Z"},
        };
        makeInst(block_,
                 lib_->findMaster("BUF_X1"),
                 (prefix + "_buf" + std::to_string(buffer)).c_str(),
                 options);
        net = output;
      }
      const std::string output = prefix + "_out";
      options.location = odb::Point(5000 * (buffers + 1), 10000 * (path + 1));
      options.iterms = {
          {.net_name = net.c_str(), .term_name = "D"},
          {.net_name = "clk", .term_name = "CK"},
          {.net_name = output.c_str(), .term_name = "Q"},
      };
      flops.push_back(makeInst(block_,
                               lib_->findMaster("DFF_X1"),
                               (prefix + "_capture").c_str(),
                               options));
    }
    sta_->postReadDef(block_);
    auto* network = sta_->getDbNetwork();
    network->setBlock(block_);
    sta::PinSet clock_pins(network);
    for (odb::dbInst* flop : flops) {
      clock_pins.insert(network->dbToSta(flop->findITerm("CK")));
    }
    sta::FloatSeq waveform{0.0f, 0.5e-9f};
    sta_->makeClock(
        "clk", clock_pins, false, 1.0e-9f, waveform, "", sta_->cmdMode());
    timing_report_ = std::make_shared<TimingReport>(getSta());
    timing_handler_
        = std::make_unique<TimingHandler>(gen_, timing_report_, tcl_eval_);
  }

  // The pins and clocks a timing_highlight request names `path` by.
  static void setHighlightKey(boost::json::object& json,
                              const TimingPathSummary& path)
  {
    json["start_pin"] = path.start_pin;
    json["end_pin"] = path.end_pin;
    json["start_clk"] = path.start_clk;
    json["end_clk"] = path.end_clk;
  }

  // handleTimingHighlight left exactly these shapes in `state`.
  static void expectHighlight(const SessionState& state,
                              const std::vector<ColoredRect>& rects,
                              const std::vector<FlightLine>& lines)
  {
    ASSERT_EQ(state.timing_rects.size(), rects.size());
    for (size_t i = 0; i < rects.size(); ++i) {
      EXPECT_EQ(state.timing_rects[i].rect, rects[i].rect);
      EXPECT_EQ(state.timing_rects[i].color, rects[i].color);
      EXPECT_EQ(state.timing_rects[i].layer, rects[i].layer);
      EXPECT_EQ(state.timing_rects[i].filled, rects[i].filled);
    }
    ASSERT_EQ(state.timing_lines.size(), lines.size());
    for (size_t i = 0; i < lines.size(); ++i) {
      EXPECT_EQ(state.timing_lines[i].p1, lines[i].p1);
      EXPECT_EQ(state.timing_lines[i].p2, lines[i].p2);
      EXPECT_EQ(state.timing_lines[i].color, lines[i].color);
    }
  }

  std::shared_ptr<TimingReport> timing_report_;
  std::unique_ptr<TimingHandler> timing_handler_;
};

TEST_F(TimingHighlightHandlerTest, HistogramWindowHighlightsTheReportedPath)
{
  const auto paths = timing_report_->getReport(true);
  ASSERT_EQ(paths.size(), 3);
  ASSERT_LT(paths[0].slack, paths[1].slack);
  ASSERT_LT(paths[1].slack, paths[2].slack);
  const float slack_min = (paths[0].slack + paths[1].slack) / 2;
  const float slack_max = (paths[1].slack + paths[2].slack) / 2;
  const auto filtered
      = timing_report_->getReport(true, 1, slack_min, slack_max);
  ASSERT_EQ(filtered.size(), 1);
  ASSERT_EQ(filtered.front().end_pin, paths[1].end_pin);
  ASSERT_NE(filtered.front().end_pin, paths.front().end_pin);

  WebSocketRequest req;
  req.id = 1;
  req.type = WebSocketRequest::kTimingReport;
  req.json = {
      {"is_setup", true},
      {"max_paths", 1},
      {"slack_min", slack_min},
      {"slack_max", slack_max},
      {"unconstrained", false},
  };
  const auto report_response = timing_handler_->handleTimingReport(req);
  ASSERT_EQ(report_response.type, WebSocketResponse::kJson)
      << payloadStr(report_response);
  const auto report_json = boost::json::parse(payloadStr(report_response));
  const auto& reported_paths = report_json.as_object().at("paths").as_array();
  ASSERT_EQ(reported_paths.size(), 1);
  EXPECT_EQ(reported_paths.front().as_object().at("end_pin").as_string(),
            filtered.front().end_pin);

  req.type = WebSocketRequest::kTimingHighlight;
  req.json["path_index"] = 0;
  setHighlightKey(req.json, filtered.front());
  for (const bool stage : {false, true}) {
    SCOPED_TRACE(stage);
    std::vector<ColoredRect> expected_rects;
    std::vector<FlightLine> expected_lines;
    collectTimingPathShapes(
        gen_->chiplets(), filtered.front(), expected_rects, expected_lines);
    ASSERT_FALSE(expected_lines.empty());
    if (stage) {
      req.json["pin_name"] = filtered.front().end_pin;
      const size_t path_lines = expected_lines.size();
      collectTimingStageShapes(gen_->chiplets(),
                               filtered.front(),
                               filtered.front().end_pin,
                               kTimingStageColor,
                               expected_rects,
                               expected_lines);
      ASSERT_GT(expected_lines.size(), path_lines);
    }

    SessionState state;
    const auto response = timing_handler_->handleTimingHighlight(req, state);
    ASSERT_EQ(response.type, WebSocketResponse::kJson) << payloadStr(response);
    expectHighlight(state, expected_rects, expected_lines);
  }
}

TEST_F(TimingHighlightHandlerTest, HighlightHonorsTheReportPathLimit)
{
  const auto paths = timing_report_->getReport(true);
  ASSERT_EQ(paths.size(), 3);
  WebSocketRequest req;
  req.id = 1;
  req.type = WebSocketRequest::kTimingHighlight;
  req.json = {{"is_setup", true}, {"max_paths", 1}, {"path_index", 1}};
  setHighlightKey(req.json, paths[1]);
  SessionState state;
  const auto response = timing_handler_->handleTimingHighlight(req, state);
  ASSERT_EQ(response.type, WebSocketResponse::kJson) << payloadStr(response);
  EXPECT_TRUE(state.timing_rects.empty());
  EXPECT_TRUE(state.timing_lines.empty());
}

TEST_F(TimingHighlightHandlerTest, PinsSelectThePathWhenTheIndexIsStale)
{
  const auto paths = timing_report_->getReport(true);
  ASSERT_EQ(paths.size(), 3);
  std::vector<ColoredRect> expected_rects;
  std::vector<FlightLine> expected_lines;
  collectTimingPathShapes(
      gen_->chiplets(), paths[1], expected_rects, expected_lines);
  ASSERT_FALSE(expected_lines.empty());

  // Index 0 is a different path in this report; the pins must win.
  WebSocketRequest req;
  req.id = 1;
  req.type = WebSocketRequest::kTimingHighlight;
  req.json = {{"is_setup", true}, {"path_index", 0}};
  setHighlightKey(req.json, paths[1]);
  SessionState state;
  auto response = timing_handler_->handleTimingHighlight(req, state);
  ASSERT_EQ(response.type, WebSocketResponse::kJson) << payloadStr(response);
  expectHighlight(state, expected_rects, expected_lines);

  // Pins that are not in the report highlight nothing rather than the index.
  req.json["end_pin"] = "no_such_pin";
  response = timing_handler_->handleTimingHighlight(req, state);
  ASSERT_EQ(response.type, WebSocketResponse::kJson) << payloadStr(response);
  EXPECT_TRUE(state.timing_rects.empty());
  EXPECT_TRUE(state.timing_lines.empty());
}

// A register two clocks capture has a path per clock with the same pins, so the
// pins alone must not pick a path: the clocks have to match too.
TEST_F(TimingHighlightHandlerTest, ClocksMustMatchAsWellAsPins)
{
  const auto paths = timing_report_->getReport(true);
  ASSERT_EQ(paths.size(), 3);
  std::vector<ColoredRect> expected_rects;
  std::vector<FlightLine> expected_lines;
  collectTimingPathShapes(
      gen_->chiplets(), paths[1], expected_rects, expected_lines);
  ASSERT_FALSE(expected_lines.empty());

  WebSocketRequest req;
  req.id = 1;
  req.type = WebSocketRequest::kTimingHighlight;
  req.json = {{"is_setup", true}, {"path_index", 1}};
  setHighlightKey(req.json, paths[1]);
  SessionState state;
  auto response = timing_handler_->handleTimingHighlight(req, state);
  ASSERT_EQ(response.type, WebSocketResponse::kJson) << payloadStr(response);
  expectHighlight(state, expected_rects, expected_lines);

  for (const char* clock_key : {"start_clk", "end_clk"}) {
    SCOPED_TRACE(clock_key);
    setHighlightKey(req.json, paths[1]);
    req.json[clock_key] = "other_clk";
    response = timing_handler_->handleTimingHighlight(req, state);
    ASSERT_EQ(response.type, WebSocketResponse::kJson) << payloadStr(response);
    EXPECT_TRUE(state.timing_rects.empty());
    EXPECT_TRUE(state.timing_lines.empty());
  }
}

class ChipletSchematicHandlerTest : public SchematicHandlerTest
{
 protected:
  void SetUp() override
  {
    SchematicHandlerTest::SetUp();
    odb::dbMaster* buffer = lib_->findMaster("BUF_X1");
    ASSERT_NE(buffer, nullptr);
    tst::InstOptions options;
    options.iterms = {
        {.net_name = "in", .term_name = "A"},
        {.net_name = "out", .term_name = "Z"},
    };
    makeInst(block_, buffer, "buf", options);
    makeBTerm(block_, "in");
    tst::BTermOptions output_options;
    output_options.io_type = odb::dbIoType::OUTPUT;
    makeBTerm(block_, "out", output_options);

    odb::dbChip* other
        = odb::dbChip::create(getDb(), getDb()->getTech(), "other");
    odb::dbBlock* other_block = odb::dbBlock::create(other, "other_top");
    other_block->setDieArea(odb::Rect(0, 0, 100000, 100000));
    other_buffer_ = makeInst(other_block, buffer, "buf", options);
    makeBTerm(other_block, "in");
    makeBTerm(other_block, "out", output_options);

    // A flattened local name must not claim a request for the other die,
    // including when that die has no instance with the requested local name.
    makeGate("INV_X1",
             "die1/buf",
             {
                 {.net_name = "decoy_in", .term_name = "A"},
                 {.net_name = "decoy_out", .term_name = "ZN"},
             });
    makeGate("INV_X1",
             "die1/missing",
             {
                 {.net_name = "decoy_in", .term_name = "A"},
                 {.net_name = "decoy_out", .term_name = "ZN"},
             });

    odb::dbChip* root = odb::dbChip::create(
        getDb(), nullptr, "root", odb::dbChip::ChipType::HIER);
    odb::dbChipInst::create(root, chip_, "die0");
    odb::dbChipInst::create(root, other, "die1")
        ->setLoc(odb::Point3D(kOtherOffsetX, kOtherOffsetY, 0));
    // die2 places die0's chip again: the two share its block, and so its
    // instances, nets and ports, which only the name tells apart.
    odb::dbChipInst::create(root, chip_, "die2")
        ->setLoc(odb::Point3D(kRepeatOffsetX, kRepeatOffsetY, 0));
    getDb()->setTopChip(root);

    gen_ = std::make_shared<TileGenerator>(getDb(), getSta(), getLogger());
    handler_ = std::make_unique<SelectHandler>(gen_, tcl_eval_);
    // An inspect resolves its instance through the process-global descriptor
    // registry, which owns what it holds, so this is heap-allocated.
    web::DescriptorRegistry::instance()->registerDescriptor<odb::dbInst*>(
        new TestInstDescriptor);
  }

  void TearDown() override
  {
    web::DescriptorRegistry::instance()->unregisterDescriptor<odb::dbInst*>();
    SchematicHandlerTest::TearDown();
  }

  // The "bbox" an inspect payload reports, or an empty Rect without one.
  static odb::Rect responseBBox(const WebSocketResponse& resp)
  {
    const auto json = parseObj(payloadStr(resp));
    if (!json.contains("bbox")) {
      return {};
    }
    const auto& bbox = json.at("bbox").as_array();
    return {bbox[0].to_number<int>(),
            bbox[1].to_number<int>(),
            bbox[2].to_number<int>(),
            bbox[3].to_number<int>()};
  }

  // Where die1 places other_buffer_, which is what a highlight of it shows.
  odb::Rect otherBufferWorldRect() const
  {
    odb::Rect rect = other_buffer_->getBBox()->getBox();
    rect.moveDelta(kOtherOffsetX, kOtherOffsetY);
    return rect;
  }

  // A schematic_path of each die's "buf" keeps the dies apart: every die gets
  // its own cell, "in" and "out" nets and ports, none sharing a bit.
  void expectPathKeepsDiesApart(const std::string& inst_names,
                                const std::vector<std::string>& dies)
  {
    WebSocketRequest req;
    req.id = 3;
    req.type = WebSocketRequest::kSchematicPath;
    req.json = parseObj(R"({"inst_names":)" + inst_names + "}");
    const auto resp = handler_->handleSchematicPath(req);
    ASSERT_EQ(resp.type, WebSocketResponse::kJson) << payloadStr(resp);
    const boost::json::object top = schematicTop(resp);
    const auto& cells = top.at("cells").as_object();
    ASSERT_EQ(cells.size(), dies.size());
    const auto& ports = top.at("ports").as_object();
    const auto& nets = top.at("netnames").as_object();
    EXPECT_EQ(ports.size(), 2 * dies.size());
    EXPECT_EQ(nets.size(), 2 * dies.size());

    std::set<int> bits;
    for (const std::string& die : dies) {
      ASSERT_TRUE(cells.contains(die + "/buf"));
      const auto& cell = cells.at(die + "/buf").as_object();
      EXPECT_EQ(cell.at("type").as_string(), "BUF_X1");
      const auto& connections = cell.at("connections").as_object();
      for (const auto& [net, pin] :
           {std::pair{"in", "A"}, std::pair{"out", "Z"}}) {
        const int bit = connections.at(pin).as_array().front().to_number<int>();
        EXPECT_TRUE(bits.insert(bit).second);
        ASSERT_TRUE(ports.contains(die + "/" + net));
        ASSERT_TRUE(nets.contains(die + "/" + net));
        EXPECT_EQ(ports.at(die + "/" + net)
                      .as_object()
                      .at("bits")
                      .as_array()
                      .front()
                      .to_number<int>(),
                  bit);
        EXPECT_EQ(nets.at(die + "/" + net)
                      .as_object()
                      .at("bits")
                      .as_array()
                      .front()
                      .to_number<int>(),
                  bit);
      }
    }
  }

  static constexpr int kOtherOffsetX = 400000;
  static constexpr int kOtherOffsetY = 250000;
  static constexpr int kRepeatOffsetX = 800000;
  static constexpr int kRepeatOffsetY = 500000;
  odb::dbInst* other_buffer_ = nullptr;
};

TEST_F(ChipletSchematicHandlerTest, PathKeepsSameNamedCellsAndNetsDistinct)
{
  ASSERT_EQ(gen_->getBlock(), nullptr);
  expectPathKeepsDiesApart(
      R"(["die0/buf","die1/buf","die1/missing","unknown/buf"])",
      {"die0", "die1"});
}

// Two placements of one chip share its instances and nets, yet a path through
// both draws each placement's own, as for two different chips.
TEST_F(ChipletSchematicHandlerTest, PathKeepsBothPlacementsOfAChipApart)
{
  expectPathKeepsDiesApart(R"(["die0/buf","die2/buf"])", {"die0", "die2"});
}

TEST_F(ChipletSchematicHandlerTest, ConeResolvesTheQualifiedInstance)
{
  WebSocketRequest req;
  req.id = 4;
  req.type = WebSocketRequest::kSchematicCone;
  req.json = parseObj(
      R"({"inst_name":"die1/buf","fanin_depth":0,"fanout_depth":0})");
  const auto resp = handler_->handleSchematicCone(req);
  ASSERT_EQ(resp.type, WebSocketResponse::kJson) << payloadStr(resp);
  const boost::json::object top = schematicTop(resp);
  const auto& cells = top.at("cells").as_object();
  ASSERT_EQ(cells.size(), 1);
  ASSERT_TRUE(cells.contains("die1/buf"));
  EXPECT_EQ(cells.at("die1/buf").as_object().at("type").as_string(), "BUF_X1");
}

// Selecting an instance in the layout names it by its chip-inst's full path
// from the root, which is what the schematic then requests.
TEST_F(ChipletSchematicHandlerTest, ConeResolvesTheLayoutsFullPathName)
{
  const std::vector<ChipletNode>& chiplets = gen_->chiplets();
  const auto die1 = std::ranges::find_if(
      chiplets, [](const ChipletNode& node) { return node.name == "die1"; });
  ASSERT_NE(die1, chiplets.end());
  ASSERT_NE(die1->path, die1->name);

  WebSocketRequest req;
  req.id = 4;
  req.type = WebSocketRequest::kSchematicCone;
  req.json = parseObj(R"({"inst_name":")" + die1->path
                      + R"(/buf","fanin_depth":0,"fanout_depth":0})");
  const auto resp = handler_->handleSchematicCone(req);
  ASSERT_EQ(resp.type, WebSocketResponse::kJson) << payloadStr(resp);
  const boost::json::object top = schematicTop(resp);
  const auto& cells = top.at("cells").as_object();
  ASSERT_EQ(cells.size(), 1);
  EXPECT_TRUE(cells.contains("die1/buf"));
}

// A cone is named in the placement it was requested in, cells, nets and ports
// alike, not after whichever placement of the chip comes first.
TEST_F(ChipletSchematicHandlerTest, ConeNamesTheRequestedPlacementOfAChip)
{
  for (const std::string die : {"die0", "die2"}) {
    WebSocketRequest req;
    req.id = 14;
    req.type = WebSocketRequest::kSchematicCone;
    req.json = parseObj(R"({"inst_name":")" + die
                        + R"(/buf","fanin_depth":0,"fanout_depth":0})");
    const auto resp = handler_->handleSchematicCone(req);
    ASSERT_EQ(resp.type, WebSocketResponse::kJson) << payloadStr(resp);
    const boost::json::object top = schematicTop(resp);
    const auto& cells = top.at("cells").as_object();
    ASSERT_EQ(cells.size(), 1) << die;
    EXPECT_TRUE(cells.contains(die + "/buf")) << die;
    for (const char* kind : {"ports", "netnames"}) {
      const auto& names = top.at(kind).as_object();
      EXPECT_EQ(names.size(), 2) << die << " " << kind;
      EXPECT_TRUE(names.contains(die + "/in")) << die << " " << kind;
      EXPECT_TRUE(names.contains(die + "/out")) << die << " " << kind;
    }
  }
}

TEST_F(ChipletSchematicHandlerTest, ConeRejectsAnUnqualifiedInstance)
{
  WebSocketRequest req;
  req.id = 6;
  req.type = WebSocketRequest::kSchematicCone;
  req.json
      = parseObj(R"({"inst_name":"buf","fanin_depth":0,"fanout_depth":0})");
  const auto resp = handler_->handleSchematicCone(req);
  EXPECT_EQ(resp.type, WebSocketResponse::kError);
  EXPECT_NE(payloadStr(resp).find("Instance not found: buf"),
            std::string::npos);
}

TEST_F(ChipletSchematicHandlerTest, InspectResolvesTheQualifiedInstance)
{
  SessionState state;
  WebSocketRequest req;
  req.id = 5;
  req.type = WebSocketRequest::kSchematicInspect;
  req.json = parseObj(R"({"inst_name":"die1/buf"})");
  const auto resp = handler_->handleSchematicInspect(req, state);
  ASSERT_EQ(resp.type, WebSocketResponse::kJson) << payloadStr(resp);
  ASSERT_TRUE(state.current_inspected);
  EXPECT_EQ(std::any_cast<odb::dbInst*>(state.current_inspected.getObject()),
            other_buffer_);

  const odb::Rect expected = otherBufferWorldRect();
  const auto json = parseObj(payloadStr(resp));
  ASSERT_TRUE(json.contains("bbox")) << payloadStr(resp);
  const auto& bbox = json.at("bbox").as_array();
  ASSERT_EQ(bbox.size(), 4);
  EXPECT_EQ(odb::Rect(bbox[0].to_number<int>(),
                      bbox[1].to_number<int>(),
                      bbox[2].to_number<int>(),
                      bbox[3].to_number<int>()),
            expected);
  ASSERT_EQ(state.highlight_rects.size(), 1);
  EXPECT_EQ(state.highlight_rects.front(), expected);
}

// The inspected highlight is rebuilt on a "Flywires only" flip, after an edit
// marks the geometry stale, and by an inspector edit.  An instance inspected
// from the schematic has to keep its chiplet's transform through each of them
// rather than drop back to block-local coordinates.
TEST_F(ChipletSchematicHandlerTest, InspectHighlightKeepsTheChipletTransform)
{
  class EditableInstDescriptor : public TestInstDescriptor
  {
   public:
    Editors getEditors(const std::any&) const override
    {
      Editors editors;
      editors.emplace("Dont Touch",
                      makeEditor([](const std::any&) { return true; }));
      return editors;
    }
  };
  // Swap the fixture's descriptor for one with an editor; TearDown removes it.
  auto* registry = web::DescriptorRegistry::instance();
  registry->unregisterDescriptor<odb::dbInst*>();
  registry->registerDescriptor<odb::dbInst*>(new EditableInstDescriptor);

  SessionState state;
  WebSocketRequest req;
  req.id = 7;
  req.type = WebSocketRequest::kSchematicInspect;
  req.json = parseObj(R"({"inst_name":"die1/buf"})");
  const auto resp = handler_->handleSchematicInspect(req, state);
  ASSERT_EQ(resp.type, WebSocketResponse::kJson) << payloadStr(resp);

  const odb::Rect expected = otherBufferWorldRect();
  const auto expect_world_highlight = [&](const char* after) {
    std::scoped_lock<std::mutex> lock(state.selection_mutex);
    ASSERT_EQ(state.highlight_rects.size(), 1) << after;
    EXPECT_EQ(state.highlight_rects.front(), expected) << after;
  };
  expect_world_highlight("the inspect");

  TileHandler tiles(gen_);
  WebSocketRequest overlay;
  overlay.id = 8;
  overlay.type = WebSocketRequest::kOverlayTile;
  overlay.json = parseObj(R"({"z":0,"x":0,"y":0,"flywires_only":true})");
  auto overlay_resp = tiles.handleOverlayTile(overlay, state);
  ASSERT_NE(overlay_resp.type, WebSocketResponse::kError)
      << payloadStr(overlay_resp);
  expect_world_highlight("a Flywires only flip");

  state.highlight_geometry_stale = true;
  overlay_resp = tiles.handleOverlayTile(overlay, state);
  ASSERT_NE(overlay_resp.type, WebSocketResponse::kError)
      << payloadStr(overlay_resp);
  EXPECT_FALSE(state.highlight_geometry_stale);
  expect_world_highlight("a geometry-stale rebuild");

  WebSocketRequest edit;
  edit.id = 9;
  edit.type = WebSocketRequest::kSetProperty;
  edit.json = parseObj(R"({"name":"Dont Touch","value":true})");
  const auto edit_resp = handler_->handleSetProperty(edit, state);
  ASSERT_EQ(edit_resp.type, WebSocketResponse::kJson) << payloadStr(edit_resp);
  EXPECT_EQ(parseObj(payloadStr(edit_resp)).at("ok").as_int64(), 1);
  expect_world_highlight("an inspector edit");
}

// Re-inspecting an instance inspected from the schematic (a units toggle does)
// and returning to it with the inspector's Back keep its chiplet's transform,
// while a link target in between is inspected without it.
TEST_F(ChipletSchematicHandlerTest, InspectorNavigationKeepsTheChipletTransform)
{
  // Declared before `state`, whose selections point at them.
  FakeDescriptor link_descriptor;
  FakeInspectable link_target{
      .name = "link",
      .type = "Fake",
      .bbox = {10, 20, 30, 40},
      .properties = {},
  };

  SessionState state;
  WebSocketRequest req;
  req.id = 10;
  req.type = WebSocketRequest::kSchematicInspect;
  req.json = parseObj(R"({"inst_name":"die1/buf"})");
  const auto resp = handler_->handleSchematicInspect(req, state);
  ASSERT_EQ(resp.type, WebSocketResponse::kJson) << payloadStr(resp);

  const odb::Rect expected = otherBufferWorldRect();
  const auto expect_highlight = [&](const odb::Rect& rect, const char* after) {
    std::scoped_lock<std::mutex> lock(state.selection_mutex);
    ASSERT_EQ(state.highlight_rects.size(), 1) << after;
    EXPECT_EQ(state.highlight_rects.front(), rect) << after;
  };

  WebSocketRequest inspect;
  inspect.id = 11;
  inspect.type = WebSocketRequest::kInspect;
  inspect.json = parseObj(R"({"select_id":-1})");
  auto inspect_resp = handler_->handleInspect(inspect, state);
  ASSERT_EQ(inspect_resp.type, WebSocketResponse::kJson)
      << payloadStr(inspect_resp);
  expect_highlight(expected, "a re-inspect");
  EXPECT_EQ(responseBBox(inspect_resp), expected) << "a re-inspect";

  {
    std::scoped_lock<std::mutex> lock(state.selectables_mutex);
    state.selectables = {web::Selected(&link_target, &link_descriptor)};
  }
  inspect.json = parseObj(R"({"select_id":0})");
  inspect_resp = handler_->handleInspect(inspect, state);
  ASSERT_EQ(inspect_resp.type, WebSocketResponse::kJson)
      << payloadStr(inspect_resp);
  expect_highlight(link_target.bbox, "a link to an unrelated object");

  WebSocketRequest back;
  back.id = 12;
  back.type = WebSocketRequest::kInspectBack;
  const auto back_resp = handler_->handleInspectBack(back, state);
  ASSERT_EQ(back_resp.type, WebSocketResponse::kJson) << payloadStr(back_resp);
  expect_highlight(expected, "the inspector's Back");
  EXPECT_EQ(responseBBox(back_resp), expected) << "the inspector's Back";
}

// An inspector link from a chiplet instance to another object in its block
// stays on that chiplet: the highlight, the hover outline, and the payload
// bbox all carry the placement's transform.
TEST_F(ChipletSchematicHandlerTest,
       InspectorLinkInTheSameBlockKeepsTheTransform)
{
  odb::dbMaster* buffer = lib_->findMaster("BUF_X1");
  ASSERT_NE(buffer, nullptr);
  odb::dbInst* neighbor = makeInst(other_buffer_->getBlock(), buffer, "buf2");
  neighbor->setLocation(20000, 30000);
  neighbor->setPlacementStatus(odb::dbPlacementStatus::PLACED);
  odb::Rect expected = neighbor->getBBox()->getBox();
  expected.moveDelta(kOtherOffsetX, kOtherOffsetY);

  SessionState state;
  WebSocketRequest req;
  req.id = 14;
  req.type = WebSocketRequest::kSchematicInspect;
  req.json = parseObj(R"({"inst_name":"die1/buf"})");
  const auto resp = handler_->handleSchematicInspect(req, state);
  ASSERT_EQ(resp.type, WebSocketResponse::kJson) << payloadStr(resp);

  {
    std::scoped_lock<std::mutex> lock(state.selectables_mutex);
    state.selectables
        = {web::DescriptorRegistry::instance()->makeSelected(neighbor)};
  }
  WebSocketRequest hover;
  hover.id = 15;
  hover.type = WebSocketRequest::kHover;
  hover.json = parseObj(R"({"select_id":0})");
  const auto hover_resp = handler_->handleHover(hover, state);
  ASSERT_EQ(hover_resp.type, WebSocketResponse::kJson)
      << payloadStr(hover_resp);
  {
    std::scoped_lock<std::mutex> lock(state.selection_mutex);
    ASSERT_EQ(state.hover_rects.size(), 1);
    EXPECT_EQ(state.hover_rects.front(), expected);
  }

  WebSocketRequest inspect;
  inspect.id = 16;
  inspect.type = WebSocketRequest::kInspect;
  inspect.json = parseObj(R"({"select_id":0})");
  const auto inspect_resp = handler_->handleInspect(inspect, state);
  ASSERT_EQ(inspect_resp.type, WebSocketResponse::kJson)
      << payloadStr(inspect_resp);
  EXPECT_EQ(responseBBox(inspect_resp), expected);
  std::scoped_lock<std::mutex> lock(state.selection_mutex);
  ASSERT_EQ(state.highlight_rects.size(), 1);
  EXPECT_EQ(state.highlight_rects.front(), expected);
}

// An instance clicked in the layout on a translated die keeps that die's
// transform when it is highlighted again later (here, by a re-inspect).
TEST_F(ChipletSchematicHandlerTest, LayoutClickRecordsTheChipletTransform)
{
  // The layout search only finds placed instances.
  other_buffer_->setPlacementStatus(odb::dbPlacementStatus::PLACED);
  const odb::Rect expected = otherBufferWorldRect();
  SessionState state;
  WebSocketRequest select;
  select.id = 17;
  select.type = WebSocketRequest::kSelect;
  select.json = parseObj(R"({"dbu_x":)" + std::to_string(expected.xCenter())
                         + R"(,"dbu_y":)" + std::to_string(expected.yCenter())
                         + R"(,"zoom":10,"visible_layers":[]})");
  const auto select_resp = handler_->handleSelect(select, state);
  ASSERT_EQ(select_resp.type, WebSocketResponse::kJson)
      << payloadStr(select_resp);
  ASSERT_TRUE(state.current_inspected) << payloadStr(select_resp);
  ASSERT_EQ(std::any_cast<odb::dbInst*>(state.current_inspected.getObject()),
            other_buffer_);

  WebSocketRequest inspect;
  inspect.id = 18;
  inspect.type = WebSocketRequest::kInspect;
  inspect.json = parseObj(R"({"select_id":-1})");
  const auto inspect_resp = handler_->handleInspect(inspect, state);
  ASSERT_EQ(inspect_resp.type, WebSocketResponse::kJson)
      << payloadStr(inspect_resp);
  EXPECT_EQ(responseBBox(inspect_resp), expected);
  std::scoped_lock<std::mutex> lock(state.selection_mutex);
  ASSERT_EQ(state.highlight_rects.size(), 1);
  EXPECT_EQ(state.highlight_rects.front(), expected);
}

// Two placements of one chip share its block, and so its instances: only the
// schematic name says which placement to highlight.
TEST_F(ChipletSchematicHandlerTest, InspectHighlightsTheNamedPlacementOfAChip)
{
  odb::dbInst* buffer = block_->findInst("buf");
  ASSERT_NE(buffer, nullptr);
  const odb::Rect local = buffer->getBBox()->getBox();
  const auto expect_highlight_at
      = [&](const std::string& name, int offset_x, int offset_y) {
          SessionState state;
          WebSocketRequest req;
          req.id = 13;
          req.type = WebSocketRequest::kSchematicInspect;
          req.json = parseObj(R"({"inst_name":")" + name + R"("})");
          const auto resp = handler_->handleSchematicInspect(req, state);
          ASSERT_EQ(resp.type, WebSocketResponse::kJson) << payloadStr(resp);
          ASSERT_EQ(state.highlight_rects.size(), 1) << name;
          odb::Rect expected = local;
          expected.moveDelta(offset_x, offset_y);
          EXPECT_EQ(state.highlight_rects.front(), expected) << name;
        };
  expect_highlight_at("die0/buf", 0, 0);  // die0 sits at the origin
  expect_highlight_at("die2/buf", kRepeatOffsetX, kRepeatOffsetY);
}

TEST_F(SchematicHandlerTest, AoiOaiGatesGetKindAndTerms)
{
  // AOI/OAI cells classify as compound gates with first-level term sizes.
  makeGate("AOI21_X1",
           "g_aoi21",
           {
               {.net_name = "a", .term_name = "A"},
               {.net_name = "b", .term_name = "B1"},
               {.net_name = "c", .term_name = "B2"},
           });
  makeGate("AOI22_X1",
           "g_aoi22",
           {
               {.net_name = "a", .term_name = "A1"},
               {.net_name = "b", .term_name = "A2"},
               {.net_name = "c", .term_name = "B1"},
               {.net_name = "d", .term_name = "B2"},
           });
  makeGate("OAI21_X1",
           "g_oai21",
           {
               {.net_name = "a", .term_name = "A"},
               {.net_name = "b", .term_name = "B1"},
               {.net_name = "c", .term_name = "B2"},
           });
  makeGate("AOI211_X1",
           "g_aoi211",
           {
               {.net_name = "a", .term_name = "A"},
               {.net_name = "b", .term_name = "B"},
               {.net_name = "c", .term_name = "C1"},
               {.net_name = "d", .term_name = "C2"},
           });

  boost::json::object cells = fullCells();

  // gate_terms groups the input pin names by first-level term; check the kind
  // and the per-term sizes.
  auto check =
      [&](const char* inst, const char* kind, std::vector<int> want_sizes) {
        auto& cell = cells.at(inst).as_object();
        EXPECT_EQ(std::string(cell.at("gate_kind").as_string()), kind) << inst;
        auto& terms = cell.at("gate_terms").as_array();
        std::vector<int> got;
        for (auto& t : terms) {
          got.push_back(static_cast<int>(t.as_array().size()));
        }
        std::ranges::sort(got);
        std::ranges::sort(want_sizes);
        EXPECT_EQ(got, want_sizes) << inst;
      };

  check("g_aoi21", "aoi", {2, 1});
  check("g_aoi22", "aoi", {2, 2});
  check("g_oai21", "oai", {2, 1});
  check("g_aoi211", "aoi", {2, 1, 1});

  // The groups carry the real input pin names, which the viewer uses to align
  // each input to its port.  AOI21 = !(A | (B1 & B2)).
  std::set<std::string> pins;
  for (auto& t : cells.at("g_aoi21").as_object().at("gate_terms").as_array()) {
    for (auto& p : t.as_array()) {
      pins.insert(std::string(p.as_string()));
    }
  }
  EXPECT_EQ(pins, (std::set<std::string>{"A", "B1", "B2"}));
}

TEST_F(SchematicHandlerTest, AoiGateKeepsMasterNameAndRealPins)
{
  makeGate("AOI21_X1",
           "g_aoi",
           {
               {.net_name = "a", .term_name = "A"},
               {.net_name = "b", .term_name = "B1"},
               {.net_name = "c", .term_name = "B2"},
           });

  boost::json::object cells = fullCells();
  auto& cell = cells.at("g_aoi").as_object();
  // The hint must not replace the real type or pin names.
  EXPECT_EQ(std::string(cell.at("type").as_string()), "AOI21_X1");
  auto& conns = cell.at("connections").as_object();
  EXPECT_TRUE(conns.contains("A"));
  EXPECT_TRUE(conns.contains("B1"));
  EXPECT_TRUE(conns.contains("B2"));
}

TEST_F(SchematicHandlerTest, NestedInversionStillClassifies)
{
  // Higher drive-strength variants can model the output with stacked inverters,
  // so the Liberty function is nested NOTs, e.g. AOI211_X4 is
  // !(!(!(((C1 & C2) | B) | A))).  Classification must peel all the inversions
  // (odd count -> inverting) and still recognise the AOI211, not fall back to a
  // box like a single-peel would.
  makeGate("AOI211_X4",
           "g_aoi211x4",
           {
               {.net_name = "a", .term_name = "C1"},
               {.net_name = "b", .term_name = "C2"},
               {.net_name = "c", .term_name = "B"},
               {.net_name = "d", .term_name = "A"},
           });

  boost::json::object cells = fullCells();
  auto& cell = cells.at("g_aoi211x4").as_object();
  EXPECT_EQ(std::string(cell.at("gate_kind").as_string()), "aoi");

  std::vector<int> got;
  for (auto& t : cell.at("gate_terms").as_array()) {
    got.push_back(static_cast<int>(t.as_array().size()));
  }
  std::ranges::sort(got);
  EXPECT_EQ(got, (std::vector<int>{1, 1, 2}));
}

TEST_F(SchematicHandlerTest, DanglingPortsStillEmitted)
{
  // An instance whose pins are all unconnected must still emit every port with
  // a connection bit, so netlistsvg draws the full symbol (with dangling stubs)
  // instead of collapsing the cell to a bare name label with no shape.  The
  // synthetic bits stand in for the missing nets and must be distinct.
  makeGate("AND2_X1", "g_dangling", {});

  boost::json::object cells = fullCells();
  auto& cell = cells.at("g_dangling").as_object();

  // The gate is still classified from its Liberty function regardless of
  // connectivity.
  EXPECT_EQ(std::string(cell.at("gate_kind").as_string()), "and");

  auto& dirs = cell.at("port_directions").as_object();
  EXPECT_EQ(std::string(dirs.at("A1").as_string()), "input");
  EXPECT_EQ(std::string(dirs.at("A2").as_string()), "input");
  EXPECT_EQ(std::string(dirs.at("ZN").as_string()), "output");

  auto& conns = cell.at("connections").as_object();
  ASSERT_TRUE(conns.contains("A1"));
  ASSERT_TRUE(conns.contains("A2"));
  ASSERT_TRUE(conns.contains("ZN"));

  // Power/ground pins must not leak into the schematic as dangling stubs; only
  // the three signal pins are emitted.
  EXPECT_FALSE(dirs.contains("VDD"));
  EXPECT_FALSE(dirs.contains("VSS"));
  EXPECT_EQ(dirs.size(), 3u);
  EXPECT_EQ(conns.size(), 3u);

  // Each dangling pin gets its own synthetic bit id (no two pins share a net).
  std::set<int64_t> bits;
  for (const char* pin : {"A1", "A2", "ZN"}) {
    auto& arr = conns.at(pin).as_array();
    ASSERT_EQ(arr.size(), 1u) << pin;
    bits.insert(arr.at(0).as_int64());
  }
  EXPECT_EQ(bits.size(), 3u);
}

TEST_F(SchematicHandlerTest, MuxAndUnknownCellsHaveNoKindHint)
{
  // A MUX is not an AOI/OAI (its terms contain an inverted select), so it stays
  // a plain box.
  makeGate("MUX2_X1",
           "g_mux",
           {
               {.net_name = "a", .term_name = "A"},
               {.net_name = "b", .term_name = "B"},
               {.net_name = "s", .term_name = "S"},
           });

  boost::json::object cells = fullCells();
  auto& cell = cells.at("g_mux").as_object();
  EXPECT_EQ(std::string(cell.at("type").as_string()), "MUX2_X1");
  EXPECT_FALSE(cell.contains("gate_kind"));
}

// ─── Render cancellation (issue #10463 perf) ─────────────────────────────

TEST_F(TileHandlerTest, CancelSkipsQueuedTileRender)
{
  // Client abandons request id=99 (it panned/zoomed away).
  WebSocketRequest cancel;
  cancel.id = 200;
  cancel.type = WebSocketRequest::kCancel;
  cancel.json = parseObj(R"({"cancel_id":99})");
  auto ack = handler_->handleCancel(cancel, state_);
  EXPECT_EQ(ack.type, WebSocketResponse::kJson);

  // The matching queued tile render is skipped (best-effort).
  WebSocketRequest tile;
  tile.id = 99;
  tile.type = WebSocketRequest::kTile;
  tile.json
      = parseObj(R"({"layer":"metal1","z":0,"x":0,"y":0,"visible_layers":[]})");
  auto resp = handler_->handleTile(tile, state_);
  EXPECT_EQ(resp.type, WebSocketResponse::kError);

  // The cancellation is consumed: re-issuing the same id now renders.  metal1
  // holds nothing in this fixture, so a completed render is an empty tile --
  // the point is that it is no longer refused.
  auto resp2 = handler_->handleTile(tile, state_);
  EXPECT_EQ(resp2.type, WebSocketResponse::kEmpty);
}

TEST_F(TileHandlerTest, CancelIdsArrayMarksAll)
{
  WebSocketRequest cancel;
  cancel.id = 201;
  cancel.type = WebSocketRequest::kCancel;
  cancel.json = parseObj(R"({"cancel_ids":[5,6]})");
  handler_->handleCancel(cancel, state_);
  std::scoped_lock<std::mutex> lock(state_.cancelled_mutex);
  EXPECT_EQ(state_.cancelled_ids.count(5), 1u);
  EXPECT_EQ(state_.cancelled_ids.count(6), 1u);
}

// Regression: the inspect payload's `bbox` must be in ROOT/world coordinates.
//
// A web::Descriptor reports a bbox in the object's own block coordinates, while
// selectAt already transforms SelectionResult::bbox into world space.  The
// client draws its selection outline from the payload's `bbox`, so if that one
// stays block-local, every object inside a translated dbChipInst is outlined at
// the untransformed location — off by exactly the chiplet offset.
TEST_F(SelectHandlerTest, InspectBboxIsInWorldCoordinatesForAChiplet)
{
  // handleSelect resolves the picked hit through the descriptor registry, which
  // nothing else in this binary populates.  Scoped so the process-global
  // registry is left as it was found even if an assertion below fires.  The
  // registry holds descriptors by unique_ptr, so this must be heap-allocated.
  struct ScopedInstDescriptor
  {
    ScopedInstDescriptor() : registry(web::DescriptorRegistry::instance())
    {
      registry->registerDescriptor<odb::dbInst*>(new LocalBBoxInstDescriptor);
    }
    ~ScopedInstDescriptor() { registry->unregisterDescriptor<odb::dbInst*>(); }
    web::DescriptorRegistry* registry;
  } scoped_inst_descriptor;

  // Re-root the design under a HIER chip holding one instance of the fixture's
  // chip, translated far enough that a block-local bbox cannot be mistaken for
  // a world one.
  constexpr int kOffsetX = 400000;
  constexpr int kOffsetY = 250000;
  odb::dbChip* master = getDb()->getChip();
  ASSERT_NE(master, nullptr);
  odb::dbChip* root = odb::dbChip::create(
      getDb(), /*tech=*/nullptr, "root", odb::dbChip::ChipType::HIER);
  odb::dbChipInst* chiplet = odb::dbChipInst::create(root, master, "die0");
  chiplet->setLoc(odb::Point3D(kOffsetX, kOffsetY, 0));
  getDb()->setTopChip(root);

  // buf1 sits at the origin of its own block, so in world space it sits at the
  // chiplet offset.
  odb::dbInst* buf1 = block_->findInst("buf1");
  ASSERT_NE(buf1, nullptr);
  const odb::Rect local = buf1->getBBox()->getBox();

  WebSocketRequest req;
  req.id = 77;
  req.type = WebSocketRequest::kSelect;
  req.json = parseObj(R"({"dbu_x":401000,"dbu_y":251000,"zoom":0,)"
                      R"("visible_layers":[]})");
  auto resp = handler_->handleSelect(req, state_);
  ASSERT_EQ(resp.type, WebSocketResponse::kJson);

  const boost::json::object root_obj = parseObj(payloadStr(resp));
  const auto& selected = root_obj.at("selected").as_array();
  ASSERT_FALSE(selected.empty()) << payloadStr(resp);
  ASSERT_TRUE(root_obj.contains("bbox")) << payloadStr(resp);

  const auto& bbox = root_obj.at("bbox").as_array();
  ASSERT_EQ(bbox.size(), 4u);
  const odb::Rect payload_bbox(bbox[0].to_number<int>(),
                               bbox[1].to_number<int>(),
                               bbox[2].to_number<int>(),
                               bbox[3].to_number<int>());

  // Translated by the chiplet offset, not left in block-local space.
  EXPECT_EQ(payload_bbox,
            odb::Rect(local.xMin() + kOffsetX,
                      local.yMin() + kOffsetY,
                      local.xMax() + kOffsetX,
                      local.yMax() + kOffsetY));
  EXPECT_NE(payload_bbox, local);

  // And it agrees with the world-space bbox selectAt reports for the same hit,
  // which is what the two used to disagree about.
  const auto& hit = selected[0].as_object().at("bbox").as_array();
  EXPECT_EQ(payload_bbox,
            odb::Rect(hit[0].to_number<int>(),
                      hit[1].to_number<int>(),
                      hit[2].to_number<int>(),
                      hit[3].to_number<int>()));
}

// ─── Custom UI registry (create_menu_item / create_toolbar_button) ───────────

// No design needed: the registry lives entirely in WebViewerHook and only
// uses a Logger to report duplicate-name errors.
class CustomUiTest : public ::testing::Test
{
 protected:
  utl::Logger* getLogger() { return &logger_; }
  boost::json::object registry(const WebViewerHook& hook)
  {
    return boost::json::parse(hook.customUiJson()).as_object();
  }

  utl::Logger logger_;
};

TEST_F(CustomUiTest, AutoGeneratesSequentialKeys)
{
  WebViewerHook hook;
  EXPECT_EQ(hook.addToolbarButton(
                getLogger(), "", "A", "sa", "", "", false, "", false),
            "button0");
  EXPECT_EQ(hook.addToolbarButton(
                getLogger(), "", "B", "sb", "", "", false, "", false),
            "button1");
  EXPECT_EQ(hook.addMenuItem(getLogger(), "", "", "M", "sm", "", false),
            "action0");
  EXPECT_EQ(hook.addMenuItem(getLogger(), "", "", "N", "sn", "", false),
            "action1");

  boost::json::object root = registry(hook);
  EXPECT_EQ(root.at("toolbar").as_array().size(), 2u);
  EXPECT_EQ(root.at("menu").as_array().size(), 2u);
}

TEST_F(CustomUiTest, DefaultMenuPathAndFieldsSerialized)
{
  WebViewerHook hook;
  hook.addMenuItem(getLogger(),
                   "m1",
                   /*path=*/"",
                   "Hello",
                   "puts hi",
                   "Ctrl+H",
                   /*echo=*/true);
  boost::json::object item
      = registry(hook).at("menu").as_array().at(0).as_object();
  EXPECT_EQ(std::string(item.at("key").as_string()), "m1");
  EXPECT_EQ(std::string(item.at("path").as_string()), "Custom Scripts");
  EXPECT_EQ(std::string(item.at("text").as_string()), "Hello");
  EXPECT_EQ(std::string(item.at("script").as_string()), "puts hi");
  EXPECT_EQ(std::string(item.at("shortcut").as_string()), "Ctrl+H");
  EXPECT_TRUE(item.at("echo").as_bool());
}

TEST_F(CustomUiTest, ToggleButtonFieldsSerialized)
{
  WebViewerHook hook;
  hook.addToolbarButton(getLogger(),
                        "freeze",
                        "Freeze",
                        "on",
                        "🔍",
                        "tip",
                        /*toggle=*/true,
                        /*script_off=*/"off",
                        /*echo=*/false);
  boost::json::object b
      = registry(hook).at("toolbar").as_array().at(0).as_object();
  EXPECT_EQ(std::string(b.at("icon").as_string()), "🔍");
  EXPECT_EQ(std::string(b.at("tooltip").as_string()), "tip");
  EXPECT_TRUE(b.at("toggle").as_bool());
  EXPECT_EQ(std::string(b.at("script_off").as_string()), "off");
}

// The viewer's CSP blocks remote images and the server serves no image files.
TEST_F(CustomUiTest, UnloadableIconErrors)
{
  WebViewerHook hook;
  for (const char* icon : {
           "https://example.com/a.png",
           "http://example.com/a.png",
           "/a.png",
           "./a.png",
       }) {
    EXPECT_THROW(hook.addToolbarButton(
                     getLogger(), "", "A", "s", icon, "", false, "", false),
                 std::runtime_error)
        << icon;
  }
  EXPECT_EQ(registry(hook).at("toolbar").as_array().size(), 0u);

  hook.addToolbarButton(getLogger(),
                        "",
                        "A",
                        "s",
                        "data:image/png;base64,AAAA",
                        "",
                        false,
                        "",
                        false);
  EXPECT_EQ(registry(hook).at("toolbar").as_array().size(), 1u);
}

TEST_F(CustomUiTest, DuplicateNameErrors)
{
  WebViewerHook hook;
  hook.addToolbarButton(getLogger(), "dup", "A", "s", "", "", false, "", false);
  EXPECT_THROW(hook.addToolbarButton(
                   getLogger(), "dup", "B", "s", "", "", false, "", false),
               std::runtime_error);

  hook.addMenuItem(getLogger(), "mdup", "", "A", "s", "", false);
  EXPECT_THROW(hook.addMenuItem(getLogger(), "mdup", "", "B", "s", "", false),
               std::runtime_error);
}

TEST_F(CustomUiTest, RemoveIsIdempotent)
{
  WebViewerHook hook;
  hook.addToolbarButton(getLogger(), "b", "A", "s", "", "", false, "", false);
  hook.addMenuItem(getLogger(), "m", "", "A", "s", "", false);

  hook.removeToolbarButton("nope");  // no-op, must not throw
  hook.removeMenuItem("nope");
  EXPECT_EQ(registry(hook).at("toolbar").as_array().size(), 1u);

  hook.removeToolbarButton("b");
  hook.removeMenuItem("m");
  boost::json::object root = registry(hook);
  EXPECT_EQ(root.at("toolbar").as_array().size(), 0u);
  EXPECT_EQ(root.at("menu").as_array().size(), 0u);
}

// ─── TimingHandler: timing_report ────────────────────────────────────────────

// The path count reaches the timer with the Tcl lock held.
TEST(TimingHandlerTest, MaxPathsOutsideTheQtRangeIsRefused)
{
  utl::Logger logger;
  TimingHandler handler(
      /*gen=*/nullptr,
      std::make_shared<TimingReport>(/*sta=*/nullptr),
      std::make_shared<TclEvaluator>(/*interp=*/nullptr, &logger));
  WebSocketRequest req;
  req.type = WebSocketRequest::kTimingReport;
  constexpr int64_t kMax = TimingReport::kMaxPaths;
  for (const int64_t max_paths :
       {int64_t{-1}, kMax + 1, std::numeric_limits<int64_t>::max()}) {
    req.json = {{"is_setup", true}, {"max_paths", max_paths}};
    const WebSocketResponse resp = handler.handleTimingReport(req);
    EXPECT_EQ(resp.type, WebSocketResponse::kError) << max_paths;
    EXPECT_NE(payloadStr(resp).find("\"max_paths\" is outside [0, 10000]"),
              std::string::npos)
        << max_paths;
  }
  for (const int64_t max_paths : {int64_t{0}, kMax}) {
    req.json = {{"is_setup", true}, {"max_paths", max_paths}};
    EXPECT_EQ(handler.handleTimingReport(req).type, WebSocketResponse::kJson)
        << max_paths;
  }
}

// ─── EditHandler: Global Connect + Insert Buffer ─────────────────────────────

class EditHandlerTest : public tst::Nangate45Fixture
{
 protected:
  void SetUp() override
  {
    block_->setDieArea(odb::Rect(0, 0, 100000, 100000));
    // No STA/liberty in this fixture, so buffer_info's master list is empty;
    // driver/load classification and the odb insert path still work.
    gen_ = std::make_shared<TileGenerator>(
        getDb(), /*sta=*/nullptr, getLogger());
    tcl_eval_ = std::make_shared<TclEvaluator>(/*interp=*/nullptr, getLogger());
    handler_ = std::make_unique<EditHandler>(gen_, tcl_eval_);
  }

  odb::dbInst* placeInst(const char* master_name, const char* inst_name)
  {
    odb::dbMaster* master = lib_->findMaster(master_name);
    EXPECT_NE(master, nullptr) << master_name;
    odb::dbInst* inst = odb::dbInst::create(block_, master, inst_name);
    inst->setPlacementStatus(odb::dbPlacementStatus::PLACED);
    return inst;
  }

  // Build a net driven by drv/Z with one load ld/A.  Returns the net name.
  std::string makeSimpleNet(const char* name)
  {
    odb::dbInst* drv = placeInst("BUF_X1", "drv");
    odb::dbInst* ld = placeInst("BUF_X1", "ld");
    odb::dbNet* net = odb::dbNet::create(block_, name);
    drv->findITerm("Z")->connect(net);
    ld->findITerm("A")->connect(net);
    return name;
  }

  boost::json::object callObj(const WebSocketResponse& resp)
  {
    return parseObj(payloadStr(resp));
  }

  std::shared_ptr<TileGenerator> gen_;
  std::shared_ptr<TclEvaluator> tcl_eval_;
  std::unique_ptr<EditHandler> handler_;
};

TEST_F(EditHandlerTest, GlobalConnectInfoListsRulesNetsRegions)
{
  odb::dbNet* vdd = odb::dbNet::create(block_, "VDD");
  vdd->setSpecial();
  vdd->setSigType(odb::dbSigType::POWER);
  odb::dbGlobalConnect::create(vdd, nullptr, ".*", "^VDD$");

  WebSocketRequest req;
  req.json = parseObj("{}");
  boost::json::object root = callObj(handler_->handleGlobalConnectInfo(req));

  ASSERT_EQ(root.at("rules").as_array().size(), 1u);
  const auto& rule = root.at("rules").as_array().at(0).as_object();
  EXPECT_EQ(std::string(rule.at("net").as_string()), "VDD");
  EXPECT_EQ(std::string(rule.at("pin").as_string()), "^VDD$");
  // VDD is special → present in the nets list.
  bool found = false;
  for (const auto& n : root.at("nets").as_array()) {
    if (std::string(n.as_string()) == "VDD") {
      found = true;
    }
  }
  EXPECT_TRUE(found);
}

TEST_F(EditHandlerTest, GlobalConnectDeleteRemovesRuleByFields)
{
  odb::dbNet* vdd = odb::dbNet::create(block_, "VDD");
  vdd->setSpecial();
  odb::dbGlobalConnect::create(vdd, nullptr, ".*", "^VDD$");
  ASSERT_EQ(block_->getGlobalConnects().size(), 1u);

  // Match by fields (inst/pin/net/region), not a positional index.
  WebSocketRequest req;
  req.json = parseObj(R"({"inst":".*","pin":"^VDD$","net":"VDD","region":""})");
  boost::json::object root = callObj(handler_->handleGlobalConnectDelete(req));
  EXPECT_EQ(root.at("ok").as_int64(), 1);
  EXPECT_EQ(block_->getGlobalConnects().size(), 0u);
}

TEST_F(EditHandlerTest, GlobalConnectDeleteNoMatchIsNoop)
{
  odb::dbNet* vdd = odb::dbNet::create(block_, "VDD");
  vdd->setSpecial();
  odb::dbGlobalConnect::create(vdd, nullptr, ".*", "^VDD$");

  WebSocketRequest req;
  req.json
      = parseObj(R"({"inst":".*","pin":"^NOPE$","net":"VDD","region":""})");
  boost::json::object root = callObj(handler_->handleGlobalConnectDelete(req));
  EXPECT_EQ(root.at("ok").as_int64(), 0);
  EXPECT_EQ(block_->getGlobalConnects().size(), 1u);
}

TEST_F(EditHandlerTest, GlobalConnectApplyWithoutRulesReportsNoRules)
{
  // No rules defined: must report had_rules=false and avoid the ODB-0378
  // "Global connections are not set up." warning path being surfaced.
  WebSocketRequest req;
  req.json = parseObj(R"({"force":true})");
  boost::json::object root = callObj(handler_->handleGlobalConnectApply(req));
  EXPECT_TRUE(root.at("ok").as_bool());
  EXPECT_FALSE(root.at("had_rules").as_bool());
  EXPECT_EQ(root.at("connected").as_int64(), 0);
}

TEST_F(EditHandlerTest, GlobalConnectApplyWithRules)
{
  odb::dbNet* vdd = odb::dbNet::create(block_, "VDD");
  vdd->setSpecial();
  vdd->setSigType(odb::dbSigType::POWER);
  odb::dbGlobalConnect::create(vdd, nullptr, ".*", "^VDD$");

  WebSocketRequest req;
  req.json = parseObj(R"({"force":true})");
  boost::json::object root = callObj(handler_->handleGlobalConnectApply(req));
  EXPECT_TRUE(root.at("ok").as_bool());
  EXPECT_TRUE(root.at("had_rules").as_bool());
}

TEST_F(EditHandlerTest, BufferInfoClassifiesDriverAndLoad)
{
  makeSimpleNet("n1");
  WebSocketRequest req;
  req.json = parseObj(R"({"net":"n1"})");
  boost::json::object root = callObj(handler_->handleBufferInfo(req));

  EXPECT_TRUE(root.at("can_buffer").as_bool());
  ASSERT_EQ(root.at("drivers").as_array().size(), 1u);
  EXPECT_EQ(root.at("loads").as_array().size(), 1u);
  EXPECT_EQ(
      std::string(
          root.at("drivers").as_array().at(0).as_object().at("id").as_string()),
      "I:drv/Z");
}

TEST_F(EditHandlerTest, BufferInfoUnknownNet)
{
  WebSocketRequest req;
  req.json = parseObj(R"({"net":"nope"})");
  boost::json::object root = callObj(handler_->handleBufferInfo(req));
  EXPECT_FALSE(root.at("can_buffer").as_bool());
}

TEST_F(EditHandlerTest, InsertBufferAfterDriver)
{
  makeSimpleNet("n1");
  WebSocketRequest req;
  req.json = parseObj(
      R"({"net":"n1","mode":"driver","pins":["I:drv/Z"],"master":"BUF_X1"})");
  boost::json::object root = callObj(handler_->handleInsertBuffer(req));
  EXPECT_TRUE(root.at("ok").as_bool());
  EXPECT_FALSE(std::string(root.at("inst").as_string()).empty());
}

TEST_F(EditHandlerTest, InsertBufferUnknownMasterErrors)
{
  makeSimpleNet("n1");
  WebSocketRequest req;
  req.json = parseObj(
      R"({"net":"n1","mode":"driver","pins":["I:drv/Z"],"master":"NOPE"})");
  WebSocketResponse resp = handler_->handleInsertBuffer(req);
  EXPECT_EQ(resp.type, WebSocketResponse::kError);
}

TEST_F(EditHandlerTest, InsertBufferIsPlacedSoItRenders)
{
  makeSimpleNet("n1");
  WebSocketRequest req;
  req.json = parseObj(
      R"({"net":"n1","mode":"driver","pins":["I:drv/Z"],"master":"BUF_X1"})");
  boost::json::object root = callObj(handler_->handleInsertBuffer(req));
  ASSERT_TRUE(root.at("ok").as_bool());

  odb::dbInst* buf
      = block_->findInst(std::string(root.at("inst").as_string()).c_str());
  ASSERT_NE(buf, nullptr);
  // The buffer is placed at the pin so the web tile index (which only draws
  // placed instances) renders it; detailed_placement still legalizes it.
  EXPECT_TRUE(buf->isPlaced());
}

}  // namespace
}  // namespace web
