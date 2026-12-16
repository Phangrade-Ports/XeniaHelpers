/**
 ******************************************************************************
 * Xenia : Xbox 360 Emulator Research Project                                 *
 ******************************************************************************
 * Copyright 2026 Ben Vanik. All rights reserved.                             *
 * Released under the BSD license - see LICENSE in the root for more details. *
 ******************************************************************************
 */

#include "xenia/app/qa_ram_tracker.h"

#include <algorithm>
#include <execution>

#include "third_party/fmt/include/fmt/format.h"
#include "xenia/base/filesystem.h"
#include "xenia/base/platform.h"
#include "xenia/base/qa_export_common.h"
#if XE_PLATFORM_WIN32
#include "xenia/base/platform_win.h"
#endif

namespace xe {
namespace app {

namespace {

constexpr uint32_t kBaselineInterval = 600;

// The page tables say what is readable; the guard covers a title changing that
// while it is being read.
bool HashPage(const uint8_t* page, uint64_t* hash_out) {
#if XE_PLATFORM_WIN32
  __try {
    *hash_out = qa_fnv1a64(page, QA_PAGE_BYTES);
    return true;
  } __except (EXCEPTION_EXECUTE_HANDLER) {
    return false;
  }
#else
  *hash_out = qa_fnv1a64(page, QA_PAGE_BYTES);
  return true;
#endif
}

}  // namespace

bool QaRamTracker::Open(const std::filesystem::path& dir) {
  bin_ = xe::filesystem::OpenFile(dir / "ram4k_pages.bin", "wb");
  jsonl_ = xe::filesystem::OpenFile(dir / "ram_deltas.jsonl", "wb");
  if (!bin_ || !jsonl_ || !qa_ram_begin(bin_, 1)) {
    Close();
    return false;
  }
  bin_size_ = sizeof(QaRamHeader);
  const std::vector<uint8_t> zero(QA_PAGE_BYTES);
  zero_hash_ = qa_fnv1a64(zero.data(), zero.size());
  return true;
}

void QaRamTracker::CollectPages(BaseHeap* heap, uint32_t begin, uint32_t end,
                                uint32_t presented_base, bool physical,
                                std::vector<Page>& pages) const {
  if (!heap) {
    return;
  }
  for (uint32_t address = begin; address < end;) {
    HeapAllocationInfo info;
    if (!heap->QueryRegionInfo(address, &info) || !info.region_size) {
      return;
    }
    const uint32_t length = std::min(info.region_size, end - address);
    if ((info.state & kMemoryAllocationCommit) &&
        (info.protect & kMemoryProtectRead)) {
      for (uint32_t offset = 0; offset < length; offset += QA_PAGE_BYTES) {
        const uint32_t page_address = address + offset;
        pages.push_back(
            {(presented_base + (page_address - begin)) / QA_PAGE_BYTES,
             physical
                 ? memory_.TranslatePhysical<const uint8_t*>(page_address)
                 : memory_.TranslateVirtual<const uint8_t*>(page_address)});
      }
    }
    address += length;
  }
}

std::string QaRamTracker::Capture(uint64_t vblank) {
  if (!bin_ || !jsonl_) {
    return {};
  }
  std::vector<Page> pages;
  for (auto [begin, end] :
       {std::pair<uint32_t, uint32_t>{0x00000000, 0x40000000},
        {0x40000000, 0x7F000000},
        {0x80000000, 0x90000000},
        {0x90000000, 0xA0000000}}) {
    CollectPages(memory_.LookupHeap(begin), begin, end, begin, false, pages);
  }
  CollectPages(memory_.GetPhysicalHeap(), 0, 0x20000000, 0xA0000000, true,
               pages);

  hashes_.assign(kPageCount, zero_hash_);
  std::for_each(std::execution::par, pages.begin(), pages.end(),
                [this](const Page& page) {
                  uint64_t hash;
                  if (HashPage(page.host, &hash)) {
                    hashes_[page.index] = hash;
                  }
                });

  const bool baseline = !(captures_++ % kBaselineInterval);
  uint64_t fold = 0;
  uint32_t dirty = 0;
  std::vector<QaRamDelta> deltas;
  std::string listed;
  for (uint32_t index = 0; index < kPageCount; ++index) {
    const uint64_t hash = hashes_[index];
    fold ^= qa_page_fold(hash, index);
    const bool changed =
        hash != (previous_.empty() ? zero_hash_ : previous_[index]);
    if (changed) {
      ++dirty;
      if (!baseline) {
        deltas.push_back({index, hash});
      }
    }
    // A baseline lists every page with content, a delta the changed ones.
    if (baseline ? hash != zero_hash_ : changed) {
      listed +=
          fmt::format("{}[\"0x{:08x}\",\"0x{:016x}\"]",
                      listed.empty() ? "" : ",", index * QA_PAGE_BYTES, hash);
    }
  }
  previous_.swap(hashes_);

  QaRamPacket packet = {};
  packet.vblank = uint32_t(vblank);
  packet.mode = baseline ? 0 : 1;
  packet.entry_count = baseline ? kPageCount : uint32_t(deltas.size());
  const void* entries =
      baseline ? static_cast<const void*>(previous_.data()) : deltas.data();
  const uint64_t offset = bin_size_;
  const uint64_t bytes =
      sizeof(packet) + uint64_t(packet.entry_count) *
                           (baseline ? sizeof(uint64_t) : sizeof(QaRamDelta));
  const std::string line = fmt::format(
      "{{\"frame\":{},\"mode\":\"{}\",\"dirty_pages\":{},"
      "\"fold\":\"0x{:016x}\",\"pages\":[{}]}}\n",
      vblank, baseline ? "baseline" : "delta", dirty, fold, listed);
  if (!qa_ram_write(bin_, packet, entries) ||
      std::fwrite(line.data(), 1, line.size(), jsonl_) != line.size()) {
    return {};
  }
  bin_size_ += bytes;
  return fmt::format(
      "{{\"region_id\":0,\"dirty_pages\":{},"
      "\"xor_fold_digest\":\"0x{:016x}\",\"bin_offset\":{},"
      "\"bin_bytes\":{}}}",
      dirty, fold, offset, bytes);
}

void QaRamTracker::Close() {
  for (FILE** file : {&bin_, &jsonl_}) {
    if (*file) {
      std::fclose(*file);
      *file = nullptr;
    }
  }
}

}  // namespace app
}  // namespace xe
