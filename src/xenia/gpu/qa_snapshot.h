/**
 ******************************************************************************
 * Xenia : Xbox 360 Emulator Research Project                                 *
 ******************************************************************************
 * Copyright 2026 Ben Vanik. All rights reserved.                             *
 * Released under the BSD license - see LICENSE in the root for more details. *
 ******************************************************************************
 */

#ifndef XENIA_GPU_QA_SNAPSHOT_H_
#define XENIA_GPU_QA_SNAPSHOT_H_

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <string>
#include <vector>

// XeniaRedux: reading a QASNAP01 snapshot (qa_snapshot_v1) of the Xbox 360
// GPU-pack tier, and checking the .xtr stream in it before it is replayed.
namespace xe {
namespace gpu {

struct QaSnapshot {
  uint32_t base_vblank = 0;
  uint32_t frame_span = 0;
  uint64_t rtc_unix_sec = 0;
  uint64_t rtc_seed = 0;
  std::string game_id;
  std::string sha256;  // The trailer, as hex.
  std::vector<uint8_t> trace;
};

// Verifies the SHA-256 trailer before anything else in the file is used. False
// with a reason if the file is not a usable Xbox 360 GPU-pack snapshot.
bool QaLoadSnapshot(const std::filesystem::path& path, QaSnapshot& out,
                    std::string& error);

// Bounds-checks every command of an .xtr stream, as Xenia's trace reader and
// player trust it. frame_ends gets the offset just past each swap event.
bool QaCheckTrace(const std::vector<uint8_t>& trace,
                  std::vector<size_t>& frame_ends, std::string& error);

}  // namespace gpu
}  // namespace xe

#endif  // XENIA_GPU_QA_SNAPSHOT_H_
