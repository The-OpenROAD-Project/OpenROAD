// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026, The OpenROAD Authors

#include <algorithm>
#include <cstddef>
#include <filesystem>
#include <sstream>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

#include "gtest/gtest.h"
#include "openroad/pex/Model.h"
#include "openroad/pex/ModelJson.h"

namespace pex {
namespace {

Model sample()
{
  Model model;
  LateralTable& lateral
      = model.addLateral({.layer = "m2", .below = "m1", .above = "m3"},
                         LateralTable({0.14, 0.21}, {0.14, 0.7}));
  const int lateral_spacing_count = lateral.spacingCount();
  for (int width_index = 0; width_index < lateral.widthCount(); width_index++) {
    for (int left_index = 0; left_index < lateral_spacing_count; left_index++) {
      for (int right_index = left_index; right_index < lateral_spacing_count;
           right_index++) {
        const double value
            = 0.001
              * ((width_index * lateral_spacing_count + left_index)
                     * lateral_spacing_count
                 + right_index);
        lateral.set(width_index,
                    left_index,
                    right_index,
                    {
                        .ground = 1 + value,
                        .left = 2 + value,
                        .right = 3 + value,
                        .below = 4 + value,
                        .above = 5 + value,
                    });
      }
    }
  }
  CrossingTable& crossing
      = model.addCrossing({.layer = "m2", .cover = "m3", .opposite = ""},
                          CrossingTable({0.1, 0.9, 2.7},
                                        {
                                            {.total = 0.88, .cross = 0.9},
                                            {.total = 0.73, .cross = 0.8},
                                            {.total = 0.48, .cross = 0.6},
                                        }));
  model.addCrossing({.layer = "m2", .cover = "m3", .opposite = "m1"},
                    CrossingTable({0.1}, {{.total = 0.5, .cross = 0.4}}));
  crossing.setReach({.width = 0.14,
                     .past = {0, 0.3},
                     .extents = {0, 2},
                     .values = {{.total = 0.5, .cross = 0.4},
                                {.total = 1, .cross = 1},
                                {.total = 0.3, .cross = 0.2},
                                {.total = 1, .cross = 1},},});
  model.addCrossing({.layer = "m2", .cover = "m1", .opposite = ""},
                    CrossingTable({0.1, 0.9},
                                  {
                                      {.total = 0.8, .cross = 0.85},
                                      {.total = 0.5, .cross = 0.6},
                                      {.total = 0.9, .cross = 0.95},
                                      {.total = 0.7, .cross = 0.75},
                                  },
                                  {0.14}));
  DiagonalTable& diagonal = model.addDiagonal(
      {.layer = "m2", .other = "m1", .opposite = ""},
      DiagonalTable({0.14, 0.42}, {-0.07, 0, 0.5}, {0.14, 0.28}, {0.14}));
  model
      .addDiagonal({.layer = "m2", .other = "m1", .opposite = "m3"},
                   DiagonalTable({0.14}, {0}, {0.14}, {0.14}))
      .set(0,
           0,
           0,
           0,
           {
               .coupling = 0.01,
               .total_delta = 0.005,
               .lateral_delta = -0.001,
               .plane_delta = -0.004,
           });
  const int diagonal_far_count = diagonal.farCount();
  const int diagonal_spacing_count = diagonal.spacingCount();
  const int diagonal_gap_count = diagonal.gapCount();
  for (int i = 0; std::cmp_less(i, diagonal.values().size()); i++) {
    const double value = 0.01 * i;
    diagonal.set(
        i / diagonal_far_count / diagonal_spacing_count / diagonal_gap_count,
        (i / diagonal_far_count / diagonal_spacing_count) % diagonal_gap_count,
        (i / diagonal_far_count) % diagonal_spacing_count,
        i % diagonal_far_count,
        {
            .coupling = value,
            .total_delta = 1.1 * value,
            .lateral_delta = -0.1 * value,
        });
  }
  EndTable& free = model.addEnd({.layer = "m2", .below = "", .above = ""},
                                EndTable({0.14, 0.7}));
  free.set(0, 0, 0, {.total = 0.031});
  free.set(1, 0, 0, {.total = 0.09});
  EndTable& covered
      = model.addEnd({.layer = "m2", .below = "m1", .above = "m3"},
                     EndTable({0.14}, {0.14}, {0.14, 0.56}));
  for (int i = 0; std::cmp_less(i, covered.values().size()); i++) {
    const double value = 0.01 * (i + 1);
    covered.set(0,
                i / 3,
                i % 3,
                {
                    .total = value,
                    .below = value / 2,
                    .above = value / 4,
                    .lateral = value / 8,
                    .facing = value / 16,
                });
  }
  covered.setSides(0,
                   0,
                   1,
                   {
                       .total = 0.07,
                       .below = 0.01,
                       .above = 0.02,
                       .left = 0.03,
                       .right = 0.004,
                   });
  covered.setCorners(
      0,
      {
          .inner = {.total = -0.03, .below = -0.01, .above = -0.005},
          .outer = {.total = 0.02, .below = 0.004, .above = 0.003},
      });
  return model;
}

TEST(ModelJson, RoundTrip)
{
  const Model model = sample();
  std::stringstream text;
  writeModel(model,
             {
                 .technology = "sky130",
                 .file = "sky130.itf",
                 .fingerprint = "abc123",
                 .stack = "def456",
             },
             text);
  EXPECT_NE(text.str().find("\"source\":\"sky130.itf\""), std::string::npos);
  ModelSource source;
  const Model back = readModel(text, &source);
  EXPECT_EQ(source.technology, "sky130");
  EXPECT_EQ(source.file, "sky130.itf");
  EXPECT_EQ(source.fingerprint, "abc123");
  EXPECT_EQ(source.stack, "def456");
  ASSERT_EQ(back.laterals().size(), 1u);
  const LateralTable* lateral
      = back.lateral({.layer = "m2", .below = "m1", .above = "m3"});
  ASSERT_NE(lateral, nullptr);
  const LateralTable& expected
      = *model.lateral({.layer = "m2", .below = "m1", .above = "m3"});
  EXPECT_EQ(lateral->widths(), expected.widths());
  EXPECT_EQ(lateral->spacings(), expected.spacings());
  ASSERT_EQ(lateral->values().size(), expected.values().size());
  for (size_t i = 0; i < expected.values().size(); i++) {
    EXPECT_EQ(lateral->values()[i].ground, expected.values()[i].ground);
    EXPECT_EQ(lateral->values()[i].left, expected.values()[i].left);
    EXPECT_EQ(lateral->values()[i].right, expected.values()[i].right);
    EXPECT_EQ(lateral->values()[i].below, expected.values()[i].below);
    EXPECT_EQ(lateral->values()[i].above, expected.values()[i].above);
  }
  const CrossingTable* crossing
      = back.crossing({.layer = "m2", .cover = "m3", .opposite = ""});
  ASSERT_NE(crossing, nullptr);
  EXPECT_EQ(crossing->gaps(), model.crossing({"m2", "m3", ""})->gaps());
  ASSERT_EQ(crossing->values().size(), 3u);
  EXPECT_EQ(crossing->values()[1].total, 0.73);
  EXPECT_EQ(crossing->values()[2].cross, 0.6);
  EXPECT_TRUE(crossing->spacings().empty());
  ASSERT_TRUE(crossing->hasReach());
  const CrossingTable* planed
      = back.crossing({.layer = "m2", .cover = "m3", .opposite = "m1"});
  ASSERT_NE(planed, nullptr);
  EXPECT_EQ(planed->values()[0].cross, 0.4);
  EXPECT_EQ(crossing->reach().width, 0.14);
  EXPECT_EQ(crossing->reach().past, (std::vector<double>{0, 0.3}));
  EXPECT_EQ(crossing->reach().extents, (std::vector<double>{0, 2}));
  EXPECT_EQ(crossing->reach().at(1, 0).total, 0.3);
  EXPECT_EQ(crossing->reach().at(1, 0).cross, 0.2);
  const CrossingTable* beside
      = back.crossing({.layer = "m2", .cover = "m1", .opposite = ""});
  ASSERT_NE(beside, nullptr);
  EXPECT_FALSE(beside->hasReach());
  EXPECT_EQ(beside->spacings(), (std::vector<double>{0.14}));
  EXPECT_EQ(beside->at(0, 1).total, 0.5);
  EXPECT_EQ(beside->at(1, 1).cross, 0.75);
  ASSERT_EQ(back.diagonals().size(), 2u);
  const DiagonalTable* opposite
      = back.diagonal({.layer = "m2", .other = "m1", .opposite = "m3"});
  ASSERT_NE(opposite, nullptr);
  EXPECT_EQ(opposite->at(0, 0, 0, 0).plane_delta, -0.004);
  const DiagonalTable* diagonal
      = back.diagonal({.layer = "m2", .other = "m1", .opposite = ""});
  ASSERT_NE(diagonal, nullptr);
  EXPECT_EQ(diagonal->gaps(), model.diagonal({"m2", "m1", ""})->gaps());
  EXPECT_EQ(diagonal->farSpacings(),
            model.diagonal({"m2", "m1", ""})->farSpacings());
  ASSERT_EQ(diagonal->values().size(), 2u * 3 * 3 * 2);
  EXPECT_EQ(diagonal->values()[5].coupling, 0.05);
  EXPECT_DOUBLE_EQ(diagonal->values()[5].total_delta, 1.1 * 0.05);
  EXPECT_DOUBLE_EQ(diagonal->values()[5].lateral_delta, -0.1 * 0.05);
  const EndTable* end = back.end({.layer = "m2", .below = "", .above = ""});
  ASSERT_NE(end, nullptr);
  EXPECT_EQ(end->widths(), model.end({"m2", "", ""})->widths());
  EXPECT_TRUE(end->spacings().empty());
  EXPECT_EQ(end->at(1, 0, 0).total, 0.09);
  const EndTable* covered
      = back.end({.layer = "m2", .below = "m1", .above = "m3"});
  ASSERT_NE(covered, nullptr);
  EXPECT_EQ(covered->gaps(), (std::vector<double>{0.14, 0.56}));
  ASSERT_EQ(covered->values().size(), 2u * 3);
  // [spacing][gap] = [1][1] is the fifth value.
  EXPECT_EQ(covered->at(0, 1, 1).total, 0.05);
  EXPECT_EQ(covered->at(0, 1, 1).below, 0.025);
  EXPECT_EQ(covered->at(0, 1, 1).above, 0.0125);
  EXPECT_EQ(covered->at(0, 1, 1).lateral, 0.00625);
  EXPECT_EQ(covered->at(0, 1, 1).facing, 0.003125);
  EXPECT_FALSE(end->hasSides());
  ASSERT_TRUE(covered->hasSides());
  EXPECT_EQ(covered->sides(0, 0, 1).total, 0.07);
  EXPECT_EQ(covered->sides(0, 0, 1).above, 0.02);
  EXPECT_EQ(covered->sides(0, 0, 1).left, 0.03);
  EXPECT_EQ(covered->sides(0, 1, 0).left, 0.004);
  EXPECT_EQ(covered->sides(0, 1, 0).right, 0.03);
  EXPECT_FALSE(end->hasCorners());
  ASSERT_TRUE(covered->hasCorners());
  EXPECT_EQ(covered->corners(0).inner.total, -0.03);
  EXPECT_EQ(covered->corners(0).inner.above, -0.005);
  EXPECT_EQ(covered->corners(0).outer.below, 0.004);
}

// A lateral table is its own mirror image, so the file holds only the
// points with left <= right and the reader restores the rest.
TEST(ModelJson, WritesHalfTheLateralGrid)
{
  Model model;
  LateralTable& table = model.addLateral(
      {.layer = "m1", .below = "", .above = ""}, LateralTable({1, 2}, {1}));
  for (int width_index = 0; width_index < 2; width_index++) {
    table.set(width_index,
              0,
              0,
              {.ground = 1, .left = 2, .right = 2, .below = 0, .above = 0});
    table.set(width_index,
              0,
              1,
              {.ground = 3, .left = 4, .right = 0, .below = 0, .above = 0});
    table.set(width_index,
              1,
              1,
              {.ground = 5, .left = 0, .right = 0, .below = 0, .above = 0});
  }
  std::stringstream text;
  writeModel(model, ModelSource(), text);
  // The four table kinds, the widths, the spacings, the values and 2 × 3
  // points.
  const std::string written = text.str();
  EXPECT_EQ(std::count(written.begin(), written.end(), '['), 4 + 3 + 6);
  const Model back = readModel(text);
  const LateralTable* restored
      = back.lateral({.layer = "m1", .below = "", .above = ""});
  ASSERT_NE(restored, nullptr);
  EXPECT_EQ(restored->at(1, 0, 1).left, 4);
  EXPECT_EQ(restored->at(1, 1, 0).right, 4);
  EXPECT_EQ(restored->at(1, 1, 0).left, 0);
  EXPECT_EQ(restored->at(1, 1, 0).ground, 3);
}

// Values carry seven significant digits, enough for solves good to a
// fraction of a percent, and no more.
TEST(ModelJson, RoundsToSevenDigits)
{
  Model model;
  model.addEnd({.layer = "m2", .below = "", .above = ""}, EndTable({1.0 / 3}))
      .set(0, 0, 0, {.total = 2.0 / 3});
  std::stringstream text;
  writeModel(model, ModelSource(), text);
  EXPECT_NE(text.str().find("\"widths\":[3.333333E-1]"), std::string::npos);
  EXPECT_NE(text.str().find("\"values\":[[6.666667E-1,"), std::string::npos);
  const Model back = readModel(text);
  EXPECT_NEAR(back.endExcess({"m2", "", ""}, 0.5), 2.0 / 3, 1e-7);
}

// A failed write leaves an existing file as it was.
TEST(ModelJson, FailedWriteKeepsTheFile)
{
  const std::string path = testing::TempDir() + "/pex_model.json";
  writeModelFile(
      sample(),
      {.technology = "t", .file = "first", .fingerprint = "f", .stack = "s"},
      path);
  // The temporary file the write goes through cannot be opened.
  std::filesystem::create_directory(path + ".tmp");
  EXPECT_THROW(writeModelFile(sample(),
                              {.technology = "t",
                               .file = "second",
                               .fingerprint = "f",
                               .stack = "s"},
                              path),
               std::runtime_error);
  std::filesystem::remove(path + ".tmp");
  ModelSource source;
  readModelFile(path, &source);
  EXPECT_EQ(source.file, "first");
}

// Version 2, without the stack fingerprint, still reads.
TEST(ModelJson, ReadsVersionTwo)
{
  std::stringstream text;
  writeModel(sample(),
             {.technology = "t", .file = "f", .fingerprint = "x", .stack = "s"},
             text);
  std::string old = text.str();
  const std::string version = "\"version\":3";
  const std::string stack = ",\"stack\":\"s\"";
  ASSERT_NE(old.find(version), std::string::npos);
  ASSERT_NE(old.find(stack), std::string::npos);
  old.replace(old.find(version), version.size(), "\"version\":2");
  old.erase(old.find(stack), stack.size());
  std::stringstream in(old);
  ModelSource source;
  const Model back = readModel(in, &source);
  EXPECT_EQ(source.fingerprint, "x");
  EXPECT_EQ(source.stack, "");
  EXPECT_EQ(back.laterals().size(), 1u);
}

TEST(ModelJson, RejectsOtherFormats)
{
  // An earlier version, whose end tables had no neighbors, or a later one.
  for (const int version : {1, 99}) {
    std::stringstream text("{\"format\": \"pex model\", \"version\": "
                           + std::to_string(version) + "}");
    EXPECT_THROW(readModel(text), std::runtime_error);
  }
  std::stringstream other("{\"format\": \"something\", \"version\": 1}");
  EXPECT_THROW(readModel(other), std::runtime_error);
  std::stringstream broken("{\"format\": ");
  EXPECT_THROW(readModel(broken), std::runtime_error);
  std::stringstream wrong(
      "{\"format\": \"pex model\", \"version\": 2, \"lateral\": [{\"layer\": "
      "\"m\", \"below\": \"\", \"above\": \"\", \"widths\": [1], "
      "\"spacings\": [1], \"values\": [[1, 2, 3, 4, 5]]}], \"crossing\": [], "
      "\"diagonal\": [], \"end\": []}");
  EXPECT_THROW(readModel(wrong), std::runtime_error);
  EXPECT_THROW(readModelFile("/nonexistent/model.json"), std::runtime_error);
  // A table the model class rejects is a malformed file.
  std::stringstream bad(
      "{\"format\": \"pex model\", \"version\": 2, \"end\": [{\"layer\": "
      "\"m\", \"below\": \"\", \"above\": \"\", \"widths\": [2, 1], "
      "\"spacings\": [], \"gaps\": [], \"values\": [[0.1, 0, 0, 0, 0], "
      "[0.2, 0, 0, 0, 0]]}]}");
  EXPECT_THROW(readModel(bad), std::runtime_error);
  // A kind of table the file lacks is absent, not an error.
  std::stringstream bare("{\"format\": \"pex model\", \"version\": 2}");
  EXPECT_TRUE(readModel(bare).laterals().empty());
}

}  // namespace
}  // namespace pex
