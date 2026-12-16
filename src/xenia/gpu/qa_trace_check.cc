/**
 ******************************************************************************
 * Xenia : Xbox 360 Emulator Research Project                                 *
 ******************************************************************************
 * Copyright 2026 Ben Vanik. All rights reserved.                             *
 * Released under the BSD license - see LICENSE in the root for more details. *
 ******************************************************************************
 */

// Xenia's trace reader and player trust the file they are given: an address or
// a length out of range writes outside guest memory, and an unknown command
// never ends the parse. A trace that did not come from Xenia is checked first.

#include <cstring>

#include "third_party/fmt/include/fmt/format.h"
#include "third_party/snappy/snappy.h"
#include "xenia/gpu/qa_snapshot.h"
#include "xenia/gpu/register_file.h"
#include "xenia/gpu/trace_protocol.h"
#include "xenia/gpu/xenos.h"

namespace xe {
namespace gpu {

namespace {

constexpr uint64_t kPhysicalBytes = 0x20000000;

bool InMemory(uint32_t address, uint64_t length) {
  return address <= kPhysicalBytes && length <= kPhysicalBytes - address;
}

bool Decodes(MemoryEncodingFormat format, const uint8_t* data, size_t stored,
             size_t expected) {
  if (format == MemoryEncodingFormat::kNone) {
    return stored == expected;
  }
  if (format != MemoryEncodingFormat::kSnappy) {
    return false;
  }
  const char* source = reinterpret_cast<const char*>(data);
  size_t length = 0;
  return snappy::GetUncompressedLength(source, stored, &length) &&
         length == expected && snappy::IsValidCompressedBuffer(source, stored);
}

}  // namespace

bool QaCheckTrace(const std::vector<uint8_t>& trace,
                  std::vector<size_t>& frame_ends, std::string& error) {
  TraceHeader header;
  if (trace.size() < sizeof(header)) {
    error = "the FIFO chunk is shorter than a trace header";
    return false;
  }
  std::memcpy(&header, trace.data(), sizeof(header));
  if (header.version != kTraceFormatVersion) {
    error = fmt::format("trace format version {}, this build reads {}",
                        header.version, kTraceFormatVersion);
    return false;
  }

  frame_ends.clear();
  size_t at = sizeof(header);
  // Copies the command at `at`, or nothing if it does not fit.
  const auto read = [&trace, &at](auto& command) {
    if (trace.size() - at < sizeof(command)) {
      return false;
    }
    std::memcpy(&command, trace.data() + at, sizeof(command));
    return true;
  };
  while (at < trace.size()) {
    TraceCommandType type;
    if (!read(type)) {
      break;
    }
    size_t header_bytes = 0;
    uint64_t data_bytes = 0;
    bool valid = false;
    switch (type) {
      case TraceCommandType::kPrimaryBufferStart:
      case TraceCommandType::kIndirectBufferStart: {
        PrimaryBufferStartCommand command;
        if ((valid = read(command))) {
          header_bytes = sizeof(command);
          data_bytes = uint64_t(command.count) * 4;
        }
        break;
      }
      case TraceCommandType::kPrimaryBufferEnd:
      case TraceCommandType::kIndirectBufferEnd:
      case TraceCommandType::kPacketEnd:
        header_bytes = sizeof(PacketEndCommand);
        valid = true;
        break;
      case TraceCommandType::kPacketStart: {
        PacketStartCommand command;
        if ((valid = read(command))) {
          header_bytes = sizeof(command);
          data_bytes = uint64_t(command.count) * 4;
          valid = command.count && InMemory(command.base_ptr, data_bytes);
        }
        break;
      }
      case TraceCommandType::kMemoryRead:
      case TraceCommandType::kMemoryWrite: {
        MemoryCommand command;
        if ((valid = read(command))) {
          header_bytes = sizeof(command);
          data_bytes = command.encoded_length;
          valid =
              InMemory(command.base_ptr, command.decoded_length) &&
              data_bytes <= trace.size() - at - header_bytes &&
              Decodes(command.encoding_format, trace.data() + at + header_bytes,
                      data_bytes, command.decoded_length);
        }
        break;
      }
      case TraceCommandType::kEdramSnapshot: {
        EdramSnapshotCommand command;
        if ((valid = read(command))) {
          header_bytes = sizeof(command);
          data_bytes = command.encoded_length;
          valid =
              data_bytes <= trace.size() - at - header_bytes &&
              Decodes(command.encoding_format, trace.data() + at + header_bytes,
                      data_bytes, xenos::kEdramSizeBytes);
        }
        break;
      }
      case TraceCommandType::kEvent: {
        EventCommand command;
        if ((valid = read(command))) {
          header_bytes = sizeof(command);
          valid = command.event_type == EventCommand::Type::kSwap;
        }
        break;
      }
      case TraceCommandType::kRegisters: {
        RegistersCommand command;
        if ((valid = read(command))) {
          header_bytes = sizeof(command);
          data_bytes = command.encoded_length;
          valid =
              command.first_register <= RegisterFile::kRegisterCount &&
              command.register_count <=
                  RegisterFile::kRegisterCount - command.first_register &&
              data_bytes <= trace.size() - at - header_bytes &&
              Decodes(command.encoding_format, trace.data() + at + header_bytes,
                      data_bytes, size_t(command.register_count) * 4);
        }
        break;
      }
      case TraceCommandType::kGammaRamp: {
        GammaRampCommand command;
        if ((valid = read(command))) {
          header_bytes = sizeof(command);
          data_bytes = command.encoded_length;
          valid =
              data_bytes <= trace.size() - at - header_bytes &&
              Decodes(command.encoding_format, trace.data() + at + header_bytes,
                      data_bytes, (256 + 3 * 128) * 4);
        }
        break;
      }
      default:
        break;
    }
    if (!valid || data_bytes > trace.size() - at - header_bytes) {
      error = fmt::format("invalid trace command {} at byte {}", uint32_t(type),
                          at);
      return false;
    }
    at += header_bytes + size_t(data_bytes);
    if (type == TraceCommandType::kEvent) {
      frame_ends.push_back(at);
    }
  }
  if (at != trace.size()) {
    error = "the trace ends in the middle of a command";
    return false;
  }
  return true;
}

}  // namespace gpu
}  // namespace xe
