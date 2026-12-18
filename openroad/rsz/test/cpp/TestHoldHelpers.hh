// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026-2026, The OpenROAD Authors

#pragma once

#include "db_sta/dbNetwork.hh"
#include "db_sta/dbSta.hh"
#include "gtest/gtest.h"
#include "odb/db.h"
#include "sta/Delay.hh"
#include "sta/MinMax.hh"
#include "sta/NetworkClass.hh"
#include "sta/Scene.hh"
#include "sta/SdcClass.hh"
#include "sta/Transition.hh"

namespace rsz {

inline void tagNangate45VtImplants(odb::dbDatabase* db)
{
  odb::dbTechLayer* lvt_implant = odb::dbTechLayer::create(
      db->getTech(), "LVT_IMPLANT", odb::dbTechLayerType::IMPLANT);
  odb::dbTechLayer* rvt_implant = odb::dbTechLayer::create(
      db->getTech(), "RVT_IMPLANT", odb::dbTechLayerType::IMPLANT);
  ASSERT_NE(lvt_implant, nullptr);
  ASSERT_NE(rvt_implant, nullptr);
  for (odb::dbLib* lib : db->getLibs()) {
    for (odb::dbMaster* master : lib->getMasters()) {
      if (master->getType() == odb::dbMasterType::CORE) {
        odb::dbBox::create(
            master,
            master->getName().ends_with("_L") ? lvt_implant : rvt_implant,
            0,
            0,
            10,
            10);
      }
    }
  }
}

inline bool hasNoDrvViolations(sta::dbSta* sta,
                               const odb::dbBlock* block,
                               const sta::dbNetwork* db_network)
{
  sta->checkSlewsPreamble();
  sta->checkCapacitancesPreamble(sta->scenes());
  const sta::SceneSeq& scenes = sta->scenes();
  for (odb::dbInst* inst : block->getInsts()) {
    for (odb::dbITerm* iterm : inst->getITerms()) {
      const sta::Pin* pin = db_network->dbToSta(iterm);
      if (pin == nullptr) {
        continue;
      }
      sta::Slew slew = 0.0f;
      float limit = 0.0f;
      float slack = 0.0f;
      const sta::RiseFall* rf = nullptr;
      const sta::Scene* scene = nullptr;
      sta->checkSlew(pin,
                     scenes,
                     sta::MinMax::max(),
                     false,
                     slew,
                     limit,
                     slack,
                     rf,
                     scene);
      if (scene != nullptr && limit > 0.0f && slack < -1e-15f) {
        return false;
      }
      if (db_network->isDriver(pin)) {
        float cap = 0.0f;
        sta->checkCapacitance(
            pin, scenes, sta::MinMax::max(), cap, limit, slack, rf, scene);
        if (scene != nullptr && limit > 0.0f && slack < -1e-15f) {
          return false;
        }
      }
    }
  }
  return true;
}

template <typename StaPtr>
inline void setPortOutputDelay(const StaPtr& sta,
                               const sta::Pin* pin,
                               sta::Clock* clk,
                               const sta::MinMaxAll* min_max,
                               const float delay,
                               sta::Sdc* sdc)
{
  sta->setOutputDelay(pin,
                      sta::RiseFallBoth::riseFall(),
                      clk,
                      sta::RiseFall::rise(),
                      nullptr,
                      false,
                      false,
                      min_max,
                      false,
                      delay,
                      sdc);
}

template <typename StaPtr>
inline void setPortInputDelay(const StaPtr& sta,
                              const sta::Pin* pin,
                              sta::Clock* clk,
                              const sta::MinMaxAll* min_max,
                              const float delay,
                              sta::Sdc* sdc)
{
  sta->setInputDelay(pin,
                     sta::RiseFallBoth::riseFall(),
                     clk,
                     sta::RiseFall::rise(),
                     nullptr,
                     false,
                     false,
                     min_max,
                     false,
                     delay,
                     sdc);
}

}  // namespace rsz
