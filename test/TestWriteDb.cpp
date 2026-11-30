// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026, The OpenROAD Authors

#include <gtest/gtest.h>

#include <ios>
#include <ostream>
#include <sstream>

#include "ord/Design.h"
#include "ord/Tech.h"

namespace ord {
namespace {

TEST(DesignTest, WriteDbPreservesStreamExceptionMask)
{
  Tech tech;
  Design design(&tech);

  std::ostringstream output;
  output.exceptions(std::ios::eofbit);
  design.writeDb(output);
  EXPECT_FALSE(output.str().empty());
  EXPECT_EQ(output.exceptions(), std::ios::eofbit);

  std::stringbuf read_only(std::ios::in);
  std::ostream rejected(&read_only);
  EXPECT_THROW(design.writeDb(rejected), std::ios_base::failure);
  EXPECT_TRUE(rejected.bad());
  EXPECT_EQ(rejected.exceptions(), std::ios::goodbit);
}

}  // namespace
}  // namespace ord
