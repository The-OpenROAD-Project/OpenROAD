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
}

MetricsCapture::~MetricsCapture()
{
  for (const auto& path : logger_.getMetrics()->removeAllSinks()) {
    std::error_code error;
    std::filesystem::remove(path, error);
    if (error) {
      ADD_FAILURE() << "failed to remove metrics file " << path << ": "
                    << error.message();
    }
  }
}

void MetricsCapture::addSink()
{
  static std::atomic<int> next_id{0};
  path_ = ::testing::TempDir() + "tst_metrics_" + std::to_string(next_id++)
          + ".json";
  logger_.getMetrics()->addSink(*path_);
}

std::optional<std::string> MetricsCapture::value(std::string_view name)
{
  const auto metric = logger_.getMetrics()->getMetric(name);
  if (!metric) {
    return {};
  }
  return metric->as<std::string>();
}

}  // namespace tst
