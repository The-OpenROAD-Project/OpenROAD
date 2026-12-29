// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2022-2025, The OpenROAD Authors

#include "utl/Metrics.h"

#include <fnmatch.h>

#include <cstdint>
#include <list>
#include <regex>
#include <string>
#include <string_view>
#include <type_traits>
#include <variant>
#include <vector>

#include "boost/json.hpp"
#include "fmt/format.h"
#include "utl/Logger.h"

namespace {
void json_format_val(std::ostream& out,
                     boost::json::value const& val,
                     boost::json::serialize_options const& opts = {},
                     int depth = 0)
{
  if (val.is_object()) {
    auto const& map = val.get_object();
    if (map.empty()) {
      out << "{}";
      return;
    }
    out << "{\n";
    for (auto iter = map.begin(); iter != map.end(); ++iter) {
      out << std::string(depth + 1, '\t')
          << boost::json::serialize(iter->key(), opts) << ": ";
      json_format_val(out, iter->value(), opts, depth + 1);
      if (std::next(iter) != map.end()) {
        out << ",";
      }
      out << "\n";
    }
    out << std::string(depth, '\t') << "}";
  } else if (val.is_array()) {
    auto const& vec = val.get_array();
    if (vec.empty()) {
      out << "[]";
      return;
    }
    out << "[\n";
    for (std::size_t idx = 0; idx < vec.size(); ++idx) {
      out << std::string(depth + 1, '\t');
      json_format_val(out, vec[idx], opts, depth + 1);
      if (idx + 1 < vec.size()) {
        out << ",";
      }
      out << "\n";
    }
    out << std::string(depth, '\t') << "]";
  } else {
    out << boost::json::serialize(val, opts);
  }
}
}  // namespace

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
  pattern_regex_ = std::regex(pattern_);
}

bool MetricsPolicy::matching(const std::string& key)
{
  if (repeating_use_regex_) {
    return std::regex_match(key, pattern_regex_);
  }

  return pattern_ == key;
}

void MetricsPolicy::applyPolicy(std::list<MetricsEntry>& entries)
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
  Metrics copy = *this;
  logger_->addLoggerMetrics(&copy);

  auto metrics = copy.entries_;

  for (MetricsPolicy policy : policies_) {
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
  const boost::json::serialize_options serializer_opts{.allow_infinity_and_nan
                                                       = true};

  boost::json::object metrics;
  for (const auto& [key, value] : getProcessedMetrics()) {
    if (std::holds_alternative<int64_t>(value)) {
      metrics.insert_or_assign(key, std::get<int64_t>(value));
    } else if (std::holds_alternative<double>(value)) {
      metrics.insert_or_assign(key, std::get<double>(value));
    } else if (std::holds_alternative<std::string>(value)) {
      metrics.insert_or_assign(key, std::get<std::string>(value));
    }
  }

  std::stringstream json;
  json_format_val(json, metrics, serializer_opts);

  return json.str();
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

template <typename T>
T Metrics::get(std::string_view key_name) const
{
  const auto metric = getStageKey(key_name);
  for (const auto& [key, value] : getProcessedMetrics()) {
    if (metric == key) {
      if (std::holds_alternative<T>(value)) {
        return std::get<T>(value);
      }
      logger_->error(UTL,
                     206,
                     "Metric {} holds {} not {}.",
                     metric,
                     metricValueTypeName(value),
                     metricTypeName<T>());
    }
  }

  logger_->error(UTL, 207, "Could not find metric {}.", metric);
}

template int64_t Metrics::get<int64_t>(std::string_view) const;
template double Metrics::get<double>(std::string_view) const;
template std::string Metrics::get<std::string>(std::string_view) const;

}  // namespace utl
