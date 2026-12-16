/**
 ******************************************************************************
 * Xenia : Xbox 360 Emulator Research Project                                 *
 ******************************************************************************
 * Copyright 2026 Ben Vanik. All rights reserved.                             *
 * Released under the BSD license - see LICENSE in the root for more details. *
 ******************************************************************************
 */

#include "xenia/gpu/qa_capture.h"

#include <algorithm>
#include <cstring>

#include "third_party/fmt/include/fmt/format.h"
#include "xenia/base/filesystem.h"
#include "xenia/base/redux.h"
#include "xenia/gpu/command_processor.h"
#include "xenia/gpu/draw_util.h"
#include "xenia/gpu/registers.h"

namespace xe {
namespace gpu {

namespace {

constexpr size_t kMaxDumpedPasses = 512;

const char* BlendClassName(uint32_t blend_class) {
  static const char* const kNames[] = {"opaque", "alpha", "additive", "other"};
  return kNames[blend_class & 3];
}

uint32_t BlendClass(const reg::RB_BLENDCONTROL& blend) {
  using Factor = xenos::BlendFactor;
  if (blend.color_comb_fcn != xenos::BlendOp::kAdd) {
    return 3;
  }
  if (blend.color_srcblend == Factor::kOne &&
      blend.color_destblend == Factor::kZero) {
    return 0;
  }
  if (blend.color_destblend == Factor::kOneMinusSrcAlpha) {
    return 1;
  }
  return blend.color_destblend == Factor::kOne ? 2 : 3;
}

}  // namespace

QaCapture::QaCapture(redux::qa::Session& session, const Memory& memory)
    : session_(session), memory_(memory) {
  // Frames are counted from 1, so the first can be captured from the start.
  if (session_.options().pass_dump_frame == 1) {
    dump_state_ = DumpState::kCapturing;
  }
}

uint64_t QaCapture::Frame() const {
  // The vblank in progress.
  return redux::vblank_count.load(std::memory_order_relaxed) + 1;
}

QaCapture::PassKey QaCapture::MakeKey(const RegisterFile& regs) {
  PassKey key;
  std::memset(&key, 0, sizeof(key));
  auto surface = regs.Get<reg::RB_SURFACE_INFO>();
  key.edram_mode = uint32_t(regs.Get<reg::RB_MODECONTROL>().edram_mode);
  key.pitch = surface.surface_pitch;
  key.msaa = uint32_t(surface.msaa_samples);
  const uint32_t color_mask = regs[XE_GPU_REG_RB_COLOR_MASK];
  if (key.edram_mode == uint32_t(xenos::EdramMode::kColorDepth)) {
    for (uint32_t i = 0; i < 4; ++i) {
      if ((color_mask >> (i * 4)) & 0xF) {
        key.color_used |= 1 << i;
        key.color_info[i] =
            regs[reg::RB_COLOR_INFO::rt_register_indices[i]] & 0x000F07FF;
      }
    }
  }
  if (key.color_used) {
    key.blend_class = BlendClass(regs.Get<reg::RB_BLENDCONTROL>(
        reg::RB_BLENDCONTROL::rt_register_indices[0]));
  } else {
    key.depth_info = regs[XE_GPU_REG_RB_DEPTH_INFO] & 0x000107FF;
  }
  return key;
}

QaSurface QaCapture::SurfaceOf(const PassKey& key) {
  QaSurface surface;
  surface.pitch = key.pitch;
  surface.msaa = xenos::MsaaSamples(key.msaa);
  if (key.color_used) {
    uint32_t index = 0;
    while (!(key.color_used & (1 << index))) {
      ++index;
    }
    surface.base_tiles = key.color_info[index] & 0x7FF;
    surface.format = key.color_info[index] >> 16;
  } else {
    surface.is_depth = true;
    surface.base_tiles = key.depth_info & 0x7FF;
    surface.format = key.depth_info >> 16;
  }
  return surface;
}

std::vector<uint8_t> QaCapture::ReadEdram(CommandProcessor& processor) {
  std::vector<uint8_t> edram;
  if (!processor.QaReadEdram(edram)) {
    session_.Drop("eDRAM could not be read back (needs d3d12 at 1x scale)");
    edram.clear();
  }
  return edram;
}

void QaCapture::BeforeDraw(CommandProcessor& processor,
                           const RegisterFile& regs) {
  const bool capturing = dump_state_ == DumpState::kCapturing;
  if (regs.Get<reg::RB_MODECONTROL>().edram_mode == xenos::EdramMode::kCopy) {
    // A resolve reads the pass, and may clear it: snapshot first.
    if (pass_open_) {
      pass_.resolves = ResolveJson(regs);
      ClosePass(capturing ? ReadEdram(processor) : std::vector<uint8_t>());
    }
    return;
  }
  if (!regs.Get<reg::RB_SURFACE_INFO>().surface_pitch) {
    return;
  }
  const PassKey key = MakeKey(regs);
  if (pass_open_ && !std::memcmp(&key, &pass_.key, sizeof(key))) {
    return;
  }
  std::vector<uint8_t> edram;
  if (capturing) {
    edram = ReadEdram(processor);
  }
  if (pass_open_) {
    ClosePass(edram);
  }
  pass_ = Pass();
  pass_.key = key;
  pass_.surface = SurfaceOf(key);
  pass_.start = std::move(edram);
  pass_.first_draw = pass_.last_draw = draw_in_swap_;
  pass_open_ = true;
  ++passes_in_swap_;
}

void QaCapture::AfterDraw(CommandProcessor& processor, const RegisterFile& regs,
                          xenos::PrimitiveType prim_type, uint32_t index_count,
                          bool indexed, bool succeeded) {
  const uint64_t frame = Frame();
  if (frame != frame_) {
    frame_ = frame;
    draw_in_frame_ = 0;
    texture_digests_.clear();
  }
  const bool resolve =
      regs.Get<reg::RB_MODECONTROL>().edram_mode == xenos::EdramMode::kCopy;
  const uint32_t pass_id = passes_in_swap_ ? passes_in_swap_ - 1 : 0;
  const uint32_t pitch = regs.Get<reg::RB_SURFACE_INFO>().surface_pitch;
  if (pass_open_ && !resolve && pitch) {
    draw_util::Scissor scissor;
    draw_util::GetScissor(regs, scissor);
    pass_.height =
        std::max(pass_.height, scissor.offset[1] + scissor.extent[1]);
    pass_.last_draw = draw_in_swap_;
  }
  if (session_.options().draws) {
    std::string line = fmt::format(
        "{{\"vblank\":{},\"n\":{},\"pass_id\":{},\"swap\":{},\"swap_draw\":{},",
        frame, draw_in_frame_, pass_id, swap_, draw_in_swap_);
    if (resolve) {
      line +=
          "\"k\":\"skip\",\"reason\":\"resolve\",\"expected\":true,"
          "\"resolve\":" +
          ResolveJson(regs) + "}";
    } else if (!pitch) {
      line += "\"k\":\"skip\",\"reason\":\"no surface\",\"expected\":true}";
    } else {
      line += succeeded ? "\"k\":\"draw\","
                        : "\"k\":\"skip\",\"reason\":\"backend failed\","
                          "\"expected\":false,";
      const Shader* vertex_shader = processor.active_vertex_shader();
      const QaVertices vertices = RunVertices(regs, vertex_shader);
      line += DrawJson(regs, vertex_shader, processor.active_pixel_shader(),
                       prim_type, index_count, indexed, vertices);
      if (session_.options().geometry) {
        line += WriteGeometry(regs, vertex_shader, prim_type, vertices, frame,
                              draw_in_frame_);
      }
      line += "}";
    }
    session_.Draw(line);
  }
  ++draw_in_frame_;
  ++draw_in_swap_;
}

void QaCapture::OnSwap(CommandProcessor& processor) {
  const uint64_t wanted = session_.options().pass_dump_frame;
  if (dump_state_ == DumpState::kCapturing && passes_in_swap_) {
    if (pass_open_) {
      ClosePass(ReadEdram(processor));
    }
    WritePassList(true);
    dump_state_ = DumpState::kDone;
  } else if (dump_state_ == DumpState::kWaiting && wanted &&
             Frame() >= wanted) {
    // The next swap-to-swap frame is the one dumped.
    dump_state_ = DumpState::kCapturing;
  }
  // A pass does not carry over a swap.
  pass_open_ = false;
  pass_ = Pass();
  passes_in_swap_ = 0;
  draw_in_swap_ = 0;
  ++swap_;
}

void QaCapture::BeginReplayFrame(uint64_t frame) {
  if (session_.options().pass_dump_frame == frame &&
      dump_state_ == DumpState::kWaiting) {
    dump_state_ = DumpState::kCapturing;
  }
}

void QaCapture::EndReplayFrame(uint64_t frame) {
  // A frame without a render pass must not dump the one after it.
  if (session_.options().pass_dump_frame == frame) {
    dump_state_ = DumpState::kDone;
  }
}

uint32_t QaCapture::draws_in_frame() const {
  return frame_ == Frame() - 1 ? draw_in_frame_ : 0;
}

void QaCapture::ClosePass(const std::vector<uint8_t>& end) {
  pass_open_ = false;
  if (dump_state_ != DumpState::kCapturing) {
    return;
  }
  if (dumped_passes_.size() >= kMaxDumpedPasses) {
    session_.Drop("more render passes than the pass dump holds");
    return;
  }
  if (dumped_passes_.empty()) {
    dump_dir_ = session_.options().dir / "passes" /
                fmt::format("frame_{:06}", session_.options().pass_dump_frame);
    std::error_code ec;
    std::filesystem::create_directories(dump_dir_, ec);
    dump_vblank_ = Frame();
    dump_swap_ = swap_;
  }
  const size_t index = dumped_passes_.size();
  const std::string png = fmt::format("pass_{:02}.png", index);
  const QaSurface& surface = pass_.surface;
  QaPassImage image;
  if (!pass_.start.empty() && !end.empty()) {
    image = QaSavePassImage(surface, pass_.height, pass_.start, end,
                            dump_dir_ / png);
    if (!image.written) {
      session_.Drop("a pass PNG could not be written");
    }
  }
  dumped_passes_.push_back(fmt::format(
      "{{\"pass_idx\":{},\"draw_start\":{},\"draw_end\":{},"
      "\"blend_mode\":\"{}\",\"target\":{{\"kind\":\"{}\",\"edram_base\":{},"
      "\"w\":{},\"h\":{},\"fmt\":{},\"msaa\":{}}},\"changed_pixels\":{},"
      "\"total_pixels\":{},\"png_path\":{},\"resolve\":{}}}",
      index, pass_.first_draw, pass_.last_draw,
      BlendClassName(pass_.key.blend_class),
      surface.is_depth ? "depth" : "color", surface.base_tiles, image.width,
      image.height, surface.format, 1u << pass_.key.msaa, image.changed,
      uint64_t(image.width) * image.height,
      image.written ? "\"" + png + "\"" : "null",
      pass_.resolves.empty() ? "null" : pass_.resolves));
  pass_.start.clear();
  // Kept up to date in case the run ends in the middle of the frame.
  WritePassList(false);
}

void QaCapture::WritePassList(bool complete) {
  if (dumped_passes_.empty()) {
    return;
  }
  std::string json = fmt::format(
      "{{\"schema\":\"phangrade.emu_export.v1\",\"frame\":{},\"vblank\":{},"
      "\"swap\":{},\"complete\":{},\"passes\":[",
      session_.options().pass_dump_frame, dump_vblank_, dump_swap_, complete);
  for (size_t i = 0; i < dumped_passes_.size(); ++i) {
    json += (i ? ",\n" : "\n") + dumped_passes_[i];
  }
  json += "\n]}\n";
  if (FILE* file = xe::filesystem::OpenFile(dump_dir_ / "passes.json", "wb")) {
    std::fwrite(json.data(), 1, json.size(), file);
    std::fclose(file);
  } else {
    session_.Drop("passes.json could not be written");
  }
}

std::string QaCapture::ResolveJson(const RegisterFile& regs) const {
  auto control = regs.Get<reg::RB_COPY_CONTROL>();
  auto info = regs.Get<reg::RB_COPY_DEST_INFO>();
  auto pitch = regs.Get<reg::RB_COPY_DEST_PITCH>();
  return fmt::format(
      "{{\"source\":{},\"command\":{},\"dest_addr\":\"0x{:08x}\","
      "\"dest_pitch\":{},\"dest_height\":{},\"dest_fmt\":{},"
      "\"color_clear\":{},\"depth_clear\":{}}}",
      uint32_t(control.copy_src_select), uint32_t(control.copy_command),
      regs[XE_GPU_REG_RB_COPY_DEST_BASE], uint32_t(pitch.copy_dest_pitch),
      uint32_t(pitch.copy_dest_height), uint32_t(info.copy_dest_format),
      bool(control.color_clear_enable), bool(control.depth_clear_enable));
}

}  // namespace gpu
}  // namespace xe
