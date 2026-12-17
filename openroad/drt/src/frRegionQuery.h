// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2019-2025, The OpenROAD Authors

#pragma once

#include <cstdint>
#include <memory>
#include <utility>
#include <vector>

#include "db/obj/frBlockObject.h"
#include "frBaseTypes.h"
#include "odb/geom.h"
#include "utl/Logger.h"

namespace drt {
class frBlockObject;
class frDesign;
class frGuide;
class frMarker;
class frNet;
class frRect;
class frRPin;
class frShape;
class frVia;
class grBlockObject;
class grShape;
class grVia;
class FlexDR;
struct RouterConfiguration;

class frRegionQuery
{
 public:
  template <typename T>
  using Objects = std::vector<rq_box_value_t<T*>>;

  class FlatNetPtrSet
  {
   public:
    void init(size_t expected_count)
    {
      size_t cap = 64;
      while (cap / 2 < expected_count) {
        cap <<= 1;
      }
      table_.assign(cap, nullptr);
      mask_ = cap - 1;
    }

    void insert(const frNet* net)
    {
      if (!net || table_.empty()) {
        return;
      }
      size_t idx = hashPtr(net) & mask_;
      while (table_[idx] != nullptr && table_[idx] != net) {
        idx = (idx + 1) & mask_;
      }
      table_[idx] = net;
    }

    bool contains(const frNet* net) const
    {
      if (!net || table_.empty()) {
        return false;
      }
      size_t idx = hashPtr(net) & mask_;
      while (table_[idx] != nullptr) {
        if (table_[idx] == net) {
          return true;
        }
        idx = (idx + 1) & mask_;
      }
      return false;
    }

   private:
    static size_t hashPtr(const frNet* p)
    {
      auto x = reinterpret_cast<uintptr_t>(p);
      x ^= x >> 33;
      x *= 0xff51afd7ed558ccdULL;
      x ^= x >> 33;
      return static_cast<size_t>(x);
    }

    std::vector<const frNet*> table_;
    size_t mask_{0};
  };

  frRegionQuery(frDesign* design,
                utl::Logger* logger,
                RouterConfiguration* router_cfg);
  ~frRegionQuery();
  // getters
  frDesign* getDesign() const;

  // setters
  void addDRObj(frShape* shape);
  void addDRObj(frVia* via);
  void addMarker(frMarker* in);
  void addBlockObj(frBlockObject* obj);

  // Queries
  void query(const box_t& boostb,
             frLayerNum layerNum,
             Objects<frBlockObject>& result) const;
  void query(const odb::Rect& box,
             frLayerNum layerNum,
             Objects<frBlockObject>& result) const;
  void queryGuide(const odb::Rect& box,
                  frLayerNum layerNum,
                  Objects<frGuide>& result) const;
  void queryGuide(const odb::Rect& box,
                  frLayerNum layerNum,
                  std::vector<frGuide*>& result) const;
  void queryGuide(const odb::Rect& box, std::vector<frGuide*>& result) const;
  void queryOrigGuide(const odb::Rect& box,
                      frLayerNum layerNum,
                      Objects<frNet>& result) const;
  void queryGRPin(const odb::Rect& box,
                  std::vector<frBlockObject*>& result) const;
  void queryDRObj(const box_t& boostb,
                  frLayerNum layerNum,
                  Objects<frBlockObject>& result) const;
  void queryDRObj(const odb::Rect& box,
                  frLayerNum layerNum,
                  Objects<frBlockObject>& result) const;
  void queryDRObj(const odb::Rect& box,
                  frLayerNum layerNum,
                  std::vector<frBlockObject*>& result) const;
  void queryDRObj(const odb::Rect& box,
                  std::vector<frBlockObject*>& result) const;
  void queryDRObjFiltered(const odb::Rect& box,
                          const FlatNetPtrSet& nets,
                          std::vector<frBlockObject*>& result) const;
  frCoord getEndRemovePad() const;
  void queryMarker(const odb::Rect& box,
                   frLayerNum layerNum,
                   std::vector<frMarker*>& result) const;
  void queryMarker(const odb::Rect& box, std::vector<frMarker*>& result) const;

  void clearGuides();
  void removeDRObj(frShape* shape);
  void removeDRObj(frVia* via);
  void removeMarker(frMarker* in);
  void removeBlockObj(frBlockObject* obj);

  // init
  void init();
  void initGuide();
  void initOrigGuide(frOrderedIdMap<frNet*, std::vector<frRect>>& tmpGuides);
  void initGRPin(std::vector<std::pair<frBlockObject*, odb::Point>>& in);
  void initDRObj();

  // utility
  void print();
  void printGuide();
  void printDRObj();

 private:
  struct Impl;
  std::unique_ptr<Impl> impl_;

  frRegionQuery();
  std::vector<std::pair<frBlockObject*, odb::Rect>> getVias(
      frLayerNum layer_num);

  friend class FlexDR;
};
}  // namespace drt
