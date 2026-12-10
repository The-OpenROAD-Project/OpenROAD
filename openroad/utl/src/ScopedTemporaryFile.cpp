#include "utl/ScopedTemporaryFile.h"

#include <stdio.h>   // NOLINT(modernize-deprecated-headers): for fdopen()
#include <stdlib.h>  // NOLINT(modernize-deprecated-headers): for mkstemp()
#include <unistd.h>

#include <algorithm>
#include <cerrno>
#include <cstddef>
#include <cstdio>
#include <cstring>
#include <deque>
#include <exception>
#include <filesystem>
#include <ios>
#include <iostream>
#include <memory>
#include <optional>
#include <ostream>
#include <stdexcept>
#include <streambuf>
#include <string>
#include <system_error>
#include <utility>
#include <vector>

#include "boost/algorithm/string/predicate.hpp"
#include "boost/iostreams/device/back_inserter.hpp"
#include "boost/iostreams/filter/gzip.hpp"
#include "boost/iostreams/filtering_streambuf.hpp"
#include "boost/iostreams/write.hpp"
#include "fmt/format.h"
#include "utl/Logger.h"
#include "utl/ThreadPool.h"
namespace fs = std::filesystem;

namespace utl {

namespace {
namespace bio = boost::iostreams;
constexpr std::size_t kChunkSize = std::size_t{2} << 20;
// Cap worker threads and queued 2 MiB chunks (<= 64 MiB raw plus compressed
// copies).
constexpr int kMaxWorkers = 16;
constexpr std::size_t kMaxInflightChunks = 32;

std::string generate_unused_filename(const std::string& prefix)
{
  int counter = 1;
  std::string filename;
  do {
    filename = fmt::format("{}.{}", prefix, counter++);
  } while (std::filesystem::exists(filename));

  return filename;
}

std::string compressGzipMember(const std::vector<char>& raw,
                               const bio::gzip_params& params)
{
  std::string out_bytes;
  bio::filtering_ostreambuf out;
  out.push(bio::gzip_compressor(params));
  out.push(bio::back_inserter(out_bytes));
  if (!raw.empty()) {
    bio::write(out, raw.data(), static_cast<std::streamsize>(raw.size()));
  }
  bio::close(out);
  return out_bytes;
}
}  // namespace

// Buffers output into kChunkSize chunks compressed as independent RFC 1952
// gzip members. Pool creation is deferred until a full chunk is flushed.
class ParallelGzipBuf : public std::streambuf
{
 public:
  ParallelGzipBuf(std::ostream& os,
                  const bio::gzip_params& params,
                  const int num_threads)
      : os_(os),
        params_(params),
        workers_(std::clamp(num_threads, 2, kMaxWorkers)),
        cur_(kChunkSize)
  {
    setp(cur_.data(), cur_.data() + kChunkSize);
  }
  ~ParallelGzipBuf() override
  {
    try {
      finish();
    } catch (const std::exception& e) {
      std::cerr << "Error: finish for gzip stream failed: " << e.what() << "\n";
    } catch (...) {
      std::cerr << "Error: finish for gzip stream failed with unknown error\n";
    }
  }
  void finish()
  {
    if (!finished_) {
      finished_ = true;
      flushChunk(true);
      drainUntil(0);
      pool_.reset();
    }
  }
  void abort()
  {
    finished_ = true;
    setp(nullptr, nullptr);
    inflight_.clear();
    pool_.reset();
  }

 protected:
  int_type overflow(const int_type ch) override
  {
    if (finished_) {
      throw std::logic_error("Write to ParallelGzipBuf after finish()");
    }
    if (pptr() == epptr()) {
      flushChunk(false);
    }
    if (traits_type::eq_int_type(ch, traits_type::eof())) {
      return traits_type::not_eof(ch);
    }
    *pptr() = traits_type::to_char_type(ch);
    pbump(1);
    return ch;
  }
  int sync() override
  {
    // Drain already-queued members without ending a gzip member early for the
    // partial chunk in cur_ (avoiding tiny members on per-line flushes).
    drainUntil(0);
    os_.flush();
    return os_.good() ? 0 : -1;
  }

 private:
  void flushChunk(const bool last)
  {
    const auto len = static_cast<std::size_t>(pptr() - pbase());
    setp(nullptr, nullptr);
    cur_.resize(len);
    // Compress inline until a full chunk is flushed.
    if (!pool_ && (last || len < kChunkSize)) {
      if (len > 0 || !any_written_) {
        writeMember(compressGzipMember(cur_, params_));
      }
    } else if (len > 0) {
      if (!pool_) {
        pool_ = std::make_unique<ThreadPool>(workers_);
      }
      drainUntil(kMaxInflightChunks - 1);
      inflight_.push_back(pool_->submit([raw = std::move(cur_), p = params_] {
        return compressGzipMember(raw, p);
      }));
    }
    if (!last) {
      cur_.resize(kChunkSize);
      setp(cur_.data(), cur_.data() + kChunkSize);
    }
  }
  void drainUntil(const std::size_t max_left)
  {
    while (inflight_.size() > max_left) {
      // Pop before get() so a throwing write never leaves a consumed future.
      ThreadPoolFuture<std::string> member = std::move(inflight_.front());
      inflight_.pop_front();
      writeMember(member.get());
    }
  }
  void writeMember(const std::string& bytes)
  {
    os_.write(bytes.data(), static_cast<std::streamsize>(bytes.size()));
    any_written_ = true;
  }

  std::ostream& os_;
  bio::gzip_params params_;
  const int workers_;
  std::vector<char> cur_;
  std::unique_ptr<ThreadPool> pool_;
  std::deque<ThreadPoolFuture<std::string>> inflight_;
  bool any_written_{false};
  bool finished_{false};
};

ScopedTemporaryFile::ScopedTemporaryFile(Logger* logger) : logger_(logger)
{
  strncpy(path_, "/tmp/openroad_CFileUtilsTest_XXXXXX", sizeof(path_) - 1);
  fd_ = mkstemp(path_);
  if (fd_ < 0) {
    logger_->error(UTL, 5, "could not create temp file");
  }

  logger_->info(UTL, 6, "ScopedTemporaryFile; fd: {} path: {}", fd_, path_);

  file_ = fdopen(fd_, "w+");
  if (file_ == nullptr) {
    logger_->error(UTL, 7, "could not open temp descriptor as FILE");
  }
}

ScopedTemporaryFile::~ScopedTemporaryFile()
{
  if (fd_ >= 0) {
    if (unlink(path_) < 0) {
      logger_->warn(UTL, 8, "could not unlink temp file at {}", path_);
    }
    if (fclose(file_) < 0) {
      std::string error = strerror(errno);
      logger_->warn(UTL, 9, "could not close temp file: {}", error);
    }
  }
}

OutStreamHandler::OutStreamHandler(const char* filename,
                                   bool binary,
                                   std::optional<int> compression_level,
                                   int num_threads)
    : filename_(filename)
{
  if (filename_.empty()) {
    throw std::runtime_error("filename is empty");
  }
  tmp_filename_ = generate_unused_filename(filename_);

  os_.exceptions(std::ofstream::failbit | std::ofstream::badbit);
  std::ios_base::openmode mode = std::ios_base::out | std::ios::trunc;
  if (binary) {
    mode |= std::ios::binary;
  }
  try {
    os_.open(tmp_filename_, mode);
  } catch (std::ios_base::failure& e) {
    std::throw_with_nested(std::runtime_error("Failed to open '" + tmp_filename_
                                              + "' for writing"));
  }

  if (boost::ends_with(filename_, ".gz")) {
    boost::iostreams::gzip_params params;
    if (compression_level.has_value()) {
      params.level = compression_level.value();
    }
    if (num_threads > 1) {
      gzip_buf_ = std::make_unique<ParallelGzipBuf>(os_, params, num_threads);
      stream_ = std::make_unique<std::ostream>(gzip_buf_.get());
    } else {
      boost_buf_ = std::make_unique<boost::iostreams::filtering_ostreambuf>();
      boost_buf_->push(boost::iostreams::gzip_compressor(params));
      boost_buf_->push(os_);
      stream_ = std::make_unique<std::ostream>(boost_buf_.get());
    }
  }
}

OutStreamHandler::~OutStreamHandler()
{
  try {
    close();
  } catch (const std::exception& e) {
    std::cerr << "Error: close for " << filename_ << " failed: " << e.what()
              << "\n";
  } catch (...) {
    std::cerr << "Error: close for " << filename_
              << " failed with unknown error\n";
  }
}

void OutStreamHandler::close()
{
  auto abort_temp = [&] {
    if (gzip_buf_) {
      gzip_buf_->abort();
    }
    stream_ = nullptr;
    gzip_buf_ = nullptr;
    boost_buf_ = nullptr;
    os_.exceptions(std::ios_base::goodbit);
    if (os_.is_open()) {
      os_.close();
    }
    std::error_code ec;
    fs::remove(tmp_filename_, ec);
  };

  if (stream_) {
    const bool stream_bad = stream_->bad();
    try {
      if (stream_bad || !os_.good()) {
        throw std::runtime_error("Write error while closing '" + filename_
                                 + "'");
      }
      if (gzip_buf_) {
        gzip_buf_->finish();
      } else if (boost_buf_) {
        boost::iostreams::close(*boost_buf_);
      }
      if (stream_->bad() || !os_.good()) {
        throw std::runtime_error("Write error while closing '" + filename_
                                 + "'");
      }
    } catch (...) {
      // Never rename a truncated temp file over the target.
      abort_temp();
      throw;
    }
    stream_ = nullptr;
    gzip_buf_ = nullptr;
    boost_buf_ = nullptr;
  }

  if (os_.is_open()) {
    if (!os_.good()) {
      abort_temp();
      throw std::runtime_error("Write error while closing '" + filename_ + "'");
    }
    try {
      // Any pending output sequence is written to the file.
      os_.close();
    } catch (...) {
      std::error_code ec;
      fs::remove(tmp_filename_, ec);
      throw;
    }
    // If filename_ exists it will be overwritten
    fs::rename(tmp_filename_, filename_);
  }
}

std::ostream& OutStreamHandler::getStream()
{
  if (stream_) {
    return *stream_;
  }
  return os_;
}

InStreamHandler::InStreamHandler(const char* filename, bool binary)
    : filename_(filename)
{
  is_.exceptions(std::ofstream::failbit | std::ofstream::badbit);
  std::ios_base::openmode mode = std::ios_base::in;
  if (binary) {
    mode |= std::ios::binary;
  }
  try {
    is_.open(filename_, mode);
  } catch (std::ios_base::failure& e) {
    std::throw_with_nested(
        std::runtime_error("Failed to open '" + filename_ + "' for reading"));
  }

  if (boost::ends_with(filename_, ".gz")) {
    buf_ = std::make_unique<boost::iostreams::filtering_istreambuf>();

    buf_->push(boost::iostreams::gzip_decompressor());
    buf_->push(is_);

    stream_ = std::make_unique<std::istream>(buf_.get());
  }
}

InStreamHandler::~InStreamHandler()
{
  try {
    close();
  } catch (const std::exception& e) {
    std::cerr << "Error: close for " << filename_ << " failed: " << e.what()
              << "\n";
  } catch (...) {
    std::cerr << "Error: close for " << filename_
              << " failed with unknown error\n";
  }
}

void InStreamHandler::close()
{
  if (stream_) {
    boost::iostreams::close(*buf_);
    buf_ = nullptr;
    stream_ = nullptr;
  }

  if (is_.is_open()) {
    is_.close();
  }
}

std::istream& InStreamHandler::getStream()
{
  if (stream_) {
    return *stream_;
  }
  return is_;
}

FileHandler::FileHandler(const char* filename, bool binary)
    : filename_(filename)
{
  tmp_filename_ = generate_unused_filename(filename_);
  file_ = fopen(tmp_filename_.c_str(), (binary ? "wb" : "w"));
  if (!file_) {
    std::string error = strerror(errno);
    throw std::runtime_error(error + ": " + tmp_filename_);
  }
}

FileHandler::~FileHandler()
{
  try {
    close();
  } catch (const std::exception& e) {
    std::cerr << "Error: close for " << filename_ << " failed: " << e.what()
              << "\n";
  } catch (...) {
    std::cerr << "Error: close for " << filename_
              << " failed with unknown error\n";
  }
}

void FileHandler::close()
{
  if (file_) {
    const bool failed = (std::fclose(file_) != 0);
    file_ = nullptr;
    if (failed) {
      throw std::runtime_error("fclose failed for " + tmp_filename_ + ": "
                               + strerror(errno));
    }
    // If filename_ exists it will be overwritten.
    fs::rename(tmp_filename_, filename_);
  }
}

FILE* FileHandler::getFile()
{
  return file_;
}

}  // namespace utl
