// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026, The OpenROAD Authors

#include <cstdint>
#include <iterator>
#include <set>
#include <string>
#include <string_view>

#include "gtest/gtest.h"
#include "syn/lir/RegPinTypes.h"

namespace syn::test {
namespace {

using ::syn::lir::kNumRegOutputs;
using ::syn::lir::kNumRegPinTypes;
using ::syn::lir::RegOutput;
using ::syn::lir::regOutputName;
using ::syn::lir::regPinBit;
using ::syn::lir::RegPinType;
using ::syn::lir::regPinTypeName;

template <typename Enum, typename Fn>
void expectUniqueEnumNames(int count, Fn&& name_fn)
{
  std::set<std::string> names;
  for (int i = 0; i < count; ++i) {
    const std::string_view name = name_fn(static_cast<Enum>(i));
    ASSERT_FALSE(name.empty()) << i;
    EXPECT_NE(name, "?") << i;
    names.insert(std::string(name));
  }
  EXPECT_EQ(std::ssize(names), count);
  EXPECT_EQ(name_fn(static_cast<Enum>(count)), "?");
  // NOLINTNEXTLINE(clang-analyzer-optin.core.EnumCastOutOfRange)
  EXPECT_EQ(name_fn(static_cast<Enum>(255)), "?");
}

TEST(RegPinTypeTest, PinTypesOutputsBoundsAndMaskBits)
{
  expectUniqueEnumNames<RegPinType>(kNumRegPinTypes, regPinTypeName);
  EXPECT_EQ(regPinTypeName(RegPinType::kData), "data");
  EXPECT_EQ(regPinTypeName(RegPinType::kScanIn), "si");

  expectUniqueEnumNames<RegOutput>(kNumRegOutputs, regOutputName);
  EXPECT_EQ(regOutputName(RegOutput::kQ), "q");
  EXPECT_EQ(regOutputName(RegOutput::kQN), "qn");
  EXPECT_EQ(regOutputName(RegOutput::kScanOut), "so");

  for (int i = 0; i < kNumRegPinTypes; ++i) {
    EXPECT_EQ(regPinBit(static_cast<RegPinType>(i)),
              static_cast<uint16_t>(1u << static_cast<uint32_t>(i)));
  }
}

}  // namespace
}  // namespace syn::test
