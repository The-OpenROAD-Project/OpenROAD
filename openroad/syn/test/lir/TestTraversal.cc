// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026, The OpenROAD Authors

// Module traversal orders: bottomUpModuleOrder and acyclicBottomUpModuleOrder.

#include <string_view>
#include <utility>
#include <vector>

#include "absl/status/status.h"
#include "absl/status/statusor.h"
#include "gmock/gmock.h"
#include "gtest/gtest.h"
#include "helpers/LirTestUtils.h"
#include "syn/lir/Design.h"
#include "syn/lir/Ids.h"
#include "syn/lir/Module.h"
#include "syn/lir/ModuleBuilder.h"
#include "syn/lir/Op.h"
#include "syn/lir/Traversal.h"

namespace syn::test {
namespace {

using ::syn::lir::acyclicBottomUpModuleOrder;
using ::syn::lir::bottomUpModuleOrder;
using ::syn::lir::Design;
using ::syn::lir::ModId;
using ::syn::lir::Module;
using ::syn::lir::ModuleAttributes;
using ::syn::lir::ModuleBuilder;
using ::syn::lir::ObjId;
using ::syn::lir::Op;
using ::testing::ElementsAre;

// `name` passes its 1-bit input to its output through an instance of each
// module in `children` (chained), or a kBuf if there are none.
ModuleBuilder chainBuilder(Design& design,
                           std::string_view name,
                           const std::vector<ModId>& children,
                           const ModuleAttributes& attributes)
{
  ModuleBuilder builder(design.names().intern(name));
  builder.setModuleAttributes(attributes);
  ObjId value = builder.addPi(design.names().intern("a"), 1);
  for (const ModId child : children) {
    const ObjId inst = builder.add(Op::kInst, 0, {value}, child.value());
    value = builder.add(Op::kFan, 1, {inst}, 0);
  }
  if (children.empty()) {
    value = builder.add(Op::kBuf, 1, {value});
  }
  builder.addPo(design.names().intern("y"), value);
  return builder;
}

ModId addChain(Design& design,
               std::string_view name,
               const std::vector<ModId>& children,
               const ModuleAttributes& attributes = ModuleAttributes())
{
  return addModuleOrFail(design,
                         chainBuilder(design, name, children, attributes));
}

TEST(TraversalTest, BottomUpOrderVisitsChildrenBeforeParents)
{
  Design design(kCheckWellFormed);
  Design::ExclusiveWriteScope write(design);
  const ModId leaf = addChain(design, "leaf", {});
  const ModId left = addChain(design, "left", {leaf});
  const ModId right = addChain(design, "right", {leaf, leaf});
  const ModId orphan = addChain(design, "orphan", {right});
  const ModId top = addChain(design, "top", {left, right});
  ASSERT_TRUE(orphan.isValid());
  EXPECT_THAT(bottomUpModuleOrder(design, top),
              ElementsAre(leaf, left, right, top));
  const absl::StatusOr<std::vector<ModId>> order
      = acyclicBottomUpModuleOrder(design, top);
  ASSERT_TRUE(order.ok()) << order.status();
  EXPECT_THAT(*order, ElementsAre(leaf, left, right, top));
}

TEST(TraversalTest, BlackBoxesAreLeaves)
{
  Design design(kCheckWellFormed);
  Design::ExclusiveWriteScope write(design);
  const ModId inner = addChain(design, "inner", {});
  const ModId blackbox = addChain(design, "bb", {inner}, {.blackbox = true});
  const ModId top = addChain(design, "top", {blackbox});
  EXPECT_THAT(bottomUpModuleOrder(design, top), ElementsAre(blackbox, top));
}

TEST(TraversalTest, UnusableModulesAreSkippedOrRejected)
{
  Design design(kCheckWellFormed);
  Design::ExclusiveWriteScope write(design);
  const ModId child = addChain(design, "child", {});
  const ModId top = addChain(design, "top", {child});
  EXPECT_TRUE(bottomUpModuleOrder(design, ModId(1000)).empty());
  EXPECT_EQ(acyclicBottomUpModuleOrder(design, ModId(1000)).status().code(),
            absl::StatusCode::kInvalidArgument);
  ASSERT_TRUE(design.removeModule(child).ok());
  EXPECT_THAT(bottomUpModuleOrder(design, top), ElementsAre(top));
  EXPECT_EQ(acyclicBottomUpModuleOrder(design, top).status().code(),
            absl::StatusCode::kInvalidArgument);
  EXPECT_TRUE(bottomUpModuleOrder(design, child).empty());
}

TEST(TraversalTest, InstantiationCyclesAreSkippedOrRejected)
{
  Design design;  // the cycle is not well formed
  Design::ExclusiveWriteScope write(design);
  const ModId a = addChain(design, "a", {});
  const ModId b = addChain(design, "b", {a});
  absl::StatusOr<Module> cyclic
      = chainBuilder(design, "a", {b}, ModuleAttributes()).finish();
  ASSERT_TRUE(cyclic.ok()) << cyclic.status();
  ASSERT_TRUE(design.replaceModule(a, *std::move(cyclic)).ok());
  EXPECT_THAT(bottomUpModuleOrder(design, b), ElementsAre(a, b));
  const absl::StatusOr<std::vector<ModId>> order
      = acyclicBottomUpModuleOrder(design, b);
  EXPECT_EQ(order.status().code(), absl::StatusCode::kInvalidArgument);
}

}  // namespace
}  // namespace syn::test
