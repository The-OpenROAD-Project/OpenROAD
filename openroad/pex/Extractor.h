// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026, The OpenROAD Authors

// Extraction of a routed block into ODB parasitics: the block's boxes read
// once, each signal net's resistor network and capacitance found in
// parallel into plain structs, and ODB written alone, in net order.

#pragma once

#include <map>
#include <string>
#include <tuple>
#include <utility>
#include <vector>

#include "fsv/BlockShapes.h"
#include "fsv/Stack.h"
#include "odb/geom.h"
#include "openroad/pex/Evaluator.h"
#include "openroad/pex/ExtractOptions.h"
#include "openroad/pex/Index.h"
#include "openroad/pex/Model.h"
#include "openroad/pex/Network.h"

namespace odb {
class dbBlock;
class dbNet;
}  // namespace odb

namespace utl {
class Logger;
}  // namespace utl

namespace pex {

// Where a box came from: the shape's source, and an id whose meaning the
// source sets: the dbWire shape id for kWire, the dbITerm id for
// kITermPin, the dbBTerm id for kBTermPin, and -1 otherwise.
struct BoxOrigin
{
  fsv::BlockShape::Source source;
  int id = -1;
};

// The conductor boxes of a block as extraction sees them: every net's
// shapes, then the obstructions trimmed clear of them as one grounded net.
struct BlockBoxes
{
  std::vector<odb::dbNet*> nets;  // by NetIndex
  NetIndex obstructions;          // the grounded net, after the last
  std::vector<EvalBox> boxes;
  std::vector<BoxOrigin> origins;  // per box
  // Each net's boxes are contiguous: net n owns [net_first[n],
  // net_first[n + 1]), its instance pins last. One entry per net plus one;
  // obstructions follow.
  std::vector<int> net_first;
  int trimmed = 0;  // obstructions a net cut
  int skipped = 0;  // shapes on layers neither conductor nor cut
  // The routing layers with shapes that the stack has no conductor for.
  std::vector<std::string> unknown_layers;

  // The ids of net `net`'s boxes that extraction measures, ascending: all
  // but its instance pins, whose capacitance the cells' timing models hold.
  // The pins stay context, and what couples to another net's pins goes to
  // ground.
  std::vector<int> netBoxes(NetIndex net) const;
  // Whether box `box` is an instance pin.
  bool pin(int box) const;
};

// Reads every shape of `block` onto the evaluator's layers by name; a cut
// layer's boxes are vias (layer -1). Boxes without area are dropped.
BlockBoxes readBlockBoxes(odb::dbBlock* block,
                          const fsv::Stack& stack,
                          const Evaluator& evaluator);

// The candidates of each box from an index of the block's boxes on
// conductor layers, through Evaluator::gather.
class BlockIndex
{
 public:
  // Reads the index for one thread, with the working space of its queries.
  class Reader : public Surroundings
  {
   public:
    explicit Reader(const BlockIndex& index) : index_(index) {}

    void overlapping(int layer,
                     const odb::Rect& rect,
                     std::vector<int>& out) override;
    void beside(int layer,
                const BesideQuery& query,
                std::vector<int>& out) override;
    void past(int layer,
              const PastQuery& query,
              std::vector<int>& out) override;

   private:
    // Appends the boxes of the index ids found to `out`.
    void give(std::vector<int>& out) const;

    const BlockIndex& index_;
    Index::Scratch scratch_;
    std::vector<int> ids_;
  };

  // Builds the index on `threads` threads, its layers held as `layout`
  // says.
  BlockIndex(const BlockBoxes& boxes,
             const Evaluator& evaluator,
             int threads,
             Index::Layout layout = Index::Layout::kByLayer);

  // Evaluator::Candidates for `box`.
  void candidates(int box, Reader& reader, std::vector<int>& out) const;

 private:
  const BlockBoxes& boxes_;
  const Evaluator& evaluator_;
  std::vector<int> indexed_;  // box by index id, ascending
  Index index_;
};

// A net's parasitics before they are written: ground capacitance on each
// node of its network and coupling by (own node, other net, other node),
// in fF.
// A coupling from a node of a net to node `other_node` of net `other`, in
// fF.
struct NetCoupling
{
  int node;
  NetIndex other;
  int other_node;
  double value;
};

struct NetParasitics
{
  Network network;
  std::vector<double> ground;
  // Ascending by (node, other, other_node), each once.
  std::vector<NetCoupling> couplings;
};

struct ExtractStats
{
  int nets = 0;  // extracted
  int boxes = 0;
  int trimmed = 0;
  int skipped = 0;
  std::vector<std::string> unknown_layers;  // as in BlockBoxes
  int loops = 0;           // resistors that would join a node to itself
  int unplaced = 0;        // pin and special-wire boxes on no node of their own
  int unreached = 0;       // pins of extracted nets on none of their wire
  int coupled_pairs = 0;   // net pairs kept as coupling capacitors
  int grounded_pairs = 0;  // net pairs below both thresholds
};

class Extractor
{
 public:
  Extractor(odb::dbBlock* block,
            const fsv::Stack& stack,
            const Model& model,
            utl::Logger* logger,
            const ExtractOptions& options = {});

  // Replaces the block's parasitics with one corner extracted from its
  // signal nets that have wires; other nets are neighbors only, and
  // coupling to them goes to ground. Results are identical for any number
  // of threads.
  ExtractStats extract();

  // After extract(): the boxes read and each extracted net's parasitics,
  // empty for a net not extracted.
  const BlockBoxes& boxes() const { return boxes_; }
  const std::vector<NetParasitics>& parasitics() const { return parasitics_; }

 private:
  // A coupling between net pair (low, high), from a node of each, in fF.
  struct PairCoupling
  {
    NetIndex low;
    NetIndex high;
    int low_node;
    int high_node;
    double value;
  };
  // Ascending by (low, high, low_node, high_node), each once.
  using Pairs = std::vector<PairCoupling>;

  // Throws std::invalid_argument naming the layers the nets in `work` have
  // boxes on that the model has no tables for.
  void checkModel(const std::vector<NetIndex>& work) const;
  // The pins of `net` that are not nodes of its network.
  static int unreachedPins(odb::dbNet* net, const Network& network);
  NetParasitics evaluateNet(NetIndex net,
                            const std::vector<Network>& networks,
                            const BlockIndex& index,
                            int& unplaced) const;
  // Averages each coupling seen from both nets, and grounds the net pairs
  // below the thresholds; returns the pairs kept.
  Pairs combine(ExtractStats& stats);
  // By lower net, the halves of the couplings the higher nets have to it.
  std::vector<Pairs> couplingsFromHigher() const;
  // Calls f with each node pair between net `own` and a higher net, in
  // ascending order, as the sum of the halves the two nets see. `high` is
  // couplingsFromHigher()'s for `own`, which is sorted; `from_low` is
  // working space.
  template <class F>
  void forPairs(NetIndex own, Pairs& high, Pairs& from_low, F&& f) const;
  // Keeps a net pair's node pairs, `group`, in `kept` when their sum
  // passes a threshold against the nets' `totals`, and otherwise grounds
  // them; clears the group.
  void keepOrGround(Pairs& group,
                    const std::vector<double>& totals,
                    Pairs& kept,
                    ExtractStats& stats);
  void commit(const Pairs& pairs) const;

  odb::dbBlock* block_;
  const fsv::Stack& stack_;
  const Model& model_;
  utl::Logger* logger_;
  const ExtractOptions options_;
  Evaluator evaluator_;
  BlockBoxes boxes_;
  std::vector<bool> extracted_;
  std::vector<NetParasitics> parasitics_;
};

}  // namespace pex
