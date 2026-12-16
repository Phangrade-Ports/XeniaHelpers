/**
 ******************************************************************************
 * Xenia : Xbox 360 Emulator Research Project                                 *
 ******************************************************************************
 * Copyright 2026 Ben Vanik. All rights reserved.                             *
 * Released under the BSD license - see LICENSE in the root for more details. *
 ******************************************************************************
 */

// The parts of a draws.jsonl line that need more than registers: screen bounds
// from the vertex shader run on the CPU, and texture content digests.

#include "xenia/base/platform.h"
#if XE_PLATFORM_WIN32
// windows.h first: bcrypt.h needs its types.
#include "xenia/base/platform_win.h"

#include <bcrypt.h>
#pragma comment(lib, "bcrypt.lib")
#endif

#include <algorithm>
#include <cfloat>
#include <cmath>

#include "third_party/fmt/include/fmt/format.h"
#include "xenia/gpu/qa_capture.h"
#include "xenia/gpu/registers.h"
#include "xenia/gpu/texture_util.h"

namespace xe {
namespace gpu {

namespace {

bool IsReadable(const Memory& memory, uint32_t address, uint32_t length) {
  BaseHeap* heap = const_cast<Memory&>(memory).GetPhysicalHeap();
  const uint64_t end = uint64_t(address) + length;
  if (!length || end > 0x20000000) {
    return false;
  }
  for (uint64_t at = address & ~uint32_t(0xFFF); at < end;) {
    HeapAllocationInfo info;
    if (!heap->QueryRegionInfo(uint32_t(at), &info) || !info.region_size ||
        !(info.state & kMemoryAllocationCommit) ||
        !(info.protect & kMemoryProtectRead)) {
      return false;
    }
    at += info.region_size;
  }
  return true;
}

}  // namespace

std::string QaCapture::BoundsJson(const RegisterFile& regs,
                                  const QaVertices& vertices) {
  float min_x = FLT_MAX, min_y = FLT_MAX, max_x = -FLT_MAX, max_y = -FLT_MAX;
  uint32_t checked = 0, invalid = 0;

  const auto mode = regs.Get<reg::PA_SU_SC_MODE_CNTL>();
  const auto vte = regs.Get<reg::PA_CL_VTE_CNTL>();
  const auto window = regs.Get<reg::PA_SC_WINDOW_OFFSET>();
  for (const QaVertex& vertex : vertices.vertices) {
    if (vertex.source >= kQaBoundsVertices) {
      break;
    }
    if ((vertex.written & 0b0011) != 0b0011) {
      continue;
    }
    ++checked;
    float x = vertex.position[0], y = vertex.position[1];
    if (!vte.vtx_xy_fmt && (vertex.written & 0b1000)) {
      x /= vertex.position[3];
      y /= vertex.position[3];
    }
    if (vte.vport_x_scale_ena) {
      x *= regs.Get<float>(XE_GPU_REG_PA_CL_VPORT_XSCALE);
    }
    if (vte.vport_y_scale_ena) {
      y *= regs.Get<float>(XE_GPU_REG_PA_CL_VPORT_YSCALE);
    }
    if (vte.vport_x_offset_ena) {
      x += regs.Get<float>(XE_GPU_REG_PA_CL_VPORT_XOFFSET);
    }
    if (vte.vport_y_offset_ena) {
      y += regs.Get<float>(XE_GPU_REG_PA_CL_VPORT_YOFFSET);
    }
    if (mode.vtx_window_offset_enable) {
      x += float(window.window_x_offset);
      y += float(window.window_y_offset);
    }
    if (!std::isfinite(x) || !std::isfinite(y)) {
      ++invalid;
      continue;
    }
    min_x = std::min(min_x, x);
    min_y = std::min(min_y, y);
    max_x = std::max(max_x, x);
    max_y = std::max(max_y, y);
  }

  const bool valid = min_x <= max_x && min_y <= max_y;
  if (!valid) {
    min_x = min_y = max_x = max_y = 0.0f;
  }
  return fmt::format(
      "\"bbox_px\":[{:.3f},{:.3f},{:.3f},{:.3f}],\"nan_inf\":{},"
      "\"ext\":{{\"bbox_valid\":{},\"bbox_verts\":{}}}",
      min_x, min_y, max_x, max_y, invalid, valid, checked);
}

std::string QaCapture::TextureDigest(
    const xenos::xe_gpu_texture_fetch_t& fetch) {
  const std::string unknown(64, '0');
  uint32_t width, height = 1, depth = 1;
  switch (fetch.dimension) {
    case xenos::DataDimension::k1D:
      width = fetch.size_1d.width + 1;
      break;
    case xenos::DataDimension::k3D:
      width = fetch.size_3d.width + 1;
      height = fetch.size_3d.height + 1;
      depth = fetch.size_3d.depth + 1;
      break;
    case xenos::DataDimension::kCube:
      width = fetch.size_2d.width + 1;
      height = fetch.size_2d.height + 1;
      depth = 6;
      break;
    default:
      width = fetch.size_2d.width + 1;
      height = fetch.size_2d.height + 1;
      depth = fetch.stacked ? fetch.size_2d.stack_depth + 1 : 1;
  }
  if (!fetch.base_address) {
    return unknown;
  }
  // The base level only.
  const texture_util::TextureGuestLayout layout =
      texture_util::GetGuestTextureLayout(
          fetch.dimension, fetch.pitch, width, height, depth, fetch.tiled,
          fetch.format, fetch.packed_mips, true, 0);
  const uint32_t length = layout.base.level_data_extent_bytes;
  const uint32_t address = (uint32_t(fetch.base_address) << 12) & 0x1FFFFFFF;
  const uint64_t key = (uint64_t(address) << 32) | length;
  auto found = texture_digests_.find(key);
  if (found != texture_digests_.end()) {
    return found->second;
  }
  std::string digest = unknown;
#if XE_PLATFORM_WIN32
  uint8_t hash[32];
  if (IsReadable(memory_, address, length) &&
      BCRYPT_SUCCESS(BCryptHash(BCRYPT_SHA256_ALG_HANDLE, nullptr, 0,
                                memory_.TranslatePhysical(address), length,
                                hash, sizeof(hash)))) {
    digest.clear();
    for (uint8_t byte : hash) {
      digest += fmt::format("{:02x}", byte);
    }
  }
#endif
  texture_digests_.emplace(key, digest);
  return digest;
}

}  // namespace gpu
}  // namespace xe
