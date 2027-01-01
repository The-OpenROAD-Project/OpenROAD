// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2024, The OpenROAD Authors

#include <cstddef>
#include <cstdio>
#include <fstream>
#include <functional>
#include <iterator>
#include <optional>
#include <stdexcept>
#include <string>

#include "gtest/gtest.h"
#include "utl/Logger.h"

namespace utl {
namespace {

// Named constants, so etc/find_messages.py does not count these calls as
// message sites that reuse an ID.
constexpr int kWarningId = 30;
constexpr int kOtherWarningId = 31;
constexpr int kErrorId = 32;
constexpr int kOtherErrorId = 33;
// One past the largest message ID.
constexpr int kOutOfRangeId = 10000;

// Returns the metrics JSON that a logger writes after emit runs.
std::string writeMetrics(const std::string& filename,
                         const std::function<void(Logger&)>& emit)
{
  {
    // The destructor writes the metrics.
    Logger logger;
    logger.addMetricsSink(filename.c_str());
    emit(logger);
  }
  std::ifstream file(filename);
  std::string json((std::istreambuf_iterator<char>(file)),
                   std::istreambuf_iterator<char>());
  std::remove(filename.c_str());
  return json;
}

// Returns the value of key in the metrics JSON, if the key is there.
std::optional<std::string> metricValue(const std::string& json,
                                       const std::string& key)
{
  const std::string prefix = "\"" + key + "\": ";
  const size_t start = json.find(prefix);
  if (start == std::string::npos) {
    return std::nullopt;
  }
  const size_t begin = start + prefix.size();
  return json.substr(begin, json.find_first_of(",\n", begin) - begin);
}

}  // namespace

TEST(Utl, WarningMetrics)
{
  const std::string json
      = writeMetrics("test_metrics_warning_metrics.rpt", [](Logger& logger) {
          for (int i = 0; i < 10; i++) {
            logger.warn(utl::UTL, 20, "Test warning UTL-20.");
          }
          logger.warn(utl::UTL, 21, "Another test warning UTL-21.");
        });

  EXPECT_EQ(metricValue(json, "flow__warnings__count"), "11");
  EXPECT_EQ(metricValue(json, "flow__errors__count"), "0");
  EXPECT_EQ(metricValue(json, "flow__warnings__count:UTL-0020"), "10");
  EXPECT_EQ(metricValue(json, "flow__warnings__count:UTL-0021"), "1");
  EXPECT_EQ(metricValue(json, "flow__warnings__type_count"), "2");
}

TEST(Utl, SuppressedWarningsAreCountedButNotPrinted)
{
  std::string printed;
  const std::string json = writeMetrics(
      "test_metrics_suppressed_warnings.rpt", [&printed](Logger& logger) {
        logger.redirectStringBegin();
        for (int i = 0; i < 2; i++) {
          logger.warn(UTL, kWarningId, "Warning before suppression.");
        }
        logger.suppressMessage(UTL, kWarningId);
        for (int i = 0; i < 5; i++) {
          logger.warn(UTL, kWarningId, "Warning while suppressed.");
        }
        logger.unsuppressMessage(UTL, kWarningId);
        logger.warn(UTL, kWarningId, "Warning after unsuppression.");

        logger.suppressMessage(UTL, kOtherWarningId);
        for (int i = 0; i < 4; i++) {
          logger.warn(UTL, kOtherWarningId, "Always suppressed warning.");
        }
        printed = logger.redirectStringEnd();

        EXPECT_EQ(logger.getWarningCount(), 12);
      });

  EXPECT_EQ(printed,
            "[WARNING UTL-0030] Warning before suppression.\n"
            "[WARNING UTL-0030] Warning before suppression.\n"
            "[WARNING UTL-0030] Warning after unsuppression.\n");
  EXPECT_EQ(metricValue(json, "flow__warnings__count"), "12");
  EXPECT_EQ(metricValue(json, "flow__warnings__count:UTL-0030"), "8");
  EXPECT_EQ(metricValue(json, "flow__warnings__count:UTL-0031"), "4");
  EXPECT_EQ(metricValue(json, "flow__warnings__type_count"), "2");
}

TEST(Utl, WarningsPastThePrintLimitAreCounted)
{
  // logger_max_messages.tcl checks that printing still stops at the limit.
  const std::string json
      = writeMetrics("test_metrics_print_limit.rpt", [](Logger& logger) {
          for (int i = 0; i < 1500; i++) {
            logger.warn(UTL, kWarningId, "Repeated warning.");
          }
        });

  EXPECT_EQ(metricValue(json, "flow__warnings__count"), "1500");
  EXPECT_EQ(metricValue(json, "flow__warnings__count:UTL-0030"), "1500");
}

TEST(Utl, SuppressedErrorsAreCountedButNotPrinted)
{
  std::string printed;
  const std::string json = writeMetrics(
      "test_metrics_suppressed_errors.rpt", [&printed](Logger& logger) {
        logger.redirectStringBegin();
        logger.suppressMessage(UTL, kErrorId);
        // A suppressed error still throws, so callers can catch it.
        EXPECT_THROW(logger.error(UTL, kErrorId, "Suppressed error."),
                     std::runtime_error);
        EXPECT_THROW(logger.error(UTL, kOtherErrorId, "Reported error."),
                     std::runtime_error);
        printed = logger.redirectStringEnd();
      });

  EXPECT_EQ(printed, "[ERROR UTL-0033] Reported error.\n");
  EXPECT_EQ(metricValue(json, "flow__errors__count"), "2");
}

TEST(Utl, SuppressOutOfRangeIdErrors)
{
  Logger logger;
  EXPECT_THROW(logger.suppressMessage(UTL, kOutOfRangeId), std::runtime_error);
  EXPECT_THROW(logger.suppressMessage(UTL, -1), std::runtime_error);
  EXPECT_THROW(logger.unsuppressMessage(UTL, kOutOfRangeId),
               std::runtime_error);
  EXPECT_THROW(logger.unsuppressMessage(UTL, -1), std::runtime_error);
}

}  // namespace utl
