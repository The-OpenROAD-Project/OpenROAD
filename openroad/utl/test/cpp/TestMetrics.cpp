// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2024-2026, The OpenROAD Authors

#include <cmath>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <limits>
#include <list>
#include <regex>
#include <stdexcept>
#include <string>
#include <vector>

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

boost::json::object parseJson(const std::string& json_str)
{
  boost::system::error_code ec;
  const boost::json::value parsed = boost::json::parse(json_str, ec);
  EXPECT_FALSE(ec) << "JSON parse error: " << ec.message() << "\n" << json_str;
  EXPECT_TRUE(parsed.is_object());
  return parsed.as_object();
}

TEST(MetricsEntryTest, ReportFormatsAllTypesWithAndWithoutWidth)
{
  Logger logger;

  const MetricsEntry int_entry{.key = "cnt", .value = int64_t{-42}};
  const MetricsEntry dbl_entry{.key = "ratio", .value = 1.2345678};
  const MetricsEntry str_entry{
      .key = "msg",
      .value = std::string("a {braced} value"),
  };

  logger.redirectStringBegin();
  int_entry.report(&logger);
  dbl_entry.report(&logger);
  str_entry.report(&logger);
  const std::string unaligned = logger.redirectStringEnd();
  EXPECT_EQ(unaligned, "cnt: -42\nratio: 1.23457\nmsg: a {braced} value\n");

  logger.redirectStringBegin();
  int_entry.report(&logger, 8);
  dbl_entry.report(&logger, 8);
  str_entry.report(&logger, 8);
  const std::string aligned = logger.redirectStringEnd();
  EXPECT_EQ(aligned,
            "cnt     : -42\nratio   : 1.23457\nmsg     : a {braced} value\n");
}

TEST(MetricsEntryTest, AsConversions)
{
  const MetricsEntry int_entry{.key = "i", .value = int64_t{-42}};
  const MetricsEntry dbl_entry{.key = "d", .value = 2.5};
  const MetricsEntry str_entry{.key = "s", .value = std::string("hello")};

  EXPECT_EQ(int_entry.as<int64_t>(), -42);
  const auto int_as_dbl = int_entry.as<double>();
  ASSERT_TRUE(int_as_dbl.has_value());
  EXPECT_DOUBLE_EQ(*int_as_dbl, -42.0);
  EXPECT_EQ(int_entry.as<std::string>(), "-42");

  EXPECT_FALSE(dbl_entry.as<int64_t>().has_value());
  const auto dbl_as_dbl = dbl_entry.as<double>();
  ASSERT_TRUE(dbl_as_dbl.has_value());
  EXPECT_DOUBLE_EQ(*dbl_as_dbl, 2.5);
  EXPECT_EQ(dbl_entry.as<std::string>(), "2.5");

  EXPECT_FALSE(str_entry.as<int64_t>().has_value());
  EXPECT_FALSE(str_entry.as<double>().has_value());
  EXPECT_EQ(str_entry.as<std::string>(), "hello");
}

TEST(MetricsTest, RecordAndGetAllTypesAndDuplicateKeys)
{
  Logger logger;
  Metrics metrics(&logger);

  metrics.record("int_neg", int64_t{-1});
  metrics.record("int_max", std::numeric_limits<int64_t>::max());
  metrics.record("int_min", std::numeric_limits<int64_t>::min());
  metrics.record("dbl_val", 12.5);
  metrics.record("dbl_nan", std::numeric_limits<double>::quiet_NaN());
  metrics.record("dbl_inf", std::numeric_limits<double>::infinity());
  metrics.record("dbl_ninf", -std::numeric_limits<double>::infinity());
  metrics.record("str_empty", std::string(""));
  metrics.record("str_val", std::string("openroad"));

  EXPECT_EQ(metrics.getMetrics().size(), 9);
  EXPECT_EQ(metrics.get<int64_t>("int_neg"), -1);
  EXPECT_EQ(metrics.get<int64_t>("int_max"),
            std::numeric_limits<int64_t>::max());
  EXPECT_EQ(metrics.get<int64_t>("int_min"),
            std::numeric_limits<int64_t>::min());
  EXPECT_DOUBLE_EQ(metrics.get<double>("dbl_val"), 12.5);
  EXPECT_TRUE(std::isnan(metrics.get<double>("dbl_nan")));
  EXPECT_TRUE(std::isinf(metrics.get<double>("dbl_inf")));
  EXPECT_GT(metrics.get<double>("dbl_inf"), 0.0);
  EXPECT_TRUE(std::isinf(metrics.get<double>("dbl_ninf")));
  EXPECT_LT(metrics.get<double>("dbl_ninf"), 0.0);
  EXPECT_EQ(metrics.get<std::string>("str_empty"), "");
  EXPECT_EQ(metrics.get<std::string>("str_val"), "openroad");

  // Re-recording a key updates what get() and assembleJSON() return.
  metrics.record("dup", int64_t{1});
  metrics.record("dup", int64_t{2});
  EXPECT_EQ(metrics.get<int64_t>("dup"), 2);
  EXPECT_EQ(parseJson(metrics.assembleJSON()).at("dup").as_int64(), 2);

  // Overwriting a key with a new type is reflected by both get() and JSON.
  metrics.record("dup", std::string("latest"));
  EXPECT_EQ(metrics.get<std::string>("dup"), "latest");
  EXPECT_THROW(metrics.get<int64_t>("dup"), std::runtime_error);
  EXPECT_EQ(parseJson(metrics.assembleJSON()).at("dup").as_string(), "latest");
}

TEST(MetricsTest, GetConversionsTypeMismatchAndMissingKey)
{
  Logger logger;
  Metrics metrics(&logger);

  metrics.record("i", int64_t{5});
  metrics.record("d", 2.5);
  metrics.record("s", std::string("abc"));

  // Compatible conversions succeed.
  EXPECT_DOUBLE_EQ(metrics.get<double>("i"), 5.0);
  EXPECT_EQ(metrics.get<std::string>("i"), "5");
  EXPECT_EQ(metrics.get<std::string>("d"), "2.5");

  auto expectErrorContains = [&](auto&& fn,
                                 const std::string& expected_code,
                                 const std::string& expected_msg) {
    logger.redirectStringBegin();
    try {
      fn();
      FAIL() << "Expected std::runtime_error with " << expected_code;
    } catch (const std::runtime_error& e) {
      EXPECT_EQ(std::string(e.what()), expected_code);
    }
    const std::string output = logger.redirectStringEnd();
    EXPECT_NE(output.find(expected_msg), std::string::npos) << output;
  };

  expectErrorContains([&] { (void) metrics.get<int64_t>("d"); },
                      "UTL-0206",
                      "holds double not int64_t");
  expectErrorContains([&] { (void) metrics.get<int64_t>("s"); },
                      "UTL-0206",
                      "holds string not int64_t");
  expectErrorContains([&] { (void) metrics.get<double>("s"); },
                      "UTL-0206",
                      "holds string not double");

  expectErrorContains([&] { (void) metrics.get<int64_t>("missing"); },
                      "UTL-0207",
                      "Could not find metric missing");
  expectErrorContains([&] { (void) metrics.get<double>("missing"); },
                      "UTL-0207",
                      "Could not find metric missing");
  expectErrorContains([&] { (void) metrics.get<std::string>("missing"); },
                      "UTL-0207",
                      "Could not find metric missing");
}

TEST(MetricsTest, StageStackLifecycle)
{
  Logger logger;
  Metrics metrics(&logger);

  // Empty stack behavior.
  EXPECT_EQ(metrics.getStageKey("metric"), "metric");
  EXPECT_EQ(metrics.popStage(), "");
  metrics.clearStage();
  EXPECT_EQ(metrics.getStageKey("metric"), "metric");

  // setStage on empty stack pushes; setStage on non-empty replaces top.
  metrics.setStage("s1__{}");
  EXPECT_EQ(metrics.getStageKey("metric"), "s1__metric");
  metrics.setStage("s2__{}");
  EXPECT_EQ(metrics.getStageKey("metric"), "s2__metric");
  EXPECT_EQ(metrics.popStage(), "s2__{}");
  EXPECT_EQ(metrics.popStage(), "");

  // Nested pushStage, setStage replacing only top, and popStage restoring.
  metrics.pushStage("outer__{}");
  metrics.pushStage("inner__{}_units");
  metrics.record("area", int64_t{100});
  EXPECT_EQ(metrics.get<int64_t>("area"), 100);

  metrics.setStage("replaced__{}");
  EXPECT_EQ(metrics.getStageKey("x"), "replaced__x");
  EXPECT_EQ(metrics.popStage(), "replaced__{}");
  EXPECT_EQ(metrics.getStageKey("x"), "outer__x");
  EXPECT_EQ(metrics.popStage(), "outer__{}");
  EXPECT_EQ(metrics.getStageKey("x"), "x");
  EXPECT_EQ(metrics.get<int64_t>("inner__area_units"), 100);

  // clearStage empties a multi-level stack.
  metrics.pushStage("a__{}");
  metrics.pushStage("b__{}");
  metrics.clearStage();
  EXPECT_EQ(metrics.popStage(), "");
  EXPECT_EQ(metrics.getStageKey("k"), "k");

  // Valid formats with escaped braces or positional index.
  metrics.setStage("{{lit}}__{}");
  EXPECT_EQ(metrics.getStageKey("k"), "{lit}__k");
  metrics.setStage("{0}__{0}");
  EXPECT_EQ(metrics.getStageKey("k"), "k__k");
}

TEST(MetricsTest, InvalidStageFormatsRejectedWithoutMutatingStack)
{
  Logger logger;
  Metrics metrics(&logger);
  metrics.pushStage("valid__{}");

  const std::vector<std::string> bad_syntax = {
      "unclosed_{",
      "stray_}",
      "{}__{}",
      "{:d}",
      "{1}",
  };
  for (const std::string& fmt_str : bad_syntax) {
    EXPECT_THROW(metrics.setStage(fmt_str), std::runtime_error) << fmt_str;
    EXPECT_THROW(metrics.pushStage(fmt_str), std::runtime_error) << fmt_str;
    EXPECT_EQ(metrics.getStageKey("k"), "valid__k") << fmt_str;
  }

  const std::vector<std::string> missing_placeholder = {
      "",
      "plain_stage",
      "escaped_{{}}",
      "{:.0}",
  };
  for (const std::string& fmt_str : missing_placeholder) {
    EXPECT_THROW(metrics.setStage(fmt_str), std::runtime_error) << fmt_str;
    EXPECT_THROW(metrics.pushStage(fmt_str), std::runtime_error) << fmt_str;
    EXPECT_EQ(metrics.getStageKey("k"), "valid__k") << fmt_str;
  }

  EXPECT_EQ(metrics.popStage(), "valid__{}");
  EXPECT_EQ(metrics.popStage(), "");
}

TEST(MetricsTest, RejectsEmptyKeyAndEmptyOrUnknownSink)
{
  Logger logger;
  Metrics metrics(&logger);

  EXPECT_THROW(metrics.record("", int64_t{1}), std::runtime_error);
  EXPECT_THROW(metrics.record("", 1.5), std::runtime_error);
  EXPECT_THROW(metrics.record("", std::string("val")), std::runtime_error);
  EXPECT_TRUE(metrics.getMetrics().empty());

  EXPECT_THROW(metrics.addSink(""), std::runtime_error);
  EXPECT_THROW(metrics.removeSink(""), std::runtime_error);
  EXPECT_THROW(metrics.removeSink("not_registered.json"), std::runtime_error);
}

TEST(MetricsTest, SinksFlushRemoveAndUnwritableSinkWarns)
{
  const std::filesystem::path sink_a = tempPath("test_metrics_sink_a.json");
  const std::filesystem::path sink_b = tempPath("test_metrics_sink_b.json");
  const std::filesystem::path bad_sink
      = tempPath("nonexistent_subdir_for_metrics_test") / "metrics.json";
  std::filesystem::remove(sink_a);
  std::filesystem::remove(sink_b);

  Logger logger;
  Metrics metrics(&logger);
  metrics.addSink(sink_a.string());
  metrics.addSink(sink_b.string());

  metrics.record("k1", int64_t{10});
  metrics.flush();
  EXPECT_EQ(parseJson(readFile(sink_a)).at("k1").as_int64(), 10);
  EXPECT_EQ(parseJson(readFile(sink_b)).at("k1").as_int64(), 10);

  // removeSink flushes before removing sink_a.
  metrics.record("k2", int64_t{20});
  metrics.removeSink(sink_a.string());
  EXPECT_EQ(parseJson(readFile(sink_a)).at("k2").as_int64(), 20);
  EXPECT_EQ(parseJson(readFile(sink_b)).at("k2").as_int64(), 20);

  // Removing sink_a again fails.
  EXPECT_THROW(metrics.removeSink(sink_a.string()), std::runtime_error);

  // Subsequent flush updates sink_b only.
  metrics.record("k3", int64_t{30});
  metrics.flush();
  EXPECT_FALSE(parseJson(readFile(sink_a)).contains("k3"));
  EXPECT_EQ(parseJson(readFile(sink_b)).at("k3").as_int64(), 30);

  // Unwritable sink warns (UTL-0010) without aborting other sinks.
  const int warnings_before = logger.getWarningCount();
  metrics.addSink(bad_sink.string());
  metrics.record("k4", int64_t{40});
  metrics.flush();
  EXPECT_EQ(logger.getWarningCount(), warnings_before + 1);
  EXPECT_EQ(parseJson(readFile(sink_b)).at("k4").as_int64(), 40);

  // removeAllSinks flushes remaining sinks, clears them, and returns their
  // paths.
  metrics.record("k5", int64_t{50});
  const auto removed = metrics.removeAllSinks();
  EXPECT_EQ(removed.size(), 2);
  EXPECT_EQ(parseJson(readFile(sink_b)).at("k5").as_int64(), 50);
  EXPECT_TRUE(metrics.removeAllSinks().empty());

  std::filesystem::remove(sink_a);
  std::filesystem::remove(sink_b);
}

TEST(MetricsTest, ProcessedMetricsAndReportFilteringAndAlignment)
{
  Logger logger;
  Metrics metrics(&logger);

  metrics.record("a", int64_t{1});
  metrics.record("alpha__long", 2.5);
  metrics.record("beta__name", std::string("top"));

  const auto all = metrics.getProcessedMetrics();
  // 3 recorded + 3 flow__* logger metrics.
  EXPECT_EQ(all.size(), 6);

  const auto alpha_only = metrics.getProcessedMetrics("alpha__*");
  ASSERT_EQ(alpha_only.size(), 1);
  EXPECT_EQ(alpha_only.front().key, "alpha__long");

  const auto a_glob = metrics.getProcessedMetrics("a*");
  EXPECT_EQ(a_glob.size(), 2);

  EXPECT_TRUE(metrics.getProcessedMetrics("nomatch*").empty());
  EXPECT_TRUE(metrics.getProcessedMetrics("[unclosed").empty());

  // report() aligns keys to the max key width of the filtered set.
  logger.redirectStringBegin();
  metrics.report("a*");
  const std::string filtered_report = logger.redirectStringEnd();
  EXPECT_EQ(filtered_report, "a          : 1\nalpha__long: 2.5\n");

  logger.redirectStringBegin();
  metrics.report("nomatch*");
  EXPECT_EQ(logger.redirectStringEnd(), "");

  // Logger flow__* metrics stay unprefixed even while a stage is active.
  metrics.pushStage("stage__{}");
  logger.redirectStringBegin();
  metrics.report();
  const std::string staged_report = logger.redirectStringEnd();
  EXPECT_NE(staged_report.find("flow__warnings__count"), std::string::npos);
  EXPECT_EQ(staged_report.find("stage__flow__warnings__count"),
            std::string::npos);

  const boost::json::object staged_json = parseJson(metrics.assembleJSON());
  EXPECT_TRUE(staged_json.contains("flow__warnings__count"));
  EXPECT_FALSE(staged_json.contains("stage__flow__warnings__count"));
  EXPECT_TRUE(metrics.getProcessedMetrics("stage__flow__*").empty());
}

TEST(MetricsTest, AssembleJsonEscapesSpecialCharactersInKeysAndValues)
{
  Logger logger;
  Metrics metrics(&logger);

  const std::string quotes_val = "say \"hello\" and 'world'";
  const std::string slash_val = R"(C:\dir\sub\file\\end)";
  const std::string ws_val = "line1\nline2\r\n\ttabbed";
  const std::string ctrl_val = std::string("ctrl\x01\x08\x0c\x1f", 8);
  const std::string nul_val = std::string("before\0after", 12);
  const std::string json_like_val = R"({"nested": [1, 2, true, null]})";
  const std::string utf8_val = "width=10\xC2\xB5m, R=5\xCE\xA9";

  const std::string key_quotes = "key\"with\"quotes";
  const std::string key_slash = R"(key\with\backslash)";
  const std::string key_newline = "key\nwith\tcontrols";
  const std::string key_braces = "key:{with}[json],chars";

  metrics.record("quotes", quotes_val);
  metrics.record("slash", slash_val);
  metrics.record("ws", ws_val);
  metrics.record("ctrl", ctrl_val);
  metrics.record("nul", nul_val);
  metrics.record("json_like", json_like_val);
  metrics.record("utf8", utf8_val);
  metrics.record(key_quotes, int64_t{1});
  metrics.record(key_slash, int64_t{2});
  metrics.record(key_newline, int64_t{3});
  metrics.record(key_braces, std::string("ok"));
  metrics.record("f_nan", std::numeric_limits<double>::quiet_NaN());
  metrics.record("f_inf", std::numeric_limits<double>::infinity());
  metrics.record("f_ninf", -std::numeric_limits<double>::infinity());

  const std::string json = metrics.assembleJSON();

  // Verify raw escaping tokens are present and structure has no trailing comma.
  EXPECT_NE(json.find("\\\"hello\\\""), std::string::npos);
  EXPECT_NE(json.find("\\\\dir\\\\sub"), std::string::npos);
  EXPECT_NE(json.find("line1\\nline2\\r\\n\\ttabbed"), std::string::npos);
  EXPECT_NE(json.find("\\u0001"), std::string::npos);
  EXPECT_NE(json.find("\\u0000"), std::string::npos);
  EXPECT_NE(json.find("\"key\\\"with\\\"quotes\""), std::string::npos);
  EXPECT_EQ(json.find(",\n}"), std::string::npos);

  // Parse back with Boost.JSON and assert exact round-trip equality.
  const boost::json::object obj = parseJson(json);
  EXPECT_EQ(std::string(obj.at("quotes").as_string()), quotes_val);
  EXPECT_EQ(std::string(obj.at("slash").as_string()), slash_val);
  EXPECT_EQ(std::string(obj.at("ws").as_string()), ws_val);
  EXPECT_EQ(std::string(obj.at("ctrl").as_string()), ctrl_val);
  EXPECT_EQ(std::string(obj.at("nul").as_string()), nul_val);
  EXPECT_EQ(std::string(obj.at("json_like").as_string()), json_like_val);
  EXPECT_EQ(std::string(obj.at("utf8").as_string()), utf8_val);
  EXPECT_EQ(obj.at(key_quotes).as_int64(), 1);
  EXPECT_EQ(obj.at(key_slash).as_int64(), 2);
  EXPECT_EQ(obj.at(key_newline).as_int64(), 3);
  EXPECT_EQ(std::string(obj.at(key_braces).as_string()), "ok");
  EXPECT_EQ(std::string(obj.at("f_nan").as_string()), "NaN");
  EXPECT_EQ(std::string(obj.at("f_inf").as_string()), "Infinity");
  EXPECT_EQ(std::string(obj.at("f_ninf").as_string()), "-Infinity");
}

TEST(MetricsPolicyTest, KeepFirstLiteralAndRegex)
{
  std::list<MetricsEntry> entries = {
      {.key = "other", .value = int64_t{0}},
      {.key = "dup", .value = int64_t{1}},
      {.key = "mid", .value = int64_t{2}},
      {.key = "dup", .value = int64_t{3}},
      {.key = "dup", .value = int64_t{4}},
  };
  MetricsPolicy literal_policy("dup", MetricsPolicyType::KeepFirst, false);
  literal_policy.applyPolicy(entries);

  ASSERT_EQ(entries.size(), 3);
  auto it = entries.begin();
  EXPECT_EQ(it->key, "other");
  EXPECT_EQ(std::get<int64_t>(it->value), 0);
  ++it;
  EXPECT_EQ(it->key, "dup");
  EXPECT_EQ(std::get<int64_t>(it->value), 1);
  ++it;
  EXPECT_EQ(it->key, "mid");
  EXPECT_EQ(std::get<int64_t>(it->value), 2);

  std::list<MetricsEntry> regex_entries = {
      {.key = "pre__a", .value = int64_t{1}},
      {.key = "keep", .value = int64_t{2}},
      {.key = "pre__b", .value = int64_t{3}},
      {.key = "pre__c", .value = int64_t{4}},
  };
  MetricsPolicy regex_policy("pre__.*", MetricsPolicyType::KeepFirst, true);
  regex_policy.applyPolicy(regex_entries);

  ASSERT_EQ(regex_entries.size(), 2);
  EXPECT_EQ(regex_entries.front().key, "pre__a");
  EXPECT_EQ(regex_entries.back().key, "keep");
}

TEST(MetricsPolicyTest, KeepLastLiteralAndRegex)
{
  std::list<MetricsEntry> entries = {
      {.key = "dup", .value = int64_t{1}},
      {.key = "other", .value = int64_t{2}},
      {.key = "dup", .value = int64_t{3}},
      {.key = "dup", .value = int64_t{4}},
  };
  MetricsPolicy literal_policy("dup", MetricsPolicyType::KeepLast, false);
  literal_policy.applyPolicy(entries);

  ASSERT_EQ(entries.size(), 2);
  EXPECT_EQ(entries.front().key, "other");
  EXPECT_EQ(entries.back().key, "dup");
  EXPECT_EQ(std::get<int64_t>(entries.back().value), 4);

  std::list<MetricsEntry> regex_entries = {
      {.key = "stage__1", .value = int64_t{10}},
      {.key = "stage__2", .value = int64_t{20}},
      {.key = "other", .value = int64_t{30}},
      {.key = "stage__3", .value = int64_t{40}},
  };
  MetricsPolicy regex_policy("stage__.*", MetricsPolicyType::KeepLast, true);
  regex_policy.applyPolicy(regex_entries);

  ASSERT_EQ(regex_entries.size(), 2);
  EXPECT_EQ(regex_entries.front().key, "other");
  EXPECT_EQ(regex_entries.back().key, "stage__3");
  EXPECT_EQ(std::get<int64_t>(regex_entries.back().value), 40);
}

TEST(MetricsPolicyTest, RemoveLiteralRegexAndMetacharacters)
{
  std::list<MetricsEntry> entries = {
      {.key = "keep", .value = int64_t{1}},
      {.key = "drop", .value = int64_t{2}},
      {.key = "drop", .value = int64_t{3}},
      {.key = "keep2", .value = int64_t{4}},
  };
  MetricsPolicy remove_literal("drop", MetricsPolicyType::Remove, false);
  remove_literal.applyPolicy(entries);
  ASSERT_EQ(entries.size(), 2);
  EXPECT_EQ(entries.front().key, "keep");
  EXPECT_EQ(entries.back().key, "keep2");

  // Literal mode must not compile pattern as regex (handles unclosed '[').
  std::list<MetricsEntry> meta_entries = {
      {.key = "cell[0", .value = int64_t{1}},
      {.key = "cell0", .value = int64_t{2}},
  };
  MetricsPolicy meta_literal("cell[0", MetricsPolicyType::Remove, false);
  meta_literal.applyPolicy(meta_entries);
  ASSERT_EQ(meta_entries.size(), 1);
  EXPECT_EQ(meta_entries.front().key, "cell0");

  // Regex mode removes all matching entries and rejects invalid regexes.
  std::list<MetricsEntry> regex_entries = {
      {.key = "tmp::1", .value = int64_t{1}},
      {.key = "keep", .value = int64_t{2}},
      {.key = "tmp::2", .value = int64_t{3}},
  };
  MetricsPolicy remove_regex(".*::.*", MetricsPolicyType::Remove, true);
  remove_regex.applyPolicy(regex_entries);
  ASSERT_EQ(regex_entries.size(), 1);
  EXPECT_EQ(regex_entries.front().key, "keep");

  EXPECT_THROW(MetricsPolicy("[unclosed", MetricsPolicyType::Remove, true),
               std::regex_error);
  EXPECT_TRUE(MetricsPolicy::makeDefaultPolicies().empty());
}

TEST(MetricsTest, AddPolicyAppliesDuringProcessingGetReportAndJson)
{
  Logger logger;
  Metrics metrics(&logger);

  metrics.addPolicy(
      MetricsPolicy("first_only", MetricsPolicyType::KeepFirst, false));
  metrics.addPolicy(
      MetricsPolicy("stage__.*", MetricsPolicyType::KeepLast, true));
  metrics.addPolicy(MetricsPolicy("drop__.*", MetricsPolicyType::Remove, true));

  metrics.record("first_only", int64_t{10});
  metrics.record("first_only", int64_t{20});
  metrics.record("stage__a", int64_t{1});
  metrics.record("stage__b", int64_t{2});
  metrics.record("drop__x", int64_t{99});
  metrics.record("keep", std::string("yes"));

  // Raw recorded entries remain untouched.
  EXPECT_EQ(metrics.getMetrics().size(), 6);

  // Policies affect get(), getProcessedMetrics(), report(), and assembleJSON().
  EXPECT_EQ(metrics.get<int64_t>("first_only"), 10);
  EXPECT_EQ(metrics.get<int64_t>("stage__b"), 2);
  EXPECT_EQ(metrics.get<std::string>("keep"), "yes");
  EXPECT_THROW(metrics.get<int64_t>("stage__a"), std::runtime_error);
  EXPECT_THROW(metrics.get<int64_t>("drop__x"), std::runtime_error);

  const auto stage_filtered = metrics.getProcessedMetrics("stage__*");
  ASSERT_EQ(stage_filtered.size(), 1);
  EXPECT_EQ(stage_filtered.front().key, "stage__b");
  EXPECT_TRUE(metrics.getProcessedMetrics("drop__*").empty());

  logger.redirectStringBegin();
  metrics.report("first_only");
  EXPECT_EQ(logger.redirectStringEnd(), "first_only: 10\n");

  const boost::json::object obj = parseJson(metrics.assembleJSON());
  EXPECT_EQ(obj.at("first_only").as_int64(), 10);
  EXPECT_EQ(obj.at("stage__b").as_int64(), 2);
  EXPECT_EQ(obj.at("keep").as_string(), "yes");
  EXPECT_FALSE(obj.contains("stage__a"));
  EXPECT_FALSE(obj.contains("drop__x"));
}

TEST(MetricsTest, GetFallsBackToFullNameWhenStageActive)
{
  Logger logger;
  Metrics metrics(&logger);

  metrics.record("shared", int64_t{1});
  metrics.record("unprefixed_only", 3.5);
  metrics.record("type_conflict", int64_t{10});

  metrics.pushStage("s1__{}");
  metrics.record("from_s1", std::string("val1"));
  metrics.popStage();

  metrics.pushStage("s2__{}");
  metrics.record("shared", int64_t{2});
  metrics.record("type_conflict", std::string("staged_str"));

  // Staged key takes priority over unprefixed key of the same name.
  EXPECT_EQ(metrics.get<int64_t>("shared"), 2);

  // Full-name fallback works when the staged key is not found.
  EXPECT_EQ(metrics.get<int64_t>("s2__shared"), 2);
  EXPECT_DOUBLE_EQ(metrics.get<double>("unprefixed_only"), 3.5);
  EXPECT_EQ(metrics.get<std::string>("s1__from_s1"), "val1");
  EXPECT_EQ(metrics.get<int64_t>("flow__warnings__count"), 0);
  const auto flow_warn = metrics.getMetric("flow__warnings__count");
  ASSERT_TRUE(flow_warn.has_value());
  EXPECT_EQ(flow_warn->key, "flow__warnings__count");
  EXPECT_FALSE(metrics.has("s2__flow__warnings__count"));

  // Type mismatch on a staged key errors rather than falling back.
  const auto staged_conflict = metrics.getMetric("type_conflict");
  ASSERT_TRUE(staged_conflict.has_value());
  EXPECT_EQ(staged_conflict->key, "s2__type_conflict");
  logger.redirectStringBegin();
  EXPECT_THROW((void) metrics.get<int64_t>("type_conflict"),
               std::runtime_error);
  EXPECT_NE(logger.redirectStringEnd().find(
                "Metric type_conflict holds string not int64_t"),
            std::string::npos);

  // Type mismatch on a fallback full-name key errors cleanly.
  logger.redirectStringBegin();
  EXPECT_THROW((void) metrics.get<int64_t>("s1__from_s1"), std::runtime_error);
  EXPECT_NE(
      logger.redirectStringEnd().find("Metric s1__from_s1 holds string not"),
      std::string::npos);

  // Neither staged nor full name present still fails with UTL-0207.
  EXPECT_THROW((void) metrics.get<int64_t>("nonexistent"), std::runtime_error);
}

TEST(MetricsTest, GetMetricAndHasRespectStagesFallbackAndPolicies)
{
  Logger logger;
  Metrics metrics(&logger);

  EXPECT_FALSE(metrics.has("missing"));
  EXPECT_FALSE(metrics.getMetric("missing").has_value());
  EXPECT_TRUE(metrics.has("flow__warnings__count"));

  metrics.record("dup", int64_t{1});
  metrics.record("dup", int64_t{2});
  EXPECT_TRUE(metrics.has("dup"));
  const auto latest = metrics.getMetric("dup");
  ASSERT_TRUE(latest.has_value());
  EXPECT_EQ(latest->key, "dup");
  EXPECT_EQ(latest->as<int64_t>(), 2);

  // Active stage priority and full-name fallback.
  metrics.pushStage("s1__{}");
  metrics.record("m", int64_t{10});
  EXPECT_TRUE(metrics.has("m"));
  const auto s1_entry = metrics.getMetric("m");
  ASSERT_TRUE(s1_entry.has_value());
  EXPECT_EQ(s1_entry->key, "s1__m");
  metrics.popStage();

  metrics.pushStage("s2__{}");
  EXPECT_FALSE(metrics.has("m"));
  EXPECT_FALSE(metrics.getMetric("m").has_value());
  EXPECT_TRUE(metrics.has("s1__m"));
  const auto fallback_entry = metrics.getMetric("s1__m");
  ASSERT_TRUE(fallback_entry.has_value());
  EXPECT_EQ(fallback_entry->key, "s1__m");
  EXPECT_EQ(fallback_entry->as<int64_t>(), 10);

  metrics.record("m", int64_t{20});
  EXPECT_TRUE(metrics.has("m"));
  const auto s2_entry = metrics.getMetric("m");
  ASSERT_TRUE(s2_entry.has_value());
  EXPECT_EQ(s2_entry->key, "s2__m");
  EXPECT_EQ(s2_entry->as<int64_t>(), 20);
  metrics.popStage();

  // Policies removing metrics are reflected by has() and getMetric().
  metrics.addPolicy(MetricsPolicy("drop__.*", MetricsPolicyType::Remove, true));
  metrics.record("drop__a", int64_t{99});
  EXPECT_FALSE(metrics.has("drop__a"));
  EXPECT_FALSE(metrics.getMetric("drop__a").has_value());
}

}  // namespace
}  // namespace utl
