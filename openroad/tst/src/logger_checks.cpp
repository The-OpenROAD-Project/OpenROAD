// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026, The OpenROAD Authors

#include "tst/logger_checks.h"

#include <atomic>
#include <cstddef>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <optional>
#include <string>
#include <string_view>
#include <system_error>

#include "gtest/gtest.h"
#include "utl/Logger.h"
#include "utl/Metrics.h"

namespace tst {

MetricsCapture::MetricsCapture(utl::Logger& logger) : logger_(logger)
{
  static std::atomic<int> next_id{0};
  path_ = ::testing::TempDir() + "tst_metrics_" + std::to_string(next_id++)
          + ".json";
  logger_.getMetrics()->addSink(path_);
}

MetricsCapture::~MetricsCapture()
{
  logger_.getMetrics()->removeSink(path_);
  std::error_code error;
  std::filesystem::remove(path_, error);
  if (error) {
    ADD_FAILURE() << "failed to remove metrics file " << path_ << ": "
                  << error.message();
  }
}

std::optional<std::string> MetricsCapture::value(std::string_view name)
{
  // Removing the sink flushes the recorded metrics to it.
  logger_.getMetrics()->removeSink(path_);
  logger_.getMetrics()->addSink(path_);

  std::ifstream file(path_);
  const std::string json((std::istreambuf_iterator<char>(file)),
                         std::istreambuf_iterator<char>());

  // Entries are written one per line as: "name": value
  const std::string key = "\"" + std::string(name) + "\": ";
  std::optional<std::string> result;
  for (size_t pos = json.find(key); pos != std::string::npos;
       pos = json.find(key, pos + key.size())) {
    const size_t start = pos + key.size();
    const size_t end = json.find_first_of(",\n", start);
    result = json.substr(start, end - start);
  }
  return result;
}

}  // namespace tst
