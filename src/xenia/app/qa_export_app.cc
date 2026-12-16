/**
 ******************************************************************************
 * Xenia : Xbox 360 Emulator Research Project                                 *
 ******************************************************************************
 * Copyright 2026 Ben Vanik. All rights reserved.                             *
 * Released under the BSD license - see LICENSE in the root for more details. *
 ******************************************************************************
 */

#include "xenia/app/qa_export_app.h"

#include <algorithm>
#include <atomic>
#include <cstdlib>
#include <fstream>
#include <memory>
#include <mutex>

#include "third_party/fmt/include/fmt/format.h"
#include "third_party/stb/stb_image_write.h"
#include "version.h"
#include "xenia/app/qa_ram_tracker.h"
#include "xenia/apu/conversion.h"
#include "xenia/base/cvar.h"
#include "xenia/base/filesystem.h"
#include "xenia/base/logging.h"
#include "xenia/base/qa_export.h"
#include "xenia/base/redux.h"
#include "xenia/emulator.h"
#include "xenia/gpu/graphics_system.h"
#include "xenia/gpu/qa_capture.h"
#include "xenia/ui/presenter.h"

DEFINE_transient_path(qa_export, "",
                      "XeniaRedux: write data about the run (frames, draws, "
                      "memory, audio) to this folder. Runs without a window.",
                      "Redux");
DEFINE_CVar(qa_vblanks, 0, "XeniaRedux: end a --qa_export run after N vblanks.",
            "Redux", true, uint64_t);
DEFINE_CVar(qa_max_frames, 0, "XeniaRedux: the same as --qa_vblanks.", "Redux",
            true, uint64_t);
DEFINE_CVar(qa_png_every, 0,
            "XeniaRedux: with --qa_export, save the picture every N vblanks.",
            "Redux", true, uint64_t);
DEFINE_transient_bool(qa_ram_deltas, false,
                      "XeniaRedux: with --qa_export, hash guest memory pages "
                      "every vblank.",
                      "Redux");
DEFINE_transient_bool(qa_audio, false,
                      "XeniaRedux: with --qa_export, record the audio.",
                      "Redux");
DEFINE_transient_bool(qa_draws, false,
                      "XeniaRedux: with --qa_export, list every draw.",
                      "Redux");
DEFINE_CVar(qa_pass_dump_frame, 0,
            "XeniaRedux: with --qa_export, save each render pass of the first "
            "frame drawn at or after vblank N.",
            "Redux", true, uint64_t);
DECLARE_string(replay_input);

namespace xe {
namespace app {
namespace qa_export {

namespace {

struct State {
  redux::qa::Session session;
  redux::qa::RunInfo info;
  std::unique_ptr<gpu::QaCapture> capture;
  std::unique_ptr<QaRamTracker> ram;
  Emulator* emulator = nullptr;
  // Held while a vblank is recorded, so Finish cannot cut one in half.
  std::mutex vblank_mutex;
  std::atomic<bool> finished{false};
  std::atomic<size_t> audio_client{SIZE_MAX};
};
State* state = nullptr;

void RecordAudio(size_t client, const float* samples) {
  constexpr size_t kFrames = 256;
  size_t first = SIZE_MAX;
  state->audio_client.compare_exchange_strong(first, client);
  // One stream is written: that of the first driver to submit.
  if (state->audio_client != client) {
    state->session.AudioIgnoredFrames(kFrames);
    return;
  }
  float stereo[kFrames * 2];
  apu::conversion::sequential_6_BE_to_interleaved_2_LE(stereo, samples,
                                                       kFrames);
  int16_t pcm[kFrames * 2];
  for (size_t i = 0; i < kFrames * 2; ++i) {
    pcm[i] = int16_t(std::max(-1.0f, std::min(1.0f, stereo[i])) * 32767.0f);
  }
  state->session.Audio(pcm, kFrames);
}

void SaveFrame(uint64_t vblank) {
  auto graphics_system = state->emulator->graphics_system();
  ui::Presenter* presenter =
      graphics_system ? graphics_system->presenter() : nullptr;
  ui::RawImage image;
  if (!presenter || !presenter->CaptureGuestOutput(image)) {
    // Nothing has been shown yet.
    XELOGI("QA export: no picture at vblank {}", vblank);
    return;
  }
  // The fourth byte of a captured pixel is unused.
  for (uint32_t y = 0; y < image.height; ++y) {
    for (uint32_t x = 0; x < image.width; ++x) {
      image.data[y * image.stride + x * 4 + 3] = 0xFF;
    }
  }
  std::ofstream file(state->session.options().dir / "frames" /
                         fmt::format("frame_{:06}.png", vblank),
                     std::ios::binary);
  const int written = stbi_write_png_to_func(
      [](void* context, void* data, int size) {
        static_cast<std::ofstream*>(context)->write(
            static_cast<const char*>(data), size);
      },
      &file, int(image.width), int(image.height), 4, image.data.data(),
      int(image.stride));
  file.close();
  if (written && file) {
    state->session.FrameCaptured(vblank);
  } else {
    state->session.Drop("a frame PNG could not be written");
  }
}

}  // namespace

bool Requested() { return !cvars::qa_export.empty(); }

void Start(Emulator* emulator, const std::filesystem::path& media) {
  if (!Requested() || state) {
    return;
  }
  redux::qa::Options options;
  options.dir = cvars::qa_export;
  options.max_vblanks = cvars::qa_vblanks;
  if (cvars::qa_max_frames &&
      (!options.max_vblanks || cvars::qa_max_frames < options.max_vblanks)) {
    options.max_vblanks = cvars::qa_max_frames;
  }
  options.png_every = cvars::qa_png_every;
  options.pass_dump_frame = cvars::qa_pass_dump_frame;
  options.ram_deltas = cvars::qa_ram_deltas;
  options.audio = cvars::qa_audio;
  options.draws = cvars::qa_draws;

  // Lives until the process exits: hooks on other threads hold it.
  state = new State();
  state->emulator = emulator;
  bool opened = state->session.Open(options);
  if (opened && options.ram_deltas) {
    state->ram = std::make_unique<QaRamTracker>(*emulator->memory());
    opened = state->ram->Open(options.dir);
    state->info.ram_page_count = QaRamTracker::kPageCount;
  }
  if (!opened) {
    XELOGE("QA export: could not create the files in {}", options.dir);
    xe::FlushLog();
    std::quick_exit(EXIT_FAILURE);
  }

  // File names only: full paths would record where this machine keeps things.
  state->info.helper_git_sha = XE_BUILD_COMMIT;
  state->info.media_file = xe::path_to_utf8(media.filename());
  state->info.input =
      cvars::replay_input.empty()
          ? "none"
          : xe::path_to_utf8(xe::to_path(cvars::replay_input).filename());
  state->session.SetRunInfo(state->info);

  if (options.draws || options.pass_dump_frame) {
    state->capture =
        std::make_unique<gpu::QaCapture>(state->session, *emulator->memory());
    gpu::qa_capture = state->capture.get();
  }
  if (options.audio) {
    redux::audio_hook = RecordAudio;
  }
}

bool OnVblank(uint64_t vblank) {
  if (!state) {
    return false;
  }
  std::lock_guard<std::mutex> lock(state->vblank_mutex);
  if (state->finished) {
    return false;
  }
  const redux::qa::Options& options = state->session.options();
  if (options.png_every && !(vblank % options.png_every)) {
    SaveFrame(vblank);
  }
  std::string ram;
  if (state->ram) {
    ram = state->ram->Capture(vblank);
    if (ram.empty()) {
      state->session.Drop("memory hashes could not be written");
    }
  }
  state->session.Digest(vblank, ram);
  return options.max_vblanks && vblank >= options.max_vblanks;
}

void Finish() {
  if (!state) {
    return;
  }
  std::lock_guard<std::mutex> lock(state->vblank_mutex);
  if (state->finished.exchange(true)) {
    return;
  }
  const uint32_t title_id = state->emulator->title_id();
  if (title_id) {
    state->info.game_id = fmt::format("{:08X}", title_id);
  }
  state->session.SetRunInfo(state->info);
  if (state->ram) {
    state->ram->Close();
  }
  state->session.Finalize(true);
  XELOGI("QA export: written to {}", state->session.options().dir);
}

}  // namespace qa_export
}  // namespace app
}  // namespace xe
