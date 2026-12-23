// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026, The OpenROAD Authors

#include <iterator>
#include <set>
#include <string>
#include <string_view>

#include "gtest/gtest.h"
#include "syn/lir/Op.h"

namespace syn::test {
namespace {

using ::syn::lir::attributesSurviveLowering;
using ::syn::lir::driverCarriesNetProtection;
using ::syn::lir::isInstanceOp;
using ::syn::lir::isLoopPair;
using ::syn::lir::isReserved;
using ::syn::lir::isSignedOp;
using ::syn::lir::isStateIn;
using ::syn::lir::isStateOut;
using ::syn::lir::isStorageOut;
using ::syn::lir::isTriState;
using ::syn::lir::isWiring;
using ::syn::lir::kNumOps;
using ::syn::lir::Op;
using ::syn::lir::opName;
using ::syn::lir::Signedness;
using ::syn::lir::signednessOf;

TEST(OpTest, EveryOpHasAUniqueName)
{
  std::set<std::string> names;
  for (int i = 0; i < kNumOps; ++i) {
    const std::string_view name = opName(static_cast<Op>(i));
    ASSERT_FALSE(name.empty()) << "op " << i;
    EXPECT_NE(name, "?") << "op " << i;
    names.insert(std::string(name));
  }
  EXPECT_EQ(std::ssize(names), kNumOps);
  EXPECT_EQ(opName(Op::kNumOps), "?");
  // NOLINTNEXTLINE(clang-analyzer-optin.core.EnumCastOutOfRange)
  EXPECT_EQ(opName(static_cast<Op>(255)), "?");
  EXPECT_EQ(opName(Op::kAnd), "and");
  EXPECT_EQ(opName(Op::kRegOut), "reg_out");
  EXPECT_EQ(opName(Op::kCell), "cell");
  EXPECT_EQ(opName(Op::kTribuf), "tribuf");
  EXPECT_EQ(opName(Op::kTriJoin), "tri_join");
}

TEST(OpTest, ExhaustivePredicateSetsAcrossAllOps)
{
  const std::set<Op> state_out = {Op::kRegOut, Op::kLoopOut, Op::kMemOut};
  const std::set<Op> state_in = {Op::kRegIn, Op::kLoopIn, Op::kMemIn};
  const std::set<Op> storage_out = {Op::kRegOut, Op::kMemOut};
  const std::set<Op> loop_pair = {Op::kLoopOut, Op::kLoopIn};
  const std::set<Op> reserved = {
      Op::kMemOut,
      Op::kMemIn,
      Op::kMemRead,
      Op::kMemWrite,
  };
  const std::set<Op> wiring = {
      Op::kSlice,
      Op::kConcat,
      Op::kReplicate,
      Op::kZext,
      Op::kSext,
  };
  const std::set<Op> instance = {Op::kInst, Op::kCell, Op::kRegOut, Op::kLut};
  const std::set<Op> net_prot = {
      Op::kPi,
      Op::kRegOut,
      Op::kCell,
      Op::kFan,
      Op::kBuf,
  };
  const std::set<Op> signed_ops = {
      Op::kSext,
      Op::kSlt,
      Op::kSdiv,
      Op::kSmod,
      Op::kSmul,
      Op::kAshr,
      Op::kSpow,
  };
  const std::set<Op> survives_lowering = {
      Op::kPi,
      Op::kPo,
      Op::kRegOut,
      Op::kLoopOut,
      Op::kBuf,
      Op::kFan,
      Op::kInst,
      Op::kLut,
      Op::kCell,
  };
  const std::set<Op> tri_state = {Op::kTribuf, Op::kTriJoin};

  int signed_count = 0;
  for (int i = 0; i < kNumOps; ++i) {
    const auto op = static_cast<Op>(i);
    SCOPED_TRACE(opName(op));
    signed_count += isSignedOp(op) ? 1 : 0;
    EXPECT_EQ(isStateOut(op), state_out.contains(op));
    EXPECT_EQ(isStateIn(op), state_in.contains(op));
    EXPECT_EQ(isStorageOut(op), storage_out.contains(op));
    EXPECT_EQ(isLoopPair(op), loop_pair.contains(op));
    EXPECT_EQ(isReserved(op), reserved.contains(op));
    EXPECT_EQ(isWiring(op), wiring.contains(op));
    EXPECT_EQ(isInstanceOp(op), instance.contains(op));
    EXPECT_EQ(driverCarriesNetProtection(op), net_prot.contains(op));
    EXPECT_EQ(isSignedOp(op), signed_ops.contains(op));
    EXPECT_EQ(
        signednessOf(op),
        signed_ops.contains(op) ? Signedness::kSigned : Signedness::kUnsigned);
    EXPECT_EQ(attributesSurviveLowering(op), survives_lowering.contains(op));
    EXPECT_EQ(isTriState(op), tri_state.contains(op));
  }
  EXPECT_EQ(signed_count, 7);
}

}  // namespace
}  // namespace syn::test
