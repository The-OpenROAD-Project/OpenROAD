// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026, The OpenROAD Authors

// Editor edits of TriPins and of the kTriNets that they use.

#include <cstdint>
#include <functional>
#include <string_view>
#include <utility>

#include "absl/status/status.h"
#include "absl/strings/str_cat.h"
#include "gtest/gtest.h"
#include "helpers/LirTestUtils.h"
#include "syn/lir/Design.h"
#include "syn/lir/Editor.h"
#include "syn/lir/Ids.h"
#include "syn/lir/Module.h"
#include "syn/lir/ModuleBuilder.h"
#include "syn/lir/NameInterner.h"
#include "syn/lir/ObjAttributes.h"
#include "syn/lir/Op.h"
#include "syn/lir/TriTypes.h"
#include "syn/lir/WellFormed.h"

namespace syn::test {
namespace {

using ::syn::lir::checkWellFormed;
using ::syn::lir::Design;
using ::syn::lir::EditMode;
using ::syn::lir::Editor;
using ::syn::lir::ModId;
using ::syn::lir::Module;
using ::syn::lir::ModuleBuilder;
using ::syn::lir::NameId;
using ::syn::lir::ObjAttributes;
using ::syn::lir::ObjId;
using ::syn::lir::Op;
using ::syn::lir::TriPin;
using ::syn::lir::TriPortDir;

constexpr ObjAttributes kKeep = ObjAttributes().setKeepValue();
constexpr ObjAttributes kFrozen = ObjAttributes().setFrozen();
constexpr ObjAttributes kLocked = ObjAttributes().setFrozenLocked();
constexpr ObjAttributes kDontTouch = ObjAttributes().setDontTouch();
constexpr ObjAttributes kSizeOnly = ObjAttributes().setSizeOnly();
constexpr ObjAttributes kConstrained = ObjAttributes().setConstrained();

const char* modeLabel(EditMode mode)
{
  return mode == EditMode::kBulk ? "bulk" : "incremental";
}

class TriStateEditsTest : public ::testing::Test
{
 protected:
  NameId name(std::string_view s) { return design_.names().intern(s); }

  NameId uniqueModName(std::string_view prefix)
  {
    return name(absl::StrCat(prefix, "_", next_mod_++));
  }

  ModId addTwoPinTriChild(std::string_view mod_name)
  {
    ModuleBuilder b(name(mod_name));
    b.addTriPort(name("io0"), b.addTriNet(2), TriPortDir::kInout);
    b.addTriPort(name("io1"), b.addTriNet(2), TriPortDir::kInout);
    return addModuleOrFail(design_, std::move(b));
  }

  void expectRefusedUnchanged(const Module& base,
                              EditMode mode,
                              const std::function<void(Editor&)>& edit,
                              std::string_view label)
  {
    Module copy = base.clone();
    const uint64_t checksum = copy.checksum(design_);
    bool ok = true;
    {
      Editor e(design_, copy, mode);
      edit(e);
      ok = e.ok();
    }
    EXPECT_FALSE(ok) << label << " (" << modeLabel(mode) << ")";
    EXPECT_EQ(copy.checksum(design_), checksum)
        << label << " (" << modeLabel(mode) << ")";
    const absl::Status wf = checkWellFormed(design_, copy);
    EXPECT_TRUE(wf.ok()) << label << " (" << modeLabel(mode) << "): " << wf;
  }

  Design design_{kCheckWellFormed};
  Design::ExclusiveWriteScope write_{design_};
  int next_mod_ = 0;
};

TEST_F(TriStateEditsTest, TriPinAddAndRemoveRespectInstanceAndNetAttributes)
{
  const ModId child = addTwoPinTriChild("tri_child");
  ASSERT_TRUE(child.isValid());

  // 1. keep_value and unlocked frozen allow addTriPin, refuse removeTriPin(s),
  // while frozen_locked refuses addTriPin as well, in both edit modes.
  int case_id = 0;
  for (const ObjAttributes net_attr : {kKeep, kFrozen, kLocked}) {
    SCOPED_TRACE(absl::StrCat("net_attr_case=", case_id++));
    ModuleBuilder b(uniqueModName("tri_net_attr"));
    const ObjId tn = b.addTriNet(2);
    b.addObjAttributes(tn, net_attr);
    const ObjId u = b.add(Op::kInst, 0, {}, child.value());
    const ModId id = addModuleOrFail(design_, std::move(b));
    ASSERT_TRUE(id.isValid());
    const Module& base = design_.module(id);

    for (const EditMode mode : {EditMode::kIncremental, EditMode::kBulk}) {
      SCOPED_TRACE(modeLabel(mode));
      if (net_attr.frozenLocked()) {
        expectRefusedUnchanged(
            base,
            mode,
            [&](Editor& e) { e.addTriPin(u, 0, tn); },
            "addTriPin on locked net");
        continue;
      }
      Module with_pin = base.clone();
      {
        Editor e(design_, with_pin, mode);
        e.addTriPin(u, 0, tn);
        ASSERT_TRUE(e.ok()) << e.status();
        const absl::Status s = e.commit(design_);
        ASSERT_TRUE(s.ok()) << s;
      }
      const TriPin pin{
          .owner = u,
          .net = tn,
          .pin = 0,
          .net_lsb = 0,
          .pin_lsb = 0,
          .width = 2,
      };
      expectRefusedUnchanged(
          with_pin,
          mode,
          [&](Editor& e) { EXPECT_FALSE(e.removeTriPin(pin)); },
          "removeTriPin on kept/frozen net");
      expectRefusedUnchanged(
          with_pin,
          mode,
          [&](Editor& e) { EXPECT_EQ(e.removeTriPinsOf(u), 0); },
          "removeTriPinsOf on kept/frozen net");
    }
  }

  // 2. Non-restructurable instances refuse addTriPin/removeTriPin(s), while
  // removing a missing pin or calling removeTriPinsOf on an instance with zero
  // pins is a non-failing no-op.
  case_id = 0;
  for (const ObjAttributes inst_attr : {kDontTouch, kSizeOnly, kConstrained}) {
    SCOPED_TRACE(absl::StrCat("inst_attr_case=", case_id++));
    ModuleBuilder b(uniqueModName("tri_inst_attr"));
    const ObjId tn0 = b.addTriNet(2);
    const ObjId tn1 = b.addTriNet(2);
    const ObjId u = b.add(Op::kInst, 0, {}, child.value());
    const ObjId u_empty = b.add(Op::kInst, 0, {}, child.value());
    b.addObjAttributes(u, inst_attr);
    b.addObjAttributes(u_empty, inst_attr);
    b.addTriPin(u, 0, tn0);
    const ModId id = addModuleOrFail(design_, std::move(b));
    ASSERT_TRUE(id.isValid());
    const Module& m = design_.module(id);
    const TriPin existing = m.triPins()[0];
    const TriPin missing{
        .owner = u,
        .net = tn1,
        .pin = 1,
        .net_lsb = 0,
        .pin_lsb = 0,
        .width = 2,
    };

    for (const EditMode mode : {EditMode::kIncremental, EditMode::kBulk}) {
      SCOPED_TRACE(modeLabel(mode));
      expectRefusedUnchanged(
          m, mode, [&](Editor& e) { e.addTriPin(u, 1, tn1); }, "addTriPin");
      expectRefusedUnchanged(
          m,
          mode,
          [&](Editor& e) { EXPECT_FALSE(e.removeTriPin(existing)); },
          "removeTriPin");
      expectRefusedUnchanged(
          m,
          mode,
          [&](Editor& e) { EXPECT_EQ(e.removeTriPinsOf(u), 0); },
          "removeTriPinsOf");
      Module copy = m.clone();
      Editor e(design_, copy, mode);
      EXPECT_FALSE(e.removeTriPin(missing));
      EXPECT_EQ(e.removeTriPinsOf(u_empty), 0);
      EXPECT_TRUE(e.ok()) << e.status();
    }
  }

  // 3. removeTriPinsOf is atomic in both modes: a second protected net keeps
  // the first unprotected pin attached.
  case_id = 0;
  for (const ObjAttributes second_attr : {kKeep, kFrozen, kLocked}) {
    SCOPED_TRACE(absl::StrCat("atomic_case=", case_id++));
    ModuleBuilder b(uniqueModName("tri_atomic"));
    const ObjId tn0 = b.addTriNet(2);
    const ObjId tn1 = b.addTriNet(2);
    b.addObjAttributes(tn1, second_attr);
    const ObjId u = b.add(Op::kInst, 0, {}, child.value());
    b.addTriPin(u, 0, tn0);
    b.addTriPin(u, 1, tn1);
    const ModId id = addModuleOrFail(design_, std::move(b));
    ASSERT_TRUE(id.isValid());
    for (const EditMode mode : {EditMode::kIncremental, EditMode::kBulk}) {
      expectRefusedUnchanged(
          design_.module(id),
          mode,
          [&](Editor& e) { EXPECT_EQ(e.removeTriPinsOf(u), 0); },
          "atomic removeTriPinsOf");
    }
  }
}

TEST_F(TriStateEditsTest, RemoveTriNetInstAndPartialSliceTriPinEdits)
{
  const ModId child = addTwoPinTriChild("tri_rm_child");
  ASSERT_TRUE(child.isValid());

  ModuleBuilder b(uniqueModName("tri_rm"));
  const ObjId en = b.addPi(name("en"), 2);
  const ObjId d = b.addPi(name("d"), 2);
  const ObjId tn_free = b.addTriNet(2);
  const ObjId tn_port = b.addTriNet(2);
  b.addTriPort(name("io"), tn_port, TriPortDir::kInout);
  const ObjId tn_pin = b.addTriNet(2);
  const ObjId tn_drv = b.addTriNet(2);
  const ObjId tn_keep = b.addTriNet(2);
  b.addObjAttributes(tn_keep, kKeep);
  const ObjId tn_lock = b.addTriNet(2);
  b.addObjAttributes(tn_lock, kLocked);
  const ObjId drv = b.addTriDrive(tn_drv, en, d);
  const ObjId u = b.add(Op::kInst, 0, {}, child.value());
  b.addTriPin(u, 0, tn_pin);
  const ModId id = addModuleOrFail(design_, std::move(b));
  ASSERT_TRUE(id.isValid());
  const Module& base = design_.module(id);

  // remove(kTriNet) refuses referenced or protected nets; remove(kInst)
  // refuses an instance that still owns a TriPin.
  for (const ObjId bad : {tn_port, tn_pin, tn_drv, tn_keep, tn_lock, u}) {
    expectRefusedUnchanged(
        base,
        EditMode::kIncremental,
        [&](Editor& e) { e.remove(bad); },
        absl::StrCat("remove tri object ", bad.value()));
  }
  {
    Module copy = base.clone();
    Editor e(design_, copy);
    e.remove(tn_free);
    e.remove(drv);
    e.remove(tn_drv);
    EXPECT_EQ(e.removeTriPinsOf(u), 1);
    e.remove(u);
    e.remove(tn_pin);
    ASSERT_TRUE(e.ok()) << e.status();
    const absl::Status s = e.commit(design_);
    ASSERT_TRUE(s.ok()) << s;
  }

  // Partial-slice TriPin edits enforce net protection in both edit modes.
  for (const EditMode mode : {EditMode::kIncremental, EditMode::kBulk}) {
    SCOPED_TRACE(modeLabel(mode));
    const TriPin keep_slice{
        .owner = u,
        .net = tn_keep,
        .pin = 1,
        .net_lsb = 1,
        .pin_lsb = 0,
        .width = 1,
    };
    Module copy = base.clone();
    {
      Editor e(design_, copy, mode);
      e.addTriPin(u, 1, tn_keep, /*net_lsb=*/1, /*pin_lsb=*/0, /*width=*/1);
      e.addTriPin(u, 1, tn_free, /*net_lsb=*/0, /*pin_lsb=*/1, /*width=*/1);
      ASSERT_TRUE(e.ok()) << e.status();
      const TriPin free_slice{
          .owner = u,
          .net = tn_free,
          .pin = 1,
          .net_lsb = 0,
          .pin_lsb = 1,
          .width = 1,
      };
      EXPECT_TRUE(e.removeTriPin(free_slice));
      const absl::Status s = e.commit(design_);
      ASSERT_TRUE(s.ok()) << s;
    }
    expectRefusedUnchanged(
        copy,
        mode,
        [&](Editor& e) { e.addTriPin(u, 1, tn_lock, 0, 1, 1); },
        "partial-slice addTriPin on locked net");
    expectRefusedUnchanged(
        copy,
        mode,
        [&](Editor& e) { EXPECT_FALSE(e.removeTriPin(keep_slice)); },
        "partial-slice removeTriPin on kept net");
    expectRefusedUnchanged(
        copy,
        mode,
        [&](Editor& e) { EXPECT_EQ(e.removeTriPinsOf(u), 0); },
        "partial-slice removeTriPinsOf with kept net");
  }
}

}  // namespace
}  // namespace syn::test
