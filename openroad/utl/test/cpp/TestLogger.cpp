// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2024-2026, The OpenROAD Authors

#include <cmath>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <limits>
#include <stdexcept>
#include <string>

#include "boost/json.hpp"
#include "gtest/gtest.h"
#include "utl/Logger.h"
#include "utl/Metrics.h"

namespace utl {
namespace {

std::filesystem::path tempPath(const std::string& filename)
{
  return std::filesystem::path(testing::TempDir()) / filename;
}

std::string readFile(const std::filesystem::path& path)
{
  std::ifstream file(path);
  EXPECT_TRUE(file.good()) << "Failed to open " << path;
  return std::string((std::istreambuf_iterator<char>(file)),
                     (std::istreambuf_iterator<char>()));
}

boost::json::object parseJsonFile(const std::filesystem::path& path)
{
  const std::string content = readFile(path);
  boost::system::error_code ec;
  const boost::json::value parsed = boost::json::parse(content, ec);
  EXPECT_FALSE(ec) << "JSON parse error: " << ec.message() << "\n" << content;
  EXPECT_TRUE(parsed.is_object());
  return parsed.as_object();
}

TEST(Utl, WarningMetrics)
{
  const std::filesystem::path metrics_path
      = tempPath("test_logger_warning_metrics.json");
  std::filesystem::remove(metrics_path);

  // Scope the logger so its destructor triggers finalizeMetrics().
  {
    Logger logger;
    logger.getMetrics()->addSink(metrics_path.string());

    constexpr int kWarnIdA = 20;
    constexpr int kWarnIdB = 21;
    for (int i = 0; i < 10; i++) {
      logger.warn(UTL, kWarnIdA, "Test warning UTL-20.");
    }
    logger.warn(UTL, kWarnIdB, "Another test warning UTL-21.");
  }

  const boost::json::object obj = parseJsonFile(metrics_path);
  EXPECT_EQ(obj.at("flow__warnings__count").as_int64(), 11);
  EXPECT_EQ(obj.at("flow__errors__count").as_int64(), 0);
  EXPECT_EQ(obj.at("flow__warnings__count:UTL-0020").as_int64(), 10);
  EXPECT_EQ(obj.at("flow__warnings__count:UTL-0021").as_int64(), 1);
  EXPECT_EQ(obj.at("flow__warnings__type_count").as_int64(), 2);

  std::filesystem::remove(metrics_path);
}

TEST(LoggerMetrics, ConstructorMetricsFilenameWritesOnDestruction)
{
  const std::filesystem::path metrics_path
      = tempPath("test_logger_ctor_metrics.json");
  std::filesystem::remove(metrics_path);

  {
    Logger logger(nullptr, metrics_path.c_str());
    logger.metric("cells__count", 42);
    logger.metric("area__ratio", 0.75);
    logger.metric("design__name", std::string("gcd"));
  }

  const boost::json::object obj = parseJsonFile(metrics_path);
  EXPECT_EQ(obj.at("cells__count").as_int64(), 42);
  EXPECT_DOUBLE_EQ(obj.at("area__ratio").as_double(), 0.75);
  EXPECT_EQ(obj.at("design__name").as_string(), "gcd");
  EXPECT_EQ(obj.at("flow__warnings__count").as_int64(), 0);
  EXPECT_EQ(obj.at("flow__errors__count").as_int64(), 0);
  EXPECT_EQ(obj.at("flow__warnings__type_count").as_int64(), 0);

  std::filesystem::remove(metrics_path);
}

TEST(LoggerMetrics, MetricOverloadsStoreTypedValues)
{
  Logger logger;
  Metrics* metrics = logger.getMetrics();
  ASSERT_NE(metrics, nullptr);

  logger.metric("int_neg", -7);
  logger.metric("int64_big", int64_t{2307209767LL});
  logger.metric("uint_val", uint32_t{99});
  logger.metric("float_val", 1.5f);
  logger.metric("double_val", -3.25);
  logger.metric("double_nan", std::numeric_limits<double>::quiet_NaN());
  logger.metric("double_inf", std::numeric_limits<double>::infinity());
  logger.metric("double_ninf", -std::numeric_limits<double>::infinity());
  logger.metric("str_val", std::string("hello"));
  logger.metric("str_empty", std::string(""));

  EXPECT_EQ(metrics->get<int64_t>("int_neg"), -7);
  EXPECT_EQ(metrics->get<int64_t>("int64_big"), 2307209767LL);
  EXPECT_EQ(metrics->get<int64_t>("uint_val"), 99);
  EXPECT_DOUBLE_EQ(metrics->get<double>("float_val"), 1.5);
  EXPECT_DOUBLE_EQ(metrics->get<double>("double_val"), -3.25);
  EXPECT_TRUE(std::isnan(metrics->get<double>("double_nan")));
  EXPECT_TRUE(std::isinf(metrics->get<double>("double_inf")));
  EXPECT_GT(metrics->get<double>("double_inf"), 0.0);
  EXPECT_TRUE(std::isinf(metrics->get<double>("double_ninf")));
  EXPECT_LT(metrics->get<double>("double_ninf"), 0.0);
  EXPECT_EQ(metrics->get<std::string>("str_val"), "hello");
  EXPECT_EQ(metrics->get<std::string>("str_empty"), "");

  EXPECT_THROW(logger.metric("", 1), std::runtime_error);
  EXPECT_THROW(logger.metric("", 1.0), std::runtime_error);
  EXPECT_THROW(logger.metric("", std::string("val")), std::runtime_error);
}

TEST(LoggerMetrics, AddLoggerMetricsTracksWarningsAndErrorsOnly)
{
  Logger logger;
  constexpr int kInfoId = 30;
  constexpr int kMinWarnId = 0;
  constexpr int kUtlWarnId = 20;
  constexpr int kMaxWarnId = 9999;
  constexpr int kOrdWarnId = 5;
  constexpr int kResetWarnId = 25;
  constexpr int kUtlErrId = 40;
  constexpr int kOrdErrId = 6;

  logger.info(UTL, kInfoId, "Info message should not be counted as warning.");
  logger.warn(UTL, kMinWarnId, "Min message ID warning.");
  logger.warn(UTL, kUtlWarnId, "First UTL warning.");
  logger.warn(UTL, kUtlWarnId, "Second UTL warning.");
  logger.warn(UTL, kMaxWarnId, "Max message ID warning.");
  logger.warn(ORD, kOrdWarnId, "ORD warning.");
  logger.warn(UTL, kResetWarnId, "Warning later reset by unsuppress.");
  logger.unsuppressMessage(UTL, kResetWarnId);
  EXPECT_THROW(logger.error(UTL, kUtlErrId, "First error."),
               std::runtime_error);
  EXPECT_THROW(logger.error(ORD, kOrdErrId, "Second error."),
               std::runtime_error);

  EXPECT_EQ(logger.getWarningCount(), 6);

  Metrics* metrics = logger.getMetrics();
  EXPECT_EQ(metrics->get<int64_t>("flow__warnings__count"), 6);
  EXPECT_EQ(metrics->get<int64_t>("flow__errors__count"), 2);
  EXPECT_EQ(metrics->get<int64_t>("flow__warnings__type_count"), 4);
  EXPECT_EQ(metrics->get<int64_t>("flow__warnings__count:UTL-0000"), 1);
  EXPECT_EQ(metrics->get<int64_t>("flow__warnings__count:UTL-0020"), 2);
  EXPECT_EQ(metrics->get<int64_t>("flow__warnings__count:UTL-9999"), 1);
  EXPECT_EQ(metrics->get<int64_t>("flow__warnings__count:ORD-0005"), 1);

  EXPECT_THROW(metrics->get<int64_t>("flow__warnings__count:UTL-0025"),
               std::runtime_error);
  EXPECT_THROW(metrics->get<int64_t>("flow__warnings__count:UTL-0030"),
               std::runtime_error);
  EXPECT_THROW(metrics->get<int64_t>("flow__warnings__count:UTL-0040"),
               std::runtime_error);
  EXPECT_THROW(metrics->get<int64_t>("flow__warnings__count:ORD-0006"),
               std::runtime_error);
}

TEST(LoggerMetrics, FinalizeMetricsFlushesOnlyOnce)
{
  const std::filesystem::path metrics_path
      = tempPath("test_logger_finalize_once.json");
  std::filesystem::remove(metrics_path);

  {
    Logger logger(nullptr, metrics_path.c_str());
    logger.metric("before_finalize", 1);
    logger.finalizeMetrics();

    logger.metric("after_finalize", 2);
    logger.finalizeMetrics();
  }

  const boost::json::object obj = parseJsonFile(metrics_path);
  EXPECT_EQ(obj.at("before_finalize").as_int64(), 1);
  EXPECT_FALSE(obj.contains("after_finalize"));

  std::filesystem::remove(metrics_path);
}

TEST(LoggerMetrics, ActiveStageDoesNotPrefixLoggerMetrics)
{
  const std::filesystem::path metrics_path
      = tempPath("test_logger_active_stage.json");
  std::filesystem::remove(metrics_path);

  {
    Logger logger(nullptr, metrics_path.c_str());
    logger.getMetrics()->pushStage("stage__{}");
    logger.metric("value", 7);
    constexpr int kStageWarnId = 22;
    logger.warn(UTL, kStageWarnId, "Warning while stage is active.");

    // Mid-stage queries and JSON also keep flow__* logger metrics unprefixed.
    const auto warn_entry
        = logger.getMetrics()->getMetric("flow__warnings__count");
    ASSERT_TRUE(warn_entry.has_value());
    EXPECT_EQ(warn_entry->key, "flow__warnings__count");
    EXPECT_EQ(warn_entry->as<int64_t>(), 1);
    EXPECT_FALSE(logger.getMetrics()->has("stage__flow__warnings__count"));
  }

  const boost::json::object obj = parseJsonFile(metrics_path);
  EXPECT_EQ(obj.at("stage__value").as_int64(), 7);
  EXPECT_EQ(obj.at("flow__warnings__count").as_int64(), 1);
  EXPECT_EQ(obj.at("flow__warnings__count:UTL-0022").as_int64(), 1);
  EXPECT_EQ(obj.at("flow__warnings__type_count").as_int64(), 1);
  EXPECT_FALSE(obj.contains("stage__flow__warnings__count"));

  std::filesystem::remove(metrics_path);
}

}  // namespace
}  // namespace utl
