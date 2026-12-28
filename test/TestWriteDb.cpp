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

TEST(DesignTest, ReadDbPreservesStreamExceptionMask)
{
  Tech tech;
  Design design(&tech);

  std::istringstream failed;
  failed.exceptions(std::ios::badbit);
  failed.setstate(std::ios::failbit);
  EXPECT_THROW(design.readDb(failed), std::ios_base::failure);
  EXPECT_EQ(failed.exceptions(), std::ios::badbit);
  EXPECT_EQ(failed.rdstate(), std::ios::failbit);

  std::stringstream data;
  design.writeDb(data);
  data.exceptions(std::ios::badbit);
  design.readDb(data);
  EXPECT_EQ(data.exceptions(), std::ios::badbit);
}

}  // namespace
}  // namespace ord

// openroad_lib also links ABC's CLI main. Select the test entry point here.
int main(int argc, char** argv)
{
  testing::InitGoogleTest(&argc, argv);
  return RUN_ALL_TESTS();
}
