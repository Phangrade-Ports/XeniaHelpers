/**
 ******************************************************************************
 * Xenia : Xbox 360 Emulator Research Project                                 *
 ******************************************************************************
 * Copyright 2026 Ben Vanik. All rights reserved.                             *
 * Released under the BSD license - see LICENSE in the root for more details. *
 ******************************************************************************
 */

#include "xenia/gpu/qa_edram_image.h"

#include <algorithm>
#include <cmath>
#include <cstring>

#include "third_party/stb/stb_image_write.h"
#include "xenia/base/filesystem.h"

namespace xe {
namespace gpu {

namespace {

uint8_t Unorm8(float value) {
  // NaN becomes 0.
  return value > 0.0f ? uint8_t(std::min(value, 1.0f) * 255.0f + 0.5f) : 0;
}

float Half(uint32_t bits) {
  const uint32_t exponent = (bits >> 10) & 0x1F;
  const float mantissa = float(bits & 0x3FF);
  const float value = exponent
                          ? std::ldexp(1024.0f + mantissa, int(exponent) - 25)
                          : std::ldexp(mantissa, -24);
  return (bits & 0x8000) ? -value : value;
}

// 16-bit fixed point covering -32 to 32.
float Fixed16(uint32_t bits) {
  return float(int16_t(bits)) * (32.0f / 32767.0f);
}

void Decode(const QaSurface& surface, uint32_t low, uint32_t high,
            uint8_t* rgb) {
  if (surface.is_depth) {
    rgb[0] = rgb[1] = rgb[2] = uint8_t(low >> 24);
    return;
  }
  using Format = xenos::ColorRenderTargetFormat;
  switch (Format(surface.format)) {
    case Format::k_8_8_8_8:
    case Format::k_8_8_8_8_GAMMA:
      rgb[0] = uint8_t(low);
      rgb[1] = uint8_t(low >> 8);
      rgb[2] = uint8_t(low >> 16);
      break;
    case Format::k_2_10_10_10:
    case Format::k_2_10_10_10_AS_10_10_10_10:
      rgb[0] = uint8_t(low >> 2);
      rgb[1] = uint8_t(low >> 12);
      rgb[2] = uint8_t(low >> 22);
      break;
    case Format::k_2_10_10_10_FLOAT:
    case Format::k_2_10_10_10_FLOAT_AS_16_16_16_16:
      for (uint32_t i = 0; i < 3; ++i) {
        rgb[i] = Unorm8(xenos::Float7e3To32((low >> (i * 10)) & 0x3FF));
      }
      break;
    case Format::k_16_16:
    case Format::k_16_16_16_16:
    case Format::k_16_16_FLOAT:
    case Format::k_16_16_16_16_FLOAT: {
      const bool is_float =
          Format(surface.format) == Format::k_16_16_FLOAT ||
          Format(surface.format) == Format::k_16_16_16_16_FLOAT;
      const uint32_t parts[3] = {low & 0xFFFF, low >> 16, high & 0xFFFF};
      for (uint32_t i = 0; i < 3; ++i) {
        rgb[i] = Unorm8(is_float ? Half(parts[i]) : Fixed16(parts[i]));
      }
    } break;
    default: {
      // 32-bit float formats, as grey.
      float value;
      std::memcpy(&value, &low, sizeof(value));
      rgb[0] = rgb[1] = rgb[2] = Unorm8(value);
    } break;
  }
}

}  // namespace

QaPassImage QaSavePassImage(const QaSurface& surface, uint32_t height,
                            const std::vector<uint8_t>& start,
                            const std::vector<uint8_t>& end,
                            const std::filesystem::path& png_path) {
  QaPassImage result;
  if (!surface.pitch || start.size() < xenos::kEdramSizeBytes ||
      end.size() < xenos::kEdramSizeBytes) {
    return result;
  }
  const uint32_t x_scale = surface.msaa >= xenos::MsaaSamples::k4X ? 1 : 0;
  const uint32_t y_scale = surface.msaa >= xenos::MsaaSamples::k2X ? 1 : 0;
  // 1 where a sample takes two words, as a shift count.
  const uint32_t is_64bpp =
      !surface.is_depth && xenos::IsColorRenderTargetFormat64bpp(
                               xenos::ColorRenderTargetFormat(surface.format))
          ? 1
          : 0;
  const uint32_t tile_samples_x = xenos::kEdramTileWidthSamples >> is_64bpp;
  const uint32_t pitch_tiles =
      ((surface.pitch << x_scale) + tile_samples_x - 1) / tile_samples_x;
  const uint32_t max_height =
      (xenos::kEdramTileCount / std::max(pitch_tiles, 1u)) *
      (xenos::kEdramTileHeightSamples >> y_scale);
  result.width = std::min(surface.pitch, 8192u);
  result.height = std::max(1u, std::min({height, max_height, 8192u}));

  const auto* words_start = reinterpret_cast<const uint32_t*>(start.data());
  const auto* words_end = reinterpret_cast<const uint32_t*>(end.data());
  std::vector<uint8_t> rgb(size_t(result.width) * result.height * 3);
  for (uint32_t y = 0; y < result.height; ++y) {
    const uint32_t sample_y = y << y_scale;
    for (uint32_t x = 0; x < result.width; ++x) {
      const uint32_t sample_x = x << x_scale;
      const uint32_t tile =
          (surface.base_tiles +
           (sample_y / xenos::kEdramTileHeightSamples) * pitch_tiles +
           sample_x / tile_samples_x) %
          xenos::kEdramTileCount;
      uint32_t column = sample_x % tile_samples_x;
      if (surface.is_depth) {
        // Depth tiles store their two halves swapped.
        column = (column + tile_samples_x / 2) % tile_samples_x;
      }
      const size_t word = size_t(tile) * xenos::kEdramTileWidthSamples *
                              xenos::kEdramTileHeightSamples +
                          (sample_y % xenos::kEdramTileHeightSamples) *
                              xenos::kEdramTileWidthSamples +
                          (column << is_64bpp);
      const uint32_t low = words_end[word];
      const uint32_t high = is_64bpp ? words_end[word + 1] : 0;
      if (low != words_start[word] ||
          (is_64bpp && high != words_start[word + 1])) {
        ++result.changed;
      }
      Decode(surface, low, high, &rgb[(size_t(y) * result.width + x) * 3]);
    }
  }

  FILE* file = xe::filesystem::OpenFile(png_path, "wb");
  if (!file) {
    return result;
  }
  result.written = stbi_write_png_to_func(
                       [](void* context, void* data, int size) {
                         std::fwrite(data, 1, size_t(size),
                                     reinterpret_cast<FILE*>(context));
                       },
                       file, int(result.width), int(result.height), 3,
                       rgb.data(), int(result.width * 3)) != 0;
  result.written &= !std::ferror(file);
  result.written &= !std::fclose(file);
  return result;
}

}  // namespace gpu
}  // namespace xe
