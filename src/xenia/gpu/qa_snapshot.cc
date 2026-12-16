/**
 ******************************************************************************
 * Xenia : Xbox 360 Emulator Research Project                                 *
 ******************************************************************************
 * Copyright 2026 Ben Vanik. All rights reserved.                             *
 * Released under the BSD license - see LICENSE in the root for more details. *
 ******************************************************************************
 */

#include "xenia/gpu/qa_snapshot.h"

#include "xenia/base/platform.h"
#if XE_PLATFORM_WIN32
// windows.h first: bcrypt.h and compressapi.h need its types.
#include "xenia/base/platform_win.h"

#include <bcrypt.h>
#include <compressapi.h>
#pragma comment(lib, "bcrypt.lib")
#pragma comment(lib, "Cabinet.lib")
#endif

#include <cstring>
#include <fstream>

#include "third_party/fmt/include/fmt/format.h"
#include "third_party/rapidjson/include/rapidjson/document.h"

namespace xe {
namespace gpu {

namespace {

// The wire structs of qa_snapshot_v1, little endian.
#pragma pack(push, 1)
struct Header {
  char magic[8];
  uint32_t version;
  uint16_t console_id, tier;
  uint32_t base_vblank, frame_span;
  uint64_t rtc_unix_sec;
  uint32_t chunk_count, flags;
  uint64_t total_bytes, reserved[2];
};
struct Chunk {
  char tag[8];
  uint32_t sub_version;
  uint16_t compression, region_id;
  uint64_t file_offset;
  uint32_t stored_bytes, raw_bytes;
};
#pragma pack(pop)
static_assert(sizeof(Header) == 64 && sizeof(Chunk) == 32, "QASNAP01");

constexpr uint16_t kConsoleXbox360 = 4;
constexpr uint16_t kTierGpuPack = 2;
constexpr uint32_t kMaxFrameSpan = 60;
constexpr uint64_t kMaxFileBytes = 0x7FFFFFFF;
constexpr uint32_t kMaxChunks = 65536;
constexpr size_t kDigestBytes = 32;

// A raw LZ4 block, without a frame header.
bool DecodeLz4(const uint8_t* src, size_t size, std::vector<uint8_t>& dst) {
  size_t i = 0, j = 0;
  const auto extend = [&](size_t& length) {
    if (length != 15) {
      return true;
    }
    uint8_t byte;
    do {
      if (i >= size) {
        return false;
      }
      byte = src[i++];
      length += byte;
    } while (byte == 255);
    return true;
  };
  while (i < size) {
    const unsigned token = src[i++];
    size_t length = token >> 4;
    if (!extend(length) || length > size - i || length > dst.size() - j) {
      return false;
    }
    std::memcpy(dst.data() + j, src + i, length);
    i += length;
    j += length;
    if (i == size) {
      break;
    }
    if (size - i < 2) {
      return false;
    }
    const size_t back = src[i] | (size_t(src[i + 1]) << 8);
    i += 2;
    length = token & 15;
    if (!extend(length)) {
      return false;
    }
    length += 4;
    if (!back || back > j || length > dst.size() - j) {
      return false;
    }
    for (; length; --length, ++j) {
      dst[j] = dst[j - back];
    }
  }
  return j == dst.size();
}

bool Decode(const uint8_t* src, const Chunk& chunk, std::vector<uint8_t>& out) {
  out.resize(chunk.raw_bytes);
  switch (chunk.compression) {
    case 0:
      if (chunk.stored_bytes != chunk.raw_bytes) {
        return false;
      }
      std::memcpy(out.data(), src, out.size());
      return true;
    case 1:
      return DecodeLz4(src, chunk.stored_bytes, out);
#if XE_PLATFORM_WIN32
    case 2: {
      DECOMPRESSOR_HANDLE decompressor;
      if (!CreateDecompressor(COMPRESS_ALGORITHM_XPRESS, nullptr,
                              &decompressor)) {
        return false;
      }
      SIZE_T written = 0;
      const bool decoded = Decompress(decompressor, src, chunk.stored_bytes,
                                      out.data(), out.size(), &written) &&
                           written == out.size();
      CloseDecompressor(decompressor);
      return decoded;
    }
#endif
    default:
      return false;
  }
}

bool ParseMeta(const std::vector<uint8_t>& bytes, const Header& header,
               QaSnapshot& out) {
  rapidjson::Document meta;
  meta.Parse(reinterpret_cast<const char*>(bytes.data()), bytes.size());
  if (meta.HasParseError() || !meta.IsObject()) {
    return false;
  }
  // Present fields must agree with the header; base_vblank must be present.
  const auto number = [&meta](const char* name, uint64_t expected,
                              bool required) {
    const auto found = meta.FindMember(name);
    if (found == meta.MemberEnd()) {
      return !required;
    }
    return found->value.IsUint64() && found->value.GetUint64() == expected;
  };
  if (!number("base_vblank", header.base_vblank, true) ||
      !number("frame_span", header.frame_span, false) ||
      !number("tier", header.tier, false)) {
    return false;
  }
  const auto schema = meta.FindMember("schema");
  if (schema != meta.MemberEnd() &&
      (!schema->value.IsString() ||
       std::strcmp(schema->value.GetString(), "phangrade.qa_snapshot.v1"))) {
    return false;
  }
  const auto game = meta.FindMember("game_id");
  if (game != meta.MemberEnd() && game->value.IsString()) {
    out.game_id = game->value.GetString();
  }
  const auto seed = meta.FindMember("rtc_seed");
  out.rtc_seed = seed != meta.MemberEnd() && seed->value.IsUint64()
                     ? seed->value.GetUint64()
                     : header.rtc_unix_sec;
  return true;
}

}  // namespace

bool QaLoadSnapshot(const std::filesystem::path& path, QaSnapshot& out,
                    std::string& error) {
  const auto fail = [&error](std::string reason) {
    error = std::move(reason);
    return false;
  };
  std::error_code ec;
  const uint64_t size = std::filesystem::file_size(path, ec);
  if (ec) {
    return fail("cannot open the snapshot");
  }
  if (size < sizeof(Header) + kDigestBytes || size > kMaxFileBytes) {
    return fail("not a snapshot: wrong size");
  }
  std::vector<uint8_t> file(size);
  std::ifstream stream(path, std::ios::binary);
  if (!stream.read(reinterpret_cast<char*>(file.data()), size)) {
    return fail("cannot read the snapshot");
  }
  const size_t sealed = size - kDigestBytes;
  uint8_t digest[kDigestBytes];
#if XE_PLATFORM_WIN32
  if (!BCRYPT_SUCCESS(BCryptHash(BCRYPT_SHA256_ALG_HANDLE, nullptr, 0,
                                 file.data(), ULONG(sealed), digest,
                                 sizeof(digest)))) {
    return fail("SHA-256 could not be computed");
  }
#else
  return fail("snapshots are only supported on Windows");
#endif
  if (std::memcmp(digest, file.data() + sealed, kDigestBytes)) {
    return fail("SHA-256 mismatch: the snapshot is damaged or was changed");
  }

  Header header;
  std::memcpy(&header, file.data(), sizeof(header));
  if (std::memcmp(header.magic, "QASNAP01", 8) || header.version != 1) {
    return fail("not a QASNAP01 version 1 file");
  }
  if (header.console_id != kConsoleXbox360) {
    return fail(fmt::format("console_id {} is not Xbox 360 (4)",
                            uint32_t(header.console_id)));
  }
  if (header.tier != kTierGpuPack) {
    return fail(
        fmt::format("tier {} is not GPUPACK (2)", uint32_t(header.tier)));
  }
  if (header.total_bytes != size || !header.frame_span ||
      header.frame_span > kMaxFrameSpan || header.chunk_count > kMaxChunks ||
      sizeof(Header) + sizeof(Chunk) * uint64_t(header.chunk_count) > sealed) {
    return fail("invalid header: size, frame_span or chunk_count");
  }

  std::vector<uint8_t> meta;
  const uint64_t payloads =
      sizeof(Header) + sizeof(Chunk) * uint64_t(header.chunk_count);
  for (uint32_t i = 0; i < header.chunk_count; ++i) {
    Chunk chunk;
    std::memcpy(&chunk, file.data() + sizeof(Header) + sizeof(Chunk) * i,
                sizeof(chunk));
    const std::string tag(chunk.tag, strnlen(chunk.tag, sizeof(chunk.tag)));
    if (chunk.file_offset % 16 || chunk.file_offset < payloads ||
        chunk.file_offset > sealed ||
        chunk.stored_bytes > sealed - chunk.file_offset ||
        chunk.raw_bytes > kMaxFileBytes) {
      return fail("chunk " + tag + " is outside the file");
    }
    // Other tags (GPU0, RAM0, AUD0, PADS) are not needed to replay a trace.
    std::vector<uint8_t>* wanted = tag == "META"   ? &meta
                                   : tag == "FIFO" ? &out.trace
                                                   : nullptr;
    if (!wanted) {
      continue;
    }
    if (chunk.sub_version != 1 || chunk.region_id || !wanted->empty() ||
        !chunk.raw_bytes) {
      return fail("chunk " + tag +
                  " must appear once, with sub_version 1 and region 0");
    }
    if (!Decode(file.data() + chunk.file_offset, chunk, *wanted)) {
      return fail("chunk " + tag + " could not be decompressed");
    }
  }
  if (meta.empty() || out.trace.empty()) {
    return fail("META or FIFO chunk missing");
  }
  if (!ParseMeta(meta, header, out)) {
    return fail("META is not valid JSON or disagrees with the header");
  }
  out.base_vblank = header.base_vblank;
  out.frame_span = header.frame_span;
  out.rtc_unix_sec = header.rtc_unix_sec;
  for (uint8_t byte : digest) {
    out.sha256 += fmt::format("{:02x}", byte);
  }
  return true;
}

}  // namespace gpu
}  // namespace xe
