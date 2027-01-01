// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2022-2025, The OpenROAD Authors

#include "stt/pd.h"

#include <algorithm>
#include <cstddef>
#include <cstdlib>
#include <vector>

#include "boost/container/small_vector.hpp"
#include "neighbors.h"
#include "odb/geom.h"
#include "stt/SteinerTreeBuilder.h"
#include "utl/Logger.h"

namespace pdr {

using boost::container::small_vector;
using odb::Point;
using std::vector;
using stt::Tree;
using utl::Logger;

namespace {

constexpr int kUnvisited = -1;
constexpr int kVisited = -2;

// Compact flat undirected graph with intrusive doubly-linked incidence lists
// backed by stack-resident small_vectors for typical net sizes.
struct FlatGraph
{
  struct Node
  {
    Point pt;
    int first_out = -1;
  };
  // Edge e is stored as twin directed arcs: 2*e (v -> u, target=u, in v's
  // incidence list) and 2*e + 1 (u -> v, target=v, in u's incidence list).
  struct Arc
  {
    int target;
    int prev_out;
    int next_out;
  };

  small_vector<Node, kInlineNodes> nodes;
  small_vector<Arc, kInlineNodes * 2> arcs;

  int numNodes() const { return static_cast<int>(nodes.size()); }
  static int edgeOf(const int arc) { return arc / 2; }

  int addNode(const Point pt)
  {
    const int id = numNodes();
    nodes.push_back({.pt = pt, .first_out = -1});
    return id;
  }

  void addEdge(const int u, const int v)
  {
    const int first_arc = static_cast<int>(arcs.size());
    const int second_arc = first_arc + 1;
    arcs.push_back(
        {.target = u, .prev_out = -1, .next_out = nodes[v].first_out});
    arcs.push_back(
        {.target = v, .prev_out = -1, .next_out = nodes[u].first_out});
    if (nodes[v].first_out != -1) {
      arcs[nodes[v].first_out].prev_out = first_arc;
    }
    nodes[v].first_out = first_arc;
    if (nodes[u].first_out != -1) {
      arcs[nodes[u].first_out].prev_out = second_arc;
    }
    nodes[u].first_out = second_arc;
  }

  int oppositeNode(const int node, const int edge) const
  {
    const std::size_t base = static_cast<std::size_t>(edge) * 2;
    const int u_node = arcs[base].target;
    return u_node == node ? arcs[base + 1].target : u_node;
  }

  // Replace endpoint `old_node` of `edge` with `new_node`, moving the outgoing
  // arc to the head of `new_node`'s incidence list.
  void replaceEndpoint(const int edge, const int old_node, const int new_node)
  {
    const int u_arc = edge * 2 + 1;
    const int v_arc = edge * 2;
    const int arc = (arcs[v_arc].target == old_node) ? u_arc : v_arc;
    const int twin = (arc == u_arc) ? v_arc : u_arc;
    const int next = arcs[arc].next_out;
    const int prev = arcs[arc].prev_out;
    if (next != -1) {
      arcs[next].prev_out = prev;
    }
    if (prev != -1) {
      arcs[prev].next_out = next;
    } else {
      nodes[arcs[twin].target].first_out = next;
    }
    if (nodes[new_node].first_out != -1) {
      arcs[nodes[new_node].first_out].prev_out = arc;
    }
    arcs[twin].target = new_node;
    arcs[arc].prev_out = -1;
    arcs[arc].next_out = nodes[new_node].first_out;
    nodes[new_node].first_out = arc;
  }
};

// Stack-backed indexed binary max-heap (keyed by Entry::node).
template <typename Entry, typename LessCmp>
class IndexedHeap
{
 public:
  explicit IndexedHeap(const int initial_node_cap)
      : pos_(initial_node_cap, kUnvisited)
  {
  }

  bool empty() const { return heap_.empty(); }
  const Entry& top() const { return heap_[0]; }

  int posOf(const int node) const { return pos_[node]; }
  Entry& entryAt(const int idx) { return heap_[idx]; }

  void push(const Entry& entry)
  {
    ensureNode(entry.node);
    const int idx = static_cast<int>(heap_.size());
    heap_.push_back(entry);
    siftUp(idx, entry);
  }

  void pop(const int popped_state = kUnvisited)
  {
    pos_[heap_[0].node] = popped_state;
    const Entry last = heap_.back();
    heap_.pop_back();
    if (!heap_.empty()) {
      siftDown(0, last);
    }
  }

  void increaseAt(const int idx)
  {
    const Entry entry = heap_[idx];
    siftUp(idx, entry);
  }

  void update(const Entry& entry)
  {
    const int idx = pos_[entry.node];
    if (siftUp(idx, entry) == idx) {
      siftDown(idx, entry);
    }
  }

 private:
  void ensureNode(const int node)
  {
    const int pos_size = static_cast<int>(pos_.size());
    if (node >= pos_size) {
      pos_.resize(std::max(node + 1, pos_size * 2), kUnvisited);
    }
  }

  int siftUp(int idx, const Entry& val)
  {
    Entry* const heap_data = heap_.data();
    int* const pos_data = pos_.data();
    while (idx > 0) {
      const int parent = (idx - 1) / 2;
      if (!cmp_(heap_data[parent], val)) {
        break;
      }
      heap_data[idx] = heap_data[parent];
      pos_data[heap_data[idx].node] = idx;
      idx = parent;
    }
    heap_data[idx] = val;
    pos_data[val.node] = idx;
    return idx;
  }

  void siftDown(int idx, const Entry& val)
  {
    Entry* const heap_data = heap_.data();
    int* const pos_data = pos_.data();
    const int count = static_cast<int>(heap_.size());
    while (true) {
      int child = idx * 2 + 1;
      if (child >= count) {
        break;
      }
      const int right = child + 1;
      if (right < count && cmp_(heap_data[child], heap_data[right])) {
        child = right;
      }
      // Swap on equal keys (break only when child < val) for deterministic
      // tie-breaking when candidates have identical gain and steiner point.
      if (cmp_(heap_data[child], val)) {
        break;
      }
      heap_data[idx] = heap_data[child];
      pos_data[heap_data[idx].node] = idx;
      idx = child;
    }
    heap_data[idx] = val;
    pos_data[val.node] = idx;
  }

  small_vector<Entry, kInlineNodes> heap_;
  small_vector<int, kInlineNodes> pos_;
  LessCmp cmp_{};
};

/////////// Minimum Spanning Tree per PD costing

// A potential edge in the minimum spanning tree (MST).  These are stored
// in the heap during the PD search.
struct SearchEdge
{
  float weight;     // the heap key holding the PD cost of this edge
  int path_length;  // distance from the driver to node
  int parent;       // may be updated during the search (-1 = root)
  int node;
};

// Reversed comparator so IndexedHeap (a max-heap) acts as a min-heap.
struct CmpEdge
{
  bool operator()(const SearchEdge& lhs, const SearchEdge& rhs) const
  {
    if (lhs.weight != rhs.weight) {
      return lhs.weight > rhs.weight;
    }
    if (lhs.parent != rhs.parent) {
      return lhs.parent > rhs.parent;
    }
    return lhs.node > rhs.node;
  }
};

void buildSpanningTree(const int driver_node,
                       const float alpha,
                       const FlatNeighbors& nn,
                       FlatGraph& graph)
{
  const int num_nodes = graph.numNodes();
  int num_visited = 0;

  // heap.posOf(node): kUnvisited = unseen, kVisited = in tree, >= 0 = in heap.
  IndexedHeap<SearchEdge, CmpEdge> heap(num_nodes);
  heap.push({
      .weight = 0.0f,
      .path_length = 0,
      .parent = -1,
      .node = driver_node,
  });

  const int* const nn_offsets = nn.offsets.data();
  const int* const nn_adj = nn.adj.data();

  while (!heap.empty()) {
    const SearchEdge edge = heap.top();
    heap.pop(kVisited);

    ++num_visited;
    if (edge.parent != -1) {  // skip root node
      graph.addEdge(edge.parent, edge.node);
    }

    if (num_visited == num_nodes) {
      break;  // all nodes are in the graph so we are done
    }

    const Point& node_pt = graph.nodes[edge.node].pt;
    const float alpha_path = alpha * edge.path_length;
    const int nb_begin = nn_offsets[edge.node];
    const int nb_end = nn_offsets[edge.node + 1];
    for (int ni = nb_begin; ni < nb_end; ++ni) {
      const int neighbor = nn_adj[ni];
      const int heap_pos = heap.posOf(neighbor);
      if (heap_pos == kVisited) {
        continue;  // already in the graph
      }

      const int edge_length
          = Point::manhattanDistance(graph.nodes[neighbor].pt, node_pt);
      const int neighbor_path_length = edge_length + edge.path_length;
      const float neighbor_weight = edge_length + alpha_path;

      if (heap_pos == kUnvisited) {
        heap.push({
            .weight = neighbor_weight,
            .path_length = neighbor_path_length,
            .parent = edge.node,
            .node = neighbor,
        });
      } else {
        SearchEdge& entry = heap.entryAt(heap_pos);
        if (neighbor_weight <= entry.weight) {
          entry.weight = neighbor_weight;
          entry.path_length = neighbor_path_length;
          entry.parent = edge.node;
          heap.increaseAt(heap_pos);
        }
      }
    }
  }
}

/////////// Steinerize the Spanning Tree

// A possible Steiner node
struct CandidateSteiner
{
  int gain;  // wire length improvement by adding this node
  int node;
  int edge1;
  int edge2;
  Point steiner_point;
};

struct CmpCandidate
{
  bool operator()(const CandidateSteiner& lhs,
                  const CandidateSteiner& rhs) const
  {
    // Gain is key, the steiner_point is just an arbitrary tie breaker.
    if (lhs.gain != rhs.gain) {
      return lhs.gain < rhs.gain;
    }
    if (lhs.steiner_point.getX() != rhs.steiner_point.getX()) {
      return lhs.steiner_point.getX() < rhs.steiner_point.getX();
    }
    return lhs.steiner_point.getY() < rhs.steiner_point.getY();
  }
};

// Compute the best pair of edges connected to a node that can be
// improved by adding a Steiner node.
CandidateSteiner best_steiner_for_node(const FlatGraph& graph, const int node)
{
  const Point pt_node = graph.nodes[node].pt;
  const int node_x = pt_node.getX();
  const int node_y = pt_node.getY();

  CandidateSteiner best{
      .gain = 0,
      .node = node,
      .edge1 = -1,
      .edge2 = -1,
      .steiner_point = {},
  };

  // Loop through all edge pairs.  N^2 but N is small.
  for (int arc_a = graph.nodes[node].first_out; arc_a != -1;
       arc_a = graph.arcs[arc_a].next_out) {
    const Point pt_a = graph.nodes[graph.arcs[arc_a].target].pt;
    const int xa = pt_a.getX();
    const int ya = pt_a.getY();
    for (int arc_b = graph.arcs[arc_a].next_out; arc_b != -1;
         arc_b = graph.arcs[arc_b].next_out) {
      const Point pt_b = graph.nodes[graph.arcs[arc_b].target].pt;
      const int xb = pt_b.getX();
      const int yb = pt_b.getY();
      const auto [min_x, max_x] = std::minmax(xa, xb);
      const auto [min_y, max_y] = std::minmax(ya, yb);
      const Point steiner_pt(std::clamp(node_x, min_x, max_x),
                             std::clamp(node_y, min_y, max_y));

      const int gain = Point::manhattanDistance(steiner_pt, pt_node);
      if (gain > best.gain) {
        best = {
            .gain = gain,
            .node = node,
            .edge1 = FlatGraph::edgeOf(arc_a),
            .edge2 = FlatGraph::edgeOf(arc_b),
            .steiner_point = steiner_pt,
        };
      }
    }
  }
  return best;
}

// Steinerize by looking at all adjacent edge pairs and finding the one
// with maximum improvement by adding a Steiner point.  Repeat until
// no further improvement can be found.  This idea comes from footnote
// 1 in "Prim-Dijkstra tradeoffs for improved performance-driven
// routing tree design".
void steinerize(FlatGraph& graph)
{
  const int initial_nodes = graph.numNodes();
  IndexedHeap<CandidateSteiner, CmpCandidate> heap(initial_nodes * 2);

  // Push nodes in descending ID order for deterministic equal-gain tie
  // breaking.
  for (int node = initial_nodes - 1; node >= 0; --node) {
    heap.push(best_steiner_for_node(graph, node));
  }

  while (!heap.empty()) {
    const CandidateSteiner best = heap.top();
    heap.pop();

    if (best.gain == 0) {
      break;
    }

    const int opp1 = graph.oppositeNode(best.node, best.edge1);
    const int opp2 = graph.oppositeNode(best.node, best.edge2);

    bool new_node = false;
    int steiner_node = -1;
    if (best.steiner_point == graph.nodes[opp1].pt) {
      steiner_node = opp1;
    } else if (best.steiner_point == graph.nodes[opp2].pt) {
      steiner_node = opp2;
    } else {
      steiner_node = graph.addNode(best.steiner_point);
      new_node = true;
    }

    if (steiner_node != opp1) {
      graph.replaceEndpoint(best.edge1, best.node, steiner_node);
    }

    if (steiner_node != opp2) {
      graph.replaceEndpoint(best.edge2, best.node, steiner_node);
    }

    if (new_node) {
      graph.addEdge(steiner_node, best.node);
      heap.push(best_steiner_for_node(graph, steiner_node));
    }

    heap.push(best_steiner_for_node(graph, best.node));
    heap.update(best_steiner_for_node(graph, opp1));
    heap.update(best_steiner_for_node(graph, opp2));
  }
}

/////////// Convert to Flute-style Tree

// Flute only returns nodes with maximum degee of three.  grt assumes
// this property so we enfoce it here.  Any degree four node is split
// into two nodes with a zero length edge between them.  A very high
// degree node could be split more than once.
void splitDegree4Nodes(FlatGraph& graph)
{
  const int initial_nodes = graph.numNodes();
  small_vector<int, kInlineNodes> to_process;
  to_process.reserve(initial_nodes);
  // Process nodes in descending ID order for deterministic splitting.
  for (int node = initial_nodes - 1; node >= 0; --node) {
    to_process.push_back(node);
  }

  for (std::size_t head = 0; head < to_process.size(); ++head) {
    const int node = to_process[head];
    int edge_cnt = 0;
    for (int arc = graph.nodes[node].first_out; arc != -1;
         arc = graph.arcs[arc].next_out) {
      ++edge_cnt;
    }
    if (edge_cnt <= 3) {
      continue;
    }

    const int new_node = graph.addNode(graph.nodes[node].pt);

    edge_cnt = 0;
    int arc = graph.nodes[node].first_out;
    while (arc != -1) {
      const int next_arc = graph.arcs[arc].next_out;
      if (++edge_cnt >= 3) {
        graph.replaceEndpoint(FlatGraph::edgeOf(arc), node, new_node);
      }
      arc = next_arc;
    }
    graph.addEdge(node, new_node);
    to_process.push_back(new_node);
  }
}

void makeTreeRecursive(const FlatGraph& graph,
                       const int node,
                       const int parent,
                       Tree& tree)
{
  const Point& parent_pt = graph.nodes[parent].pt;
  const Point& pt = graph.nodes[node].pt;
  const int x = pt.getX();
  const int y = pt.getY();
  tree.branch[node] = {.x = x, .y = y, .n = parent};
  tree.length
      += std::abs(x - parent_pt.getX()) + std::abs(y - parent_pt.getY());

  for (int arc = graph.nodes[node].first_out; arc != -1;
       arc = graph.arcs[arc].next_out) {
    const int child_node = graph.arcs[arc].target;
    if (child_node != parent) {
      makeTreeRecursive(graph, child_node, node, tree);
    }
  }
}

Tree makeTree(const FlatGraph& graph,
              const int num_terminals,
              const int driver_node)
{
  Tree tree;
  tree.deg = num_terminals;
  tree.length = 0;
  // Flute-style needs a self edge on the driver node
  tree.branch.resize(graph.numNodes());

  makeTreeRecursive(graph, driver_node, driver_node, tree);

  return tree;
}

}  // namespace

/////////// Entry Point

Tree primDijkstra(const vector<int>& x,
                  const vector<int>& y,
                  const int driver_index,
                  const float alpha,
                  Logger* logger)
{
  if (x.size() != y.size()) {
    logger->error(
        utl::STT, 8, "x size ({}) != y size ({})", x.size(), y.size());
  }

  if (x.empty()) {
    logger->error(utl::STT, 9, "Invalid request for an empty Steiner tree.");
  }

  const int num_terminals = static_cast<int>(x.size());
  if (driver_index < 0 || driver_index >= num_terminals) {
    logger->error(utl::STT,
                  10,
                  "Invalid driver index {} for {} terminals.",
                  driver_index,
                  num_terminals);
  }

  if (num_terminals == 1) {
    return {
        .deg = 1,
        .length = 0,
        .branch = {{.x = x[0], .y = y[0], .n = 0}},
    };
  }
  if (num_terminals == 2) {
    Tree tree;
    tree.deg = 2;
    tree.length = Point::manhattanDistance({x[0], y[0]}, {x[1], y[1]});
    tree.branch.resize(2);
    const int other = 1 - driver_index;
    tree.branch[driver_index]
        = {.x = x[driver_index], .y = y[driver_index], .n = driver_index};
    tree.branch[other] = {.x = x[other], .y = y[other], .n = driver_index};
    return tree;
  }

  FlatGraph graph;
  graph.nodes.reserve(num_terminals);
  {
    small_vector<Point, kInlineNodes> pts;
    pts.reserve(num_terminals);
    for (int i = 0; i < num_terminals; ++i) {
      const Point pt(x[i], y[i]);
      pts.push_back(pt);
      graph.addNode(pt);
    }

    FlatNeighbors nn;
    getNearestNeighborsFlat(pts, nn);
    buildSpanningTree(driver_index, alpha, nn, graph);
  }

  steinerize(graph);

  splitDegree4Nodes(graph);

  return makeTree(graph, num_terminals, driver_index);
}

}  // namespace pdr
