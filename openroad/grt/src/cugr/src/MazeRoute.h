#pragma once
#include <memory>
#include <utility>
#include <vector>

#include "CUGR.h"
#include "Design.h"
#include "GRNet.h"
#include "GRTree.h"
#include "GridGraph.h"
#include "PatternRoute.h"
#include "geo.h"
#include "robin_hood.h"

namespace grt {

struct SparseGrid
{
  SparseGrid(int x_interval, int y_interval, int x_offset, int y_offset)
      : interval(x_interval, y_interval), offset(x_offset, y_offset)
  {
  }

  void step()
  {
    offset = {(offset.x() + 1) % interval.x(), (offset.y() + 1) % interval.y()};
  }

  void reset(int x_interval, int y_interval)
  {
    interval = {x_interval, y_interval};
    step();
  }

  PointT interval;
  PointT offset;
};

// Flat search-tree node stored in MazeRouteScratch::arena.
struct SolutionNode
{
  CostT cost = 0;
  int vertex = -1;
  int prev = -1;
};

// Reusable buffers across nets in a maze pass to avoid per-net allocations.
struct MazeRouteScratch
{
  // Priority-queue entry ordered by (cost, vertex) to match exact tie-breaking.
  struct HeapEntry
  {
    CostT cost;
    int vertex;
    int node_idx;
  };

  // Sorted sparse grid coordinates and temporary per-net pin coordinates.
  std::vector<int> xs;
  std::vector<int> ys;
  std::vector<int> pxs;
  std::vector<int> pys;
  // Maps yi * nx + xi to a pseudo-pin index, or -1 when empty. Tracks occupied
  // indices so clearing before the next net takes O(|pins|) time.
  std::vector<int> local_pin;
  std::vector<int> pin_locals;
  // Generation-stamped per-vertex Dijkstra best cost.
  std::vector<CostT> min_costs;
  std::vector<int> min_cost_stamp;
  int current_stamp = 0;
  // Flat Dijkstra solution arena and binary min-heap storage.
  std::vector<SolutionNode> arena;
  std::vector<HeapEntry> heap;
};

class SparseGraph
{
 public:
  SparseGraph(GRNet* net, const GridGraph* graph, MazeRouteScratch* scratch)
      : net_(net), grid_graph_(graph), scratch_(scratch)
  {
  }

  void init(const GridGraphView<CostT>& wire_cost_view, const SparseGrid& grid);
  int getNumVertices() const { return 2 * plane_size_; }
  int getNumPseudoPins() const { return static_cast<int>(pseudo_pins_.size()); }
  AccessPoint getPseudoPin(int pin_index) const
  {
    return pseudo_pins_[pin_index];
  }

  int getPinVertex(const int pin_index) const { return pin_vertex_[pin_index]; }
  int getVertexPin(const int vertex) const
  {
    return vertex < plane_size_ ? scratch_->local_pin[vertex] : -1;
  }

  GRPoint getPoint(int vertex) const;

  // Evaluates the 3 incident edges of `vertex` lazily, skipping `prev_vertex`.
  template <typename Func>
  void forEachNeighbor(int vertex, int prev_vertex, Func&& fn) const;

 private:
  GRNet* net_;
  const GridGraph* grid_graph_;
  MazeRouteScratch* scratch_;

  std::vector<AccessPoint> pseudo_pins_;
  std::vector<int> pin_vertex_;

  const GridGraphView<CostT>* wire_cost_view_ = nullptr;
  CostT unit_via_cost_ = 0;
  int nx_ = 0;
  int ny_ = 0;
  int plane_size_ = 0;
};

class MazeRoute
{
 public:
  MazeRoute(GRNet* net,
            const GridGraph* graph,
            utl::Logger* logger,
            MazeRouteScratch* scratch = nullptr);

  void run();
  void constructSparsifiedGraph(const GridGraphView<CostT>& wire_cost_view,
                                const SparseGrid& grid)
  {
    graph_.init(wire_cost_view, grid);
  }
  std::shared_ptr<SteinerTreeNode> getSteinerTree() const;

 private:
  const GRNet* net_;
  std::unique_ptr<MazeRouteScratch> owned_scratch_;
  MazeRouteScratch* scratch_;
  SparseGraph graph_;
  utl::Logger* logger_;

  std::vector<int> solution_indices_;
};

}  // namespace grt
