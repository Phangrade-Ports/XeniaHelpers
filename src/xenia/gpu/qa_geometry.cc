/**
 ******************************************************************************
 * Xenia : Xbox 360 Emulator Research Project                                 *
 ******************************************************************************
 * Copyright 2026 Ben Vanik. All rights reserved.                             *
 * Released under the BSD license - see LICENSE in the root for more details. *
 ******************************************************************************
 */

// The vertices of a draw, from running its vertex shader on the CPU, and their
// PGEOM001 record in bones_or_verts.bin: the used constant slots, the 256 VS
// and 256 PS float constants with the bool and loop words, the indices, and
// the post-shader vertices (position, o0.xy, o1 and o2 packed).

#include <algorithm>
#include <cmath>
#include <cstring>

#include "third_party/fmt/include/fmt/format.h"
#include "xenia/base/math.h"
#include "xenia/base/qa_export_common.h"
#include "xenia/gpu/qa_capture.h"
#include "xenia/gpu/registers.h"
#include "xenia/gpu/shader.h"
#include "xenia/gpu/ucode.h"

namespace xe {
namespace gpu {

namespace {

constexpr uint32_t kMaxGeometryVertices = 65536;
constexpr uint32_t kBoolLoopWords = 8 + 32;

class VertexSink : public ShaderInterpreter::ExportSink {
 public:
  void Export(ucode::ExportRegister export_register, const float* value,
              uint32_t value_mask) override {
    float* target = nullptr;
    if (export_register == ucode::ExportRegister::kVSPosition) {
      target = vertex.position;
      for (uint32_t i = 0; i < 4; ++i) {
        if (value_mask & (1 << i)) {
          vertex.written |= 1 << i;
        }
      }
    } else if (uint32_t(export_register) < 3) {
      target = vertex.interpolators[uint32_t(export_register)];
    }
    for (uint32_t i = 0; target && i < 4; ++i) {
      if (value_mask & (1 << i)) {
        target[i] = value[i];
      }
    }
  }
  QaVertex vertex;
};

uint32_t PackRgba8(const float* value) {
  uint32_t packed = 0;
  for (uint32_t i = 0; i < 4; ++i) {
    const float channel = std::isfinite(value[i])
                              ? std::min(std::max(value[i], 0.0f), 1.0f)
                              : 0.0f;
    packed |= uint32_t(channel * 255.0f + 0.5f) << (i * 8);
  }
  return packed;
}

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

void Append(std::vector<uint8_t>& out, const void* data, size_t size) {
  const auto* bytes = static_cast<const uint8_t*>(data);
  out.insert(out.end(), bytes, bytes + size);
}

void Align16(std::vector<uint8_t>& out) { out.resize((out.size() + 15) & ~15); }

}  // namespace

QaVertices QaCapture::RunVertices(const RegisterFile& regs,
                                  const Shader* vertex_shader) {
  QaVertices result;
  const auto initiator = regs.Get<reg::VGT_DRAW_INITIATOR>();
  const bool indexed = initiator.source_select == xenos::SourceSelect::kDMA;
  const bool tessellated =
      xenos::IsMajorModeExplicit(initiator.major_mode, initiator.prim_type) &&
      regs.Get<reg::VGT_OUTPUT_PATH_CNTL>().path_select ==
          xenos::VGTOutputPath::kTessellationEnable;
  if (!vertex_shader || !vertex_shader->is_ucode_analyzed() || tessellated ||
      (!indexed &&
       initiator.source_select != xenos::SourceSelect::kAutoIndex) ||
      !ShaderInterpreter::CanInterpretShader(*vertex_shader)) {
    return result;
  }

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
  // Live recording only checks bounds; a replay keeps every vertex.
  uint32_t count = std::min(
      uint32_t(initiator.num_indices),
      session_.options().geometry ? kMaxGeometryVertices : kQaBoundsVertices);
  if (indexed) {
    count = std::min(count, uint32_t(dma_size.num_words));
    if (!IsReadable(memory_, base, count * index_bytes)) {
      count = 0;
    }
    result.index_stride = index_bytes;
  }
  const auto mode = regs.Get<reg::PA_SU_SC_MODE_CNTL>();
  const uint32_t reset_index =
      regs.Get<reg::VGT_MULTI_PRIM_IB_RESET_INDX>().reset_indx;
  const uint32_t index_offset = regs.Get<reg::VGT_INDX_OFFSET>().indx_offset;
  const uint32_t min_index = regs.Get<reg::VGT_MIN_VTX_INDX>().min_indx;
  const uint32_t max_index = regs.Get<reg::VGT_MAX_VTX_INDX>().max_indx;

  if (!interpreter_) {
    interpreter_ = std::make_unique<ShaderInterpreter>(regs, memory_);
  }
  VertexSink sink;
  interpreter_->SetShader(*vertex_shader);
  interpreter_->SetExportSink(&sink);
  result.vertices.reserve(count);
  for (uint32_t i = 0; i < count; ++i) {
    uint32_t index = i;
    if (indexed) {
      const void* indices = memory_.TranslatePhysical(base);
      index = is_16 ? static_cast<const uint16_t*>(indices)[i]
                    : static_cast<const uint32_t*>(indices)[i];
      index = xenos::GpuSwap(index, endian);
      result.indices.push_back(index);
      index &= 0xFFFFFF;
      if (mode.multi_prim_ib_ena && index == reset_index) {
        continue;
      }
    }
    index = std::min(max_index,
                     std::max(min_index, (index + index_offset) & 0xFFFFFF));
    sink.vertex = QaVertex();
    interpreter_->temp_registers()[0] = float(index);
    interpreter_->Execute();
    sink.vertex.source = i;
    result.vertices.push_back(sink.vertex);
  }
  interpreter_->SetExportSink(nullptr);
  return result;
}

std::string QaCapture::WriteGeometry(const RegisterFile& regs,
                                     const Shader* vertex_shader,
                                     xenos::PrimitiveType prim_type,
                                     const QaVertices& vertices,
                                     uint64_t vblank, uint32_t draw) {
  std::vector<uint8_t> payload;
  std::vector<uint16_t> slots;
  if (vertex_shader && vertex_shader->is_ucode_analyzed()) {
    const auto& map = vertex_shader->constant_register_map();
    for (uint32_t i = 0; i < 256; ++i) {
      if (map.float_bitmap[i / 64] & (uint64_t(1) << (i % 64))) {
        slots.push_back(uint16_t(i));
      }
    }
  }
  Append(payload, slots.data(), slots.size() * sizeof(uint16_t));
  Align16(payload);

  // The float constants as each shader sees them, from its own base.
  const uint32_t bases[2] = {uint32_t(regs.Get<reg::SQ_VS_CONST>().base),
                             uint32_t(regs.Get<reg::SQ_PS_CONST>().base)};
  for (uint32_t base : bases) {
    for (uint32_t i = 0; i < 256; ++i) {
      const uint32_t constant = (base + i) & 511;
      uint32_t values[4];
      for (uint32_t j = 0; j < 4; ++j) {
        values[j] = regs[XE_GPU_REG_SHADER_CONSTANT_000_X + constant * 4 + j];
      }
      Append(payload, values, sizeof(values));
    }
  }
  for (uint32_t i = 0; i < kBoolLoopWords; ++i) {
    const uint32_t value =
        i < 8 ? regs[XE_GPU_REG_SHADER_CONSTANT_BOOL_000_031 + i]
              : regs[XE_GPU_REG_SHADER_CONSTANT_LOOP_00 + (i - 8)];
    Append(payload, &value, sizeof(value));
  }

  for (uint32_t index : vertices.indices) {
    const uint16_t narrow = uint16_t(index);
    Append(payload,
           vertices.index_stride == 2 ? static_cast<const void*>(&narrow)
                                      : static_cast<const void*>(&index),
           vertices.index_stride);
  }
  Align16(payload);

  for (const QaVertex& vertex : vertices.vertices) {
    QaPostVertex out;
    out.x = vertex.position[0];
    out.y = vertex.position[1];
    out.z = vertex.position[2];
    out.w = vertex.position[3];
    out.u = vertex.interpolators[0][0];
    out.v = vertex.interpolators[0][1];
    out.base = PackRgba8(vertex.interpolators[1]);
    out.offset = PackRgba8(vertex.interpolators[2]);
    Append(payload, &out, sizeof(out));
  }

  using Type = xenos::PrimitiveType;
  QaDraw header = {};
  header.vblank = uint32_t(vblank);
  header.draw_n = draw;
  header.topo = prim_type == Type::kTriangleStrip ? QA_TRI_STRIP
                : prim_type == Type::kQuadList    ? QA_QUADS
                : prim_type == Type::kLineList || prim_type == Type::kLineStrip
                    ? QA_LINES
                : prim_type == Type::kPointList ? QA_POINTS
                                                : QA_TRI_LIST;
  header.flags = QA_VS | QA_PS | (vertices.vertices.empty() ? 0 : QA_POST) |
                 (vertices.indices.empty() ? 0 : QA_INDICES);
  header.matrix_floats = 2 * 256 * 4 + kBoolLoopWords;
  header.active_slot_count = uint16_t(slots.size());
  header.post_vtx_count = uint32_t(vertices.vertices.size());
  header.post_vtx_stride_floats = sizeof(QaPostVertex) / sizeof(float);
  header.index_stride_bytes =
      uint16_t(vertices.indices.empty() ? 0 : vertices.index_stride);
  header.index_count = uint32_t(vertices.indices.size());
  const uint64_t offset =
      session_.Geometry(header, payload.data(), payload.size());
  if (!offset) {
    return "";
  }
  return fmt::format(
      ",\"geom_ref\":{{\"offset\":{},\"bytes\":{},"
      "\"matrix_kind\":\"x360_vs_ps_256\",\"matrix_count\":512,"
      "\"pre_vtx_count\":0,\"post_vtx_count\":{}}}",
      offset, sizeof(header) + payload.size(), header.post_vtx_count);
}

}  // namespace gpu
}  // namespace xe
