// Copyright 2023 The Android Open Source Project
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
#include <gtest/gtest.h>

#include <iostream>
#include <string>
#include <string_view>
#include <thread>
#include <vector>
#include "android/crashreport/AnnotationCircularStreambuf.h"
#include "android/crashreport/AnnotationStreambuf.h"
#include "android/crashreport/Breadcrumb.h"
#include "android/crashreport/CrashReporter.h"

using android::crashreport::AnnotationCircularStreambuf;
using android::crashreport::AnnotationStreambuf;
using android::crashreport::Breadcrumb;
using android::crashreport::BreadcrumbTracker;
using android::crashreport::CrashConsent;
using android::crashreport::CrashReporter;
using android::crashreport::formatUploadConsentForAnnotation;
using android::crashreport::inferEarlyUploadConsent;
using android::crashreport::sanitizeCommandLineForCrashAnnotation;
using android::crashreport::sanitizeCrashLogMessageForAnnotation;
using android::crashreport::sanitizeEnvironmentVariableForCrashAnnotation;
using android::crashreport::sanitizeVulkanIcdForCrashAnnotation;

TEST(AnnotationStreambuf, writes_data) {
    AnnotationStreambuf<24> buf("tst");
    std::ostream log(&buf);
    std::istream rd(&buf);
    log << "Hello";

    buf.sync();
    std::string read;
    rd >> read;

    EXPECT_EQ(read, "Hello");
}

TEST(AnnotationStreambuf, no_crash_on_out_of_bounds) {
    AnnotationStreambuf<5> buf("tst");
    std::ostream log(&buf);
    log << "Hello World!";
    buf.sync();

    EXPECT_EQ(buf.in_avail(), 5);
}

TEST(AnnotationCircularStreambuf, writes_data) {
    AnnotationCircularStreambuf<24> buf("tst");
    std::ostream log(&buf);
    std::istream rd(&buf);
    log << "Hello";

    buf.sync();
    std::string read;
    rd >> read;

    EXPECT_EQ(read, "Hello");
}

TEST(AnnotationCircularStreambuf, no_crash_on_out_of_bounds) {
    AnnotationCircularStreambuf<5> buf("tst");
    std::ostream log(&buf);
    log << "Hello World!";
    buf.sync();

    EXPECT_EQ(buf.in_avail(), 5);
}

TEST(AnnotationCircularStreambuf, out_of_bounds_overwrites) {
    AnnotationCircularStreambuf<10> buf("tst");
    std::ostream log(&buf);
    std::istream rd(&buf);
    log << "Hello_world,_what's_happening_in_this_world_today?";

    buf.sync();
    EXPECT_EQ(buf.in_avail(), 10);

    std::string read;
    rd >> read;
    EXPECT_EQ(read, "rld_today?");
}

TEST(Breadcrumbs, not_used_means_no_memory_wasted) {
    EXPECT_FALSE(BreadcrumbTracker::rd(Breadcrumb::init));
}

TEST(Breadcrumbs, used_crumbs_are_registered) {
    CRUMB(modem) << "Hello Modem";
    EXPECT_TRUE(BreadcrumbTracker::rd(Breadcrumb::modem));
}

TEST(Breadcrumbs, crumbs_actually_track_things) {
    CRUMB(events) << "Hello_Event";
    auto rd_stream = BreadcrumbTracker::rd(Breadcrumb::events);
    std::string read;

    *rd_stream >> read;
    EXPECT_EQ(read, "Hello_Event");
}

TEST(Breadcrumbs, thread_crumbs_actually_track_things) {
    TCRUMB() << "thread_crumbs_actually_track_things";
    auto rd_stream = BreadcrumbTracker::rd();
    std::string read;

    *rd_stream >> read;
    EXPECT_EQ(read, "thread_crumbs_actually_track_things");
}

TEST(Breadcrumbs, thread_crumbs_actually_track_things_on_their_thread) {
    auto rd_stream = BreadcrumbTracker::rd();
    std::string old_read;
    *rd_stream >> old_read;

    auto run = std::thread([] {
        TCRUMB() << "Hello_Event";
        auto rd_stream = BreadcrumbTracker::rd();
        std::string read;

        *rd_stream >> read;
        EXPECT_EQ(read, "Hello_Event");
    });

    run.join();

    // Note: It is very much possible that we will read crumb data from
    // the previous test.. We have no real way of cleaning them out..
    rd_stream = BreadcrumbTracker::rd();
    std::string read;
    *rd_stream >> read;
    EXPECT_EQ(old_read, read);
}

TEST(CrashAnnotationSanitizerTest,
     SanitizesLauncherCommandLineFlagsAndPaths) {
    const std::vector<std::string_view> args = {
            "/Users/alice/Library/Android/sdk/emulator/emulator",
            "-avd",
            "Alice_Secret_Pixel_9",
            "@Another_Secret_Avd",
            "-snapshot",
            "Secret_Snapshot_Name",
            "-gpu",
            "host",
            "-feature",
            "Vulkan,-GLDirectMem",
            "-studio-params",
            "/Users/alice/tmp/测试_🚀_é/studio_params.txt",
            "-metrics-to-file=/Users/alice/.android/metrics/spool",
            "-no-snapshot-load",
    };

    const std::string sanitized = sanitizeCommandLineForCrashAnnotation(args);
    EXPECT_EQ(sanitized,
              "emulator -avd <redacted> @<redacted> -snapshot <redacted> "
              "-gpu host -feature Vulkan,-GLDirectMem "
              "-studio-params <redacted> -metrics-to-file=<redacted> "
              "-no-snapshot-load");
    EXPECT_EQ(sanitized.find("alice"), std::string::npos);
    EXPECT_EQ(sanitized.find("Secret"), std::string::npos);
    EXPECT_EQ(sanitized.find("测试_🚀_é"), std::string::npos);
}

TEST(CrashAnnotationSanitizerTest,
     SanitizesQemuCommaOptionsIncludingEscapedCommasAndWindowsPaths) {
    const std::vector<std::string_view> args = {
            R"(C:\Users\bob\AppData\Local\Android\Sdk\emulator\qemu\windows-x86_64\qemu-system-x86_64.exe)",
            "-smp",
            "cores=4",
            "-m",
            "4096",
            "-name",
            "Bob_Secret_Pixel_9,debug-threads=on",
            "-loadvm",
            "Secret_Loadvm_Snapshot",
            "-savevm",
            "Secret_Savevm_Snapshot",
            "-append",
            "console=ttyS0 qemu.avd_name=Secret_Kernel_Avd",
            "-drive",
            "if=none,index=0,id=system,file=/Users/bob/.android/avd/Comma,,Avd.avd/"
            "system.img,read-only",
            "-device",
            "avdinfo,avd_dir=C:\\Users\\bob\\.android\\avd\\Test.avd,"
            "avd_name=SecretAvd,avd_display_name=SecretDisplay,"
            "snapshot_name=SecretSnap,icc_profile=custom_profile.icc,"
            "metrics_type=studio,metrics_file_path=C:\\Users\\bob\\spool,"
            "metrics_user_id=user-uuid-123",
            "-L",
            R"(C:\Users\bob\Sdk\emulator\lib\pc-bios)",
    };

    const std::string sanitized = sanitizeCommandLineForCrashAnnotation(args);
    EXPECT_EQ(sanitized,
              "qemu-system-x86_64.exe -smp cores=4 -m 4096 "
              "-name <redacted> -loadvm <redacted> -savevm <redacted> "
              "-append <redacted> "
              "-drive if=none,index=0,id=system,file=<redacted>,read-only "
              "-device avdinfo,avd_dir=<redacted>,avd_name=<redacted>,"
              "avd_display_name=<redacted>,snapshot_name=<redacted>,"
              "icc_profile=<redacted>,metrics_type=studio,"
              "metrics_file_path=<redacted>,metrics_user_id=<redacted> "
              "-L <redacted>");
    EXPECT_EQ(sanitized.find("bob"), std::string::npos);
    EXPECT_EQ(sanitized.find("Secret"), std::string::npos);
    EXPECT_EQ(sanitized.find("custom_profile"), std::string::npos);
    EXPECT_EQ(sanitized.find("user-uuid-123"), std::string::npos);
}

TEST(CrashAnnotationSanitizerTest,
     RedactsHyphenatedIdFlagsEqualsBundlesAndDanglingFlags) {
    const std::vector<std::string_view> args = {
            "emulator",
            "-id",
            "PrivateAvdId",
            "-metrics-session-id",
            "session-secret-123",
            "--device=avdstart,avd_name=SecretAvd,metrics_user_id=user-uuid-999,mode=fast",
            "-d",
            "-avd",
            "MySecretAvdAfterFlagWithoutArg",
            "-serial",
            "stdio",
            "-chardev",
            "file,id=log0,path=/dev/null",
    };

    const std::string sanitized = sanitizeCommandLineForCrashAnnotation(args);
    EXPECT_EQ(sanitized,
              "emulator -id <redacted> -metrics-session-id <redacted> "
              "--device=avdstart,avd_name=<redacted>,metrics_user_id=<redacted>,mode=fast "
              "-d -avd <redacted> -serial stdio -chardev file,id=log0,path=<redacted>");
    EXPECT_EQ(sanitized.find("PrivateAvdId"), std::string::npos);
    EXPECT_EQ(sanitized.find("session-secret-123"), std::string::npos);
    EXPECT_EQ(sanitized.find("SecretAvd"), std::string::npos);
    EXPECT_EQ(sanitized.find("user-uuid-999"), std::string::npos);
    EXPECT_EQ(sanitized.find("MySecretAvdAfterFlagWithoutArg"),
              std::string::npos);
}

TEST(CrashAnnotationSanitizerTest, HandlesEmptyAndArgcArgvOverloadEdgeCases) {
    EXPECT_EQ(sanitizeCommandLineForCrashAnnotation(
                      std::vector<std::string_view>{}),
              "");
    EXPECT_EQ(sanitizeCommandLineForCrashAnnotation(0, nullptr), "");
    const char* raw_argv[] = {"/opt/sdk/emulator", nullptr, "-avd", "Secret",
                              "-no-window"};
    EXPECT_EQ(sanitizeCommandLineForCrashAnnotation(5, raw_argv),
              "emulator -avd <redacted> -no-window");

    const std::vector<std::string_view> dev_null_args = {"qemu", "/dev/null",
                                                         "stdio"};
    EXPECT_EQ(sanitizeCommandLineForCrashAnnotation(dev_null_args),
              "qemu /dev/null stdio");
}

TEST(CrashAnnotationSanitizerTest,
     RedactsApiKeysTlsCredentialsDeviceIdentifiersDrivePathsAndQemuPassthrough) {
    const std::vector<std::string_view> args = {
            "emulator",
            "-google-maps-key",
            "AIzaSySecretMapsKey123",
            "-grpc-tls-cer",
            "server.pem",
            "-grpc-tls-key=private.pk8",
            "-grpc-tls-ca",
            "ca_bundle.pem",
            "-grpc-allowlist",
            "allowlist.yaml",
            "-phone-number",
            "15551234567",
            "-android-serialno",
            "EMULATOR_SECRET_SERIAL",
            "-wifi-mac-address",
            "00:11:22:33:44:55",
            "-check-snapshot-loadable",
            "PrivateSnapshotName",
            "-prop",
            "ro.secret.token=xyz",
            "-append-userspace-opt",
            "my.secret=abc",
            "C:drive_relative_secret.img",
            "-qemu",
            "-vnc",
            ":0,password=secret_pw",
            "-object",
            "secret,id=sec0,data=top_secret",
    };

    const std::string sanitized = sanitizeCommandLineForCrashAnnotation(args);
    EXPECT_EQ(sanitized,
              "emulator -google-maps-key <redacted> -grpc-tls-cer <redacted> "
              "-grpc-tls-key=<redacted> -grpc-tls-ca <redacted> "
              "-grpc-allowlist <redacted> -phone-number <redacted> "
              "-android-serialno <redacted> -wifi-mac-address <redacted> "
              "-check-snapshot-loadable <redacted> -prop <redacted> "
              "-append-userspace-opt <redacted> <redacted> -qemu <redacted>");
    EXPECT_EQ(sanitized.find("AIzaSy"), std::string::npos);
    EXPECT_EQ(sanitized.find("server.pem"), std::string::npos);
    EXPECT_EQ(sanitized.find("private.pk8"), std::string::npos);
    EXPECT_EQ(sanitized.find("ca_bundle.pem"), std::string::npos);
    EXPECT_EQ(sanitized.find("allowlist.yaml"), std::string::npos);
    EXPECT_EQ(sanitized.find("15551234567"), std::string::npos);
    EXPECT_EQ(sanitized.find("EMULATOR_SECRET_SERIAL"), std::string::npos);
    EXPECT_EQ(sanitized.find("00:11:22:33:44:55"), std::string::npos);
    EXPECT_EQ(sanitized.find("PrivateSnapshotName"), std::string::npos);
    EXPECT_EQ(sanitized.find("ro.secret.token"), std::string::npos);
    EXPECT_EQ(sanitized.find("my.secret"), std::string::npos);
    EXPECT_EQ(sanitized.find("drive_relative_secret"), std::string::npos);
    EXPECT_EQ(sanitized.find("secret_pw"), std::string::npos);
    EXPECT_EQ(sanitized.find("top_secret"), std::string::npos);

    const std::vector<std::string_view> trailing_qemu = {
            "emulator", "-no-window", "-qemu"};
    EXPECT_EQ(sanitizeCommandLineForCrashAnnotation(trailing_qemu),
              "emulator -no-window -qemu");
}

TEST(CrashAnnotationSanitizerTest, SanitizesEnvironmentVariablesAndVulkanIcd) {
    EXPECT_EQ(sanitizeEnvironmentVariableForCrashAnnotation(
                      "ANDROID_EMULATOR_WAIT_TIME_BEFORE_KILL=5"),
              "ANDROID_EMULATOR_WAIT_TIME_BEFORE_KILL=5");
    EXPECT_EQ(sanitizeEnvironmentVariableForCrashAnnotation(
                      "ANDROID_EMULATOR_HOME=/Users/alice/测试_🚀_é/.android"),
              "ANDROID_EMULATOR_HOME=<redacted>");
    EXPECT_EQ(sanitizeEnvironmentVariableForCrashAnnotation(
                      "ANDROID_EMULATOR_HOME=relative_home_dir"),
              "ANDROID_EMULATOR_HOME=<redacted>");
    EXPECT_EQ(sanitizeEnvironmentVariableForCrashAnnotation(
                      "ANDROID_EMU_CRASH_REPORTING_DATABASE=custom_db_name"),
              "ANDROID_EMU_CRASH_REPORTING_DATABASE=<redacted>");
    EXPECT_EQ(sanitizeEnvironmentVariableForCrashAnnotation(
                      "ANDROID_EMU_VK_ICD=lavapipe"),
              "ANDROID_EMU_VK_ICD=lavapipe");
    EXPECT_EQ(sanitizeEnvironmentVariableForCrashAnnotation(
                      R"(ANDROID_EMU_VK_ICD=C:\Users\bob\custom_icd.json)"),
              "ANDROID_EMU_VK_ICD=<redacted>");

    EXPECT_EQ(sanitizeVulkanIcdForCrashAnnotation(""), "");
    EXPECT_EQ(sanitizeVulkanIcdForCrashAnnotation("lavapipe"), "lavapipe");
    EXPECT_EQ(sanitizeVulkanIcdForCrashAnnotation(
                      "/Users/alice/测试_🚀_é/custom_icd.json"),
              "<redacted>");
    EXPECT_EQ(sanitizeVulkanIcdForCrashAnnotation(
                      R"(C:\Users\bob\custom_icd.json)"),
              "<redacted>");
}

TEST(CrashAnnotationSanitizerTest,
     SanitizesCrashLogMessagesPathsSnapshotsAndTurnCredentials) {
    EXPECT_EQ(sanitizeCrashLogMessageForAnnotation(""), "");

    // Snapshot.cpp:949 error log format with unquoted custom snapshot name.
    EXPECT_EQ(sanitizeCrashLogMessageForAnnotation(
                      "E1113 19:00:00.123456 12345 Snapshot.cpp:949] The "
                      "emulator hardware cannot load snapshot: "
                      "Alice_Secret_Work_Snapshot\n"),
              "E1113 19:00:00.123456 12345 Snapshot.cpp:949] The emulator "
                      "hardware cannot load snapshot: <redacted>\n");

    // Quoted snapshot name in internal-msg / error log.
    EXPECT_EQ(sanitizeCrashLogMessageForAnnotation(
                      "The configuration of snapshot 'Secret_Snapshot_Name' "
                      "doesn't match the current AVD configuration.\n"),
              "The configuration of snapshot '<redacted>' doesn't match the "
                      "current AVD configuration.\n");

    // Home-relative, POSIX, Windows, and spaced quoted paths, preserving
    // source basenames and non-path slash terms like I/O and read/write.
    EXPECT_EQ(sanitizeCrashLogMessageForAnnotation(
                      "ERROR | console.cpp:903: Failed to open "
                      "~/.emulator_console_auth_token: Permission denied\n"
                      "qemu-system-x86_64: cannot open "
                      "'/Users/alice/My AVDs/Pixel 9.avd/snapshots/work "
                      "snap/ram.bin' for read/write (I/O error)\n"
                      "Could not create empty qcow2: "
                      "C:\\Users\\bob\\AppData\\Local\\Android\\Sdk\\empty.qcow2"),
              "ERROR | console.cpp:903: Failed to open <redacted>: Permission "
              "denied\n"
              "qemu-system-x86_64: cannot open '<redacted>' for read/write "
              "(I/O error)\n"
              "Could not create empty qcow2: <redacted>");

    // TurnConfig.cpp error logs containing TURN credentials/JSON.
    EXPECT_EQ(sanitizeCrashLogMessageForAnnotation(
                      "TurnCFG: Bad json result: "
                      "{\"iceServers\":[{\"urls\":\"turn:turn.example.com:3478\","
                      "\"username\":\"alice\",\"credential\":\"secret_pw\"}]}\n"
                      "TurnCFG: JSON is missing iceServers/ice_servers tag, "
                      "received:{\"username\":\"alice\",\"password\":\"pw123\"}\n"
                      "Unusable turn config: user:secret@turn.example.com"),
              "TurnCFG: Bad json result: <redacted>\n"
              "TurnCFG: JSON is missing iceServers/ice_servers tag, received: "
              "<redacted>\n"
              "Unusable turn config: <redacted>");

    // Free-form log lines with JSON credentials, CLI flags, Unicode paths,
    // and CRLF line endings.
    EXPECT_EQ(sanitizeCrashLogMessageForAnnotation(
                      "WebRTC error for {\"username\": \"alice\", "
                      "\"credential\": \"secret_token\", \"urls\": "
                      "\"turns:turn.example.com:5349\"}\r\n"
                      "Failed to launch -avd SecretAvd -loadvm SecretSnap "
                      "avd_dir=/Users/alice/测试_🚀_é/Pixel.avd\r\n"),
              "WebRTC error for {\"username\": \"<redacted>\", "
              "\"credential\": \"<redacted>\", \"urls\": \"<redacted>\"}\r\n"
              "Failed to launch -avd <redacted> -loadvm <redacted> "
              "avd_dir=<redacted>\r\n");
}

TEST(CrashUploadConsentTagTest, FormatsConsentValuesAndFailsClosedOnUnknown) {
    EXPECT_EQ(formatUploadConsentForAnnotation(CrashConsent::Consent::ALWAYS),
              "always");
    EXPECT_EQ(formatUploadConsentForAnnotation(CrashConsent::Consent::ASK),
              "ask");
    EXPECT_EQ(formatUploadConsentForAnnotation(CrashConsent::Consent::NEVER),
              "never");
    EXPECT_EQ(formatUploadConsentForAnnotation(
                      static_cast<CrashConsent::Consent>(99)),
              "never");
    EXPECT_EQ(formatUploadConsentForAnnotation(
                      static_cast<CrashConsent::Consent>(-1)),
              "never");
}

TEST(CrashUploadConsentTagTest, UpdatesLiveCrashpadAnnotationInPlace) {
    auto* reporter = CrashReporter::get();
    reporter->setUploadConsent(CrashConsent::Consent::NEVER);
    EXPECT_EQ(reporter->getUploadConsent(), "never");

    reporter->setUploadConsent(CrashConsent::Consent::ALWAYS);
    EXPECT_EQ(reporter->getUploadConsent(), "always");

    reporter->setUploadConsent(CrashConsent::Consent::ASK);
    EXPECT_EQ(reporter->getUploadConsent(), "ask");
}

TEST(CrashUploadConsentTagTest, InfersEarlyUploadConsentFromCliAndEnv) {
    using Consent = CrashConsent::Consent;

    EXPECT_EQ(inferEarlyUploadConsent(
                      std::vector<std::string_view>{"emulator", "-avd", "Pix"},
                      /*no_metrics_env=*/false),
              Consent::ASK);
    EXPECT_EQ(inferEarlyUploadConsent(
                      std::vector<std::string_view>{"emulator",
                                                    "-metrics-collection"},
                      /*no_metrics_env=*/true),
              Consent::NEVER);
    EXPECT_EQ(inferEarlyUploadConsent(
                      std::vector<std::string_view>{"emulator",
                                                    "-metrics-collection",
                                                    "-no-metrics"},
                      /*no_metrics_env=*/false),
              Consent::NEVER);
    EXPECT_EQ(inferEarlyUploadConsent(
                      std::vector<std::string_view>{"emulator",
                                                    "--no-metrics"},
                      /*no_metrics_env=*/false),
              Consent::NEVER);
    EXPECT_EQ(inferEarlyUploadConsent(
                      std::vector<std::string_view>{"emulator",
                                                    "-metrics-to-console"},
                      /*no_metrics_env=*/false),
              Consent::NEVER);
    EXPECT_EQ(inferEarlyUploadConsent(
                      std::vector<std::string_view>{
                              "emulator", "-metrics-to-file",
                              "/Users/alice/测试_🚀_é/metrics.json"},
                      /*no_metrics_env=*/false),
              Consent::NEVER);
    EXPECT_EQ(inferEarlyUploadConsent(
                      std::vector<std::string_view>{
                              "emulator", "-metrics-to-file=/tmp/metrics.json"},
                      /*no_metrics_env=*/false),
              Consent::NEVER);
    EXPECT_EQ(inferEarlyUploadConsent(
                      std::vector<std::string_view>{"emulator",
                                                    "-metrics-collection"},
                      /*no_metrics_env=*/false),
              Consent::ALWAYS);

    // Explicit -crash-report-mode overrides metrics flags/env.
    EXPECT_EQ(inferEarlyUploadConsent(
                      std::vector<std::string_view>{"emulator", "-no-metrics",
                                                    "-crash-report-mode",
                                                    "always"},
                      /*no_metrics_env=*/true),
              Consent::ALWAYS);
    EXPECT_EQ(inferEarlyUploadConsent(
                      std::vector<std::string_view>{"emulator",
                                                    "-metrics-collection",
                                                    "--crash-report-mode=never"},
                      /*no_metrics_env=*/false),
              Consent::NEVER);
    EXPECT_EQ(inferEarlyUploadConsent(
                      std::vector<std::string_view>{"emulator",
                                                    "-crash-report-mode",
                                                    "disabled"},
                      /*no_metrics_env=*/false),
              Consent::NEVER);
    EXPECT_EQ(inferEarlyUploadConsent(
                      std::vector<std::string_view>{"emulator", "-no-metrics",
                                                    "-crash-report-mode",
                                                    "ask"},
                      /*no_metrics_env=*/false),
              Consent::ASK);
    EXPECT_EQ(inferEarlyUploadConsent(
                      std::vector<std::string_view>{"emulator", "-no-window",
                                                    "-crash-report-mode",
                                                    "ask"},
                      /*no_metrics_env=*/false),
              Consent::NEVER);
    EXPECT_EQ(inferEarlyUploadConsent(
                      std::vector<std::string_view>{
                              "/sdk/qemu-system-aarch64-headless",
                              "-crash-report-mode", "ask"},
                      /*no_metrics_env=*/false),
              Consent::NEVER);

    // Unknown -crash-report-mode values fall back to metrics consent, a
    // dangling -crash-report-mode does not swallow a following flag, and
    // arguments after -qemu passthrough are ignored.
    EXPECT_EQ(inferEarlyUploadConsent(
                      std::vector<std::string_view>{"emulator", "-no-metrics",
                                                    "-crash-report-mode",
                                                    "invalid_mode"},
                      /*no_metrics_env=*/false),
              Consent::NEVER);
    EXPECT_EQ(inferEarlyUploadConsent(
                      std::vector<std::string_view>{"emulator",
                                                    "-crash-report-mode",
                                                    "-no-metrics"},
                      /*no_metrics_env=*/false),
              Consent::NEVER);
    EXPECT_EQ(inferEarlyUploadConsent(
                      std::vector<std::string_view>{
                              "emulator", "-metrics-collection", "-qemu",
                              "-no-metrics"},
                      /*no_metrics_env=*/false),
              Consent::ALWAYS);

    EXPECT_EQ(inferEarlyUploadConsent(0, nullptr, /*no_metrics_env=*/false),
              Consent::ASK);
    EXPECT_EQ(inferEarlyUploadConsent(0, nullptr, /*no_metrics_env=*/true),
              Consent::NEVER);
    const char* raw_argv[] = {"emulator", nullptr, "-no-metrics"};
    EXPECT_EQ(inferEarlyUploadConsent(3, raw_argv, /*no_metrics_env=*/false),
              Consent::NEVER);
}
