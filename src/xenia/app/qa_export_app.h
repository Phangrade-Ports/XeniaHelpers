/**
 ******************************************************************************
 * Xenia : Xbox 360 Emulator Research Project                                 *
 ******************************************************************************
 * Copyright 2026 Ben Vanik. All rights reserved.                             *
 * Released under the BSD license - see LICENSE in the root for more details. *
 ******************************************************************************
 */

#ifndef XENIA_APP_QA_EXPORT_APP_H_
#define XENIA_APP_QA_EXPORT_APP_H_

#include <cstdint>
#include <filesystem>

namespace xe {
class Emulator;
namespace app {
namespace qa_export {

// --qa_export was given. Without it nothing here does anything.
bool Requested();

// --qa-load-snapshot was given.
bool SnapshotRequested();

// Replays the snapshot, with no window, and returns the exit code. The process
// should exit straight after.
int RunSnapshot();

// Opens the export folder and installs the capture hooks. Call after the
// emulator is set up and before the title launches. Exits on failure.
void Start(Emulator* emulator, const std::filesystem::path& media);

// Records what is per vblank. True once the requested vblanks are done.
bool OnVblank(uint64_t vblank);

// Writes the final manifest. Later captures are ignored.
void Finish();

}  // namespace qa_export
}  // namespace app
}  // namespace xe

#endif  // XENIA_APP_QA_EXPORT_APP_H_
