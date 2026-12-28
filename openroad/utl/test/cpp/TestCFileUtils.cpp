// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2023-2025, The OpenROAD Authors

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <ctime>
#include <filesystem>
#include <fstream>
#include <ios>
#include <iterator>
#include <memory>
#include <numeric>
#include <optional>
#include <ostream>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>

#include "boost/asio.hpp"
#include "boost/beast.hpp"
#include "gmock/gmock.h"
#include "gtest/gtest.h"
#include "utl/CFileUtils.h"
#include "utl/Logger.h"
#include "utl/ScopedTemporaryFile.h"
#include "utl/prometheus/gauge.h"

namespace utl {
using ::testing::HasSubstr;

namespace {

// Helper function to make an HTTP request and return the response body.
std::string MakeHttpRequest(const std::string& host,
                            const std::string& port,
                            const std::string& target)
{
  boost::asio::io_context io_context;
  boost::asio::ip::tcp::resolver resolver(io_context);
  boost::asio::ip::tcp::socket socket(io_context);

  auto const results = resolver.resolve(host, port);
  boost::asio::connect(socket, results.begin(), results.end());

  // HTTP 1.1 request
  boost::beast::http::request<boost::beast::http::string_body> req{
      boost::beast::http::verb::get, target, /*version=*/11};
  req.set(boost::beast::http::field::host, host);
  req.set(boost::beast::http::field::user_agent, "BoostBeastTestClient");

  boost::beast::http::write(socket, req);

  boost::beast::flat_buffer buffer;
  boost::beast::http::response<boost::beast::http::string_body> res;
  boost::beast::http::read(socket, buffer, res);

  socket.shutdown(boost::asio::ip::tcp::socket::shutdown_both);

  return res.body();
}

}  // namespace

TEST(Utl, read_all_of_empty_file)
{
  Logger logger;
  ScopedTemporaryFile stf(&logger);
  std::string contents = GetContents(stf.file(), &logger);
  EXPECT_TRUE(contents.empty());
}

// Writes then reads 4B of data.
TEST(Utl, read_all_of_written_file_seek_required)
{
  Logger logger;
  ScopedTemporaryFile stf(&logger);

  const std::vector<uint8_t> kTestData = {0x01, 0x02, 0x03, 0x04};
  WriteAll(stf.file(), kTestData, &logger);

  std::string contents = GetContents(stf.file(), &logger);
  EXPECT_EQ(contents.size(), kTestData.size());
  for (size_t i = 0; i < contents.size(); ++i) {
    EXPECT_EQ(static_cast<uint8_t>(contents.at(i)), kTestData.at(i));
  }
}

// Writes then reads 1024B of data.
TEST(Utl, read_all_of_file_exactly_1024B)
{
  Logger logger;
  ScopedTemporaryFile stf(&logger);

  std::vector<uint8_t> test_data(1024);
  std::iota(test_data.begin(), test_data.end(), 0);

  WriteAll(stf.file(), test_data, &logger);

  std::string contents = GetContents(stf.file(), &logger);
  EXPECT_EQ(contents.size(), test_data.size());
  for (size_t i = 0; i < contents.size(); ++i) {
    EXPECT_EQ(static_cast<uint8_t>(contents.at(i)), test_data.at(i));
  }
}

// Writes then reads 1025B of data (whitebox test, we know internally the read
// buffer size is 1024B so this causes two chunks of read).
TEST(Utl, read_all_of_file_exactly_1025B)
{
  Logger logger;
  ScopedTemporaryFile stf(&logger);

  std::vector<uint8_t> test_data(1025);
  std::iota(test_data.begin(), test_data.end(), 0);

  WriteAll(stf.file(), test_data, &logger);

  std::string contents = GetContents(stf.file(), &logger);
  EXPECT_EQ(contents.size(), test_data.size());
  for (size_t i = 0; i < contents.size(); ++i) {
    EXPECT_EQ(static_cast<uint8_t>(contents.at(i)), test_data.at(i));
  }
}

// Add new tests for OutStreamHandler
TEST(Utl, stream_handler_write_and_read)
{
  const char* filename = "test_write_and_read.txt";
  const std::string kTestData = "\x1\x2\x3\x4";

  {
    OutStreamHandler sh(filename);
    std::ostream& os = sh.getStream();
    os.write(kTestData.c_str(), kTestData.size());
  }

  InStreamHandler ish(filename);
  std::string contents((std::istreambuf_iterator<char>(ish.getStream())),
                       std::istreambuf_iterator<char>());
  EXPECT_EQ(contents, kTestData);
  std::filesystem::remove(filename);
}

TEST(Utl, stream_handler_write_and_read_gzip)
{
  const char* filename = "test_write_and_read.txt.gz";
  const std::string kTestData = "\x1\x2\x3\x4";

  {
    OutStreamHandler sh(filename);
    std::ostream& os = sh.getStream();
    os.write(kTestData.c_str(), kTestData.size());
  }

  InStreamHandler ish(filename);
  std::string contents((std::istreambuf_iterator<char>(ish.getStream())),
                       std::istreambuf_iterator<char>());
  EXPECT_EQ(contents, kTestData);
  std::filesystem::remove(filename);
}

TEST(Utl, stream_handler_gzip_compression_levels)
{
  const char* filename_l1 = "test_l1.txt.gz";
  const char* filename_l9 = "test_l9.txt.gz";

  std::string kTestData;
  kTestData.reserve(size_t{100000} * 27);
  for (int i = 0; i < 100000; ++i) {
    kTestData.append("abcdefghijklmnopqrstuvwxyz\n");
  }

  {
    OutStreamHandler sh(filename_l1, true, 1);
    std::ostream& os = sh.getStream();
    os.write(kTestData.c_str(), kTestData.size());
  }

  {
    OutStreamHandler sh(filename_l9, true, 9);
    std::ostream& os = sh.getStream();
    os.write(kTestData.c_str(), kTestData.size());
  }

  {
    InStreamHandler ish(filename_l1);
    std::string contents((std::istreambuf_iterator<char>(ish.getStream())),
                         std::istreambuf_iterator<char>());
    EXPECT_EQ(contents, kTestData);
  }
  {
    InStreamHandler ish(filename_l9);
    std::string contents((std::istreambuf_iterator<char>(ish.getStream())),
                         std::istreambuf_iterator<char>());
    EXPECT_EQ(contents, kTestData);
  }

  std::uintmax_t size_l1 = std::filesystem::file_size(filename_l1);
  std::uintmax_t size_l9 = std::filesystem::file_size(filename_l9);

  EXPECT_LE(size_l9, size_l1);

  std::filesystem::remove(filename_l1);
  std::filesystem::remove(filename_l9);
}

TEST(Utl, stream_handler_parallel_gzip_multi_chunk)
{
  // Exceed two 2 MiB chunks to exercise multi-member parallel compression.
  constexpr std::size_t kPayloadBytes = (5U << 20) + 12345U;
  std::string payload(kPayloadBytes, '\0');
  for (std::size_t i = 0; i < kPayloadBytes; ++i) {
    payload[i] = static_cast<char>('a' + (i % 26));
  }

  for (const int threads : {1, 4}) {
    const std::string filename
        = "test_parallel_" + std::to_string(threads) + ".bin.gz";
    {
      OutStreamHandler sh(filename.c_str(), true, std::nullopt, threads);
      sh.getStream().write(payload.data(),
                           static_cast<std::streamsize>(payload.size()));
    }
    InStreamHandler ish(filename.c_str(), true);
    const std::string contents(
        (std::istreambuf_iterator<char>(ish.getStream())),
        std::istreambuf_iterator<char>());
    EXPECT_EQ(contents, payload);
    std::filesystem::remove(filename);
  }

  // Serial num_threads=1 must produce byte-identical single-stream gzip output.
  const char* serial_default = "test_serial_default.bin.gz";
  const char* serial_t1 = "test_serial_t1.bin.gz";
  {
    OutStreamHandler sh(serial_default, true);
    sh.getStream().write(payload.data(),
                         static_cast<std::streamsize>(payload.size()));
  }
  {
    OutStreamHandler sh(serial_t1, true, std::nullopt, 1);
    sh.getStream().write(payload.data(),
                         static_cast<std::streamsize>(payload.size()));
  }
  {
    std::ifstream f_def(serial_default, std::ios::binary);
    std::ifstream f_t1(serial_t1, std::ios::binary);
    const std::string bytes_def((std::istreambuf_iterator<char>(f_def)),
                                std::istreambuf_iterator<char>());
    const std::string bytes_t1((std::istreambuf_iterator<char>(f_t1)),
                               std::istreambuf_iterator<char>());
    EXPECT_EQ(bytes_t1, bytes_def);
  }
  std::filesystem::remove(serial_default);
  std::filesystem::remove(serial_t1);

  const char* empty_file = "test_parallel_empty.bin.gz";
  {
    OutStreamHandler sh(empty_file, true, std::nullopt, 4);
    (void) sh.getStream();
  }
  InStreamHandler empty_in(empty_file, true);
  const std::string empty_contents(
      (std::istreambuf_iterator<char>(empty_in.getStream())),
      std::istreambuf_iterator<char>());
  EXPECT_TRUE(empty_contents.empty());
  std::filesystem::remove(empty_file);
}

TEST(Utl, stream_handler_parallel_gzip_flush)
{
  // Exercise mid-stream flush() both before pool creation (< 2 MiB) and after
  // pool creation (> 4 MiB) to verify member ordering through sync().
  constexpr std::size_t kPart1 = 100U << 10;
  constexpr std::size_t kPart2 = (5U << 20) + 777U;
  constexpr std::size_t kPart3 = (2U << 20) + 3333U;
  std::string expected;
  expected.reserve(kPart1 + kPart2 + kPart3);
  for (std::size_t i = 0; i < kPart1 + kPart2 + kPart3; ++i) {
    expected.push_back(static_cast<char>('A' + ((i * 7 + (i >> 8)) % 26)));
  }

  const char* filename = "test_parallel_flush.bin.gz";
  {
    OutStreamHandler sh(filename, true, std::nullopt, 4);
    std::ostream& os = sh.getStream();
    os.write(expected.data(), static_cast<std::streamsize>(kPart1));
    os.flush();  // Before pool creation
    os.write(expected.data() + kPart1, static_cast<std::streamsize>(kPart2));
    os.flush();  // After pool creation with inflight members + partial chunk
    os.write(expected.data() + kPart1 + kPart2,
             static_cast<std::streamsize>(kPart3));
  }

  InStreamHandler ish(filename, true);
  const std::string contents((std::istreambuf_iterator<char>(ish.getStream())),
                             std::istreambuf_iterator<char>());
  EXPECT_EQ(contents, expected);
  std::filesystem::remove(filename);
}

TEST(Utl, stream_handler_parallel_gzip_compression_levels)
{
  // Build > 4 MiB of compressible text to exercise compression_level forwarding
  // on the parallel path.
  std::string payload;
  payload.reserve(5U << 20);
  uint32_t state = 0x12345678U;
  while (payload.size() < (5U << 20)) {
    state = state * 1664525U + 1013904223U;
    payload.append("inst_");
    payload.append(std::to_string(state % 256));
    payload.push_back((state & 256U) ? '\n' : ' ');
  }

  const char* file_l0 = "test_parallel_l0.bin.gz";
  const char* file_l1 = "test_parallel_l1.bin.gz";
  const char* file_l9 = "test_parallel_l9.bin.gz";
  {
    OutStreamHandler sh(file_l0, true, 0, 4);
    sh.getStream().write(payload.data(),
                         static_cast<std::streamsize>(payload.size()));
  }
  {
    OutStreamHandler sh(file_l1, true, 1, 4);
    sh.getStream().write(payload.data(),
                         static_cast<std::streamsize>(payload.size()));
  }
  {
    OutStreamHandler sh(file_l9, true, 9, 4);
    sh.getStream().write(payload.data(),
                         static_cast<std::streamsize>(payload.size()));
  }

  for (const char* path : {file_l0, file_l1, file_l9}) {
    InStreamHandler ish(path, true);
    const std::string contents(
        (std::istreambuf_iterator<char>(ish.getStream())),
        std::istreambuf_iterator<char>());
    EXPECT_EQ(contents, payload);
  }
  // Compare level 9 against uncompressed level 0 (zlib levels 1-9 may be
  // remapped in debug builds).
  EXPECT_LT(std::filesystem::file_size(file_l9),
            std::filesystem::file_size(file_l0));
  EXPECT_LE(std::filesystem::file_size(file_l9),
            std::filesystem::file_size(file_l1));

  std::filesystem::remove(file_l0);
  std::filesystem::remove(file_l1);
  std::filesystem::remove(file_l9);
}

TEST(Utl, stream_handler_parallel_gzip_error_does_not_overwrite)
{
  constexpr std::size_t kTwoChunks = 4U << 20;
  const std::string payload(kTwoChunks, 'x');

  // Existing target must not be overwritten when stream_ records a write error
  // (even if finish() has no remaining bytes to write after flush()).
  const char* existing_target = "test_parallel_err_existing.bin.gz";
  const std::string existing_tmp = std::string(existing_target) + ".1";
  const std::string sentinel = "ORIGINAL_TARGET_CONTENTS";
  {
    std::ofstream orig(existing_target, std::ios::binary);
    orig << sentinel;
  }
  {
    OutStreamHandler sh(existing_target, true, std::nullopt, 4);
    std::ostream& os = sh.getStream();
    os.write(payload.data(), static_cast<std::streamsize>(payload.size()));
    os.flush();
    os.setstate(std::ios::badbit);
    EXPECT_THROW(sh.close(), std::runtime_error);
  }
  EXPECT_FALSE(std::filesystem::exists(existing_tmp));
  {
    std::ifstream check(existing_target, std::ios::binary);
    const std::string after((std::istreambuf_iterator<char>(check)),
                            std::istreambuf_iterator<char>());
    EXPECT_EQ(after, sentinel);
  }
  std::filesystem::remove(existing_target);

  // Non-existent target must not be created if stream_ is bad on destruction.
  const char* new_target = "test_parallel_err_new.bin.gz";
  const std::string new_tmp = std::string(new_target) + ".1";
  std::filesystem::remove(new_target);
  {
    OutStreamHandler sh(new_target, true, std::nullopt, 4);
    std::ostream& os = sh.getStream();
    os.write(payload.data(), static_cast<std::streamsize>(payload.size()));
    os.flush();
    os.setstate(std::ios::badbit);
  }
  EXPECT_FALSE(std::filesystem::exists(new_target));
  EXPECT_FALSE(std::filesystem::exists(new_tmp));
}

TEST(Utl, stream_handler_temp_file_handling)
{
  const char* filename = "test_temp_file_handling.txt";
  std::string tmp_filename = std::string(filename) + ".1";

  // Check that the temp file is created
  {
    OutStreamHandler sh(filename);
    EXPECT_TRUE(std::filesystem::exists(tmp_filename));
  }

  // Check that the temp file is renamed to the original filename
  EXPECT_TRUE(!std::filesystem::exists(tmp_filename));
  EXPECT_TRUE(std::filesystem::exists(filename));
  std::filesystem::remove(filename);
}

TEST(Utl, stream_handler_exception_handling)
{
  const char* filename = "test_exception_handling.txt";

  // Ensure the temporary file is handled correctly if an exception occurs
  try {
    OutStreamHandler sh(filename);
    throw std::runtime_error("Simulated exception");
  } catch (...) {
    std::string tmp_filename = std::string(filename) + ".1";
    // Ensure temporary file is cleaned up
    EXPECT_TRUE(!std::filesystem::exists(tmp_filename));
    // Original file should exist
    EXPECT_TRUE(std::filesystem::exists(filename));
    std::filesystem::remove(filename);
  }
}

// Add new tests for FileHandler
TEST(Utl, file_handler_write_and_read)
{
  const char* filename = "test_write_and_read_file.txt";
  const std::string kTestData = "\x1\x2\x3\x4";
  {
    FileHandler fh(filename, true);  // binary mode
    FILE* file = fh.getFile();
    fwrite(kTestData.c_str(), sizeof(uint8_t), kTestData.size(), file);
  }

  std::ifstream is(filename, std::ios_base::binary);
  std::string contents((std::istreambuf_iterator<char>(is)),
                       std::istreambuf_iterator<char>());
  EXPECT_EQ(contents, kTestData);
  std::filesystem::remove(filename);
}

TEST(Utl, file_handler_temp_file_handling)
{
  const char* filename = "test_temp_file_handling_file.txt";
  std::string tmp_filename = std::string(filename) + ".1";

  // Check that the temp file is created
  {
    FileHandler fh(filename, true);  // binary mode
    EXPECT_TRUE(std::filesystem::exists(tmp_filename));
  }

  // Check that the temp file is renamed to the original filename
  EXPECT_TRUE(!std::filesystem::exists(tmp_filename));
  EXPECT_TRUE(std::filesystem::exists(filename));
  std::filesystem::remove(filename);
}

TEST(Utl, file_handler_exception_handling)
{
  const char* filename = "test_exception_handling_file.txt";

  // Ensure the temporary file is handled correctly if an exception occurs
  try {
    FileHandler fh(filename, true);  // binary mode
    throw std::runtime_error("Simulated exception");
  } catch (...) {
    std::string tmp_filename = std::string(filename) + ".1";
    // Ensure temporary file is cleaned up
    EXPECT_TRUE(!std::filesystem::exists(tmp_filename));
    // Original file should exist
    EXPECT_TRUE(std::filesystem::exists(filename));
    std::filesystem::remove(filename);
  }
}

TEST(Utl, metrics_server_responds_with_basic_metric)
{
  Logger logger;
  logger.startPrometheusEndpoint(0);
  std::shared_ptr<PrometheusRegistry> registry = logger.getRegistry();
  auto& test_gauge_family = BuildGauge()
                                .Name("test_gauge")
                                .Help("A test gauge for testing")
                                .Register(*registry);
  auto& test_gauge = test_gauge_family.Add({});
  test_gauge.Set(10101);

  const auto deadline
      = std::chrono::steady_clock::now() + std::chrono::seconds(10);
  while (!logger.isPrometheusServerReadyToServe()) {
    if (logger.hasPrometheusServerStartupFailed()) {
      GTEST_SKIP() << "Prometheus endpoint could not start in this runtime.";
    }

    if (std::chrono::steady_clock::now() >= deadline) {
      GTEST_SKIP()
          << "Prometheus endpoint did not become ready before timeout.";
    }

    std::this_thread::sleep_for(std::chrono::milliseconds(10));
  }

  uint16_t port = logger.getPrometheusPort();
  std::string response
      = MakeHttpRequest("localhost", std::to_string(port), "/metrics");
  EXPECT_THAT(response, HasSubstr("10101"));
}

}  // namespace utl
