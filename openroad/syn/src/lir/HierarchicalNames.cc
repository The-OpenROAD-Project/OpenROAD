// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026, The OpenROAD Authors

#include "syn/lir/HierarchicalNames.h"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <iterator>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace syn::lir {
namespace {

bool isEscapedAt(std::string_view text, size_t pos)
{
  size_t slashes = 0;
  while (pos > 0 && text[pos - 1] == kNameEscape) {
    ++slashes;
    --pos;
  }
  return (slashes & 1u) != 0;
}

size_t rfindUnescaped(std::string_view text, char target)
{
  for (size_t i = text.size(); i > 0; --i) {
    if (text[i - 1] == target && !isEscapedAt(text, i - 1)) {
      return i - 1;
    }
  }
  return std::string_view::npos;
}

bool isValidBusIndex(std::string_view text)
{
  const bool negative = !text.empty() && text.front() == '-';
  if (negative) {
    text.remove_prefix(1);
  }
  if (text.empty() || text.size() > 9
      || (text.front() == '0' && (negative || text.size() > 1))) {
    return false;
  }
  return std::ranges::all_of(text,
                             [](char ch) { return ch >= '0' && ch <= '9'; });
}

}  // namespace

void appendEscapedName(std::string& path, std::string_view name)
{
  for (const char c : name) {
    if (c == kHierSeparator || c == kNameEscape || c == '[' || c == ']') {
      path.push_back(kNameEscape);
    }
    path.push_back(c);
  }
}

std::string escapeName(std::string_view name)
{
  std::string out;
  out.reserve(name.size());
  appendEscapedName(out, name);
  return out;
}

std::vector<std::string> splitPath(std::string_view path)
{
  std::vector<std::string> segments;
  if (path.empty()) {
    return segments;
  }
  std::string current;
  const int64_t n = std::ssize(path);
  for (int64_t i = 0; i < n; ++i) {
    const char c = path[i];
    if (c == kNameEscape && i + 1 < n) {
      current.push_back(path[++i]);
    } else if (c == kHierSeparator) {
      segments.push_back(std::move(current));
      current.clear();
    } else {
      current.push_back(c);
    }
  }
  segments.push_back(std::move(current));
  return segments;
}

std::string_view leafName(std::string_view path)
{
  const size_t slash = rfindUnescaped(path, kHierSeparator);
  return slash == std::string_view::npos ? path : path.substr(slash + 1);
}

std::optional<size_t> findValidTrailingBusBracket(std::string_view name)
{
  const size_t len = name.size();
  if (len < 4 || name.back() != ']' || isEscapedAt(name, len - 1)) {
    return std::nullopt;
  }
  // Valid subscripts contain only '-' and digits, so the opening '[' is last.
  const size_t left = name.rfind('[');
  if (left == std::string_view::npos || left == 0 || isEscapedAt(name, left)
      || (name[left - 1] == kHierSeparator && !isEscapedAt(name, left - 1))) {
    return std::nullopt;
  }
  if (!isValidBusIndex(name.substr(left + 1, len - left - 2))) {
    return std::nullopt;
  }
  return left;
}

std::string formatRegInstName(std::string_view q_name,
                              std::string_view reg_template)
{
  if (q_name.empty()) {
    return {};
  }
  const std::string_view leaf = leafName(q_name);
  const std::string_view prefix = q_name.substr(0, q_name.size() - leaf.size());
  if (leaf.empty()) {
    return std::string(q_name);
  }
  size_t split = leaf.size();
  while (const std::optional<size_t> left
         = findValidTrailingBusBracket(leaf.substr(0, split))) {
    split = *left;
  }
  const std::string_view base = leaf.substr(0, split);
  const std::string_view indices = leaf.substr(split);

  std::string_view tmpl_pre;
  std::string_view tmpl_mid = reg_template;
  std::string_view tmpl_post;
  if (const size_t p1 = reg_template.find("%s"); p1 != std::string_view::npos) {
    tmpl_pre = reg_template.substr(0, p1);
    const std::string_view rest = reg_template.substr(p1 + 2);
    if (const size_t p2 = rest.find("%s"); p2 != std::string_view::npos) {
      tmpl_mid = rest.substr(0, p2);
      tmpl_post = rest.substr(p2 + 2);
    } else {
      tmpl_mid = rest;
    }
  }
  std::string out;
  out.reserve(q_name.size() + reg_template.size());
  out.append(prefix);
  appendEscapedName(out, tmpl_pre);
  out.append(base);
  appendEscapedName(out, tmpl_mid);
  out.append(indices);
  appendEscapedName(out, tmpl_post);
  return out;
}

}  // namespace syn::lir
