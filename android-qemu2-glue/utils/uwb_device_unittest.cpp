// Copyright (C) 2026 The Android Open Source Project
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

#include "android-qemu2-glue/utils/uwb_device.h"

#include <gtest/gtest.h>
#include <memory>
#include <string_view>

#include "android/avd/avd-info.h"
#include "android/utils/file_data.h"

namespace android::qemu2 {
namespace {

struct UseUwbVirtserialportCase {
    const char* name;
    std::string_view vendor_uwb_dev;
    std::string_view sdk_full;
    std::string_view build_id;
    bool expected;
};

class UseUwbVirtserialportTest
    : public ::testing::TestWithParam<UseUwbVirtserialportCase> {};

TEST_P(UseUwbVirtserialportTest, SelectsExpectedDeviceType) {
    const auto& param = GetParam();
    EXPECT_EQ(UseUwbVirtserialport(param.vendor_uwb_dev, param.sdk_full,
                                   param.build_id),
              param.expected);
}

INSTANTIATE_TEST_SUITE_P(
        Cases,
        UseUwbVirtserialportTest,
        ::testing::Values(
                UseUwbVirtserialportCase{"ExplicitUwb0OverridesSdk",
                                         "/dev/uwb0", "36.1",
                                         "CP41.260814.003.B1", true},
                UseUwbVirtserialportCase{"ExplicitHvc2OverridesSdk37_2",
                                         "/dev/hvc2", "37.2",
                                         "CP41.260831.015", false},
                UseUwbVirtserialportCase{"MissingProp37_2PreCutWindowStart", "",
                                         "37.2", "CP4A.260804.001", false},
                UseUwbVirtserialportCase{"MissingProp37_2PreCutR04", "", "37.2",
                                         "CP41.260814.003.B1", false},
                UseUwbVirtserialportCase{"MissingProp37_2PreCutNoSuffix", "",
                                         "37.2", "CP41.260814", false},
                UseUwbVirtserialportCase{"MissingProp37_2PreCutWindowEnd", "",
                                         "37.2", "CP4A.260820.002", false},
                UseUwbVirtserialportCase{"MissingProp37_2BeforePreCutWindow",
                                         "", "37.2", "CP4A.260803.001", true},
                UseUwbVirtserialportCase{"MissingProp37_2CutoverDate", "",
                                         "37.2", "CP4A.260821.001", true},
                UseUwbVirtserialportCase{"MissingProp37_2PostCutover", "",
                                         "37.2", "CP41.260831.015", true},
                UseUwbVirtserialportCase{"MissingProp37_2MainNoDot", "", "37.2",
                                         "MAIN", true},
                UseUwbVirtserialportCase{"MissingProp37_2NonDigitDate", "",
                                         "37.2", "CP41.26081a.001", true},
                UseUwbVirtserialportCase{"MissingProp37_2SevenDigitDate", "",
                                         "37.2", "CP41.2608140.001", true},
                UseUwbVirtserialportCase{"MissingPropSdk37_1", "", "37.1",
                                         "CP41.260831.015", false},
                UseUwbVirtserialportCase{"MissingPropSdkEmpty", "", "",
                                         "CP41.260831.015", false},
                UseUwbVirtserialportCase{"MissingPropSdk37_10", "", "37.10",
                                         "CP41.260831.015", false}),
        [](const ::testing::TestParamInfo<UseUwbVirtserialportCase>& info) {
            return info.param.name;
        });

struct AvdInfoDeleter {
    void operator()(AvdInfo* avd) const { avdInfo_free(avd); }
};

using ScopedAvdInfo = std::unique_ptr<AvdInfo, AvdInfoDeleter>;

ScopedAvdInfo MakeTestAvd(std::string_view build_props,
                          std::string_view vendor_build_props = {}) {
    ScopedAvdInfo avd(avdInfo_new_for_testing(AVD_PHONE));
    if (!build_props.empty()) {
        EXPECT_EQ(0, fileData_initFromMemory(avd->buildProperties,
                                             build_props.data(),
                                             build_props.size()));
    }
    if (!vendor_build_props.empty()) {
        EXPECT_EQ(0, fileData_initFromMemory(avd->vendorBuildProperties,
                                             vendor_build_props.data(),
                                             vendor_build_props.size()));
    }
    return avd;
}

TEST(UseUwbVirtserialportAvdTest,
     PostCutoverSdk372BuildPropUsesVirtserialport) {
    const ScopedAvdInfo avd = MakeTestAvd(
            "ro.build.version.sdk_full=37.2\nro.build.id=CP41.260831.015\n");
    EXPECT_TRUE(UseUwbVirtserialport(*avd));
}

TEST(UseUwbVirtserialportAvdTest,
     SystemSdkFullFallbackPostCutoverUsesVirtserialport) {
    const ScopedAvdInfo avd = MakeTestAvd(
            "ro.system.build.version.sdk_full=37.2\n"
            "ro.build.id=CP41.260831.015\n");
    EXPECT_TRUE(UseUwbVirtserialport(*avd));
}

TEST(UseUwbVirtserialportAvdTest,
     SystemSdkFullFallbackPreCutoverUsesVirtconsole) {
    const ScopedAvdInfo avd = MakeTestAvd(
            "ro.system.build.version.sdk_full=37.2\n"
            "ro.build.id=CP41.260814.003.B1\n");
    EXPECT_FALSE(UseUwbVirtserialport(*avd));
}

TEST(UseUwbVirtserialportAvdTest,
     VendorBuildPropOverridesBuildPropToVirtconsole) {
    const ScopedAvdInfo avd = MakeTestAvd(
            "ro.build.version.sdk_full=37.2\nro.build.id=CP41.260831.015\n",
            "ro.vendor.uwb.dev=/dev/hvc2\n");
    EXPECT_FALSE(UseUwbVirtserialport(*avd));
}

TEST(UseUwbVirtserialportAvdTest,
     VendorBuildPropOverridesBuildPropToVirtserialport) {
    const ScopedAvdInfo avd = MakeTestAvd(
            "ro.build.version.sdk_full=36.1\nro.build.id=CP41.260814.003.B1\n",
            "ro.vendor.uwb.dev=/dev/uwb0\n");
    EXPECT_TRUE(UseUwbVirtserialport(*avd));
}

}  // namespace
}  // namespace android::qemu2
