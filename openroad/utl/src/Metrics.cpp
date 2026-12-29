// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2022-2025, The OpenROAD Authors

#include "utl/Metrics.h"

#include <fnmatch.h>

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <fstream>
#include <iterator>
#include <list>
#include <optional>
#include <ranges>
#include <regex>
#include <sstream>
#include <stack>
#include <string>
#include <string_view>
#include <type_traits>
#include <utility>
#include <variant>
#include <vector>

#include "boost/json.hpp"
#include "fmt/format.h"
#include "utl/Logger.h"

namespace utl {

namespace {

template <typename T>
constexpr std::string_view metricTypeName()
{
  if constexpr (std::is_same_v<T, int64_t>) {
    return "int64_t";
  } else if constexpr (std::is_same_v<T, double>) {
    return "double";
  } else {
    static_assert(std::is_same_v<T, std::string>, "Unsupported metric type");
    return "string";
  }
}

std::string_view metricValueTypeName(const MetricValue& value)
{
  return std::visit(
      [](const auto& v) { return metricTypeName<std::decay_t<decltype(v)>>(); },
      value);
}

}  // namespace

void MetricsEntry::report(utl::Logger* logger,
                          std::optional<size_t> key_width) const
{
  const std::string key_print
      = fmt::format("{:<{}}", key, key_width.value_or(0));

  if (std::holds_alternative<int64_t>(value)) {
    logger->report("{}: {}", key_print, std::get<int64_t>(value));
  } else if (std::holds_alternative<double>(value)) {
    logger->report("{}: {:.6f}", key_print, std::get<double>(value));
  } else if (std::holds_alternative<std::string>(value)) {
    logger->report("{}: {}", key_print, std::get<std::string>(value));
  }
}

MetricsPolicy::MetricsPolicy(const std::string& key_pattern,
                             MetricsPolicyType policy,
                             bool repeating_use_regex)
    : policy_(policy),
      pattern_(key_pattern),
      repeating_use_regex_(repeating_use_regex)
{
  if (repeating_use_regex_) {
    pattern_regex_ = std::regex(pattern_);
  }
}

bool MetricsPolicy::matching(const std::string& key) const
{
  if (repeating_use_regex_) {
    return std::regex_match(key, pattern_regex_);
  }

  return pattern_ == key;
}

void MetricsPolicy::applyPolicy(std::list<MetricsEntry>& entries) const
{
  switch (policy_) {
    case MetricsPolicyType::KeepFirst: {
      bool matched = false;
      auto iter = entries.begin();
      while (iter != entries.end()) {
        auto copy_iter = iter;
        iter++;
        if (matching(copy_iter->key)) {
          if (matched) {
            entries.erase(copy_iter);
          }
          matched = true;
        }
      }
      break;
    }

    case MetricsPolicyType::KeepLast: {
      bool matched = false;
      std::list<MetricsEntry>::iterator last;
      for (auto iter = entries.begin(); iter != entries.end(); iter++) {
        if (matching(iter->key)) {
          if (matched) {
            entries.erase(last);
          }
          last = iter;
          matched = true;
        }
      }
      break;
    }

    case MetricsPolicyType::Remove: {
      auto iter = entries.begin();
      while (iter != entries.end()) {
        auto copy_iter = iter;
        iter++;
        if (matching(copy_iter->key)) {
          entries.erase(copy_iter);
        }
      }
      break;
    }
  }
}

std::vector<MetricsPolicy> MetricsPolicy::makeDefaultPolicies()
{
  return {
      // Examples of Metrics policy to appy before writing JSON file
      //
      // MetricsPolicy(".*::.*", MetricsPolicyType::Remove, true),
      // MetricsPolicy("placeopt_pre__.*", MetricsPolicyType::Remove, true),
      // MetricsPolicy("detailedroute__.*", MetricsPolicyType::KeepLast, true)
  };
}

//////////////////////////////////////////////////////////

Metrics::Metrics(Logger* logger) : logger_(logger)
{
  policies_ = MetricsPolicy::makeDefaultPolicies();
}

void Metrics::flush() const
{
  const std::string json = assembleJSON();

  for (const std::string& sink_path : sinks_) {
    std::ofstream sink_file(sink_path);
    if (sink_file) {
      sink_file << json;
    } else {
      logger_->warn(UTL, 10, "Unable to open {} to write metrics", sink_path);
    }
  }
}

std::list<MetricsEntry> Metrics::getProcessedMetrics(
    const std::string& filter) const
{
  Metrics copy(logger_);
  if (!stages_.empty()) {
    copy.setStage(stages_.top());
  }
  copy.entries_ = entries_;

  logger_->addLoggerMetrics(&copy);

  auto metrics = std::move(copy.entries_);

  for (const MetricsPolicy& policy : policies_) {
    policy.applyPolicy(metrics);
  }

  if (!filter.empty()) {
    metrics.remove_if([&filter](const MetricsEntry& entry) {
      return fnmatch(filter.c_str(), entry.key.c_str(), 0) != 0;
    });
  }

  return metrics;
}

void Metrics::report(const std::string& filter) const
{
  const auto metrics = getProcessedMetrics(filter);

  size_t max_key = 0;
  for (const auto& metric : metrics) {
    max_key = std::max(max_key, metric.key.length());
  }

  for (const auto& metric : metrics) {
    metric.report(logger_, max_key);
  }
}

std::string Metrics::assembleJSON() const
{
  boost::json::object metrics;
  for (const auto& [key, value] : getProcessedMetrics()) {
    std::visit(
        [&](const auto& v) {
          if constexpr (std::is_same_v<std::decay_t<decltype(v)>, double>) {
            if (std::isnan(v)) {
              metrics.insert_or_assign(key, "NaN");
            } else if (std::isinf(v)) {
              metrics.insert_or_assign(key, v < 0 ? "-Infinity" : "Infinity");
            } else {
              metrics.insert_or_assign(key, v);
            }
          } else {
            metrics.insert_or_assign(key, v);
          }
        },
        value);
  }

  std::ostringstream json;
  json << "{\n";
  for (auto iter = metrics.begin(); iter != metrics.end(); ++iter) {
    json << '\t' << boost::json::serialize(iter->key()) << ": "
         << boost::json::serialize(iter->value());
    if (std::next(iter) != metrics.end()) {
      json << ',';
    }
    json << '\n';
  }
  json << '}';

  return json.str();
}

void Metrics::validateStageFormat(const std::string_view format) const
{
  std::string sample_a;
  std::string sample_b;
  try {
    sample_a = fmt::format(FMT_RUNTIME(format), "a");
    sample_b = fmt::format(FMT_RUNTIME(format), "b");
  } catch (const fmt::format_error& e) {
    logger_->error(
        UTL, 208, "Invalid metrics stage format '{}': {}", format, e.what());
  }
  if (sample_a == sample_b) {
    logger_->error(
        UTL,
        209,
        "Metrics stage format '{}' must contain a '{{}}' placeholder.",
        format);
  }
}

void Metrics::recordEntry(const std::string_view key, MetricValue value)
{
  if (key.empty()) {
    logger_->error(UTL, 210, "Metric key cannot be empty.");
  }
  entries_.push_back({getStageKey(key), std::move(value)});
}

std::string Metrics::getStageKey(std::string_view key) const
{
  std::string metric;
  if (stages_.empty()) {
    metric = key;
  } else {
    metric = fmt::format(FMT_RUNTIME(stages_.top()), key);
  }
  return metric;
}

void Metrics::setStage(std::string_view format)
{
  validateStageFormat(format);
  if (stages_.empty()) {
    stages_.emplace(format);
  } else {
    stages_.top() = format;
  }
}

void Metrics::clearStage()
{
  std::stack<std::string> new_stack;
  stages_.swap(new_stack);
}

void Metrics::pushStage(std::string_view format)
{
  validateStageFormat(format);
  stages_.emplace(format);
}

std::string Metrics::popStage()
{
  if (!stages_.empty()) {
    std::string stage = stages_.top();
    stages_.pop();
    return stage;
  }
  return "";
}

void Metrics::addSink(std::string_view metrics_filename)
{
  if (metrics_filename.empty()) {
    logger_->error(UTL, 211, "Metrics filename cannot be empty.");
  }
  sinks_.emplace_back(metrics_filename);
}

void Metrics::removeSink(std::string_view metrics_filename)
{
  auto metrics_file = std::ranges::find(sinks_, metrics_filename);
  if (metrics_file == sinks_.end()) {
    logger_->error(UTL, 11, "{} is not a metrics file", metrics_filename);
  }
  flush();

  sinks_.erase(metrics_file);
}

void Metrics::addPolicy(const MetricsPolicy& policy)
{
  policies_.push_back(policy);
}

template <typename T>
T Metrics::get(std::string_view key_name) const
{
  const auto metric = getStageKey(key_name);
  const auto processed = getProcessedMetrics();
  for (const std::string_view& check_name :
       {std::string_view(metric), key_name}) {
    for (const auto& [key, value] : std::views::reverse(processed)) {
      if (check_name == key) {
        if (std::holds_alternative<T>(value)) {
          return std::get<T>(value);
        }
        logger_->error(UTL,
                       206,
                       "Metric {} holds {} not {}.",
                       check_name,
                       metricValueTypeName(value),
                       metricTypeName<T>());
      }
    }
  }

  logger_->error(UTL, 207, "Could not find metric {}.", key_name);
}

template int64_t Metrics::get<int64_t>(std::string_view) const;
template double Metrics::get<double>(std::string_view) const;
template std::string Metrics::get<std::string>(std::string_view) const;

}  // namespace utl
