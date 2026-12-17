// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026, The OpenROAD Authors

#include <ios>
#include <sstream>

#include "db/infra/frTime.h"
#include "gtest/gtest.h"

namespace drt {
namespace {

TEST(FrTimeTest, PrintingRestoresTheStreamFormat)
{
  std::ostringstream os;
  const std::ios_base::fmtflags flags = os.flags();
  const std::streamsize precision = os.precision();
  const char fill = os.fill();

  os << frTime();

  EXPECT_FALSE(os.str().empty());
  EXPECT_EQ(os.flags(), flags);
  EXPECT_EQ(os.precision(), precision);
  EXPECT_EQ(os.fill(), fill);
}

}  // namespace
}  // namespace drt
