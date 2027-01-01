// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2023-2025, The OpenROAD Authors

#include "sroute.h"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <limits>
#include <vector>

#include "domain.h"
#include "grid.h"
#include "odb/PtrSetMap.h"
#include "odb/db.h"
#include "odb/dbSet.h"
#include "odb/isotropy.h"
#include "pdn/PdnGen.hh"
#include "shape.h"
#include "utl/Logger.h"

namespace pdn {

using utl::PDN;

SRoute::SRoute(PdnGen* pdngen, odb::dbDatabase* db, utl::Logger* logger)
    : logger_(logger), pdngen_(pdngen), db_(db)
{
}

std::vector<odb::dbSBox*> SRoute::findRingShapes(odb::dbNet* net,
                                                 uint32_t& h_dy)
{
  // find all strips for the ring
  uint32_t h_dx = 0;
  uint32_t v_dy = 0;
  for (auto* swire : net->getSWires()) {
    for (auto* wire : swire->getWires()) {
      v_dy = std::max(wire->getDY(), v_dy);
      h_dx = std::max(wire->getDX(), h_dx);
    }
  }

  uint32_t v_dx = 0;
  for (auto* swire : net->getSWires()) {
    for (auto* wire : swire->getWires()) {
      if (wire->getDY() == v_dy) {
        v_dx = std::max(wire->getDX(), v_dx);
      }
      if (wire->getDX() == h_dx) {
        h_dy = std::max(wire->getDY(), h_dy);
      }
    }
  }

  std::vector<odb::dbSBox*> shapes;
  for (auto* swire : net->getSWires()) {
    for (auto* wire : swire->getWires()) {
      if (((wire->getDY() == h_dy) && (wire->getDX() == h_dx))
          || ((wire->getDX() == v_dx) && (wire->getDY() == v_dy))) {
        shapes.push_back(wire);
      }
    }
  }

  return shapes;
}

void SRoute::addSrouteInst(odb::dbNet* net,
                           odb::dbInst* inst,
                           const char* iterm_name,
                           const std::vector<odb::dbSBox*>& ring)
{
  odb::dbITerm* iterm = inst->findITerm(iterm_name);
  if (!iterm) {
    logger_->error(PDN,
                   115,
                   "Can't find iterm {} on inst {}",
                   iterm_name,
                   inst->getName());
  }
  iterm->disconnect();
  iterm->connect(net);

  int iterm_x = 0;
  int iterm_y = 0;
  iterm->getAvgXY(&iterm_x, &iterm_y);

  int i = 0;
  int best_i = 0;
  int low = std::numeric_limits<int>::max();
  for (auto* wire : ring) {
    const int wire_x = (wire->xMin() + wire->xMax()) / 2;
    const int wire_y = (wire->yMin() + wire->yMax()) / 2;
    const int dist = std::abs(wire_x - iterm_x) + std::abs(wire_y - iterm_y);
    if (dist < low) {
      best_i = i;
      low = dist;
    }
    i++;
  }

  if (sroute_itermss_.empty()) {
    sroute_itermss_.resize(ring.size());
  }
  sroute_itermss_[best_i].push_back(iterm);
}

void SRoute::addViaArray(odb::dbSWire* swire,
                         const std::vector<odb::dbTechVia*>& techvias,
                         const int max_rows,
                         const int max_columns,
                         const int cut_pitch_x,
                         const int cut_pitch_y,
                         const int64_t x_span,
                         const int64_t y_span,
                         const int64_t x_center,
                         const int64_t y_center)
{
  for (auto* via : techvias) {
    odb::dbSet<odb::dbBox> boxes = via->getBoxes();
    if (boxes.empty()) {
      continue;
    }
    odb::dbBox* box = *boxes.begin();
    const int64_t via_width = box->getDX();
    const int64_t via_height = box->getDY();
    const int64_t x_step = cut_pitch_x + via_width;
    const int64_t y_step = cut_pitch_y + via_height;
    if (x_step <= 0 || y_step <= 0) {
      continue;
    }
    const int64_t avail_rows
        = std::max<int64_t>(0, (y_span - cut_pitch_y) / y_step);
    const int64_t avail_cols
        = std::max<int64_t>(0, (x_span - cut_pitch_x) / x_step);
    const int64_t rows = std::min<int64_t>(std::max(0, max_rows), avail_rows);
    const int64_t cols
        = std::min<int64_t>(std::max(0, max_columns), avail_cols);
    const int64_t half_rows = rows / 2;
    const int64_t half_cols = cols / 2;

    int64_t row = (rows % 2 == 1)
                      ? y_center - half_rows * (via_height + cut_pitch_y)
                            - via_height / 2
                      : y_center - half_rows * via_height
                            - std::max<int64_t>(half_rows - 1, 0) * cut_pitch_y
                            - cut_pitch_y / 2;
    for (int64_t r = 0; r < rows; r++) {
      int64_t col
          = (cols % 2 == 1)
                ? x_center - half_cols * (via_width + cut_pitch_x)
                      - via_width / 2
                : x_center - half_cols * via_width
                      - std::max<int64_t>(half_cols - 1, 0) * cut_pitch_x
                      - cut_pitch_x / 2;
      for (int64_t c = 0; c < cols; c++) {
        odb::dbSBox::create(swire,
                            via,
                            col + via_width / 2,
                            row + via_height / 2,
                            odb::dbWireShapeType::NONE);
        col += x_step;
      }
      row += y_step;
    }
  }
}

void SRoute::createSrouteWires(
    const char* net_name,
    const char* outer_net_name,
    odb::dbTechLayer* layer0,
    odb::dbTechLayer* /* layer1 */,
    const int cut_pitch_x,
    const int cut_pitch_y,
    const std::vector<odb::dbTechViaGenerateRule*>& /* vias */,
    const std::vector<odb::dbTechVia*>& techvias,
    const int max_rows,
    const int max_columns,
    const std::vector<odb::dbTechLayer*>& ongrid,
    const std::vector<int>& metalwidths,
    const std::vector<int>& metalspaces,
    const std::vector<odb::dbInst*>& insts)
{
  auto* block = db_->getChip()->getBlock();

  odb::dbNet* net = block->findNet(net_name);
  if (!net) {
    logger_->error(PDN, 116, "Can't find net {}", net_name);
  }

  odb::dbNet* outer_net = nullptr;
  if (outer_net_name != nullptr && outer_net_name[0] != '\0') {
    outer_net = block->findNet(outer_net_name);
    if (!outer_net) {
      logger_->error(PDN, 122, "Can't find outer net {}", outer_net_name);
    }
  }

  if (ongrid.empty()) {
    logger_->error(PDN, 119, "No ongrid layers specified for sroute.");
  }
  if (metalwidths.empty()) {
    logger_->error(PDN, 120, "No metal widths specified for sroute.");
  }

  uint32_t h_dy = 0;
  auto ring = findRingShapes(net, h_dy);
  if (ring.empty()) {
    logger_->error(PDN, 123, "Can't find ring shapes for net {}", net_name);
  }

  sroute_itermss_.clear();
  for (auto* inst : insts) {
    addSrouteInst(net, inst, net_name, ring);
  }

  int index = 0;
  for (const auto& sroute_iterms : sroute_itermss_) {
    if (sroute_iterms.empty()) {
      ++index;
      continue;
    }
    int64_t sum_iterm_x = 0;
    int64_t sum_iterm_y = 0;
    int high_y = std::numeric_limits<int>::min();
    int low_y = std::numeric_limits<int>::max();
    for (auto* iterm : sroute_iterms) {
      int x = 0;
      int y = 0;
      iterm->getAvgXY(&x, &y);
      sum_iterm_x += x;
      sum_iterm_y += y;
      const odb::Rect bbox = iterm->getBBox();
      low_y = std::min(bbox.yMin(), low_y);
      high_y = std::max(bbox.yMax(), high_y);
    }

    int avg_iterm_x = sum_iterm_x / static_cast<int64_t>(sroute_iterms.size());
    int avg_iterm_y = sum_iterm_y / static_cast<int64_t>(sroute_iterms.size());

    odb::dbTechLayer* metal_layer = layer0;
    odb::dbSBox* pdn_wire = nullptr;
    odb::dbSWire* nwsw = odb::dbSWire::create(net, odb::dbWireType::ROUTED);

    // find closest metal stripe vertical (horizontal)
    // for vertical power ring connection
    if (ring[index]->getDir() == odb::vertical) {
      for (auto* swire : net->getSWires()) {
        for (auto* wire : swire->getWires()) {
          odb::dbTechLayer* stripe_metal_layer = wire->getTechLayer();
          const odb::Orientation2D direction = wire->getDir();
          if ((direction == odb::horizontal)
              && (stripe_metal_layer == metal_layer) && (wire->getDY() != h_dy)
              && (pdn_wire == nullptr
                  || std::abs(wire->yMin() - avg_iterm_y)
                         < std::abs(pdn_wire->yMin() - avg_iterm_y))) {
            pdn_wire = wire;
          }
        }
      }
      if (pdn_wire == nullptr) {
        odb::dbSWire::destroy(nwsw);
        logger_->error(PDN,
                       121,
                       "Can't find horizontal stripe on layer {} for net {}",
                       metal_layer->getName(),
                       net_name);
      }

      odb::dbSBox* right_pdn_wire = nullptr;
      odb::dbSBox* left_pdn_wire = nullptr;
      if (outer_net != nullptr) {
        // find closest wire to right of the center point
        for (auto* swire : outer_net->getSWires()) {
          for (auto* wire : swire->getWires()) {
            const odb::Orientation2D direction = wire->getDir();
            if ((direction == odb::vertical) && (wire->xMax() > avg_iterm_x)
                && (right_pdn_wire == nullptr
                    || wire->xMax() < right_pdn_wire->xMax())) {
              right_pdn_wire = wire;
            }
          }
        }

        // find closest wire to left of the center point
        for (auto* swire : outer_net->getSWires()) {
          for (auto* wire : swire->getWires()) {
            const odb::Orientation2D direction = wire->getDir();
            if ((direction == odb::vertical) && (wire->xMin() < avg_iterm_x)
                && (left_pdn_wire == nullptr
                    || wire->xMin() > left_pdn_wire->xMin())) {
              left_pdn_wire = wire;
            }
          }
        }
      }

      if (!metalspaces.empty()) {
        // if center point is not inside either outer wire
        if (((left_pdn_wire == nullptr)
             || (left_pdn_wire->xMax() <= avg_iterm_x))
            && ((right_pdn_wire == nullptr)
                || (right_pdn_wire->xMin() >= avg_iterm_x))) {
          if ((left_pdn_wire != nullptr)
              && (left_pdn_wire->xMax() + metalspaces[0] + metalwidths[0] / 2)
                     > avg_iterm_x) {
            avg_iterm_x
                = left_pdn_wire->xMax() + metalspaces[0] + metalwidths[0] / 2;
          } else if ((right_pdn_wire != nullptr)
                     && (right_pdn_wire->xMin() - metalspaces[0]
                         - metalwidths[0] / 2)
                            < avg_iterm_x) {
            avg_iterm_x
                = right_pdn_wire->xMin() - metalspaces[0] - metalwidths[0] / 2;
          }
        }
        // if center point is on the rightwire
        else if ((right_pdn_wire != nullptr)
                 && (right_pdn_wire->xMin() < avg_iterm_x)) {
          avg_iterm_x
              = right_pdn_wire->xMin() - metalspaces[0] - metalwidths[0] / 2;
        }
        // if center point is on the leftwire
        else if ((left_pdn_wire != nullptr)
                 && (left_pdn_wire->xMax() > avg_iterm_x)) {
          avg_iterm_x
              = left_pdn_wire->xMax() + metalspaces[0] + metalwidths[0] / 2;
        }
      }

      const int pdn_y_center = (pdn_wire->yMin() + pdn_wire->yMax()) / 2;
      odb::dbSBox::create(nwsw,
                          ongrid.front(),
                          ring[index]->xMin(),
                          pdn_y_center - metalwidths.back() / 2,
                          avg_iterm_x,
                          pdn_y_center + metalwidths.back() / 2,
                          odb::dbWireShapeType::NONE);

      if ((pdn_wire->yMax() > high_y) && (pdn_wire->yMax() > low_y)) {
        odb::dbSBox::create(nwsw,
                            ongrid.back(),
                            avg_iterm_x - metalwidths[0],
                            low_y,
                            avg_iterm_x,
                            pdn_y_center + metalwidths.back() / 2,
                            odb::dbWireShapeType::NONE);
      }
      // middle
      else if ((pdn_wire->yMax() < high_y) && (pdn_wire->yMin() > low_y)) {
        odb::dbSBox::create(nwsw,
                            ongrid.back(),
                            avg_iterm_x - metalwidths[0],
                            low_y,
                            avg_iterm_x,
                            high_y,
                            odb::dbWireShapeType::NONE);
      } else {
        odb::dbSBox::create(nwsw,
                            ongrid.back(),
                            avg_iterm_x - metalwidths[0],
                            pdn_y_center - metalwidths.back() / 2,
                            avg_iterm_x,
                            high_y,
                            odb::dbWireShapeType::NONE);
      }

      if (ongrid.back()->getRoutingLevel()
          < ongrid.front()->getRoutingLevel()) {
        addViaArray(nwsw,
                    techvias,
                    max_rows,
                    max_columns,
                    cut_pitch_x,
                    cut_pitch_y,
                    ring[index]->xMax() - ring[index]->xMin(),
                    metalwidths.back(),
                    (ring[index]->xMin() + ring[index]->xMax()) / 2,
                    pdn_y_center);
      }

      for (size_t i = 1; i + 1 < ongrid.size(); i++) {
        odb::dbSBox::create(nwsw,
                            ongrid[i],
                            avg_iterm_x - metalwidths[0],
                            pdn_y_center - metalwidths.back() / 2,
                            avg_iterm_x,
                            pdn_y_center + metalwidths.back() / 2,
                            odb::dbWireShapeType::NONE);
      }
      addViaArray(nwsw,
                  techvias,
                  max_rows,
                  max_columns,
                  cut_pitch_x,
                  cut_pitch_y,
                  metalwidths[0],
                  metalwidths.back(),
                  avg_iterm_x - metalwidths[0] / 2,
                  pdn_y_center);
      for (auto* iterm : sroute_iterms) {
        odb::Rect bbox = iterm->getBBox();
        if (bbox.xMin() > avg_iterm_x - metalwidths[0]) {
          odb::dbSBox::create(nwsw,
                              ongrid.front(),
                              avg_iterm_x - metalwidths[0],
                              bbox.yMin(),
                              bbox.xMin(),
                              bbox.yMax(),
                              odb::dbWireShapeType::NONE);
        } else if (bbox.xMax() < avg_iterm_x) {
          odb::dbSBox::create(nwsw,
                              ongrid.front(),
                              bbox.xMax(),
                              bbox.yMin(),
                              avg_iterm_x,
                              bbox.yMax(),
                              odb::dbWireShapeType::NONE);
        } else {
          odb::dbSBox::create(nwsw,
                              ongrid.front(),
                              avg_iterm_x - metalwidths[0],
                              bbox.yMin(),
                              avg_iterm_x,
                              bbox.yMax(),
                              odb::dbWireShapeType::NONE);
        }

        addViaArray(nwsw,
                    techvias,
                    max_rows,
                    max_columns,
                    cut_pitch_x,
                    cut_pitch_y,
                    metalwidths[0],
                    bbox.yMax() - bbox.yMin(),
                    avg_iterm_x - metalwidths[0] / 2,
                    (bbox.yMax() + bbox.yMin()) / 2);
      }

    } else {
      pdn_wire = ring[index];

      // check to see if center point is too far
      if ((pdn_wire->xMax() - 1000) < avg_iterm_x) {
        odb::dbSBox::create(nwsw,
                            ongrid.back(),
                            pdn_wire->xMax() - metalwidths[0],
                            pdn_wire->yMin(),
                            pdn_wire->xMax(),
                            high_y,
                            odb::dbWireShapeType::NONE);
        avg_iterm_x = pdn_wire->xMax() - metalwidths[0];
      } else if ((pdn_wire->xMin() + metalwidths[0]) > avg_iterm_x) {
        odb::dbSBox::create(nwsw,
                            ongrid.back(),
                            pdn_wire->xMin(),
                            pdn_wire->yMin(),
                            pdn_wire->xMin() + metalwidths[0],
                            high_y,
                            odb::dbWireShapeType::NONE);
        avg_iterm_x = pdn_wire->xMin() + metalwidths[0];
      } else {
        odb::dbSBox::create(nwsw,
                            ongrid.back(),
                            avg_iterm_x - metalwidths[0] / 2,
                            pdn_wire->yMin(),
                            avg_iterm_x + metalwidths[0] / 2,
                            high_y,
                            odb::dbWireShapeType::NONE);
      }

      for (size_t i = 1; i + 1 < ongrid.size(); i++) {
        odb::dbSBox::create(nwsw,
                            ongrid[i],
                            avg_iterm_x - metalwidths[0] / 2,
                            pdn_wire->yMin(),
                            avg_iterm_x + metalwidths[0] / 2,
                            pdn_wire->yMax(),
                            odb::dbWireShapeType::NONE);
      }

      addViaArray(nwsw,
                  techvias,
                  max_rows,
                  max_columns,
                  cut_pitch_x,
                  cut_pitch_y,
                  metalwidths[0],
                  pdn_wire->yMax() - pdn_wire->yMin(),
                  avg_iterm_x - metalwidths[0] / 2,
                  (pdn_wire->yMin() + pdn_wire->yMax()) / 2);

      for (auto* iterm : sroute_iterms) {
        odb::Rect bbox = iterm->getBBox();
        if (bbox.xMin() > avg_iterm_x + metalwidths[0]) {
          odb::dbSBox::create(nwsw,
                              ongrid.front(),
                              avg_iterm_x - metalwidths[0],
                              bbox.yMin(),
                              bbox.xMin(),
                              bbox.yMax(),
                              odb::dbWireShapeType::NONE);
        } else if (bbox.xMax() < avg_iterm_x - metalwidths[0]) {
          odb::dbSBox::create(nwsw,
                              ongrid.front(),
                              bbox.xMax(),
                              bbox.yMin(),
                              avg_iterm_x + metalwidths[0],
                              bbox.yMax(),
                              odb::dbWireShapeType::NONE);
        } else {
          odb::dbSBox::create(nwsw,
                              ongrid.front(),
                              avg_iterm_x - metalwidths[0] / 2,
                              bbox.yMin(),
                              avg_iterm_x + metalwidths[0] / 2,
                              bbox.yMax(),
                              odb::dbWireShapeType::NONE);
        }

        addViaArray(nwsw,
                    techvias,
                    max_rows,
                    max_columns,
                    cut_pitch_x,
                    cut_pitch_y,
                    metalwidths[0],
                    bbox.yMax() - bbox.yMin(),
                    avg_iterm_x - metalwidths[0] / 2,
                    (bbox.yMax() + bbox.yMin()) / 2);
      }
    }
    odb::PtrMap<odb::dbNet, odb::dbSWire*> net_map;

    net_map[net] = nwsw;
    auto domains = getDomains();

    // collect the the SWires from the block
    ShapeVectorMap obstructions_vec;
    Shape::populateMapFromDb(net, obstructions_vec);
    const Shape::ObstructionTreeMap obstructions
        = Shape::convertVectorToObstructionTree(obstructions_vec);

    for (auto* domain : domains) {
      for (const auto& grid : domain->getGrids()) {
        grid->writeToDb(net_map, {}, obstructions);
        grid->makeRoutingObstructions(db_->getChip()->getBlock());
      }
    }
    index++;
  }
}

std::vector<VoltageDomain*> SRoute::getDomains() const
{
  return pdngen_->getDomains();
}

}  // namespace pdn
