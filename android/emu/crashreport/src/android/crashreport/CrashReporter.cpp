// Copyright 2015 The Android Open Source Project
//
// Licensed under the Apache License, Version 2.0 (the "License");
// you may not use this file except in compliance with the License.
// You may obtain a copy of the License at
//
// http://www.apache.org/licenses/LICENSE-2.0
//
// Unless required by applicable law or agreed to in writing, software
// distributed under the License is distributed on an "AS IS" BASIS,
// WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
// See the License for the specific language governing permissions and
// limitations under the License.
#include "android/crashreport/CrashReporter.h"

#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <algorithm>
#include <cmath>
#include <fstream>
#include <iterator>
#include <map>
#include <ostream>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "absl/strings/ascii.h"
#include "absl/strings/match.h"
#include "absl/strings/str_cat.h"
#include "aemu/base/files/PathUtils.h"
#include "aemu/base/memory/LazyInstance.h"
#include "android/base/system/System.h"
#include "android/console.h"
#include "android/crashreport/SimpleStringAnnotation.h"
#include "android/emulation/control/globals_agent.h"
#include "android/utils/debug.h"
#include "android/version.h"
#include "base/files/file_path.h"
#include "client/annotation.h"
#include "client/crash_report_database.h"
#include "client/crashpad_client.h"
#include "client/settings.h"
#include "host-common/crash-handler.h"
#include "mini_chromium/base/files/file_path.h"
#include "util/misc/uuid.h"

#ifdef _WIN32
#include <io.h>
#else
#include <signal.h>
#endif

using android::base::c_str;
using android::base::LazyInstance;
using android::base::PathUtils;
using android::base::System;
using base::FilePath;

namespace android {
namespace crashreport {

const constexpr char kCrashOnExitFileName[] = "crash-on-exit";
const constexpr char kCrashpadDatabase[] =
        "emu-crash-" EMULATOR_VERSION_STRING_SHORT ".db";

using DefaultStringAnnotation = crashpad::StringAnnotation<1024>;
LazyInstance<CrashReporter> sCrashReporter = LAZY_INSTANCE_INIT;

CrashReporter::CrashReporter() {}

FilePath CrashReporter::databaseDirectory() {
    auto crashDatabasePath =
            android::base::pj(System::get()->getTempDir(), kCrashpadDatabase);
    return FilePath(PathUtils::asUnicodePath(crashDatabasePath.data()).c_str());
}

bool CrashReporter::initialize() {
    mInitialized = true;
    return true;
}

void CrashReporter::AppendDump(const char* message) {
    passDumpMessage(message);
}

HangDetector& CrashReporter::hangDetector() {
    if (!mHangDetector) {
        mHangDetector = std::make_unique<HangDetector>([](auto message) {
            CrashReporter::get()->GenerateDumpAndDie(c_str(message));
        });
    }

    return *mHangDetector;
}
CrashReporter* CrashReporter::get() {
    return sCrashReporter.ptr();
}

void CrashReporter::GenerateDump(const char* message) {
    mAnnotationLog << message;
}

static const char* formatConsent(CrashConsent::Consent c) {
    constexpr const char* translate[] = {"ask to", "always", "never"};
    return translate[static_cast<int>(c)];
}

static void enableSignalTermination() {
#if defined (__APPLE__) || defined (__linux__)
    // We will not get crash reports without the signals below enabled.
    sigset_t set;
    sigemptyset(&set);
    sigaddset(&set, SIGTERM);
    sigaddset(&set, SIGHUP);
    sigaddset(&set, SIGFPE);
    sigaddset(&set, SIGINT);
    sigaddset(&set, SIGSEGV);
    sigaddset(&set, SIGABRT);
    sigaddset(&set, SIGILL);
    int result = pthread_sigmask(SIG_UNBLOCK, &set, nullptr);
    if (result != 0) {
        dwarning("Could not set thread sigmask: %d", result);
    }
#endif
}

void CrashReporter::GenerateDumpAndDie(const char* message) {
    // Make sure we can actually register a crash on this thread.
    enableSignalTermination();

    passDumpMessage(message);
    // this is the most cross-platform way of crashing
    // any other I know about has its flaws:
    //  - abort() isn't caught by Breakpad on Windows
    //  - null() may screw the callstack
    //  - explicit *null = 1 can be optimized out
    //  - requesting dump and exiting later has a very noticable delay in
    //    between, so some real crash could stick in the middle
    volatile int* volatile ptr = nullptr;
    *ptr = 1313;  // die

#ifndef _WIN32
    raise(SIGABRT);
#endif
    abort();  // make compiler believe it doesn't return
}

void CrashReporter::SetExitMode(const char* message) {
    mHangDetector->stop();
    attachData(kCrashOnExitFileName, message);
}

void CrashReporter::passDumpMessage(const char* message) {
    mAnnotationLog << message;
}

void CrashReporter::attachData(std::string name,
                               std::string data,
                               bool replace) {

    // Let's figure out how many bytes we need in our annotations.
    // We will bucketize by power of 2. We take the floor because
    // 2<<1 == 2^2, 2<<2 == 2^3, ..., etc..
    int shift = floor(log2(data.size()));

    std::unique_ptr<crashpad::Annotation> annotation;
    // Sadly we have to do some pseudo switching to minimize the use of
    // space in our minidump.
    if (shift <= 5)
        // 2<<5 == 2^6 == 64
        annotation = std::make_unique<SimpleStringAnnotation<2<<5>>(name, data);
    if (shift == 6)
        annotation = std::make_unique<SimpleStringAnnotation<2<<6>>(name, data);
    if (shift == 7)
        annotation = std::make_unique<SimpleStringAnnotation<2<<7>>(name, data);
    if (shift == 8)
        annotation = std::make_unique<SimpleStringAnnotation<2<<8>>(name, data);
    if (shift == 9)
        annotation = std::make_unique<SimpleStringAnnotation<2<<9>>(name, data);
    if (shift == 10)
        annotation = std::make_unique<SimpleStringAnnotation<2<<10>>(name, data);
    if (shift == 11)
        annotation = std::make_unique<SimpleStringAnnotation<2<<11>>(name, data);
    if (shift == 12)
        annotation = std::make_unique<SimpleStringAnnotation<2<<12>>(name, data);
    if (shift >= 13) {
        annotation = std::make_unique<SimpleStringAnnotation<2<<13>>(name, data);
        if (data.size() > 2<<13)
            dwarning(
                    "Crash annotation is very large (%d), only 16384 bytes "
                    "will be recorded, %d bytes are lost.",
                    data.size(), data.size() - (2<<13));
    }

    mAnnotations.push_back(std::move(annotation));
}

namespace {

constexpr std::string_view kRedacted = "<redacted>";

template <size_t N>
constexpr bool isSortedArray(const std::string_view (&arr)[N]) {
    for (size_t i = 1; i < N; ++i) {
        if (arr[i] < arr[i - 1]) {
            return false;
        }
    }
    return true;
}

bool looksLikeOptionFlag(std::string_view arg) {
    return arg.size() >= 2 && arg[0] == '-' &&
           !absl::ascii_isdigit(static_cast<unsigned char>(arg[1]));
}

std::string_view stripLeadingDashes(std::string_view key) {
    while (!key.empty() && key.front() == '-') {
        key.remove_prefix(1);
    }
    return key;
}

// Lowercases an option/property identifier and normalizes '-' and '.' to '_'
// so hyphenated, underscored, and dotted spellings match one canonical table.
std::string normalizeIdentifier(std::string_view input) {
    std::string normalized = absl::AsciiStrToLower(input);
    std::replace(normalized.begin(), normalized.end(), '-', '_');
    std::replace(normalized.begin(), normalized.end(), '.', '_');
    return normalized;
}

// Command-line flags whose subsequent argument is a path, user-chosen name,
// credential/key, device/user identifier, or sensitive endpoint.
bool normalizedFlagRedactsNextArg(std::string_view normalized) {
    if (normalized.empty()) {
        return false;
    }
    if (absl::EndsWith(normalized, "dir") ||
        absl::EndsWith(normalized, "path") ||
        absl::EndsWith(normalized, "file") ||
        absl::EndsWith(normalized, "_id") || normalized == "id" ||
        absl::EndsWith(normalized, "_key") || normalized == "key") {
        return true;
    }

    static constexpr std::string_view kSensitiveValueFlags[] = {
            "acpi_config",
            "android_serialno",
            "append",
            "append_userspace_opt",
            "avd",
            "bios",
            "cache",
            "cdrom",
            "charmap",
            "check_snapshot_loadable",
            "d",
            "data",
            "dns_server",
            "dtb",
            "dump_audio",
            "fda",
            "fdb",
            "grpc_allowlist",
            "grpc_tls_ca",
            "grpc_tls_cer",
            "hda",
            "hdb",
            "hdc",
            "hdd",
            "http_proxy",
            "icc_profile",
            "image",
            "initdata",
            "initrd",
            "kernel",
            "l",
            "loadvm",
            "logcat_output",
            "mac_address",
            "mtdblock",
            "name",
            "net_tap_script_down",
            "net_tap_script_up",
            "netsim_args",
            "onion",
            "packet_streamer_endpoint",
            "perf_stat",
            "pflash",
            "phone_number",
            "prop",
            "qemu",
            "ramdisk",
            "record_session",
            "report_console",
            "savevm",
            "sd",
            "sdcard",
            "serialno",
            "snapshot",
            "snapstorage",
            "spice",
            "studio_params",
            "system",
            "tcpdump",
            "turncfg",
            "unix_pipe",
            "vendor",
            "virtualscene_poster",
            "vnc",
            "wifi_mac_address",
            "wifi_tap_script_down",
            "wifi_tap_script_up",
    };
    static_assert(isSortedArray(kSensitiveValueFlags),
                  "kSensitiveValueFlags must remain sorted");
    return std::binary_search(std::begin(kSensitiveValueFlags),
                              std::end(kSensitiveValueFlags), normalized);
}

bool flagRedactsNextArg(std::string_view arg) {
    const std::string_view stripped = stripLeadingDashes(arg);
    return !stripped.empty() &&
           normalizedFlagRedactsNextArg(normalizeIdentifier(stripped));
}

bool normalizedKeyRequiresValueRedaction(std::string_view normalized) {
    if (normalized == "key" || absl::EndsWith(normalized, "_key") ||
        absl::EndsWith(normalized, "_home") ||
        absl::EndsWith(normalized, "_database")) {
        return true;
    }
    static constexpr std::string_view kSensitiveKeySubstrings[] = {
            "allowlist",        "avd_display_name", "avd_id",
            "avd_name",         "cert",             "dir",
            "file",             "icc_profile",      "mac_address",
            "passwd",           "password",         "path",
            "phone_number",     "proxy",            "secret",
            "serialno",         "snapshot_name",    "tls_ca",
            "tls_cer",          "token",            "user_id",
    };
    return std::any_of(std::begin(kSensitiveKeySubstrings),
                       std::end(kSensitiveKeySubstrings),
                       [&](std::string_view substr) {
                           return absl::StrContains(normalized, substr);
                       });
}

bool looksLikeFilesystemPath(std::string_view val) {
    if (val.empty() || val == "/dev/null" || val == "stdio") {
        return false;
    }
    const bool has_windows_drive_prefix =
            val.size() >= 2 &&
            absl::ascii_isalpha(static_cast<unsigned char>(val[0])) &&
            val[1] == ':';
    return has_windows_drive_prefix || absl::StrContains(val, '/') ||
           absl::StrContains(val, '\\');
}

std::string_view extractBasename(std::string_view path) {
    const size_t sep = path.find_last_of("/\\");
    if (sep == std::string_view::npos) {
        return path;
    }
    return path.substr(sep + 1);
}

// Splits a QEMU comma-delimited option list on unescaped commas (where ",," is
// an escaped literal comma inside a value, e.g. file=/path/with,,comma/sys.img).
std::vector<std::string_view> splitQemuCommaTokens(std::string_view input) {
    std::vector<std::string_view> tokens;
    size_t token_start = 0;
    size_t i = 0;
    while (i < input.size()) {
        if (input[i] != ',') {
            ++i;
            continue;
        }
        if (i + 1 < input.size() && input[i + 1] == ',') {
            i += 2;
            continue;
        }
        tokens.push_back(input.substr(token_start, i - token_start));
        ++i;
        token_start = i;
    }
    tokens.push_back(input.substr(token_start));
    return tokens;
}

std::string sanitizeCommaBundle(std::string_view bundle);

std::string sanitizeToken(std::string_view token, bool is_top_level) {
    if (token.empty()) {
        return "";
    }
    if (is_top_level && token.front() == '@') {
        return absl::StrCat("@", kRedacted);
    }

    const bool is_flag = is_top_level && token.front() == '-';
    if (is_top_level && !is_flag && absl::StrContains(token, ',') &&
        absl::StrContains(token, '=')) {
        return sanitizeCommaBundle(token);
    }

    const size_t eq = token.find('=');
    if (eq != std::string_view::npos) {
        const std::string_view key = token.substr(0, eq);
        const std::string_view val = token.substr(eq + 1);
        const std::string normalized_key =
                normalizeIdentifier(stripLeadingDashes(key));
        const bool redact_key =
                normalizedKeyRequiresValueRedaction(normalized_key) ||
                (is_flag && normalizedFlagRedactsNextArg(normalized_key));
        if (!redact_key && is_flag && absl::StrContains(val, ',') &&
            absl::StrContains(val, '=')) {
            return absl::StrCat(key, "=", sanitizeCommaBundle(val));
        }
        if (redact_key || looksLikeFilesystemPath(val)) {
            return absl::StrCat(key, "=", kRedacted);
        }
        return std::string(token);
    }

    if (!is_flag && looksLikeFilesystemPath(token)) {
        return std::string(kRedacted);
    }
    return std::string(token);
}

std::string sanitizeCommaBundle(std::string_view bundle) {
    const std::vector<std::string_view> subtokens = splitQemuCommaTokens(bundle);
    std::string rebuilt;
    for (size_t i = 0; i < subtokens.size(); ++i) {
        if (i > 0) {
            rebuilt.push_back(',');
        }
        absl::StrAppend(&rebuilt,
                        sanitizeToken(subtokens[i], /*is_top_level=*/false));
    }
    return rebuilt;
}

}  // namespace

std::string sanitizeCommandLineForCrashAnnotation(
        const std::vector<std::string_view>& args) {
    if (args.empty()) {
        return "";
    }

    std::string result(extractBasename(args[0]));
    bool redact_next = false;
    for (size_t i = 1; i < args.size(); ++i) {
        const std::string_view arg = args[i];
        result.push_back(' ');
        if (redact_next && !looksLikeOptionFlag(arg)) {
            absl::StrAppend(&result, kRedacted);
            redact_next = false;
            continue;
        }
        redact_next = false;
        if (arg == "-qemu" || arg == "--qemu") {
            const std::string_view suffix =
                    (i + 1 < args.size()) ? " <redacted>" : "";
            absl::StrAppend(&result, arg, suffix);
            break;
        }
        // Only treat arg as a separate flag taking the next parameter when it
        // doesn't already contain "=value".
        if (looksLikeOptionFlag(arg) && !absl::StrContains(arg, '=') &&
            flagRedactsNextArg(arg)) {
            absl::StrAppend(&result, arg);
            redact_next = true;
            continue;
        }
        absl::StrAppend(&result, sanitizeToken(arg, /*is_top_level=*/true));
    }
    return result;
}

std::string sanitizeCommandLineForCrashAnnotation(int argc,
                                                  const char* const* argv) {
    if (argc <= 0 || argv == nullptr) {
        return "";
    }
    std::vector<std::string_view> views;
    views.reserve(static_cast<size_t>(argc));
    for (int i = 0; i < argc; ++i) {
        if (argv[i] != nullptr) {
            views.emplace_back(argv[i]);
        }
    }
    return sanitizeCommandLineForCrashAnnotation(views);
}

std::string sanitizeEnvironmentVariableForCrashAnnotation(
        std::string_view env_entry) {
    const size_t eq = env_entry.find('=');
    if (eq == std::string_view::npos) {
        return std::string(env_entry);
    }
    const std::string_view key = env_entry.substr(0, eq);
    const std::string_view val = env_entry.substr(eq + 1);
    const std::string normalized_key = normalizeIdentifier(key);
    if (normalizedKeyRequiresValueRedaction(normalized_key) ||
        looksLikeFilesystemPath(val)) {
        return absl::StrCat(key, "=", kRedacted);
    }
    return std::string(env_entry);
}

std::string sanitizeVulkanIcdForCrashAnnotation(std::string_view vk_icd) {
    if (looksLikeFilesystemPath(vk_icd)) {
        return std::string(kRedacted);
    }
    return std::string(vk_icd);
}

}  // namespace crashreport
}  // namespace android

using android::crashreport::CrashReporter;

extern "C" {

void crashhandler_append_message(const char* message) {
    if (!message) {
        return;
    }
    const auto reporter = CrashReporter::get();
    if (reporter && reporter->active()) {
        reporter->AppendDump(message);
    }

    // also print for verbose logs, avoid double newlines
    size_t len = strlen(message);
    if (len > 0 && message[len - 1] == '\n') {
        dprint("Crash dump message: '%.*s'", (int)(len - 1), message);
    } else {
        dprint("Crash dump message: '%s'", message);
    }
}

void crashhandler_append_message_format_v(const char* format, va_list args) {
    char message[2048] = {};
    vsnprintf(message, sizeof(message) - 1, format, args);
    crashhandler_append_message(message);
}

void crashhandler_append_message_format(const char* format, ...) {
    va_list args;
    va_start(args, format);
    crashhandler_append_message_format_v(format, args);
    va_end(args);
}

void crashhandler_die(const char* message) {
    const auto reporter = CrashReporter::get();
    if (reporter && reporter->active()) {
        derror("%s: fatal: %s", __func__, message);
        reporter->GenerateDumpAndDie(message);
    } else {
        dfatal("Emulator: exiting because of the internal error '%s'", message);
        _exit(1);
    }
}

void __attribute__((noreturn))
crashhandler_die_format_v(const char* format, va_list args) {
    char message[2048] = {};
    vsnprintf(message, sizeof(message) - 1, format, args);
    crashhandler_die(message);
}

void crashhandler_die_format(const char* format, ...) {
    va_list args;
    va_start(args, format);
    crashhandler_die_format_v(format, args);
}

void crashhandler_add_string(const char* name, const char* string) {
    const auto reporter = CrashReporter::get();
    if (reporter && reporter->active()) {
        reporter->attachData(name, string);
    }
}

void crashhandler_add_string_format_v(const char* name, const char* format, va_list args) {
    char message[2048] = {};
    vsnprintf(message, sizeof(message) - 1, format, args);
    crashhandler_add_string(name, message);
}

void crashhandler_add_string_format(const char* name, const char* format, ...) {
    va_list args;
    va_start(args, format);
    crashhandler_add_string_format_v(name, format, args);
    va_end(args);
}

void crashhandler_exitmode(const char* message) {
    const auto reporter = CrashReporter::get();
    if (reporter && reporter->active()) {
        reporter->SetExitMode(message);
    }
}

bool crashhandler_copy_attachment(const char* destination, const char* source) {
    const auto reporter = CrashReporter::get();
    if (!(reporter && reporter->active())) {
        return false;
    }

    std::ifstream sourceFile(PathUtils::asUnicodePath(source).c_str(),
                             std::ios::binary);
    std::stringstream buffer;
    buffer << sourceFile.rdbuf();

    if (sourceFile.bad()) {
        return false;
    }
    reporter->attachData(destination, buffer.str());
    return true;
}

}  // extern "C"
