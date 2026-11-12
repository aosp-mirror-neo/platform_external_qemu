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

#include <gtest/gtest.h>
#include <vector>

#include "aemu/base/EventNotificationSupport.h"
#include "aemu/base/files/MemStream.h"
#include "android/avd/info.h"
#include "android/console.h"
#include "android/emulation/testing/MockAndroidEmulatorWindowAgent.h"
#include "android/skin/file.h"
#include "host-common/MultiDisplay.h"
#include "host-common/multi_display_agent.h"

namespace android {
namespace emulation {

class MultiDisplayTest : public ::testing::Test {
protected:
    void SetUp() override {
        mAgent = getConsoleAgents()->multi_display;
        ASSERT_NE(nullptr, mAgent);

        // Ensure a test display exists
        mAgent->createDisplay(&mDisplayId);
    }

    const QAndroidMultiDisplayAgent* mAgent = nullptr;
    uint32_t mDisplayId = 0;
};

TEST_F(MultiDisplayTest, GetAndSetDisplayPowerMode) {
    uint32_t mode = 0;
    EXPECT_EQ(0, mAgent->getDisplayPowerMode(mDisplayId, &mode));
    EXPECT_EQ(static_cast<uint32_t>(DisplayPowerMode::ON), mode);

    EXPECT_EQ(0, mAgent->setDisplayPowerMode(
                         mDisplayId,
                         static_cast<uint32_t>(DisplayPowerMode::OFF)));
    EXPECT_EQ(0, mAgent->getDisplayPowerMode(mDisplayId, &mode));
    EXPECT_EQ(static_cast<uint32_t>(DisplayPowerMode::OFF), mode);

    EXPECT_EQ(0, mAgent->setDisplayPowerMode(
                         mDisplayId,
                         static_cast<uint32_t>(DisplayPowerMode::DOZE)));
    EXPECT_EQ(0, mAgent->getDisplayPowerMode(mDisplayId, &mode));
    EXPECT_EQ(static_cast<uint32_t>(DisplayPowerMode::DOZE), mode);

    // Invalid power mode value should fail
    EXPECT_NE(0, mAgent->setDisplayPowerMode(mDisplayId, 999));

    // Invalid displayId should fail
    EXPECT_NE(0, mAgent->setDisplayPowerMode(9999, 0));
}

TEST_F(MultiDisplayTest, DisplayPowerModeEventListener) {
    auto listenerSupport = static_cast<DisplayPowerModeNotificationSupport*>(
            mAgent->getDisplayPowerModeEventListener());
    ASSERT_NE(nullptr, listenerSupport);

    std::vector<DisplayPowerModeChangeEvent> receivedEvents;
    {
        base::RaiiEventListener<DisplayPowerModeNotificationSupport,
                                DisplayPowerModeChangeEvent>
                listener(listenerSupport,
                         [&](const DisplayPowerModeChangeEvent evt) {
                             receivedEvents.push_back(evt);
                         });

        EXPECT_EQ(0,
                  mAgent->setDisplayPowerMode(
                          mDisplayId, static_cast<uint32_t>(
                                              DisplayPowerMode::DOZE_SUSPEND)));

        ASSERT_EQ(1u, receivedEvents.size());
        EXPECT_EQ(mDisplayId, receivedEvents[0].displayId);
        EXPECT_EQ(DisplayPowerMode::DOZE_SUSPEND, receivedEvents[0].powerMode);

        EXPECT_EQ(0, mAgent->setDisplayPowerMode(
                             mDisplayId,
                             static_cast<uint32_t>(DisplayPowerMode::ON)));

        ASSERT_EQ(2u, receivedEvents.size());
        EXPECT_EQ(mDisplayId, receivedEvents[1].displayId);
        EXPECT_EQ(DisplayPowerMode::ON, receivedEvents[1].powerMode);

        // Setting the same power mode again should not fire an additional event
        EXPECT_EQ(0, mAgent->setDisplayPowerMode(
                             mDisplayId,
                             static_cast<uint32_t>(DisplayPowerMode::ON)));

        EXPECT_EQ(2u, receivedEvents.size());
    }
}

TEST_F(MultiDisplayTest, SnapshotSaveRestorePreservesUnrotatedDimensions) {
    AvdInfo* avdInfo = avdInfo_new_for_testing(AVD_PHONE);
    getConsoleAgents()->settings->inject_AvdInfo(avdInfo);

    MockAndroidEmulatorWindowAgent mockWindowAgent;
    MockAndroidEmulatorWindowAgent::mock = &mockWindowAgent;

    struct ScopedCleanup {
        AvdInfo* avd;
        ~ScopedCleanup() {
            MockAndroidEmulatorWindowAgent::mock = nullptr;
            getConsoleAgents()->settings->inject_AvdInfo(nullptr);
            avdInfo_free(avd);
        }
    } cleanup{avdInfo};

    SkinLayout layout = {};
    layout.orientation = SKIN_ROTATION_0;
    EXPECT_CALL(mockWindowAgent, getLayout())
            .WillRepeatedly(testing::Return(&layout));

    MultiDisplay display(getConsoleAgents()->emu, getConsoleAgents()->record,
                         getConsoleAgents()->vm, /*isGuestMode=*/false);

    uint32_t displayId = 0;
    ASSERT_EQ(0, display.createDisplay(&displayId));
    ASSERT_EQ(0, display.setDisplayPose(displayId, 0, 0, 2560, 1600, 320, 0));

    // Rotate 90 degrees before binding the first color buffer; this triggers
    // recomputeLayoutLocked() -> performRotationLocked(SKIN_ROTATION_90) and
    // swaps active width/height to 1600x2560 while keeping originalWidth/Height
    // at 2560x1600.
    layout.orientation = SKIN_ROTATION_90;
    ASSERT_EQ(0, display.setDisplayColorBuffer(displayId, 1));

    int32_t x = 0, y = 0;
    uint32_t w = 0, h = 0, dpi = 0, flag = 0;
    bool enabled = false;
    ASSERT_EQ(0, display.getDisplayPose(displayId, &x, &y, &w, &h));
    EXPECT_EQ(1600u, w);
    EXPECT_EQ(2560u, h);
    ASSERT_TRUE(display.getMultiDisplay(displayId, &x, &y, &w, &h, &dpi, &flag,
                                        &enabled));
    EXPECT_EQ(2560u, w);
    EXPECT_EQ(1600u, h);

    // Save snapshot while rotated 90 degrees.
    base::MemStream snapshotStream;
    display.onSave(&snapshotStream);

    // 1. Restore when layout orientation is 90 degrees: canonical unrotated
    // dimensions must remain 2560x1600 (not double-swapped), while rotated pose
    // dimensions must be recomputed to 1600x2560.
    MultiDisplay restoredRotated(getConsoleAgents()->emu,
                                 getConsoleAgents()->record,
                                 getConsoleAgents()->vm,
                                 /*isGuestMode=*/false);
    restoredRotated.onLoad(&snapshotStream);

    ASSERT_TRUE(restoredRotated.getMultiDisplay(displayId, &x, &y, &w, &h, &dpi,
                                                &flag, &enabled));
    EXPECT_EQ(2560u, w);
    EXPECT_EQ(1600u, h);
    ASSERT_EQ(0, restoredRotated.getDisplayPose(displayId, &x, &y, &w, &h));
    EXPECT_EQ(1600u, w);
    EXPECT_EQ(2560u, h);

    // 2. Save again from the restored rotated instance and restore when layout
    // orientation is 0 degrees: both canonical and pose dimensions must be
    // 2560x1600.
    base::MemStream secondStream;
    restoredRotated.onSave(&secondStream);

    layout.orientation = SKIN_ROTATION_0;
    MultiDisplay restoredUnrotated(getConsoleAgents()->emu,
                                   getConsoleAgents()->record,
                                   getConsoleAgents()->vm,
                                   /*isGuestMode=*/false);
    restoredUnrotated.onLoad(&secondStream);

    ASSERT_TRUE(restoredUnrotated.getMultiDisplay(displayId, &x, &y, &w, &h,
                                                  &dpi, &flag, &enabled));
    EXPECT_EQ(2560u, w);
    EXPECT_EQ(1600u, h);
    ASSERT_EQ(0, restoredUnrotated.getDisplayPose(displayId, &x, &y, &w, &h));
    EXPECT_EQ(2560u, w);
    EXPECT_EQ(1600u, h);
}

}  // namespace emulation
}  // namespace android
