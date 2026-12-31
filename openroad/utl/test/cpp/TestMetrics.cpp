// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2024, The OpenROAD Authors

#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <iterator>
#include <limits>
#include <string>
#include <utility>
#include <vector>

#include "gtest/gtest.h"
#include "utl/Logger.h"

namespace utl {

TEST(Utl, WarningMetrics)
{
  // ARRANGE
  std::string metrics_filename = "test_metrics_warning_metrics.rpt";
  // The logger must be scoped to trigger the destructor which writes the
  // metrics
  {
    utl::Logger logger;
    logger.addMetricsSink(metrics_filename.c_str());

    // ACTION
    for (int i = 0; i < 10; i++) {
      logger.warn(utl::UTL, 20, "Test warning UTL-20.");
    }
    logger.warn(utl::UTL, 21, "Another test warning UTL-21.");
  }

  // ASSERT
  std::ifstream metrics_file(metrics_filename);
  ASSERT_TRUE(metrics_file.good());
  std::string content((std::istreambuf_iterator<char>(metrics_file)),
                      (std::istreambuf_iterator<char>()));

  // The output is a JSON string, which may be multi-line.
  // For simplicity, we'll just check for substrings.
  EXPECT_NE(content.find("\"flow__warnings__count\": 11"), std::string::npos);
  EXPECT_NE(content.find("\"flow__errors__count\": 0"), std::string::npos);
  EXPECT_NE(content.find("\"flow__warnings__count:UTL-0020\": 10"),
            std::string::npos);
  EXPECT_NE(content.find("\"flow__warnings__count:UTL-0021\": 1"),
            std::string::npos);
  EXPECT_NE(content.find("\"flow__warnings__type_count\": 2"),
            std::string::npos);

  // Clean up
  std::remove(metrics_filename.c_str());
}

TEST(Utl, FloatMetricsRoundTrip)
{
  const std::string metrics_filename = "test_metrics_float_roundtrip.rpt";
  const std::vector<std::pair<std::string, double>> values = {
      {"large_area", 3382067.81},
      {"class_area", 1231913.31},
      {"leakage_power", 9.91616e-06},
      {"one_third", 1.0 / 3.0},
      {"double_max", std::numeric_limits<double>::max()},
      {"double_min", std::numeric_limits<double>::min()},
      {"negative_zero", -0.0},
  };

  {
    utl::Logger logger;
    logger.addMetricsSink(metrics_filename.c_str());
    for (const auto& [name, value] : values) {
      logger.metric(name, value);
    }
    logger.metric("integer_count", 154246);
  }

  std::ifstream metrics_file(metrics_filename);
  ASSERT_TRUE(metrics_file.good());
  const std::string content((std::istreambuf_iterator<char>(metrics_file)),
                            std::istreambuf_iterator<char>());
  metrics_file.close();

  for (const auto& [name, value] : values) {
    const std::string prefix = "\"" + name + "\": ";
    const size_t pos = content.find(prefix);
    ASSERT_NE(pos, std::string::npos) << name;
    const size_t start = pos + prefix.size();
    const size_t end = content.find_first_of(",\n", start);
    const std::string token = content.substr(start, end - start);

    char* parse_end = nullptr;
    const double parsed = std::strtod(token.c_str(), &parse_end);
    ASSERT_EQ(parse_end, token.c_str() + token.size()) << name << ": " << token;
    EXPECT_EQ(parsed, value) << name << ": " << token;
    EXPECT_EQ(std::signbit(parsed), std::signbit(value))
        << name << ": " << token;
  }

  EXPECT_NE(content.find("\"integer_count\": 154246"), std::string::npos);

  std::remove(metrics_filename.c_str());
}

}  // namespace utl
