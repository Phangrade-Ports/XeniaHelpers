/**
 ******************************************************************************
 * Xenia : Xbox 360 Emulator Research Project                                 *
 ******************************************************************************
 * Copyright 2026 Ben Vanik. All rights reserved.                             *
 * Released under the BSD license - see LICENSE in the root for more details. *
 ******************************************************************************
 */

#include "xenia/base/qa_export.h"

#include <algorithm>
#include <cinttypes>

#include "third_party/fmt/include/fmt/format.h"
#include "xenia/base/filesystem.h"
#include "xenia/base/logging.h"

namespace xe {
namespace redux {
namespace qa {

std::string JsonEscape(std::string_view text) {
  std::string out;
  out.reserve(text.size());
  for (char c : text) {
    if (c == '"' || c == '\\') {
      out += '\\';
      out += c;
    } else if (static_cast<unsigned char>(c) < 0x20) {
      out += fmt::format("\\u{:04x}", static_cast<unsigned>(c));
    } else {
      out += c;
    }
  }
  return out;
}

namespace {

FILE* OpenFile(const std::filesystem::path& path) {
  return xe::filesystem::OpenFile(path, "wb");
}

// Only names this exporter writes, so that runs do not mix.
void RemoveOldOutput(const std::filesystem::path& dir) {
  std::error_code ec;
  for (const char* name :
       {"manifest.json", "meta.json", "draws.jsonl", "vblank_digests.jsonl",
        "ram4k_pages.bin", "ram_deltas.jsonl", "audio.pcm", "audio.wav",
        "audio.json", "bones_or_verts.bin", "qa_replay.tmp.xtr"}) {
    std::filesystem::remove(dir / name, ec);
  }
  for (const auto& entry :
       std::filesystem::directory_iterator(dir / "frames", ec)) {
    const std::string name = entry.path().filename().string();
    if (name.rfind("frame_", 0) == 0 && entry.path().extension() == ".png") {
      std::filesystem::remove(entry.path(), ec);
    }
  }
  for (const auto& frame :
       std::filesystem::directory_iterator(dir / "passes", ec)) {
    if (frame.path().filename().string().rfind("frame_", 0) != 0) {
      continue;
    }
    std::error_code inner;
    for (const auto& entry :
         std::filesystem::directory_iterator(frame.path(), inner)) {
      const std::string name = entry.path().filename().string();
      if (name == "passes.json" ||
          (name.rfind("pass_", 0) == 0 && entry.path().extension() == ".png")) {
        std::filesystem::remove(entry.path(), inner);
      }
    }
  }
}

}  // namespace

Session::~Session() { Finalize(false); }

bool Session::Open(const Options& options) {
  std::lock_guard<std::mutex> lock(mutex_);
  options_ = options;
  std::error_code ec;
  std::filesystem::create_directories(options_.dir, ec);
  if (ec) {
    return false;
  }
  RemoveOldOutput(options_.dir);
  if (options_.draws) {
    draws_ = OpenFile(options_.dir / "draws.jsonl");
  }
  const bool digests =
      options_.digests || options_.ram_deltas || options_.audio;
  if (digests) {
    digests_ = OpenFile(options_.dir / "vblank_digests.jsonl");
  }
  if (options_.audio) {
    pcm_ = OpenFile(options_.dir / "audio.pcm");
    wav_ = OpenFile(options_.dir / "audio.wav");
    if (wav_) {
      qa_wav_header(wav_, 48000, 0);
    }
  }
  if (options_.geometry) {
    geometry_ = OpenFile(options_.dir / "bones_or_verts.bin");
    if (!geometry_ || !qa_geom_begin(geometry_, QA_X360)) {
      return false;
    }
    geometry_bytes_ = sizeof(QaGeomHeader);
  }
  if (options_.png_every) {
    std::filesystem::create_directories(options_.dir / "frames", ec);
  }
  if ((options_.draws && !draws_) || (options_.audio && (!pcm_ || !wav_)) ||
      (digests && !digests_)) {
    return false;
  }
  WriteManifest(false);
  return true;
}

void Session::SetRunInfo(const RunInfo& info) {
  std::lock_guard<std::mutex> lock(mutex_);
  info_ = info;
}

void Session::Draw(std::string_view json) {
  std::lock_guard<std::mutex> lock(mutex_);
  if (closed_ || !draws_) {
    return;
  }
  if (std::fwrite(json.data(), 1, json.size(), draws_) != json.size() ||
      std::fputc('\n', draws_) == EOF) {
    ++dropped_;
    return;
  }
  ++draw_count_;
}

uint64_t Session::Geometry(const QaDraw& header, const void* payload,
                           size_t bytes) {
  std::lock_guard<std::mutex> lock(mutex_);
  if (closed_ || !geometry_) {
    return 0;
  }
  if (!qa_geom_write(geometry_, header, payload, bytes)) {
    ++dropped_;
    return 0;
  }
  const uint64_t offset = geometry_bytes_;
  geometry_bytes_ += sizeof(header) + ((bytes + 15) & ~size_t(15));
  return offset;
}

void Session::Audio(const int16_t* samples, size_t frame_count) {
  std::lock_guard<std::mutex> lock(mutex_);
  if (closed_ || !pcm_ || !wav_) {
    return;
  }
  const size_t bytes = frame_count * 4;
  if (std::fwrite(samples, 1, bytes, pcm_) != bytes ||
      std::fwrite(samples, 1, bytes, wav_) != bytes) {
    ++dropped_;
    return;
  }
  audio_frames_ += frame_count;
  const auto* first = reinterpret_cast<const uint8_t*>(samples);
  audio_vblank_.insert(audio_vblank_.end(), first, first + bytes);
}

void Session::AudioIgnoredFrames(size_t frame_count) {
  std::lock_guard<std::mutex> lock(mutex_);
  audio_ignored_frames_ += frame_count;
}

void Session::FrameCaptured(uint64_t vblank) {
  std::lock_guard<std::mutex> lock(mutex_);
  captured_.push_back(vblank);
}

void Session::Digest(uint64_t vblank, const std::string& ram4k,
                     const std::string& extra) {
  std::lock_guard<std::mutex> lock(mutex_);
  if (closed_) {
    return;
  }
  vblanks_simulated_ = vblank;
  if (!digests_) {
    return;
  }
  std::string line = fmt::format("{{\"vblank\":{}", vblank);
  if (!ram4k.empty()) {
    line += ",\"ram4k\":" + ram4k;
  }
  if (options_.audio) {
    line += fmt::format(
        ",\"audio\":{{\"samples_total\":{},\"samples\":{},"
        "\"pcm_vblank_digest\":\"0x{:016x}\"}}",
        audio_frames_, audio_frames_ - audio_frames_at_digest_,
        qa_fnv1a64(audio_vblank_.data(), audio_vblank_.size()));
    audio_frames_at_digest_ = audio_frames_;
    audio_vblank_.clear();
  }
  line += extra + "}\n";
  if (std::fwrite(line.data(), 1, line.size(), digests_) != line.size()) {
    ++dropped_;
    return;
  }
  if (!first_digest_) {
    first_digest_ = vblank;
  }
  last_digest_ = vblank;
}

void Session::Drop(std::string_view reason) {
  std::lock_guard<std::mutex> lock(mutex_);
  if (!dropped_++) {
    first_drop_ = reason;
  }
  XELOGE("QA export: {}", reason);
}

void Session::Finalize(bool complete) {
  std::lock_guard<std::mutex> lock(mutex_);
  if (closed_ || options_.dir.empty()) {
    return;
  }
  closed_ = true;
  for (FILE** file : {&draws_, &digests_, &pcm_, &geometry_}) {
    if (*file && std::fclose(*file)) {
      ++dropped_;
    }
    *file = nullptr;
  }
  if (wav_) {
    if (!qa_wav_header(wav_, 48000, audio_frames_) || std::fclose(wav_)) {
      ++dropped_;
    }
    wav_ = nullptr;
  }
  if (options_.audio) {
    if (FILE* file = OpenFile(options_.dir / "audio.json")) {
      const std::string json = fmt::format(
          "{{\"format\":\"s16le\",\"channels\":2,\"rate\":48000,"
          "\"frames\":{},\"ignored_other_client_frames\":{},"
          "\"source\":\"XAudio render driver frames, 5.1 folded to stereo\"}}"
          "\n",
          audio_frames_, audio_ignored_frames_);
      std::fwrite(json.data(), 1, json.size(), file);
      std::fclose(file);
    }
  }
  WriteManifest(complete);
}

void Session::WriteManifest(bool complete) {
  std::sort(captured_.begin(), captured_.end());
  std::string exports = "\"meta\"";
  if (!captured_.empty()) {
    exports += ",\"frames\"";
  }
  if (draw_count_) {
    exports += ",\"draws\"";
  }
  if (options_.ram_deltas && last_digest_) {
    exports += ",\"ram4k\"";
  }
  if (audio_frames_) {
    exports += ",\"audio\"";
  }
  if (geometry_bytes_ > sizeof(QaGeomHeader)) {
    exports += ",\"geom\"";
  }
  exports += info_.export_names;
  std::string regions;
  if (info_.ram_page_count) {
    regions = fmt::format(
        "{{\"region_id\":0,\"name\":\"guest_virtual\","
        "\"guest_virt_base\":\"0x00000000\",\"size_bytes\":{},"
        "\"page_size_bytes\":4096,\"page_count\":{},"
        "\"ram_byte_order\":\"big\"}}",
        uint64_t(info_.ram_page_count) * 4096, info_.ram_page_count);
  }
  std::string captured;
  for (uint64_t vblank : captured_) {
    captured += fmt::format("{}{}", captured.empty() ? "" : ",", vblank);
  }
  const std::string json = fmt::format(
      "{{\"schema\":\"{}\",\"console\":\"xbox360_ppc\","
      "\"helper_name\":\"XeniaHelpers\",\"helper_git_sha\":\"{}\","
      "\"media\":{{\"game_id\":\"{}\",\"file\":\"{}\"}},"
      "\"complete\":{},\"dropped_events\":{},\"first_drop\":\"{}\","
      "\"determinism\":{{\"guest_clocked_audio\":false,"
      "\"threaded_rendering\":{},\"rtc_seed\":{},\"input\":\"{}\"}},"
      "\"clocks\":{{\"vblank_hz\":60,\"audio_sample_rate_hz\":48000}},"
      "\"memory_regions\":[{}],\"exports_enabled\":[{}],"
      "\"vblanks_simulated\":{},\"vblanks_digested\":[{},{}],"
      "\"vblanks_captured\":[{}],\"draw_count\":{},"
      "\"audio_total_frames\":{}{}}}\n",
      QA_EXPORT_SCHEMA, JsonEscape(info_.helper_git_sha),
      JsonEscape(info_.game_id), JsonEscape(info_.media_file), complete,
      dropped_, JsonEscape(first_drop_), !info_.replay, info_.rtc_seed,
      JsonEscape(info_.input), regions, exports, vblanks_simulated_,
      first_digest_, last_digest_, captured, draw_count_, audio_frames_,
      info_.meta_fields);
  for (const char* name : {"manifest.json", "meta.json"}) {
    if (FILE* file = OpenFile(options_.dir / name)) {
      std::fwrite(json.data(), 1, json.size(), file);
      std::fclose(file);
    }
  }
}

}  // namespace qa
}  // namespace redux
}  // namespace xe
