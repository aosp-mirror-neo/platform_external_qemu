// Copyright 2021 The Android Open Source Project
//
// This software is licensed under the terms of the GNU General Public
// License version 2, as published by the Free Software Foundation, and
// may be copied, distributed, and modified under those terms.
//
// This program is distributed in the hope that it will be useful,
// but WITHOUT ANY WARRANTY; without even the implied warranty of
// MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
// GNU General Public License for more details.

#include "android/userspace-boot-properties.h"

#include <gtest/gtest.h>                            // for Message, TestPart...
#include <map>                                      // for map
#include <string>                                   // for string_view

#include "aemu/base/misc/StringUtils.h"          // for join
#include "host-common/FeatureControl.h"  // for setEnabledOverride
#include "host-common/Features.h"        // for AndroidbootProps
#include "gtest/gtest_pred_impl.h"                  // for EXPECT_STREQ, Test

namespace android {

namespace {
AndroidOptions makeAndroidOptions() {
    AndroidOptions opts = {0};
    return opts;
}

// Returns a completely initialized hwconfig with valid default values.
AndroidHwConfig getDefaultHwConfig() {
    AndroidHwConfig hwcfg = {0};

#define HWCFG_BOOL(field, _, _a, _b, _c) hwcfg.field = 0;
#define HWCFG_INT(field, _, _a, _b, _c) hwcfg.field = 0;
#define HWCFG_STRING(field, _, _a, _b, _c) hwcfg.field = (char*) std::string_view("").data();
#define HWCFG_DOUBLE(field, _, _a, _b, _c) hwcfg.field = 0.0;
#define HWCFG_DISKSIZE(field, _, _a, _b, _c) hwcfg.field = 0;
#include "android/avd/hw-config-defs.h"

    return hwcfg;
}

}  // namespace

using android::base::join;

namespace fc = android::featurecontrol;

TEST(getUserspaceBootProperties, BootconfigOff) {
    const std::vector<std::string> verifiedBootParameters = {
            "verifiedBootParameters.foo=value"};

    AndroidOptions opts = makeAndroidOptions();

    opts.logcat = (char*)"logcat";
    opts.bootchart = (char*)"bootchart";
    opts.selinux = (char*)"selinux";

    fc::setEnabledOverride(fc::AndroidbootProps, false);
    fc::setEnabledOverride(fc::AndroidbootProps2, false);
    AndroidHwConfig hw = getDefaultHwConfig();
    hw.hw_lcd_width = 600;
    hw.hw_lcd_height = 800;
    hw.hw_lcd_vsync = 60;
    hw.hw_gltransport = (char*)"gltransport";
    hw.hw_gltransport_drawFlushInterval = 77;
    hw.vm_heapSize = 64;
    hw.display_settings_xml = (char*)"displaySettingsXml";
    hw.avd_name = (char*)"avd_1";

    const auto params = getUserspaceBootProperties(
            &opts,
            "x86_64",                   // targetArch
            "serialno",                 // serialno
            123,                        // bootPropOpenglesVersion
            29,                         // apiLevel
            AVD_PHONE,                  // avdFlavor
            "kernelSerialPrefix",       // kernelSerialPrefix
            &verifiedBootParameters,    // verifiedBootParameters
            &hw);                       // hwConfig

    std::map<std::string, std::string> paramsMap;
    for (const auto& kv : params) {
        EXPECT_TRUE(paramsMap.insert(kv).second);
    }

    EXPECT_STREQ(paramsMap["qemu"].c_str(), "1");
    EXPECT_STREQ(paramsMap["androidboot.hardware"].c_str(), "ranchu");
    EXPECT_STREQ(paramsMap["androidboot.serialno"].c_str(), "serialno");
    EXPECT_STREQ(paramsMap["qemu.gles"].c_str(), "1");
    EXPECT_STREQ(paramsMap["qemu.settings.system.screen_off_timeout"].c_str(),
                 "2147483647");
    EXPECT_STREQ(paramsMap["qemu.vsync"].c_str(), "60");
    EXPECT_STREQ(paramsMap["qemu.gltransport"].c_str(), "gltransport");
    EXPECT_STREQ(paramsMap["qemu.gltransport.drawFlushInterval"].c_str(), "77");
    EXPECT_STREQ(paramsMap["qemu.opengles.version"].c_str(), "123");
    EXPECT_STREQ(paramsMap["androidboot.logcat"].c_str(), "");
    EXPECT_STREQ(paramsMap["androidboot.bootchart"].c_str(), "bootchart");
    EXPECT_STREQ(paramsMap["androidboot.selinux"].c_str(), "selinux");
    EXPECT_STREQ(paramsMap["qemu.dalvik.vm.heapsize"].c_str(), "64m");
    EXPECT_STREQ(paramsMap["verifiedBootParameters.foo"].c_str(), "value");
    EXPECT_STREQ(paramsMap["qemu.display.settings.xml"].c_str(),
                 "displaySettingsXml");
    EXPECT_STREQ(paramsMap["qemu.avd_name"].c_str(), "avd_1");
}

TEST(getUserspaceBootProperties, BootconfigOn) {
    const std::vector<std::string> verifiedBootParameters = {
            "verifiedBootParameters.foo=value"};

    AndroidOptions opts = makeAndroidOptions();

    opts.logcat = (char*)"logcat";
    opts.bootchart = (char*)"bootchart";
    opts.selinux = (char*)"selinux";

    fc::setEnabledOverride(fc::AndroidbootProps, true);
    fc::setEnabledOverride(fc::AndroidbootProps2, false);

    AndroidHwConfig hw = getDefaultHwConfig();
    hw.hw_lcd_width = 600;
    hw.hw_lcd_height = 800;
    hw.hw_lcd_vsync = 60;
    hw.hw_gltransport = (char*)"gltransport";
    hw.hw_gltransport_drawFlushInterval = 77;
    hw.vm_heapSize = 64;
    hw.display_settings_xml = (char*)"displaySettingsXml";
    hw.avd_name = (char*)"avd_1";

    const auto params = getUserspaceBootProperties(
            &opts,
            "x86_64",                   // targetArch
            "serialno",                 // serialno
            123,                        // bootPropOpenglesVersion
            29,                         // apiLevel
            AVD_PHONE,                  // avdFlavor
            "kernelSerialPrefix",       // kernelSerialPrefix
            &verifiedBootParameters,    // verifiedBootParameters
            &hw);                       // hwConfig

    std::map<std::string, std::string> paramsMap;
    for (const auto& kv : params) {
        EXPECT_TRUE(paramsMap.insert(kv).second);
    }

    std::vector<std::string> availableKeys = {
            "qemu",
            "androidboot.hardware",
            "androidboot.serialno",
            "androidboot.qemu.gltransport.name",
            "androidboot.qemu.gltransport.drawFlushInterval",
            "androidboot.opengles.version",
            "androidboot.logcat",
            "androidboot.bootchart",
            "androidboot.selinux",
            "androidboot.dalvik.vm.heapsize",
            "verifiedBootParameters.foo",
            "androidboot.qemu.avd_name",
    };
    for (const auto& key : availableKeys) {
        EXPECT_TRUE(paramsMap.count(key)) << "Key: " << key << " not found.";
    }

    EXPECT_STREQ(paramsMap["qemu"].c_str(), "1");
    EXPECT_STREQ(paramsMap["androidboot.hardware"].c_str(), "ranchu");
    EXPECT_STREQ(paramsMap["androidboot.serialno"].c_str(), "serialno");
    EXPECT_STREQ(paramsMap["androidboot.qemu.gltransport.name"].c_str(),
                 "gltransport");
    EXPECT_STREQ(
            paramsMap["androidboot.qemu.gltransport.drawFlushInterval"].c_str(),
            "77");
    EXPECT_STREQ(paramsMap["androidboot.opengles.version"].c_str(), "123");
    EXPECT_STREQ(paramsMap["androidboot.logcat"].c_str(), "logcat");
    EXPECT_STREQ(paramsMap["androidboot.bootchart"].c_str(), "bootchart");
    EXPECT_STREQ(paramsMap["androidboot.selinux"].c_str(), "selinux");
    EXPECT_STREQ(paramsMap["androidboot.dalvik.vm.heapsize"].c_str(), "64m");
    EXPECT_STREQ(paramsMap["verifiedBootParameters.foo"].c_str(), "value");
    EXPECT_STREQ(paramsMap["androidboot.qemu.avd_name"].c_str(), "avd_1");
}

TEST(getUserspaceBootProperties, Bootconfig2On) {
    const std::vector<std::string> verifiedBootParameters = {
            "verifiedBootParameters.foo=value"};

    AndroidOptions opts = makeAndroidOptions();

    opts.logcat = (char*)"logcat";
    opts.bootchart = (char*)"bootchart";
    opts.selinux = (char*)"selinux";

    fc::setEnabledOverride(fc::AndroidbootProps, false);
    fc::setEnabledOverride(fc::AndroidbootProps2, true);

    AndroidHwConfig hw = getDefaultHwConfig();
    hw.hw_lcd_width = 600;
    hw.hw_lcd_height = 800;
    hw.hw_lcd_vsync = 60;
    hw.hw_gltransport = (char*)"gltransport";
    hw.hw_gltransport_drawFlushInterval = 77;
    hw.vm_heapSize = 64;
    hw.display_settings_xml = (char*)"displaySettingsXml";
    hw.avd_name = (char*)"avd_1";

    const auto params = getUserspaceBootProperties(
            &opts,
            "x86_64",                   // targetArch
            "serialno",                 // serialno
            123,                        // bootPropOpenglesVersion
            29,                         // apiLevel
            AVD_PHONE,                  // avdFlavor
            "kernelSerialPrefix",       // kernelSerialPrefix
            &verifiedBootParameters,    // verifiedBootParameters
            &hw);                       // hwConfig

    std::map<std::string, std::string> paramsMap;
    for (const auto& kv : params) {
        EXPECT_TRUE(paramsMap.insert(kv).second);
    }

    EXPECT_EQ(paramsMap.count("qemu"), 0);
    EXPECT_STREQ(paramsMap["androidboot.qemu"].c_str(), "1");
    EXPECT_STREQ(paramsMap["androidboot.serialno"].c_str(), "serialno");
}

TEST(getUserspaceBootProperties, SystemuiRendererGraphiteApi37) {
    AndroidOptions opts = makeAndroidOptions();
    opts.systemui_renderer = const_cast<char*>("graphite");

    fc::setEnabledOverride(fc::AndroidbootProps, false);
    fc::setEnabledOverride(fc::AndroidbootProps2, true);

    AndroidHwConfig hw = getDefaultHwConfig();

    const auto params = getUserspaceBootProperties(
            &opts,
            "x86_64",                   // targetArch
            "serialno",                 // serialno
            123,                        // bootPropOpenglesVersion
            37,                         // apiLevel
            AVD_PHONE,                  // avdFlavor
            "kernelSerialPrefix",       // kernelSerialPrefix
            nullptr,                    // verifiedBootParameters
            &hw);                       // hwConfig

    std::map<std::string, std::string> paramsMap;
    for (const auto& kv : params) {
        EXPECT_TRUE(paramsMap.insert(kv).second);
    }

    EXPECT_EQ(paramsMap.count(
                      "androidboot.surface_flinger.renderengine_graphite_vulkan"),
              1u);
    EXPECT_STREQ(
            paramsMap["androidboot.surface_flinger.renderengine_graphite_vulkan"]
                    .c_str(),
            "true");
}

TEST(getUserspaceBootProperties, SystemuiRendererGraphiteBelowApi37) {
    AndroidOptions opts = makeAndroidOptions();
    opts.systemui_renderer = const_cast<char*>("graphite");

    fc::setEnabledOverride(fc::AndroidbootProps, false);
    fc::setEnabledOverride(fc::AndroidbootProps2, true);

    AndroidHwConfig hw = getDefaultHwConfig();

    const auto params = getUserspaceBootProperties(
            &opts,
            "x86_64",                   // targetArch
            "serialno",                 // serialno
            123,                        // bootPropOpenglesVersion
            36,                         // apiLevel
            AVD_PHONE,                  // avdFlavor
            "kernelSerialPrefix",       // kernelSerialPrefix
            nullptr,                    // verifiedBootParameters
            &hw);                       // hwConfig

    std::map<std::string, std::string> paramsMap;
    for (const auto& kv : params) {
        EXPECT_TRUE(paramsMap.insert(kv).second);
    }

    EXPECT_EQ(paramsMap.count(
                      "androidboot.surface_flinger.renderengine_graphite_vulkan"),
              0u);
    EXPECT_STREQ(paramsMap["androidboot.logcat"].c_str(), "*:S");
}

TEST(getUserspaceBootProperties, LogcatDefaultsSilentUnlessOutputRequested) {
    fc::setEnabledOverride(fc::AndroidbootProps, false);
    fc::setEnabledOverride(fc::AndroidbootProps2, true);

    AndroidHwConfig hw = getDefaultHwConfig();

    {
        AndroidOptions opts = makeAndroidOptions();
        const auto params = getUserspaceBootProperties(
                &opts, "x86_64", "serialno", 123, 37, AVD_PHONE,
                "kernelSerialPrefix", nullptr, &hw);
        std::map<std::string, std::string> paramsMap(params.begin(),
                                                     params.end());
        EXPECT_STREQ(paramsMap["androidboot.logcat"].c_str(), "*:S");
    }

    {
        AndroidOptions opts = makeAndroidOptions();
        opts.logcat_output = const_cast<char*>("/tmp/logcat.txt");
        const auto params = getUserspaceBootProperties(
                &opts, "x86_64", "serialno", 123, 37, AVD_PHONE,
                "kernelSerialPrefix", nullptr, &hw);
        std::map<std::string, std::string> paramsMap(params.begin(),
                                                     params.end());
        EXPECT_STREQ(paramsMap["androidboot.logcat"].c_str(), "*:V");
    }

    {
        AndroidOptions opts = makeAndroidOptions();
        opts.logcat = const_cast<char*>("*:W\tActivityManager:I Zygote:E");
        const auto params = getUserspaceBootProperties(
                &opts, "x86_64", "serialno", 123, 37, AVD_PHONE,
                "kernelSerialPrefix", nullptr, &hw);
        std::map<std::string, std::string> paramsMap(params.begin(),
                                                     params.end());
        EXPECT_STREQ(paramsMap["androidboot.logcat"].c_str(),
                     "*:W,ActivityManager:I,Zygote:E");
    }
}

TEST(isAndroidSerialNo, AcceptsValidCddSerialNumbers) {
    EXPECT_TRUE(isAndroidSerialNo("MUSE-US-5554"));
    EXPECT_TRUE(isAndroidSerialNo("EMULATOR37X3X10"));
    EXPECT_TRUE(isAndroidSerialNo("0123456789abcdefABCDEF"));
    EXPECT_TRUE(isAndroidSerialNo("device_01.test,2-a"));
    EXPECT_TRUE(isAndroidSerialNo("._,-"));
    EXPECT_TRUE(isAndroidSerialNo("a"));
}

TEST(isAndroidSerialNo, RejectsNullEmptyAndDisallowedCharacters) {
    EXPECT_FALSE(isAndroidSerialNo(nullptr));
    EXPECT_FALSE(isAndroidSerialNo(""));
    EXPECT_FALSE(isAndroidSerialNo("MUSE US 5554"));
    EXPECT_FALSE(isAndroidSerialNo("serial\n"));

    // Characters between ',' (0x2C) and '_' (0x5F) that are not in
    // [a-zA-Z0-9._,-] must be rejected.
    EXPECT_FALSE(isAndroidSerialNo("serial/1"));
    EXPECT_FALSE(isAndroidSerialNo("serial:5554"));
    EXPECT_FALSE(isAndroidSerialNo("serial;1"));
    EXPECT_FALSE(isAndroidSerialNo("serial=1"));
    EXPECT_FALSE(isAndroidSerialNo("serial?1"));
    EXPECT_FALSE(isAndroidSerialNo("serial@1"));
    EXPECT_FALSE(isAndroidSerialNo("serial[1]"));
    EXPECT_FALSE(isAndroidSerialNo("serial\\1"));
    EXPECT_FALSE(isAndroidSerialNo("serial^1"));

    EXPECT_FALSE(isAndroidSerialNo("serial+1"));
    EXPECT_FALSE(isAndroidSerialNo("serial$1"));
    EXPECT_FALSE(isAndroidSerialNo("serial\x80"));
}

}  // namespace android
