/**
 ******************************************************************************
 * Xenia : Xbox 360 Emulator Research Project                                 *
 ******************************************************************************
 * Copyright 2026 Ben Vanik. All rights reserved.                             *
 * Released under the BSD license - see LICENSE in the root for more details. *
 ******************************************************************************
 */

#ifndef XENIA_BASE_QA_EXPORT_H_
#define XENIA_BASE_QA_EXPORT_H_

#include <cstdint>
#include <cstdio>
#include <filesystem>
#include <mutex>
#include <string>
#include <string_view>
#include <vector>

// XeniaRedux data export, schema phangrade.emu_export.v1: the writer for the
// files shared by the GPU, audio and app parts. Thread safe.
namespace xe {
namespace redux {
namespace qa {

struct Options {
  std::filesystem::path dir;
  uint64_t max_vblanks = 0;
  uint64_t png_every = 0;
  uint64_t pass_dump_frame = 0;
  bool ram_deltas = false;
  bool audio = false;
  bool draws = false;
};

struct RunInfo {
  std::string helper_git_sha;
  std::string game_id;
  std::string media_file;
  std::string input;
  // Pages of the single RAM region, 0 without RAM deltas.
  uint32_t ram_page_count = 0;
};

std::string JsonEscape(std::string_view text);

class Session {
 public:
  ~Session();

  // Creates the folder, removes this exporter's old files from it, opens the
  // streams and writes a manifest marked incomplete.
  bool Open(const Options& options);
  const Options& options() const { return options_; }

  void SetRunInfo(const RunInfo& info);

  // One draws.jsonl line, without the newline.
  void Draw(std::string_view json);
  // Interleaved stereo s16le at 48 kHz.
  void Audio(const int16_t* samples, size_t frame_count);
  void AudioIgnoredFrames(size_t frame_count);
  // A frames/ PNG that was written.
  void FrameCaptured(uint64_t vblank);
  // Appends the vblank_digests.jsonl line, when RAM or audio is exported.
  // ram4k is a JSON object or empty.
  void Digest(uint64_t vblank, const std::string& ram4k);
  // Something requested could not be recorded.
  void Drop(std::string_view reason);

  // Closes the streams and rewrites the manifest. Later writes are ignored.
  void Finalize(bool complete);

 private:
  void WriteManifest(bool complete);

  std::mutex mutex_;
  Options options_;
  RunInfo info_;
  bool closed_ = false;
  FILE* draws_ = nullptr;
  FILE* digests_ = nullptr;
  FILE* pcm_ = nullptr;
  FILE* wav_ = nullptr;
  uint64_t draw_count_ = 0;
  uint64_t audio_frames_ = 0;
  uint64_t audio_ignored_frames_ = 0;
  uint64_t audio_frames_at_digest_ = 0;
  std::vector<uint8_t> audio_vblank_;
  uint64_t first_digest_ = 0;
  uint64_t last_digest_ = 0;
  uint64_t vblanks_simulated_ = 0;
  std::vector<uint64_t> captured_;
  uint64_t dropped_ = 0;
  std::string first_drop_;
};

}  // namespace qa
}  // namespace redux
}  // namespace xe

#endif  // XENIA_BASE_QA_EXPORT_H_
