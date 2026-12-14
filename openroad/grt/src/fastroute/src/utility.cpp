// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2018-2025, The OpenROAD Authors

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <limits>
#include <map>
#include <ostream>
#include <queue>
#include <random>
#include <set>
#include <string>
#include <tuple>
#include <utility>
#include <vector>

#include "DataType.h"
#include "FastRoute.h"
#include "db_sta/dbNetwork.hh"
#include "db_sta/dbSta.hh"
#include "est/ParasiticsService.h"
#include "grt/GRoute.h"
#include "odb/db.h"
#include "odb/geom.h"
#include "sta/Delay.hh"
#include "sta/Graph.hh"
#include "sta/MinMax.hh"
#include "sta/Path.hh"
#include "sta/Scene.hh"
#include "stt/SteinerTreeBuilder.h"
#include "utl/Logger.h"
#include "utl/ServiceRegistry.h"
#include "utl/algorithms.h"

namespace grt {

using utl::GRT;

void FastRouteCore::printEdge(const int netID, const int edgeID)
{
  const TreeEdge edge = sttrees_[netID].edges[edgeID];
  const auto& nodes = sttrees_[netID].nodes;

  logger_->report("edge {}: ({}, {})->({}, {})",
                  edgeID,
                  nodes[edge.n1].x,
                  nodes[edge.n1].y,
                  nodes[edge.n2].x,
                  nodes[edge.n2].y);
  std::string routes_rpt;
  for (int i = 0; i <= edge.route.routelen; i++) {
    routes_rpt += fmt::format(
        "({}, {}) ", edge.route.grids[i].x, edge.route.grids[i].y);
  }
  logger_->report("{}", routes_rpt);
}

void FastRouteCore::ConvertToFull3DType2()
{
  for (const int& netID : net_ids_) {
    auto& treeedges = sttrees_[netID].edges;
    const int num_edges = sttrees_[netID].num_edges();

    for (int edgeID = 0; edgeID < num_edges; edgeID++) {
      TreeEdge& treeedge = treeedges[edgeID];
      if (treeedge.len > 0) {
        std::vector<GPoint3D> tmp;
        const int routeLen = treeedge.route.routelen;
        tmp.reserve(routeLen + num_layers_);

        const std::vector<GPoint3D>& grids = treeedge.route.grids;
        // finish from n1->real route
        int j;
        for (j = 0; j < routeLen; j++) {
          tmp.push_back(grids[j]);

          if (grids[j].layer > grids[j + 1].layer) {
            for (int16_t k = grids[j].layer; k > grids[j + 1].layer; k--) {
              tmp.push_back({grids[j + 1].x, grids[j + 1].y, k});
            }
          } else if (grids[j].layer < grids[j + 1].layer) {
            for (int16_t k = grids[j].layer; k < grids[j + 1].layer; k++) {
              tmp.push_back({grids[j + 1].x, grids[j + 1].y, k});
            }
          }
        }
        tmp.push_back(grids[j]);

        // last grid -> node2 finished
        treeedge.route.grids.assign(tmp.begin(), tmp.end());
        treeedge.route.type = RouteType::MazeRoute;
        treeedge.route.routelen = static_cast<int>(tmp.size()) - 1;
      }
    }
  }
}

// Resistance-aware score calculation to order critical nets
float FastRouteCore::getResAwareScore(FrNet* net)
{
  const float kResistanceWeight = 1.0f;
  const float kSlackWeight = 4.0f;
  const float kFanoutWeight = 3.0f;
  const float kNetLengthWeight = 2.0f;

  return net->getResistance() / worst_net_resistance_ * kResistanceWeight
         + net->getSlack() / worst_slack_ * kSlackWeight
         + static_cast<float>(net->getNumPins()) / worst_fanout_ * kFanoutWeight
         + static_cast<float>(net->getNetLength()) / worst_net_length_
               * kNetLengthWeight;
}

static bool compareNetPins(const OrderNetPin& a, const OrderNetPin& b)
{
  // Sorting by ndr_priority, clock, resistance aware score, length_per_pin,
  // minX, and treeIndex
  return std::tie(a.ndr_priority,
                  a.clock,
                  a.res_aware_score,
                  a.length_per_pin,
                  a.minX,
                  a.treeIndex)
         < std::tie(b.ndr_priority,
                    b.clock,
                    b.res_aware_score,
                    b.length_per_pin,
                    b.minX,
                    b.treeIndex);
}

void FastRouteCore::netpinOrderInc()
{
  tree_order_pv_.clear();
  int res_aware_nets = 0;

  for (const int& netID : net_ids_) {
    int16_t xmin = std::numeric_limits<int16_t>::max();
    int totalLength = 0;
    const auto& treenodes = sttrees_[netID].nodes;
    const StTree& stree = sttrees_[netID];
    const int num_edges = stree.num_edges();
    for (int ind = 0; ind < num_edges; ind++) {
      totalLength += stree.edges[ind].len;
      xmin = std::min(xmin, treenodes[stree.edges[ind].n1].x);
    }

    const float length_per_pin
        = static_cast<float>(totalLength) / stree.num_terminals;

    // Check if net has NDR
    int ndr_priority = 1;  // Default priority for non-NDR nets
    if (nets_[netID]->getDbNet()->getNonDefaultRule() != nullptr) {
      ndr_priority = 0;  // Higher priority for NDR nets
    }

    const bool resistance_aware
        = enable_resistance_aware_ && nets_[netID]->isResAware();
    // Prioritize nets with worst slack first
    const float res_aware_score
        = resistance_aware ? -getResAwareScore(nets_[netID]) : 0;

    // Prioritize clock nets when using resistance-aware strategy to
    // better balance clock skew
    const int is_clock
        = (enable_resistance_aware_) ? !nets_[netID]->isClock() : 0;

    tree_order_pv_.push_back(
        {netID, xmin, length_per_pin, ndr_priority, res_aware_score, is_clock});

    if (resistance_aware) {
      res_aware_nets++;
    }
  }

  if (logger_->debugCheck(GRT, "resAware", 1) && !is_incremental_grt_) {
    logger_->report(
        "Number of nets with resistance-aware strategy: {} ({:.2f}%)",
        res_aware_nets,
        static_cast<float>(res_aware_nets) / net_ids_.size() * 100);
  }
  std::ranges::stable_sort(tree_order_pv_, compareNetPins);

  // One-shot dump of the res-aware nets in routing order (their
  // layer-assignment priority). Enable with -debug_level GRT resAware 2.
  if (enable_resistance_aware_ && !is_incremental_grt_ && !res_aware_logged_
      && logger_->debugCheck(GRT, "resAware", 2)) {
    res_aware_logged_ = true;
    logger_->report(
        "FastRoute res-aware nets in layer-assignment priority order:");
    int rank = 0;
    for (const OrderNetPin& order : tree_order_pv_) {
      FrNet* net = nets_[order.treeIndex];
      if (!net->isResAware()) {
        continue;
      }
      logger_->report("  {}: {} slack={:.2f}ps R={:.2f} fanout={} len={}",
                      rank++,
                      net->getName(),
                      net->getSlack() * 1e12,
                      net->getResistance(),
                      net->getNumPins(),
                      net->getNetLength());
    }
  }
}

void FastRouteCore::fillVIA()
{
  int numVIAT1 = 0;
  int numVIAT2 = 0;

  for (const int& netID : net_ids_) {
    auto& treeedges = sttrees_[netID].edges;
    const int num_terminals = sttrees_[netID].num_terminals;
    const auto& treenodes = sttrees_[netID].nodes;

    // @brief Expands [bot, top] layer range to include the via stack needed
    // to reach all pins at position nodeID.
    auto extendLayerRange = [&](int node_id, int16_t& bot, int16_t& top) {
      int16_t pin_botL, pin_topL;
      getViaStackRange(netID, node_id, pin_botL, pin_topL);
      bot = std::min(pin_botL, bot);
      top = std::max(pin_topL, top);
    };

    for (int edgeID = 0; edgeID < sttrees_[netID].num_edges(); edgeID++) {
      TreeEdge& treeedge = treeedges[edgeID];
      int node1_alias = treeedge.n1a;
      int node2_alias = treeedge.n2a;
      if (treeedge.len > 0) {
        std::vector<GPoint3D> tmp;
        int newCNT = 0;
        int routeLen = treeedge.route.routelen;
        tmp.reserve(routeLen + num_layers_);

        const std::vector<GPoint3D>& grids = treeedge.route.grids;

        if (treenodes[node1_alias].hID == edgeID
            || (edgeID == treenodes[node1_alias].lID
                && treenodes[node1_alias].hID == BIG_INT
                && node1_alias < num_terminals)) {
          int16_t bottom_layer = treenodes[node1_alias].botL;
          int16_t top_layer = treenodes[node1_alias].topL;
          int16_t edge_init_layer = grids[0].layer;

          if (node1_alias < num_terminals) {
            extendLayerRange(node1_alias, bottom_layer, top_layer);

            for (int16_t l = bottom_layer; l < top_layer; l++) {
              tmp.push_back({grids[0].x, grids[0].y, l});
              newCNT++;
              numVIAT1++;
            }

            for (int16_t l = top_layer; l > edge_init_layer; l--) {
              tmp.push_back({grids[0].x, grids[0].y, l});
              newCNT++;
            }
          } else {
            for (int16_t l = bottom_layer; l < edge_init_layer; l++) {
              tmp.push_back({grids[0].x, grids[0].y, l});
              newCNT++;
              if (node1_alias >= num_terminals) {
                numVIAT2++;
              }
            }
          }
        }

        for (int j = 0; j <= routeLen; j++) {
          tmp.push_back(grids[j]);
          newCNT++;
        }

        if (routeLen <= 0) {
          logger_->error(GRT, 254, "Edge has no previous routing.");
        }

        if (treenodes[node2_alias].hID == edgeID
            || (edgeID == treenodes[node2_alias].lID
                && treenodes[node2_alias].hID == BIG_INT
                && node2_alias < num_terminals)) {
          int16_t bottom_layer = treenodes[node2_alias].botL;
          int16_t top_layer = treenodes[node2_alias].topL;
          if (node2_alias < num_terminals) {
            extendLayerRange(node2_alias, bottom_layer, top_layer);
            if (bottom_layer == tmp[newCNT - 1].layer) {
              bottom_layer++;
            }

            for (int16_t l = tmp[newCNT - 1].layer - 1; l > bottom_layer; l--) {
              tmp.push_back({tmp[newCNT - 1].x, tmp[newCNT - 1].y, l});
              newCNT++;
            }

            for (int16_t l = bottom_layer; l <= top_layer; l++) {
              tmp.push_back({tmp[newCNT - 1].x, tmp[newCNT - 1].y, l});
              newCNT++;
              numVIAT1++;
            }
          } else {
            for (int16_t l = top_layer - 1; l >= bottom_layer; l--) {
              tmp.push_back({tmp[newCNT - 1].x, tmp[newCNT - 1].y, l});
              newCNT++;
              if (node1_alias >= num_terminals) {
                numVIAT2++;
              }
            }
          }
        }

        // Update the edge's route only if there were VIAs added for this edge
        if (newCNT != routeLen) {
          treeedge.route.grids.assign(tmp.begin(), tmp.end());
          treeedge.route.type = RouteType::MazeRoute;
          treeedge.route.routelen = newCNT - 1;
        }
      } else {
        // Handle zero-length edges (len == 0) that may need via grids.
        // These arise when two pins share the same gcell (x,y) but sit on
        // different layers.  STT creates zero-length Steiner edges between
        // them (directly or through a Steiner node at the same position).
        //
        // For Steiner nodes co-located with terminals, layerAssignment
        // updates botL/topL on the stackAlias (a terminal), not on the
        // Steiner node itself.  Resolve through stackAlias to obtain
        // meaningful layer information.
        int node1 = treeedge.n1;
        int node2 = treeedge.n2;
        int effective_node1 = (treenodes[node1].botL == num_layers_
                               && treenodes[node1].topL == -1)
                                  ? treenodes[node1].stackAlias
                                  : node1;
        int effective_node2 = (treenodes[node2].botL == num_layers_
                               && treenodes[node2].topL == -1)
                                  ? treenodes[node2].stackAlias
                                  : node2;

        // Skip if both resolved nodes still lack layer information.
        if ((treenodes[effective_node1].botL == num_layers_
             && treenodes[effective_node1].topL == -1)
            && (treenodes[effective_node2].botL == num_layers_
                && treenodes[effective_node2].topL == -1)) {
          continue;
        }

        int16_t bottom_layer = std::min(treenodes[effective_node1].botL,
                                        treenodes[effective_node2].botL);
        int16_t top_layer = std::max(treenodes[effective_node1].botL,
                                     treenodes[effective_node2].botL);
        if (effective_node1 < num_terminals) {
          extendLayerRange(effective_node1, bottom_layer, top_layer);
        }
        if (effective_node2 < num_terminals) {
          extendLayerRange(effective_node2, bottom_layer, top_layer);
        }

        if (top_layer <= bottom_layer) {
          continue;
        }

        treeedge.route.grids.resize(top_layer - bottom_layer + 1);
        treeedge.route.type = RouteType::MazeRoute;
        treeedge.route.routelen = top_layer - bottom_layer;

        int count = 0;
        for (int16_t l = bottom_layer; l <= top_layer; l++) {
          treeedge.route.grids[count]
              = {treenodes[node1].x, treenodes[node1].y, l};
          count++;
        }
      }
    }
  }

  if (verbose_) {
    logger_->info(GRT, 197, "Via related to pin nodes: {}", numVIAT1);
    logger_->info(GRT, 198, "Via related Steiner nodes: {}", numVIAT2);
    logger_->info(GRT, 199, "Via filling finished.");
  }
}

void FastRouteCore::ensurePinCoverage()
{
  for (const int& net_id : net_ids_) {
    auto& treeedges = sttrees_[net_id].edges;
    const auto& treenodes = sttrees_[net_id].nodes;
    const int num_edges = sttrees_[net_id].num_edges();
    const int num_terminals = sttrees_[net_id].num_terminals;

    std::map<odb::Point, std::pair<int16_t, int16_t>> pin_pos_to_layer_range;
    for (int i = 0; i < num_terminals; i++) {
      odb::Point pin_pos(treenodes[i].x, treenodes[i].y);
      pin_pos_to_layer_range[pin_pos] = {num_layers_, -1};
    }

    for (int edgeID = 0; edgeID < num_edges; edgeID++) {
      const TreeEdge& treeedge = treeedges[edgeID];
      if (treeedge.len > 0 || treeedge.route.routelen > 0) {
        int routeLen = treeedge.route.routelen;
        const std::vector<GPoint3D>& grids = treeedge.route.grids;
        for (int i = 0; i <= routeLen; i++) {
          odb::Point node_pos(grids[i].x, grids[i].y);
          if (pin_pos_to_layer_range.find(node_pos)
              != pin_pos_to_layer_range.end()) {
            pin_pos_to_layer_range[node_pos].first = std::min(
                pin_pos_to_layer_range[node_pos].first, grids[i].layer);
            pin_pos_to_layer_range[node_pos].second = std::max(
                pin_pos_to_layer_range[node_pos].second, grids[i].layer);
          }
        }
      }
    }

    for (int pin_idx = 0; pin_idx < num_terminals; pin_idx++) {
      const TreeNode& pin_node = treenodes[pin_idx];
      odb::Point pin_pos(pin_node.x, pin_node.y);
      auto [min_layer, max_layer] = pin_pos_to_layer_range[pin_pos];
      if (pin_node.botL < min_layer || pin_node.botL > max_layer) {
        Route via_route;
        via_route.type = RouteType::MazeRoute;
        if (pin_node.botL < min_layer) {
          via_route.routelen = min_layer - pin_node.botL;
          for (int16_t l = pin_node.botL; l <= min_layer; l++) {
            via_route.grids.push_back({pin_node.x, pin_node.y, l});
          }
        } else {
          via_route.routelen = pin_node.botL - max_layer;
          for (int16_t l = max_layer; l <= pin_node.botL; l++) {
            via_route.grids.push_back({pin_node.x, pin_node.y, l});
          }
        }

        TreeEdge new_edge;
        new_edge.assigned = true;
        new_edge.route = std::move(via_route);
        treeedges.emplace_back(new_edge);
      }
    }
  }
}

/*returns the start and end of the stack necessary to reach a node*/
void FastRouteCore::getViaStackRange(const int netID,
                                     const int nodeID,
                                     int16_t& bot_pin_l,
                                     int16_t& top_pin_l)
{
  FrNet* net = nets_[netID];
  const auto& treenodes = sttrees_[netID].nodes;
  int node_x = treenodes[nodeID].x;
  int node_y = treenodes[nodeID].y;
  bot_pin_l = SHRT_MAX;
  top_pin_l = -1;

  const auto& pin_X = net->getPinX();
  const auto& pin_Y = net->getPinY();
  const auto& pin_L = net->getPinL();

  for (size_t p = 0; p < pin_L.size(); p++) {
    if (pin_X[p] == node_x && pin_Y[p] == node_y) {
      bot_pin_l = std::min(bot_pin_l, static_cast<int16_t>(pin_L[p]));
      top_pin_l = std::max(top_pin_l, static_cast<int16_t>(pin_L[p]));
    }
  }
}

int FastRouteCore::threeDVIA()
{
  int numVIA = 0;

  for (const int& netID : net_ids_) {
    auto& treeedges = sttrees_[netID].edges;
    int num_edges = sttrees_[netID].num_edges();

    for (int edgeID = 0; edgeID < num_edges; edgeID++) {
      const TreeEdge& treeedge = treeedges[edgeID];

      if (treeedge.len > 0) {
        int routeLen = treeedge.route.routelen;
        const std::vector<GPoint3D>& grids = treeedge.route.grids;

        for (int j = 0; j < routeLen; j++) {
          if (grids[j].layer != grids[j + 1].layer) {
            numVIA++;
          }
        }
      }
    }
  }

  return numVIA;
}

void FastRouteCore::fixEdgeAssignment(int& net_layer,
                                      const multi_array<Edge3D, 3>& edges_3D,
                                      const int x,
                                      const int y,
                                      const int k,
                                      const int l,
                                      const bool vertical,
                                      int& best_cost,
                                      std::vector<int>& layer_grid,
                                      const int net_cost)
{
  const bool is_vertical
      = layer_directions_[l] == odb::dbTechLayerDir::VERTICAL;
  int& slot = layer_grid[static_cast<size_t>(k) * num_layers_ + l];
  // if layer direction doesn't match edge direction or
  // if already found a layer for the edge, ignores the remaining layers
  if (is_vertical != vertical || best_cost >= net_cost) {
    slot = std::numeric_limits<int>::min();
  } else {
    slot = edges_3D[l][y][x].cap - edges_3D[l][y][x].usage;
    best_cost = std::max(best_cost, slot);
    if (best_cost >= net_cost) {
      // set the new min/max routing layer for the net to avoid
      // errors during mazeRouteMSMDOrder3D
      net_layer = l;
    }
  }
}

// Optimize performance
void FastRouteCore::preProcessTechLayers()
{
  dbu_per_micron_
      = db_->getChip()->getBlock()->getTech()->getDbUnitsPerMicron();
  layer_res_per_micron_.assign(num_layers_, 0.0f);

  for (int layer = 0; layer < num_layers_; layer++) {
    odb::dbTech* tech = db_->getTech();
    odb::dbTechLayer* db_layer = tech->findRoutingLayer(layer + 1);
    db_layers_.emplace_back(db_layer);

    // Keep layer_width as float: other rounding perturbs getWireCost() results
    const float layer_width = dbuToMicrons(db_layer->getWidth());
    layer_res_per_micron_[layer] = db_layer->getResistance() / layer_width;

    // Via
    db_layer = tech->findRoutingLayer(layer + 1)->getUpperLayer();
    db_layers_.emplace_back(db_layer);
  }
}

odb::dbTechLayer* FastRouteCore::getTechLayer(const int layer,
                                              const bool is_via)
{
  return (is_via) ? db_layers_[(2 * layer) + 1]
                  : db_layers_[static_cast<uint64_t>(2) * layer];
}

// Get wire resistance in ohms for a specific metal layer
// R = (sheet_resistance) * (length/width)
float FastRouteCore::getWireResistance(const int layer,
                                       const int length,
                                       FrNet* net)
{
  if (layer < net->getMinLayer() || layer > net->getMaxLayer()) {
    return BIG_INT;
  }

  // Default-width value cached by preProcessTechLayers()
  float res_ohm_per_micron = layer_res_per_micron_[layer];

  // If net has NDR, get the correct width value
  odb::dbTechNonDefaultRule* ndr = net->getDbNet()->getNonDefaultRule();
  if (ndr != nullptr) {
    odb::dbTechLayer* db_layer = getTechLayer(layer, false);
    odb::dbTechLayerRule* layerRule = ndr->getLayerRule(db_layer);
    if (layerRule != nullptr) {
      const float layer_width = dbuToMicrons(layerRule->getWidth());
      res_ohm_per_micron = db_layer->getResistance() / layer_width;
    }
  }

  const float final_resistance = res_ohm_per_micron * dbuToMicrons(length);

  return final_resistance;
}

// Get wire resistance cost for a specific metal layer
int FastRouteCore::getWireCost(const int layer, const int length, FrNet* net)
{
  if (!resistance_aware_) {
    return 0;
  }

  odb::dbTechLayer* default_layer = getTechLayer(0, false);

  const double default_resistance = default_layer->getResistance();
  // Prevent division by zero when layer resistance is not defined.
  if (default_resistance <= 0.0) {
    return 0;
  }

  const float final_resistance = getWireResistance(layer, length, net);
  const double cost = std::ceil(final_resistance / default_resistance);
  return static_cast<int>(std::min<double>(cost, BIG_INT));
}

// Get via resistance in ohms going from layer A to layer B
float FastRouteCore::getViaResistance(const int from_layer, const int to_layer)
{
  // Calculate total resistance for stacked vias
  float total_via_resistance = 0.0;
  int start = std::min(from_layer, to_layer);
  int end = std::max(from_layer, to_layer);

  for (int i = start; i < end; i++) {
    odb::dbTechLayer* db_layer = getTechLayer(i, true);

    double resistance = db_layer->getResistance();
    total_via_resistance += resistance;
  }

  return total_via_resistance;
}

// Get via resistance cost going from layer A to layer B
int FastRouteCore::getViaCost(const int from_layer, const int to_layer)
{
  if (!resistance_aware_) {
    return 0;
  }

  if (from_layer == to_layer) {
    return 0;  // Same layer, no via needed
  }

  // Calculate total resistance
  const float default_res = getTechLayer(0, true)->getResistance();
  // Prevent division by zero when layer resistance is not defined.
  if (default_res <= 0.0) {
    return 0;
  }

  const float total_via_resistance = getViaResistance(from_layer, to_layer);
  const double cost = std::ceil(total_via_resistance / default_res);
  return static_cast<int>(std::min<double>(cost, BIG_INT));
}

void FastRouteCore::updateWorstMetrics(FrNet* net)
{
  worst_net_resistance_ = std::max(worst_net_resistance_, net->getResistance());
  worst_slack_ = std::min(worst_slack_, net->getSlack());
  worst_net_length_ = std::max(worst_net_length_, net->getNetLength());
  worst_fanout_ = std::max(worst_fanout_, net->getNumPins());
}

void FastRouteCore::resetWorstMetrics()
{
  worst_net_resistance_ = 0;
  worst_slack_ = sta::INF;
  worst_net_length_ = 0;
  worst_fanout_ = 0;
}

float FastRouteCore::getNetResistance(odb::dbNet* db_net)
{
  return getNetResistanceOnLayer(db_net, -1);
}

// Calculate net resistance using the existing Steiner tree topology.
// layer >= 0: all wire segments are costed on that layer (used to estimate
//             what resistance would be if the net were rerouted on a higher
//             layer, e.g. the minimum clock layer).
// layer == -1: each wire segment uses its actual routed layer.
// Via resistance always uses the actual layer transitions from the route.
float FastRouteCore::getNetResistanceOnLayer(odb::dbNet* db_net, int layer)
{
  int net_id;
  bool exists;
  getNetId(db_net, net_id, exists);
  if (!exists) {
    return 0.0f;
  }

  FrNet* net = nets_[net_id];
  float total_resistance = 0.0f;
  for (const auto& edge : sttrees_[net_id].edges) {
    if (edge.len == 0 && edge.route.routelen == 0) {
      continue;
    }
    const std::vector<GPoint3D>& grids = edge.route.grids;
    const int route_len = edge.route.routelen;
    for (int i = 0; i < route_len; i++) {
      if (grids[i].layer == grids[i + 1].layer) {
        const int seg_len = std::abs(grids[i].x - grids[i + 1].x)
                            + std::abs(grids[i].y - grids[i + 1].y);
        const int wire_layer = (layer >= 0) ? layer : grids[i].layer;
        total_resistance
            += getWireResistance(wire_layer, seg_len * tile_size_, net);
      } else {
        total_resistance
            += getViaResistance(grids[i].layer, grids[i + 1].layer);
      }
    }
  }
  return total_resistance;
}

void FastRouteCore::setIncrementalGrt(bool is_incremental)
{
  is_incremental_grt_ = is_incremental;
}

void FastRouteCore::updateTotalOverflow()
{
  getOverflow3D();
}

namespace {

float readNetMaxSlack(odb::dbNet* db_net,
                      const sta::dbNetwork* db_network,
                      const sta::Graph* graph,
                      const sta::SceneSet& scenes_set,
                      const sta::StaState* sta)
{
  sta::Slack min_slack = sta::MinMax::min()->initValue();
  if (db_net == nullptr) {
    return sta::delayAsFloat(min_slack);
  }
  const auto scan_pin = [&](const sta::Pin* pin) {
    if (!db_network->isLoad(pin)) {
      return;
    }
    sta::Vertex* vertex = graph->pinLoadVertex(pin);
    if (vertex == nullptr) {
      return;
    }
    sta::VertexPathIterator path_iter(vertex, nullptr, sta::MinMax::max(), sta);
    while (path_iter.hasNext()) {
      const sta::Path* path = path_iter.next();
      if (!scenes_set.contains(path->scene(sta))) {
        continue;
      }
      const sta::Slack path_slack = path->slack(sta);
      if (sta::delayLess(path_slack, min_slack, sta)) {
        min_slack = path_slack;
      }
    }
  };
  for (odb::dbITerm* iterm : db_net->getITerms()) {
    scan_pin(db_network->dbToSta(iterm));
  }
  for (odb::dbBTerm* bterm : db_net->getBTerms()) {
    scan_pin(db_network->dbToSta(bterm));
  }
  return sta::delayAsFloat(min_slack);
}

}  // namespace

// Update and sort the critical nets. Finally pick a percentage of the
// nets to use the resistance-aware strategy
void FastRouteCore::updateSlacks()
{
  // Check if liberty file was loaded before calculating slack
  sta::dbNetwork* db_network = sta_->getDbNetwork();
  if (db_network->defaultLibertyLibrary() == nullptr
      || !enable_resistance_aware_) {
    return;
  }

  if (en_estimate_parasitics_ && !is_incremental_grt_) {
    if (auto* estimator = service_registry_->find<est::ParasiticsService>()) {
      // The router is idle here: nothing else reads or writes
      // parasitics or delays until the estimate returns.
      estimator->estimateAllGlobalRouteParasitics(num_threads_);
    }
  }

  resetWorstMetrics();

  // Compute all required times once before scanning every net in full-chip
  // GRT so each net query avoids repeated searchPreamble()/seedRequired()
  // calls and per-pin SceneSet allocations.
  bool bulk_slack
      = !is_incremental_grt_ && !db_network->has3DicChip() && !net_ids_.empty();
  const sta::Graph* graph = nullptr;
  sta::SceneSet scenes_set;
  if (bulk_slack) {
    sta_->ensureGraph();
    sta_->findRequireds();
    graph = sta_->graph();
    if (graph != nullptr) {
      scenes_set = sta::Scene::sceneSet(sta_->scenes());
    } else {
      bulk_slack = false;
    }
  }

  std::vector<std::pair<int, float>> res_aware_list;
  const int kShortNetThreshold = 3;

  for (const int net_id : net_ids_) {
    FrNet* net = nets_[net_id];
    const float slack
        = bulk_slack ? readNetMaxSlack(
                           net->getDbNet(), db_network, graph, scenes_set, sta_)
                     : getNetSlack(net->getDbNet());
    net->setSlack(slack);

    // Calculate net size (steiner size) and route length
    auto& treeedges = sttrees_[net_id].edges;
    int net_size = 0;
    for (const auto& edge : treeedges) {
      net_size += edge.len;
    }
    net->setNetLength(net_size);

    bool is_short_net = net_size <= kShortNetThreshold;
    bool is_unconstrained_net = slack == sta::INF && !net->isClock();
    bool is_pos_slack = !is_incremental_grt_ && slack > 0 && !net->isClock();

    // Dont apply res-aware to unconstrained and short nets
    if (is_unconstrained_net || is_short_net || is_pos_slack) {
      continue;
    }

    const float net_resistance = getNetResistanceOnLayer(
        net->getDbNet(), is_3d_step_ ? -1 : net->getMinLayer());
    net->setResistance(net_resistance);

    updateWorstMetrics(net);

    // Enable res-aware for clock and NDR nets by default
    if (net->getDbNet()->getNonDefaultRule() || net->isClock()) {
      net->setIsResAware(true);
    }

    // Ignore nets that already are res-aware
    if (!net->isResAware()) {
      res_aware_list.emplace_back(net_id, -getResAwareScore(net));
    }
  }

  // Sort by worst slack and ID
  auto compareSlack
      = [](const std::pair<int, float> a, const std::pair<int, float> b) {
          return std::tie(a.second, a.first) < std::tie(b.second, b.first);
        };

  std::ranges::stable_sort(res_aware_list, compareSlack);

  float percentage = res_aware_nets_percentage_ / 100.0;

  // During incremental grt, enable res-aware for all nets in the list
  if (is_incremental_grt_) {
    percentage = 1;
  }

  // Decide the percentage of nets that will use resistance aware
  for (int i = 0; i < std::ceil(res_aware_list.size() * percentage); i++) {
    if (logger_->debugCheck(GRT, "resAware", 1) && i < 10
        && !is_incremental_grt_) {
      logger_->report(
          "{} Net {} - Fanout: {} - Length: {} - Resistance: {} - Slack: {} - "
          "Score: {}",
          i,
          nets_[res_aware_list[i].first]->getName(),
          nets_[res_aware_list[i].first]->getNumPins(),
          nets_[res_aware_list[i].first]->getNetLength(),
          nets_[res_aware_list[i].first]->getResistance(),
          nets_[res_aware_list[i].first]->getSlack(),
          res_aware_list[i].second);
    }
    nets_[res_aware_list[i].first]->setIsResAware(true);
  }

  // Res-aware set-growth instrumentation (-debug_level GRT resAware 2); reports
  // per-call delta and running total, level 3 lists newly-marked nets.
  if (logger_->debugCheck(GRT, "resAware", 2) && !is_incremental_grt_) {
    int total = 0;
    for (const int id : net_ids_) {
      if (nets_[id]->isResAware()) {
        total++;
      }
    }
    const int newly = std::min<int>(
        static_cast<int>(std::ceil(res_aware_list.size() * percentage)),
        static_cast<int>(res_aware_list.size()));
    logger_->report(
        "Res-aware growth (updateSlacks): +{} marked of {} candidates -> {} "
        "total ({:.2f}%)",
        newly,
        res_aware_list.size(),
        total,
        net_ids_.empty()
            ? 0.0f
            : 100.0f * total / static_cast<float>(net_ids_.size()));
    if (logger_->debugCheck(GRT, "resAware", 3)) {
      for (int i = 0; i < newly; i++) {
        FrNet* net = nets_[res_aware_list[i].first];
        logger_->report("  + {} slack={:.2f}ps R={:.2f} fanout={} len={}",
                        net->getName(),
                        net->getSlack() * 1e12,
                        net->getResistance(),
                        net->getNumPins(),
                        net->getNetLength());
      }
    }
  }
}

void FastRouteCore::propagateViaLinear(const int n_layers,
                                       const int step,
                                       int64_t* d,
                                       int* vl)
{
  if (n_layers <= 1) {
    return;
  }
  int64_t best_val = d[0];
  int best_src = 0;
  for (int i = 1; i < n_layers; i++) {
    best_val += step;
    if (d[i] < best_val) {
      best_val = d[i];
      best_src = i;
    } else if (best_val < d[i]) {
      d[i] = best_val;
      vl[i] = best_src;
    }
  }
  best_val = d[n_layers - 1];
  best_src = n_layers - 1;
  for (int i = n_layers - 2; i >= 0; i--) {
    best_val += step;
    if (d[i] <= best_val) {
      best_val = d[i];
      best_src = i;
    } else {
      d[i] = best_val;
      vl[i] = best_src;
    }
  }
}

void FastRouteCore::initResViaTables(LayerAssignScratch& s)
{
  const size_t n2 = static_cast<size_t>(num_layers_) * num_layers_;
  for (auto& tbl : s.res_via_cost) {
    tbl.resize(n2);
  }
  for (int l = 0; l < num_layers_; l++) {
    for (int i = 0; i < num_layers_; i++) {
      const int vrc = getViaCost(l, i);
      const size_t idx = static_cast<size_t>(l) * num_layers_ + i;
      for (int m = 0; m < 3; m++) {
        s.res_via_cost[m][idx] = vrc + std::abs(i - l) * (m + 1);
      }
    }
  }
  s.res_via_layers = num_layers_;
}

void FastRouteCore::assignEdge(const int netID,
                               const int edgeID,
                               const bool processDIR,
                               LayerAssignScratch* scratch_ptr)
{
  int k;
  int endLayer = 0;

  FrNet* net = nets_[netID];
  const int8_t net_cost = net->getEdgeCost();
  auto& treeedges = sttrees_[netID].edges;
  auto& treenodes = sttrees_[netID].nodes;
  TreeEdge& treeedge = treeedges[edgeID];

  std::vector<GPoint3D>& grids = treeedge.route.grids;

  const int routelen = treeedge.route.routelen;
  const int n1a = treeedge.n1a;
  const int n2a = treeedge.n2a;

  LayerAssignScratch local_scratch;
  LayerAssignScratch& s = scratch_ptr ? *scratch_ptr : local_scratch;
  const size_t total = static_cast<size_t>(routelen + 1) * num_layers_;
  s.grid_d.assign(total, BIG_INT);
  s.via_link.assign(total, BIG_INT);
  const size_t seg_total = static_cast<size_t>(routelen) * num_layers_;
  s.layer_grid.resize(std::max(s.layer_grid.size(), seg_total));
  s.wire_cost.resize(num_layers_);
  auto& layer_grid = s.layer_grid;
  auto off = [&](int col) { return static_cast<size_t>(col) * num_layers_; };

  // Enable resistance aware layer assignment only if the net needs it
  resistance_aware_ = enable_resistance_aware_ && net->isResAware();
  if (resistance_aware_ && s.res_via_layers != num_layers_) {
    initResViaTables(s);
  }

  for (k = 0; k < routelen; k++) {
    int* const lg_col = layer_grid.data() + off(k);
    int best_cost = std::numeric_limits<int>::min();
    bool has_available_resources = false;
    if (grids[k].x == grids[k + 1].x) {
      const int min_y = std::min(grids[k].y, grids[k + 1].y);
      for (int l = net->getMinLayer(); l <= net->getMaxLayer(); l++) {
        // check if the current layer is vertical to match the edge orientation
        bool is_vertical
            = layer_directions_[l] == odb::dbTechLayerDir::VERTICAL;
        if (is_vertical) {
          const int available_resources
              = v_edges_3D_[l][min_y][grids[k].x].cap
                - v_edges_3D_[l][min_y][grids[k].x].usage;
          lg_col[l] = available_resources;
          best_cost = std::max(best_cost, lg_col[l]);
          // Check if any layer has enough resources to route
          has_available_resources
              |= (available_resources >= net->getLayerEdgeCost(l));
        } else {
          lg_col[l] = std::numeric_limits<int>::min();
        }
      }

      // if no layer has sufficient resources in the range of layers try to
      // assign the edge to the closest layer below the min routing layer.
      // if design has 2D overflow, accept the congestion in layer assignment
      if (!has_available_resources && !has_2D_overflow_) {
        int min_layer = net->getMinLayer();
        for (int l = net->getMinLayer() - 1; l >= 0; l--) {
          fixEdgeAssignment(min_layer,
                            v_edges_3D_,
                            grids[k].x,
                            min_y,
                            k,
                            l,
                            true,
                            best_cost,
                            layer_grid,
                            net_cost);
        }
        net->setMinLayer(min_layer);
        // try to assign the edge to the closest layer above the max routing
        // layer
        int max_layer = net->getMaxLayer();
        for (int l = net->getMaxLayer() + 1; l < num_layers_; l++) {
          fixEdgeAssignment(max_layer,
                            v_edges_3D_,
                            grids[k].x,
                            min_y,
                            k,
                            l,
                            true,
                            best_cost,
                            layer_grid,
                            net_cost);
        }
        net->setMaxLayer(max_layer);
      } else {  // the edge was assigned to a layer without causing overflow
        for (int l = 0; l < num_layers_; l++) {
          if (l < net->getMinLayer() || l > net->getMaxLayer()) {
            lg_col[l] = std::numeric_limits<int>::min();
          }
        }
      }
    } else {
      const int min_x = std::min(grids[k].x, grids[k + 1].x);
      for (int l = net->getMinLayer(); l <= net->getMaxLayer(); l++) {
        // check if the current layer is horizontal to match the edge
        // orientation
        bool is_horizontal
            = layer_directions_[l] == odb::dbTechLayerDir::HORIZONTAL;
        if (is_horizontal) {
          const int available_resources
              = h_edges_3D_[l][grids[k].y][min_x].cap
                - h_edges_3D_[l][grids[k].y][min_x].usage;
          lg_col[l] = available_resources;
          best_cost = std::max(best_cost, lg_col[l]);
          // Check if any layer has enough resources to route
          has_available_resources
              |= (available_resources >= net->getLayerEdgeCost(l));
        } else {
          lg_col[l] = std::numeric_limits<int>::min();
        }
      }

      // if no layer has sufficient resources in the range of layers try to
      // assign the edge to the closest layer below the min routing layer.
      // if design has 2D overflow, accept the congestion in layer assignment
      if (!has_available_resources && !has_2D_overflow_) {
        int min_layer = net->getMinLayer();
        for (int l = net->getMinLayer() - 1; l >= 0; l--) {
          fixEdgeAssignment(min_layer,
                            h_edges_3D_,
                            min_x,
                            grids[k].y,
                            k,
                            l,
                            false,
                            best_cost,
                            layer_grid,
                            net_cost);
        }
        net->setMinLayer(min_layer);
        // try to assign the edge to the closest layer above the max routing
        // layer
        int max_layer = net->getMaxLayer();
        for (int l = net->getMaxLayer() + 1; l < num_layers_; l++) {
          fixEdgeAssignment(max_layer,
                            h_edges_3D_,
                            min_x,
                            grids[k].y,
                            k,
                            l,
                            false,
                            best_cost,
                            layer_grid,
                            net_cost);
        }
        net->setMaxLayer(max_layer);
      } else {  // the edge was assigned to a layer without causing overflow
        for (int l = 0; l < num_layers_; l++) {
          if (l < net->getMinLayer() || l > net->getMaxLayer()) {
            lg_col[l] = std::numeric_limits<int>::min();
          }
        }
      }
    }
  }

  for (int l = 0; l < num_layers_; l++) {
    s.wire_cost[l] = 1 + getWireCost(l, tile_size_, net);
  }
  auto propagateViaStep = [&](const int k_cur, const int step_cost) {
    int64_t* const col_d = s.grid_d.data() + off(k_cur);
    int* const col_vl = s.via_link.data() + off(k_cur);
    if (!resistance_aware_) {
      propagateViaLinear(num_layers_, step_cost, col_d, col_vl);
      return;
    }
    for (int l = 0; l < num_layers_; l++) {
      const int64_t dl = col_d[l];
      const int* const row = s.res_via_cost[step_cost - 1].data() + off(l);
      for (int i = 0; i < num_layers_; i++) {
        if (col_d[i] > dl + row[i]) {
          col_d[i] = dl + row[i];
          col_vl[i] = l;
        }
      }
    }
  };
  auto stepColumn = [&](int src_k, int dst_k, int seg_k) {
    const int64_t* const cur_d = s.grid_d.data() + off(src_k);
    int64_t* const dst_d = s.grid_d.data() + off(dst_k);
    const int* const lg = layer_grid.data() + off(seg_k);
    for (int l = 0; l < num_layers_; l++) {
      int64_t add = BIG_INT;
      if (lg[l] >= net->getLayerEdgeCost(l)) {
        add = s.wire_cost[l];
      } else if (lg[l] == std::numeric_limits<int>::min()
                 || l < net->getMinLayer() || l > net->getMaxLayer()) {
        add = int64_t{2} * BIG_INT;
      }
      dst_d[l] = cur_d[l] + add;
    }
  };

  // @brief Returns the layer index with the minimum cost at column k_idx,
  // constrained to [node.botL, node.topL] when node is assigned.
  auto selectMinCostLayer
      = [&](const TreeNode& node, int k_idx, bool assigned) -> int {
    const int64_t* const col_d = s.grid_d.data() + off(k_idx);
    int result = 0;
    int64_t min_result = std::numeric_limits<int64_t>::max();
    if (assigned) {
      for (int i = node.topL; i >= node.botL; i--) {
        if (col_d[i] < min_result) {
          min_result = col_d[i];
          result = i;
        }
      }
    } else {
      for (int i = 0; i < num_layers_; i++) {
        if (col_d[i] < min_result) {
          min_result = col_d[i];
          result = i;
        }
      }
    }
    return result;
  };

  if (processDIR) {
    if (treenodes[n1a].assigned) {
      for (int l = treenodes[n1a].botL; l <= treenodes[n1a].topL; l++) {
        s.grid_d[l] = 0;
      }
    } else {
      if (verbose_) {
        logger_->warn(GRT, 200, "Start point not assigned.");
      }
      fflush(stdout);
    }

    for (k = 0; k < routelen; k++) {
      propagateViaStep(k, k == 0 ? 2 : 3);
      stepColumn(k, k + 1, k);
    }

    propagateViaStep(routelen, 1);
    k = routelen;
    endLayer
        = selectMinCostLayer(treenodes[n2a], routelen, treenodes[n2a].assigned);

    const int end_vl = s.via_link[off(routelen) + endLayer];
    int last_layer = (end_vl == BIG_INT) ? endLayer : end_vl;

    for (k = routelen; k >= 0; k--) {
      grids[k].layer = last_layer;
      if (s.via_link[off(k) + last_layer] != BIG_INT) {
        last_layer = s.via_link[off(k) + last_layer];
      }
    }

    if (grids[0].layer < treenodes[n1a].botL) {
      treenodes[n1a].botL = grids[0].layer;
      treenodes[n1a].lID = edgeID;
    }
    if (grids[0].layer > treenodes[n1a].topL) {
      treenodes[n1a].topL = grids[0].layer;
      treenodes[n1a].hID = edgeID;
    }

    if (treenodes[n2a].assigned) {
      if (grids[routelen].layer < treenodes[n2a].botL) {
        treenodes[n2a].botL = grids[routelen].layer;
        treenodes[n2a].lID = edgeID;
      }
      if (grids[routelen].layer > treenodes[n2a].topL) {
        treenodes[n2a].topL = grids[routelen].layer;
        treenodes[n2a].hID = edgeID;
      }

    } else {
      treenodes[n2a].topL = grids[routelen].layer;
      treenodes[n2a].botL = grids[routelen].layer;
      treenodes[n2a].lID = treenodes[n2a].hID = edgeID;
    }

    if (treenodes[n2a].assigned) {
      if (grids[routelen].layer > treenodes[n2a].topL
          || grids[routelen].layer < treenodes[n2a].botL) {
        logger_->error(GRT,
                       202,
                       "Target ending layer ({}) out of range.",
                       grids[routelen].layer);
      }
    }

  } else {
    if (treenodes[n2a].assigned) {
      for (int l = treenodes[n2a].botL; l <= treenodes[n2a].topL; l++) {
        s.grid_d[off(routelen) + l] = 0;
      }
    }

    for (k = routelen; k > 0; k--) {
      propagateViaStep(k, k == routelen ? 2 : 3);
      stepColumn(k, k - 1, k - 1);
    }

    propagateViaStep(0, 1);
    endLayer = selectMinCostLayer(treenodes[n1a], 0, treenodes[n1a].assigned);

    int last_layer = endLayer;

    for (k = 0; k <= routelen; k++) {
      if (s.via_link[off(k) + last_layer] != BIG_INT) {
        last_layer = s.via_link[off(k) + last_layer];
      }
      grids[k].layer = last_layer;
    }

    grids[routelen].layer = grids[routelen - 1].layer;

    if (grids[routelen].layer < treenodes[n2a].botL) {
      treenodes[n2a].botL = grids[routelen].layer;
      treenodes[n2a].lID = edgeID;
    }
    if (grids[routelen].layer > treenodes[n2a].topL) {
      treenodes[n2a].topL = grids[routelen].layer;
      treenodes[n2a].hID = edgeID;
    }

    if (treenodes[n1a].assigned) {
      if (grids[0].layer < treenodes[n1a].botL) {
        treenodes[n1a].botL = grids[0].layer;
        treenodes[n1a].lID = edgeID;
      }
      if (grids[0].layer > treenodes[n1a].topL) {
        treenodes[n1a].topL = grids[0].layer;
        treenodes[n1a].hID = edgeID;
      }

    } else {
      // treenodes[n1a].assigned = true;
      treenodes[n1a].topL
          = grids[0].layer;  // std::max(endLayer, grids[0].layer);
      treenodes[n1a].botL
          = grids[0].layer;  // std::min(endLayer, grids[0].layer);
      treenodes[n1a].lID = treenodes[n1a].hID = edgeID;
    }
  }
  treeedge.assigned = true;

  for (k = 0; k < routelen; k++) {
    if (grids[k].x == grids[k + 1].x) {
      const int min_y = std::min(grids[k].y, grids[k + 1].y);

      updateEdge3DUsage(grids[k].x,
                        min_y,
                        grids[k].layer,
                        EdgeDirection::Vertical,
                        net->getLayerEdgeCost(grids[k].layer));
    } else {
      const int min_x = std::min(grids[k].x, grids[k + 1].x);

      updateEdge3DUsage(min_x,
                        grids[k].y,
                        grids[k].layer,
                        EdgeDirection::Horizontal,
                        net->getLayerEdgeCost(grids[k].layer));
    }
  }
}

void FastRouteCore::layerAssignmentV4()
{
  for (const int& netID : net_ids_) {
    auto& treeedges = sttrees_[netID].edges;
    for (int edgeID = 0; edgeID < sttrees_[netID].num_edges(); edgeID++) {
      TreeEdge& treeedge = treeedges[edgeID];
      if (treeedge.len > 0) {
        const int routeLen = treeedge.route.routelen;
        treeedge.route.grids.resize(routeLen + 1);
        treeedge.assigned = false;
      }
    }
  }
  netpinOrderInc();

  LayerAssignScratch scratch;
  std::queue<int> edgeQueue;
  for (const auto& tree : tree_order_pv_) {
    int netID = tree.treeIndex;

    auto& treeedges = sttrees_[netID].edges;
    auto& treenodes = sttrees_[netID].nodes;
    const int num_terminals = sttrees_[netID].num_terminals;

    for (int nodeID = 0; nodeID < num_terminals; nodeID++) {
      for (int k = 0; k < treenodes[nodeID].conCNT; k++) {
        const int edgeID = treenodes[nodeID].eID[k];
        if (!treeedges[edgeID].assigned) {
          edgeQueue.push(edgeID);
          treeedges[edgeID].assigned = true;
        }
      }
    }

    while (!edgeQueue.empty()) {
      const int edgeID = edgeQueue.front();
      edgeQueue.pop();
      TreeEdge& treeedge = treeedges[edgeID];
      if (treenodes[treeedge.n1a].assigned) {
        assignEdge(netID, edgeID, true, &scratch);
        treeedge.assigned = true;
        if (!treenodes[treeedge.n2a].assigned) {
          for (int k = 0; k < treenodes[treeedge.n2a].conCNT; k++) {
            const int edgeID2 = treenodes[treeedge.n2a].eID[k];
            if (!treeedges[edgeID2].assigned) {
              edgeQueue.push(edgeID2);
              treeedges[edgeID2].assigned = true;
            }
          }
          treenodes[treeedge.n2a].assigned = true;
        }
      } else {
        assignEdge(netID, edgeID, false, &scratch);
        treeedge.assigned = true;
        if (!treenodes[treeedge.n1a].assigned) {
          for (int k = 0; k < treenodes[treeedge.n1a].conCNT; k++) {
            const int edgeID1 = treenodes[treeedge.n1a].eID[k];
            if (!treeedges[edgeID1].assigned) {
              edgeQueue.push(edgeID1);
              treeedges[edgeID1].assigned = true;
            }
          }
          treenodes[treeedge.n1a].assigned = true;
        }
      }
    }

    for (int nodeID = 0; nodeID < sttrees_[netID].num_nodes(); nodeID++) {
      treenodes[nodeID].topL = -1;
      treenodes[nodeID].botL = num_layers_;
      treenodes[nodeID].conCNT = 0;
      treenodes[nodeID].hID = BIG_INT;
      treenodes[nodeID].lID = BIG_INT;
      treenodes[nodeID].status = 0;
      treenodes[nodeID].assigned = false;

      if (nodeID < num_terminals) {
        const int pin_idx = sttrees_[netID].node_to_pin_idx[nodeID];
        treenodes[nodeID].botL = nets_[netID]->getPinL()[pin_idx];
        treenodes[nodeID].topL = nets_[netID]->getPinL()[pin_idx];
        treenodes[nodeID].assigned = true;
        treenodes[nodeID].status = 1;
      }
    }

    for (int edgeID = 0; edgeID < sttrees_[netID].num_edges(); edgeID++) {
      const TreeEdge& treeedge = treeedges[edgeID];

      if (treeedge.len > 0) {
        const int routeLen = treeedge.route.routelen;

        const int n1 = treeedge.n1;
        const int n2 = treeedge.n2;
        const std::vector<GPoint3D>& grids = treeedge.route.grids;

        const int n1a = treenodes[n1].stackAlias;
        const int n2a = treenodes[n2].stackAlias;
        const int connectionCNT1 = treenodes[n1a].conCNT;
        treenodes[n1a].heights[connectionCNT1] = grids[0].layer;
        treenodes[n1a].eID[connectionCNT1] = edgeID;
        treenodes[n1a].conCNT++;

        if (grids[0].layer > treenodes[n1a].topL) {
          treenodes[n1a].hID = edgeID;
          treenodes[n1a].topL = grids[0].layer;
        }
        if (grids[0].layer < treenodes[n1a].botL) {
          treenodes[n1a].lID = edgeID;
          treenodes[n1a].botL = grids[0].layer;
        }

        treenodes[n1a].assigned = true;

        const int connectionCNT2 = treenodes[n2a].conCNT;
        treenodes[n2a].heights[connectionCNT2] = grids[routeLen].layer;
        treenodes[n2a].eID[connectionCNT2] = edgeID;
        treenodes[n2a].conCNT++;
        if (grids[routeLen].layer > treenodes[n2a].topL) {
          treenodes[n2a].hID = edgeID;
          treenodes[n2a].topL = grids[routeLen].layer;
        }
        if (grids[routeLen].layer < treenodes[n2a].botL) {
          treenodes[n2a].lID = edgeID;
          treenodes[n2a].botL = grids[routeLen].layer;
        }

        treenodes[n2a].assigned = true;
      }
    }
  }
}

void FastRouteCore::layerAssignment()
{
  is_3d_step_ = false;
  if (!is_fixed_nets_percentage_) {
    res_aware_nets_percentage_ = kInitialResAwareNetsPercentage;
  }
  updateSlacks();
  if (!is_fixed_nets_percentage_) {
    res_aware_nets_percentage_ = kMidResAwareNetsPercentage;
  }
  is_3d_step_ = true;

  for (const int& netID : net_ids_) {
    auto& treenodes = sttrees_[netID].nodes;

    int numpoints = 0;

    for (int d = 0; d < sttrees_[netID].num_nodes(); d++) {
      treenodes[d].topL = -1;
      treenodes[d].botL = num_layers_;
      // treenodes[d].l = 0;
      treenodes[d].assigned = false;
      treenodes[d].stackAlias = d;
      treenodes[d].conCNT = 0;
      treenodes[d].hID = BIG_INT;
      treenodes[d].lID = BIG_INT;
      treenodes[d].status = 0;

      if (d < sttrees_[netID].num_terminals) {
        const int pin_idx = sttrees_[netID].node_to_pin_idx[d];
        treenodes[d].botL = nets_[netID]->getPinL()[pin_idx];
        treenodes[d].topL = nets_[netID]->getPinL()[pin_idx];
        // treenodes[d].l = 0;
        treenodes[d].assigned = true;
        treenodes[d].status = 1;

        xcor_[numpoints] = treenodes[d].x;
        ycor_[numpoints] = treenodes[d].y;
        dcor_[numpoints] = d;
        numpoints++;
      } else {
        bool redundant = false;
        for (int k = 0; k < numpoints; k++) {
          if ((treenodes[d].x == xcor_[k]) && (treenodes[d].y == ycor_[k])) {
            treenodes[d].stackAlias = dcor_[k];

            redundant = true;
            break;
          }
        }
        if (!redundant) {
          xcor_[numpoints] = treenodes[d].x;
          ycor_[numpoints] = treenodes[d].y;
          dcor_[numpoints] = d;
          numpoints++;
        }
      }
    }
  }

  for (const int& netID : net_ids_) {
    auto& treeedges = sttrees_[netID].edges;
    auto& treenodes = sttrees_[netID].nodes;

    for (int edgeID = 0; edgeID < sttrees_[netID].num_edges(); edgeID++) {
      TreeEdge& treeedge = treeedges[edgeID];
      if (treeedge.len > 0) {
        const int n1 = treeedge.n1;
        const int n2 = treeedge.n2;

        treeedge.n1a = treenodes[n1].stackAlias;
        treenodes[treeedge.n1a].eID[treenodes[treeedge.n1a].conCNT] = edgeID;
        treenodes[treeedge.n1a].conCNT++;
        treeedge.n2a = treenodes[n2].stackAlias;
        treenodes[treeedge.n2a].eID[treenodes[treeedge.n2a].conCNT] = edgeID;
        treenodes[treeedge.n2a].conCNT++;
      }
    }
  }

  layerAssignmentV4();
  ConvertToFull3DType2();
}

void FastRouteCore::printEdge3D(const int netID, const int edgeID)
{
  const TreeEdge edge = sttrees_[netID].edges[edgeID];
  const auto& nodes = sttrees_[netID].nodes;

  logger_->report("\tedge {}: n1 {} ({}, {})-> n2 {}({}, {})",
                  edgeID,
                  edge.n1,
                  nodes[edge.n1].x,
                  nodes[edge.n1].y,
                  edge.n2,
                  nodes[edge.n2].x,
                  nodes[edge.n2].y);
  if (edge.len > 0) {
    std::string edge_rpt;
    for (int i = 0; i <= edge.route.routelen; i++) {
      int x = tile_size_ * (edge.route.grids[i].x + 0.5) + x_corner_;
      int y = tile_size_ * (edge.route.grids[i].y + 0.5) + y_corner_;
      edge_rpt += fmt::format("({} {} {}) ", x, y, edge.route.grids[i].layer);
    }
    logger_->report("\t\t{}", edge_rpt);
  }
}

void FastRouteCore::printTree3D(const int netID)
{
  for (int nodeID = 0; nodeID < sttrees_[netID].num_nodes(); nodeID++) {
    const int x
        = tile_size_ * (sttrees_[netID].nodes[nodeID].x + 0.5) + x_corner_;
    const int y
        = tile_size_ * (sttrees_[netID].nodes[nodeID].y + 0.5) + y_corner_;
    int l = num_layers_;
    if (nodeID < sttrees_[netID].num_terminals) {
      const int pin_idx = sttrees_[netID].node_to_pin_idx[nodeID];
      l = nets_[netID]->getPinL()[pin_idx];
    }

    logger_->report("nodeID {},  [{}, {}, {}], status: {}",
                    nodeID,
                    x,
                    y,
                    l,
                    sttrees_[netID].nodes[nodeID].status);
  }

  for (int edgeID = 0; edgeID < sttrees_[netID].num_edges(); edgeID++) {
    printEdge3D(netID, edgeID);
  }
}

void FastRouteCore::checkRoute3D()
{
  for (const int& netID : net_ids_) {
    const auto& treenodes = sttrees_[netID].nodes;
    const int num_terminals = sttrees_[netID].num_terminals;

    for (int nodeID = 0; nodeID < sttrees_[netID].num_nodes(); nodeID++) {
      if (nodeID < num_terminals) {
        const int pin_idx = sttrees_[netID].node_to_pin_idx[nodeID];
        if ((treenodes[nodeID].botL > nets_[netID]->getPinL()[pin_idx])
            || (treenodes[nodeID].topL < nets_[netID]->getPinL()[pin_idx])) {
          logger_->error(GRT, 203, "Caused floating pin node.");
        }
      }
    }
    for (int edgeID = 0; edgeID < sttrees_[netID].num_edges(); edgeID++) {
      if (sttrees_[netID].edges[edgeID].len == 0) {
        continue;
      }
      const TreeEdge& treeedge = sttrees_[netID].edges[edgeID];
      const int edgelength = treeedge.route.routelen;
      const int n1 = treeedge.n1;
      const int n2 = treeedge.n2;
      const int x1 = treenodes[n1].x;
      const int y1 = treenodes[n1].y;
      const int x2 = treenodes[n2].x;
      const int y2 = treenodes[n2].y;
      const std::vector<GPoint3D>& grids = treeedge.route.grids;

      bool gridFlag = false;

      if (grids[0].x != x1 || grids[0].y != y1) {
        debugPrint(
            logger_,
            GRT,
            "checkRoute3D",
            1,
            "net {} edge[{}] start node wrong, net num_terminals {}, n1 {}",
            nets_[netID]->getName(),
            edgeID,
            num_terminals,
            n1);
        if (logger_->debugCheck(GRT, "checkRoute3D", 1)) {
          printEdge3D(netID, edgeID);
        }
      }
      if (grids[edgelength].x != x2 || grids[edgelength].y != y2) {
        debugPrint(
            logger_,
            GRT,
            "checkRoute3D",
            1,
            "net {} edge[{}] end node wrong, net num_terminals {}, n2 {}",
            nets_[netID]->getName(),
            edgeID,
            num_terminals,
            n2);
        if (logger_->debugCheck(GRT, "checkRoute3D", 1)) {
          printEdge3D(netID, edgeID);
        }
      }
      for (int i = 0; i < treeedge.route.routelen; i++) {
        const int distance = abs(grids[i + 1].x - grids[i].x)
                             + abs(grids[i + 1].y - grids[i].y)
                             + abs(grids[i + 1].layer - grids[i].layer);
        if (distance > 1 || distance < 0) {
          gridFlag = true;
          debugPrint(logger_,
                     GRT,
                     "checkRoute3D",
                     1,
                     "net {} edge[{}] maze route wrong, distance {}, i {}",
                     nets_[netID]->getName(),
                     edgeID,
                     distance,
                     i);
          debugPrint(logger_,
                     GRT,
                     "checkRoute3D",
                     1,
                     "current [{}, {}, {}], next [{}, {}, {}]",
                     grids[i].layer,
                     grids[i].y,
                     grids[i].x,
                     grids[i + 1].layer,
                     grids[i + 1].y,
                     grids[i + 1].x);
        }
      }

      for (int i = 0; i <= treeedge.route.routelen; i++) {
        if (grids[i].layer < 0) {
          logger_->error(
              GRT, 204, "Invalid layer value in gridsL, {}.", grids[i].layer);
        }
      }
      if (gridFlag && logger_->debugCheck(GRT, "checkRoute3D", 1)) {
        printEdge3D(netID, edgeID);
      }
    }
  }
}

static bool compareTEL(const OrderTree a, const OrderTree b)
{
  return a.xmin > b.xmin;
}

void FastRouteCore::StNetOrder()
{
  tree_order_cong_.clear();

  tree_order_cong_.resize(net_ids_.size());

  for (size_t j = 0; j < net_ids_.size(); j++) {
    const int netID = net_ids_[j];
    FrNet* net = nets_[netID];

    const StTree& stree = sttrees_[netID];
    tree_order_cong_[j].treeIndex = netID;
    // The tracks an NDR net misses on its route are overflow for it too.
    // Accumulate as int, OrderTree::xmin is too narrow to hold every sum.
    int overflow = 0;

    for (int ind = 0; ind < stree.num_edges(); ind++) {
      const TreeEdge& treeedge = stree.edges[ind];

      const std::vector<GPoint3D>& grids = treeedge.route.grids;
      for (int i = 0; i < treeedge.route.routelen; i++) {
        if (grids[i].x == grids[i + 1].x) {  // a vertical edge
          const int min_y = std::min(grids[i].y, grids[i + 1].y);
          const int cap = getEdgeCapacity(
              nets_[netID], grids[i].x, min_y, EdgeDirection::Vertical);
          const auto usageV = graph2d_.getUsageV(grids[i].x, min_y);
          overflow
              += std::max(0, usageV - cap)
                 + kNdrDeficitCost
                       * graph2d_.getNDRDeficit(
                           net, grids[i].x, min_y, EdgeDirection::Vertical);
        } else {  // a horizontal edge
          const int min_x = std::min(grids[i].x, grids[i + 1].x);
          const int cap = getEdgeCapacity(
              nets_[netID], min_x, grids[i].y, EdgeDirection::Horizontal);
          const auto usageH = graph2d_.getUsageH(min_x, grids[i].y);
          overflow
              += std::max(0, usageH - cap)
                 + kNdrDeficitCost
                       * graph2d_.getNDRDeficit(
                           net, min_x, grids[i].y, EdgeDirection::Horizontal);
        }
      }
    }
    tree_order_cong_[j].xmin
        = std::min<int>(overflow, std::numeric_limits<int16_t>::max());
  }

  std::ranges::stable_sort(tree_order_cong_, compareTEL);

  // Set the 70% (or less) of non critical nets that doesn't have overflow
  // with the lowest priority
  for (size_t ord_elID = 0; ord_elID < net_ids_.size(); ord_elID++) {
    auto order_element = tree_order_cong_[ord_elID];
    if (nets_[order_element.treeIndex]->getSlack()
        == std::ceil(std::numeric_limits<float>::lowest())) {
      if (order_element.xmin == 0
          && (ord_elID >= (net_ids_.size() * 30 / 100))) {
        nets_[order_element.treeIndex]->setSlack(
            std::numeric_limits<float>::max());
      }
    }
  }

  auto compareSlack = [this](const OrderTree a, const OrderTree b) {
    const FrNet* net_a = nets_[a.treeIndex];
    const FrNet* net_b = nets_[b.treeIndex];
    return net_a->getSlack() < net_b->getSlack();
  };
  // sort by slack after congestion sort
  std::ranges::stable_sort(tree_order_cong_, compareSlack);
}

float FastRouteCore::CalculatePartialSlack()
{
  std::vector<float> slacks;
  slacks.reserve(netCount());
  if (auto* estimator = service_registry_->find<est::ParasiticsService>()) {
    estimator->estimateAllGlobalRouteParasitics(num_threads_);
  }
  for (const int& netID : net_ids_) {
    auto fr_net = nets_[netID];
    odb::dbNet* db_net = fr_net->getDbNet();
    float slack = getNetSlack(db_net);
    slacks.push_back(slack);
    fr_net->setSlack(slack);
  }

  std::ranges::stable_sort(slacks);

  // Find the slack threshold based on the percentage of critical nets
  // defined by the user
  const int threshold_index
      = std::ceil(slacks.size() * critical_nets_percentage_ / 100);
  const float slack_th
      = slacks.empty() ? 0.0f
                       : slacks[std::min(static_cast<size_t>(threshold_index),
                                         slacks.size() - 1)];

  // Set the non critical nets slack as the lowest float, so they can be
  // ordered by overflow (and ordered first than the critical nets)
  for (const int& netID : net_ids_) {
    if (nets_[netID]->getSlack() > slack_th) {
      nets_[netID]->setSlack(std::ceil(std::numeric_limits<float>::lowest()));
    }
  }

  return slack_th;
}

float FastRouteCore::getNetSlack(odb::dbNet* net)
{
  return sta_->slack(net, sta::MinMax::max());
}

void FastRouteCore::recoverEdge(const int netID, const int edgeID)
{
  const auto& treeedges = sttrees_[netID].edges;
  const TreeEdge& treeedge = treeedges[edgeID];

  if (treeedge.len == 0) {
    logger_->error(GRT, 206, "Trying to recover a 0-length edge.");
  }

  auto& treenodes = sttrees_[netID].nodes;

  const std::vector<GPoint3D>& grids = treeedge.route.grids;

  const int n1a = treeedge.n1a;
  const int n2a = treeedge.n2a;

  const int connectionCNT1 = treenodes[n1a].conCNT;
  treenodes[n1a].heights[connectionCNT1] = grids[0].layer;
  treenodes[n1a].eID[connectionCNT1] = edgeID;
  treenodes[n1a].conCNT++;

  if (grids[0].layer > treenodes[n1a].topL) {
    treenodes[n1a].hID = edgeID;
    treenodes[n1a].topL = grids[0].layer;
  }
  if (grids[0].layer < treenodes[n1a].botL) {
    treenodes[n1a].lID = edgeID;
    treenodes[n1a].botL = grids[0].layer;
  }

  treenodes[n1a].assigned = true;

  const int routeLen = treeedge.route.routelen;
  const int connectionCNT2 = treenodes[n2a].conCNT;
  treenodes[n2a].heights[connectionCNT2] = grids[routeLen].layer;
  treenodes[n2a].eID[connectionCNT2] = edgeID;
  treenodes[n2a].conCNT++;
  if (grids[routeLen].layer > treenodes[n2a].topL) {
    treenodes[n2a].hID = edgeID;
    treenodes[n2a].topL = grids[routeLen].layer;
  }
  if (grids[routeLen].layer < treenodes[n2a].botL) {
    treenodes[n2a].lID = edgeID;
    treenodes[n2a].botL = grids[routeLen].layer;
  }

  treenodes[n2a].assigned = true;

  FrNet* net = nets_[netID];
  for (int i = 0; i < treeedge.route.routelen; i++) {
    if (grids[i].layer == grids[i + 1].layer) {
      if (grids[i].x == grids[i + 1].x)  // a vertical edge
      {
        const int ymin = std::min(grids[i].y, grids[i + 1].y);
        graph2d_.updateUsageV(grids[i].x, ymin, net, net->getEdgeCost());
        updateEdge3DUsage(grids[i].x,
                          ymin,
                          grids[i].layer,
                          EdgeDirection::Vertical,
                          net->getLayerEdgeCost(grids[i].layer));
      } else if (grids[i].y == grids[i + 1].y)  // a horizontal edge
      {
        const int xmin = std::min(grids[i].x, grids[i + 1].x);
        graph2d_.updateUsageH(xmin, grids[i].y, net, net->getEdgeCost());
        updateEdge3DUsage(xmin,
                          grids[i].y,
                          grids[i].layer,
                          EdgeDirection::Horizontal,
                          net->getLayerEdgeCost(grids[i].layer));
      }
    }
  }
}

void FastRouteCore::removeLoops()
{
  for (const int& netID : net_ids_) {
    auto& treeedges = sttrees_[netID].edges;

    FrNet* net = nets_[netID];
    const int8_t edgeCost = net->getEdgeCost();

    for (int edgeID = 0; edgeID < sttrees_[netID].num_edges(); edgeID++) {
      TreeEdge& treeedge = treeedges[edgeID];
      if (treeedge.len <= 0) {
        continue;
      }
      std::vector<GPoint3D>& grids = treeedge.route.grids;

      for (int i = 1; i <= treeedge.route.routelen; i++) {
        for (int j = 0; j < i; j++) {
          if (grids[i].x == grids[j].x && grids[i].y == grids[j].y) {
            // Update usage for loop edges to be removed
            for (int k = j; k < i; k++) {
              if (grids[k].x == grids[k + 1].x) {
                if (grids[k].y != grids[k + 1].y) {
                  const int min_y = std::min(grids[k].y, grids[k + 1].y);
                  graph2d_.updateUsageV(grids[k].x, min_y, net, -edgeCost);
                }
              } else {
                const int min_x = std::min(grids[k].x, grids[k + 1].x);
                graph2d_.updateUsageH(min_x, grids[k].y, net, -edgeCost);
              }
            }

            int cnt = 1;
            for (int k = i + 1; k <= treeedge.route.routelen; k++) {
              grids[j + cnt].x = grids[k].x;
              grids[j + cnt].y = grids[k].y;
              cnt++;
            }
            treeedge.route.routelen -= i - j;
            i = 0;
            j = 0;
          }
        }
      }
    }
  }
}

void FastRouteCore::verify2DEdgesUsage()
{
  multi_array<int, 2> v_edges(boost::extents[y_grid_ - 1][x_grid_]);
  multi_array<int, 2> h_edges(boost::extents[y_grid_][x_grid_ - 1]);

  for (int netID = 0; netID < netCount(); netID++) {
    if (nets_[netID] == nullptr) {
      continue;
    }
    const auto& treenodes = sttrees_[netID].nodes;
    const auto& treeedges = sttrees_[netID].edges;
    const int8_t edgeCost = nets_[netID]->getEdgeCost();

    for (int edgeID = 0; edgeID < sttrees_[netID].num_edges(); edgeID++) {
      const TreeEdge& treeedge = treeedges[edgeID];
      if (treeedge.len == 0) {
        continue;
      }
      const int n1 = treeedge.n1;
      const int n2 = treeedge.n2;
      const int x1 = treenodes[n1].x;
      const int y1 = treenodes[n1].y;
      const int x2 = treenodes[n2].x;
      const int y2 = treenodes[n2].y;

      const auto [ymin, ymax] = std::minmax(y1, y2);

      if (treeedge.route.type == RouteType::LRoute) {
        if (treeedge.route.xFirst) {  // horizontal first
          for (int j = x1; j < x2; j++) {
            h_edges[y1][j] += edgeCost;
          }
          for (int j = ymin; j < ymax; j++) {
            v_edges[j][x2] += edgeCost;
          }
        } else {  // vertical first
          for (int j = ymin; j < ymax; j++) {
            v_edges[j][x1] += edgeCost;
          }
          for (int j = x1; j < x2; j++) {
            h_edges[y2][j] += edgeCost;
          }
        }
      } else if (treeedge.route.type == RouteType::ZRoute) {
        const int Zpoint = treeedge.route.Zpoint;
        if (treeedge.route.HVH)  // HVH
        {
          for (int i = x1; i < Zpoint; i++) {
            h_edges[y1][i] += edgeCost;
          }
          for (int i = Zpoint; i < x2; i++) {
            h_edges[y2][i] += edgeCost;
          }
          for (int i = ymin; i < ymax; i++) {
            v_edges[i][Zpoint] += edgeCost;
          }
        } else {  // VHV
          if (y1 <= y2) {
            for (int i = y1; i < Zpoint; i++) {
              v_edges[i][x1] += edgeCost;
            }
            for (int i = Zpoint; i < y2; i++) {
              v_edges[i][x2] += edgeCost;
            }
            for (int i = x1; i < x2; i++) {
              h_edges[Zpoint][i] += edgeCost;
            }
          } else {
            for (int i = y2; i < Zpoint; i++) {
              v_edges[i][x2] += edgeCost;
            }
            for (int i = Zpoint; i < y1; i++) {
              v_edges[i][x1] += edgeCost;
            }
            for (int i = x1; i < x2; i++) {
              h_edges[Zpoint][i] += edgeCost;
            }
          }
        }
      }
    }
  }
  for (int y = 0; y < y_grid_ - 1; ++y) {
    for (int x = 0; x < x_grid_; ++x) {
      if (v_edges[y][x] != graph2d_.getEstUsageV(x, y)) {
        logger_->error(GRT,
                       247,
                       "v_edge mismatch {} vs {}",
                       v_edges[y][x],
                       graph2d_.getEstUsageV(x, y));
      }
    }
  }
  for (int y = 0; y < y_grid_; ++y) {
    for (int x = 0; x < x_grid_ - 1; ++x) {
      if (h_edges[y][x] != graph2d_.getEstUsageH(x, y)) {
        logger_->error(GRT,
                       248,
                       "h_edge mismatch {} vs {}",
                       h_edges[y][x],
                       graph2d_.getEstUsageH(x, y));
      }
    }
  }
}

void FastRouteCore::verify3DEdgesUsage()
{
  multi_array<std::set<int>, 2> s_v_edges(boost::extents[y_grid_ - 1][x_grid_]);
  multi_array<std::set<int>, 2> s_h_edges(boost::extents[y_grid_][x_grid_ - 1]);

  multi_array<int, 2> v_edges(boost::extents[y_grid_ - 1][x_grid_]);
  multi_array<int, 2> h_edges(boost::extents[y_grid_][x_grid_ - 1]);

  multi_array<int, 3> v_edges_3D(
      boost::extents[num_layers_][y_grid_ - 1][x_grid_]);
  multi_array<int, 3> h_edges_3D(
      boost::extents[num_layers_][y_grid_][x_grid_ - 1]);

  for (int netID = 0; netID < netCount(); netID++) {
    if (nets_[netID] == nullptr) {
      continue;
    }
    const auto& treeedges = sttrees_[netID].edges;
    const int num_edges = sttrees_[netID].num_edges();

    const int8_t edgeCost = nets_[netID]->getEdgeCost();

    for (int edgeID = 0; edgeID < num_edges; edgeID++) {
      const TreeEdge& treeedge = treeedges[edgeID];
      const std::vector<GPoint3D>& grids = treeedge.route.grids;
      const int routeLen = treeedge.route.routelen;

      for (int i = 0; i < routeLen; i++) {
        if (grids[i].layer != grids[i + 1].layer) {
          continue;
        }
        if (grids[i].x == grids[i + 1].x) {  // a vertical edge
          const int ymin = std::min(grids[i].y, grids[i + 1].y);
          s_v_edges[ymin][grids[i].x].insert(netID);
          v_edges[ymin][grids[i].x] += edgeCost;
          v_edges_3D[grids[i].layer][ymin][grids[i].x]
              += nets_[netID]->getLayerEdgeCost(grids[i].layer);
        } else if (grids[i].y == grids[i + 1].y) {  // a horizontal edge
          const int xmin = std::min(grids[i].x, grids[i + 1].x);
          s_h_edges[grids[i].y][xmin].insert(netID);
          h_edges[grids[i].y][xmin] += edgeCost;
          h_edges_3D[grids[i].layer][grids[i].y][xmin]
              += nets_[netID]->getLayerEdgeCost(grids[i].layer);
        }
      }
    }
  }

  for (int k = 0; k < num_layers_; k++) {
    for (int y = 0; y < y_grid_ - 1; ++y) {
      for (int x = 0; x < x_grid_; ++x) {
        if (v_edges_3D[k][y][x] != v_edges_3D_[k][y][x].usage) {
          logger_->error(GRT,
                         1247,
                         "v_edge mismatch {} vs {}",
                         v_edges_3D[k][y][x],
                         v_edges_3D_[k][y][x].usage);
        }
      }
    }
  }
  for (int k = 0; k < num_layers_; k++) {
    for (int y = 0; y < y_grid_; ++y) {
      for (int x = 0; x < x_grid_ - 1; ++x) {
        if (h_edges_3D[k][y][x] != h_edges_3D_[k][y][x].usage) {
          logger_->error(GRT,
                         1248,
                         "h_edge mismatch {} vs {}",
                         h_edges_3D[k][y][x],
                         h_edges_3D_[k][y][x].usage);
        }
      }
    }
  }
}

void FastRouteCore::check2DEdgesUsage()
{
  const int max_usage_multiplier = 100;
  int max_h_edge_usage = max_usage_multiplier * h_capacity_;
  int max_v_edge_usage = max_usage_multiplier * v_capacity_;

  if (!logger_->debugCheck(GRT, "overflowcheck", 1)
      && graph2d_.maxUsage(EdgeDirection::Horizontal) <= max_h_edge_usage
      && graph2d_.maxUsage(EdgeDirection::Vertical) <= max_v_edge_usage) {
    return;
  }

  // Stops global route early, unless the route accepts congestion
  // (-allow_congestion), as the end of routing does (GRT-0115/0116).
  // Separate warn/error ids: find_messages.py allows one call site per id.
  // check horizontal edges
  for (const auto& [x, y] : graph2d_.getUsedGridsH()) {
    const int usage = graph2d_.getUsageH(x, y);
    if (usage > max_h_edge_usage) {
      if (allow_congestion_) {
        logger_->warn(GRT,
                      251,
                      "Horizontal edge usage exceeds the maximum allowed. "
                      "({}, {}) usage={} limit={}",
                      x,
                      y,
                      usage,
                      max_h_edge_usage);
      } else {
        logger_->error(GRT,
                       228,
                       "Horizontal edge usage exceeds the maximum allowed. "
                       "({}, {}) usage={} limit={}",
                       x,
                       y,
                       usage,
                       max_h_edge_usage);
      }
    }
  }

  // check vertical edges
  for (const auto& [x, y] : graph2d_.getUsedGridsV()) {
    const int usage = graph2d_.getUsageV(x, y);
    if (usage > max_v_edge_usage) {
      if (allow_congestion_) {
        logger_->warn(GRT,
                      299,
                      "Vertical edge usage exceeds the maximum allowed. "
                      "({}, {}) usage={} limit={}",
                      x,
                      y,
                      usage,
                      max_v_edge_usage);
      } else {
        logger_->error(GRT,
                       229,
                       "Vertical edge usage exceeds the maximum allowed. "
                       "({}, {}) usage={} limit={}",
                       x,
                       y,
                       usage,
                       max_v_edge_usage);
      }
    }
  }
}

static bool compareEdgeLen(const OrderNetEdge& a, const OrderNetEdge& b)
{
  return a.length > b.length;
}

void FastRouteCore::netedgeOrderDec(const int netID,
                                    std::vector<OrderNetEdge>& net_eo)
{
  const int numTreeedges = sttrees_[netID].num_edges();

  net_eo.clear();

  for (int j = 0; j < numTreeedges; j++) {
    net_eo.push_back(
        {.length = sttrees_[netID].edges[j].route.routelen, .edgeID = j});
  }

  std::ranges::stable_sort(net_eo, compareEdgeLen);
}

void FastRouteCore::printEdge2D(const int netID, const int edgeID)
{
  const TreeEdge edge = sttrees_[netID].edges[edgeID];
  const auto& nodes = sttrees_[netID].nodes;
  const Route& route = edge.route;

  logger_->report("edge {}: n1 {} ({}, {})-> n2 {}({}, {}), routeType {}",
                  edgeID,
                  edge.n1,
                  nodes[edge.n1].x,
                  nodes[edge.n1].y,
                  edge.n2,
                  nodes[edge.n2].x,
                  nodes[edge.n2].y,
                  route.type);
  if (edge.len > 0) {
    std::string edge_rpt;
    for (int i = 0; i <= route.routelen; i++) {
      edge_rpt += fmt::format("({}, {}) ", route.grids[i].x, route.grids[i].y);
    }
    logger_->report("{}", edge_rpt);
  }
}

void FastRouteCore::printTree2D(const int netID)
{
  for (int nodeID = 0; nodeID < sttrees_[netID].num_nodes(); nodeID++) {
    logger_->report("nodeID {},  [{}, {}]",
                    nodeID,
                    sttrees_[netID].nodes[nodeID].y,
                    sttrees_[netID].nodes[nodeID].x);
  }

  for (int edgeID = 0; edgeID < sttrees_[netID].num_edges(); edgeID++) {
    printEdge2D(netID, edgeID);
  }
}

bool FastRouteCore::checkRoute2DTree(const int netID)
{
  bool STHwrong = false;

  const auto& treenodes = sttrees_[netID].nodes;
  for (int edgeID = 0; edgeID < sttrees_[netID].num_edges(); edgeID++) {
    const TreeEdge& treeedge = sttrees_[netID].edges[edgeID];
    const int edgelength = treeedge.route.routelen;
    const int n1 = treeedge.n1;
    const int n2 = treeedge.n2;
    const int x1 = treenodes[n1].x;
    const int y1 = treenodes[n1].y;
    const int x2 = treenodes[n2].x;
    const int y2 = treenodes[n2].y;
    const std::vector<GPoint3D>& grids = treeedge.route.grids;

    if (treeedge.len < 0) {
      if (verbose_) {
        logger_->warn(
            GRT, 207, "Ripped up edge without edge length reassignment.");
      }
      STHwrong = true;
    }

    if (treeedge.len > 0) {
      if (treeedge.route.routelen < 1) {
        if (verbose_) {
          logger_->warn(GRT,
                        208,
                        "Route length {}, tree length {}.",
                        treeedge.route.routelen,
                        treeedge.len);
        }
        STHwrong = true;
        return true;
      }

      if (grids[0].x != x1 || grids[0].y != y1) {
        if (verbose_) {
          logger_->warn(
              GRT,
              164,
              "Initial grid wrong y1 x1 [{} {}], net start [{} {}] routelen "
              "{}.",
              y1,
              x1,
              grids[0].y,
              grids[0].x,
              treeedge.route.routelen);
        }
        STHwrong = true;
      }
      if (grids[edgelength].x != x2 || grids[edgelength].y != y2) {
        if (verbose_) {
          logger_->warn(
              GRT,
              165,
              "End grid wrong y2 x2 [{} {}], net start [{} {}] routelen {}.",
              y1,
              x1,
              grids[edgelength].y,
              grids[edgelength].x,
              treeedge.route.routelen);
        }
        STHwrong = true;
      }
      for (int i = 0; i < treeedge.route.routelen; i++) {
        const int distance = abs(grids[i + 1].x - grids[i].x)
                             + abs(grids[i + 1].y - grids[i].y);
        if (distance != 1) {
          if (verbose_) {
            logger_->warn(
                GRT,
                166,
                "Net {} edge[{}] maze route wrong, distance {}, i {}.",
                nets_[netID]->getName(),
                edgeID,
                distance,
                i);
          }
          STHwrong = true;
        }
      }

      if (STHwrong) {
        if (verbose_) {
          logger_->warn(
              GRT, 167, "Invalid 2D tree for net {}.", nets_[netID]->getName());
        }
        return true;
      }
    }
  }

  return STHwrong;
}

// Copy tree topology (nodes + edge metadata + grids) from src to dst.
// Only x/y grid coordinates are copied (not layer), matching both copyRS and
// copyBR semantics.
static void copyTreeTopology(const StTree& src, StTree& dst)
{
  const int numNodes = src.num_nodes();
  const int numEdges = src.num_edges();

  dst.nodes.resize(numNodes);
  for (int i = 0; i < numNodes; i++) {
    dst.nodes[i].x = src.nodes[i].x;
    dst.nodes[i].y = src.nodes[i].y;
    for (int j = 0; j < 3; j++) {
      dst.nodes[i].nbr[j] = src.nodes[i].nbr[j];
      dst.nodes[i].edge[j] = src.nodes[i].edge[j];
    }
  }
  dst.num_terminals = src.num_terminals;

  dst.edges.resize(numEdges);
  for (int edgeID = 0; edgeID < numEdges; edgeID++) {
    dst.edges[edgeID].len = src.edges[edgeID].len;
    dst.edges[edgeID].n1 = src.edges[edgeID].n1;
    dst.edges[edgeID].n2 = src.edges[edgeID].n2;
    dst.edges[edgeID].route.routelen = src.edges[edgeID].route.routelen;
    if (src.edges[edgeID].len > 0) {
      dst.edges[edgeID].route.grids.resize(src.edges[edgeID].route.routelen
                                           + 1);
      for (int i = 0; i <= src.edges[edgeID].route.routelen; i++) {
        dst.edges[edgeID].route.grids[i].x = src.edges[edgeID].route.grids[i].x;
        dst.edges[edgeID].route.grids[i].y = src.edges[edgeID].route.grids[i].y;
      }
    }
  }
}

// Copy Routing Solution for the best routing solution so far
void FastRouteCore::copyRS()
{
  if (!sttrees_bk_.empty()) {
    for (const int& netID : net_ids_) {
      const int numEdges = sttrees_bk_[netID].num_edges();
      for (int edgeID = 0; edgeID < numEdges; edgeID++) {
        if (sttrees_bk_[netID].edges[edgeID].len > 0) {
          sttrees_bk_[netID].edges[edgeID].route.grids.clear();
        }
      }
    }
    sttrees_bk_.clear();
  }

  sttrees_bk_.resize(netCount());

  for (const int& netID : net_ids_) {
    copyTreeTopology(sttrees_[netID], sttrees_bk_[netID]);
  }
}

void FastRouteCore::copyBR()
{
  if (!sttrees_bk_.empty()) {
    // @brief Updates 2D graph usage for all routed edges of every net.
    // cost_sign should be +1 to add usage or -1 to subtract usage.
    auto updateAllNetUsage = [&](int cost_sign) {
      for (const int& netID : net_ids_) {
        FrNet* net = nets_[netID];
        const int8_t edgeCost = net->getEdgeCost();
        for (const TreeEdge& edge : sttrees_[netID].edges) {
          if (edge.len <= 0) {
            continue;
          }
          const std::vector<GPoint3D>& grids = edge.route.grids;
          for (int i = 0; i < edge.route.routelen; i++) {
            if (grids[i].x == grids[i + 1].x && grids[i].y == grids[i + 1].y) {
              continue;
            }
            if (grids[i].x == grids[i + 1].x) {
              const int min_y = std::min(grids[i].y, grids[i + 1].y);
              graph2d_.updateUsageV(
                  grids[i].x, min_y, net, cost_sign * edgeCost);
            } else {
              const int min_x = std::min(grids[i].x, grids[i + 1].x);
              graph2d_.updateUsageH(
                  min_x, grids[i].y, net, cost_sign * edgeCost);
            }
          }
        }
      }
    };

    // Reduce usage for the current routes before overwriting
    updateAllNetUsage(-1);

    // Clean routes
    for (const int& netID : net_ids_) {
      for (TreeEdge& edge : sttrees_[netID].edges) {
        if (edge.len > 0) {
          edge.route.grids.clear();
        }
      }
    }

    // Restore saved routes
    for (const int& netID : net_ids_) {
      copyTreeTopology(sttrees_bk_[netID], sttrees_[netID]);
      for (TreeEdge& edge : sttrees_[netID].edges) {
        edge.route.type = RouteType::MazeRoute;
      }
    }

    // Add usage for the restored routes
    updateAllNetUsage(+1);
  }
}

void FastRouteCore::freeRR()
{
  if (!sttrees_bk_.empty()) {
    for (const int& netID : net_ids_) {
      const int numEdges = sttrees_bk_[netID].num_edges();
      for (int edgeID = 0; edgeID < numEdges; edgeID++) {
        if (sttrees_bk_[netID].edges[edgeID].len > 0) {
          sttrees_bk_[netID].edges[edgeID].route.grids.clear();
        }
      }
    }
    sttrees_bk_.clear();
  }
}

int FastRouteCore::edgeShift(stt::Tree& t, const int net)
{
  // TODO: check this size
  const int sizeV = 2 * nets_[net]->getNumPins();
  multi_array<int, 2> nbr;
  nbr.resize(boost::extents[sizeV][3]);
  std::vector<int> nbrCnt(sizeV);
  std::vector<int> pairN1(nets_[net]->getNumPins());
  std::vector<int> pairN2(nets_[net]->getNumPins());
  std::vector<int> costH(y_grid_);
  std::vector<int> costV(x_grid_);

  const int deg = t.deg;
  // find root of the tree
  int root = 0;
  for (int i = deg; i < t.branchCount(); i++) {
    if (t.branch[i].n == i) {
      root = i;
      break;
    }
  }

  // find all neighbors for steiner nodes
  for (int i = deg; i < t.branchCount(); i++) {
    nbrCnt[i] = 0;
  }
  // edges from pin to steiner
  for (int i = 0; i < deg; i++) {
    const int n = t.branch[i].n;
    if (n >= deg && n < t.branchCount()) {  // ensure n is inside nbrCnt range
      nbr[n][nbrCnt[n]] = i;
      nbrCnt[n]++;
    } else {
      logger_->error(GRT, 149, "Invalid access to nbrCnt vector");
    }
  }
  // edges from steiner to steiner
  for (int i = deg; i < t.branchCount(); i++) {
    if (i != root)  // not the removed steiner nodes and root
    {
      const int n = t.branch[i].n;
      nbr[i][nbrCnt[i]] = n;
      nbrCnt[i]++;
      nbr[n][nbrCnt[n]] = i;
      nbrCnt[n]++;
    }
  }

  int numShift = 0;
  int bestBenefit = BIG_INT;  // used to enter while loop
  while (bestBenefit > 0) {
    // find all H or V edges (steiner pairs)
    int pairCnt = 0;
    for (int i = deg; i < t.branchCount(); i++) {
      const int n = t.branch[i].n;
      if (t.branch[i].x == t.branch[n].x) {
        if (t.branch[i].y < t.branch[n].y) {
          pairN1[pairCnt] = i;
          pairN2[pairCnt] = n;
          pairCnt++;
        } else if (t.branch[i].y > t.branch[n].y) {
          pairN1[pairCnt] = n;
          pairN2[pairCnt] = i;
          pairCnt++;
        }
      } else if (t.branch[i].y == t.branch[n].y) {
        if (t.branch[i].x < t.branch[n].x) {
          pairN1[pairCnt] = i;
          pairN2[pairCnt] = n;
          pairCnt++;
        } else if (t.branch[i].x > t.branch[n].x) {
          pairN1[pairCnt] = n;
          pairN2[pairCnt] = i;
          pairCnt++;
        }
      }
    }

    int bestPair = -1;
    bestBenefit = -1;
    int bestPos;
    // for each H or V edge, find the best benefit by shifting it
    for (int i = 0; i < pairCnt; i++) {
      // find the range of shifting for this pair
      const int n1 = pairN1[i];
      const int n2 = pairN2[i];
      if (t.branch[n1].y == t.branch[n2].y)  // a horizontal edge
      {
        // find the shifting range for the edge (minY~maxY)
        int minY1 = t.branch[n1].y;
        int maxY1 = minY1;
        for (int j = 0; j < 3; j++) {
          const int y = t.branch[nbr[n1][j]].y;
          if (y > maxY1) {
            maxY1 = y;
          } else if (y < minY1) {
            minY1 = y;
          }
        }
        int minY2 = t.branch[n2].y;
        int maxY2 = minY2;
        for (int j = 0; j < 3; j++) {
          const int y = t.branch[nbr[n2][j]].y;
          if (y > maxY2) {
            maxY2 = y;
          } else if (y < minY2) {
            minY2 = y;
          }
        }
        const int minY = std::max(minY1, minY2);
        const int maxY = std::min(maxY1, maxY2);

        // find the best position (least total usage) to shift
        if (minY < maxY)  // more than 1 possible positions
        {
          for (int j = minY; j <= maxY; j++) {
            costH[j] = 0;
            for (int k = t.branch[n1].x; k < t.branch[n2].x; k++) {
              costH[j] += graph2d_.getEstUsageH(k, j);
            }
            // add the cost of all edges adjacent to the two steiner nodes
            for (int l = 0; l < nbrCnt[n1]; l++) {
              const int n3 = nbr[n1][l];
              if (n3 != n2) {  // exclude current edge n1-n2
                int bigX;
                int smallX;
                if (t.branch[n1].x < t.branch[n3].x) {
                  smallX = t.branch[n1].x;
                  bigX = t.branch[n3].x;
                } else {
                  smallX = t.branch[n3].x;
                  bigX = t.branch[n1].x;
                }
                int bigY;
                int smallY;
                if (j < t.branch[n3].y) {
                  smallY = j;
                  bigY = t.branch[n3].y;
                } else {
                  smallY = t.branch[n3].y;
                  bigY = j;
                }
                int cost1 = 0;
                int cost2 = 0;
                for (int m = smallX; m < bigX; m++) {
                  cost1 += graph2d_.getEstUsageH(m, smallY);
                  cost2 += graph2d_.getEstUsageH(m, bigY);
                }
                for (int m = smallY; m < bigY; m++) {
                  cost1 += graph2d_.getEstUsageV(bigX, m);
                  cost2 += graph2d_.getEstUsageV(smallX, m);
                }
                costH[j] += std::min(cost1, cost2);
              }
            }
            for (int l = 0; l < nbrCnt[n2]; l++) {
              const int n3 = nbr[n2][l];
              if (n3 != n1) {  // exclude current edge n1-n2
                int bigX;
                int smallX;
                if (t.branch[n2].x < t.branch[n3].x) {
                  smallX = t.branch[n2].x;
                  bigX = t.branch[n3].x;
                } else {
                  smallX = t.branch[n3].x;
                  bigX = t.branch[n2].x;
                }
                int bigY;
                int smallY;
                if (j < t.branch[n3].y) {
                  smallY = j;
                  bigY = t.branch[n3].y;
                } else {
                  smallY = t.branch[n3].y;
                  bigY = j;
                }
                int cost1 = 0;
                int cost2 = 0;
                for (int m = smallX; m < bigX; m++) {
                  cost1 += graph2d_.getEstUsageH(m, smallY);
                  cost2 += graph2d_.getEstUsageH(m, bigY);
                }
                for (int m = smallY; m < bigY; m++) {
                  cost1 += graph2d_.getEstUsageV(bigX, m);
                  cost2 += graph2d_.getEstUsageV(smallX, m);
                }
                costH[j] += std::min(cost1, cost2);
              }
            }
          }
          int bestCost = BIG_INT;
          int Pos = t.branch[n1].y;
          for (int j = minY; j <= maxY; j++) {
            if (costH[j] < bestCost) {
              bestCost = costH[j];
              Pos = j;
            }
          }
          if (Pos != t.branch[n1].y) {  // find a better position than current
            const int benefit = costH[t.branch[n1].y] - bestCost;
            if (benefit > bestBenefit) {
              bestBenefit = benefit;
              bestPair = i;
              bestPos = Pos;
            }
          }
        }

      } else {  // a vertical edge
        // find the shifting range for the edge (minX~maxX)
        int minX1 = t.branch[n1].x;
        int maxX1 = minX1;
        for (int j = 0; j < 3; j++) {
          const int x = t.branch[nbr[n1][j]].x;
          if (x > maxX1) {
            maxX1 = x;
          } else if (x < minX1) {
            minX1 = x;
          }
        }
        int minX2 = t.branch[n2].x;
        int maxX2 = minX2;
        for (int j = 0; j < 3; j++) {
          const int x = t.branch[nbr[n2][j]].x;
          if (x > maxX2) {
            maxX2 = x;
          } else if (x < minX2) {
            minX2 = x;
          }
        }
        const int minX = std::max(minX1, minX2);
        const int maxX = std::min(maxX1, maxX2);

        // find the best position (least total usage) to shift
        if (minX < maxX) {  // more than 1 possible positions
          for (int j = minX; j <= maxX; j++) {
            costV[j] = 0;
            for (int k = t.branch[n1].y; k < t.branch[n2].y; k++) {
              costV[j] += graph2d_.getEstUsageV(j, k);
            }
            // add the cost of all edges adjacent to the two steiner nodes
            for (int l = 0; l < nbrCnt[n1]; l++) {
              const int n3 = nbr[n1][l];
              if (n3 != n2)  // exclude current edge n1-n2
              {
                int bigX;
                int smallX;
                if (j < t.branch[n3].x) {
                  smallX = j;
                  bigX = t.branch[n3].x;
                } else {
                  smallX = t.branch[n3].x;
                  bigX = j;
                }
                int bigY;
                int smallY;
                if (t.branch[n1].y < t.branch[n3].y) {
                  smallY = t.branch[n1].y;
                  bigY = t.branch[n3].y;
                } else {
                  smallY = t.branch[n3].y;
                  bigY = t.branch[n1].y;
                }
                int cost1 = 0;
                int cost2 = 0;
                for (int m = smallX; m < bigX; m++) {
                  cost1 += graph2d_.getEstUsageH(m, smallY);
                  cost2 += graph2d_.getEstUsageH(m, bigY);
                }
                for (int m = smallY; m < bigY; m++) {
                  cost1 += graph2d_.getEstUsageV(bigX, m);
                  cost2 += graph2d_.getEstUsageV(smallX, m);
                }
                costV[j] += std::min(cost1, cost2);
              }
            }
            for (int l = 0; l < nbrCnt[n2]; l++) {
              const int n3 = nbr[n2][l];
              if (n3 != n1) {  // exclude current edge n1-n2
                int bigX;
                int smallX;
                if (j < t.branch[n3].x) {
                  smallX = j;
                  bigX = t.branch[n3].x;
                } else {
                  smallX = t.branch[n3].x;
                  bigX = j;
                }
                int bigY;
                int smallY;
                if (t.branch[n2].y < t.branch[n3].y) {
                  smallY = t.branch[n2].y;
                  bigY = t.branch[n3].y;
                } else {
                  smallY = t.branch[n3].y;
                  bigY = t.branch[n2].y;
                }
                int cost1 = 0;
                int cost2 = 0;
                for (int m = smallX; m < bigX; m++) {
                  cost1 += graph2d_.getEstUsageH(m, smallY);
                  cost2 += graph2d_.getEstUsageH(m, bigY);
                }
                for (int m = smallY; m < bigY; m++) {
                  cost1 += graph2d_.getEstUsageV(bigX, m);
                  cost2 += graph2d_.getEstUsageV(smallX, m);
                }
                costV[j] += std::min(cost1, cost2);
              }
            }
          }
          int bestCost = BIG_INT;
          int Pos = t.branch[n1].x;
          for (int j = minX; j <= maxX; j++) {
            if (costV[j] < bestCost) {
              bestCost = costV[j];
              Pos = j;
            }
          }
          if (Pos != t.branch[n1].x) {  // find a better position than current
            const int benefit = costV[t.branch[n1].x] - bestCost;
            if (benefit > bestBenefit) {
              bestBenefit = benefit;
              bestPair = i;
              bestPos = Pos;
            }
          }
        }
      }
    }

    if (bestBenefit > 0) {
      const int n1 = pairN1[bestPair];
      const int n2 = pairN2[bestPair];

      if (t.branch[n1].y == t.branch[n2].y) {  // horizontal edge
        t.branch[n1].y = bestPos;
        t.branch[n2].y = bestPos;
      } else {  // vertical edge
        t.branch[n1].x = bestPos;
        t.branch[n2].x = bestPos;
      }
      numShift++;
    }
  }

  return (numShift);
}

// exchange Steiner nodes at the same position, then call edgeShift()
int FastRouteCore::edgeShiftNew(stt::Tree& t, const int net)
{
  int numShift = edgeShift(t, net);
  const int deg = t.deg;

  const int sizeV = nets_[net]->getNumPins();
  std::vector<int> pairN1(sizeV);
  std::vector<int> pairN2(sizeV);

  int iter = 0;
  int cur_pairN1 = -1;
  int cur_pairN2 = -1;
  while (iter < 3) {
    iter++;

    // find all pairs of steiner node at the same position (steiner pairs)
    int pairCnt = 0;
    for (int i = deg; i < t.branchCount(); i++) {
      const int n = t.branch[i].n;
      if (n != i && n != t.branch[n].n && t.branch[i].x == t.branch[n].x
          && t.branch[i].y == t.branch[n].y) {
        pairN1[pairCnt] = i;
        pairN2[pairCnt] = n;
        pairCnt++;
      }
    }

    if (pairCnt > 0) {
      bool isPair = false;
      if (pairN1[0] != cur_pairN1
          || pairN2[0] != cur_pairN2)  // don't try the same as last one
      {
        cur_pairN1 = pairN1[0];
        cur_pairN2 = pairN2[0];
        isPair = true;
      } else if (pairN1[0] == cur_pairN1 && pairN2[0] == cur_pairN2
                 && pairCnt > 1) {
        cur_pairN1 = pairN1[1];
        cur_pairN2 = pairN2[1];
        isPair = true;
      }

      if (isPair) {  // find a new pair to swap
        int N1nbrH = -1;
        int N1nbrV = -1;
        int N2nbrH = -1;
        int N2nbrV = -1;
        // find the nodes directed to cur_pairN1(2 nodes) and cur_pairN2(1
        // nodes)
        for (int j = 0; j < t.branchCount(); j++) {
          const int n = t.branch[j].n;
          if (n == cur_pairN1) {
            if (t.branch[j].x == t.branch[cur_pairN1].x
                && t.branch[j].y != t.branch[cur_pairN1].y) {
              N1nbrV = j;
            } else if (t.branch[j].y == t.branch[cur_pairN1].y
                       && t.branch[j].x != t.branch[cur_pairN1].x) {
              N1nbrH = j;
            }
          } else if (n == cur_pairN2) {
            if (t.branch[j].x == t.branch[cur_pairN2].x
                && t.branch[j].y != t.branch[cur_pairN2].y) {
              N2nbrV = j;
            } else if (t.branch[j].y == t.branch[cur_pairN2].y
                       && t.branch[j].x != t.branch[cur_pairN2].x) {
              N2nbrH = j;
            }
          }
        }
        // find the node cur_pairN2 directed to
        const int n = t.branch[cur_pairN2].n;
        if (t.branch[n].x == t.branch[cur_pairN2].x
            && t.branch[n].y != t.branch[cur_pairN2].y) {
          N2nbrV = n;
        } else if (t.branch[n].y == t.branch[cur_pairN2].y
                   && t.branch[n].x != t.branch[cur_pairN2].x) {
          N2nbrH = n;
        }

        if (N1nbrH >= 0 && N2nbrH >= 0) {
          if (N2nbrH == t.branch[cur_pairN2].n) {
            t.branch[N1nbrH].n = cur_pairN2;
            t.branch[cur_pairN1].n = N2nbrH;
            t.branch[cur_pairN2].n = cur_pairN1;
          } else {
            t.branch[N1nbrH].n = cur_pairN2;
            t.branch[N2nbrH].n = cur_pairN1;
          }
          numShift += edgeShift(t, net);
        } else if (N1nbrV >= 0 && N2nbrV >= 0) {
          if (N2nbrV == t.branch[cur_pairN2].n) {
            t.branch[N1nbrV].n = cur_pairN2;
            t.branch[cur_pairN1].n = N2nbrV;
            t.branch[cur_pairN2].n = cur_pairN1;
          } else {
            t.branch[N1nbrV].n = cur_pairN2;
            t.branch[N2nbrV].n = cur_pairN1;
          }
          numShift += edgeShift(t, net);
        }
      }
    } else {
      iter = 3;
    }
  }

  return numShift;
}

odb::Rect FastRouteCore::globalRoutingToBox(const GSegment& route)
{
  const auto [init_x, final_x] = std::minmax(route.init_x, route.final_x);
  const auto [init_y, final_y] = std::minmax(route.init_y, route.final_y);

  const int llX = init_x - (tile_size_ / 2);
  const int llY = init_y - (tile_size_ / 2);

  int urX = final_x + (tile_size_ / 2);
  int urY = final_y + (tile_size_ / 2);

  if ((x_grid_max_ - urX) / tile_size_ < 1) {
    urX = x_grid_max_;
  }
  if ((y_grid_max_ - urY) / tile_size_ < 1) {
    urY = y_grid_max_;
  }

  return {llX, llY, urX, urY};
}

double FastRouteCore::dbuToMicrons(const int dbu)
{
  return dbu / dbu_per_micron_;
}

void FastRouteCore::saveCongestion(const int iter)
{
  std::vector<CongestionInformation> congestionGridsV, congestionGridsH;
  if (graph2d_.hasEdges()) {
    getCongestionGrid(congestionGridsV, congestionGridsH);

    std::mt19937 g;
    const int seed = 42;
    g.seed(seed);

    utl::shuffle(congestionGridsH.begin(), congestionGridsH.end(), g);
    utl::shuffle(congestionGridsV.begin(), congestionGridsV.end(), g);
  }

  const std::string marker_group_name = fmt::format(
      "Global route{}", iter == -1 ? "" : fmt::format(" - iter {}", iter));

  if (!congestionGridsV.empty() || !congestionGridsH.empty()) {
    odb::dbMarkerCategory* tool_category
        = odb::dbMarkerCategory::createOrReplace(db_->getChip()->getBlock(),
                                                 marker_group_name.c_str());
    tool_category->setSource("GRT");

    if (!congestionGridsH.empty()) {
      odb::dbMarkerCategory* category = odb::dbMarkerCategory::create(
          tool_category, "Horizontal congestion");

      for (const auto& [seg, tile, srcs] : congestionGridsH) {
        odb::dbMarker* marker = odb::dbMarker::create(category);
        if (marker == nullptr) {
          continue;
        }

        marker->addShape(globalRoutingToBox(seg));

        const int capacity = tile.capacity;
        const int usage = tile.usage;
        marker->setComment(fmt::format("capacity:{} usage:{} congestion:{}",
                                       capacity,
                                       usage,
                                       usage - capacity));
        for (const auto& net : srcs) {
          marker->addSource(net);
        }
      }
    }

    if (!congestionGridsV.empty()) {
      odb::dbMarkerCategory* category
          = odb::dbMarkerCategory::create(tool_category, "Vertical congestion");

      for (const auto& [seg, tile, srcs] : congestionGridsV) {
        odb::dbMarker* marker = odb::dbMarker::create(category);
        if (marker == nullptr) {
          continue;
        }

        marker->addShape(globalRoutingToBox(seg));

        const int capacity = tile.capacity;
        const int usage = tile.usage;
        marker->setComment(fmt::format("capacity:{} usage:{} congestion:{}",
                                       capacity,
                                       usage,
                                       usage - capacity));
        for (const auto& net : srcs) {
          marker->addSource(net);
        }
      }
    }
  }

  // The final-report file-write (iter == -1) is handled in
  // GlobalRouter::saveCongestion so both routing engines share the
  // same code path. Per-iteration reports stay here because only
  // FastRoute knows the current iteration index.
  if (iter == -1 || congestion_file_name_.empty()) {
    return;
  }

  // delete rpt extension and add iteration number
  std::string file_name = congestion_file_name_;
  file_name = file_name.substr(0, file_name.size() - 4);
  file_name += "-" + std::to_string(iter) + ".rpt";

  odb::dbMarkerCategory* tool_category
      = db_->getChip()->getBlock()->findMarkerCategory(
          marker_group_name.c_str());
  if (tool_category != nullptr) {
    tool_category->writeTR(file_name);
  }
}

int FastRouteCore::splitEdge(std::vector<TreeEdge>& treeedges,
                             std::vector<TreeNode>& treenodes,
                             const int n1,
                             const int n2,
                             const int edge_n1n2)
{
  const int16_t n2x = treenodes[n2].x;
  const int16_t n2y = treenodes[n2].y;

  // create new node
  const int new_node_id = treenodes.size();
  TreeNode new_node;
  new_node.x = n2x;
  new_node.y = n2y;
  new_node.stackAlias = treenodes[n2].stackAlias;

  // create new edge
  const int new_edge_id = treeedges.size();
  TreeEdge new_edge;

  // find one neighbor node id different to n1
  int nbr;
  int edge_n2_nbr;  // edge id that connects the neighbor
  if (treenodes[n2].nbr[0] == n1) {
    nbr = treenodes[n2].nbr[1];
    edge_n2_nbr = treenodes[n2].edge[1];
  } else {
    nbr = treenodes[n2].nbr[0];
    edge_n2_nbr = treenodes[n2].edge[0];
  }

  // update n2 neighbor
  int cnt = 0;
  for (int i = 0; i < treenodes[n2].nbr_count; i++) {
    if (treenodes[n2].nbr[i] == n1) {
      continue;
    }
    if (treenodes[n2].nbr[i] == nbr) {
      treenodes[n2].nbr[cnt] = new_node_id;
      treenodes[n2].edge[cnt] = new_edge_id;
      cnt++;
    } else {
      treenodes[n2].nbr[cnt] = treenodes[n2].nbr[i];
      treenodes[n2].edge[cnt] = treenodes[n2].edge[i];
      cnt++;
    }
  }
  treenodes[n2].nbr_count = cnt;

  // change edge neighbor
  if (treeedges[edge_n2_nbr].n1 == n2) {
    treeedges[edge_n2_nbr].n1 = new_node_id;
    treeedges[edge_n2_nbr].n1a = new_node.stackAlias;
  } else {
    treeedges[edge_n2_nbr].n2 = new_node_id;
    treeedges[edge_n2_nbr].n2a = new_node.stackAlias;
  }

  // change current edge
  if (treeedges[edge_n1n2].n1 == n2) {
    treeedges[edge_n1n2].n1 = new_node_id;
    treeedges[edge_n1n2].n1a = new_node.stackAlias;
  } else {
    treeedges[edge_n1n2].n2 = new_node_id;
    treeedges[edge_n1n2].n2a = new_node.stackAlias;
  }

  // change node neighbor
  for (int i = 0; i < treenodes[nbr].nbr_count; i++) {
    if (treenodes[nbr].nbr[i] == n2) {
      treenodes[nbr].nbr[i] = new_node_id;
    }
  }

  // change n1 node
  for (int i = 0; i < treenodes[n1].nbr_count; i++) {
    if (treenodes[n1].nbr[i] == n2) {
      treenodes[n1].nbr[i] = new_node_id;
    }
  }

  // config new edge
  new_edge.assigned = false;
  new_edge.len = 0;
  new_edge.n1 = new_node_id;
  new_edge.n1a = new_node.stackAlias;
  new_edge.n2 = n2;
  new_edge.n2a = treenodes[n2].stackAlias;
  new_edge.route.type = RouteType::MazeRoute;
  new_edge.route.routelen = 0;
  new_edge.route.grids.push_back({n2x, n2y});

  // config new node
  new_node.assigned = false;
  new_node.nbr_count = 3;
  new_node.nbr[0] = nbr;
  new_node.nbr[1] = n2;
  new_node.nbr[2] = n1;
  new_node.edge[0] = edge_n2_nbr;
  new_node.edge[1] = new_edge_id;
  new_node.edge[2] = edge_n1n2;

  treeedges.push_back(std::move(new_edge));
  treenodes.push_back(new_node);

  return new_node_id;
}

void FastRouteCore::setTreeNodesVariables(const int netID)
{
  // Number of nodes without redundancy in their x and y positions
  int numpoints = 0;

  const int num_terminals = sttrees_[netID].num_terminals;
  auto& treeedges = sttrees_[netID].edges;
  auto& treenodes = sttrees_[netID].nodes;

  // Setting the values needed for each TreeNode
  //
  // Coordinate deduplication: non-terminal nodes that share a grid (x,y)
  // position with an earlier node are aliased (stackAlias) to that earlier
  // node. The original implementation found the earliest matching node with an
  // O(numpoints) linear scan, making the whole loop O(numpoints^2). For large
  // multi-pin nets this dominates global routing runtime. We replace the scan
  // with a hash-map keyed by the packed (x,y) position, mapping to the dcor
  // index of the FIRST node inserted at that position. This yields identical
  // results (same first-match semantics, same xcor_/ycor_/dcor_ contents)
  // with O(1) average lookups.
  auto& coord_map = tree_node_coord_dedup_;
  coord_map.clear();
  for (int d = 0; d < sttrees_[netID].num_nodes(); d++) {
    treenodes[d].topL = -1;
    treenodes[d].botL = num_layers_;
    treenodes[d].assigned = false;
    treenodes[d].stackAlias = d;
    treenodes[d].conCNT = 0;
    treenodes[d].hID = BIG_INT;
    treenodes[d].lID = BIG_INT;
    treenodes[d].status = 0;

    // Pack the int16_t grid coordinates into a single unsigned 32-bit key.
    // Unsigned avoids undefined behavior from shifting into the sign bit.
    const uint32_t key
        = (static_cast<uint32_t>(static_cast<uint16_t>(treenodes[d].x)) << 16)
          | static_cast<uint32_t>(static_cast<uint16_t>(treenodes[d].y));

    if (d < num_terminals) {
      const int pin_idx = sttrees_[netID].node_to_pin_idx[d];
      treenodes[d].botL = nets_[netID]->getPinL()[pin_idx];
      treenodes[d].topL = nets_[netID]->getPinL()[pin_idx];
      treenodes[d].assigned = true;
      treenodes[d].status = 1;

      // Terminals are always appended (they are never aliased away), matching
      // the original behavior. Record only the first dcor per position so
      // later lookups resolve to the earliest insertion, as the linear scan
      // did.
      coord_map.try_emplace(key, d);
      xcor_[numpoints] = treenodes[d].x;
      ycor_[numpoints] = treenodes[d].y;
      dcor_[numpoints] = d;
      numpoints++;
    } else {
      const auto it = coord_map.find(key);
      if (it != coord_map.end()) {
        treenodes[d].stackAlias = it->second;
      } else {
        coord_map.emplace(key, d);
        xcor_[numpoints] = treenodes[d].x;
        ycor_[numpoints] = treenodes[d].y;
        dcor_[numpoints] = d;
        numpoints++;
      }
    }
  }  // loop nodes
  // Setting the values needed for TreeNodes and TreeEdges
  for (int k = 0; k < sttrees_[netID].num_edges(); k++) {
    TreeEdge& treeedge = treeedges[k];

    if (treeedge.len <= 0) {
      continue;
    }
    const int routeLen = treeedge.route.routelen;

    int n1 = treeedge.n1;
    int n2 = treeedge.n2;
    const std::vector<GPoint3D>& gridsLtmp = treeedge.route.grids;

    int n1a = treenodes[n1].stackAlias;

    int n2a = treenodes[n2].stackAlias;

    treeedge.n1a = n1a;
    treeedge.n2a = n2a;

    int connectionCNT = treenodes[n1a].conCNT;
    treenodes[n1a].heights[connectionCNT] = gridsLtmp[0].layer;
    treenodes[n1a].eID[connectionCNT] = k;
    treenodes[n1a].conCNT++;

    if (gridsLtmp[0].layer > treenodes[n1a].topL) {
      treenodes[n1a].hID = k;
      treenodes[n1a].topL = gridsLtmp[0].layer;
    }
    if (gridsLtmp[0].layer < treenodes[n1a].botL) {
      treenodes[n1a].lID = k;
      treenodes[n1a].botL = gridsLtmp[0].layer;
    }

    treenodes[n1a].assigned = true;

    connectionCNT = treenodes[n2a].conCNT;
    treenodes[n2a].heights[connectionCNT] = gridsLtmp[routeLen].layer;
    treenodes[n2a].eID[connectionCNT] = k;
    treenodes[n2a].conCNT++;
    if (gridsLtmp[routeLen].layer > treenodes[n2a].topL) {
      treenodes[n2a].hID = k;
      treenodes[n2a].topL = gridsLtmp[routeLen].layer;
    }
    if (gridsLtmp[routeLen].layer < treenodes[n2a].botL) {
      treenodes[n2a].lID = k;
      treenodes[n2a].botL = gridsLtmp[routeLen].layer;
    }

    treenodes[n2a].assigned = true;
  }  // loop edges
}

std::ostream& operator<<(std::ostream& os, const RouteType& type)
{
  switch (type) {
    case RouteType::NoRoute:
      return os << "NoRoute";
    case RouteType::LRoute:
      return os << "LRoute";
    case RouteType::ZRoute:
      return os << "ZRoute";
    case RouteType::MazeRoute:
      return os << "MazeRoute";
  };
  return os << "Bad RouteType";
}

}  // namespace grt
