/**
 ******************************************************************************
 * Xenia : Xbox 360 Emulator Research Project                                 *
 ******************************************************************************
 * Copyright 2026 Ben Vanik. All rights reserved.                             *
 * Released under the BSD license - see LICENSE in the root for more details. *
 ******************************************************************************
 */

// The parts of a draws.jsonl line that read guest memory: screen bounds from
// running the vertex shader on the CPU, and texture content digests.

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
#include "xenia/gpu/shader.h"
#include "xenia/gpu/texture_util.h"
#include "xenia/gpu/ucode.h"

namespace xe {
namespace gpu {

namespace {

constexpr uint32_t kMaxBoundsVertices = 256;

class PositionSink : public ShaderInterpreter::ExportSink {
 public:
  void Export(ucode::ExportRegister export_register, const float* value,
              uint32_t value_mask) override {
    if (export_register == ucode::ExportRegister::kVSPosition) {
      for (uint32_t i = 0; i < 4; ++i) {
        if (value_mask & (1 << i)) {
          position[i] = value[i];
          written |= 1 << i;
        }
      }
    }
  }
  float position[4] = {};
  uint32_t written = 0;
};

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
                                  const Shader* vertex_shader) {
  float min_x = FLT_MAX, min_y = FLT_MAX, max_x = -FLT_MAX, max_y = -FLT_MAX;
  uint32_t checked = 0, invalid = 0;

  const auto initiator = regs.Get<reg::VGT_DRAW_INITIATOR>();
  const bool indexed = initiator.source_select == xenos::SourceSelect::kDMA;
  const bool tessellated =
      xenos::IsMajorModeExplicit(initiator.major_mode, initiator.prim_type) &&
      regs.Get<reg::VGT_OUTPUT_PATH_CNTL>().path_select ==
          xenos::VGTOutputPath::kTessellationEnable;
  if (vertex_shader && vertex_shader->is_ucode_analyzed() && !tessellated &&
      (indexed || initiator.source_select == xenos::SourceSelect::kAutoIndex) &&
      ShaderInterpreter::CanInterpretShader(*vertex_shader)) {
    const auto dma_size = regs.Get<reg::VGT_DMA_SIZE>();
    const bool is_16 = initiator.index_size == xenos::IndexFormat::kInt16;
    const uint32_t index_bytes = is_16 ? 2 : 4;
    const uint32_t base =
        regs[XE_GPU_REG_VGT_DMA_BASE] & 0x1FFFFFFF & ~(index_bytes - 1);
    xenos::Endian endian = dma_size.swap_mode;
    if (is_16) {
      if (endian == xenos::Endian::k8in32) {
        endian = xenos::Endian::k8in16;
      } else if (endian == xenos::Endian::k16in32) {
        endian = xenos::Endian::kNone;
      }
    }
    uint32_t count =
        std::min(uint32_t(initiator.num_indices), kMaxBoundsVertices);
    if (indexed) {
      count = std::min(count, uint32_t(dma_size.num_words));
      if (!IsReadable(memory_, base, count * index_bytes)) {
        count = 0;
      }
    }
    const auto mode = regs.Get<reg::PA_SU_SC_MODE_CNTL>();
    const auto vte = regs.Get<reg::PA_CL_VTE_CNTL>();
    const auto window = regs.Get<reg::PA_SC_WINDOW_OFFSET>();
    const uint32_t reset_index =
        regs.Get<reg::VGT_MULTI_PRIM_IB_RESET_INDX>().reset_indx;
    const uint32_t index_offset = regs.Get<reg::VGT_INDX_OFFSET>().indx_offset;
    const uint32_t min_index = regs.Get<reg::VGT_MIN_VTX_INDX>().min_indx;
    const uint32_t max_index = regs.Get<reg::VGT_MAX_VTX_INDX>().max_indx;

    if (!interpreter_) {
      interpreter_ = std::make_unique<ShaderInterpreter>(regs, memory_);
    }
    PositionSink sink;
    interpreter_->SetShader(*vertex_shader);
    interpreter_->SetExportSink(&sink);
    for (uint32_t i = 0; i < count; ++i) {
      uint32_t index = i;
      if (indexed) {
        const void* indices = memory_.TranslatePhysical(base);
        index = is_16 ? static_cast<const uint16_t*>(indices)[i]
                      : static_cast<const uint32_t*>(indices)[i];
        index = xenos::GpuSwap(index, endian) & 0xFFFFFF;
        if (mode.multi_prim_ib_ena && index == reset_index) {
          continue;
        }
      }
      index = std::min(max_index,
                       std::max(min_index, (index + index_offset) & 0xFFFFFF));
      sink.written = 0;
      interpreter_->temp_registers()[0] = float(index);
      interpreter_->Execute();
      if ((sink.written & 0b0011) != 0b0011) {
        continue;
      }
      ++checked;
      float x = sink.position[0], y = sink.position[1];
      if (!vte.vtx_xy_fmt && (sink.written & 0b1000)) {
        x /= sink.position[3];
        y /= sink.position[3];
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
    interpreter_->SetExportSink(nullptr);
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
