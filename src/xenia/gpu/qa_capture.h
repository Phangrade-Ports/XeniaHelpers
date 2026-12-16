/**
 ******************************************************************************
 * Xenia : Xbox 360 Emulator Research Project                                 *
 ******************************************************************************
 * Copyright 2026 Ben Vanik. All rights reserved.                             *
 * Released under the BSD license - see LICENSE in the root for more details. *
 ******************************************************************************
 */

#ifndef XENIA_GPU_QA_CAPTURE_H_
#define XENIA_GPU_QA_CAPTURE_H_

#include <cstdint>
#include <memory>
#include <string>
#include <unordered_map>
#include <vector>

#include "xenia/base/qa_export.h"
#include "xenia/gpu/qa_edram_image.h"
#include "xenia/gpu/register_file.h"
#include "xenia/gpu/shader_interpreter.h"
#include "xenia/gpu/xenos.h"
#include "xenia/memory.h"

namespace xe {
namespace gpu {

class CommandProcessor;
class Shader;

// The vertex shader is run on the CPU for this many vertices for bbox_px.
constexpr uint32_t kQaBoundsVertices = 256;

// What the vertex shader exported for one vertex.
struct QaVertex {
  float position[4] = {};
  float interpolators[3][4] = {};
  uint32_t written = 0;  // Which position components were exported.
  uint32_t source = 0;   // The place in the draw.
};

struct QaVertices {
  std::vector<QaVertex> vertices;
  std::vector<uint32_t> indices;  // As fetched, empty for auto-indexed draws.
  uint32_t index_stride = 0;
};

// XeniaRedux: draw metadata and per-pass eDRAM snapshots. All calls come from
// the command processor thread.
class QaCapture {
 public:
  QaCapture(redux::qa::Session& session, const Memory& memory);

  // Before the backend issues a draw or a resolve: ends the previous render
  // pass, and snapshots it, while its contents are still in eDRAM.
  void BeforeDraw(CommandProcessor& processor, const RegisterFile& regs);
  void AfterDraw(CommandProcessor& processor, const RegisterFile& regs,
                 xenos::PrimitiveType prim_type, uint32_t index_count,
                 bool indexed, bool succeeded);
  void OnSwap(CommandProcessor& processor);

  // Trace replay, where each stepped frame is one swap: called between frames,
  // while the command processor is idle.
  void BeginReplayFrame(uint64_t frame);
  void EndReplayFrame(uint64_t frame);
  uint32_t draws_in_frame() const;
  bool passes_written() const { return !dumped_passes_.empty(); }

 private:
  // What a render pass draws with; a change of any field starts a new pass.
  struct PassKey {
    uint32_t edram_mode;
    uint32_t pitch;
    uint32_t msaa;
    uint32_t color_used;
    uint32_t color_info[4];
    uint32_t depth_info;
    uint32_t blend_class;
  };
  struct Pass {
    PassKey key;
    QaSurface surface;
    std::vector<uint8_t> start;
    uint32_t height = 1;
    uint32_t first_draw = 0;
    uint32_t last_draw = 0;
    std::string resolves;
  };
  enum class DumpState { kWaiting, kCapturing, kDone };

  static PassKey MakeKey(const RegisterFile& regs);
  static QaSurface SurfaceOf(const PassKey& key);

  uint64_t Frame() const;
  std::vector<uint8_t> ReadEdram(CommandProcessor& processor);
  void ClosePass(const std::vector<uint8_t>& end);
  void WritePassList(bool complete);
  std::string ResolveJson(const RegisterFile& regs) const;

  // qa_draw_record.cc
  std::string DrawJson(const RegisterFile& regs, const Shader* vertex_shader,
                       const Shader* pixel_shader,
                       xenos::PrimitiveType prim_type, uint32_t index_count,
                       bool indexed, const QaVertices& vertices);
  std::string TexturesJson(const RegisterFile& regs,
                           const Shader* vertex_shader,
                           const Shader* pixel_shader);
  std::string BoundsJson(const RegisterFile& regs, const QaVertices& vertices);
  std::string TextureDigest(const xenos::xe_gpu_texture_fetch_t& fetch);

  // qa_geometry.cc
  QaVertices RunVertices(const RegisterFile& regs, const Shader* vertex_shader);
  // Writes the PGEOM001 record; the draw's geom_ref member, or nothing.
  std::string WriteGeometry(const RegisterFile& regs,
                            const Shader* vertex_shader,
                            xenos::PrimitiveType prim_type,
                            const QaVertices& vertices, uint64_t vblank,
                            uint32_t draw);

  redux::qa::Session& session_;
  const Memory& memory_;
  std::unique_ptr<ShaderInterpreter> interpreter_;

  uint64_t frame_ = 0;
  uint32_t draw_in_frame_ = 0;
  uint32_t swap_ = 0;
  uint32_t draw_in_swap_ = 0;
  uint32_t passes_in_swap_ = 0;
  bool pass_open_ = false;
  Pass pass_;

  DumpState dump_state_ = DumpState::kWaiting;
  std::filesystem::path dump_dir_;
  uint64_t dump_vblank_ = 0;
  uint32_t dump_swap_ = 0;
  std::vector<std::string> dumped_passes_;

  // Cleared every frame.
  std::unordered_map<uint64_t, std::string> texture_digests_;
};

// Set once before the title launches, null unless draws or passes are wanted.
inline QaCapture* qa_capture = nullptr;

}  // namespace gpu
}  // namespace xe

#endif  // XENIA_GPU_QA_CAPTURE_H_
