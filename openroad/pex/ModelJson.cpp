// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026, The OpenROAD Authors

#include "openroad/pex/ModelJson.h"

#include <cstdio>
#include <cstdlib>
#include <exception>
#include <filesystem>
#include <fstream>
#include <istream>
#include <ostream>
#include <sstream>
#include <stdexcept>
#include <string>
#include <system_error>
#include <utility>
#include <vector>

#include "boost/json.hpp"
#include "openroad/pex/Model.h"

namespace pex {

namespace {

namespace json = boost::json;

// Values are written to seven significant digits: the solves behind them
// are good to a fraction of a percent, and the full digits of a double
// would more than double the file.
double rounded(const double value)
{
  // snprintf and strtod rather than charconv, whose floating-point parse
  // older macOS lacks; the two share the locale's decimal point.
  char text[32];
  std::snprintf(text, sizeof text, "%.7g", value);
  return std::strtod(text, nullptr);
}

json::array numbers(const std::vector<double>& values)
{
  json::array out;
  out.reserve(values.size());
  for (const double value : values) {
    out.push_back(rounded(value));
  }
  return out;
}

std::vector<double> numbers(const json::value& value)
{
  std::vector<double> out;
  for (const json::value& item : value.as_array()) {
    out.push_back(item.to_number<double>());
  }
  return out;
}

json::object lateral(const LateralKey& key, const LateralTable& table)
{
  json::object entry;
  entry["layer"] = key.layer;
  entry["below"] = key.below;
  entry["above"] = key.above;
  entry["widths"] = numbers(table.widths());
  entry["spacings"] = numbers(table.spacings());
  // The table is its own mirror image, so only the points with left <=
  // right are written, flat in [width][left][right] order; each value is
  // [ground, left, right, below, above].
  json::array values;
  const int spacing_count = table.spacingCount();
  for (int width_index = 0; width_index < table.widthCount(); width_index++) {
    for (int left_index = 0; left_index < spacing_count; left_index++) {
      for (int right_index = left_index; right_index < spacing_count;
           right_index++) {
        const LateralCap& cap = table.at(width_index, left_index, right_index);
        values.push_back(json::array{
            rounded(cap.ground),
            rounded(cap.left),
            rounded(cap.right),
            rounded(cap.below),
            rounded(cap.above),
        });
      }
    }
  }
  entry["values"] = std::move(values);
  return entry;
}

void readLateral(const json::object& entry, Model& model)
{
  const LateralKey key{
      .layer = std::string(entry.at("layer").as_string()),
      .below = std::string(entry.at("below").as_string()),
      .above = std::string(entry.at("above").as_string()),
  };
  LateralTable table(numbers(entry.at("widths")),
                     numbers(entry.at("spacings")));
  const json::array& values = entry.at("values").as_array();
  const int spacing_count = table.spacingCount();
  const size_t points
      = table.widthCount() * spacing_count * (spacing_count + 1) / 2;
  if (values.size() != points) {
    throw std::runtime_error("lateral table of " + key.layer
                             + " has the wrong number of values");
  }
  size_t next = 0;
  for (int width_index = 0; width_index < table.widthCount(); width_index++) {
    for (int left_index = 0; left_index < spacing_count; left_index++) {
      for (int right_index = left_index; right_index < spacing_count;
           right_index++) {
        const std::vector<double> value = numbers(values[next++]);
        if (value.size() != 5) {
          throw std::runtime_error("lateral table of " + key.layer
                                   + " has a malformed value");
        }
        table.set(width_index,
                  left_index,
                  right_index,
                  {
                      .ground = value[0],
                      .left = value[1],
                      .right = value[2],
                      .below = value[3],
                      .above = value[4],
                  });
      }
    }
  }
  model.addLateral(key, std::move(table));
}

json::object crossing(const CrossingKey& key, const CrossingTable& table)
{
  json::object entry;
  entry["layer"] = key.layer;
  entry["cover"] = key.cover;
  if (!key.opposite.empty()) {
    entry["opposite"] = key.opposite;
  }
  entry["gaps"] = numbers(table.gaps());
  entry["spacings"] = numbers(table.spacings());
  // Flat, in [spacing][gap] order with no neighbor last.
  json::array total;
  json::array cross;
  for (const CrossingShare& share : table.values()) {
    total.push_back(rounded(share.total));
    cross.push_back(rounded(share.cross));
  }
  entry["total"] = std::move(total);
  entry["cross"] = std::move(cross);
  if (table.hasReach()) {
    const CrossingReach& table_reach = table.reach();
    json::object reach;
    reach["width"] = rounded(table_reach.width);
    reach["past"] = numbers(table_reach.past);
    reach["extents"] = numbers(table_reach.extents);
    // Flat, in [past][extent] order.
    json::array reach_total;
    json::array reach_cross;
    for (const CrossingShare& share : table_reach.values) {
      reach_total.push_back(rounded(share.total));
      reach_cross.push_back(rounded(share.cross));
    }
    reach["total"] = std::move(reach_total);
    reach["cross"] = std::move(reach_cross);
    entry["reach"] = std::move(reach);
  }
  return entry;
}

void readCrossing(const json::object& entry, Model& model)
{
  CrossingKey key{
      .layer = std::string(entry.at("layer").as_string()),
      .cover = std::string(entry.at("cover").as_string()),
      .opposite = "",
  };
  if (const json::value* opposite = entry.if_contains("opposite")) {
    key.opposite = std::string(opposite->as_string());
  }
  const std::vector<double> gaps = numbers(entry.at("gaps"));
  const std::vector<double> spacings = numbers(entry.at("spacings"));
  const std::vector<double> total = numbers(entry.at("total"));
  const std::vector<double> cross = numbers(entry.at("cross"));
  // The two are zipped into shares; the table checks the count against
  // the grids.
  if (total.size() != cross.size()) {
    throw std::runtime_error("crossing table of " + key.layer
                             + " has total and cross arrays that differ");
  }
  std::vector<CrossingShare> values;
  values.reserve(total.size());
  for (size_t i = 0; i < total.size(); i++) {
    values.push_back({.total = total[i], .cross = cross[i]});
  }
  CrossingTable table(gaps, values, spacings);
  if (const json::value* found = entry.if_contains("reach")) {
    const json::object& reach_entry = found->as_object();
    CrossingReach reach;
    reach.width = reach_entry.at("width").to_number<double>();
    reach.past = numbers(reach_entry.at("past"));
    reach.extents = numbers(reach_entry.at("extents"));
    const std::vector<double> reach_total = numbers(reach_entry.at("total"));
    const std::vector<double> reach_cross = numbers(reach_entry.at("cross"));
    if (reach_total.size() != reach_cross.size()) {
      throw std::runtime_error("crossing reach of " + key.layer
                               + " has total and cross arrays that differ");
    }
    for (size_t i = 0; i < reach_total.size(); i++) {
      reach.values.push_back(
          {.total = reach_total[i], .cross = reach_cross[i]});
    }
    table.setReach(std::move(reach));
  }
  model.addCrossing(key, std::move(table));
}

json::object diagonal(const DiagonalKey& key, const DiagonalTable& table)
{
  json::object entry;
  entry["layer"] = key.layer;
  entry["other"] = key.other;
  if (!key.opposite.empty()) {
    entry["opposite"] = key.opposite;
  }
  entry["widths"] = numbers(table.widths());
  entry["gaps"] = numbers(table.gaps());
  entry["spacings"] = numbers(table.spacings());
  entry["far_spacings"] = numbers(table.farSpacings());
  // Flat, in [width][gap][spacing][far] order; each value is [coupling,
  // total_delta, lateral_delta], with plane_delta after them when the
  // table has an opposite plane.
  json::array values;
  values.reserve(table.values().size());
  for (const DiagonalCap& cap : table.values()) {
    json::array value{
        rounded(cap.coupling),
        rounded(cap.total_delta),
        rounded(cap.lateral_delta),
    };
    if (!key.opposite.empty()) {
      value.push_back(rounded(cap.plane_delta));
    }
    values.push_back(std::move(value));
  }
  entry["values"] = std::move(values);
  return entry;
}

void readDiagonal(const json::object& entry, Model& model)
{
  DiagonalKey key{
      .layer = std::string(entry.at("layer").as_string()),
      .other = std::string(entry.at("other").as_string()),
      .opposite = "",
  };
  if (const json::value* opposite = entry.if_contains("opposite")) {
    key.opposite = std::string(opposite->as_string());
  }
  DiagonalTable table(numbers(entry.at("widths")),
                      numbers(entry.at("gaps")),
                      numbers(entry.at("spacings")),
                      numbers(entry.at("far_spacings")));
  const json::array& values = entry.at("values").as_array();
  if (values.size() != table.values().size()) {
    throw std::runtime_error("diagonal table of " + key.layer
                             + " has the wrong number of values");
  }
  const int far_count = table.farCount();
  const int spacing_count = table.spacingCount();
  const int gap_count = table.gapCount();
  for (size_t i = 0; i < values.size(); i++) {
    const std::vector<double> value = numbers(values[i]);
    if (value.size() != 3 && (value.size() != 4 || key.opposite.empty())) {
      throw std::runtime_error("diagonal table of " + key.layer
                               + " has a malformed value");
    }
    const int point = static_cast<int>(i);
    table.set(point / far_count / spacing_count / gap_count,
              (point / far_count / spacing_count) % gap_count,
              (point / far_count) % spacing_count,
              point % far_count,
              {
                  .coupling = value[0],
                  .total_delta = value[1],
                  .lateral_delta = value[2],
                  .plane_delta = value.size() > 3 ? value[3] : 0,
              });
  }
  model.addDiagonal(key, std::move(table));
}

json::object end(const LateralKey& key, const EndTable& table)
{
  json::object entry;
  entry["layer"] = key.layer;
  entry["below"] = key.below;
  entry["above"] = key.above;
  entry["widths"] = numbers(table.widths());
  entry["spacings"] = numbers(table.spacings());
  entry["gaps"] = numbers(table.gaps());
  // Flat, in [width][spacing][gap] order with the open spacing and the
  // missing facing wire last; each value is [total, to the plane below,
  // to the plane above, to the neighbors, to the facing wire].
  json::array values;
  values.reserve(table.values().size());
  for (const EndValue& value : table.values()) {
    values.push_back(json::array{
        rounded(value.total),
        rounded(value.below),
        rounded(value.above),
        rounded(value.lateral),
        rounded(value.facing),
    });
  }
  entry["values"] = std::move(values);
  if (table.hasSides()) {
    // Flat, in [width][left][right] order over the pairs with left <
    // right; each value is [total, to the plane below, to the plane above,
    // to the left neighbor, to the right neighbor].
    json::array sides;
    const int spacing_count = table.spacingCount();
    for (int width_index = 0; std::cmp_less(width_index, table.widths().size());
         width_index++) {
      for (int left_index = 0; left_index < spacing_count; left_index++) {
        for (int right_index = left_index + 1; right_index < spacing_count;
             right_index++) {
          const EndSides value
              = table.sides(width_index, left_index, right_index);
          sides.push_back(json::array{
              rounded(value.total),
              rounded(value.below),
              rounded(value.above),
              rounded(value.left),
              rounded(value.right),
          });
        }
      }
    }
    entry["sides"] = std::move(sides);
  }
  if (table.hasCorners()) {
    // By width: [inner total, to the plane below, to the plane above, outer
    // total, below, above].
    json::array corners;
    for (int width_index = 0; std::cmp_less(width_index, table.widths().size());
         width_index++) {
      const Corners& value = table.corners(width_index);
      corners.push_back(json::array{
          rounded(value.inner.total),
          rounded(value.inner.below),
          rounded(value.inner.above),
          rounded(value.outer.total),
          rounded(value.outer.below),
          rounded(value.outer.above),
      });
    }
    entry["corners"] = std::move(corners);
  }
  return entry;
}

void readEnd(const json::object& entry, Model& model)
{
  const LateralKey key{
      .layer = std::string(entry.at("layer").as_string()),
      .below = std::string(entry.at("below").as_string()),
      .above = std::string(entry.at("above").as_string()),
  };
  EndTable table(numbers(entry.at("widths")),
                 numbers(entry.at("spacings")),
                 numbers(entry.at("gaps")));
  const json::array& values = entry.at("values").as_array();
  if (values.size() != table.values().size()) {
    throw std::runtime_error("end table of " + key.layer
                             + " has the wrong number of values");
  }
  const int gap_count = table.gapCount();
  const int spacing_count = table.spacingCount();
  for (size_t i = 0; i < values.size(); i++) {
    const std::vector<double> value = numbers(values[i]);
    if (value.size() != 5) {
      throw std::runtime_error("end table of " + key.layer
                               + " has a malformed value");
    }
    const int point = static_cast<int>(i);
    table.set(point / gap_count / spacing_count,
              (point / gap_count) % spacing_count,
              point % gap_count,
              {
                  .total = value[0],
                  .below = value[1],
                  .above = value[2],
                  .lateral = value[3],
                  .facing = value[4],
              });
  }
  if (const json::value* found = entry.if_contains("sides")) {
    const json::array& sides = found->as_array();
    const int width_count = static_cast<int>(table.widths().size());
    if (static_cast<int>(sides.size())
        != width_count * spacing_count * (spacing_count - 1) / 2) {
      throw std::runtime_error("end table of " + key.layer
                               + " has the wrong number of sides");
    }
    size_t next = 0;
    for (int width_index = 0; width_index < width_count; width_index++) {
      for (int left_index = 0; left_index < spacing_count; left_index++) {
        for (int right_index = left_index + 1; right_index < spacing_count;
             right_index++) {
          const std::vector<double> value = numbers(sides[next++]);
          if (value.size() != 5) {
            throw std::runtime_error("end table of " + key.layer
                                     + " has a malformed side");
          }
          table.setSides(width_index,
                         left_index,
                         right_index,
                         {
                             .total = value[0],
                             .below = value[1],
                             .above = value[2],
                             .left = value[3],
                             .right = value[4],
                         });
        }
      }
    }
  }
  if (const json::value* found = entry.if_contains("corners")) {
    const json::array& corners = found->as_array();
    if (corners.size() != table.widths().size()) {
      throw std::runtime_error("end table of " + key.layer
                               + " has the wrong number of corners");
    }
    for (size_t width_index = 0; width_index < corners.size(); width_index++) {
      const std::vector<double> value = numbers(corners[width_index]);
      if (value.size() != 6) {
        throw std::runtime_error("end table of " + key.layer
                                 + " has a malformed corner");
      }
      table.setCorners(
          static_cast<int>(width_index),
          {
              .inner
              = {.total = value[0], .below = value[1], .above = value[2]},
              .outer
              = {.total = value[3], .below = value[4], .above = value[5]},
          });
    }
  }
  model.addEnd(key, std::move(table));
}

}  // namespace

void writeModel(const Model& model,
                const ModelSource& source,
                std::ostream& out)
{
  json::object root;
  root["format"] = "pex model";
  root["version"] = kModelFormatVersion;
  root["technology"] = source.technology;
  root["source"] = source.file;
  root["fingerprint"] = source.fingerprint;
  root["stack"] = source.stack;
  json::array laterals;
  for (const auto& [key, table] : model.laterals()) {
    laterals.push_back(lateral(key, table));
  }
  root["lateral"] = std::move(laterals);
  json::array crossings;
  for (const auto& [key, table] : model.crossings()) {
    crossings.push_back(crossing(key, table));
  }
  root["crossing"] = std::move(crossings);
  json::array diagonals;
  for (const auto& [key, table] : model.diagonals()) {
    diagonals.push_back(diagonal(key, table));
  }
  root["diagonal"] = std::move(diagonals);
  json::array ends;
  for (const auto& [key, table] : model.ends()) {
    ends.push_back(end(key, table));
  }
  root["end"] = std::move(ends);
  out << json::serialize(root) << '\n';
}

void writeModelFile(const Model& model,
                    const ModelSource& source,
                    const std::string& path)
{
  const std::string temporary = path + ".tmp";
  {
    std::ofstream out(temporary);
    if (!out.good()) {
      throw std::runtime_error("cannot write " + temporary);
    }
    writeModel(model, source, out);
    if (!out.good()) {
      throw std::runtime_error("cannot write " + temporary);
    }
  }
  std::error_code error;
  std::filesystem::rename(temporary, path, error);
  if (error) {
    throw std::runtime_error("cannot replace " + path + ": " + error.message());
  }
}

Model readModel(std::istream& in, ModelSource* source)
{
  std::stringstream buffer;
  buffer << in.rdbuf();
  json::value root;
  try {
    root = json::parse(buffer.str());
  } catch (const std::exception& error) {
    throw std::runtime_error(std::string("cannot parse the model: ")
                             + error.what());
  }
  Model model;
  try {
    const json::object& document = root.as_object();
    if (document.at("format").as_string() != "pex model") {
      throw std::runtime_error("not a pex model");
    }
    const int version = document.at("version").to_number<int>();
    if (version != kModelFormatVersion && version != kModelFormatVersion - 1) {
      throw std::runtime_error("model format version " + std::to_string(version)
                               + "; this build reads "
                               + std::to_string(kModelFormatVersion));
    }
    if (source != nullptr) {
      source->technology = std::string(document.at("technology").as_string());
      source->file = std::string(document.at("source").as_string());
      source->fingerprint = std::string(document.at("fingerprint").as_string());
      const json::value* stack = document.if_contains("stack");
      source->stack = stack == nullptr ? "" : std::string(stack->as_string());
    }
    // A kind of table the file does not have is simply absent.
    auto tables = [&](const char* kind) -> const json::array& {
      static const json::array none;
      const json::value* found = document.if_contains(kind);
      return found == nullptr ? none : found->as_array();
    };
    for (const json::value& entry : tables("lateral")) {
      readLateral(entry.as_object(), model);
    }
    for (const json::value& entry : tables("crossing")) {
      readCrossing(entry.as_object(), model);
    }
    for (const json::value& entry : tables("diagonal")) {
      readDiagonal(entry.as_object(), model);
    }
    for (const json::value& entry : tables("end")) {
      readEnd(entry.as_object(), model);
    }

  } catch (const std::runtime_error&) {
    throw;
  } catch (const std::exception& error) {
    // Boost.JSON's own errors included.
    throw std::runtime_error(std::string("malformed model: ") + error.what());
  }
  return model;
}

Model readModelFile(const std::string& path, ModelSource* source)
{
  std::ifstream in(path);
  if (!in.good()) {
    throw std::runtime_error("cannot read " + path);
  }
  return readModel(in, source);
}

}  // namespace pex
