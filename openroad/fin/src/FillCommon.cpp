// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2020-2026, The OpenROAD Authors

#include "FillCommon.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <exception>
#include <functional>
#include <limits>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

#include "boost/property_tree/json_parser.hpp"
#include "odb/dbShape.h"
#include "odb/dbTypes.h"

namespace fin {
using odb::dbBlock;
using odb::dbInstShapeItr;
using odb::dbShape;
using odb::dbTech;
using odb::dbTechLayer;
using odb::dbTechLayerDir;
using odb::dbTechVia;
using odb::dbVia;
using odb::dbWire;
using odb::dbWireShapeItr;
using odb::Rect;
using utl::FIN;
namespace pt = boost::property_tree;

Polygon90 makeRect(const int x_lo,
                   const int y_lo,
                   const int x_hi,
                   const int y_hi)
{
  using Pt = Polygon90::point_type;
  const std::array<Pt, 4> pts
      = {Pt(x_lo, y_lo), Pt(x_hi, y_lo), Pt(x_hi, y_hi), Pt(x_lo, y_hi)};

  Polygon90 poly;
  poly.set(pts.begin(), pts.end());
  return poly;
}

static void insertShape(const dbShape& shape,
                        Polygon90Set& polygon_set,
                        dbTechLayer* layer)
{
  const auto type = shape.getType();
  switch (type) {
    case dbShape::VIA:
    case dbShape::TECH_VIA: {
      dbTechLayer* top;
      dbTechLayer* bottom;
      if (type == dbShape::VIA) {
        dbVia* via = shape.getVia();
        top = via->getTopLayer();
        bottom = via->getBottomLayer();
      } else {
        dbTechVia* via = shape.getTechVia();
        top = via->getTopLayer();
        bottom = via->getBottomLayer();
      }

      if (top != layer && bottom != layer) {
        return;
      }
      std::vector<dbShape> boxes;
      dbShape::getViaBoxes(shape, boxes);
      for (auto& box : boxes) {
        if (box.getTechLayer() == layer) {
          polygon_set.insert(
              makeRect(box.xMin(), box.yMin(), box.xMax(), box.yMax()));
        }
      }
      break;
    }
    case dbShape::SEGMENT:
      if (shape.getTechLayer() == layer) {
        polygon_set.insert(
            makeRect(shape.xMin(), shape.yMin(), shape.xMax(), shape.yMax()));
      }
      break;
    case dbShape::TECH_VIA_BOX:
    case dbShape::VIA_BOX:
      if (shape.getTechLayer() == layer) {
        polygon_set.insert(
            makeRect(shape.xMin(), shape.yMin(), shape.xMax(), shape.yMax()));
      }
      break;
  }
}

Polygon90Set collectNonFillShapes(dbBlock* block,
                                  dbTechLayer* layer,
                                  const bool include_obstructions)
{
  Polygon90Set non_fill;
  dbShape shape;

  dbWireShapeItr shapes;
  for (auto net : block->getNets()) {
    dbWire* wire = net->getWire();
    if (!wire) {
      continue;
    }
    for (shapes.begin(wire); shapes.next(shape);) {
      insertShape(shape, non_fill, layer);
    }
  }

  std::vector<dbShape> via_shapes;
  for (auto net : block->getNets()) {
    for (auto swire : net->getSWires()) {
      for (auto sbox : swire->getWires()) {
        if (sbox->isVia()) {
          const Rect rect = sbox->getBox();
          if (auto* via = sbox->getTechVia()) {
            shape.setVia(via, rect);
          } else {
            shape.setVia(sbox->getBlockVia(), rect);
          }
          dbShape::getViaBoxes(shape, via_shapes);
          for (auto& via_shape : via_shapes) {
            insertShape(via_shape, non_fill, layer);
          }
        } else if (sbox->getTechLayer() == layer) {
          non_fill.insert(
              makeRect(sbox->xMin(), sbox->yMin(), sbox->xMax(), sbox->yMax()));
        }
      }
    }
  }

  dbInstShapeItr insts(false);
  for (auto inst : block->getInsts()) {
    const auto type
        = include_obstructions ? dbInstShapeItr::ALL : dbInstShapeItr::PINS;
    for (insts.begin(inst, type); insts.next(shape);) {
      insertShape(shape, non_fill, layer);
    }
  }

  for (auto* term : block->getBTerms()) {
    for (auto* pin : term->getBPins()) {
      for (auto* box : pin->getBoxes()) {
        if (box->getTechLayer() == layer) {
          non_fill.insert(
              makeRect(box->xMin(), box->yMin(), box->xMax(), box->yMax()));
        }
      }
    }
  }
  for (auto obstruction : block->getObstructions()) {
    auto* box = obstruction->getBBox();
    if (include_obstructions
        && (obstruction->isFillObstruction() || obstruction->isSystemReserved())
        && box->getTechLayer() == layer) {
      non_fill.insert(
          makeRect(box->xMin(), box->yMin(), box->xMax(), box->yMax()));
    }
  }

  return non_fill;
}

Polygon90Set collectLayerObstructions(dbBlock* block, dbTechLayer* layer)
{
  Polygon90Set obstructions;
  dbInstShapeItr shapes(false);
  dbShape shape;
  for (auto* inst : block->getInsts()) {
    for (shapes.begin(inst, dbInstShapeItr::OBSTRUCTIONS);
         shapes.next(shape);) {
      insertShape(shape, obstructions, layer);
    }
  }
  return obstructions;
}

Polygon90Set collectFillShapes(dbBlock* block, dbTechLayer* layer)
{
  Polygon90Set fills;
  for (auto* fill : block->getFills()) {
    if (fill->getTechLayer() == layer) {
      odb::Rect rectangle;
      fill->getRect(rectangle);
      fills.insert(makeRect(rectangle.xMin(),
                            rectangle.yMin(),
                            rectangle.xMax(),
                            rectangle.yMax()));
    }
  }
  return fills;
}

std::pair<int, int> getSpacing(dbTechLayer* layer, const FillShapesConfig& cfg)
{
  const bool is_horiz = layer->getDirection() == dbTechLayerDir::HORIZONTAL;
  int space_x = cfg.space_to_fill;
  int space_y = space_x;
  if (is_horiz) {
    space_x = std::max(space_x, cfg.space_line_end);
  } else {
    space_y = std::max(space_y, cfg.space_line_end);
  }

  return std::make_pair(space_x, space_y);
}

void pruneFillArea(Polygon90Set& fill_area,
                   dbTechLayer* layer,
                   const FillShapesConfig& cfg)
{
  auto [space_x, space_y] = getSpacing(layer, cfg);

  Polygon90Set pruned(fill_area);
  grow_and(pruned, space_x, space_x, space_y, space_y);
  fill_area -= pruned;
}

namespace {
int64_t floorDivide(const int64_t value, const int64_t divisor)
{
  return value / divisor - (value % divisor < 0 ? 1 : 0);
}

int64_t ceilDivide(const int64_t value, const int64_t divisor)
{
  return -floorDivide(-value, divisor);
}

void validatePatternGrid(const int width,
                         const int height,
                         const int space_x,
                         const int space_y,
                         const FillShapesConfig& config)
{
  const int grid = config.manufacturing_grid;
  if (width <= 0 || height <= 0 || space_x < 0 || space_y < 0 || grid <= 0) {
    throw std::invalid_argument(
        "Fill pattern requires positive sizes/grid and nonnegative spacing.");
  }
  if (width % grid != 0 || height % grid != 0) {
    throw std::invalid_argument(
        "Fill dimensions (" + std::to_string(width) + ", "
        + std::to_string(height)
        + " DBU) must be multiples of the manufacturing grid ("
        + std::to_string(grid) + " DBU).");
  }
  if ((int64_t{width} + space_x) % grid != 0
      || (int64_t{height} + space_y) % grid != 0) {
    throw std::invalid_argument(
        "Fill pitches must be multiples of the manufacturing grid ("
        + std::to_string(grid) + " DBU).");
  }
  if (config.pattern_origin.x() % grid != 0
      || config.pattern_origin.y() % grid != 0) {
    throw std::invalid_argument(
        "Fill pattern origin must lie on the manufacturing grid ("
        + std::to_string(grid) + " DBU).");
  }
  if (config.stagger) {
    const int x = config.stagger_offset.x();
    const int y = config.stagger_offset.y();
    if (x < 0 || y < 0 || (x == 0 && y == 0) || (x != 0 && y != 0)) {
      throw std::invalid_argument(
          "stagger ON requires a positive offset on exactly one axis.");
    }
    if (x % grid != 0 || y % grid != 0) {
      throw std::invalid_argument(
          "Active stagger_offset must be a multiple of the manufacturing grid ("
          + std::to_string(grid) + " DBU).");
    }
  }
}

std::vector<Rectangle> staggerSites(const Rectangle& bounds,
                                    const int width,
                                    const int height,
                                    const int64_t pitch_x,
                                    const int64_t pitch_y,
                                    const FillShapesConfig& config)
{
  std::vector<Rectangle> result;
  for (int row_parity = 0; row_parity < 2; ++row_parity) {
    for (int col_parity = 0; col_parity < 2; ++col_parity) {
      const int64_t base_x = int64_t{config.pattern_origin.x()}
                             + col_parity * pitch_x
                             + int64_t{row_parity} * config.stagger_offset.x();
      const int64_t base_y = int64_t{config.pattern_origin.y()}
                             + row_parity * pitch_y
                             + int64_t{col_parity} * config.stagger_offset.y();
      const int64_t first_x
          = base_x
            + ceilDivide(int64_t{xl(bounds)} - base_x, 2 * pitch_x) * 2
                  * pitch_x;
      const int64_t first_y
          = base_y
            + ceilDivide(int64_t{yl(bounds)} - base_y, 2 * pitch_y) * 2
                  * pitch_y;
      for (int64_t y = first_y; y + height <= yh(bounds); y += 2 * pitch_y) {
        for (int64_t x = first_x; x + width <= xh(bounds); x += 2 * pitch_x) {
          result.emplace_back(x, y, x + width, y + height);
        }
      }
    }
  }
  return result;
}

}  // namespace

void validateFillShapes(const FillShapesConfig& config)
{
  for (const auto& [width, height] : config.shapes) {
    validatePatternGrid(width,
                        height,
                        config.space_to_fill,
                        std::max(config.space_to_fill, config.space_line_end),
                        config);
  }
}

Polygon90Set makeFillPattern(const Rectangle& bounds,
                             const int width,
                             const int height,
                             const int space_x,
                             const int space_y,
                             const FillShapesConfig& config)
{
  validatePatternGrid(width, height, space_x, space_y, config);
  const int64_t pitch_x = int64_t{width} + space_x;
  const int64_t pitch_y = int64_t{height} + space_y;
  Polygon90Set result;
  if (!config.stagger) {
    const int grid = config.manufacturing_grid;
    const int64_t first_x = ceilDivide(xl(bounds), grid) * grid;
    const int64_t first_y = ceilDivide(yl(bounds), grid) * grid;
    for (int64_t x = first_x; x + width <= xh(bounds); x += pitch_x) {
      for (int64_t y = first_y; y + height <= yh(bounds); y += pitch_y) {
        result.insert(Rectangle(x, y, x + width, y + height));
      }
    }
    return result;
  }
  auto sites = staggerSites(bounds, width, height, pitch_x, pitch_y, config);
  for (const auto& rect : sites) {
    result.insert(rect);
  }
  return result;
}

namespace {
int readDistance(const pt::ptree& tree, const char* key, const int dbu)
{
  const double raw = tree.get<double>(key) * dbu;
  const double value = std::round(raw);
  if (!std::isfinite(raw) || raw < 0 || !std::isfinite(value)
      || value > std::numeric_limits<int>::max()) {
    throw std::invalid_argument(std::string("Invalid fill rule: ") + key);
  }
  return static_cast<int>(value);
}

FillShapesConfig readShapes(const pt::ptree& tree,
                            const int dbu,
                            const int manufacturing_grid)
{
  FillShapesConfig config;
  config.manufacturing_grid = manufacturing_grid;
  config.space_to_fill = readDistance(tree, "space_to_fill", dbu);
  config.space_to_non_fill = readDistance(tree, "space_to_non_fill", dbu);
  if (tree.get_child_optional("space_line_end")) {
    config.space_line_end = readDistance(tree, "space_line_end", dbu);
  }
  const auto& widths = tree.get_child("width");
  const auto& heights = tree.get_child("height");
  if (widths.empty() || widths.size() != heights.size()) {
    throw std::invalid_argument(
        "Fill width/height lists must be nonempty and equal in length.");
  }
  auto height = heights.begin();
  for (const auto& [unused, width] : widths) {
    const int w = readDistance(width, "", dbu);
    const int h = readDistance((height++)->second, "", dbu);
    if (w == 0 || h == 0) {
      throw std::invalid_argument("Fill dimensions must be positive in DBU.");
    }
    config.shapes.emplace_back(w, h);
  }
  return config;
}

void readStagger(const pt::ptree& tree, const int dbu, FillShapesConfig& config)
{
  const auto mode = tree.get<std::string>("stagger", "OFF");
  if (mode != "ON" && mode != "OFF") {
    throw std::invalid_argument("stagger must be ON or OFF.");
  }
  config.stagger = mode == "ON";
  const auto offset = tree.get_child_optional("stagger_offset");
  if (!offset) {
    if (config.stagger) {
      throw std::invalid_argument(
          "stagger ON requires stagger_offset: [x, y] in microns.");
    }
    return;
  }
  if (offset->size() != 2 || !offset->data().empty()) {
    throw std::invalid_argument(
        "stagger_offset must be an array of two distances in microns.");
  }
  std::array<int, 2> values{};
  std::array<bool, 2> nonzero{};
  size_t index = 0;
  for (const auto& [name, value] : *offset) {
    if (!name.empty() || !value.empty()) {
      throw std::invalid_argument(
          "stagger_offset must contain two numeric distances.");
    }
    const double offset_um = value.get_value<double>();
    if (offset_um < 0) {
      throw std::invalid_argument(
          "stagger_offset must contain nonnegative distances.");
    }
    nonzero[index] = offset_um != 0.0;
    const double distance = std::round(offset_um * dbu);
    if (!std::isfinite(distance) || distance < std::numeric_limits<int>::min()
        || distance > std::numeric_limits<int>::max()) {
      throw std::invalid_argument(
          "stagger_offset must be finite and representable in DBU.");
    }
    values[index++] = static_cast<int>(distance);
  }
  if (nonzero[0] && nonzero[1]) {
    throw std::invalid_argument(
        "stagger_offset must select only one axis: [x, 0] or [0, y].");
  }
  if (config.stagger && !nonzero[0] && !nonzero[1]) {
    throw std::invalid_argument(
        "stagger ON requires a positive offset on the active axis.");
  }
  if (config.stagger && values[0] == 0 && values[1] == 0) {
    throw std::invalid_argument(
        "stagger ON offset must round to at least one DBU on the active axis.");
  }
  config.stagger_offset = odb::Point(values[0], values[1]);
}

FillLayerConfig readLayer(const pt::ptree& tree,
                          const int dbu,
                          const int manufacturing_grid)
{
  FillLayerConfig config;
  config.space_to_outline = readDistance(tree, "space_to_outline", dbu);
  const auto& non_opc = tree.get_child("non-opc");
  config.non_opc = readShapes(non_opc, dbu, manufacturing_grid);
  config.non_opc.space_line_end = 0;
  readStagger(non_opc, dbu, config.non_opc);
  validateFillShapes(config.non_opc);
  config.num_masks = non_opc.get_child("datatype").size();
  const auto opc = tree.get_child_optional("opc");
  config.has_opc = opc.has_value();
  if (opc) {
    config.opc = readShapes(*opc, dbu, manufacturing_grid);
    config.opc_halo = readDistance(*opc, "halo", dbu);
    validateFillShapes(config.opc);
  }
  return config;
}

void appendShapeCandidates(Polygon90Set& remaining,
                           dbTechLayer* layer,
                           const FillShapesConfig& config,
                           int width,
                           int height,
                           const bool has_next_size,
                           std::vector<Rectangle>& candidates)
{
  if ((layer->getDirection() == dbTechLayerDir::HORIZONTAL && width < height)
      || (layer->getDirection() != dbTechLayerDir::HORIZONTAL
          && height < width)) {
    std::swap(width, height);
  }
  const auto [space_x, space_y] = getSpacing(layer, config);
  Polygon90Set available = remaining;
  const int ew = std::max(width / 2 - 1, 0);
  const int ns = std::max(height / 2 - 1, 0);
  shrink(available, ew, ew, ns, ns);
  bloat(available, ew, ew, ns, ns);
  pruneFillArea(available, layer, config);
  std::vector<Polygon90> polygons;
  available.get(polygons);
  Polygon90Set occupied;
  for (const auto& polygon : polygons) {
    Rectangle bounds;
    extents(bounds, polygon);
    const Polygon90Set lattice
        = makeFillPattern(bounds, width, height, space_x, space_y, config);
    Polygon90Set fills = lattice & polygon;
    const int64_t area = int64_t{width} * height;
    keep(fills, area, area, width - 1, width, height - 1, height);
    fills.get_rectangles(candidates);
    if (has_next_size) {
      occupied += bloat(fills, space_x, space_x, space_y, space_y);
    }
  }
  if (has_next_size) {
    remaining -= occupied;
  }
}
}  // namespace

FillLayerConfigs loadFillRules(const char* filename,
                               dbTech* tech,
                               utl::Logger* logger)
{
  try {
    pt::ptree tree;
    pt::read_json(filename, tree);
    FillLayerConfigs result;
    const int dbu = tech->getDbUnitsPerMicron();
    const int grid = std::max(tech->getManufacturingGrid(), 1);
    for (const auto& [unused, layer] : tree.get_child("layers")) {
      const FillLayerConfig config = readLayer(layer, dbu, grid);
      const auto names = layer.get_child_optional("names");
      if (names) {
        for (const auto& [unused_name, name] : *names) {
          auto* tech_layer = tech->findLayer(name.data().c_str());
          if (tech_layer == nullptr) {
            logger->error(
                FIN, 1, "Layer {} in names was not found.", name.data());
          }
          result[tech_layer] = config;
        }
      } else {
        const auto name = layer.get<std::string>("name");
        auto* tech_layer = tech->findLayer(name.c_str());
        if (tech_layer == nullptr) {
          logger->error(FIN, 2, "Layer {} not found.", name);
        }
        result[tech_layer] = config;
      }
    }
    return result;
  } catch (const std::invalid_argument& error) {
    logger->error(
        FIN, 39, "Invalid fill rules in '{}': {}", filename, error.what());
  } catch (const pt::ptree_error& error) {
    logger->error(FIN,
                  40,
                  "Cannot read fill rules from '{}': {}",
                  filename,
                  error.what());
  }
}

std::vector<Rectangle> makeFillCandidates(const Polygon90Set& area,
                                          dbTechLayer* layer,
                                          const FillShapesConfig& config)
{
  std::vector<Polygon90> polygons;
  area.get(polygons);
  std::vector<Rectangle> candidates;
  for (const auto& polygon : polygons) {
    Polygon90Set remaining;
    remaining.insert(polygon);
    for (size_t i = 0; i < config.shapes.size(); ++i) {
      const auto [width, height] = config.shapes[i];
      appendShapeCandidates(remaining,
                            layer,
                            config,
                            width,
                            height,
                            i + 1 < config.shapes.size(),
                            candidates);
    }
  }
  return candidates;
}

std::vector<Rectangle> makeFillAlternatives(
    const Polygon90Set& area,
    dbTechLayer* layer,
    const FillShapesConfig& config,
    const std::vector<Rectangle>& selected,
    const double required_area,
    const double maximum_area)
{
  auto alternatives = config;
  std::erase_if(alternatives.shapes, [maximum_area](const auto& shape) {
    return static_cast<double>(shape.first) * shape.second > maximum_area;
  });
  if (alternatives.shapes.empty()) {
    return {};
  }
  std::stable_sort(
      alternatives.shapes.begin(),
      alternatives.shapes.end(),
      [required_area](const auto& a, const auto& b) {
        const double area_a = static_cast<double>(a.first) * a.second;
        const double area_b = static_cast<double>(b.first) * b.second;
        const bool covers_a = area_a >= required_area;
        const bool covers_b = area_b >= required_area;
        if (covers_a != covers_b) {
          return covers_a;
        }
        return covers_a ? area_a < area_b : area_a > area_b;
      });
  // Only selected shapes reserve space when generating a fallback packing.
  Polygon90Set occupied;
  for (const auto& rectangle : selected) {
    occupied.insert(rectangle);
  }
  const auto [space_x, space_y] = getSpacing(layer, config);
  bloat(occupied, space_x, space_x, space_y, space_y);
  const Polygon90Set available = area - occupied;
  std::vector<Rectangle> candidates;
  for (const auto& shape : alternatives.shapes) {
    auto single_size = config;
    single_size.shapes = {shape};
    const auto packing = makeFillCandidates(available, layer, single_size);
    candidates.insert(candidates.end(), packing.begin(), packing.end());
  }
  return candidates;
}

double rectangleArea(const Rectangle& rectangle)
{
  return (static_cast<double>(xh(rectangle)) - xl(rectangle))
         * (static_cast<double>(yh(rectangle)) - yl(rectangle));
}
void forEachFillTile(const size_t count,
                     const int num_threads,
                     const std::function<void(size_t)>& task)
{
  if (num_threads < 1) {
    throw std::invalid_argument("Fill thread count must be positive.");
  }
  std::exception_ptr failure;
#pragma omp parallel for num_threads(num_threads) schedule(dynamic)
  for (size_t i = 0; i < count; ++i) {
    try {
      task(i);
    } catch (...) {
#pragma omp critical(fin_fill_failure)
      {
        if (!failure) {
          failure = std::current_exception();
        }
      }
    }
  }
  if (failure) {
    std::rethrow_exception(failure);
  }
}
}  // namespace fin
