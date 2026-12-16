/**
 ******************************************************************************
 * Xenia : Xbox 360 Emulator Research Project                                 *
 ******************************************************************************
 * Copyright 2026 Ben Vanik. All rights reserved.                             *
 * Released under the BSD license - see LICENSE in the root for more details. *
 ******************************************************************************
 */

// The fields of one draws.jsonl line, read from the guest's registers.

#include <algorithm>
#include <cmath>

#include "third_party/fmt/include/fmt/format.h"
#include "xenia/gpu/draw_util.h"
#include "xenia/gpu/qa_capture.h"
#include "xenia/gpu/registers.h"
#include "xenia/gpu/shader.h"
#include "xenia/gpu/texture_info.h"

namespace xe {
namespace gpu {

namespace {

float Finite(float value) { return std::isfinite(value) ? value : 0.0f; }

const char* PrimName(xenos::PrimitiveType type) {
  using Type = xenos::PrimitiveType;
  switch (type) {
    case Type::kPointList:
      return "point_list";
    case Type::kLineList:
      return "line_list";
    case Type::kLineStrip:
      return "line_strip";
    case Type::kTriangleList:
      return "triangle_list";
    case Type::kTriangleFan:
      return "triangle_fan";
    case Type::kTriangleStrip:
      return "triangle_strip";
    case Type::kRectangleList:
      return "rect_list";
    case Type::kQuadList:
      return "quad_list";
    default:
      return "other";
  }
}

const char* BlendFactorName(xenos::BlendFactor factor) {
  static const char* const kNames[] = {
      "zero",         "one",           "unknown",        "unknown",
      "src_color",    "inv_src_color", "src_alpha",      "inv_src_alpha",
      "dst_color",    "inv_dst_color", "dst_alpha",      "inv_dst_alpha",
      "constant",     "inv_constant",  "constant_alpha", "inv_constant_alpha",
      "src_alpha_sat"};
  const uint32_t index = uint32_t(factor);
  return index < 17 ? kNames[index] : "unknown";
}

const char* BlendOpName(xenos::BlendOp op) {
  static const char* const kNames[] = {"add", "subtract", "min", "max",
                                       "rev_subtract"};
  const uint32_t index = uint32_t(op);
  return index < 5 ? kNames[index] : "unknown";
}

const char* CompareName(xenos::CompareFunction func) {
  static const char* const kNames[] = {"never",         "less",    "equal",
                                       "less_equal",    "greater", "not_equal",
                                       "greater_equal", "always"};
  return kNames[uint32_t(func) & 7];
}

const char* ClampName(xenos::ClampMode mode) {
  static const char* const kNames[] = {
      "repeat",        "mirror",         "clamp_edge", "mirror_clamp_edge",
      "clamp_halfway", "mirror_halfway", "border",     "mirror_border"};
  return kNames[uint32_t(mode) & 7];
}

}  // namespace

std::string QaCapture::DrawJson(const RegisterFile& regs,
                                const Shader* vertex_shader,
                                const Shader* pixel_shader,
                                xenos::PrimitiveType prim_type,
                                uint32_t index_count, bool indexed,
                                const QaVertices& vertices) {
  const auto surface = regs.Get<reg::RB_SURFACE_INFO>();
  const auto edram_mode = regs.Get<reg::RB_MODECONTROL>().edram_mode;
  const uint64_t vs_hash = vertex_shader ? vertex_shader->ucode_data_hash() : 0;
  if (edram_mode != xenos::EdramMode::kColorDepth) {
    pixel_shader = nullptr;
  }
  const uint64_t ps_hash = pixel_shader ? pixel_shader->ucode_data_hash() : 0;

  draw_util::Scissor scissor;
  draw_util::GetScissor(regs, scissor);

  const uint32_t color_mask = regs[XE_GPU_REG_RB_COLOR_MASK];
  std::string color_targets;
  uint32_t first_format = 0, first_base = 0;
  bool has_color = false;
  for (uint32_t i = 0; pixel_shader && i < 4; ++i) {
    const uint32_t mask = (color_mask >> (i * 4)) & 0xF;
    if (!mask) {
      continue;
    }
    const auto color = regs.Get<reg::RB_COLOR_INFO>(
        reg::RB_COLOR_INFO::rt_register_indices[i]);
    color_targets += fmt::format(
        "{}{{\"index\":{},\"edram_base\":{},\"fmt\":{},\"exp_bias\":{},"
        "\"write_mask\":{}}}",
        color_targets.empty() ? "" : ",", i, uint32_t(color.color_base),
        uint32_t(color.color_format), int32_t(color.color_exp_bias), mask);
    if (!has_color) {
      has_color = true;
      first_format = uint32_t(color.color_format);
      first_base = color.color_base;
    }
  }
  const auto depth_info = regs.Get<reg::RB_DEPTH_INFO>();
  const char* target_format =
      has_color ? xenos::GetColorRenderTargetFormatName(
                      xenos::ColorRenderTargetFormat(first_format))
      : uint32_t(depth_info.depth_format) ? "depth_d24fs8"
                                          : "depth_d24s8";

  const auto vte = regs.Get<reg::PA_CL_VTE_CNTL>();
  float scale[3] = {1.0f, 1.0f, 1.0f}, offset[3] = {0.0f, 0.0f, 0.0f};
  if (vte.vport_x_scale_ena) {
    scale[0] = regs.Get<float>(XE_GPU_REG_PA_CL_VPORT_XSCALE);
  }
  if (vte.vport_y_scale_ena) {
    scale[1] = regs.Get<float>(XE_GPU_REG_PA_CL_VPORT_YSCALE);
  }
  if (vte.vport_z_scale_ena) {
    scale[2] = regs.Get<float>(XE_GPU_REG_PA_CL_VPORT_ZSCALE);
  }
  if (vte.vport_x_offset_ena) {
    offset[0] = regs.Get<float>(XE_GPU_REG_PA_CL_VPORT_XOFFSET);
  }
  if (vte.vport_y_offset_ena) {
    offset[1] = regs.Get<float>(XE_GPU_REG_PA_CL_VPORT_YOFFSET);
  }
  if (vte.vport_z_offset_ena) {
    offset[2] = regs.Get<float>(XE_GPU_REG_PA_CL_VPORT_ZOFFSET);
  }

  const auto blend = regs.Get<reg::RB_BLENDCONTROL>(
      reg::RB_BLENDCONTROL::rt_register_indices[0]);
  const bool blend_enable =
      blend.color_srcblend != xenos::BlendFactor::kOne ||
      blend.color_destblend != xenos::BlendFactor::kZero ||
      blend.color_comb_fcn != xenos::BlendOp::kAdd ||
      blend.alpha_srcblend != xenos::BlendFactor::kOne ||
      blend.alpha_destblend != xenos::BlendFactor::kZero ||
      blend.alpha_comb_fcn != xenos::BlendOp::kAdd;
  const auto depth = regs.Get<reg::RB_DEPTHCONTROL>();
  const auto color_control = regs.Get<reg::RB_COLORCONTROL>();
  const auto mode = regs.Get<reg::PA_SU_SC_MODE_CNTL>();

  std::string json = fmt::format(
      "\"prim\":\"{}\",\"vtx_count\":{},\"indexed\":{},"
      "\"vs_hash\":\"{:016x}\",\"ps_hash\":\"{:016x}\","
      "\"prog_hash\":\"{:016x}{:016x}\",\"edram_mode\":{},",
      PrimName(prim_type), index_count, indexed, vs_hash, ps_hash, vs_hash,
      ps_hash, uint32_t(edram_mode));
  json += fmt::format(
      "\"target\":{{\"id\":0,\"edram_base\":{},\"w\":{},\"h\":{},"
      "\"fmt\":\"{}\",\"msaa\":{}}},\"color_targets\":[{}],"
      "\"depth_target\":{{\"edram_base\":{},\"fmt\":{}}},",
      has_color ? first_base : uint32_t(depth_info.depth_base),
      std::max(uint32_t(surface.surface_pitch), 1u),
      std::max(scissor.offset[1] + scissor.extent[1], 1u), target_format,
      1u << uint32_t(surface.msaa_samples), color_targets,
      uint32_t(depth_info.depth_base), uint32_t(depth_info.depth_format));
  // Without a viewport scale an axis is already in pixels of the target.
  float viewport_x = offset[0] - std::fabs(scale[0]);
  float viewport_y = offset[1] - std::fabs(scale[1]);
  float viewport_width = 2 * std::fabs(scale[0]);
  float viewport_height = 2 * std::fabs(scale[1]);
  if (!vte.vport_x_scale_ena) {
    viewport_x = 0.0f;
    viewport_width = float(uint32_t(surface.surface_pitch));
  }
  if (!vte.vport_y_scale_ena) {
    viewport_y = 0.0f;
    viewport_height = float(scissor.offset[1] + scissor.extent[1]);
  }
  json += fmt::format(
      "\"viewport\":[{},{},{},{},{},{}],\"scissor\":[{},{},{},{}],",
      Finite(viewport_x), Finite(viewport_y), Finite(viewport_width),
      Finite(viewport_height), Finite(offset[2]), Finite(offset[2] + scale[2]),
      scissor.offset[0], scissor.offset[1], scissor.extent[0],
      scissor.extent[1]);
  json += fmt::format(
      "\"blend\":{{\"enable\":{},\"src_rgb\":\"{}\",\"dst_rgb\":\"{}\","
      "\"op_rgb\":\"{}\",\"src_a\":\"{}\",\"dst_a\":\"{}\",\"op_a\":\"{}\","
      "\"logic_op\":\"none\",\"write_mask\":{}}},",
      blend_enable, BlendFactorName(blend.color_srcblend),
      BlendFactorName(blend.color_destblend), BlendOpName(blend.color_comb_fcn),
      BlendFactorName(blend.alpha_srcblend),
      BlendFactorName(blend.alpha_destblend), BlendOpName(blend.alpha_comb_fcn),
      color_mask & 0xF);
  json += fmt::format(
      "\"depth\":{{\"enable\":{},\"write\":{},\"func\":\"{}\",\"bias\":{}}},"
      "\"stencil\":{{\"enable\":{},\"func\":\"{}\",\"ref_mask\":{}}},"
      "\"alpha_test\":{{\"enable\":{},\"func\":\"{}\",\"ref\":{}}},"
      "\"cull\":\"{}\",",
      bool(depth.z_enable), bool(depth.z_write_enable),
      CompareName(depth.zfunc),
      Finite(regs.Get<float>(XE_GPU_REG_PA_SU_POLY_OFFSET_FRONT_OFFSET)),
      bool(depth.stencil_enable), CompareName(depth.stencilfunc),
      regs[XE_GPU_REG_RB_STENCILREFMASK], bool(color_control.alpha_test_enable),
      CompareName(color_control.alpha_func),
      Finite(regs.Get<float>(XE_GPU_REG_RB_ALPHA_REF)),
      mode.cull_front  ? "front"
      : mode.cull_back ? "back"
                       : "none");
  json +=
      "\"textures\":[" + TexturesJson(regs, vertex_shader, pixel_shader) + "],";
  json += BoundsJson(regs, vertices);
  return json;
}

std::string QaCapture::TexturesJson(const RegisterFile& regs,
                                    const Shader* vertex_shader,
                                    const Shader* pixel_shader) {
  std::string json;
  uint32_t seen = 0;
  for (const Shader* shader : {vertex_shader, pixel_shader}) {
    if (!shader || !shader->is_ucode_analyzed()) {
      continue;
    }
    for (const auto& binding : shader->texture_bindings()) {
      const uint32_t slot = binding.fetch_constant;
      if (slot >= 32 || (seen & (1u << slot))) {
        continue;
      }
      seen |= 1u << slot;
      const xenos::xe_gpu_texture_fetch_t fetch = regs.GetTextureFetch(slot);
      uint32_t width, height = 1;
      switch (fetch.dimension) {
        case xenos::DataDimension::k1D:
          width = fetch.size_1d.width + 1;
          break;
        case xenos::DataDimension::k3D:
          width = fetch.size_3d.width + 1;
          height = fetch.size_3d.height + 1;
          break;
        default:
          width = fetch.size_2d.width + 1;
          height = fetch.size_2d.height + 1;
      }
      json += fmt::format(
          "{}{{\"slot\":{},\"guest_addr\":\"0x{:08x}\",\"fmt\":\"{}\","
          "\"w\":{},\"h\":{},\"mips\":{},\"tiled\":{},"
          "\"wrap\":[\"{}\",\"{}\"],\"filter\":\"{}\",\"sha256\":\"{}\"}}",
          json.empty() ? "" : ",", slot, uint32_t(fetch.base_address) << 12,
          FormatInfo::GetName(fetch.format), width, height,
          uint32_t(fetch.mip_max_level) + 1, bool(fetch.tiled),
          ClampName(fetch.clamp_x), ClampName(fetch.clamp_y),
          fetch.min_filter == xenos::TextureFilter::kPoint ? "point" : "linear",
          TextureDigest(fetch));
    }
  }
  return json;
}

}  // namespace gpu
}  // namespace xe
