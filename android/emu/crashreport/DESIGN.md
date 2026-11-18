# Crash Reporting Module Design (`android/emu/crashreport`)

`android/emu/crashreport` (`namespace android::crashreport`) provides out-of-process crash capture, hang detection, diagnostic annotations, consent evaluation, and crash report uploading for the Android Emulator (`platform/external/qemu`).

---

## 1. Component Overview

| Component | CMake Target | Primary Files | Responsibility |
| :--- | :--- | :--- | :--- |
| **`CrashSystem`** | `android-emu-crash-initializer` | [`include/android/crashreport/crash-initializer.h`](include/android/crashreport/crash-initializer.h)<br>[`src/android/crashreport/CrashSytemInit.cpp`](src/android/crashreport/CrashSytemInit.cpp) | Starts the bundled `crashpad_handler` process in `crashhandler_init()`, initializes the local `CrashReportDatabase`, attaches startup annotations, and runs consent-gated report processing in `upload_crashes()`. |
| **`CrashReporter`** | `android-emu-crashreport` | [`include/android/crashreport/CrashReporter.h`](include/android/crashreport/CrashReporter.h)<br>[`src/android/crashreport/CrashReporter.cpp`](src/android/crashreport/CrashReporter.cpp) | Manages Crashpad string annotations (`attachData`, `setUploadConsent`, `internal-msg`, `crash-on-exit`), intentional crash dumps (`GenerateDumpAndDie`), and annotation PII sanitizers. |
| **Log Sink & Breadcrumbs** | `android-emu-crashreport` | [`src/android/crashreport/CrashpadLogSink.cpp`](src/android/crashreport/CrashpadLogSink.cpp)<br>[`src/android/crashreport/Breadcrumb.cpp`](src/android/crashreport/Breadcrumb.cpp) | Records `ERROR`/`FATAL` log lines into the circular `ERRLOG` annotation and tracks per-subsystem/per-thread execution breadcrumbs. |
| **`CrashConsent`** | `android-emu-crashreport-consent-{ui,no-ui,always,never}` | [`include/android/crashreport/CrashConsent.h`](include/android/crashreport/CrashConsent.h)<br>[`src/android/crashreport/ui/CrashConsentUi.cpp`](src/android/crashreport/ui/CrashConsentUi.cpp)<br>[`src/android/crashreport/CrashConsentNoUi.cpp`](src/android/crashreport/CrashConsentNoUi.cpp) | Resolves session upload consent (`Consent::ALWAYS`, `Consent::ASK`, or `Consent::NEVER`) for windowed, headless, and test binaries. |
| **`CrashUploader` & `crashreport` CLI** | `android-emu-crashreport-uploader`<br>`crashreport` | [`include/android/crashreport/Uploader.h`](include/android/crashreport/Uploader.h)<br>[`src/android/crashreport/CrashUploader.cpp`](src/android/crashreport/CrashUploader.cpp)<br>[`src/android/crashreport/CrashUploadTool.cpp`](src/android/crashreport/CrashUploadTool.cpp) | Enforces per-minidump `upload_consent` eligibility, builds multipart crash uploads, and provides local CLI listing (`-l`), inspection (`-d`), upload (`-u`), and erasure (`-e`). |
| **`HangDetector`** | `android-emu-crashreport` | [`include/android/crashreport/HangDetector.h`](include/android/crashreport/HangDetector.h)<br>[`src/android/crashreport/HangDetector.cpp`](src/android/crashreport/HangDetector.cpp) | Monitors registered `Looper` threads and stateful predicates from a dedicated watchdog thread, triggering a crash dump when a loop stalls. |

---

## 2. Privacy Architecture: Local Capture vs. Upload Boundary

Crash reporting treats **a minidump leaving the user's machine** as the privacy boundary rather than disabling crash capture on disk:

1. **Full local minidump capture**: `crashhandler_init()` launches `crashpad_handler` on all emulator runs unless crash capture itself is explicitly turned off via `-crash-report-mode disabled` or `ANDROID_EMU_ENABLE_CRASH_REPORTING=NO`. Developers and users who opt out of telemetry sharing (`-no-metrics`, `ANDROID_EMULATOR_NO_METRICS=1`, or `-crash-report-mode never`) still receive local `.dmp` minidumps in `<temp>/emu-crash-<version>.db` (overridable via `ANDROID_EMU_CRASH_REPORTING_DATABASE`) so local crashes can be diagnosed with `crashreport -l` and `crashreport -d <minidump>`.
2. **No local patches in `platform/external/crashpad`**: To keep upstream Crashpad merges clean, emulator-specific consent tagging, PII redaction, and upload filtering live in the emulator crash-reporting layer (`external/qemu/android/emu/crashreport` on `emu-main-dev` and `hardware/generic/goldfish/emulator/crashreport` on `emu-main-next`), never inside `platform/external/crashpad`.

---

## 3. Per-Minidump `upload_consent` Tagging & Cross-Session Gating

Because multiple emulator launches on the same host share `<temp>/emu-crash-<version>.db`, session-level upload checks alone cannot distinguish a minidump captured during an earlier `-no-metrics` run from one captured during an opted-in run. Every minidump therefore carries its own consent tag:

- **Annotation key and values**: `upload_consent` (`kUploadConsentAnnotationName`), introduced for `emu-main-dev` in `ag/43847252` with canonical values `"always"`, `"ask"`, or `"never"` (aligned with `emulator/crashreport` on `emu-main-next`).
- **Two-stage capture lifecycle**:
  1. **Early startup (`crashhandler_init()`)**: Called near the start of `main()` before full option parsing, metrics consent, or Qt UI initialization. `inferEarlyUploadConsent()` inspects `argv` and `ANDROID_EMULATOR_NO_METRICS` and calls `CrashReporter::setUploadConsent()` immediately so even early-startup crashes record `"never"` under `-no-metrics`, `ANDROID_EMULATOR_NO_METRICS`, `-metrics-to-console`, `-metrics-to-file`, or `-crash-report-mode never` (and `"always"` under `-crash-report-mode always` or `-metrics-collection`).
  2. **Post-initialization (`upload_crashes()` -> `CrashSystem::uploadEntries()`)**: Runs once CLI options, metrics consent, and UI settings are initialized. `CrashSystem::uploadEntries()` queries `mConsentProvider->consentRequired()` and updates the live `upload_consent` Crashpad annotation in place via `CrashReporter::setUploadConsent()` (clearing the annotation size with release fences around buffer writes so an out-of-process `crashpad_handler` never observes torn bytes).
- **Emulator-side upload gating (`ag/43847252`)**:
  - Before prompting or uploading any pending or completed report, `CrashSystem::uploadEntries()`, `ProcessPendingReport()`, `UploadReport()`, and `crashreport -u` (`CrashUploadTool.cpp`) call `IsMinidumpFileUploadDisallowed()` / `IsMinidumpUploadDisallowed()`, allowlisting only `"always"` and `"ask"` when `upload_consent` is present.
  - Any minidump whose `upload_consent` annotation is `"never"` (or an unrecognized value) is skipped by emulator-side uploaders, even if a subsequent emulator launch runs with `Consent::ALWAYS`, and remains on disk for local inspection until erased with `crashreport -e`.
  - Legacy minidumps captured before `upload_consent` existed omit the key and continue to follow the active session's `CrashConsent` provider.
- **Current upload-path limits on `emu-main-dev`**:
  - **Windowed consent replacement (`CrashConsentUi.cpp`)**: Prior to `ag/43205921`, `CrashConsentProvider::consentRequired()` ignores `-no-metrics`, `-metrics-to-console`, and `-metrics-to-file` and returns the saved `CRASHREPORT_PREFERENCE` (`Consent::ASK` by default), replacing the startup `"never"` tag during `upload_crashes()` unless `-crash-report-mode never` is passed. Headless launches (`CrashConsentNoUi.cpp`) check `metrics_collection` and preserve `"never"`.
  - **`crashpad_handler` autonomous upload thread**: Because `CrashSystem::initialize()` passes a non-empty `CrashURL` to `StartHandler()`, upstream `crashpad_handler` runs `CrashReportUploadThread` and attempts crash-time uploads without checking `upload_consent` whenever the shared DB's `uploads_enabled` setting is `true` (enabled during `Consent::ALWAYS` runs, `processReport()`, or `crashreport -u`, until reset by a later `initialize()` / `InitializeCrashDatabase()`) or `RequestUpload` is triggered.

---

## 4. PII Redaction & Upload Filtering

### 4.1 Sanitized Emulator Annotations (`emu-main-dev`)

| Annotation(s) | Sanitizer | Redacted Content | Preserved Diagnostic Signal |
| :--- | :--- | :--- | :--- |
| `command_line` | `sanitizeCommandLineForCrashAnnotation()` | Executable directory prefix, AVD names (`-avd`, `@<name>`), custom snapshot names (`-snapshot`, `-loadvm`, `-savevm`, `-check-snapshot-loadable`), TLS/TURN/API keys and credentials, user/session/device IDs (`metrics_user_id`, `-id`, `-serialno`, MAC addresses), host paths, and `-qemu` passthrough arguments. | Binary basename and non-sensitive feature, GPU, memory, and mode flags. |
| `environment_vars` | `sanitizeEnvironmentVariableForCrashAnnotation()` | Host paths and values for sensitive keys (`*_HOME`, `*_DATABASE`, `*_DIR`, `*_PATH`, `*_FILE`, `*_KEY`, `*TOKEN*`, `*SECRET*`, `*PROXY*`); non-`ANDROID_EMU*` / non-`GFXSTREAM_*` variables are excluded entirely. | Non-path `ANDROID_EMU*` and `GFXSTREAM_*` configuration toggles. |
| `vulkan.ICD` | `sanitizeVulkanIcdForCrashAnnotation()` | Custom host filesystem ICD JSON paths. | Built-in ICD identifiers (such as `lavapipe` and `kosmickrisp`). |
| `ERRLOG`, `internal-msg`, `crash-on-exit` | `sanitizeCrashLogMessageForAnnotation()` | POSIX, Windows, and `~/` filesystem paths (including quoted paths with spaces), custom snapshot and AVD names, and `-turncfg` credentials/JSON output. | Source file basenames (`Snapshot.cpp:949`), error codes, and GPU/emulation state logs. |

### 4.2 Upload-Time Minidump & Module Annotation Considerations (`emu-main-dev` vs. `emu-main-next`)

- **macOS `list_annotations` (`__DATA,__crash_info`)**: When the launcher sets `DYLD_LIBRARY_PATH` on macOS, `/usr/lib/dyld` records `dyld config: DYLD_LIBRARY_PATH=<host_path>` in its Mach-O `__DATA,__crash_info` section, which Crashpad's `MachOImageAnnotationsReader` stores in `ModuleSnapshot::AnnotationsVector()` and `BreakpadHTTPFormParametersFromMinidump()` extracts into `parameters["list_annotations"]`.
- **`emu-main-next` (`hardware/generic/goldfish/emulator/crashreport`)**: Collects unredacted runtime breadcrumbs and minidumps locally with zero logging overhead, performs full upload-time minidump and multipart form-parameter scrubbing in `goldfish` (toggleable in CI via `ANDROID_EMU_SCRUB_CRASH_PII=0`), and highlights upload-filtered spans when inspecting local dumps with the `crashreport` CLI.
