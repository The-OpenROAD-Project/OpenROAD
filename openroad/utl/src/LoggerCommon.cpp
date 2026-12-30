// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2022-2025, The OpenROAD Authors

#include "LoggerCommon.h"

#include <algorithm>
#include <cctype>
#include <cstddef>
#include <cstdint>
#include <regex>
#include <stdexcept>
#include <string>
#include <string_view>

#include "utl/Logger.h"
#include "utl/Metrics.h"

#ifndef BAZEL
namespace ord {
// Defined in OpenRoad.i
utl::Logger* getLogger();
}  // namespace ord
#endif

namespace utl {

#ifdef BAZEL
static Logger* getLogger()
{
  return Logger::defaultLogger();
}
#else
using ord::getLogger;
#endif

void report(const char* msg)
{
  Logger* logger = getLogger();
  logger->report(msg);
}

void info(utl::ToolId tool, int id, const char* msg)
{
  Logger* logger = getLogger();
  logger->info(tool, id, "{}", msg);
}

void warn(utl::ToolId tool, int id, const char* msg)
{
  Logger* logger = getLogger();
  logger->warn(tool, id, "{}", msg);
}

void error(utl::ToolId tool, int id, const char* msg)
{
  Logger* logger = getLogger();
  logger->error(tool, id, "{}", msg);
}

void critical(utl::ToolId tool, int id, const char* msg)
{
  Logger* logger = getLogger();
  logger->critical(tool, id, "{}", msg);
}

namespace {

std::string_view toStringView(const char* str)
{
  return str != nullptr ? std::string_view(str) : std::string_view{};
}

}  // namespace

void open_metrics(const char* metrics_filename)
{
  Logger* logger = getLogger();
  logger->getMetrics()->addSink(toStringView(metrics_filename));
}

void close_metrics(const char* metrics_filename)
{
  Logger* logger = getLogger();
  logger->getMetrics()->removeSink(toStringView(metrics_filename));
}

void metric(const char* metric, const char* value)
{
  Logger* logger = getLogger();
  if (value == nullptr) {
    logger->error(UTL, 213, "Metric value cannot be null.");
  }
  logger->metric(toStringView(metric), std::string(value));
}

void metric_integer(const char* metric, int64_t value)
{
  Logger* logger = getLogger();
  logger->metric(toStringView(metric), value);
}

void metric_float(const char* metric, const double value)
{
  Logger* logger = getLogger();
  logger->metric(toStringView(metric), value);
}

void metric_float(const char* metric, const char* value)
{
  Logger* logger = getLogger();
  const std::string_view metric_name = toStringView(metric);
  bool valid = false;
  double parsed = 0.0;
  if (value != nullptr) {
    const std::string str(value);
    try {
      size_t pos = 0;
      parsed = std::stod(str, &pos);
      valid = std::all_of(str.begin() + static_cast<std::ptrdiff_t>(pos),
                          str.end(),
                          [](unsigned char ch) { return std::isspace(ch); });
    } catch (const std::invalid_argument&) {
      valid = false;
    } catch (const std::out_of_range&) {
      valid = false;
    }
  }
  if (!valid) {
    logger->error(UTL,
                  212,
                  "Invalid float value '{}' for metric '{}'.",
                  toStringView(value),
                  metric_name);
  }
  logger->metric(metric_name, parsed);
}

void set_metrics_stage(const char* fmt)
{
  Logger* logger = getLogger();
  logger->getMetrics()->setStage(toStringView(fmt));
}

void clear_metrics_stage()
{
  Logger* logger = getLogger();
  logger->getMetrics()->clearStage();
}

void push_metrics_stage(const char* fmt)
{
  Logger* logger = getLogger();
  logger->getMetrics()->pushStage(toStringView(fmt));
}

std::string pop_metrics_stage()
{
  Logger* logger = getLogger();
  return logger->getMetrics()->popStage();
}

void report_metrics(const char* filter)
{
  Logger* logger = getLogger();
  logger->getMetrics()->report(std::string(toStringView(filter)));
}

void add_metrics_policy(const char* key_pattern,
                        const char* policy,
                        const bool repeating_use_regex)
{
  Logger* logger = getLogger();
  const std::string_view pattern = toStringView(key_pattern);
  if (pattern.empty()) {
    logger->error(UTL, 215, "Metrics policy pattern cannot be empty.");
  }

  const std::string_view policy_raw = toStringView(policy);
  std::string normalized(policy_raw);
  std::ranges::transform(normalized, normalized.begin(), [](unsigned char ch) {
    return static_cast<char>(std::tolower(ch));
  });

  MetricsPolicyType policy_type = MetricsPolicyType::Remove;
  if (normalized == "keep_first" || normalized == "keepfirst") {
    policy_type = MetricsPolicyType::KeepFirst;
  } else if (normalized == "keep_last" || normalized == "keeplast") {
    policy_type = MetricsPolicyType::KeepLast;
  } else if (normalized == "remove") {
    policy_type = MetricsPolicyType::Remove;
  } else {
    logger->error(UTL,
                  214,
                  "Invalid metrics policy '{}'. Expected 'keep_first', "
                  "'keep_last', or 'remove'.",
                  policy_raw);
  }

  try {
    logger->getMetrics()->addPolicy(
        MetricsPolicy(std::string(pattern), policy_type, repeating_use_regex));
  } catch (const std::regex_error&) {
    logger->error(UTL, 216, "Invalid metrics policy regex '{}'.", pattern);
  }
}

std::string get_metric_string(const char* metric)
{
  Logger* logger = getLogger();
  return logger->getMetrics()->get<std::string>(toStringView(metric));
}

int64_t get_metric_integer(const char* metric)
{
  Logger* logger = getLogger();
  return logger->getMetrics()->get<int64_t>(toStringView(metric));
}

double get_metric_float(const char* metric)
{
  Logger* logger = getLogger();
  return logger->getMetrics()->get<double>(toStringView(metric));
}

bool has_metric(const char* metric)
{
  Logger* logger = getLogger();
  return logger->getMetrics()->has(toStringView(metric));
}

void suppress_message(utl::ToolId tool, int id)
{
  Logger* logger = getLogger();
  logger->suppressMessage(tool, id);
}

void unsuppress_message(utl::ToolId tool, int id)
{
  Logger* logger = getLogger();
  logger->unsuppressMessage(tool, id);
}

}  // namespace utl
