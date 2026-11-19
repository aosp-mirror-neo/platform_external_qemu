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

#include "android/virtualscene/VirtualSceneManager.h"

#include <gtest/gtest.h>
#include <algorithm>
#include <chrono>
#include <condition_variable>
#include <filesystem>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "aemu/base/EventNotificationSupport.h"
#include "aemu/base/files/PathUtils.h"
#include "android/avd/avd-info.h"
#include "android/avd/info.h"
#include "android/base/system/System.h"
#include "android/base/testing/TestTempDir.h"
#include "android/console.h"
#include "android/skin/winsys.h"
#include "android/utils/ini.h"
#include "host-common/hw-config-helper.h"
#include "host-common/hw-config.h"
#include "ver/virtual_environment_renderer.h"

extern "C" void skin_winsys_show_virtual_scene_controls(bool /*show*/) {}

namespace android {
namespace virtualscene {
namespace {

using AnimationStatePublisher = android::base::EventNotificationSupport<bool>;
using AnimationStateListener =
        android::base::RaiiEventListener<AnimationStatePublisher, bool>;

constexpr int kTestApiLevel = 34;
constexpr int kInvalidDisplayWidth = 0;
constexpr int kTestDisplayWidth = 320;
constexpr int kTestDisplayHeight = 240;
constexpr int kConcurrentUserToggleIterations = 20;
constexpr auto kFrameEventTimeout = std::chrono::seconds(5);
// UTF-8 encoded "测试_🚀_é.mp4" using hex escapes for cross-compiler
// portability.
constexpr char kUnicodeVideoFilename[] =
        "\xE6\xB5\x8B\xE8\xAF\x95_\xF0\x9F\x9A\x80_\xC3\xA9.mp4";

std::filesystem::path utf8ToPath(const std::string& utf8Path) {
    return std::filesystem::path(
            android::base::PathUtils::asUnicodePath(utf8Path.c_str()).c_str());
}

class ScopedAnimationSubscription {
public:
    ScopedAnimationSubscription(
            const char* scene,
            std::function<void(const VirtualSceneAnimationInfo&)> fn)
        : mCallback(std::move(fn)) {
        mId = VirtualSceneManager::subscribeAnimationInfo(
                scene, this, &ScopedAnimationSubscription::onEvent);
    }

    ~ScopedAnimationSubscription() { reset(); }

    ScopedAnimationSubscription(const ScopedAnimationSubscription&) = delete;
    ScopedAnimationSubscription& operator=(const ScopedAnimationSubscription&) =
            delete;

    uint64_t id() const { return mId; }

    void reset() {
        if (mId != 0) {
            VirtualSceneManager::unsubscribeAnimationInfo(mId);
            mId = 0;
        }
    }

private:
    static void onEvent(void* context, const VirtualSceneAnimationInfo* info) {
        if (!context || !info) {
            return;
        }
        static_cast<ScopedAnimationSubscription*>(context)->mCallback(*info);
    }

    std::function<void(const VirtualSceneAnimationInfo&)> mCallback;
    uint64_t mId = 0;
};

class VirtualSceneManagerTest : public ::testing::Test {
protected:
    void SetUp() override {
        mTempDir = std::make_unique<android::base::TestTempDir>(
                "virtual_scene_manager_test");

        AndroidHwConfig* hw = getConsoleAgents()->settings->hw();
        mSavedHwConfig = *hw;
        androidHwConfig_init(hw, kTestApiLevel);
        hw->hw_lcd_width = kTestDisplayWidth;
        hw->hw_lcd_height = kTestDisplayHeight;

        mAvdInfo = avdInfo_new_for_testing(AVD_OTHER);
        ASSERT_NE(mAvdInfo, nullptr);
        avdInfo_setCustomContentPath(mAvdInfo, mTempDir->path());
        getConsoleAgents()->settings->inject_AvdInfo(mAvdInfo);

        const std::string programDir =
                android::base::System::get()->getProgramDirectory();
        const std::string resourcesDir =
                android::base::PathUtils::join(programDir, "resources");
        const std::filesystem::path vulkanDir = utf8ToPath(
                android::base::PathUtils::join(programDir, "lib64", "vulkan"));

        std::vector<std::filesystem::path> resourcePaths = {
                utf8ToPath(mTempDir->path()),
                utf8ToPath(resourcesDir),
                utf8ToPath(programDir),
        };
        ASSERT_TRUE(ver_initialize(resourcePaths, nullptr, nullptr, vulkanDir));
    }

    void TearDown() override {
        VirtualSceneManager::uninitialize();
        ver_cleanup();
        VirtualSceneManager::setAnimationState(true);

        getConsoleAgents()->settings->inject_AvdInfo(nullptr);
        if (mAvdInfo) {
            avdInfo_free(mAvdInfo);
            mAvdInfo = nullptr;
        }
        AndroidHwConfig* hw = getConsoleAgents()->settings->hw();
        androidHwConfig_done(hw);
        *hw = mSavedHwConfig;
        mTempDir.reset();
    }

    void setEnvironmentIni(const std::string& content) {
        if (!mAvdInfo->environmentIni) {
            mAvdInfo->environmentIni = iniFile_newEmpty(nullptr);
            ASSERT_NE(mAvdInfo->environmentIni, nullptr);
        }
        ASSERT_TRUE(iniFile_reload(mAvdInfo->environmentIni, content.c_str()));
    }

    std::unique_ptr<android::base::TestTempDir> mTempDir;
    AndroidHwConfig mSavedHwConfig = {};
    AvdInfo* mAvdInfo = nullptr;
};

TEST_F(VirtualSceneManagerTest,
       SubscribeBeforeInitStreamsUnknownThenPlayingFramesAndReset) {
    // Unknown scene names and null callbacks are rejected without crashing.
    ScopedAnimationSubscription invalidSub(
            "nonexistent", [](const VirtualSceneAnimationInfo&) {});
    EXPECT_EQ(invalidSub.id(), 0u);
    EXPECT_EQ(VirtualSceneManager::subscribeAnimationInfo(
                      VIRTUAL_SCENE_ENVIRONMENT_NAME, nullptr, nullptr),
              0u);
    VirtualSceneManager::unsubscribeAnimationInfo(0);

    // Copy default.mp4 to a non-ASCII Unicode filename in the AVD directory to
    // exercise Unicode video path resolution on boot.
    const std::string defaultVideoPath = android::base::PathUtils::join(
            android::base::System::get()->getProgramDirectory(), "resources",
            "default.mp4");
    const std::filesystem::path srcPath = utf8ToPath(defaultVideoPath);
    std::error_code ec;
    ASSERT_TRUE(std::filesystem::exists(srcPath, ec) && !ec)
            << "Missing test video resource at " << defaultVideoPath;

    const std::filesystem::path dstPath =
            utf8ToPath(mTempDir->path()) / utf8ToPath(kUnicodeVideoFilename);
    ASSERT_TRUE(std::filesystem::copy_file(srcPath, dstPath, ec) && !ec)
            << "Failed to copy test video to Unicode path: " << ec.message();
    ASSERT_TRUE(ver_scene_config_file_exists(VerSceneConfig(
            VerSceneConfig::Mode::VideoFile, kUnicodeVideoFilename)));
    ASSERT_TRUE(ver_scene_config_file_exists(
            VerSceneConfig(VerSceneConfig::Mode::VideoFile,
                           android::base::PathUtils::join(
                                   mTempDir->path(), kUnicodeVideoFilename))));
    EXPECT_FALSE(ver_scene_config_file_exists(
            VerSceneConfig(VerSceneConfig::Mode::VideoFile, "")));

    const std::string envIni =
            std::string("version = 1\nscene.mode = videofile:") +
            kUnicodeVideoFilename + "\nbackground.enabled = false\n";
    setEnvironmentIni(envIni);

    // Simulate animation state having been toggled off prior to initialize().
    VirtualSceneManager::setAnimationState(false);

    std::mutex eventMutex;
    std::condition_variable eventCv;
    std::vector<VirtualSceneAnimationInfo> infoEvents;
    std::vector<VirtualSceneAnimationInfo> secondaryEvents;
    std::vector<bool> stateEvents;

    // Subscribe prior to initialize() using both nullptr (default scene) and
    // explicit "environment": each must synchronously emit STATE_UNKNOWN once.
    ScopedAnimationSubscription sub(
            nullptr, [&](const VirtualSceneAnimationInfo& info) {
                {
                    std::lock_guard<std::mutex> lock(eventMutex);
                    infoEvents.push_back(info);
                }
                eventCv.notify_all();
            });
    ScopedAnimationSubscription secondarySub(
            VIRTUAL_SCENE_ENVIRONMENT_NAME,
            [&](const VirtualSceneAnimationInfo& info) {
                std::lock_guard<std::mutex> lock(eventMutex);
                secondaryEvents.push_back(info);
            });
    ASSERT_NE(sub.id(), 0u);
    ASSERT_NE(secondarySub.id(), 0u);
    {
        std::lock_guard<std::mutex> lock(eventMutex);
        ASSERT_EQ(infoEvents.size(), 1u);
        EXPECT_EQ(infoEvents[0].state, VIRTUAL_SCENE_ANIMATION_STATE_UNKNOWN);
        EXPECT_EQ(infoEvents[0].durationUs, 0u);
        ASSERT_EQ(secondaryEvents.size(), 1u);
        EXPECT_EQ(secondaryEvents[0].state,
                  VIRTUAL_SCENE_ANIMATION_STATE_UNKNOWN);
    }

    auto* statePublisher = static_cast<AnimationStatePublisher*>(
            VirtualSceneManager::getAnimationStateEventListener());
    ASSERT_NE(statePublisher, nullptr);
    AnimationStateListener stateListener(statePublisher, [&](bool playing) {
        std::lock_guard<std::mutex> lock(eventMutex);
        stateEvents.push_back(playing);
    });

    ASSERT_TRUE(VirtualSceneManager::initialize(
            /*initBackgroundService=*/true, /*transparentDisplay=*/true));
    EXPECT_TRUE(VirtualSceneManager::getAnimationState());

    {
        std::unique_lock<std::mutex> lock(eventMutex);
        ASSERT_FALSE(stateEvents.empty());
        EXPECT_TRUE(stateEvents.front());

        ASSERT_GE(infoEvents.size(), 2u);
        EXPECT_EQ(infoEvents[1].state, VIRTUAL_SCENE_ANIMATION_STATE_PLAYING);
        EXPECT_FLOAT_EQ(infoEvents[1].playbackSpeed, 1.0f);
        EXPECT_EQ(infoEvents[1].playbackPositionUs, 0u);
        EXPECT_GT(infoEvents[1].durationUs, 0u);

        const bool advanced = eventCv.wait_for(lock, kFrameEventTimeout, [&]() {
            return std::any_of(infoEvents.begin() + 1, infoEvents.end(),
                               [](const VirtualSceneAnimationInfo& info) {
                                   return info.playbackPositionUs > 0;
                               });
        });
        ASSERT_TRUE(advanced);
        EXPECT_EQ(infoEvents.back().state,
                  VIRTUAL_SCENE_ANIMATION_STATE_PLAYING);
        EXPECT_EQ(infoEvents.back().durationUs, infoEvents[1].durationUs);
        EXPECT_GE(secondaryEvents.size(), 2u);
    }

    // Pause via updateAnimationInfo() notifies active subscribers; double
    // unsubscribe on secondarySub is idempotent and stops further delivery.
    const uint64_t secondaryId = secondarySub.id();
    secondarySub.reset();
    VirtualSceneManager::unsubscribeAnimationInfo(secondaryId);
    size_t secondaryCountAfterUnsub = 0;
    {
        std::lock_guard<std::mutex> lock(eventMutex);
        secondaryCountAfterUnsub = secondaryEvents.size();
    }

    VirtualSceneAnimationUpdate pauseUpdate = {};
    pauseUpdate.hasState = true;
    pauseUpdate.state = VIRTUAL_SCENE_ANIMATION_STATE_PAUSED;
    pauseUpdate.hasPlaybackSpeed = true;
    pauseUpdate.playbackSpeed = 1.5f;
    ASSERT_TRUE(VirtualSceneManager::updateAnimationInfo(
            VIRTUAL_SCENE_ENVIRONMENT_NAME, &pauseUpdate));
    {
        std::lock_guard<std::mutex> lock(eventMutex);
        EXPECT_EQ(infoEvents.back().state,
                  VIRTUAL_SCENE_ANIMATION_STATE_PAUSED);
        EXPECT_FLOAT_EQ(infoEvents.back().playbackSpeed, 1.5f);
        EXPECT_EQ(secondaryEvents.size(), secondaryCountAfterUnsub);
    }

    // Uninitializing transitions active subscribers back to STATE_UNKNOWN, and
    // re-initializing succeeds cleanly with STATE_PLAYING again.
    VirtualSceneManager::uninitialize();
    {
        std::lock_guard<std::mutex> lock(eventMutex);
        EXPECT_EQ(infoEvents.back().state,
                  VIRTUAL_SCENE_ANIMATION_STATE_UNKNOWN);
        EXPECT_EQ(infoEvents.back().durationUs, 0u);
    }

    ASSERT_TRUE(VirtualSceneManager::initialize(
            /*initBackgroundService=*/false, /*transparentDisplay=*/true));
    {
        std::lock_guard<std::mutex> lock(eventMutex);
        EXPECT_EQ(infoEvents.back().state,
                  VIRTUAL_SCENE_ANIMATION_STATE_PLAYING);
        EXPECT_GT(infoEvents.back().durationUs, 0u);
    }
}

TEST_F(VirtualSceneManagerTest,
       InitializeWithNonTimedScenesPreservesPausedAnimationState) {
    // 1. Static color scene preserves saved false animation state.
    {
        const std::string envIni =
                "version = 1\nscene.mode = color:#112233\nbackground.enabled = "
                "false\n";
        setEnvironmentIni(envIni);
        VirtualSceneManager::setAnimationState(false);

        std::vector<VirtualSceneAnimationInfo> infoEvents;
        ScopedAnimationSubscription sub(
                "", [&](const VirtualSceneAnimationInfo& info) {
                    infoEvents.push_back(info);
                });
        ASSERT_NE(sub.id(), 0u);
        ASSERT_EQ(infoEvents.size(), 1u);
        EXPECT_EQ(infoEvents[0].state, VIRTUAL_SCENE_ANIMATION_STATE_UNKNOWN);

        ASSERT_TRUE(VirtualSceneManager::initialize(
                /*initBackgroundService=*/false, /*transparentDisplay=*/true));
        EXPECT_FALSE(VirtualSceneManager::getAnimationState());
        EXPECT_EQ(infoEvents.size(), 1u);

        VirtualSceneAnimationInfo info = {};
        ASSERT_TRUE(VirtualSceneManager::getAnimationInfo(
                VIRTUAL_SCENE_ENVIRONMENT_NAME, &info));
        EXPECT_EQ(info.state, VIRTUAL_SCENE_ANIMATION_STATE_UNKNOWN);
        EXPECT_EQ(info.durationUs, 0u);
        VirtualSceneManager::uninitialize();
    }

    // 2. Non-timed 3D virtualscene (modeSupportsAnimations == true, durationUs
    // == 0) also preserves saved false TV animation state on boot.
    {
        const std::string envIni =
                "version = 1\nscene.mode = mesh3d\nbackground.enabled = "
                "false\n";
        setEnvironmentIni(envIni);
        VirtualSceneManager::setAnimationState(false);

        ASSERT_TRUE(VirtualSceneManager::initialize(
                /*initBackgroundService=*/false, /*transparentDisplay=*/false));
        EXPECT_FALSE(VirtualSceneManager::getAnimationState());

        VirtualSceneAnimationInfo info = {};
        ASSERT_TRUE(VirtualSceneManager::getAnimationInfo(
                VIRTUAL_SCENE_ENVIRONMENT_NAME, &info));
        EXPECT_EQ(info.state, VIRTUAL_SCENE_ANIMATION_STATE_UNKNOWN);
        EXPECT_EQ(info.durationUs, 0u);
    }
}

TEST_F(VirtualSceneManagerTest,
       BackgroundServiceStartFailureRollsBackAndAllowsRepeatedInit) {
    const std::string envIni =
            "version = 1\nscene.mode = videofile:default.mp4\n"
            "background.enabled = false\n";
    setEnvironmentIni(envIni);
    VirtualSceneManager::setAnimationState(false);

    std::mutex eventMutex;
    std::condition_variable eventCv;
    std::vector<VirtualSceneAnimationInfo> infoEvents;
    std::vector<bool> stateEvents;

    ScopedAnimationSubscription sub(
            VIRTUAL_SCENE_ENVIRONMENT_NAME,
            [&](const VirtualSceneAnimationInfo& info) {
                {
                    std::lock_guard<std::mutex> lock(eventMutex);
                    infoEvents.push_back(info);
                }
                eventCv.notify_all();
            });
    ASSERT_NE(sub.id(), 0u);

    auto* statePublisher = static_cast<AnimationStatePublisher*>(
            VirtualSceneManager::getAnimationStateEventListener());
    ASSERT_NE(statePublisher, nullptr);
    AnimationStateListener stateListener(statePublisher, [&](bool playing) {
        std::lock_guard<std::mutex> lock(eventMutex);
        stateEvents.push_back(playing);
    });

    // Invalid display dimensions cause BackgroundUpdateService::start() to
    // fail; initialize() must roll back the scene, dispatcher state, settings,
    // and animation-state listeners.
    AndroidHwConfig* hw = getConsoleAgents()->settings->hw();
    hw->hw_lcd_width = kInvalidDisplayWidth;
    EXPECT_FALSE(VirtualSceneManager::initialize(
            /*initBackgroundService=*/true, /*transparentDisplay=*/true));
    EXPECT_FALSE(VirtualSceneManager::getAnimationState());
    {
        std::lock_guard<std::mutex> lock(eventMutex);
        EXPECT_EQ(stateEvents, (std::vector<bool>{true, false}));
        ASSERT_FALSE(infoEvents.empty());
        EXPECT_EQ(infoEvents.back().state,
                  VIRTUAL_SCENE_ANIMATION_STATE_UNKNOWN);
        EXPECT_EQ(infoEvents.back().durationUs, 0u);
    }
    VirtualSceneAnimationInfo info = {};
    ASSERT_TRUE(VirtualSceneManager::getAnimationInfo(
            VIRTUAL_SCENE_ENVIRONMENT_NAME, &info));
    EXPECT_EQ(info.state, VIRTUAL_SCENE_ANIMATION_STATE_UNKNOWN);
    EXPECT_EQ(info.durationUs, 0u);

    // Restoring valid dimensions must allow repeated initialize(true, ...) ->
    // uninitialize() cycles with background frame delivery in each cycle.
    hw->hw_lcd_width = kTestDisplayWidth;
    for (int cycle = 0; cycle < 2; ++cycle) {
        size_t cycleStart = 0;
        {
            std::lock_guard<std::mutex> lock(eventMutex);
            cycleStart = infoEvents.size();
        }
        ASSERT_TRUE(VirtualSceneManager::initialize(
                /*initBackgroundService=*/true, /*transparentDisplay=*/true))
                << "cycle " << cycle;
        EXPECT_TRUE(VirtualSceneManager::getAnimationState());
        {
            std::unique_lock<std::mutex> lock(eventMutex);
            const bool advanced = eventCv.wait_for(lock, kFrameEventTimeout, [&]() {
                return std::any_of(
                        infoEvents.begin() + cycleStart, infoEvents.end(),
                        [](const VirtualSceneAnimationInfo& ev) {
                            return ev.state ==
                                           VIRTUAL_SCENE_ANIMATION_STATE_PLAYING &&
                                   ev.durationUs > 0 &&
                                   ev.playbackPositionUs > 0;
                        });
            });
            ASSERT_TRUE(advanced) << "cycle " << cycle;
        }
        VirtualSceneManager::uninitialize();
        {
            std::lock_guard<std::mutex> lock(eventMutex);
            EXPECT_EQ(infoEvents.back().state,
                      VIRTUAL_SCENE_ANIMATION_STATE_UNKNOWN)
                    << "cycle " << cycle;
            EXPECT_EQ(infoEvents.back().durationUs, 0u) << "cycle " << cycle;
        }
    }
}

TEST_F(VirtualSceneManagerTest,
       UninitializeWithExtraSceneUserAndUserLifecycleRaces) {
    const std::string envIni =
            "version = 1\nscene.mode = videofile:default.mp4\n"
            "background.enabled = false\n";
    setEnvironmentIni(envIni);

    std::mutex eventMutex;
    std::condition_variable eventCv;
    std::vector<VirtualSceneAnimationInfo> infoEvents;
    ScopedAnimationSubscription sub(
            VIRTUAL_SCENE_ENVIRONMENT_NAME,
            [&](const VirtualSceneAnimationInfo& info) {
                {
                    std::lock_guard<std::mutex> lock(eventMutex);
                    infoEvents.push_back(info);
                }
                eventCv.notify_all();
            });
    ASSERT_NE(sub.id(), 0u);

    auto waitForFrameSince = [&](size_t startIdx) {
        std::unique_lock<std::mutex> lock(eventMutex);
        return eventCv.wait_for(lock, kFrameEventTimeout, [&]() {
            return std::any_of(
                    infoEvents.begin() + startIdx, infoEvents.end(),
                    [](const VirtualSceneAnimationInfo& ev) {
                        return ev.state ==
                                       VIRTUAL_SCENE_ANIMATION_STATE_PLAYING &&
                               ev.durationUs > 0 && ev.playbackPositionUs > 0;
                    });
        });
    };

    // Uninitializing while an extra scene user (e.g. RenderedCameraDevice) is
    // still registered must stop the update thread before
    // BackgroundUpdateService teardown and reset mNumUsers so the next
    // initialize() still starts updates.
    ASSERT_TRUE(VirtualSceneManager::initialize(
            /*initBackgroundService=*/true, /*transparentDisplay=*/true));
    ASSERT_TRUE(VirtualSceneManager::addSceneUser());
    VirtualSceneManager::uninitialize();
    // Late removeSceneUser() after uninitialize() must be a safe no-op.
    VirtualSceneManager::removeSceneUser();

    size_t startIdx = 0;
    {
        std::lock_guard<std::mutex> lock(eventMutex);
        startIdx = infoEvents.size();
    }
    ASSERT_TRUE(VirtualSceneManager::initialize(
            /*initBackgroundService=*/true, /*transparentDisplay=*/true));
    ASSERT_TRUE(waitForFrameSince(startIdx));
    VirtualSceneManager::uninitialize();

    // Concurrent addSceneUser()/removeSceneUser() across 0 <-> 1 transitions
    // must not deadlock stopSceneUpdateThread() or lose the update thread.
    ASSERT_TRUE(VirtualSceneManager::initialize(
            /*initBackgroundService=*/false, /*transparentDisplay=*/true));
    auto toggleWorker = []() {
        for (int i = 0; i < kConcurrentUserToggleIterations; ++i) {
            if (VirtualSceneManager::addSceneUser()) {
                VirtualSceneManager::removeSceneUser();
            }
        }
    };
    std::thread workerA(toggleWorker);
    std::thread workerB(toggleWorker);
    workerA.join();
    workerB.join();

    {
        std::lock_guard<std::mutex> lock(eventMutex);
        startIdx = infoEvents.size();
    }
    ASSERT_TRUE(VirtualSceneManager::addSceneUser());
    ASSERT_TRUE(waitForFrameSince(startIdx));
    VirtualSceneManager::removeSceneUser();
    VirtualSceneManager::uninitialize();
}

}  // namespace
}  // namespace virtualscene
}  // namespace android
