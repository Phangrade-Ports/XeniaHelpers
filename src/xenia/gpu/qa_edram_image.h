/**
 ******************************************************************************
 * Xenia : Xbox 360 Emulator Research Project                                 *
 ******************************************************************************
 * Copyright 2026 Ben Vanik. All rights reserved.                             *
 * Released under the BSD license - see LICENSE in the root for more details. *
 ******************************************************************************
 */

#ifndef XENIA_GPU_QA_EDRAM_IMAGE_H_
#define XENIA_GPU_QA_EDRAM_IMAGE_H_

#include <cstdint>
#include <filesystem>
#include <vector>

#include "xenia/gpu/xenos.h"

namespace xe {
namespace gpu {

// A color or depth surface in a 10 MB eDRAM snapshot.
struct QaSurface {
  uint32_t base_tiles = 0;
  uint32_t pitch = 0;
  uint32_t format = 0;
  xenos::MsaaSamples msaa = xenos::MsaaSamples::k1X;
  bool is_depth = false;
};

struct QaPassImage {
  uint32_t width = 0;
  uint32_t height = 0;
  // Pixels whose first sample differs between the two snapshots.
  uint64_t changed = 0;
  bool written = false;
};

// Writes the surface as it is in `end` to a PNG and counts what changed in it
// since `start`. The picture is an 8-bit view for people: HDR values clamp.
QaPassImage QaSavePassImage(const QaSurface& surface, uint32_t height,
                            const std::vector<uint8_t>& start,
                            const std::vector<uint8_t>& end,
                            const std::filesystem::path& png_path);

}  // namespace gpu
}  // namespace xe

#endif  // XENIA_GPU_QA_EDRAM_IMAGE_H_
