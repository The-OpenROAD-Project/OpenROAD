// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026, The OpenROAD Authors
//
// Descriptors given null objects, objects with no counterpart in the other
// database, and actions that run after the call that made them.

#include <algorithm>
#include <any>
#include <filesystem>
#include <fstream>
#include <string>
#include <string_view>
#include <vector>

#include "bufferTreeDescriptor.h"
#include "dbDescriptors.h"
#include "db_sta/dbNetwork.hh"
#include "db_sta/dbSta.hh"
#include "gmock/gmock.h"
#include "gtest/gtest.h"
#include "odb/db.h"
#include "odb/dbTransform.h"
#include "odb/geom.h"
#include "shape_collector.h"
#include "sta/Liberty.hh"
#include "sta/NetworkClass.hh"
#include "sta/PortDirection.hh"
#include "sta/Sdc.hh"
#include "sta/SdcClass.hh"
#include "sta/Units.hh"
#include "staDescriptors.h"
#include "tst/db_fixture.h"
#include "tst/nangate45_fixture.h"
#include "tst/physical_builder.h"
#include "web/core.h"
#include "web/descriptor_registry.h"

namespace web {
namespace {

// A cell with no LEF master: an input, an output with a slew limit, and a pin
// with no direction, which OpenSTA reads as "unknown".
constexpr std::string_view kOddLib = R"(library (odd_lib) {
  delay_model : table_lookup;
  time_unit : "1ns";
  voltage_unit : "1V";
  current_unit : "1mA";
  capacitive_load_unit (1, pf);
  pulling_resistance_unit : "1kohm";
  cell (ODD) {
    area : 1;
    pin (A) {
      direction : input;
      capacitance : 0.001;
    }
    pin (Z) {
      direction : output;
      function : "A";
      max_transition : 0.5;
    }
    pin (X) {
      capacitance : 0.001;
    }
  }
}
)";

// b0 -> b1 is a buffer tree over n0, n1 and n2; ck drives the clock net that
// reaches ff/CK.
class DescriptorsTest : public tst::Nangate45Fixture
{
 protected:
  void SetUp() override
  {
    readLiberty("_main/test/Nangate45/Nangate45_typ.lib");
    const std::filesystem::path odd_path
        = std::filesystem::path(testing::TempDir()) / "odd.lib";
    std::ofstream(odd_path) << kOddLib;
    odd_lib_ = sta_->readLiberty(odd_path.string(), /*infer_latches=*/false);
    ASSERT_NE(odd_lib_, nullptr);

    block_->setDieArea(odb::Rect(0, 0, 100000, 100000));
    odb::dbMaster* buf = lib_->findMaster("BUF_X1");
    odb::dbMaster* dff = lib_->findMaster("DFF_X1");
    ASSERT_NE(buf, nullptr);
    ASSERT_NE(dff, nullptr);

    tst::InstOptions opts;
    opts.location = odb::Point(1000, 1000);
    opts.status = odb::dbPlacementStatus::PLACED;
    opts.iterms = {
        {.net_name = "n0", .term_name = "A"},
        {.net_name = "n1", .term_name = "Z"},
    };
    makeInst(block_, buf, "b0", opts);
    opts.iterms = {
        {.net_name = "n1", .term_name = "A"},
        {.net_name = "n2", .term_name = "Z"},
    };
    makeInst(block_, buf, "b1", opts);
    opts.iterms = {
        {.net_name = "ck_in", .term_name = "A"},
        {.net_name = "clk", .term_name = "Z"},
    };
    makeInst(block_, buf, "ck", opts);
    opts.iterms = {
        {.net_name = "clk", .term_name = "CK"},
        {.net_name = "n2", .term_name = "D"},
        {.net_name = "q", .term_name = "Q"},
    };
    makeInst(block_, dff, "ff", opts);

    sta_->postReadDef(block_);
    sta_->getDbNetwork()->setBlock(block_);

    auto* registry = DescriptorRegistry::instance();
    registry->setLogger(getLogger());
    registry->initDescriptors(getDb(), getSta());
  }

  void TearDown() override
  {
    DescriptorRegistry::instance()->setLogger(nullptr);
    tst::Nangate45Fixture::TearDown();
  }

  sta::Clock* makeClock(const char* name, const char* pin_name)
  {
    sta::dbNetwork* network = sta_->getDbNetwork();
    sta::PinSet pins(network);
    pins.insert(network->findPin(pin_name));
    const float period = sta_->units()->timeUnit()->userToSta(1.0);
    sta_->makeClock(name,
                    pins,
                    /*add_to_pins=*/false,
                    period,
                    {0, period / 2},
                    /*comment=*/"",
                    sta_->cmdMode());
    return sta_->cmdSdc()->findClock(name);
  }

  static const std::any* findProperty(const Descriptor::Properties& props,
                                      const std::string_view name)
  {
    const auto it = std::ranges::find(props, name, &Descriptor::Property::name);
    return it == props.end() ? nullptr : &it->value;
  }

  static std::vector<std::string> names(const std::any* value)
  {
    std::vector<std::string> result;
    if (const auto* set = std::any_cast<SelectionSet>(value)) {
      for (const Selected& sel : *set) {
        result.push_back(sel.getName());
      }
    }
    return result;
  }

  static const Descriptor::Action* findAction(
      const Descriptor::Actions& actions,
      const std::string_view name)
  {
    const auto it = std::ranges::find(actions, name, &Descriptor::Action::name);
    return it == actions.end() ? nullptr : &*it;
  }

  sta::LibertyLibrary* odd_lib_ = nullptr;
};

using ::testing::ElementsAre;

TEST_F(DescriptorsTest, LibertyCellListsEveryPortDirection)
{
  sta::LibertyCell* odd = odd_lib_->findLibertyCell("ODD");
  ASSERT_NE(odd, nullptr);
  ASSERT_EQ(odd->findLibertyPort("X")->direction(),
            sta::PortDirection::unknown());

  const Selected sel = Gui::get()->makeSelected(odd);
  ASSERT_TRUE(sel);
  const Descriptor::Properties props = sel.getProperties();
  EXPECT_THAT(names(findProperty(props, "Input Ports")), ElementsAre("A"));
  EXPECT_THAT(names(findProperty(props, "Output Ports")), ElementsAre("Z"));
  EXPECT_THAT(names(findProperty(props, "Unknown Ports")), ElementsAre("X"));
}

TEST_F(DescriptorsTest, SlewLimitIsInSeconds)
{
  sta::LibertyPort* z = odd_lib_->findLibertyCell("ODD")->findLibertyPort("Z");
  ASSERT_NE(z, nullptr);

  const Descriptor::Properties props
      = Gui::get()->makeSelected(z).getProperties();
  const std::any* limit = findProperty(props, "Max Slew Limit");
  ASSERT_NE(limit, nullptr);
  const auto* text = std::any_cast<std::string>(limit);
  ASSERT_NE(text, nullptr);
  EXPECT_TRUE(text->ends_with("s")) << *text;
}

TEST_F(DescriptorsTest, BufferTreeActionsOutliveGetActions)
{
  odb::dbNet* n1 = block_->findNet("n1");
  ASSERT_TRUE(BufferTree::isAggregate(n1));
  odb::dbTechLayer* metal2 = getDb()->getTech()->findLayer("metal2");
  ASSERT_NE(metal2, nullptr);
  const odb::Rect box(0, 0, 1000, 1000);
  tst::addGuide(n1, metal2, box);
  odb::dbNetTrack::create(n1, metal2, box);
  const Selected tree = Gui::get()->makeSelected(BufferTree(n1));
  ASSERT_TRUE(tree);

  // De-focus needs a focus set, which only the Qt window registers.
  const Descriptor::Actions actions = tree.getDescriptorActions();
  for (const std::string_view name : {"Focus", "Route Guides", "Tracks"}) {
    const Descriptor::Action* action = findAction(actions, name);
    ASSERT_NE(action, nullptr) << name;
    const Selected next = action->callback();
    ASSERT_TRUE(next) << name;
    EXPECT_EQ(next.getName(), tree.getName()) << name;
  }
}

TEST_F(DescriptorsTest, NullObjectsMakeNoSelection)
{
  Gui* gui = Gui::get();
  // The registry turns away a null pointer of any registered type; a wrapper's
  // descriptor checks the field it needs.
  EXPECT_FALSE(gui->makeSelected(static_cast<odb::dbInst*>(nullptr)));
  EXPECT_FALSE(gui->makeSelected(static_cast<sta::Instance*>(nullptr)));
  EXPECT_FALSE(gui->makeSelected(
      DbNetDescriptor::NetWithSink{.net = nullptr, .sink = nullptr}));
  EXPECT_FALSE(gui->makeSelected(DbSiteDescriptor::SpecificSite{
      .site = nullptr, .rect = odb::Rect(), .index_in_row = 0}));
  EXPECT_FALSE(gui->makeSelected(DbBoxDescriptor::BoxWithTransform{
      .box = nullptr, .xform = odb::dbTransform()}));
  EXPECT_FALSE(gui->makeSelected(
      DbTermAccessPoint(nullptr, static_cast<odb::dbITerm*>(nullptr))));
}

TEST_F(DescriptorsTest, ViaWithoutGenerateRuleHasNoRuleProperty)
{
  odb::dbVia* via = odb::dbVia::create(block_, "v1");
  ASSERT_NE(via, nullptr);
  ASSERT_EQ(via->getViaGenerateRule(), nullptr);

  const Descriptor::Properties props
      = Gui::get()->makeSelected(via).getProperties();
  EXPECT_EQ(findProperty(props, "Tech Via Generate Rule"), nullptr);
}

TEST_F(DescriptorsTest, StaInstanceRejectsOtherTypes)
{
  const Descriptor* desc = Gui::get()->getDescriptor<sta::Instance*>();
  ASSERT_NE(desc, nullptr);
  EXPECT_FALSE(desc->makeSelected(std::any(42)));
  EXPECT_FALSE(desc->makeSelected(static_cast<sta::Instance*>(nullptr)));
}

TEST_F(DescriptorsTest, HighlightWithoutDbObjectDrawsNothing)
{
  ShapeCollector collector;
  const Selected odd
      = Gui::get()->makeSelected(odd_lib_->findLibertyCell("ODD"));
  ASSERT_TRUE(odd);
  odd.highlight(collector);

  const Selected top
      = Gui::get()->makeSelected(sta_->getDbNetwork()->topInstance());
  ASSERT_TRUE(top);
  top.highlight(collector);

  EXPECT_TRUE(collector.rects.empty());
  EXPECT_TRUE(collector.polys.empty());
}

TEST_F(DescriptorsTest, EmptySelectionsCompareEqual)
{
  const Selected b0 = Gui::get()->makeSelected(block_->findInst("b0"));
  ASSERT_TRUE(b0);

  EXPECT_TRUE(Selected() == Selected());
  EXPECT_TRUE(Selected() < b0);
  EXPECT_FALSE(b0 < Selected());

  SelectionSet set;
  set.insert(Selected());
  set.insert(Selected());
  set.insert(b0);
  EXPECT_EQ(set.size(), 2);
}

TEST_F(DescriptorsTest, EmptySelectionHasEmptyValues)
{
  const Selected empty;
  odb::Rect bbox;
  ShapeCollector collector;
  empty.highlight(collector);

  EXPECT_EQ(empty.getName(), "");
  EXPECT_FALSE(empty.getBBox(bbox));
  EXPECT_TRUE(empty.getProperties().empty());
  EXPECT_TRUE(empty.getActions().empty());
  EXPECT_TRUE(collector.rects.empty());
}

TEST_F(DescriptorsTest, ZoomToOutlivesTheSelection)
{
  Descriptor::Actions actions;
  {
    const Selected b0 = Gui::get()->makeSelected(block_->findInst("b0"));
    ASSERT_TRUE(b0);
    actions = b0.getActions();
  }
  const Descriptor::Action* zoom = findAction(actions, "Zoom to");
  ASSERT_NE(zoom, nullptr);
  const Selected next = zoom->callback();
  ASSERT_TRUE(next);
  EXPECT_EQ(next.getName(), "b0");
}

TEST_F(DescriptorsTest, GuidesWithoutGCellGridDoNotCrash)
{
  odb::dbTechLayer* metal2 = getDb()->getTech()->findLayer("metal2");
  ASSERT_NE(metal2, nullptr);
  odb::dbNet* net = odb::dbNet::create(block_, "guided");
  tst::addGuide(net, metal2, odb::Rect(0, 0, 1000, 1000));
  ASSERT_EQ(block_->getGCellGrid(), nullptr);

  ShapeCollector collector;
  Gui::get()->makeSelected(net).highlight(collector);
  EXPECT_FALSE(collector.polys.empty());
}

TEST_F(DescriptorsTest, ClockPinsBeforeTimingUpdate)
{
  sta::Clock* clock = makeClock("clk", "ck/Z");
  ASSERT_NE(clock, nullptr);

  const Descriptor::Properties props
      = Gui::get()->makeSelected(clock).getProperties();
  const std::vector<std::string> pins = names(findProperty(props, "Pins"));
  EXPECT_NE(std::ranges::find(pins, "ff/CK"), pins.end());
}

// Deleting a clock pin only marks OpenSTA's clock network invalid; its pin
// sets still hold the freed pin until the network is rebuilt.
TEST_F(DescriptorsTest, ClockPinsSkipDeletedPins)
{
  sta::Clock* clock = makeClock("clk", "ck/Z");
  ASSERT_NE(clock, nullptr);
  const Selected sel = Gui::get()->makeSelected(clock);
  const auto pin_names
      = [&sel] { return names(findProperty(sel.getProperties(), "Pins")); };
  sta_->ensureClkNetwork(sta_->cmdMode());
  std::vector<std::string> expected = pin_names();
  ASSERT_EQ(std::erase(expected, "ff/CK"), 1U);

  odb::dbInst::destroy(block_->findInst("ff"));
  EXPECT_EQ(pin_names(), expected);
}

}  // namespace
}  // namespace web
