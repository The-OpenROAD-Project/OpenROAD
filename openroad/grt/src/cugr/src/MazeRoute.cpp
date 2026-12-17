#include "MazeRoute.h"

#include <algorithm>
#include <limits>
#include <memory>
#include <utility>
#include <vector>

#include "Design.h"
#include "GRTree.h"
#include "GridGraph.h"
#include "Layers.h"
#include "PatternRoute.h"
#include "geo.h"
#include "robin_hood.h"
#include "utl/Logger.h"

namespace grt {

void SparseGraph::init(const GridGraphView<CostT>& wire_cost_view,
                       const SparseGrid& grid)
{
  // 0. Create pseudo pins
  const auto selected_access_points = grid_graph_->selectAccessPoints(net_);
  pseudo_pins_.clear();
  pseudo_pins_.reserve(selected_access_points.size());
  for (const auto& [point, layers] : selected_access_points) {
    pseudo_pins_.push_back({.point = point, .layers = layers});
  }
  // Sort for deterministic vertex index assignment across hash set orderings.
  std::ranges::stable_sort(pseudo_pins_,
                           [](const AccessPoint& a, const AccessPoint& b) {
                             if (a.point.x() != b.point.x()) {
                               return a.point.x() < b.point.x();
                             }
                             return a.point.y() < b.point.y();
                           });

  // 1. Collect additional routing grid lines
  auto& pxs = scratch_->pxs;
  auto& pys = scratch_->pys;
  pxs.clear();
  pys.clear();
  pxs.reserve(pseudo_pins_.size());
  pys.reserve(pseudo_pins_.size());
  for (const auto& pin : pseudo_pins_) {
    pxs.emplace_back(pin.point.x());
    pys.emplace_back(pin.point.y());
  }
  std::ranges::stable_sort(pxs);
  std::ranges::stable_sort(pys);

  const int x_size = grid_graph_->getSize(0);
  const int y_size = grid_graph_->getSize(1);
  auto& xs = scratch_->xs;
  auto& ys = scratch_->ys;
  xs.clear();
  ys.clear();
  xs.reserve(x_size / grid.interval.x() + pxs.size());
  ys.reserve(y_size / grid.interval.y() + pys.size());
  for (int i = 0, j = 0; true; i++) {
    const int x = i * grid.interval.x() + grid.offset.x();
    for (; std::cmp_less(j, pxs.size()) && pxs[j] <= x; j++) {
      if ((!xs.empty() && pxs[j] == xs.back()) || pxs[j] == x) {
        continue;
      }
      xs.emplace_back(pxs[j]);
    }
    if (x < x_size) {
      xs.emplace_back(x);
    } else {
      break;
    }
  }
  for (int i = 0, j = 0; true; i++) {
    const int y = i * grid.interval.y() + grid.offset.y();
    for (; std::cmp_less(j, pys.size()) && pys[j] <= y; j++) {
      if ((!ys.empty() && pys[j] == ys.back()) || pys[j] == y) {
        continue;
      }
      ys.emplace_back(pys[j]);
    }
    if (y < y_size) {
      ys.emplace_back(y);
    } else {
      break;
    }
  }

  nx_ = static_cast<int>(xs.size());
  ny_ = static_cast<int>(ys.size());
  plane_size_ = nx_ * ny_;
  wire_cost_view_ = &wire_cost_view;
  unit_via_cost_ = grid_graph_->getUnitViaCost();

  // 2. Map pseudo pin locations onto the sparse grid
  for (const int prev_local : scratch_->pin_locals) {
    scratch_->local_pin[prev_local] = -1;
  }
  scratch_->pin_locals.clear();
  if (std::cmp_less(scratch_->local_pin.size(), plane_size_)) {
    scratch_->local_pin.resize(plane_size_, -1);
  }

  pin_vertex_.resize(pseudo_pins_.size(), -1);
  for (int pin_index = 0; std::cmp_less(pin_index, pseudo_pins_.size());
       pin_index++) {
    const auto& pin = pseudo_pins_[pin_index];
    const int xi = static_cast<int>(std::ranges::lower_bound(xs, pin.point.x())
                                    - xs.begin());
    const int yi = static_cast<int>(std::ranges::lower_bound(ys, pin.point.y())
                                    - ys.begin());
    const int u = yi * nx_ + xi;
    scratch_->local_pin[u] = pin_index;
    scratch_->pin_locals.push_back(u);
    pin_vertex_[pin_index] = u;
  }
}

GRPoint SparseGraph::getPoint(const int vertex) const
{
  const int direction = (vertex >= plane_size_) ? 1 : 0;
  const int local = vertex - direction * plane_size_;
  const int yi = local / nx_;
  const int xi = local - yi * nx_;
  return GRPoint(direction, scratch_->xs[xi], scratch_->ys[yi]);
}

template <typename Func>
void SparseGraph::forEachNeighbor(const int vertex,
                                  const int prev_vertex,
                                  Func&& fn) const
{
  const int direction = (vertex >= plane_size_) ? 1 : 0;
  const int local = vertex - direction * plane_size_;
  const int yi = local / nx_;
  const int xi = local - yi * nx_;
  const auto& xs = scratch_->xs;
  const auto& ys = scratch_->ys;
  if (direction == MetalLayer::H) {
    if (xi + 1 < nx_) {
      const int next = vertex + 1;
      if (next != prev_vertex) {
        fn(next,
           wire_cost_view_->sum(PointT(xs[xi], ys[yi]),
                                PointT(xs[xi + 1], ys[yi])));
      }
    }
    if (xi > 0) {
      const int next = vertex - 1;
      if (next != prev_vertex) {
        fn(next,
           wire_cost_view_->sum(PointT(xs[xi - 1], ys[yi]),
                                PointT(xs[xi], ys[yi])));
      }
    }
  } else {
    if (yi + 1 < ny_) {
      const int next = vertex + nx_;
      if (next != prev_vertex) {
        fn(next,
           wire_cost_view_->sum(PointT(xs[xi], ys[yi]),
                                PointT(xs[xi], ys[yi + 1])));
      }
    }
    if (yi > 0) {
      const int next = vertex - nx_;
      if (next != prev_vertex) {
        fn(next,
           wire_cost_view_->sum(PointT(xs[xi], ys[yi - 1]),
                                PointT(xs[xi], ys[yi])));
      }
    }
  }
  const int other
      = direction == 0 ? vertex + plane_size_ : vertex - plane_size_;
  if (other != prev_vertex) {
    fn(other, scratch_->local_pin[local] >= 0 ? 0.0 : unit_via_cost_);
  }
}

MazeRoute::MazeRoute(GRNet* net,
                     const GridGraph* graph,
                     utl::Logger* logger,
                     MazeRouteScratch* scratch)
    : net_(net),
      owned_scratch_(scratch ? nullptr : std::make_unique<MazeRouteScratch>()),
      scratch_(scratch ? scratch : owned_scratch_.get()),
      graph_(net, graph, scratch_),
      logger_(logger)
{
}

void MazeRoute::run()
{
  const int num_vertices = graph_.getNumVertices();
  auto& min_costs = scratch_->min_costs;
  auto& min_cost_stamp = scratch_->min_cost_stamp;
  if (std::cmp_less(min_costs.size(), num_vertices)) {
    min_costs.resize(num_vertices);
    min_cost_stamp.resize(num_vertices, 0);
  }
  if (scratch_->current_stamp == std::numeric_limits<int>::max()) {
    std::ranges::fill(min_cost_stamp, 0);
    scratch_->current_stamp = 0;
  }
  const int stamp = ++scratch_->current_stamp;

  auto get_min_cost = [&](const int vertex) -> CostT {
    return min_cost_stamp[vertex] == stamp ? min_costs[vertex]
                                           : std::numeric_limits<CostT>::max();
  };

  auto& arena = scratch_->arena;
  auto& heap = scratch_->heap;
  arena.clear();
  heap.clear();

  // Break ties by vertex index so heap order is deterministic across STL
  // implementations.
  auto compare_entry = [](const MazeRouteScratch::HeapEntry& lhs,
                          const MazeRouteScratch::HeapEntry& rhs) {
    if (lhs.cost != rhs.cost) {
      return lhs.cost > rhs.cost;
    }
    return lhs.vertex > rhs.vertex;
  };

  auto push_solution = [&](const CostT cost, const int vertex, const int prev) {
    const int node_idx = static_cast<int>(arena.size());
    arena.push_back({.cost = cost, .vertex = vertex, .prev = prev});
    heap.push_back({.cost = cost, .vertex = vertex, .node_idx = node_idx});
    std::ranges::push_heap(heap, compare_entry);
    if (min_cost_stamp[vertex] != stamp || cost < min_costs[vertex]) {
      min_cost_stamp[vertex] = stamp;
      min_costs[vertex] = cost;
    }
  };

  solution_indices_.clear();
  solution_indices_.reserve(net_->getNumPins());

  std::vector<bool> visited(net_->getNumPins(), false);
  const int start_pin_index = 0;
  visited[start_pin_index] = true;
  int num_detached = graph_.getNumPseudoPins() - 1;
  push_solution(0, graph_.getPinVertex(start_pin_index), -1);

  while (num_detached > 0) {
    int found_idx = -1;
    int found_pin_index = 0;
    while (!heap.empty()) {
      std::ranges::pop_heap(heap, compare_entry);
      const auto top = heap.back();
      heap.pop_back();
      found_pin_index = graph_.getVertexPin(top.vertex);
      if (found_pin_index != -1 && !visited[found_pin_index]) {
        found_idx = top.node_idx;
        break;
      }
      // Pruning
      if (top.cost > get_min_cost(top.vertex)) {
        continue;
      }
      const int prev_idx = arena[top.node_idx].prev;
      const int prev_vertex = prev_idx >= 0 ? arena[prev_idx].vertex : -1;
      graph_.forEachNeighbor(top.vertex,
                             prev_vertex,
                             [&](const int next_vertex, const CostT edge_cost) {
                               const CostT next_cost = top.cost + edge_cost;
                               if (next_cost < get_min_cost(next_vertex)) {
                                 push_solution(
                                     next_cost, next_vertex, top.node_idx);
                               }
                             });
    }

    solution_indices_.emplace_back(found_idx);
    if (found_pin_index == -1) {
      logger_->error(utl::GRT,
                     282,
                     "Failed to find connected pin on net {}.",
                     net_->getName());
    }
    visited[found_pin_index] = true;
    num_detached -= 1;

    // Update the cost of the vertices on the path
    int temp = found_idx;
    while (temp >= 0 && arena[temp].cost != 0) {
      const int vertex = arena[temp].vertex;
      const int prev = arena[temp].prev;
      push_solution(0, vertex, prev);
      temp = prev;
    }
  }

  if (num_detached != 0) {
    logger_->error(utl::GRT, 275, "Failed to connect all pins.");
  }
}

std::shared_ptr<SteinerTreeNode> MazeRoute::getSteinerTree() const
{
  std::shared_ptr<SteinerTreeNode> tree = nullptr;
  if (graph_.getNumPseudoPins() == 1) {
    const auto& pseudo_pin = graph_.getPseudoPin(0);
    tree = std::make_shared<SteinerTreeNode>(pseudo_pin.point,
                                             pseudo_pin.layers);
    return tree;
  }

  const auto& arena = scratch_->arena;
  robin_hood::unordered_map<int, std::shared_ptr<SteinerTreeNode>> created;
  for (const int sol_idx : solution_indices_) {
    int temp = sol_idx;
    std::shared_ptr<SteinerTreeNode> last_node = nullptr;
    while (temp >= 0) {
      const SolutionNode& sol = arena[temp];
      auto it = created.find(sol.vertex);
      if (it == created.end()) {
        const PointT point = graph_.getPoint(sol.vertex);
        auto node = std::make_shared<SteinerTreeNode>(point);
        created.emplace(sol.vertex, node);
        if (last_node) {
          node->addChild(last_node);
        }
        if (sol.prev < 0) {
          tree = node;
        }
        if (!last_node || sol.prev < 0) {
          // Both the start and the end of the path should contain pins
          const int pin_index = graph_.getVertexPin(sol.vertex);
          if (pin_index == -1) {
            logger_->error(utl::GRT,
                           284,
                           "Pin index not found for vertex {} on net {}.",
                           sol.vertex,
                           net_->getName());
          }
          node->setFixedLayers(graph_.getPseudoPin(pin_index).layers);
        }
        last_node = std::move(node);
        temp = sol.prev;
      } else {
        if (last_node) {
          it->second->addChild(last_node);
        }
        break;
      }
    }
  }

  if (tree == nullptr) {
    logger_->error(utl::GRT,
                   285,
                   "Steiner tree construction failed for net {}.",
                   net_->getName());
  }

  // Remove redundant tree nodes
  SteinerTreeNode::preorder(
      tree, [&](const std::shared_ptr<SteinerTreeNode>& node) {
        for (int child_index = 0; child_index < node->getNumChildren();
             child_index++) {
          const std::shared_ptr<SteinerTreeNode> child
              = node->getChildren()[child_index];
          if (node->x() == child->x() && node->y() == child->y()) {
            for (const auto& gradchild : child->getChildren()) {
              node->addChild(gradchild);
            }
            if (child->getFixedLayers().isValid()) {
              // Access-point selection already combines colocated pin
              // layers. Only one node here can carry fixed layers.
              if (node->getFixedLayers().isValid()) {
                logger_->error(
                    utl::GRT,
                    312,
                    "Colocated maze-tree nodes both have fixed layers "
                    "on net {} at grid point ({}, {}).",
                    net_->getName(),
                    node->x(),
                    node->y());
              }
              node->setFixedLayers(child->getFixedLayers());
            }
            node->removeChild(child_index);
            child_index -= 1;
          }
        }
      });

  // Remove intermediate tree nodes
  SteinerTreeNode::preorder(
      tree, [&](const std::shared_ptr<SteinerTreeNode>& node) {
        for (std::shared_ptr<SteinerTreeNode>& child : node->getChildren()) {
          const int direction
              = (node->y() == child->y() ? MetalLayer::H : MetalLayer::V);
          std::shared_ptr<SteinerTreeNode> temp = child;
          while (!temp->getFixedLayers().isValid()
                 && temp->getNumChildren() == 1
                 && (*temp)[1 - direction]
                        == (*(temp->getChildren()[0]))[1 - direction]) {
            temp = temp->getChildren()[0];
          }
          child = std::move(temp);
        }
      });

  // Check duplicate tree nodes
  SteinerTreeNode::preorder(
      tree, [&](const std::shared_ptr<SteinerTreeNode>& node) {
        for (const auto& child : node->getChildren()) {
          if (node->x() == child->x() && node->y() == child->y()) {
            logger_->error(utl::GRT, 276, "Duplicated tree nodes encountered.");
          }
        }
      });
  return tree;
}

}  // namespace grt
