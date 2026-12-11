// Copyright 2014 The Android Open Source Project
//
// This software is licensed under the terms of the GNU General Public
// License version 2, as published by the Free Software Foundation, and
// may be copied, distributed, and modified under those terms.
//
// This program is distributed in the hope that it will be useful,
// but WITHOUT ANY WARRANTY; without even the implied warranty of
// MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
// GNU General Public License for more details.

#include "android/avd/util.h"
#include "android/avd/info.h"
#include "android/avd/avd-info.h"
#include "host-common/hw-config-helper.h"
#include "android/utils/file_data.h"
#include "android/utils/path.h"
#include "android/utils/system.h"
#include "aemu/base/ArraySize.h"
#include "aemu/base/files/PathUtils.h"
#include "aemu/base/memory/ScopedPtr.h"
#include "android/base/testing/TestSystem.h"

#include <gtest/gtest.h>
#include <fstream>
#include <initializer_list>
#include <iostream>
#include <memory>
#include "android/base/testing/TestTempDir.h"

using android::base::pj;
using android::base::ScopedCPtr;
using android::base::TestSystem;
using android::base::TestTempDir;

static void writeToFile(std::string path, std::string text) {
    std::ofstream iniFile(path, std::ios::trunc);
    iniFile << text;
    iniFile.close();
}

TEST(AvdUtil, path_getAvdSystemPath) {
    TestSystem sys("/home", 64, "/");
    TestTempDir* tmp = sys.getTempRoot();
    tmp->makeSubDir("android_home");
    tmp->makeSubDir(pj("android_home", "sysimg"));
    tmp->makeSubDir(pj("android_home", "avd"));
    tmp->makeSubDir("nothome");

    std::string sdkRoot =
        pj(tmp->pathString(), "android_home");
    std::string avdConfig =
        pj({sdkRoot, "avd", "config.ini"});
    sys.envSet("ANDROID_AVD_HOME", sdkRoot);

    // Create an in file for the @q avd.
    writeToFile(pj(sdkRoot, "q.ini"),
                "path=" +
                    pj(sdkRoot, "avd"));

    // A relative path should be resolved from ANRDOID_AVD_HOME
    writeToFile(avdConfig, "image.sysdir.1=sysimg");

    ScopedCPtr<char> path(path_getAvdSystemPath("q", sdkRoot.c_str(), false));

    auto sysimgPath = pj(sdkRoot, "sysimg");
    EXPECT_STREQ(sysimgPath.c_str(), path.get());

    // An absolute path should be usuable as well
    writeToFile(avdConfig,
                "image.sysdir.1=" +
                pj(
                    tmp->pathString(),
                    "nothome"));

    path.reset(path_getAvdSystemPath("q", sdkRoot.c_str(), false));

    auto notHomePath = pj(tmp->pathString(), "nothome");
    EXPECT_STREQ(notHomePath.c_str(), path.get());

    std::string noBufferOverflow(MAX_PATH * 2, 'Z');
    writeToFile(avdConfig, "image.sysdir.1=" + noBufferOverflow);

    path.reset(path_getAvdSystemPath("q", sdkRoot.c_str(), false));

    EXPECT_EQ(nullptr, path.get());
}

TEST(AvdUtil, emulator_getBackendSuffix) {
  EXPECT_STREQ("arm", emulator_getBackendSuffix("arm"));
  EXPECT_STREQ("x86", emulator_getBackendSuffix("x86"));
  EXPECT_STREQ("x86", emulator_getBackendSuffix("x86_64"));
  EXPECT_STREQ("arm64", emulator_getBackendSuffix("arm64"));

  EXPECT_FALSE(emulator_getBackendSuffix(NULL));
  EXPECT_FALSE(emulator_getBackendSuffix("dummy"));
}

TEST(AvdUtil, propertyFile_getInt) {
  FileData fd;

  const char* testFile =
    "nineteen=19\n"
    "int_min=-2147483648\n"
    "int_max=2147483647\n"
    "invalid=2147483648\n"
    "invalid2=-2147483649\n"
    "invalid3=bar\n"
    "empty=\n";

  EXPECT_EQ(0,fileData_initFromMemory(&fd, testFile, strlen(testFile)));

  const int kDefault = 1138;
  SearchResult kSearchResultGarbage = (SearchResult)0xdeadbeef;
  SearchResult searchResult = kSearchResultGarbage;

  EXPECT_EQ(kDefault,propertyFile_getInt(&fd, "invalid", kDefault, &searchResult));
  EXPECT_EQ(RESULT_INVALID,searchResult);

  searchResult = kSearchResultGarbage;
  EXPECT_EQ(kDefault,propertyFile_getInt(&fd, "invalid2", kDefault, &searchResult));
  EXPECT_EQ(RESULT_INVALID,searchResult);

  searchResult = kSearchResultGarbage;
  EXPECT_EQ(kDefault,propertyFile_getInt(&fd, "invalid3", kDefault, &searchResult));
  EXPECT_EQ(RESULT_INVALID,searchResult);

  searchResult = kSearchResultGarbage;
  EXPECT_EQ(kDefault,propertyFile_getInt(&fd, "bar", kDefault, &searchResult));
  EXPECT_EQ(RESULT_NOT_FOUND,searchResult);

  searchResult = kSearchResultGarbage;
  EXPECT_EQ(kDefault,propertyFile_getInt(&fd, "empty", kDefault, &searchResult));
  EXPECT_EQ(RESULT_INVALID,searchResult);

  searchResult = kSearchResultGarbage;
  EXPECT_EQ(19,propertyFile_getInt(&fd, "nineteen", kDefault, &searchResult));
  EXPECT_EQ(RESULT_FOUND,searchResult);

  // check that null "searchResult" parameter is supported
  EXPECT_EQ(kDefault,propertyFile_getInt(&fd, "bar", kDefault, NULL));
  EXPECT_EQ(kDefault,propertyFile_getInt(&fd, "invalid", kDefault, NULL));
  EXPECT_EQ(19,propertyFile_getInt(&fd, "nineteen", kDefault, NULL));
}

TEST(AvdUtil, propertyFile_getApiLevel) {
  FileData fd;

  const char* emptyFile =
    "\n";

  const char* testFile19 =
    "ro.build.version.sdk=19\n";

  const char* testFileBogus =
    "ro.build.version.sdk=bogus\n";

  EXPECT_EQ(0,fileData_initFromMemory(&fd, emptyFile, strlen(emptyFile)));
  EXPECT_EQ(10000,propertyFile_getApiLevel(&fd));

  EXPECT_EQ(0,fileData_initFromMemory(&fd, testFile19, strlen(testFile19)));
  EXPECT_EQ(19,propertyFile_getApiLevel(&fd));

  EXPECT_EQ(0,fileData_initFromMemory(&fd, testFileBogus, strlen(testFileBogus)));
  EXPECT_EQ(3, propertyFile_getApiLevel(&fd));

  // With minor versions.
  const char* testFile36_0 = "ro.build.version.sdk_full=36.0\n";
  const char* testFile37_2 = "ro.build.version.sdk_full=37.2\n";
  const char* testFileSystem37_2 = "ro.system.build.version.sdk_full=37.2\n";

  EXPECT_EQ(0,fileData_initFromMemory(&fd, testFile36_0, strlen(testFile36_0)));
  EXPECT_EQ(36,propertyFile_getApiLevel(&fd));
  EXPECT_EQ(0,propertyFile_getApiLevelMinor(&fd));

  EXPECT_EQ(0,
            fileData_initFromMemory(&fd, testFile37_2, strlen(testFile37_2)));
  EXPECT_EQ(37, propertyFile_getApiLevel(&fd));
  EXPECT_EQ(2, propertyFile_getApiLevelMinor(&fd));

  EXPECT_EQ(0, fileData_initFromMemory(&fd, testFileSystem37_2,
                                       strlen(testFileSystem37_2)));
  EXPECT_EQ(37, propertyFile_getApiLevel(&fd));
  EXPECT_EQ(2, propertyFile_getApiLevelMinor(&fd));
}

TEST(AvdUtil, propertyFile_findProductName) {
  FileData fd;

  const char* testFileGoogle =
    "ro.product.name=sdk_google_x86-eng\n";

  const char* testFileGoogle2 =
      "ro.product.name=google_sdk_x86-eng\n";

  const char* testFilePhone =
    "ro.product.name=abc_phone_x86-eng\n";

  const char* testFileAndroidAuto =
      "ro.product.name=car_emu_x86_64-userdebug\n";

  const char* testFileRandom =
      "ro.product.name=bat_land-userdebug\n";

  EXPECT_EQ(0, fileData_initFromMemory(&fd, testFileGoogle, strlen(testFileGoogle)));
  const char *google_names[] = {"sdk_google", "google_sdk"};
  EXPECT_TRUE(propertyFile_findProductName(&fd, google_names, ARRAY_SIZE(google_names), false));

  EXPECT_EQ(0, fileData_initFromMemory(&fd, testFileGoogle2, strlen(testFileGoogle2)));
  EXPECT_TRUE(propertyFile_findProductName(&fd, google_names, ARRAY_SIZE(google_names), false));

  EXPECT_EQ(0, fileData_initFromMemory(&fd, testFilePhone, strlen(testFilePhone)));
  const char *phone_names[] = {"phone"};
  EXPECT_TRUE(propertyFile_findProductName(&fd, phone_names, ARRAY_SIZE(phone_names), false));

  EXPECT_EQ(0, fileData_initFromMemory(&fd, testFileAndroidAuto, strlen(testFileAndroidAuto)));
  const char *car_names[] = {"car_emu"};
  EXPECT_TRUE(propertyFile_findProductName(&fd, car_names, ARRAY_SIZE(car_names), true));

  EXPECT_EQ(0, fileData_initFromMemory(&fd, testFileRandom, strlen(testFileRandom)));
  EXPECT_FALSE(propertyFile_findProductName(&fd, google_names, ARRAY_SIZE(google_names), false));
  EXPECT_FALSE(propertyFile_findProductName(&fd, phone_names, ARRAY_SIZE(phone_names), false));
  EXPECT_FALSE(propertyFile_findProductName(&fd, car_names, ARRAY_SIZE(car_names), true));
}

#include "android/avd/info.h"

TEST(AvdInfoTest, api_level_parsing) {
    TestSystem sys("/home", 64, "/");
    TestTempDir* tmp = sys.getTempRoot();
    tmp->makeSubDir("android_home");
    tmp->makeSubDir(pj("android_home", "avd"));
    tmp->makeSubDir(pj("android_home", "platform-tools"));
    tmp->makeSubDir(pj("android_home", "platforms"));
    tmp->makeSubDir(pj("android_home", "tools"));

    std::string sdkRoot = pj(tmp->pathString(), "android_home");
    sys.envSet("ANDROID_AVD_HOME", sdkRoot);
    sys.setLauncherDirectory(".");
    sys.setCurrentDirectory(pj(sdkRoot, "tools"));

    // Helper to create a mock AVD config
    auto create_mock_avd = [&](const std::string& name, const std::string& target) {
        std::string iniPath = pj(sdkRoot, name + ".ini");
        std::string avdDir = pj({sdkRoot, "avd", name + ".avd"});
        tmp->makeSubDir(pj({"android_home", "avd", name + ".avd"}));

        writeToFile(iniPath,
                    "path=" + avdDir + "\n"
                    "target=" + target + "\n");

        // config.ini inside the avd dir
        writeToFile(pj(avdDir, "config.ini"),
                    "target=" + target + "\n"
                    "image.sysdir.1=dummy\n");
    };

    char fullNameBuf[128];

    // Test case 1: Decimal version 36.1
    create_mock_avd("avd_36_1", "android-36.1");
    AvdInfo* info_36_1 = avdInfo_new("avd_36_1", NULL, "dummy_sysdir");
    ASSERT_NE(nullptr, info_36_1);
    EXPECT_EQ(36, avdInfo_getApiLevel(info_36_1));
    EXPECT_EQ(1, avdInfo_getApiLevelMinor(info_36_1));
    EXPECT_STREQ("36.1", avdInfo_getApiLevelStr(info_36_1));
    avdInfo_getFullApiNameFromAvd(info_36_1, fullNameBuf, sizeof(fullNameBuf));
    EXPECT_STREQ("16 (B) - API 36.1", fullNameBuf);
    avdInfo_free(info_36_1);

    // Test case 2: Decimal version 37.0
    create_mock_avd("avd_37_0", "android-37.0");
    AvdInfo* info_37_0 = avdInfo_new("avd_37_0", NULL, "dummy_sysdir");
    ASSERT_NE(nullptr, info_37_0);
    EXPECT_EQ(37, avdInfo_getApiLevel(info_37_0));
    EXPECT_EQ(0, avdInfo_getApiLevelMinor(info_37_0));
    EXPECT_STREQ("37.0", avdInfo_getApiLevelStr(info_37_0));
    avdInfo_getFullApiNameFromAvd(info_37_0, fullNameBuf, sizeof(fullNameBuf));
    EXPECT_STREQ("17 (C) - API 37.0", fullNameBuf);
    avdInfo_free(info_37_0);

    // Test case 3: Decimal version 37.1
    create_mock_avd("avd_37_1", "android-37.1");
    AvdInfo* info_37_1 = avdInfo_new("avd_37_1", NULL, "dummy_sysdir");
    ASSERT_NE(nullptr, info_37_1);
    EXPECT_EQ(37, avdInfo_getApiLevel(info_37_1));
    EXPECT_EQ(1, avdInfo_getApiLevelMinor(info_37_1));
    EXPECT_STREQ("37.1", avdInfo_getApiLevelStr(info_37_1));
    avdInfo_getFullApiNameFromAvd(info_37_1, fullNameBuf, sizeof(fullNameBuf));
    EXPECT_STREQ("17 (C) - API 37.1", fullNameBuf);
    avdInfo_free(info_37_1);

    // Test case 3b: Decimal version with beta suffix 37.2-beta1
    create_mock_avd("avd_37_2_beta1", "android-37.2-beta1");
    AvdInfo* info_37_2_beta1 = avdInfo_new("avd_37_2_beta1", NULL, "dummy_sysdir");
    ASSERT_NE(nullptr, info_37_2_beta1);
    EXPECT_EQ(37, avdInfo_getApiLevel(info_37_2_beta1));
    EXPECT_EQ(2, avdInfo_getApiLevelMinor(info_37_2_beta1));
    EXPECT_STREQ("37.2-beta1", avdInfo_getApiLevelStr(info_37_2_beta1));
    avdInfo_getFullApiNameFromAvd(info_37_2_beta1, fullNameBuf, sizeof(fullNameBuf));
    EXPECT_STREQ("17 (C) - API 37.2-beta1", fullNameBuf);
    avdInfo_free(info_37_2_beta1);

    // Test case 4: Preview dessert Baklava (API 36)
    create_mock_avd("avd_baklava", "android-Baklava");
    AvdInfo* info_baklava = avdInfo_new("avd_baklava", NULL, "dummy_sysdir");
    ASSERT_NE(nullptr, info_baklava);
    EXPECT_EQ(36, avdInfo_getApiLevel(info_baklava));
    EXPECT_EQ(0, avdInfo_getApiLevelMinor(info_baklava));
    EXPECT_STREQ("Baklava", avdInfo_getApiLevelStr(info_baklava));
    avdInfo_getFullApiNameFromAvd(info_baklava, fullNameBuf, sizeof(fullNameBuf));
    EXPECT_STREQ("16 (B) - API Baklava", fullNameBuf);
    avdInfo_free(info_baklava);

    // Test case 5: Preview dessert CinnamonBun (API 37)
    create_mock_avd("avd_cinnamon", "android-CinnamonBun");
    AvdInfo* info_cinnamon = avdInfo_new("avd_cinnamon", NULL, "dummy_sysdir");
    ASSERT_NE(nullptr, info_cinnamon);
    EXPECT_EQ(37, avdInfo_getApiLevel(info_cinnamon));
    EXPECT_EQ(0, avdInfo_getApiLevelMinor(info_cinnamon));
    EXPECT_STREQ("CinnamonBun", avdInfo_getApiLevelStr(info_cinnamon));
    avdInfo_getFullApiNameFromAvd(info_cinnamon, fullNameBuf, sizeof(fullNameBuf));
    EXPECT_STREQ("17 (C) - API CinnamonBun", fullNameBuf);
    avdInfo_free(info_cinnamon);

    // Test case 6: Standard integer 35
    create_mock_avd("avd_35", "android-35");
    AvdInfo* info_35 = avdInfo_new("avd_35", NULL, "dummy_sysdir");
    ASSERT_NE(nullptr, info_35);
    EXPECT_EQ(35, avdInfo_getApiLevel(info_35));
    EXPECT_EQ(0, avdInfo_getApiLevelMinor(info_35));
    EXPECT_STREQ("35", avdInfo_getApiLevelStr(info_35));
    avdInfo_getFullApiNameFromAvd(info_35, fullNameBuf, sizeof(fullNameBuf));
    EXPECT_STREQ("15.0 (V) - API 35", fullNameBuf);
    avdInfo_free(info_35);

    // Test case 7: NULL AvdInfo
    avdInfo_getFullApiNameFromAvd(nullptr, fullNameBuf, sizeof(fullNameBuf));
    EXPECT_STREQ("Unknown API version", fullNameBuf);
}

TEST(AvdUtil, path_getBuildVendorProp) {
    TestSystem sys("/home", 64, "/");
    TestTempDir* tmp = sys.getTempRoot();
    tmp->makeSubDir("out");
    std::string outDir = pj(tmp->pathString(), "out");

    // Initially vendor/build.prop does not exist
    EXPECT_EQ(nullptr, path_getBuildVendorProp(outDir.c_str()));

    // Create vendor/build.prop
    tmp->makeSubDir(pj("out", "vendor"));
    std::string vendorBuildProp = pj({outDir, "vendor", "build.prop"});
    writeToFile(vendorBuildProp, "ro.vendor.uwb.dev=/dev/uwb0\n");

    ScopedCPtr<char> propPath(path_getBuildVendorProp(outDir.c_str()));
    ASSERT_NE(nullptr, propPath.get());
    EXPECT_STREQ(vendorBuildProp.c_str(), propPath.get());
}

TEST(AvdInfoTest, build_and_vendor_properties_merged) {
    TestSystem sys("/home", 64, "/");
    TestTempDir* tmp = sys.getTempRoot();
    tmp->makeSubDir("out");
    tmp->makeSubDir(pj("out", "system"));
    tmp->makeSubDir(pj("out", "vendor"));
    std::string outDir = pj(tmp->pathString(), "out");

    writeToFile(pj({outDir, "system", "build.prop"}),
                "ro.product.cpu.abi=x86_64\n"
                "ro.build.version.sdk=34\n");
    writeToFile(pj({outDir, "vendor", "build.prop"}),
                "ro.vendor.uwb.dev=/dev/uwb0\n");

    AvdInfo* avd = avdInfo_newForAndroidBuild(tmp->pathString().c_str(), outDir.c_str(), nullptr, nullptr);
    ASSERT_NE(nullptr, avd);

    ScopedCPtr<char> arch(avdInfo_getTargetCpuArch(avd));
    EXPECT_STREQ("x86_64", arch.get());
    EXPECT_EQ(34, avdInfo_getApiLevel(avd));

    ScopedCPtr<char> uwbDev(avdInfo_getVendorBuildPropertyString(avd, "ro.vendor.uwb.dev"));
    ASSERT_NE(nullptr, uwbDev.get());
    EXPECT_STREQ("/dev/uwb0", uwbDev.get());

    const FileData* vendorProps = avdInfo_getVendorBuildProperties(avd);
    ASSERT_NE(nullptr, vendorProps);
    EXPECT_FALSE(fileData_isEmpty(vendorProps));

    avdInfo_free(avd);
}

TEST(AvdInfoTest, qemu_version_file_with_unicode_path) {
    TestSystem sys("/home", 64, "/");
    TestTempDir* tmp = sys.getTempRoot();
    ASSERT_TRUE(tmp->makeSubDir("avd_t\xC3\xABst_\xC3\xBCnicode"));
    std::string unicodeAvdDir = pj(tmp->pathString(), "avd_t\xC3\xABst_\xC3\xBCnicode");

    AvdInfo* info = avdInfo_new_for_testing(AVD_OTHER);
    ASSERT_NE(nullptr, info);
    info->contentPath = ASTRDUP(unicodeAvdDir.c_str());

    // Initially, no version file exists
    EXPECT_EQ(0, avdInfo_getLastRunQemuVersion(info));

    // Write version 2 into qemu-version.txt
    avdInfo_setLastRunQemuVersion(info, 2);

    // Verify it can be read back
    EXPECT_EQ(2, avdInfo_getLastRunQemuVersion(info));

    avdInfo_free(info);
}

TEST(AvdInfoTest, getDataImagePath_falls_back_to_qemu_next_userdata_with_qcow2) {
    TestSystem sys("/home", 64, "/");
    TestTempDir* tmp = sys.getTempRoot();
    ASSERT_TRUE(tmp->makeSubDir("avd_userdata"));
    std::string avdDir = pj(tmp->pathString(), "avd_userdata");

    AvdInfo* info = avdInfo_new_for_testing(AVD_PHONE);
    ASSERT_NE(nullptr, info);
    info->contentPath = ASTRDUP(avdDir.c_str());

    // No userdata files at all.
    EXPECT_EQ(nullptr, avdInfo_getDataImagePath(info));

    // Only userdata.img (e.g. untouched Studio init image) -> ignore.
    std::string userdataImg = pj(avdDir, "userdata.img");
    writeToFile(userdataImg, "ext4");
    EXPECT_EQ(nullptr, avdInfo_getDataImagePath(info));

    // Only userdata.img.qcow2 without backing userdata.img -> ignore.
    std::string userdataQcow2 = pj(avdDir, "userdata.img.qcow2");
    ASSERT_EQ(0, path_delete_file(userdataImg.c_str()));
    writeToFile(userdataQcow2, "qcow2");
    EXPECT_EQ(nullptr, avdInfo_getDataImagePath(info));

    // Both userdata.img and userdata.img.qcow2 -> reuse userdata.img.
    writeToFile(userdataImg, "ext4");
    ScopedCPtr<char> fallbackPath(avdInfo_getDataImagePath(info));
    ASSERT_NE(nullptr, fallbackPath.get());
    EXPECT_STREQ(userdataImg.c_str(), fallbackPath.get());

    // Never fall back to userdata.img in Android build directory mode.
    info->inAndroidBuild = 1;
    EXPECT_EQ(nullptr, avdInfo_getDataImagePath(info));
    info->inAndroidBuild = 0;

    // Prefer userdata-qemu.img when present.
    std::string userdataQemuImg = pj(avdDir, "userdata-qemu.img");
    writeToFile(userdataQemuImg, "ext4");
    ScopedCPtr<char> preferredPath(avdInfo_getDataImagePath(info));
    ASSERT_NE(nullptr, preferredPath.get());
    EXPECT_STREQ(userdataQemuImg.c_str(), preferredPath.get());

    avdInfo_free(info);
}

TEST(AvdInfoTest, deleteSnapshotState_removes_snapshots_dir_and_vmstate_qcow2) {
    TestSystem sys("/home", 64, "/");
    TestTempDir* tmp = sys.getTempRoot();
    ASSERT_TRUE(tmp->makeSubDir("avd_snap"));
    std::string avdDir = pj(tmp->pathString(), "avd_snap");

    EXPECT_FALSE(avdInfo_deleteSnapshotState(nullptr));

    AvdInfo* emptyInfo = avdInfo_new_for_testing(AVD_PHONE);
    ASSERT_NE(nullptr, emptyInfo);
    EXPECT_FALSE(avdInfo_deleteSnapshotState(emptyInfo));
    emptyInfo->contentPath = ASTRDUP("");
    EXPECT_FALSE(avdInfo_deleteSnapshotState(emptyInfo));
    avdInfo_free(emptyInfo);

    AvdInfo* info = avdInfo_new_for_testing(AVD_PHONE);
    ASSERT_NE(nullptr, info);
    info->contentPath = ASTRDUP(avdDir.c_str());

    // Succeeds as a no-op when no snapshot artifacts exist.
    EXPECT_TRUE(avdInfo_deleteSnapshotState(info));

    // Populate qemu-next snapshot artifacts plus unrelated AVD state.
    std::string relSnap = pj("avd_snap", "snapshots");
    std::string relDefault = pj(relSnap, "default_boot");
    std::string relRenderer = pj(relDefault, "renderer");
    std::string relGfxstream = pj(relRenderer, "gfxstream");
    ASSERT_TRUE(tmp->makeSubDir(relSnap));
    ASSERT_TRUE(tmp->makeSubDir(relDefault));
    ASSERT_TRUE(tmp->makeSubDir(relRenderer));
    ASSERT_TRUE(tmp->makeSubDir(relGfxstream));
    std::string snapDir = pj(avdDir, "snapshots");
    std::string defaultBootDir = pj(snapDir, "default_boot");
    std::string rendererDir = pj(pj(defaultBootDir, "renderer"), "gfxstream");
    writeToFile(pj(defaultBootDir, "version.txt"), "475152");
    writeToFile(pj(defaultBootDir, "snapshot.pb"), "pb");
    writeToFile(pj(rendererDir, "gfxstream_renderer.bin"), "bin");
    std::string snapshotsQcow2 = pj(avdDir, "snapshots.qcow2");
    writeToFile(snapshotsQcow2, "vmstate");

    std::string configIni = pj(avdDir, "config.ini");
    std::string userdataImg = pj(avdDir, "userdata.img");
    std::string userdataQcow2 = pj(avdDir, "userdata.img.qcow2");
    std::string qemuVersion = pj(avdDir, "qemu-version.txt");
    writeToFile(configIni, "AvdId=test\n");
    writeToFile(userdataImg, "ext4");
    writeToFile(userdataQcow2, "qcow2");
    writeToFile(qemuVersion, "10");

    EXPECT_TRUE(avdInfo_deleteSnapshotState(info));
    EXPECT_FALSE(path_exists(snapDir.c_str()));
    EXPECT_FALSE(path_exists(snapshotsQcow2.c_str()));
    EXPECT_TRUE(path_exists(configIni.c_str()));
    EXPECT_TRUE(path_exists(userdataImg.c_str()));
    EXPECT_TRUE(path_exists(userdataQcow2.c_str()));
    EXPECT_TRUE(path_exists(qemuVersion.c_str()));

    avdInfo_free(info);
}

TEST(AvdInfoTest, qemu_next_userdata_and_snapshot_cleanup_with_unicode_path) {
    TestSystem sys("/home", 64, "/");
    TestTempDir* tmp = sys.getTempRoot();
    const std::string relAvd = "avd_t\xC3\xABst_\xE4\xB8\xAD\xE6\x96\x87_\xF0\x9F\x9A\x80";
    ASSERT_TRUE(tmp->makeSubDir(relAvd));
    const std::string avdDir = pj(tmp->pathString(), relAvd);

    AvdInfo* info = avdInfo_new_for_testing(AVD_PHONE);
    ASSERT_NE(nullptr, info);
    info->contentPath = ASTRDUP(avdDir.c_str());

    // Use UTF-8-safe path_empty_file() so multibyte/non-BMP paths work on Windows.
    const std::string userdataImg = pj(avdDir, "userdata.img");
    const std::string userdataQcow2 = pj(avdDir, "userdata.img.qcow2");
    ASSERT_EQ(0, path_empty_file(userdataImg.c_str()));
    EXPECT_EQ(nullptr, avdInfo_getDataImagePath(info));
    ASSERT_EQ(0, path_empty_file(userdataQcow2.c_str()));
    ScopedCPtr<char> fallbackPath(avdInfo_getDataImagePath(info));
    ASSERT_NE(nullptr, fallbackPath.get());
    EXPECT_STREQ(userdataImg.c_str(), fallbackPath.get());

    const std::string relSnap = pj(relAvd, "snapshots");
    const std::string relDefault = pj(relSnap, "default_boot");
    ASSERT_TRUE(tmp->makeSubDir(relSnap));
    ASSERT_TRUE(tmp->makeSubDir(relDefault));
    const std::string snapDir = pj(avdDir, "snapshots");
    const std::string versionTxt = pj(pj(snapDir, "default_boot"), "version.txt");
    const std::string snapshotsQcow2 = pj(avdDir, "snapshots.qcow2");
    ASSERT_EQ(0, path_empty_file(versionTxt.c_str()));
    ASSERT_EQ(0, path_empty_file(snapshotsQcow2.c_str()));
    avdInfo_setLastRunQemuVersion(info, 10);

    EXPECT_TRUE(avdInfo_deleteSnapshotState(info));
    EXPECT_FALSE(path_exists(snapDir.c_str()));
    EXPECT_FALSE(path_exists(snapshotsQcow2.c_str()));
    EXPECT_TRUE(path_exists(userdataImg.c_str()));
    EXPECT_TRUE(path_exists(userdataQcow2.c_str()));
    EXPECT_EQ(10, avdInfo_getLastRunQemuVersion(info));

    avdInfo_free(info);
}

TEST(AvdInfoTest, displayless_ignores_lcd_dimensions) {
    AvdInfo* info = avdInfo_new_for_testing(AVD_OTHER);
    ASSERT_NE(nullptr, info);
    info->contentPath = ASTRDUP("/dummy/path");
    info->configIni = iniFile_newEmpty("config.ini");
    iniFile_setBoolean(info->configIni, "hw.displayless", true);
    iniFile_setInteger(info->configIni, "hw.lcd.width", 500);
    iniFile_setInteger(info->configIni, "hw.lcd.height", 340);

    char* skinName = nullptr;
    char* skinDir = nullptr;
    avdInfo_getSkinInfo(info, &skinName, &skinDir);

    EXPECT_STREQ("0x0", skinName);
    EXPECT_EQ(nullptr, skinDir);

    AndroidHwConfig defaultHw = {0};
    androidHwConfig_init(&defaultHw, 0);

    AndroidHwConfig hw = {0};
    EXPECT_EQ(0, avdInfo_initHwConfig(info, &hw, true));
    EXPECT_TRUE(hw.hw_displayless);
    EXPECT_EQ(defaultHw.hw_lcd_width, hw.hw_lcd_width);
    EXPECT_EQ(defaultHw.hw_lcd_height, hw.hw_lcd_height);
    EXPECT_EQ(defaultHw.hw_lcd_depth, hw.hw_lcd_depth);

    androidHwConfig_done(&defaultHw);
    androidHwConfig_done(&hw);
    AFREE(skinName);
    AFREE(skinDir);
    avdInfo_free(info);
}

TEST(AvdInfoTest, zero_display_fallback_skin_info) {
    AvdInfo* info = avdInfo_new_for_testing(AVD_OTHER);
    ASSERT_NE(nullptr, info);
    info->contentPath = ASTRDUP("/dummy/path");
    info->configIni = iniFile_newEmpty("config.ini");
    iniFile_setInteger(info->configIni, "hw.lcd.width", 0);
    iniFile_setInteger(info->configIni, "hw.lcd.height", 0);

    char* skinName = nullptr;
    char* skinDir = nullptr;
    avdInfo_getSkinInfo(info, &skinName, &skinDir);

    EXPECT_STREQ("HVGA", skinName);
    EXPECT_EQ(nullptr, skinDir);

    AFREE(skinName);
    AFREE(skinDir);
    avdInfo_free(info);
}

TEST(AvdInfoTest, nonzero_display_skin_info) {
    AvdInfo* info = avdInfo_new_for_testing(AVD_OTHER);
    ASSERT_NE(nullptr, info);
    info->contentPath = ASTRDUP("/dummy/path");
    info->configIni = iniFile_newEmpty("config.ini");
    iniFile_setInteger(info->configIni, "hw.lcd.width", 640);
    iniFile_setInteger(info->configIni, "hw.lcd.height", 480);

    char* skinName = nullptr;
    char* skinDir = nullptr;
    avdInfo_getSkinInfo(info, &skinName, &skinDir);

    EXPECT_STREQ("640x480", skinName);
    EXPECT_EQ(nullptr, skinDir);

    AFREE(skinName);
    AFREE(skinDir);
    avdInfo_free(info);
}

TEST(AvdInfoTest, arm64_sdcard_and_dynamic_partition_boot_device) {
    TestSystem sys("/home", 64, "/");
    TestTempDir* tmp = sys.getTempRoot();
    ASSERT_TRUE(tmp->makeSubDir("avd"));
    std::string avdDir = pj(tmp->pathString(), "avd");
    std::string sdcardPath = pj(avdDir, "sdcard.img");
    std::string encryptPath = pj(avdDir, "encryptionkey.img");
    writeToFile(encryptPath, "encrypt");

    AvdInfo* info = avdInfo_new_for_testing(AVD_OTHER);
    ASSERT_NE(nullptr, info);
    info->targetAbi = ASTRDUP("arm64-v8a");
    info->contentPath = ASTRDUP(avdDir.c_str());

    // API 29 preserves legacy SYSTEM-last layout without reserving sdcard.
    info->apiLevel = 29;
    ScopedCPtr<char> bootDevApi29NoSd(
            avdInfo_getDynamicPartitionBootDevice(info));
    ASSERT_NE(nullptr, bootDevApi29NoSd.get());
    EXPECT_STREQ("a003800.virtio_mmio", bootDevApi29NoSd.get());

    // API >= 30 reserves slot 0 (a003e00) for sdcard even when absent.
    info->apiLevel = 30;
    ScopedCPtr<char> bootDevApi30NoSd(
            avdInfo_getDynamicPartitionBootDevice(info));
    ASSERT_NE(nullptr, bootDevApi30NoSd.get());
    EXPECT_STREQ("a003a00.virtio_mmio", bootDevApi30NoSd.get());

    writeToFile(sdcardPath, "sdcard");

    info->apiLevel = 29;
    ScopedCPtr<char> bootDevApi29WithSd(
            avdInfo_getDynamicPartitionBootDevice(info));
    ASSERT_NE(nullptr, bootDevApi29WithSd.get());
    EXPECT_STREQ("a003600.virtio_mmio", bootDevApi29WithSd.get());

    info->apiLevel = 34;
    ScopedCPtr<char> resolvedSdCard(avdInfo_getSdCardPath(info));
    ASSERT_NE(nullptr, resolvedSdCard.get());
    EXPECT_STREQ(sdcardPath.c_str(), resolvedSdCard.get());

    ScopedCPtr<char> bootDev(avdInfo_getDynamicPartitionBootDevice(info));
    ASSERT_NE(nullptr, bootDev.get());
    EXPECT_STREQ("a003a00.virtio_mmio", bootDev.get());

    avdInfo_free(info);
}

TEST(AvdInfoTest, arm64_legacy_device_paths_api28) {
    TestSystem sys("/home", 64, "/");
    TestTempDir* tmp = sys.getTempRoot();
    ASSERT_TRUE(tmp->makeSubDir("avd"));
    std::string avdDir = pj(tmp->pathString(), "avd");

    AvdInfo* info = avdInfo_new_for_testing(AVD_OTHER);
    ASSERT_NE(nullptr, info);
    info->apiLevel = 28;
    info->targetAbi = ASTRDUP("arm64-v8a");
    info->contentPath = ASTRDUP(avdDir.c_str());

    ScopedCPtr<char> sysNoExtras(avdInfo_getSystemImageDevicePathInGuest(info));
    ASSERT_NE(nullptr, sysNoExtras.get());
    EXPECT_STREQ("/dev/block/platform/a003a00.virtio_mmio/by-name/system",
                 sysNoExtras.get());
    EXPECT_EQ(nullptr, avdInfo_getVendorImageDevicePathInGuest(info));

    std::string vendorPath = pj(avdDir, "vendor-qemu.img");
    writeToFile(vendorPath, "vendor");
    ScopedCPtr<char> vendorDev(avdInfo_getVendorImageDevicePathInGuest(info));
    ASSERT_NE(nullptr, vendorDev.get());
    EXPECT_STREQ("/dev/block/platform/a003e00.virtio_mmio/by-name/vendor",
                 vendorDev.get());
    ScopedCPtr<char> sysWithVendor(avdInfo_getSystemImageDevicePathInGuest(info));
    ASSERT_NE(nullptr, sysWithVendor.get());
    EXPECT_STREQ("/dev/block/platform/a003800.virtio_mmio/by-name/system",
                 sysWithVendor.get());

    writeToFile(pj(avdDir, "sdcard.img"), "sdcard");
    writeToFile(pj(avdDir, "encryptionkey.img"), "encrypt");
    ScopedCPtr<char> vendorAll(avdInfo_getVendorImageDevicePathInGuest(info));
    ASSERT_NE(nullptr, vendorAll.get());
    EXPECT_STREQ("/dev/block/platform/a003c00.virtio_mmio/by-name/vendor",
                 vendorAll.get());
    ScopedCPtr<char> sysAll(avdInfo_getSystemImageDevicePathInGuest(info));
    ASSERT_NE(nullptr, sysAll.get());
    EXPECT_STREQ("/dev/block/platform/a003400.virtio_mmio/by-name/system",
                 sysAll.get());

    avdInfo_free(info);
}

TEST(AvdUtil, avdFlavor_fromTagId) {
    // Phone tags
    EXPECT_EQ(AVD_PHONE, avdFlavor_fromTagId("google_apis"));
    EXPECT_EQ(AVD_PHONE, avdFlavor_fromTagId("google_apis_playstore"));
    EXPECT_EQ(AVD_PHONE,
              avdFlavor_fromTagId("google_apis_playstore,page_size_16kb"));
    EXPECT_EQ(AVD_PHONE, avdFlavor_fromTagId("google_atd"));
    EXPECT_EQ(AVD_PHONE, avdFlavor_fromTagId("aosp_atd"));
    EXPECT_EQ(AVD_PHONE, avdFlavor_fromTagId("default"));

    // Other device flavors (including multi-tag precedence before google_apis)
    EXPECT_EQ(AVD_TV, avdFlavor_fromTagId("google-tv"));
    EXPECT_EQ(AVD_WEAR, avdFlavor_fromTagId("android-wear"));
    EXPECT_EQ(AVD_ANDROID_AUTO,
              avdFlavor_fromTagId("android-automotive-playstore"));
    EXPECT_EQ(AVD_DESKTOP, avdFlavor_fromTagId("android-desktop"));
    EXPECT_EQ(AVD_DESKTOP, avdFlavor_fromTagId("chromeos"));
    EXPECT_EQ(AVD_XR, avdFlavor_fromTagId("android-xr,google_apis_playstore"));
    EXPECT_EQ(AVD_GLASSES, avdFlavor_fromTagId("android-glasses"));

    // Edge cases
    EXPECT_EQ(AVD_OTHER, avdFlavor_fromTagId(""));
    EXPECT_EQ(AVD_OTHER, avdFlavor_fromTagId("unknown_tag"));
    EXPECT_EQ(AVD_OTHER, avdFlavor_fromTagId("测试_🚀_é"));
    EXPECT_EQ(AVD_OTHER, avdFlavor_fromTagId(nullptr));
}

TEST(AvdInfoTest, flavor_fallback_to_tag_id) {
    TestSystem sys("/home", 64, "/");
    TestTempDir* tmp = sys.getTempRoot();
    tmp->makeSubDir("android_home");
    tmp->makeSubDir(pj("android_home", "avd"));
    tmp->makeSubDir(pj("android_home", "platform-tools"));
    tmp->makeSubDir(pj("android_home", "platforms"));
    tmp->makeSubDir(pj("android_home", "tools"));
    tmp->makeSubDir(pj("android_home", "sysimg_api37"));
    tmp->makeSubDir(pj("android_home", "sysimg_tv"));

    std::string sdkRoot = pj(tmp->pathString(), "android_home");
    std::string sysimgApi37 = pj(sdkRoot, "sysimg_api37");
    std::string sysimgTv = pj(sdkRoot, "sysimg_tv");
    sys.envSet("ANDROID_AVD_HOME", sdkRoot);
    sys.setLauncherDirectory(".");
    sys.setCurrentDirectory(pj(sdkRoot, "tools"));

    // API 37 generic system image without 'phone' in build.prop
    writeToFile(pj(sysimgApi37, "build.prop"),
                "ro.build.flavor=generic_system_google-user\n"
                "ro.product.name=generic_system_google\n"
                "ro.build.version.sdk_full=37.0\n");

    // System image with explicit TV product name in build.prop
    writeToFile(pj(sysimgTv, "build.prop"),
                "ro.product.name=sdk_google_atv_x86\n"
                "ro.build.version.sdk=36\n");

    auto create_avd = [&](const std::string& name, const std::string& tagId) {
        std::string iniPath = pj(sdkRoot, name + ".ini");
        std::string avdDir = pj({sdkRoot, "avd", name + ".avd"});
        tmp->makeSubDir(pj({"android_home", "avd", name + ".avd"}));

        writeToFile(iniPath, "path=" + avdDir +
                                     "\n"
                                     "target=android-37.0\n");

        std::string configContent =
                "target=android-37.0\n"
                "image.sysdir.1=dummy\n";
        if (!tagId.empty()) {
            configContent += "tag.id=" + tagId + "\n";
        }
        writeToFile(pj(avdDir, "config.ini"), configContent);
    };

    // Fallback to AVD_PHONE when build.prop is generic and tag.id is phone
    create_avd("avd_api37_phone", "google_apis_playstore");
    AvdInfo* phoneInfo =
            avdInfo_new("avd_api37_phone", nullptr, sysimgApi37.c_str());
    ASSERT_NE(nullptr, phoneInfo);
    EXPECT_EQ(AVD_PHONE, avdInfo_getAvdFlavor(phoneInfo));
    avdInfo_free(phoneInfo);

    // Fallback respects device-specific tag precedence over google_apis
    create_avd("avd_api37_xr", "android-xr,google_apis_playstore");
    AvdInfo* xrInfo = avdInfo_new("avd_api37_xr", nullptr, sysimgApi37.c_str());
    ASSERT_NE(nullptr, xrInfo);
    EXPECT_EQ(AVD_XR, avdInfo_getAvdFlavor(xrInfo));
    avdInfo_free(xrInfo);

    // Explicit flavor in build.prop takes precedence over tag.id
    create_avd("avd_tv_override", "google_apis");
    AvdInfo* tvInfo = avdInfo_new("avd_tv_override", nullptr, sysimgTv.c_str());
    ASSERT_NE(nullptr, tvInfo);
    EXPECT_EQ(AVD_TV, avdInfo_getAvdFlavor(tvInfo));
    avdInfo_free(tvInfo);

    // Missing tag.id with generic build.prop stays AVD_OTHER
    create_avd("avd_api37_no_tag", "");
    AvdInfo* otherInfo =
            avdInfo_new("avd_api37_no_tag", nullptr, sysimgApi37.c_str());
    ASSERT_NE(nullptr, otherInfo);
    EXPECT_EQ(AVD_OTHER, avdInfo_getAvdFlavor(otherInfo));
    avdInfo_free(otherInfo);
}

TEST(AvdInfoTest, is_generic_foldable) {
    EXPECT_TRUE(avdInfo_isGenericFoldable("foldable_4_3"));
    EXPECT_TRUE(avdInfo_isGenericFoldable("foldable_1_1"));

    EXPECT_FALSE(avdInfo_isGenericFoldable("pixel_fold"));
    EXPECT_FALSE(avdInfo_isGenericFoldable("pixel_10_pro_fold"));
    EXPECT_FALSE(avdInfo_isGenericFoldable("7.6in Foldable"));
    EXPECT_FALSE(avdInfo_isGenericFoldable("FOLDABLE_4_3"));
    EXPECT_FALSE(avdInfo_isGenericFoldable("foldable_4_3_测试_🚀_é"));
    EXPECT_FALSE(avdInfo_isGenericFoldable(""));
    EXPECT_FALSE(avdInfo_isGenericFoldable(nullptr));
}

struct ConfigEntry {
    const char* key;
    const char* value;
};

// Returns a test AVD whose config.ini contains |entries|.
static AvdInfo* newAvdWithConfig(std::initializer_list<ConfigEntry> entries) {
    AvdInfo* info = avdInfo_new_for_testing(AVD_OTHER);
    info->contentPath = ASTRDUP("/dummy/avd");
    info->sdkRootPath = ASTRDUP("/dummy/sdk");
    info->configIni = iniFile_newEmpty("config.ini");
    for (const ConfigEntry& entry : entries) {
        iniFile_setValue(info->configIni, entry.key, entry.value);
    }
    return info;
}

// Resolves the skin from config.ini |entries| the way
// emulator_parseCommonCommandLineOptions() does and checks it against
// hw.lcd.width and hw.lcd.height.
static bool skinMatchesLcd(std::initializer_list<ConfigEntry> entries,
                           const char* commandLineSkin = nullptr,
                           bool lcdReplacesNumericSkin = false) {
    AvdInfo* info = newAvdWithConfig(entries);
    char* skinName = nullptr;
    char* skinDir = nullptr;
    avdInfo_getSkinInfo(info, &skinName, &skinDir);
    const bool matches = avdInfo_checkSkinMatchesLcd(
            info, commandLineSkin, skinName, skinDir, lcdReplacesNumericSkin);
    AFREE(skinName);
    AFREE(skinDir);
    avdInfo_free(info);
    return matches;
}

TEST(AvdInfoTest, skinMatchesLcd_sameSize) {
    EXPECT_TRUE(skinMatchesLcd({{"skin.name", "1440x3088"},
                                {"skin.path", "1440x3088"},
                                {"hw.lcd.width", "1440"},
                                {"hw.lcd.height", "3088"}}));
}

TEST(AvdInfoTest, skinMatchesLcd_rotatedSize) {
    // sdklib writes a generic skin in the orientation of the device's default
    // state, e.g. 600x1024 for the 1024x600 "7in WSVGA (Tablet)" profile.
    EXPECT_TRUE(skinMatchesLcd({{"skin.name", "600x1024"},
                                {"skin.path", "600x1024"},
                                {"hw.lcd.width", "1024"},
                                {"hw.lcd.height", "600"}}));
}

TEST(AvdInfoTest, skinMatchesLcd_skinNameMismatch) {
    // The config.ini from b/576728234.
    EXPECT_FALSE(skinMatchesLcd({{"skin.name", "1080x2400"},
                                 {"skin.path", "_no_skin"},
                                 {"hw.lcd.width", "1440"},
                                 {"hw.lcd.height", "3088"}}));
}

TEST(AvdInfoTest, skinMatchesLcd_skinPathMismatch) {
    EXPECT_FALSE(skinMatchesLcd({{"skin.path", "1080x2400"},
                                 {"hw.lcd.width", "1440"},
                                 {"hw.lcd.height", "3088"}}));
}

TEST(AvdInfoTest, skinMatchesLcd_skinWithDepth) {
    EXPECT_TRUE(skinMatchesLcd({{"skin.name", "1440x3088x32"},
                                {"hw.lcd.width", "1440"},
                                {"hw.lcd.height", "3088"}}));
    EXPECT_FALSE(skinMatchesLcd({{"skin.name", "1080x2400x32"},
                                 {"hw.lcd.width", "1440"},
                                 {"hw.lcd.height", "3088"}}));
}

TEST(AvdInfoTest, skinMatchesLcd_commandLineSkinIsNotChecked) {
    EXPECT_TRUE(skinMatchesLcd({{"skin.name", "1080x2400"},
                                {"hw.lcd.width", "1440"},
                                {"hw.lcd.height", "3088"}},
                               "1080x2400"));
}

TEST(AvdInfoTest, skinMatchesLcd_onDiskSkinIsNotChecked) {
    // A skin directory brings its own layout, even if its name looks numeric.
    AvdInfo* info = newAvdWithConfig(
            {{"hw.lcd.width", "1440"}, {"hw.lcd.height", "3088"}});
    EXPECT_TRUE(avdInfo_checkSkinMatchesLcd(info, nullptr, "1080x2400",
                                            "/dummy/sdk/skins", false));
    avdInfo_free(info);
}

TEST(AvdInfoTest, skinMatchesLcd_noLcdSizeIsNotChecked) {
    EXPECT_TRUE(skinMatchesLcd({{"skin.name", "1080x2400"}}));
}

TEST(AvdInfoTest, skinMatchesLcd_negativeSkinWidth) {
    EXPECT_FALSE(skinMatchesLcd({{"skin.name", "-500x800"},
                                 {"hw.lcd.width", "1440"},
                                 {"hw.lcd.height", "3088"}}));
    EXPECT_FALSE(skinMatchesLcd({{"skin.name", "-500x800"}}));
}

TEST(AvdInfoTest, skinMatchesLcd_negativeSkinHeight) {
    EXPECT_FALSE(skinMatchesLcd({{"skin.name", "1080x-2400"},
                                 {"hw.lcd.width", "1440"},
                                 {"hw.lcd.height", "3088"}}));
}

TEST(AvdInfoTest, skinMatchesLcd_zeroSkinSize) {
    EXPECT_FALSE(skinMatchesLcd({{"skin.name", "0x800"},
                                 {"hw.lcd.width", "1440"},
                                 {"hw.lcd.height", "3088"}}));
    EXPECT_FALSE(skinMatchesLcd({{"skin.name", "1080x0"},
                                 {"hw.lcd.width", "1440"},
                                 {"hw.lcd.height", "3088"}}));
    EXPECT_FALSE(skinMatchesLcd({{"skin.name", "0x0"},
                                 {"hw.lcd.width", "1440"},
                                 {"hw.lcd.height", "3088"}}));
}

TEST(AvdInfoTest, skinMatchesLcd_negativeLcdWidth) {
    EXPECT_FALSE(skinMatchesLcd(
            {{"hw.lcd.width", "-1440"}, {"hw.lcd.height", "3088"}}));
    EXPECT_FALSE(skinMatchesLcd({{"skin.name", "1440x3088"},
                                 {"hw.lcd.width", "-1440"},
                                 {"hw.lcd.height", "3088"}}));
}

TEST(AvdInfoTest, skinMatchesLcd_negativeLcdHeight) {
    EXPECT_FALSE(skinMatchesLcd(
            {{"hw.lcd.width", "1440"}, {"hw.lcd.height", "-3088"}}));
    EXPECT_FALSE(skinMatchesLcd({{"skin.name", "1440x3088"},
                                 {"hw.lcd.width", "1440"},
                                 {"hw.lcd.height", "-3088"}}));
}

TEST(AvdInfoTest, skinMatchesLcd_zeroLcdSize) {
    EXPECT_FALSE(
            skinMatchesLcd({{"hw.lcd.width", "0"}, {"hw.lcd.height", "3088"}}));
    EXPECT_FALSE(
            skinMatchesLcd({{"hw.lcd.width", "1440"}, {"hw.lcd.height", "0"}}));
    EXPECT_FALSE(
            skinMatchesLcd({{"hw.lcd.width", "0"}, {"hw.lcd.height", "0"}}));
}

TEST(AvdInfoTest, skinMatchesLcd_lcdWidthWithoutHeight) {
    // A config.ini whose hw.lcd.height line is missing its "=".
    EXPECT_FALSE(skinMatchesLcd({{"skin.name", "1080x720"},
                                 {"skin.path", "1080x720"},
                                 {"hw.lcd.width", "1080"}}));
    EXPECT_FALSE(skinMatchesLcd({{"hw.lcd.width", "1080"}}));
}

TEST(AvdInfoTest, skinMatchesLcd_lcdHeightWithoutWidth) {
    EXPECT_FALSE(skinMatchesLcd({{"hw.lcd.height", "3088"}}));
}

TEST(AvdInfoTest, skinMatchesLcd_partialLcdSizeWithOnDiskSkin) {
    AvdInfo* info = newAvdWithConfig({{"hw.lcd.width", "1440"}});
    EXPECT_FALSE(avdInfo_checkSkinMatchesLcd(info, nullptr, "pixel_7",
                                             "/dummy/sdk/skins", false));
    avdInfo_free(info);
}

TEST(AvdInfoTest, skinMatchesLcd_partialLcdSizeIsNotCheckedWithSkinOption) {
    EXPECT_TRUE(skinMatchesLcd({{"hw.lcd.width", "1080"}}, "1080x720"));
}

TEST(AvdInfoTest, skinMatchesLcd_displaylessIsNotChecked) {
    EXPECT_TRUE(skinMatchesLcd({{"skin.name", "1080x2400"},
                                {"hw.displayless", "yes"},
                                {"hw.lcd.width", "1440"},
                                {"hw.lcd.height", "3088"}}));
    EXPECT_TRUE(skinMatchesLcd(
            {{"hw.displayless", "yes"}, {"hw.lcd.width", "1440"}}));
}

TEST(AvdInfoTest, skinMatchesLcd_skinFromLcdSize) {
    // Without skin.name, avdInfo_getSkinInfo() builds the skin from hw.lcd.*.
    EXPECT_TRUE(skinMatchesLcd(
            {{"hw.lcd.width", "1440"}, {"hw.lcd.height", "3088"}}));
}

TEST(AvdInfoTest, skinMatchesLcd_foldRotatedGenericSkin) {
    // sdklib's generic skin for pixel_9_pro_fold is the 2076x2152 LCD rotated.
    EXPECT_TRUE(skinMatchesLcd({{"hw.device.name", "pixel_9_pro_fold"},
                                {"skin.name", "2152x2076"},
                                {"skin.path", "2152x2076"},
                                {"hw.lcd.width", "2076"},
                                {"hw.lcd.height", "2152"}}));
}

TEST(AvdInfoTest, skinMatchesLcd_foldOnDiskSkinIsNotChecked) {
    // An on-disk fold skin resolves to its default/ subdirectory.
    AvdInfo* info = newAvdWithConfig({{"hw.device.name", "pixel_fold"},
                                      {"hw.lcd.width", "2208"},
                                      {"hw.lcd.height", "1840"}});
    EXPECT_TRUE(avdInfo_checkSkinMatchesLcd(
            info, nullptr, "default", "/dummy/sdk/skins/pixel_fold", false));
    avdInfo_free(info);
}

TEST(AvdInfoTest, skinMatchesLcd_foldNumericSkinIsReplacedByLcdSize) {
    // main.cpp replaces a numeric skin with the hw.lcd size when
    // android_foldable_is_pixel_fold() is true, so a mismatched one boots.
    const std::initializer_list<ConfigEntry> config = {
            {"hw.device.name", "pixel_fold"},
            {"skin.name", "1080x2400"},
            {"hw.lcd.width", "2208"},
            {"hw.lcd.height", "1840"}};
    EXPECT_TRUE(skinMatchesLcd(config, nullptr, true));
    EXPECT_FALSE(skinMatchesLcd(config, nullptr, false));
}

TEST(AvdInfoTest, skinMatchesLcd_foldPartialLcdSizeIsChecked) {
    EXPECT_FALSE(skinMatchesLcd({{"hw.device.name", "pixel_fold"},
                                 {"skin.name", "1080x2400"},
                                 {"hw.lcd.width", "2208"}},
                                nullptr, true));
}
