/**
 ******************************************************************************
 * Xenia : Xbox 360 Emulator Research Project                                 *
 ******************************************************************************
 * Copyright 2020 Ben Vanik. All rights reserved.                             *
 * Released under the BSD license - see LICENSE in the root for more details. *
 ******************************************************************************
 */

#include "xenia/base/cvar.h"
#include <algorithm>
#include <iostream>
#include <string>
#include <vector>
// https://github.com/nemtrif/utfcpp/issues/85
#if defined(_MSVC_LANG) && _MSVC_LANG > __cplusplus
#define UTF_CPP_CPLUSPLUS _MSVC_LANG
#endif
#include "third_party/utfcpp/source/utf8.h"

#include "xenia/base/console.h"
#include "xenia/base/logging.h"
#include "xenia/base/system.h"
#include "xenia/base/utf8.h"

namespace utfcpp = utf8;

using u8_citer = utfcpp::iterator<std::string_view::const_iterator>;

namespace cvar {

cxxopts::Options options("xenia", "Xbox 360 Emulator");
std::map<std::string, ICommandVar*>* CmdVars;
std::map<std::string, IConfigVar*>* ConfigVars;
std::multimap<uint32_t, const IConfigVarUpdate*>* IConfigVarUpdate::updates_;
std::vector<std::string>* config_type_mismatch_warnings = nullptr;

void PrintHelpAndExit() {
  std::cout << options.help({""}) << std::endl;
  std::cout << "For the full list of command line arguments, see xenia.cfg."
            << std::endl;
  exit(0);
}

void ParseLaunchArguments(int& argc, char**& argv,
                          const std::string_view positional_help,
                          const std::vector<std::string>& positional_options) {
  options.add_options()("help", "Prints help and exit.");

  if (!CmdVars) {
    CmdVars = new std::map<std::string, ICommandVar*>();
  }

  if (!ConfigVars) {
    ConfigVars = new std::map<std::string, IConfigVar*>();
  }

  for (auto& it : *CmdVars) {
    auto cmdVar = it.second;
    cmdVar->AddToLaunchOptions(&options);
  }

  for (const auto& it : *ConfigVars) {
    auto configVar = it.second;
    configVar->AddToLaunchOptions(&options);
  }

  try {
    options.positional_help(std::string(positional_help));
    options.parse_positional(positional_options);

    // XeniaRedux: accept the cross-emulator --qa-* spellings of the qa_* flags.
    std::vector<std::string> args(argv, argv + argc);
    std::vector<const char*> arg_pointers;
    // With a separate --qa-export-dir, --qa-export lists the kinds wanted.
    const bool qa_export_dir =
        std::any_of(args.begin(), args.end(), [](const std::string& arg) {
          return arg.rfind("--qa-export-dir", 0) == 0 ||
                 arg.rfind("--qa_export_dir", 0) == 0;
        });
    bool qa_range_next = false;
    // "1-N", the vblanks another helper is given, ends at N.
    const auto range_end = [](std::string& arg, size_t at) {
      if (arg.compare(at, 2, "1-") == 0) {
        arg.erase(at, 2);
      }
    };
    for (auto& arg : args) {
      if (qa_range_next) {
        range_end(arg, 0);
        qa_range_next = false;
      }
      if (arg.rfind("--qa-", 0) == 0) {
        const size_t end = std::min(arg.find('='), arg.size());
        std::replace(arg.begin() + 2, arg.begin() + end, '-', '_');
        std::string name = arg.substr(2, end - 2);
        if (name == "qa_export_dir") {
          arg.replace(2, end - 2, "qa_export");
        } else if (name == "qa_export" && qa_export_dir) {
          arg.replace(2, end - 2, "qa_export_kinds");
        } else if (name == "qa_stop_vblank" || name == "qa_vblanks") {
          arg.replace(2, end - 2, "qa_vblanks");
          const size_t value = arg.find('=');
          if (value == std::string::npos) {
            qa_range_next = true;
          } else {
            range_end(arg, value + 1);
          }
        }
      }
      arg_pointers.push_back(arg.c_str());
    }

    auto result = options.parse(argc, arg_pointers.data());
    if (result.count("help")) {
      xe::AttachConsole();
      if (xe::has_console_attached()) {
        PrintHelpAndExit();
      } else {
        xe::ShowSimpleMessageBox(xe::SimpleMessageBoxType::Help,
                                 options.help({""}));
        exit(0);
      }
    }

    for (auto& it : *CmdVars) {
      auto cmdVar = static_cast<ICommandVar*>(it.second);
      if (result.count(cmdVar->name())) {
        cmdVar->LoadFromLaunchOptions(&result);
      }
    }

    for (auto& it : *ConfigVars) {
      auto configVar = static_cast<IConfigVar*>(it.second);
      if (result.count(configVar->name())) {
        configVar->LoadFromLaunchOptions(&result);
      }
    }
  } catch (const cxxopts::exceptions::exception& e) {
    // A --qa run is unattended: no message box, and not a success.
    for (int i = 1; i < argc; ++i) {
      if (std::string_view(argv[i]).rfind("--qa", 0) == 0) {
        std::cerr << "Invalid launch options: " << e.what() << std::endl;
        exit(2);
      }
    }
    xe::AttachConsole();
    if (xe::has_console_attached()) {
      std::cout << e.what() << std::endl;
      PrintHelpAndExit();
    } else {
      std::string m =
          "Invalid launch options were given.\n" + options.help({""});
      xe::ShowSimpleMessageBox(xe::SimpleMessageBoxType::Error, m);
      exit(0);
    }
  }
}

namespace toml_internal {

std::string EscapeBasicString(const std::string_view view) {
  std::string result;
  auto begin = u8_citer(view.cbegin(), view.cbegin(), view.cend());
  auto end = u8_citer(view.cend(), view.cbegin(), view.cend());
  for (auto it = begin; it != end; ++it) {
    auto c = *it;
    if (c == '\b') {
      result += "\\b";
    } else if (c == '\t') {
      result += "\\t";
    } else if (c == '\n') {
      result += "\\n";
    } else if (c == '\f') {
      result += "\\f";
    } else if (c == '\r') {
      result += "\\r";
    } else if (c == '"') {
      result += "\\\"";
    } else if (c == '\\') {
      result += "\\\\";
    } else if (c < 0x20 || c == 0x7F) {
      if (c <= 0xFFFF) {
        result += fmt::format("\\u{:04X}", static_cast<uint32_t>(c));
      } else {
        result += fmt::format("\\u{:08X}", static_cast<uint32_t>(c));
      }
    } else {
      utfcpp::append(static_cast<char32_t>(c), result);
    }
  }
  return result;
}

std::string EscapeMultilineBasicString(const std::string_view view) {
  std::string result;
  int quote_run = 0;
  auto begin = u8_citer(view.cbegin(), view.cbegin(), view.cend());
  auto end = u8_citer(view.cend(), view.cbegin(), view.cend());
  for (auto it = begin; it != end; ++it) {
    auto c = *it;
    if (quote_run > 0) {
      if (c == '"') {
        ++quote_run;
        continue;
      }
      for (int i = 0; i < quote_run; ++i) {
        if ((i % 3) == 2) {
          result += "\\";
        }
        result += "\"";
      }
      quote_run = 0;
    }
    if (c == '\b') {
      result += "\\b";
    } else if (c == '\t' || c == '\n') {
      result += static_cast<uint32_t>(c);
    } else if (c == '\f') {
      result += "\\f";
    } else if (c == '\r') {
      // Silently drop \r.
      // result += c;
    } else if (c == '"') {
      quote_run = 1;
    } else if (c == '\\') {
      result += "\\\\";
    } else if (c < 0x20 || c == 0x7F) {
      if (c <= 0xFFFF) {
        result += fmt::format("\\u{:04X}", static_cast<uint32_t>(c));
      } else {
        result += fmt::format("\\u{:08X}", static_cast<uint32_t>(c));
      }
    } else {
      utfcpp::append(static_cast<char32_t>(c), result);
    }
  }
  for (int i = 0; i < quote_run; ++i) {
    if ((i % 3) == 2) {
      result += "\\";
    }
    result += "\"";
  }
  return result;
}

std::string EscapeString(const std::string_view view) {
  constexpr auto multiline_chars = std::string_view("\r\n");
  constexpr auto escape_chars = std::string_view(
      "\0\b\v\f"
      "\x01\x02\x03\x04\x05\x06\x07\x0E\x0F"
      "\x10\x11\x12\x13\x14\x15\x16\x17\x18\x19\x1A\x1B\x1C\x1D\x1E\x1F"
      "'"
      "\x7F");

  if (xe::utf8::find_any_of(view, multiline_chars) == std::string_view::npos) {
    // single line
    if (xe::utf8::find_any_of(view, escape_chars) == std::string_view::npos) {
      return "'" + std::string(view) + "'";
    } else {
      return "\"" + toml_internal::EscapeBasicString(view) + "\"";
    }
  } else {
    // multi line
    if (xe::utf8::find_any_of(view, escape_chars) == std::string_view::npos &&
        xe::utf8::find_first_of(view, "'''") == std::string_view::npos) {
      return "'''\n" + std::string(view) + "'''";
    } else {
      return "\"\"\"\n" + toml_internal::EscapeMultilineBasicString(view) +
             "\"\"\"";
    }
  }
}

}  // namespace toml_internal

}  // namespace cvar
