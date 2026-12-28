// *****************************************************************************
// *****************************************************************************
// Copyright 2013, Cadence Design Systems
//
// This  file  is  part  of  the  Cadence  LEF/DEF  Open   Source
// Distribution,  Product Version 5.8.
//
// Licensed under the Apache License, Version 2.0 (the "License");
//    you may not use this file except in compliance with the License.
//    You may obtain a copy of the License at
//
//        http://www.apache.org/licenses/LICENSE-2.0
//
//    Unless required by applicable law or agreed to in writing, software
//    distributed under the License is distributed on an "AS IS" BASIS,
//    WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or
//    implied. See the License for the specific language governing
//    permissions and limitations under the License.
//
// For updates, support, or to become part of the LEF/DEF Community,
// check www.openeda.org for details.
//
//  $Author: arakhman $
//  $Revision: #5 $
//  $Date: 2013/03/13 $
//  $State:  $
// *****************************************************************************
// *****************************************************************************

#include "defrCallBacks.hpp"

#include <type_traits>

#include "defiDefs.hpp"
#include "defiKRDefs.hpp"
#include "defrData.hpp"
#include "defrReader.hpp"

BEGIN_DEF_PARSER_NAMESPACE

extern defrContext defContext;

namespace {

template <typename Arg>
int defrUnusedCallbackAdapter(const defrCallbackType_e type,
                              const Arg arg,
                              defiUserData user_data)
{
  if (defContext.callbacks == nullptr
      || defContext.callbacks->UnusedCbk == nullptr) {
    return 0;
  }
  void* data = nullptr;
  if constexpr (std::is_pointer_v<Arg>) {
    data = const_cast<void*>(static_cast<const void*>(arg));
  }
  return defContext.callbacks->UnusedCbk(type, data, user_data);
}

template <typename Arg>
void setUnusedCallback(int (*&slot)(defrCallbackType_e, Arg, defiUserData),
                       defrVoidCbkFnType func)
{
  if (func == nullptr && slot == &defrUnusedCallbackAdapter<Arg>) {
    slot = nullptr;
  } else if (func != nullptr && slot == nullptr) {
    slot = &defrUnusedCallbackAdapter<Arg>;
  }
}

}  // namespace

void defrCallbacks::SetUnusedCallbacks(defrVoidCbkFnType f)
{
  UnusedCbk = f;

  setUnusedCallback(DesignCbk, f);
  setUnusedCallback(TechnologyCbk, f);
  setUnusedCallback(DesignEndCbk, f);
  setUnusedCallback(PropCbk, f);
  setUnusedCallback(PropDefEndCbk, f);
  setUnusedCallback(PropDefStartCbk, f);
  setUnusedCallback(ArrayNameCbk, f);
  setUnusedCallback(FloorPlanNameCbk, f);
  setUnusedCallback(UnitsCbk, f);
  setUnusedCallback(DividerCbk, f);
  setUnusedCallback(BusBitCbk, f);
  setUnusedCallback(SiteCbk, f);
  setUnusedCallback(CanplaceCbk, f);
  setUnusedCallback(CannotOccupyCbk, f);
  setUnusedCallback(ComponentStartCbk, f);
  setUnusedCallback(ComponentEndCbk, f);
  setUnusedCallback(ComponentCbk, f);
  setUnusedCallback(NetStartCbk, f);
  setUnusedCallback(NetEndCbk, f);
  setUnusedCallback(NetCbk, f);
  //  if (! defrNetPartialPathCbk) defrNetPartialPathCbk = (defrNetCbkFnType)f;
  setUnusedCallback(PathCbk, f);
  if (f == nullptr) {
    setUnusedCallback(VersionCbk, nullptr);
    setUnusedCallback(VersionStrCbk, nullptr);
  } else if (!VersionCbk && !VersionStrCbk) {
    // both version callbacks weren't set, if either one is set, it is ok
    setUnusedCallback(VersionCbk, f);
    setUnusedCallback(VersionStrCbk, f);
  }
  setUnusedCallback(PinExtCbk, f);
  setUnusedCallback(ComponentExtCbk, f);
  setUnusedCallback(ViaExtCbk, f);
  setUnusedCallback(NetConnectionExtCbk, f);
  setUnusedCallback(NetExtCbk, f);
  setUnusedCallback(GroupExtCbk, f);
  setUnusedCallback(ScanChainExtCbk, f);
  setUnusedCallback(IoTimingsExtCbk, f);
  setUnusedCallback(PartitionsExtCbk, f);
  setUnusedCallback(HistoryCbk, f);
  setUnusedCallback(DieAreaCbk, f);
  setUnusedCallback(PinCapCbk, f);
  setUnusedCallback(PinCbk, f);
  setUnusedCallback(StartPinsCbk, f);
  setUnusedCallback(PinEndCbk, f);
  setUnusedCallback(DefaultCapCbk, f);
  setUnusedCallback(RowCbk, f);
  setUnusedCallback(TrackCbk, f);
  setUnusedCallback(GcellGridCbk, f);
  setUnusedCallback(ViaStartCbk, f);
  setUnusedCallback(ViaEndCbk, f);
  setUnusedCallback(ViaCbk, f);
  setUnusedCallback(RegionStartCbk, f);
  setUnusedCallback(RegionEndCbk, f);
  setUnusedCallback(RegionCbk, f);
  setUnusedCallback(SNetStartCbk, f);
  setUnusedCallback(SNetEndCbk, f);
  setUnusedCallback(SNetCbk, f);
  //  if(! defrSNetPartialPathCbk) defrSNetPartialPathCbk = (defrNetCbkFnType)f;
  //  if(! defrSNetWireCbk) defrSNetWireCbk = (defrNetCbkFnType)f;
  setUnusedCallback(GroupsStartCbk, f);
  setUnusedCallback(GroupsEndCbk, f);
  setUnusedCallback(GroupNameCbk, f);
  setUnusedCallback(GroupMemberCbk, f);
  setUnusedCallback(ComponentMaskShiftLayerCbk, f);
  setUnusedCallback(GroupCbk, f);
  setUnusedCallback(AssertionsStartCbk, f);
  setUnusedCallback(AssertionsEndCbk, f);
  setUnusedCallback(AssertionCbk, f);
  setUnusedCallback(ConstraintsStartCbk, f);
  setUnusedCallback(ConstraintsEndCbk, f);
  setUnusedCallback(ConstraintCbk, f);
  setUnusedCallback(ScanchainsStartCbk, f);
  setUnusedCallback(ScanchainsEndCbk, f);
  setUnusedCallback(ScanchainCbk, f);
  setUnusedCallback(IOTimingsStartCbk, f);
  setUnusedCallback(IOTimingsEndCbk, f);
  setUnusedCallback(IOTimingCbk, f);
  setUnusedCallback(FPCStartCbk, f);
  setUnusedCallback(FPCEndCbk, f);
  setUnusedCallback(FPCCbk, f);
  setUnusedCallback(TimingDisablesStartCbk, f);
  setUnusedCallback(TimingDisablesEndCbk, f);
  setUnusedCallback(TimingDisableCbk, f);
  setUnusedCallback(PartitionsStartCbk, f);
  setUnusedCallback(PartitionsEndCbk, f);
  setUnusedCallback(PartitionCbk, f);
  setUnusedCallback(PinPropStartCbk, f);
  setUnusedCallback(PinPropEndCbk, f);
  setUnusedCallback(PinPropCbk, f);
  setUnusedCallback(CaseSensitiveCbk, f);
  setUnusedCallback(BlockageStartCbk, f);
  setUnusedCallback(BlockageEndCbk, f);
  setUnusedCallback(BlockageCbk, f);
  setUnusedCallback(SlotStartCbk, f);
  setUnusedCallback(SlotEndCbk, f);
  setUnusedCallback(SlotCbk, f);
  setUnusedCallback(FillStartCbk, f);
  setUnusedCallback(FillEndCbk, f);
  setUnusedCallback(FillCbk, f);
  setUnusedCallback(NonDefaultStartCbk, f);
  setUnusedCallback(NonDefaultEndCbk, f);
  setUnusedCallback(NonDefaultCbk, f);
  setUnusedCallback(StylesStartCbk, f);
  setUnusedCallback(StylesEndCbk, f);
  setUnusedCallback(StylesCbk, f);
  setUnusedCallback(ExtensionCbk, f);

  /* NEW CALLBACK - Each new callback must have an entry here. */
}

END_DEF_PARSER_NAMESPACE
