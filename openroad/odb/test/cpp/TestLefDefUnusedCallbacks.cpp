// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026, The OpenROAD Authors

#include <cstdio>
#include <fstream>
#include <sstream>
#include <string>

#include "defrReader.hpp"
#include "gtest/gtest.h"
#include "lefrReader.hpp"

namespace odb {
namespace {

constexpr const char* kMinimalLef = R"(VERSION 5.8 ;
UNITS DATABASE MICRONS 1000 ; END UNITS
MANUFACTURINGGRID 0.005 ;
FIXEDMASK ;
SITE CORE CLASS CORE ; SIZE 0.4 BY 2.0 ; END CORE
LAYER M1 TYPE ROUTING ; DIRECTION HORIZONTAL ; PITCH 0.2 ; WIDTH 0.1 ; END M1
MACRO INV SIZE 0.4 BY 2.0 ; END INV
END LIBRARY
)";

constexpr const char* kMinimalDef = R"(VERSION 5.8 ;
DESIGN top ;
UNITS DISTANCE MICRONS 1000 ;
DIEAREA ( 0 0 ) ( 100 100 ) ;
COMPONENTS 1 ; - u1 INV ; END COMPONENTS
NETS 1 ; - n1 ( u1 A ) ; END NETS
END DESIGN
)";

struct UnusedState
{
  int ptr_calls = 0;
  int null_calls = 0;
};

template <typename CallbackType>
int recordUnused(CallbackType /*type*/, void* data, void* user_data)
{
  auto* state = static_cast<UnusedState*>(user_data);
  ++(data != nullptr ? state->ptr_calls : state->null_calls);
  return 0;
}

std::string writeTemp(const std::string& name, const char* content)
{
  const std::string path = testing::TempDir() + "/" + name;
  std::ofstream(path) << content;
  return path;
}

int parseFile(const std::string& path, bool is_def, void* user_data)
{
  FILE* f = std::fopen(path.c_str(), "r");
  if (f == nullptr) {
    return -1;
  }
  const int status = is_def ? DefParser::defrRead(f, path.c_str(), user_data, 1)
                            : LefParser::lefrRead(f, path.c_str(), user_data);
  std::fclose(f);
  return status;
}

std::string captureReport(const std::string& name, void (*printer)(FILE*))
{
  const std::string path = testing::TempDir() + "/" + name;
  if (FILE* f = std::fopen(path.c_str(), "w"); f != nullptr) {
    printer(f);
    std::fclose(f);
  }
  std::ostringstream ss;
  ss << std::ifstream(path).rdbuf();
  return ss.str();
}

TEST(LefDefUnusedCallbacks, LefUnusedCallbacks)
{
  const std::string path = writeTemp("unused.lef", kMinimalLef);
  LefParser::lefrClear();
  ASSERT_EQ(LefParser::lefrInitSession(1), 0);

  LefParser::lefrSetRegisterUnusedCallbacks();
  EXPECT_EQ(parseFile(path, false, nullptr), 0);
  const std::string report
      = captureReport("unused_lef.log", LefParser::lefrPrintUnusedCallbacks);
  EXPECT_NE(report.find("Site 1"), std::string::npos);
  EXPECT_NE(report.find("Layer 1"), std::string::npos);
  EXPECT_NE(report.find("Macro 1"), std::string::npos);
  EXPECT_NE(report.find("Units 1"), std::string::npos);

  UnusedState state;
  LefParser::lefrSetUnusedCallbacks(
      recordUnused<LefParser::lefrCallbackType_e>);
  EXPECT_EQ(parseFile(path, false, &state), 0);
  EXPECT_GT(state.ptr_calls, 0);
  EXPECT_GT(state.null_calls, 0);

  state = {};
  LefParser::lefrSetUnusedCallbacks(nullptr);
  EXPECT_EQ(parseFile(path, false, &state), 0);
  EXPECT_EQ(state.ptr_calls + state.null_calls, 0);
  LefParser::lefrClear();
}

TEST(LefDefUnusedCallbacks, DefUnusedCallbacks)
{
  const std::string path = writeTemp("unused.def", kMinimalDef);
  DefParser::defrClear();
  ASSERT_EQ(DefParser::defrInitSession(1), 0);

  DefParser::defrSetRegisterUnusedCallbacks();
  EXPECT_EQ(parseFile(path, true, nullptr), 0);
  const std::string report
      = captureReport("unused_def.log", DefParser::defrPrintUnusedCallbacks);
  EXPECT_NE(report.find("Units"), std::string::npos);
  EXPECT_NE(report.find("DieArea"), std::string::npos);
  EXPECT_NE(report.find("Component"), std::string::npos);
  EXPECT_NE(report.find("Net"), std::string::npos);

  UnusedState state;
  DefParser::defrSetUnusedCallbacks(
      recordUnused<DefParser::defrCallbackType_e>);
  EXPECT_EQ(parseFile(path, true, &state), 0);
  EXPECT_GT(state.ptr_calls, 0);
  EXPECT_GT(state.null_calls, 0);

  state = {};
  DefParser::defrSetUnusedCallbacks(nullptr);
  EXPECT_EQ(parseFile(path, true, &state), 0);
  EXPECT_EQ(state.ptr_calls + state.null_calls, 0);
  DefParser::defrClear();
}

}  // namespace
}  // namespace odb
