// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2022-2025, The OpenROAD Authors

#pragma once

#include <cstdint>
#include <list>
#include <optional>
#include <regex>
#include <stack>
#include <string>
#include <string_view>
#include <type_traits>
#include <variant>
#include <vector>

namespace utl {

class Logger;

using MetricValue = std::variant<int64_t, double, std::string>;

struct MetricsEntry
{
  std::string key;
  MetricValue value;

  void report(Logger* logger, std::optional<size_t> key_width = {}) const;

  template <typename T>
  std::optional<T> as() const;
};

template <>
std::optional<std::string> MetricsEntry::as<std::string>() const;
template <>
std::optional<double> MetricsEntry::as<double>() const;
template <>
std::optional<int64_t> MetricsEntry::as<int64_t>() const;

enum class MetricsPolicyType
{
  KeepFirst,
  KeepLast,
  Remove
};

class MetricsPolicy
{
 public:
  MetricsPolicy(const std::string& key_pattern,
                MetricsPolicyType policy,
                bool repeating_use_regex);

  void applyPolicy(std::list<MetricsEntry>& entries) const;

  static std::vector<MetricsPolicy> makeDefaultPolicies();

 private:
  MetricsPolicyType policy_;
  std::string pattern_;
  bool repeating_use_regex_;
  std::regex pattern_regex_;
  bool matching(const std::string& key) const;
};

class Metrics
{
 public:
  Metrics(Logger* logger);

  void flush() const;
  void report(const std::string& filter = "") const;

  template <typename T>
  void record(std::string_view key, const T& value)
  {
    if constexpr (std::is_integral_v<T>) {
      recordEntry(key, MetricValue(static_cast<int64_t>(value)));
    } else if constexpr (std::is_floating_point_v<T>) {
      recordEntry(key, MetricValue(static_cast<double>(value)));
    } else {
      recordEntry(key, MetricValue(std::string(value)));
    }
  }

  template <typename T>
  T get(std::string_view key_name) const;

  std::optional<MetricsEntry> getMetric(std::string_view key_name) const;

  bool has(std::string_view key_name) const;

  const std::list<MetricsEntry>& getMetrics() const { return entries_; }
  std::list<MetricsEntry> getProcessedMetrics(const std::string& filter
                                              = "") const;

  void setStage(std::string_view format);
  void clearStage();
  void pushStage(std::string_view format);
  std::string popStage();

  std::string getStageKey(std::string_view key) const;

  void addSink(std::string_view filename);
  void removeSink(std::string_view filename);
  std::vector<std::string> removeAllSinks();
  std::string assembleJSON() const;

  void addPolicy(const MetricsPolicy& policy);

 private:
  void validateStageFormat(std::string_view format) const;
  void recordEntry(std::string_view key, MetricValue value);

  Logger* logger_;

  std::vector<std::string> sinks_;
  std::stack<std::string> stages_;

  std::list<MetricsEntry> entries_;
  std::vector<MetricsPolicy> policies_;
};

}  // namespace utl
