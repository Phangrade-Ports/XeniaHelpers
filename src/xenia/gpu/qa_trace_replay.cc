/**
 ******************************************************************************
 * Xenia : Xbox 360 Emulator Research Project                                 *
 ******************************************************************************
 * Copyright 2026 Ben Vanik. All rights reserved.                             *
 * Released under the BSD license - see LICENSE in the root for more details. *
 ******************************************************************************
 */

#include "xenia/gpu/qa_trace_replay.h"

#include "xenia/base/platform.h"
#if XE_PLATFORM_WIN32
#include "xenia/base/platform_win.h"
#endif

#include <chrono>
#include <cstdio>
#include <fstream>

#include "third_party/fmt/include/fmt/format.h"
#include "third_party/stb/stb_image_write.h"
#include "xenia/base/logging.h"
#include "xenia/base/qa_export.h"
#include "xenia/base/qa_export_common.h"
#include "xenia/base/redux.h"
#include "xenia/base/string.h"
#include "xenia/base/system.h"
#include "xenia/emulator.h"
#include "xenia/gpu/gpu_flags.h"
#include "xenia/gpu/graphics_system.h"
#include "xenia/gpu/qa_capture.h"
#include "xenia/gpu/qa_snapshot.h"
#include "xenia/gpu/trace_player.h"
#include "xenia/ui/presenter.h"

namespace xe {
namespace gpu {

namespace {

constexpr auto kFrameTimeout = std::chrono::seconds(120);
constexpr const char* kTraceName = "qa_replay.tmp.xtr";

// What a hang or a crash still has to tidy up.
TracePlayer* active_player = nullptr;
std::filesystem::path temporary_trace;
std::filesystem::path temporary_storage;

void RemoveTemporaryTrace() {
  // The player holds the file mapped.
  if (active_player) {
    active_player->Close();
    active_player = nullptr;
  }
  if (!temporary_trace.empty()) {
    std::error_code ec;
    std::filesystem::remove(temporary_trace, ec);
    temporary_trace.clear();
  }
  if (!temporary_storage.empty()) {
    std::error_code ignored;
    std::filesystem::remove_all(temporary_storage, ignored);
  }
}

void Report(const std::string& message) {
  XELOGE("QA replay: {}", message);
  std::fprintf(stderr, "QA replay: %s\n", message.c_str());
  std::fflush(stderr);
}

[[noreturn]] void Abandon(const std::string& message) {
  Report(message);
  RemoveTemporaryTrace();
  xe::FlushLog();
#if XE_PLATFORM_WIN32
  TerminateProcess(GetCurrentProcess(), kQaReplayFailed);
#endif
  std::_Exit(kQaReplayFailed);
}

#if XE_PLATFORM_WIN32
// Replaces the app's filter, which shows a message box.
LONG WINAPI OnCrash(EXCEPTION_POINTERS* exception) {
  static bool crashing = false;
  if (!crashing) {
    crashing = true;
    Abandon(fmt::format("crashed, exception 0x{:08x} at {}",
                        uint32_t(exception->ExceptionRecord->ExceptionCode),
                        exception->ExceptionRecord->ExceptionAddress));
  }
  TerminateProcess(GetCurrentProcess(), kQaReplayFailed);
  return EXCEPTION_EXECUTE_HANDLER;
}
#endif

}  // namespace

bool QaSaveGuestOutput(ui::Presenter* presenter,
                       const std::filesystem::path& path, uint64_t* hash,
                       uint32_t* width, uint32_t* height) {
  ui::RawImage image;
  if (!presenter || !presenter->CaptureGuestOutput(image)) {
    return false;
  }
  // The fourth byte of a captured pixel is unused.
  for (uint32_t y = 0; y < image.height; ++y) {
    for (uint32_t x = 0; x < image.width; ++x) {
      image.data[y * image.stride + x * 4 + 3] = 0xFF;
    }
  }
  std::ofstream file(path, std::ios::binary);
  const int written = stbi_write_png_to_func(
      [](void* context, void* data, int size) {
        static_cast<std::ofstream*>(context)->write(
            static_cast<const char*>(data), size);
      },
      &file, int(image.width), int(image.height), 4, image.data.data(),
      int(image.stride));
  file.close();
  if (hash) {
    *hash = qa_fnv1a64(image.data.data(), image.data.size());
  }
  if (width && height) {
    *width = image.width;
    *height = image.height;
  }
  return written && bool(file);
}

int QaRunTraceReplay(const QaReplayOptions& options,
                     const QaGraphicsFactory& create_graphics_system) {
  // Nothing may put a window on the screen, a failure included.
  xe::simple_message_boxes_suppressed = true;
#if XE_PLATFORM_WIN32
  SetErrorMode(SEM_FAILCRITICALERRORS | SEM_NOGPFAULTERRORBOX |
               SEM_NOOPENFILEERRORBOX);
  SetUnhandledExceptionFilter(OnCrash);
#endif

  // Everything that can reject the run comes before any output is written.
  QaSnapshot snapshot;
  std::vector<size_t> frame_ends;
  std::string error;
  if (!QaLoadSnapshot(options.snapshot, snapshot, error) ||
      !QaCheckTrace(snapshot.trace, frame_ends, error)) {
    Report("rejected: " + error);
    return kQaReplayRejected;
  }
  const uint64_t frames =
      options.step_frames ? options.step_frames : snapshot.frame_span;
  const uint64_t pass_frame =
      options.pass_dump_frame ? options.pass_dump_frame : frames;
  if (frames > snapshot.frame_span || frames > frame_ends.size()) {
    Report(fmt::format(
        "rejected: cannot step {} frames: frame_span is {} and the trace has "
        "{} swaps",
        frames, snapshot.frame_span, frame_ends.size()));
    return kQaReplayRejected;
  }
  if (pass_frame > frames) {
    Report(fmt::format(
        "rejected: --qa-pass-dump-frame {} is past the {} stepped frames",
        pass_frame, frames));
    return kQaReplayRejected;
  }

  redux::qa::Options export_options;
  export_options.dir = options.export_dir;
  export_options.png_every = 1;
  export_options.pass_dump_frame = pass_frame;
  export_options.draws = true;
  export_options.geometry = true;
  export_options.digests = true;
  redux::qa::Session session;
  if (!session.Open(export_options)) {
    Report("could not create the files in the export folder");
    return kQaReplaySetup;
  }

  redux::qa::RunInfo info;
  info.replay = true;
  info.helper_git_sha = options.helper_git_sha;
  info.game_id = snapshot.game_id;
  info.media_file = xe::path_to_utf8(options.snapshot.filename());
  info.input = options.input.empty() ? "none" : options.input;
  info.rtc_seed = options.rtc_seed ? options.rtc_seed : snapshot.rtc_seed;
  info.meta_fields = fmt::format(
      ",\"snapshot_base_vblank\":{},\"snapshot_tier\":2,"
      "\"snapshot_frame_span\":{},\"snapshot_sha256\":\"{}\"",
      snapshot.base_vblank, snapshot.frame_span, snapshot.sha256);
  session.SetRunInfo(info);

  temporary_trace = options.export_dir / kTraceName;
  {
    std::ofstream file(temporary_trace, std::ios::binary);
    file.write(reinterpret_cast<const char*>(snapshot.trace.data()),
               snapshot.trace.size());
    if (!file) {
      Report("could not write the temporary trace");
      RemoveTemporaryTrace();
      return kQaReplaySetup;
    }
  }

  // Draws waiting for a pipeline would be missing from the output.
  cvars::async_shader_compilation = false;
  // Setting up writes the console's settings file under the storage root: an
  // empty one of its own, so that none is read or left anywhere else.
  temporary_storage = options.export_dir / "qa_replay.tmp.storage";
  std::error_code storage_error;
  std::filesystem::remove_all(temporary_storage, storage_error);
  std::filesystem::create_directories(temporary_storage, storage_error);
  auto emulator = std::make_unique<Emulator>("", temporary_storage, "", "");
  // No window, but a presenter, to read the picture back.
  if (XFAILED(emulator->Setup(nullptr, nullptr, false, true, nullptr,
                              create_graphics_system, nullptr))) {
    Report("could not set up the GPU");
    RemoveTemporaryTrace();
    return kQaReplaySetup;
  }
  GraphicsSystem* graphics_system = emulator->graphics_system();
  auto player = std::make_unique<TracePlayer>(graphics_system);
  if (!player->Open(xe::path_to_utf8(temporary_trace))) {
    Report("Xenia could not open the trace");
    RemoveTemporaryTrace();
    return kQaReplaySetup;
  }
  active_player = player.get();

  QaCapture capture(session, *emulator->memory());
  qa_capture = &capture;
  std::error_code ec;
  std::filesystem::create_directories(options.export_dir / "frames", ec);

  size_t start = sizeof(TraceHeader);
  for (uint64_t frame = 1; frame <= frames; ++frame) {
    // Stepped frame N is recorded as vblank N, after snapshot_base_vblank.
    redux::vblank_count = frame - 1;
    capture.BeginReplayFrame(frame);
    const size_t end = frame_ends[frame - 1];
    if (!player->PlayRange(start, end - start, kFrameTimeout)) {
      Abandon(fmt::format("frame {} did not finish replaying", frame));
    }
    start = end;
    redux::vblank_count = frame;
    capture.EndReplayFrame(frame);

    uint64_t hash = 0;
    uint32_t width = 0, height = 0;
    if (QaSaveGuestOutput(graphics_system->presenter(),
                          options.export_dir / "frames" /
                              fmt::format("frame_{:06}.png", frame),
                          &hash, &width, &height)) {
      session.FrameCaptured(frame);
    } else {
      session.Drop("a frame PNG could not be written");
    }
    session.Digest(frame, "",
                   fmt::format(",\"frame\":{{\"w\":{},\"h\":{},"
                               "\"rgba_fnv1a64\":\"0x{:016x}\"}},\"draws\":{}",
                               width, height, hash, capture.draws_in_frame()));
  }
  qa_capture = nullptr;
  if (capture.passes_written()) {
    info.export_names = ",\"passes\"";
    session.SetRunInfo(info);
  } else {
    session.Drop("no render passes were saved for the pass dump frame");
  }
  const bool complete = !session.dropped();
  session.Finalize(true);
  RemoveTemporaryTrace();
  const std::string summary = fmt::format(
      "QA replay: {} frames past vblank {}, {} dropped, written to {}", frames,
      snapshot.base_vblank, session.dropped(),
      xe::path_to_utf8(options.export_dir));
  XELOGI("{}", summary);
  std::printf("%s\n", summary.c_str());
  std::fflush(stdout);
  // Tearing down the emulator has nothing left to save.
  player.release();
  emulator.release();
  return complete ? kQaReplayOk : kQaReplayIncomplete;
}

}  // namespace gpu
}  // namespace xe
