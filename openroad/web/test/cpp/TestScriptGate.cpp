// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026, The OpenROAD Authors

#include <chrono>
#include <future>
#include <vector>

#include "gtest/gtest.h"
#include "request_handler.h"

namespace web {
namespace {

using std::chrono::milliseconds;

constexpr milliseconds kBlocked{100};
constexpr milliseconds kDone{5000};

// A console command, entered like any request, keeps other requests out
// until it ends.
TEST(ScriptGateTest, CommandRefusesOtherRequests)
{
  ScriptGate gate;
  ASSERT_TRUE(gate.tryEnter());  // the command's own request
  gate.beginCommand();

  EXPECT_FALSE(gate.tryEnter());

  gate.endCommand();
  gate.leave();
  ASSERT_TRUE(gate.tryEnter());
  gate.leave();
}

// beginCommand waits out a request already in flight, such as a tile
// being drawn, before the command may change the db.
TEST(ScriptGateTest, CommandWaitsForInFlightRequest)
{
  ScriptGate gate;
  ASSERT_TRUE(gate.tryEnter());  // a tile request in flight
  ASSERT_TRUE(gate.tryEnter());  // the command's own request

  auto command = std::async(std::launch::async, [&gate] {
    gate.beginCommand();
    gate.endCommand();
    gate.leave();
  });
  EXPECT_EQ(command.wait_for(kBlocked), std::future_status::timeout);

  gate.leave();  // the tile request finishes
  EXPECT_EQ(command.wait_for(kDone), std::future_status::ready);
}

// Two commands from two browsers, both entered before either began, run
// without waiting on each other and report one closed/open pair.
TEST(ScriptGateTest, OverlappingCommandsNotifyOnce)
{
  ScriptGate gate;
  std::vector<bool> changes;
  gate.setOnChange(
      [&changes](const bool closed) { changes.push_back(closed); });

  ASSERT_TRUE(gate.tryEnter());
  ASSERT_TRUE(gate.tryEnter());
  std::promise<void> both_began;
  auto first = std::async(std::launch::async, [&gate, &both_began] {
    gate.beginCommand();
    both_began.get_future().wait();
    gate.endCommand();
    gate.leave();
  });
  // The first command waits for the second request, which is a command too.
  EXPECT_EQ(first.wait_for(kBlocked), std::future_status::timeout);

  gate.beginCommand();
  both_began.set_value();
  ASSERT_EQ(first.wait_for(kDone), std::future_status::ready);
  gate.endCommand();
  gate.leave();

  EXPECT_EQ(changes, (std::vector<bool>{true, false}));
}

// A command ending does not reopen a gate a startup script has closed.
TEST(ScriptGateTest, CommandEndKeepsScriptClosure)
{
  ScriptGate gate;
  ASSERT_TRUE(gate.tryEnter());
  gate.beginCommand();

  // The script closes the gate; close() waits for the command to finish.
  auto script = std::async(std::launch::async, [&gate] { gate.close(); });
  EXPECT_EQ(script.wait_for(kBlocked), std::future_status::timeout);

  gate.endCommand();
  gate.leave();
  EXPECT_EQ(script.wait_for(kDone), std::future_status::ready);
  EXPECT_FALSE(gate.tryEnter());

  gate.open();
  ASSERT_TRUE(gate.tryEnter());
  gate.leave();
}

// enter() blocks while a command runs and proceeds once it ends.
TEST(ScriptGateTest, EnterWaitsForCommand)
{
  ScriptGate gate;
  ASSERT_TRUE(gate.tryEnter());
  gate.beginCommand();

  auto waiter = std::async(std::launch::async, [&gate] {
    const bool entered = gate.enter();
    if (entered) {
      gate.leave();
    }
    return entered;
  });
  EXPECT_EQ(waiter.wait_for(kBlocked), std::future_status::timeout);

  gate.endCommand();
  gate.leave();
  ASSERT_EQ(waiter.wait_for(kDone), std::future_status::ready);
  EXPECT_TRUE(waiter.get());
}

}  // namespace
}  // namespace web
