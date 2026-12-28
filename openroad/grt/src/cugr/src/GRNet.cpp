#include "GRNet.h"

#include <cstdint>
#include <optional>
#include <unordered_set>
#include <vector>

#include "GRTree.h"
#include "GeoTypes.h"
#include "GridGraph.h"
#include "Netlist.h"
#include "geo.h"
#include "odb/db.h"
#include "odb/dbObject.h"
#include "odb/pinGeometry.h"

namespace grt {

GRNet::GRNet(const CUGRNet& base_net, const GridGraph* grid_graph)
{
  index_ = base_net.getIndex();
  db_net_ = base_net.getDbNet();
  const int num_pins = base_net.getNumPins();
  pin_access_points_.resize(num_pins);
  layer_range_ = base_net.getLayerRange();
  slack_ = 0;
  is_critical_ = false;

  odb::dbObject* driver_term = db_net_->getFirstDriverTerm();
  for (CUGRPin& pin : base_net.getPins()) {
    const std::vector<BoxOnLayer> pin_shapes = pin.getPinShapes();
    std::unordered_set<uint64_t> included;
    for (const auto& pin_shape : pin_shapes) {
      const BoxT cells = grid_graph->rangeSearchCells(pin_shape);
      if (!cells.isValid()) {
        continue;
      }
      for (int x = cells.lx(); x <= cells.hx(); x++) {
        for (int y = cells.ly(); y <= cells.hy(); y++) {
          const GRPoint point(pin_shape.getLayerIdx(), x, y);
          const uint64_t hash = grid_graph->hashCell(point);
          if (included.find(hash) == included.end()) {
            pin_access_points_[pin.getIndex()].emplace_back(
                pin_shape.getLayerIdx(), x, y);
            included.insert(hash);
          }
        }
      }
    }

    if (pin.isPort()) {
      pin_index_to_bterm_[pin.getIndex()] = pin.getBTerm();
      if (pin.getBTerm() == driver_term) {
        driver_pin_index_ = pin.getIndex();
      }
    } else {
      pin_index_to_iterm_[pin.getIndex()] = pin.getITerm();
      if (pin.getITerm() == driver_term) {
        driver_pin_index_ = pin.getIndex();
      }
    }
  }

  for (const auto& [port_index, bterm] : pin_index_to_bterm_) {
    odb::dbITerm* covering_iterm = odb::findCoveringITerm(bterm);
    if (covering_iterm == nullptr) {
      continue;
    }
    for (const auto& [pin_index, iterm] : pin_index_to_iterm_) {
      if (iterm == covering_iterm) {
        covering_pins_[port_index] = pin_index;
        break;
      }
    }
  }

  for (const auto& access_points : pin_access_points_) {
    for (const auto& point : access_points) {
      bounding_box_.update(point);
    }
  }
}

void GRNet::shareCoveringPinAccessPoints()
{
  for (const auto& [port_index, pin_index] : covering_pins_) {
    const auto it = preferred_aps_.find(pin_index);
    if (it != preferred_aps_.end()) {
      preferred_aps_[port_index] = it->second;
    }
  }
}

std::optional<PointT> GRNet::getDriverAccessPoint() const
{
  if (const auto it = preferred_aps_.find(driver_pin_index_);
      it != preferred_aps_.end()) {
    return it->second.point;
  }
  return std::nullopt;
}

bool GRNet::isInsideLayerRange(int layer_index) const
{
  return layer_index >= layer_range_.min_layer
         && layer_index <= layer_range_.max_layer;
}

bool GRNet::isLocal() const
{
  if (preferred_aps_.empty()) {
    return true;
  }

  const PointT first_ap = preferred_aps_.begin()->second.point;
  for (const auto& [_, ap] : preferred_aps_) {
    if (ap.point != first_ap) {
      return false;
    }
  }

  return true;
}

}  // namespace grt
