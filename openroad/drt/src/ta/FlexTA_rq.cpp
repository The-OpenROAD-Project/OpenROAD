// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2019-2025, The OpenROAD Authors

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <iostream>
#include <memory>
#include <utility>
#include <vector>

#include "boost/container/flat_map.hpp"
#include "db/obj/frBlockObject.h"
#include "db/taObj/taFig.h"
#include "db/taObj/taPin.h"
#include "db/taObj/taShape.h"
#include "db/taObj/taVia.h"
#include "db/tech/frConstraint.h"
#include "frBaseTypes.h"
#include "frDesign.h"
#include "odb/dbTypes.h"
#include "odb/geom.h"
#include "ta/FlexTA.h"

namespace drt {

namespace {

// Panel shapes and cost boxes lie on one track in the preferred direction
// (yMin == yMax on horizontal panels, xMin == xMax on vertical panels).
// Indexing by track and 1D bin avoids 2D R-tree overhead and keeps exact 2D
// intersection semantics, even for non-default rule (NDR) queries across
// multiple tracks. Off-track or off-panel entries go to off_track_, and
// non-degenerate 2D rectangles go to rect_overflow_.
template <typename Payload>
class TrackLayerIndex
{
 public:
  struct Entry
  {
    frCoord lo;
    frCoord hi;
    Payload payload;
  };
  struct OverflowEntry
  {
    odb::Rect box;
    Payload payload;
  };

  static constexpr int kMaxBinSpan = 8;

  void init(bool is_h,
            const std::vector<frCoord>* track_locs,
            frCoord origin,
            int64_t bin_width,
            int num_bins)
  {
    is_h_ = is_h;
    track_locs_ = track_locs;
    origin_ = origin;
    bin_width_ = std::max<int64_t>(1, bin_width);
    num_bins_ = std::max(1, num_bins);
    uniform_ = false;
    first_track_ = 0;
    track_step_ = 0;
    const size_t n = track_locs_ != nullptr ? track_locs_->size() : 0;
    if (n >= 2) {
      const int64_t step = static_cast<int64_t>((*track_locs_)[1])
                           - static_cast<int64_t>((*track_locs_)[0]);
      if (step > 0) {
        bool ok = true;
        for (size_t i = 2; i < n; ++i) {
          if (static_cast<int64_t>((*track_locs_)[i])
                  - static_cast<int64_t>((*track_locs_)[i - 1])
              != step) {
            ok = false;
            break;
          }
        }
        if (ok) {
          uniform_ = true;
          first_track_ = (*track_locs_)[0];
          track_step_ = step;
        }
      }
    }
    tracks_.clear();
    tracks_.resize(n);
    off_track_.clear();
    rect_overflow_.clear();
  }

  void insert(const odb::Rect& box, const Payload& payload)
  {
    const frCoord perp_lo = is_h_ ? box.yMin() : box.xMin();
    const frCoord perp_hi = is_h_ ? box.yMax() : box.xMax();
    if (perp_lo == perp_hi) {
      const frCoord lo = is_h_ ? box.xMin() : box.yMin();
      const frCoord hi = is_h_ ? box.xMax() : box.yMax();
      const int t = findTrackIdx(perp_lo);
      if (t >= 0) {
        TrackData& td = tracks_[t];
        const int b0 = binIdx(lo);
        const int b1 = binIdx(hi);
        if (b1 - b0 > kMaxBinSpan) {
          td.long_entries.push_back({lo, hi, payload});
        } else {
          if (td.bins.empty()) {
            td.bins.resize(num_bins_);
          }
          for (int b = b0; b <= b1; ++b) {
            td.bins[b].push_back({lo, hi, payload});
          }
        }
        return;
      }
      off_track_[perp_lo].push_back({lo, hi, payload});
      return;
    }
    rect_overflow_.push_back({box, payload});
  }

  void remove(const odb::Rect& box, const Payload& payload)
  {
    const frCoord perp_lo = is_h_ ? box.yMin() : box.xMin();
    const frCoord perp_hi = is_h_ ? box.yMax() : box.xMax();
    if (perp_lo == perp_hi) {
      const frCoord lo = is_h_ ? box.xMin() : box.yMin();
      const frCoord hi = is_h_ ? box.xMax() : box.yMax();
      const int t = findTrackIdx(perp_lo);
      if (t >= 0) {
        TrackData& td = tracks_[t];
        const int b0 = binIdx(lo);
        const int b1 = binIdx(hi);
        if (b1 - b0 > kMaxBinSpan) {
          eraseFirst(td.long_entries, lo, hi, payload);
        } else if (!td.bins.empty()) {
          for (int b = b0; b <= b1; ++b) {
            eraseFirst(td.bins[b], lo, hi, payload);
          }
        }
        return;
      }
      auto it = off_track_.find(perp_lo);
      if (it != off_track_.end()) {
        eraseFirst(it->second, lo, hi, payload);
      }
      return;
    }
    for (size_t i = 0; i < rect_overflow_.size(); ++i) {
      if (rect_overflow_[i].box == box
          && rect_overflow_[i].payload == payload) {
        rect_overflow_[i] = rect_overflow_.back();
        rect_overflow_.pop_back();
        return;
      }
    }
  }

  template <typename Callback>
  void query(const odb::Rect& box, Callback&& cb) const
  {
    const frCoord perp_lo = is_h_ ? box.yMin() : box.xMin();
    const frCoord perp_hi = is_h_ ? box.yMax() : box.xMax();
    const frCoord q_lo = is_h_ ? box.xMin() : box.yMin();
    const frCoord q_hi = is_h_ ? box.xMax() : box.yMax();
    if (perp_lo > perp_hi || q_lo > q_hi) {
      return;
    }

    int t1 = 0;
    int t2 = -1;
    findTrackRange(perp_lo, perp_hi, t1, t2);
    if (t1 <= t2) {
      const int q_b0 = binIdx(q_lo);
      const int q_b1 = binIdx(q_hi);
      for (int t = t1; t <= t2; ++t) {
        const TrackData& td = tracks_[t];
        const frCoord perp = (*track_locs_)[t];
        if (!td.bins.empty()) {
          for (const Entry& e : td.bins[q_b0]) {
            if (e.lo <= q_hi && e.hi >= q_lo) {
              cb(makeRect(perp, e.lo, e.hi), e.payload);
            }
          }
          for (int b = q_b0 + 1; b <= q_b1; ++b) {
            const int64_t bstart = binStart64(b);
            for (const Entry& e : td.bins[b]) {
              if (static_cast<int64_t>(e.lo) >= bstart && e.lo <= q_hi) {
                cb(makeRect(perp, e.lo, e.hi), e.payload);
              }
            }
          }
        }
        for (const Entry& e : td.long_entries) {
          if (e.lo <= q_hi && e.hi >= q_lo) {
            cb(makeRect(perp, e.lo, e.hi), e.payload);
          }
        }
      }
    }

    if (!off_track_.empty()) {
      if (perp_lo == perp_hi) {
        auto it = off_track_.find(perp_lo);
        if (it != off_track_.end()) {
          for (const Entry& e : it->second) {
            if (e.lo <= q_hi && e.hi >= q_lo) {
              cb(makeRect(perp_lo, e.lo, e.hi), e.payload);
            }
          }
        }
      } else {
        for (auto it = off_track_.lower_bound(perp_lo);
             it != off_track_.end() && it->first <= perp_hi;
             ++it) {
          const frCoord perp = it->first;
          for (const Entry& e : it->second) {
            if (e.lo <= q_hi && e.hi >= q_lo) {
              cb(makeRect(perp, e.lo, e.hi), e.payload);
            }
          }
        }
      }
    }

    if (!rect_overflow_.empty()) {
      for (const OverflowEntry& ov : rect_overflow_) {
        if (box.intersects(ov.box)) {
          cb(ov.box, ov.payload);
        }
      }
    }
  }

 private:
  struct TrackData
  {
    std::vector<std::vector<Entry>> bins;
    std::vector<Entry> long_entries;
  };

  int binIdx(frCoord x) const
  {
    if (num_bins_ <= 1) {
      return 0;
    }
    const int64_t diff
        = static_cast<int64_t>(x) - static_cast<int64_t>(origin_);
    if (diff <= 0) {
      return 0;
    }
    const int64_t b = diff / bin_width_;
    return b >= num_bins_ ? num_bins_ - 1 : static_cast<int>(b);
  }

  int64_t binStart64(int b) const
  {
    return static_cast<int64_t>(origin_) + static_cast<int64_t>(b) * bin_width_;
  }

  odb::Rect makeRect(frCoord perp, frCoord lo, frCoord hi) const
  {
    return is_h_ ? odb::Rect(lo, perp, hi, perp)
                 : odb::Rect(perp, lo, perp, hi);
  }

  int findTrackIdx(frCoord perp) const
  {
    if (track_locs_ == nullptr || track_locs_->empty()) {
      return -1;
    }
    if (uniform_) {
      const int64_t diff
          = static_cast<int64_t>(perp) - static_cast<int64_t>(first_track_);
      if (diff < 0 || (diff % track_step_) != 0) {
        return -1;
      }
      const int64_t idx = diff / track_step_;
      if (std::cmp_greater_equal(idx, track_locs_->size())) {
        return -1;
      }
      return static_cast<int>(idx);
    }
    auto it = std::ranges::lower_bound(*track_locs_, perp);
    if (it != track_locs_->end() && *it == perp) {
      return static_cast<int>(it - track_locs_->begin());
    }
    return -1;
  }

  void findTrackRange(frCoord perp_lo, frCoord perp_hi, int& t1, int& t2) const
  {
    if (track_locs_ == nullptr || track_locs_->empty() || perp_lo > perp_hi) {
      t1 = 0;
      t2 = -1;
      return;
    }
    if (perp_lo == perp_hi) {
      const int t = findTrackIdx(perp_lo);
      if (t >= 0) {
        t1 = t;
        t2 = t;
      } else {
        t1 = 0;
        t2 = -1;
      }
      return;
    }
    if (uniform_) {
      const int64_t n = static_cast<int64_t>(track_locs_->size());
      const int64_t d1
          = static_cast<int64_t>(perp_lo) - static_cast<int64_t>(first_track_);
      const int64_t d2
          = static_cast<int64_t>(perp_hi) - static_cast<int64_t>(first_track_);
      if (d2 < 0) {
        t1 = 0;
        t2 = -1;
        return;
      }
      const int64_t i1 = d1 <= 0 ? 0 : (d1 + track_step_ - 1) / track_step_;
      const int64_t i2 = std::min(n - 1, d2 / track_step_);
      if (i1 > i2) {
        t1 = 0;
        t2 = -1;
        return;
      }
      t1 = static_cast<int>(i1);
      t2 = static_cast<int>(i2);
      return;
    }
    t1 = static_cast<int>(std::ranges::lower_bound(*track_locs_, perp_lo)
                          - track_locs_->begin());
    t2 = static_cast<int>(std::ranges::upper_bound(*track_locs_, perp_hi)
                          - track_locs_->begin())
         - 1;
  }

  static void eraseFirst(std::vector<Entry>& vec,
                         frCoord lo,
                         frCoord hi,
                         const Payload& payload)
  {
    for (size_t i = 0; i < vec.size(); ++i) {
      if (vec[i].lo == lo && vec[i].hi == hi && vec[i].payload == payload) {
        vec[i] = vec.back();
        vec.pop_back();
        return;
      }
    }
  }

  bool is_h_{true};
  const std::vector<frCoord>* track_locs_{nullptr};
  frCoord origin_{0};
  int64_t bin_width_{1};
  int num_bins_{1};
  bool uniform_{false};
  frCoord first_track_{0};
  int64_t track_step_{0};
  std::vector<TrackData> tracks_;
  boost::container::flat_map<frCoord, std::vector<Entry>> off_track_;
  std::vector<OverflowEntry> rect_overflow_;
};

}  // namespace

struct FlexTAWorkerRegionQuery::Impl
{
  FlexTAWorker* taWorker;
  std::vector<TrackLayerIndex<taPinFig*>> shapes;  // resource map
  // fixed objs, owner:: nullptr or net, con = short
  std::vector<TrackLayerIndex<std::pair<frBlockObject*, frConstraint*>>>
      route_costs;
  std::vector<TrackLayerIndex<std::pair<frBlockObject*, frConstraint*>>>
      via_costs;
};

FlexTAWorkerRegionQuery::FlexTAWorkerRegionQuery(FlexTAWorker* in)
    : impl_(std::make_unique<Impl>())
{
  impl_->taWorker = in;
}

FlexTAWorkerRegionQuery::~FlexTAWorkerRegionQuery() = default;

FlexTAWorker* FlexTAWorkerRegionQuery::getTAWorker() const
{
  return impl_->taWorker;
}

frDesign* FlexTAWorkerRegionQuery::getDesign() const
{
  return impl_->taWorker->getDesign();
}

void FlexTAWorkerRegionQuery::add(taPinFig* fig)
{
  odb::Rect box;
  if (fig->typeId() == tacPathSeg) {
    auto obj = static_cast<taPathSeg*>(fig);
    auto [bp, ep] = obj->getPoints();
    box = odb::Rect(bp, ep);
    impl_->shapes.at(obj->getLayerNum()).insert(box, obj);
  } else if (fig->typeId() == tacVia) {
    auto obj = static_cast<taVia*>(fig);
    auto bp = obj->getOrigin();
    box = odb::Rect(bp, bp);
    impl_->shapes.at(obj->getViaDef()->getCutLayerNum()).insert(box, obj);
  } else {
    std::cout << "Error: unsupported region query add\n";
  }
}

void FlexTAWorkerRegionQuery::remove(taPinFig* fig)
{
  odb::Rect box;
  if (fig->typeId() == tacPathSeg) {
    auto obj = static_cast<taPathSeg*>(fig);
    auto [bp, ep] = obj->getPoints();
    box = odb::Rect(bp, ep);
    impl_->shapes.at(obj->getLayerNum()).remove(box, obj);
  } else if (fig->typeId() == tacVia) {
    auto obj = static_cast<taVia*>(fig);
    auto bp = obj->getOrigin();
    box = odb::Rect(bp, bp);
    impl_->shapes.at(obj->getViaDef()->getCutLayerNum()).remove(box, obj);
  } else {
    std::cout << "Error: unsupported region query add\n";
  }
}

void FlexTAWorkerRegionQuery::query(const odb::Rect& box,
                                    const frLayerNum layerNum,
                                    frOrderedIdSet<taPin*>& result) const
{
  impl_->shapes.at(layerNum).query(box, [&](const odb::Rect&, taPinFig* fig) {
    result.insert(fig->getPin());
  });
}

void FlexTAWorkerRegionQuery::init()
{
  auto* tech = getDesign()->getTech();
  const int numLayers = static_cast<int>(tech->getLayers().size());
  const frLayerNum botLayer = tech->getBottomLayerNum();
  const frLayerNum topLayer = tech->getTopLayerNum();
  const bool is_h
      = (impl_->taWorker->getDir() == odb::dbTechLayerDir::HORIZONTAL);
  const odb::Rect& routeBox = impl_->taWorker->getRouteBox();
  const frCoord origin = is_h ? routeBox.xMin() : routeBox.yMin();
  const int64_t span = is_h ? routeBox.dx() : routeBox.dy();
  auto* topBlock = getDesign()->getTopBlock();
  const frCoord gcell_step = is_h ? topBlock->getGCellSizeHorizontal()
                                  : topBlock->getGCellSizeVertical();
  int64_t bin_w = std::max<int64_t>(1, 4LL * std::max<frCoord>(1, gcell_step));
  int num_bins = 1;
  if (span > 0) {
    int64_t nb = (span + bin_w - 1) / bin_w;
    if (nb > 256) {
      bin_w = (span + 255) / 256;
      nb = 256;
    }
    num_bins = static_cast<int>(std::max<int64_t>(1, nb));
  }

  impl_->shapes.clear();
  impl_->shapes.resize(numLayers);
  impl_->route_costs.clear();
  impl_->route_costs.resize(numLayers);
  impl_->via_costs.clear();
  impl_->via_costs.resize(numLayers);

  for (int lNum = 0; lNum < numLayers; ++lNum) {
    const std::vector<frCoord>* track_locs = nullptr;
    auto* layer = tech->getLayer(lNum);
    if (layer->getType() == odb::dbTechLayerType::ROUTING) {
      if (layer->getDir() == impl_->taWorker->getDir()) {
        track_locs = &impl_->taWorker->getTrackLocs(lNum);
      }
    } else if (layer->getType() == odb::dbTechLayerType::CUT) {
      if (lNum - 1 >= botLayer
          && tech->getLayer(lNum - 1)->getType()
                 == odb::dbTechLayerType::ROUTING
          && tech->getLayer(lNum - 1)->getDir() == impl_->taWorker->getDir()) {
        track_locs = &impl_->taWorker->getTrackLocs(lNum - 1);
      } else if (lNum + 1 <= topLayer
                 && tech->getLayer(lNum + 1)->getType()
                        == odb::dbTechLayerType::ROUTING
                 && tech->getLayer(lNum + 1)->getDir()
                        == impl_->taWorker->getDir()) {
        track_locs = &impl_->taWorker->getTrackLocs(lNum + 1);
      }
    }
    impl_->shapes[lNum].init(is_h, track_locs, origin, bin_w, num_bins);
    impl_->route_costs[lNum].init(is_h, track_locs, origin, bin_w, num_bins);
    impl_->via_costs[lNum].init(is_h, track_locs, origin, bin_w, num_bins);
  }
}

void FlexTAWorkerRegionQuery::addCost(const odb::Rect& box,
                                      const frLayerNum layerNum,
                                      frBlockObject* obj,
                                      frConstraint* con)
{
  impl_->route_costs.at(layerNum).insert(box, std::make_pair(obj, con));
}

void FlexTAWorkerRegionQuery::removeCost(const odb::Rect& box,
                                         const frLayerNum layerNum,
                                         frBlockObject* obj,
                                         frConstraint* con)
{
  impl_->route_costs.at(layerNum).remove(box, std::make_pair(obj, con));
}

void FlexTAWorkerRegionQuery::queryCost(
    const odb::Rect& box,
    const frLayerNum layerNum,
    std::vector<rq_box_value_t<std::pair<frBlockObject*, frConstraint*>>>&
        result) const
{
  impl_->route_costs.at(layerNum).query(
      box,
      [&](const odb::Rect& b,
          const std::pair<frBlockObject*, frConstraint*>& val) {
        result.emplace_back(b, val);
      });
}

void FlexTAWorkerRegionQuery::addViaCost(const odb::Rect& box,
                                         const frLayerNum layerNum,
                                         frBlockObject* obj,
                                         frConstraint* con)
{
  impl_->via_costs.at(layerNum).insert(box, std::make_pair(obj, con));
}

void FlexTAWorkerRegionQuery::removeViaCost(const odb::Rect& box,
                                            const frLayerNum layerNum,
                                            frBlockObject* obj,
                                            frConstraint* con)
{
  impl_->via_costs.at(layerNum).remove(box, std::make_pair(obj, con));
}

void FlexTAWorkerRegionQuery::queryViaCost(
    const odb::Rect& box,
    const frLayerNum layerNum,
    std::vector<rq_box_value_t<std::pair<frBlockObject*, frConstraint*>>>&
        result) const
{
  impl_->via_costs.at(layerNum).query(
      box,
      [&](const odb::Rect& b,
          const std::pair<frBlockObject*, frConstraint*>& val) {
        result.emplace_back(b, val);
      });
}

}  // namespace drt
