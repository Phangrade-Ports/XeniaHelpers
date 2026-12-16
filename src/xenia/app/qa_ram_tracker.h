/**
 ******************************************************************************
 * Xenia : Xbox 360 Emulator Research Project                                 *
 ******************************************************************************
 * Copyright 2026 Ben Vanik. All rights reserved.                             *
 * Released under the BSD license - see LICENSE in the root for more details. *
 ******************************************************************************
 */

#ifndef XENIA_APP_QA_RAM_TRACKER_H_
#define XENIA_APP_QA_RAM_TRACKER_H_

#include <cstdint>
#include <cstdio>
#include <filesystem>
#include <string>
#include <vector>

#include "xenia/memory.h"

namespace xe {
namespace app {

// XeniaRedux: 4 KB page hashes of guest memory, once per vblank. One region,
// guest virtual 0x00000000-0xBFFFFFFF, with the 512 MB of physical memory
// presented at 0xA0000000 (its other virtual views are not repeated).
class QaRamTracker {
 public:
  static constexpr uint32_t kPageCount = 0xC0000;

  explicit QaRamTracker(Memory& memory) : memory_(memory) {}
  ~QaRamTracker() { Close(); }

  // Creates ram4k_pages.bin and ram_deltas.jsonl in the folder.
  bool Open(const std::filesystem::path& dir);
  // Hashes memory and appends to both files. Returns the "ram4k" object of the
  // vblank's digest line, or an empty string if writing failed.
  std::string Capture(uint64_t vblank);
  void Close();

 private:
  struct Page {
    uint32_t index;
    const uint8_t* host;
  };
  void CollectPages(BaseHeap* heap, uint32_t begin, uint32_t end,
                    uint32_t presented_base, bool physical,
                    std::vector<Page>& pages) const;

  Memory& memory_;
  FILE* bin_ = nullptr;
  FILE* jsonl_ = nullptr;
  uint64_t bin_size_ = 0;
  uint32_t captures_ = 0;
  uint64_t zero_hash_ = 0;
  std::vector<uint64_t> hashes_;
  std::vector<uint64_t> previous_;
};

}  // namespace app
}  // namespace xe

#endif  // XENIA_APP_QA_RAM_TRACKER_H_
