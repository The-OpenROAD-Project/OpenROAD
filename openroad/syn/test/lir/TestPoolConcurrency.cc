// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026, The OpenROAD Authors

// Multi-threaded tests of the design-wide pools (ConstPool, NameInterner,
// LibCellTable, OperatorPool), tagged "tsan" for --config=tsan
// --test_tag_filters=tsan.

#include <cstddef>
#include <cstdint>
#include <string>
#include <thread>
#include <vector>

#include "absl/strings/str_cat.h"
#include "gtest/gtest.h"
#include "helpers/TestLiberty.h"
#include "sta/Liberty.hh"
#include "syn/lir/ConstPool.h"
#include "syn/lir/Ids.h"
#include "syn/lir/LibCellTable.h"
#include "syn/lir/NameInterner.h"
#include "syn/lir/Op.h"
#include "syn/lir/OperatorPool.h"
#include "syn/lir/OperatorSpec.h"

namespace syn::test {
namespace {

using ::syn::lir::ConstId;
using ::syn::lir::ConstPool;
using ::syn::lir::LibCellId;
using ::syn::lir::LibCellTable;
using ::syn::lir::NameId;
using ::syn::lir::NameInterner;
using ::syn::lir::Op;
using ::syn::lir::OperatorPool;
using ::syn::lir::OpOperand;
using ::syn::lir::OpSpec;
using ::syn::lir::OpSpecId;
using ::syn::lir::TableMode;

TEST(ConstPoolTest, ParallelLookupsInReadOnlyMode)
{
  ConstPool pool;
  pool.setMode(TableMode::kExclusiveWrite);
  constexpr int kCount = 5000;
  std::vector<ConstId> ids;
  ids.reserve(kCount);
  for (int i = 0; i < kCount; ++i) {
    ids.push_back(pool.internUint(32, static_cast<uint64_t>(i)));
  }
  pool.setMode(TableMode::kReadOnly);
  std::vector<std::thread> threads;
  threads.reserve(8);
  for (int t = 0; t < 8; ++t) {
    threads.emplace_back([&] {
      for (int i = 0; i < kCount; ++i) {
        const auto u = static_cast<uint64_t>(i);
        ASSERT_EQ(pool.get(ids[i]).toUint64(), u);
        ASSERT_EQ(pool.internUint(32, u), ids[i]);
      }
    });
  }
  for (std::thread& thread : threads) {
    thread.join();
  }
}

// Every thread interns the same pooled constants in its
// own order; all agree on the ids and each constant is stored once.
TEST(ConstPoolTest, ConcurrentInterningAgrees)
{
  constexpr int kThreads = 8;
  constexpr int kCount = 5000;
  ConstPool pool;
  pool.setMode(TableMode::kConcurrentWrite);
  std::vector<std::vector<ConstId>> ids(kThreads);
  std::vector<std::thread> threads;
  threads.reserve(kThreads);
  for (int t = 0; t < kThreads; ++t) {
    threads.emplace_back([&, t] {
      for (int k = 0; k < kCount; ++k) {
        const int i = (k * 7919 + t * 104729) % kCount;
        ids[t].push_back(pool.internUint(40, static_cast<uint64_t>(i)));
      }
    });
  }
  for (std::thread& thread : threads) {
    thread.join();
  }
  pool.setMode(TableMode::kReadOnly);
  EXPECT_EQ(pool.size(), static_cast<size_t>(kCount));
  for (int t = 0; t < kThreads; ++t) {
    for (int k = 0; k < kCount; ++k) {
      const int i = (k * 7919 + t * 104729) % kCount;
      const auto u = static_cast<uint64_t>(i);
      ASSERT_EQ(pool.internUint(40, u), ids[t][k]);
      ASSERT_EQ(pool.get(ids[t][k]).toUint64(), u);
    }
  }
}

TEST(NameInternerTest, ConcurrentInterningAgrees)
{
  constexpr int kThreads = 4;
  constexpr int kNames = 5000;
  NameInterner names;
  names.setMode(TableMode::kConcurrentWrite);
  std::vector<std::vector<NameId>> ids(kThreads);
  std::vector<std::thread> threads;
  threads.reserve(kThreads);
  for (int t = 0; t < kThreads; ++t) {
    threads.emplace_back([&, t] {
      // Every thread interns the same names, in a different order.
      for (int k = 0; k < kNames; ++k) {
        const int i = (k * 7919 + t * 104729) % kNames;
        ids[t].push_back(names.intern(absl::StrCat("n", i)));
      }
    });
  }
  for (std::thread& thread : threads) {
    thread.join();
  }
  EXPECT_EQ(names.size(), static_cast<size_t>(kNames));
  names.setMode(TableMode::kReadOnly);
  for (int i = 0; i < kNames; ++i) {
    const NameId id = names.find(absl::StrCat("n", i));
    ASSERT_TRUE(id.isValid());
    EXPECT_EQ(names.name(id), absl::StrCat("n", i));
  }
  for (int t = 0; t < kThreads; ++t) {
    for (int k = 0; k < kNames; ++k) {
      const int i = (k * 7919 + t * 104729) % kNames;
      ASSERT_EQ(ids[t][k], names.find(absl::StrCat("n", i)));
    }
  }
}

TEST(NameInternerTest, ParallelLookupsInReadOnlyMode)
{
  NameInterner names;
  names.setMode(TableMode::kExclusiveWrite);
  constexpr int kNames = 5000;
  std::vector<NameId> ids;
  ids.reserve(kNames);
  for (int i = 0; i < kNames; ++i) {
    ids.push_back(names.intern(absl::StrCat("n", i)));
  }
  names.setMode(TableMode::kReadOnly);
  constexpr int kThreads = 8;
  std::vector<std::thread> threads;
  threads.reserve(kThreads);
  for (int t = 0; t < kThreads; ++t) {
    threads.emplace_back([&] {
      for (int i = 0; i < kNames; ++i) {
        const std::string text = absl::StrCat("n", i);
        ASSERT_EQ(names.name(ids[i]), text);
        ASSERT_EQ(names.find(text), ids[i]);
        ASSERT_EQ(names.intern(text), ids[i]);
      }
    });
  }
  for (std::thread& thread : threads) {
    thread.join();
  }
  names.setMode(TableMode::kExclusiveWrite);
}

// Every thread interns the same cells in its own order; all agree on the ids
// and each cell is stored once.
TEST(LibCellTableTest, ConcurrentInterningAgrees)
{
  constexpr int kThreads = 8;
  constexpr int kCells = 500;
  TestLiberty lib("test_lib", "test.lib");
  std::vector<sta::LibertyCell*> cells;
  cells.reserve(kCells);
  for (int i = 0; i < kCells; ++i) {
    // The builder is not thread-safe: the cells are made up front.
    cells.push_back(lib.combinational(absl::StrCat("BUF_", i), {"A"}, {"Y"}));
  }
  LibCellTable table;
  table.setMode(TableMode::kConcurrentWrite);
  std::vector<std::vector<LibCellId>> ids(kThreads);
  std::vector<std::thread> threads;
  threads.reserve(kThreads);
  for (int t = 0; t < kThreads; ++t) {
    threads.emplace_back([&, t] {
      for (int k = 0; k < kCells; ++k) {
        const int i = (k * 7919 + t * 104729) % kCells;
        ids[t].push_back(table.intern(cells[i]));
        // Reads interleave with the other threads' writes.
        ASSERT_EQ(table.cell(ids[t].back()), cells[i]);
      }
    });
  }
  for (std::thread& thread : threads) {
    thread.join();
  }
  table.setMode(TableMode::kReadOnly);
  EXPECT_EQ(table.size(), static_cast<size_t>(kCells));
  for (int t = 0; t < kThreads; ++t) {
    for (int k = 0; k < kCells; ++k) {
      const int i = (k * 7919 + t * 104729) % kCells;
      ASSERT_EQ(table.find(cells[i]), ids[t][k]);
    }
  }
}

// Every thread interns the same operator specs in its own order; all agree on
// the ids and each spec is stored once.
TEST(OperatorPoolConcurrencyTest, ConcurrentInterningAgrees)
{
  auto adder_spec = [](int width) {
    OpSpec spec;
    spec.op = Op::kAdd;
    spec.result_width = width;
    spec.operands = {OpOperand{.width = width}, OpOperand{.width = width}};
    return spec;
  };
  constexpr int kThreads = 8;
  constexpr int kSpecs = 2000;
  OperatorPool pool;
  pool.setMode(TableMode::kConcurrentWrite);
  std::vector<std::vector<OpSpecId>> ids(kThreads);
  std::vector<std::thread> threads;
  threads.reserve(kThreads);
  for (int t = 0; t < kThreads; ++t) {
    threads.emplace_back([&, t] {
      for (int k = 0; k < kSpecs; ++k) {
        const int width = 1 + (k * 7919 + t * 104729) % kSpecs;
        ids[t].push_back(pool.intern(adder_spec(width)));
        // Reads interleave with the other threads' writes.
        ASSERT_EQ(pool.get(ids[t].back()).result_width, width);
      }
    });
  }
  for (std::thread& thread : threads) {
    thread.join();
  }
  pool.setMode(TableMode::kReadOnly);
  EXPECT_EQ(pool.size(), static_cast<size_t>(kSpecs));
  for (int t = 0; t < kThreads; ++t) {
    for (int k = 0; k < kSpecs; ++k) {
      const int width = 1 + (k * 7919 + t * 104729) % kSpecs;
      ASSERT_EQ(pool.intern(adder_spec(width)), ids[t][k]);
    }
  }
}

}  // namespace
}  // namespace syn::test
