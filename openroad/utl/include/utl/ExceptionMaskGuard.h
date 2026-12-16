// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026, The OpenROAD Authors

#pragma once

#include <ios>

namespace utl {

class ExceptionMaskGuard
{
 public:
  ExceptionMaskGuard(std::ios& stream, std::ios::iostate mask)
      : stream_(stream), saved_(stream.exceptions())
  {
    try {
      stream_.exceptions(mask);
    } catch (...) {
      // exceptions() installs the mask before checking the stream state.
      restore();
      throw;
    }
  }

  ~ExceptionMaskGuard() { restore(); }

  ExceptionMaskGuard(const ExceptionMaskGuard&) = delete;
  ExceptionMaskGuard& operator=(const ExceptionMaskGuard&) = delete;

 private:
  void restore() noexcept
  {
    try {
      stream_.exceptions(saved_);
    } catch (const std::ios_base::failure&) {
      // The mask is restored even if the current state triggers it.
    }
  }

  std::ios& stream_;
  std::ios::iostate saved_;
};

}  // namespace utl
