// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2022-2025, The OpenROAD Authors

#include "via_repair.h"

#include <algorithm>
#include <map>
#include <set>
#include <string>
#include <vector>

#include "boost/geometry/geometry.hpp"
#include "grid.h"
#include "odb/PtrSetMap.h"
#include "odb/db.h"
#include "odb/dbShape.h"
#include "odb/dbTypes.h"
#include "odb/geom.h"
#include "odb/geom_boost.h"
#include "utl/Logger.h"
#include "via.h"

namespace pdn {

ViaRepair::ViaRepair(utl::Logger* logger, const odb::PtrSet<odb::dbNet>& nets)
    : logger_(logger), nets_(nets)
{
}

void ViaRepair::repair()
{
  removal_count_.clear();
  if (nets_.empty()) {
    via_count_.clear();
    return;
  }

  LayerViaTree vias = collectVias();

  ObsRect combined_obs;
  odb::dbBlock* block = (*nets_.begin())->getBlock();
  if (use_obs_) {
    for (const auto& [layer, obs] : collectBlockObstructions(block)) {
      combined_obs[layer].insert(obs.begin(), obs.end());
    }
  }
  if (use_inst_) {
    for (const auto& [layer, obs] : collectInstanceObstructions(block)) {
      combined_obs[layer].insert(obs.begin(), obs.end());
    }
  }
  if (use_nets_) {
    for (const auto& [layer, obs] : collectNetObstructions(block)) {
      combined_obs[layer].insert(obs.begin(), obs.end());
    }
  }

  // find via violations
  odb::PtrMap<odb::dbTechLayer, odb::PtrSet<odb::dbSBox>> tech_vias_to_remove;
  odb::PtrMap<odb::dbTechLayer, odb::PtrSet<odb::dbSBox>> block_vias_to_remove;
  for (const auto& [layer, layer_obs] : combined_obs) {
    odb::geom::BoostPolygon90Set layer_obstructions;
    for (const odb::Rect& obs : layer_obs) {
      layer_obstructions.insert(odb::geom::toPolygon90(obs));
    }

    const auto& layer_vias = vias[layer];
    auto& tech_vias = tech_vias_to_remove[layer];
    auto& block_vias = block_vias_to_remove[layer];

    for (const odb::Rect& obs_rect :
         odb::geom::extractRectangles(layer_obstructions)) {
      for (auto itr = layer_vias.qbegin(bgi::intersects(obs_rect));
           itr != layer_vias.qend();
           itr++) {
        odb::dbSBox* box = itr->second;
        if (box->getTechVia() != nullptr) {
          tech_vias.insert(box);
        } else {
          block_vias.insert(box);
        }
      }
    }
  }

  // delete offending vias
  for (const auto& [layer, vias] : tech_vias_to_remove) {
    auto& removed = removal_count_[layer];
    for (auto* via : vias) {
      removed++;
      odb::dbSBox::destroy(via);
    }
  }
  for (const auto& [layer, vias] : block_vias_to_remove) {
    if (!vias.empty()) {
      logger_->warn(
          utl::PDN,
          226,
          "{} contains block vias to be removed, which is not supported.",
          layer->getName());
    }
  }
}

ViaRepair::LayerViaTree ViaRepair::collectVias()
{
  LayerViaTree vias;
  via_count_.clear();

  // collect vias
  for (auto* net : nets_) {
    for (auto* swire : net->getSWires()) {
      for (auto* wire : swire->getWires()) {
        if (!wire->isVia()) {
          continue;
        }

        odb::dbTechLayer* cut_layer = nullptr;
        odb::PtrSet<odb::dbTechLayer> cut_layers;
        std::vector<odb::dbShape> via_boxes;
        wire->getViaBoxes(via_boxes);
        for (const auto& via_box : via_boxes) {
          auto* layer = via_box.getTechLayer();
          if (layer->getType() == odb::dbTechLayerType::CUT) {
            cut_layer = layer;
            cut_layers.insert(layer);
          }
        }
        for (auto* layer : cut_layers) {
          via_count_[layer]++;
        }

        auto* tech_via = wire->getTechVia();
        if (tech_via != nullptr) {
          const odb::Point pt = wire->getViaXY();
          for (const auto& obs : TechViaGenerator::getViaObstructionRects(
                   logger_, tech_via, pt)) {
            vias[cut_layer].insert({obs, wire});
          }
        } else {
          // TODO: implement full generated via obstruction and removal support
          for (const auto& via_box : via_boxes) {
            auto* layer = via_box.getTechLayer();
            if (layer->getType() != odb::dbTechLayerType::CUT) {
              continue;
            }
            odb::Rect obs_rect;
            const int bloat = std::max(0, layer->getSpacing() - 1);
            via_box.getBox().bloat(bloat, obs_rect);
            vias[layer].insert({obs_rect, wire});
          }
        }
      }
    }
  }

  return vias;
}

ViaRepair::ObsRect ViaRepair::collectBlockObstructions(odb::dbBlock* block)
{
  ObsRect obstructions;

  for (auto* obs : block->getObstructions()) {
    auto* box = obs->getBBox();
    if (box->getTechLayer()->getType() != odb::dbTechLayerType::CUT) {
      continue;
    }
    obstructions[box->getTechLayer()].insert(box->getBox());
  }

  return obstructions;
}

ViaRepair::ObsRect ViaRepair::collectNetObstructions(odb::dbBlock* block)
{
  ObsRect obstructions;

  for (auto* net : block->getNets()) {
    auto* wire = net->getWire();
    if (wire == nullptr) {
      continue;
    }

    odb::dbWireShapeItr itr;
    odb::dbShape shape;

    for (itr.begin(wire); itr.next(shape);) {
      if (!shape.isVia()) {
        continue;
      }

      std::vector<odb::dbShape> via_boxes;
      odb::dbShape::getViaBoxes(shape, via_boxes);
      for (const auto& via_box : via_boxes) {
        auto* layer = via_box.getTechLayer();
        if (layer->getType() != odb::dbTechLayerType::CUT) {
          continue;
        }
        obstructions[layer].insert(via_box.getBox());
      }
    }
  }

  return obstructions;
}

ViaRepair::ObsRect ViaRepair::collectInstanceObstructions(odb::dbBlock* block)
{
  ObsRect obstructions;

  for (auto* inst : block->getInsts()) {
    if (!inst->getPlacementStatus().isPlaced()) {
      continue;
    }

    const odb::dbTransform xform = inst->getTransform();

    odb::dbMaster* master = inst->getMaster();
    for (auto* obs : master->getObstructions()) {
      auto* layer = obs->getTechLayer();
      if (layer->getType() != odb::dbTechLayerType::CUT) {
        continue;
      }
      odb::Rect obs_rect = obs->getBox();
      xform.apply(obs_rect);
      obstructions[layer].insert(obs_rect);
    }

    for (const auto& [layer, shapes] : InstanceGrid::getInstancePins(inst)) {
      if (layer->getType() != odb::dbTechLayerType::CUT) {
        continue;
      }
      auto& layer_obs = obstructions[layer];
      for (const auto& shape : shapes) {
        layer_obs.insert(shape->getRect());
      }
    }
  }

  return obstructions;
}

void ViaRepair::report() const
{
  std::string nets;
  for (auto* net : nets_) {
    if (!nets.empty()) {
      nets += ", ";
    }
    nets += net->getName();
  }
  logger_->report("Via repair on {}", nets);
  bool removed_vias = false;
  for (const auto& [layer, removals] : removal_count_) {
    if (removals == 0) {
      continue;
    }
    const int total = via_count_.at(layer);
    double percent = static_cast<double>(removals) / total * 100;
    logger_->report("{} removed {} vias out of {} vias ({:.2f}%).",
                    layer->getName(),
                    removals,
                    total,
                    percent);
    removed_vias = true;
  }

  if (!removed_vias) {
    logger_->report("No vias removed.");
  }
}

}  // namespace pdn
