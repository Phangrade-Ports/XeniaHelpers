/**
 ******************************************************************************
 * Xenia : Xbox 360 Emulator Research Project                                 *
 ******************************************************************************
 * Copyright 2026 Ben Vanik. All rights reserved.                             *
 * Released under the BSD license - see LICENSE in the root for more details. *
 ******************************************************************************
 */

#ifndef XENIA_GPU_QA_TRACE_REPLAY_H_
#define XENIA_GPU_QA_TRACE_REPLAY_H_

#include <cstdint>
#include <filesystem>
#include <functional>
#include <memory>
#include <string>

// XeniaRedux: --qa-load-snapshot. Replays the .xtr stream of a QASNAP01
// snapshot with no window and no guest CPU thread, and writes the
// phangrade.emu_export.v1 files.
namespace xe {
namespace ui {
class Presenter;
}  // namespace ui
namespace gpu {

class GraphicsSystem;

struct QaReplayOptions {
  std::filesystem::path snapshot;
  std::filesystem::path export_dir;
  // Frames to step past the base vblank; 0 for the snapshot's frame_span.
  uint64_t step_frames = 0;
  // Which stepped frame (from 1) has its render passes saved; 0 for the last.
  uint64_t pass_dump_frame = 0;
  // 0 to take the snapshot's.
  uint64_t rtc_seed = 0;
  std::string helper_git_sha;
  std::string input;
};

enum QaReplayResult {
  kQaReplayOk = 0,
  kQaReplayIncomplete = 1,  // Ran, but something could not be exported.
  kQaReplayRejected = 2,    // The snapshot or the options are not usable.
  kQaReplayFailed = 3,      // The replay hung or crashed.
  kQaReplaySetup = 4,       // The GPU or the output folder could not be set up.
};

using QaGraphicsFactory = std::function<std::unique_ptr<GraphicsSystem>()>;

// Runs one snapshot. The process should exit straight after: GPU threads are
// left running.
int QaRunTraceReplay(const QaReplayOptions& options,
                     const QaGraphicsFactory& create_graphics_system);

// Saves the picture now shown as a PNG. False if there is none or it could not
// be written. hash, if given, receives a digest of the pixels.
bool QaSaveGuestOutput(ui::Presenter* presenter,
                       const std::filesystem::path& path, uint64_t* hash,
                       uint32_t* width, uint32_t* height);

}  // namespace gpu
}  // namespace xe

#endif  // XENIA_GPU_QA_TRACE_REPLAY_H_
