// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026, The OpenROAD Authors

// Inflating the embedded assets, for whatever needs their text: a client that
// does not accept gzip, the tests.

#include <cstddef>
#include <stdexcept>
#include <string>

#include "web_assets.h"
#include "zconf.h"
#include "zlib.h"

static_assert(ZLIB_VERNUM >= 0x1400, "zlib.h is not the bundled zlib");

namespace web {

std::string assetText(const EmbeddedAsset& asset)
{
  if (!asset.gzipped) {
    return std::string(asset.content());
  }

  std::string out(asset.original_size, '\0');

  z_stream stream = {};
  // 16 + MAX_WBITS selects the gzip wrapper rather than raw zlib.
  if (inflateInit2(&stream, 16 + MAX_WBITS) != Z_OK) {
    throw std::runtime_error("could not start inflating an embedded asset");
  }
  // zlib's next_in is not const, but inflate() only reads through it.
  stream.next_in
      = const_cast<Bytef*>(reinterpret_cast<const Bytef*>(asset.data));
  stream.avail_in = static_cast<uInt>(asset.size);
  stream.next_out = reinterpret_cast<Bytef*>(out.data());
  stream.avail_out = static_cast<uInt>(out.size());

  const int result = inflate(&stream, Z_FINISH);
  const size_t produced = stream.total_out;
  inflateEnd(&stream);

  // The generator records the inflated size, so anything but "finished, at
  // exactly that size" means the table and the blob disagree: a build bug.
  if (result != Z_STREAM_END || produced != asset.original_size) {
    throw std::runtime_error(
        "an embedded asset did not inflate to its recorded size");
  }
  return out;
}

}  // namespace web
