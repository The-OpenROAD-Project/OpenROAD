// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026-2026, The OpenROAD Authors

#include "SplitLoadCandidate.hh"

#include <memory>
#include <optional>
#include <string>
#include <utility>

#include "BufferSiteFinder.hh"
#include "MoveCandidate.hh"
#include "OptimizerTypes.hh"
#include "db_sta/dbSta.hh"
#include "odb/geom.h"
#include "rsz/Resizer.hh"
#include "sta/Liberty.hh"
#include "sta/Network.hh"
#include "sta/NetworkClass.hh"
#include "utl/Logger.h"

namespace rsz {

using utl::RSZ;

SplitLoadCandidate::SplitLoadCandidate(Resizer& resizer,
                                       const Target& target,
                                       sta::Net* drvr_net,
                                       sta::LibertyCell* buffer_cell,
                                       const odb::Point& drvr_loc,
                                       std::unique_ptr<sta::PinSet> load_pins)
    : MoveCandidate(resizer, target),
      drvr_net_(drvr_net),
      buffer_cell_(buffer_cell),
      drvr_loc_(drvr_loc),
      load_pins_(std::move(load_pins))
{
}

SplitLoadCandidate::~SplitLoadCandidate() = default;

MoveResult SplitLoadCandidate::apply()
{
  return applySplitBuffer();
}

void SplitLoadCandidate::resizeInsertedBuffer(
    sta::Instance* buffer,
    sta::LibertyCell* sited_cell) const
{
  sta::LibertyPort *input, *output;
  buffer_cell_->bufferPorts(input, output);
  resizeNewBuffer(resizer_.network()->findPin(buffer, output), sited_cell);
}

void SplitLoadCandidate::invalidateAffectedParasitics(
    sta::Instance* buffer) const
{
  sta::LibertyPort *input, *output;
  buffer_cell_->bufferPorts(input, output);
  sta::Pin* buffer_out_pin = resizer_.network()->findPin(buffer, output);
  resizer_.invalidateParasitics(drvr_net_);
  resizer_.invalidateParasitics(resizer_.network()->net(buffer_out_pin));
}

MoveResult SplitLoadCandidate::applySplitBuffer()
{
  // Splitting a load is discretionary, like rebuffering: with -pnr_aware the
  // buffer is sited the same way, and the move is declined when no GCell
  // qualifies. The buffer is resized to its load afterwards, so it is sited
  // for the cell it should end with.
  const sta::PinSeq loads(load_pins_->begin(), load_pins_->end());
  sta::LibertyCell* resized
      = resizer_.pnrAware() ? resizedBufferCell(buffer_cell_, drvr_loc_, loads)
                            : buffer_cell_;
  sta::LibertyCell* sited_cell = buffer_cell_;
  const std::optional<BufferSiteFinder::Site> site = siteResizedBuffer(
      target_.driver_pin, drvr_loc_, buffer_cell_, resized, loads, sited_cell);
  if (!site) {
    debugPrint(resizer_.logger(),
               RSZ,
               "split_load_move",
               2,
               "REJECT SplitLoadMove {}: no site for the buffer",
               resizer_.network()->pathName(target_.driver_pin));
    return rejectedMove();
  }

  sta::Instance* buffer
      = resizer_.insertBufferBeforeLoads(drvr_net_,
                                         load_pins_.get(),
                                         buffer_cell_,
                                         &site->location,
                                         "split",
                                         nullptr,
                                         odb::dbNameUniquifyType::IF_NEEDED);
  if (buffer == nullptr) {
    debugPrint(resizer_.logger(),
               RSZ,
               "split_load_move",
               2,
               "REJECT SplitLoadMove {}: Couldn't insert buffer",
               resizer_.network()->pathName(target_.driver_pin));
    return rejectedMove();
  }

  debugPrint(resizer_.logger(),
             RSZ,
             "split_load_move",
             1,
             "ACCEPT SplitLoadMove {}: Inserted buffer {}",
             resizer_.network()->pathName(target_.driver_pin),
             resizer_.network()->pathName(buffer));

  reportSitedCell(
      buffer,
      "splitting net " + std::string(resizer_.network()->pathName(drvr_net_)),
      *site);
  // The buffer is not moved after it is resized, as with an upsize.
  resizeInsertedBuffer(buffer, sited_cell);
  invalidateAffectedParasitics(buffer);

  return {
      .accepted = true,
      .type = MoveType::kSplitLoad,
      .move_count = 1,
      .touched_instances = {buffer},
  };
}

}  // namespace rsz
