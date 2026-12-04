// Copyright (C) 2018 The Android Open Source Project
//
// This software is licensed under the terms of the GNU General Public
// License version 2, as published by the Free Software Foundation, and
// may be copied, distributed, and modified under those terms.
//
// This program is distributed in the hope that it will be useful,
// but WITHOUT ANY WARRANTY; without even the implied warranty of
// MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
// GNU General Public License for more details.

#include "android/snapshot/Snapshot.h"

#include "aemu/base/files/PathUtils.h"
#include "android/console.h"
#include "android/emulation/control/virtual_scene_agent.h"
#include "android/emulation/testing/MockAndroidAgentFactory.h"
#include "android/featurecontrol/testing/FeatureControlTest.h"
#include "android/protobuf/LoadSave.h"
#include "host-common/Features.h"

#include <gtest/gtest.h>

#include <limits>
#include <memory>
#include <optional>
#include <string>
#include <unordered_set>

namespace android {
namespace snapshot {

namespace fc = android::featurecontrol;
using fc::Feature;

class SnapshotFeatureControlTest : public fc::FeatureControlTest {
protected:
    void SetUp() override {
        FeatureControlTest::SetUp();
        mSnapshot.reset(new Snapshot("testSnapshot", mTempDir->path()));
    }

    void reload() {
        mSnapshot.reset(new Snapshot("testSnapshot", mTempDir->path()));
    }

    std::unique_ptr<Snapshot> mSnapshot;

private:
    std::string mConfigPath;
};

// Checks that the current set of features is saved and loaded
// correctly when saving the snapshot protobuf.
//
// It doesn't matter what feature flags are set currently;
// the snapshot should save and load with matching features.
TEST_F(SnapshotFeatureControlTest, writeConfigFeatureFlags) {
    mSnapshot->initProto();
    mSnapshot->saveEnabledFeatures();
    mSnapshot->writeSnapshotToDisk();

    reload();
    EXPECT_TRUE(mSnapshot->isCompatibleWithCurrentFeatures());
}

// Checks that insensitive features are ignored by the snapshot
// and don't affect the validation on load.
TEST_F(SnapshotFeatureControlTest, checkInsensitiveFeatureIgnored) {
    mSnapshot->initProto();
    mSnapshot->saveEnabledFeatures();
    mSnapshot->writeSnapshotToDisk();

    reload();

    for (auto f : Snapshot::getSnapshotInsensitiveFeatures()) {
        fc::setEnabledOverride(f, true);
        EXPECT_TRUE(mSnapshot->isCompatibleWithCurrentFeatures());
        fc::setEnabledOverride(f, false);
        EXPECT_TRUE(mSnapshot->isCompatibleWithCurrentFeatures());
    }
}

// Checks that features sensitive to snapshot are not ignored
// and cause a load failure if the feature setting mismatches.
TEST_F(SnapshotFeatureControlTest, checkSensitiveFeatures) {
    mSnapshot->initProto();
    mSnapshot->saveEnabledFeatures();
    mSnapshot->writeSnapshotToDisk();

    reload();

    for (const auto feature : android::featurecontrol::allFeatures()) {

        if (Snapshot::isFeatureSnapshotInsensitive(feature))
            continue;

        fc::setEnabledOverride(feature, false);
        bool failDisabled = !mSnapshot->isCompatibleWithCurrentFeatures();
        fc::setEnabledOverride(feature, true);
        bool failEnabled = !mSnapshot->isCompatibleWithCurrentFeatures();

        EXPECT_TRUE(failDisabled || failEnabled);
    }
}

namespace {

struct RecordedVirtualSceneCalls {
    int reloadEnvironmentCount = 0;
    int reloadWithAnimationStateCount = 0;
    int updateAnimationInfoCount = 0;
    std::string lastEnvironmentIni;
    std::optional<VirtualSceneAnimationUpdate> lastInitialAnimation;
    std::optional<VirtualSceneAnimationUpdate> lastStandaloneUpdate;
    std::optional<VirtualSceneAnimationInfo> mockAnimationInfo;
};

RecordedVirtualSceneCalls* gRecordedCalls = nullptr;

const QAndroidVirtualSceneAgent kRecordingVirtualSceneAgent = {
        .reloadEnvironment = [](const char* environmentData) -> bool {
            gRecordedCalls->reloadEnvironmentCount++;
            gRecordedCalls->lastEnvironmentIni =
                    environmentData ? environmentData : "";
            return true;
        },
        .getAnimationInfo = [](const char* /*scene*/,
                               VirtualSceneAnimationInfo* outInfo) -> bool {
            if (!outInfo || !gRecordedCalls->mockAnimationInfo.has_value()) {
                return false;
            }
            *outInfo = *gRecordedCalls->mockAnimationInfo;
            return true;
        },
        .updateAnimationInfo =
                [](const char* /*scene*/,
                   const VirtualSceneAnimationUpdate* update) -> bool {
            gRecordedCalls->updateAnimationInfoCount++;
            if (update) {
                gRecordedCalls->lastStandaloneUpdate = *update;
            }
            return true;
        },
        .reloadEnvironmentWithAnimationState =
                [](const char* environmentData,
                   const VirtualSceneAnimationUpdate* initialAnimation)
                -> bool {
            gRecordedCalls->reloadWithAnimationStateCount++;
            gRecordedCalls->lastEnvironmentIni =
                    environmentData ? environmentData : "";
            if (initialAnimation) {
                gRecordedCalls->lastInitialAnimation = *initialAnimation;
            } else {
                gRecordedCalls->lastInitialAnimation = std::nullopt;
            }
            return true;
        },
};

class VirtualSceneMockConsoleFactory
    : public android::emulation::MockAndroidConsoleFactory {
public:
    const QAndroidVirtualSceneAgent* android_get_QAndroidVirtualSceneAgent()
            const override {
        return &kRecordingVirtualSceneAgent;
    }
};

}  // namespace

class SnapshotVirtualSceneLoadTest : public SnapshotFeatureControlTest {
protected:
    void SetUp() override {
        SnapshotFeatureControlTest::SetUp();
        gRecordedCalls = &mCalls;
        android::emulation::injectConsoleAgents(
                VirtualSceneMockConsoleFactory());
        fc::setEnabledOverride(fc::AllowSnapshotMigration, true);
    }

    void TearDown() override {
        android::emulation::injectConsoleAgents(
                android::emulation::MockAndroidConsoleFactory());
        gRecordedCalls = nullptr;
        SnapshotFeatureControlTest::TearDown();
    }

    void writeSnapshotPb(const emulator_snapshot::VirtualEnvironmentScene& vs) {
        mSnapshot->initProto();
        const auto* baseInfo = mSnapshot->getGeneralInfo();
        ASSERT_NE(baseInfo, nullptr);

        emulator_snapshot::Snapshot pb = *baseInfo;
        pb.set_gfxstream(true);
        *pb.mutable_virtual_environment_scene() = vs;

        const std::string pbPath =
                android::base::PathUtils::join(mTempDir->path(), "snapshot.pb");
        ASSERT_EQ(android::protobuf::saveProtobuf(pbPath, pb),
                  android::protobuf::ProtobufSaveResult::Success);

        reload();
    }

    RecordedVirtualSceneCalls mCalls;
};

TEST_F(SnapshotVirtualSceneLoadTest,
       RestoresEnvironmentAndAnimationInSingleAtomicCall) {
    using SnapshotAnimState =
            emulator_snapshot::VirtualEnvironmentScene::AnimationState;

    emulator_snapshot::VirtualEnvironmentScene vs;
    vs.set_environment_ini("mode=videofile\nargument=video_a.mp4\n");
    auto& anim = (*vs.mutable_animation_states())["environment"];
    anim.set_state(SnapshotAnimState::STATE_PAUSED);
    anim.set_playback_speed(-1.5f);
    anim.set_playback_position_us(5'400'000);

    writeSnapshotPb(vs);
    ASSERT_TRUE(mSnapshot->load());

    EXPECT_EQ(mCalls.reloadWithAnimationStateCount, 1);
    EXPECT_EQ(mCalls.reloadEnvironmentCount, 0);
    EXPECT_EQ(mCalls.updateAnimationInfoCount, 0);
    EXPECT_EQ(mCalls.lastEnvironmentIni,
              "mode=videofile\nargument=video_a.mp4\n");
    ASSERT_TRUE(mCalls.lastInitialAnimation.has_value());
    EXPECT_TRUE(mCalls.lastInitialAnimation->hasState);
    EXPECT_EQ(mCalls.lastInitialAnimation->state,
              VIRTUAL_SCENE_ANIMATION_STATE_PAUSED);
    EXPECT_TRUE(mCalls.lastInitialAnimation->hasPlaybackSpeed);
    EXPECT_FLOAT_EQ(mCalls.lastInitialAnimation->playbackSpeed, -1.5f);
    EXPECT_TRUE(mCalls.lastInitialAnimation->hasPlaybackPositionUs);
    EXPECT_EQ(mCalls.lastInitialAnimation->playbackPositionUs, 5'400'000u);
}

TEST_F(SnapshotVirtualSceneLoadTest,
       PassesNullInitialAnimationWhenSavedStateIsUnknown) {
    using SnapshotAnimState =
            emulator_snapshot::VirtualEnvironmentScene::AnimationState;

    emulator_snapshot::VirtualEnvironmentScene vs;
    vs.set_environment_ini("mode=mesh3d\nargument=living_room\n");
    auto& anim = (*vs.mutable_animation_states())["environment"];
    anim.set_state(SnapshotAnimState::STATE_UNKNOWN);

    writeSnapshotPb(vs);
    ASSERT_TRUE(mSnapshot->load());

    EXPECT_EQ(mCalls.reloadWithAnimationStateCount, 1);
    EXPECT_EQ(mCalls.reloadEnvironmentCount, 0);
    EXPECT_EQ(mCalls.updateAnimationInfoCount, 0);
    EXPECT_FALSE(mCalls.lastInitialAnimation.has_value());
}

TEST_F(SnapshotVirtualSceneLoadTest,
       FallsBackToUpdateAnimationInfoWhenEnvironmentIniOmitted) {
    using SnapshotAnimState =
            emulator_snapshot::VirtualEnvironmentScene::AnimationState;

    emulator_snapshot::VirtualEnvironmentScene vs;
    auto& anim = (*vs.mutable_animation_states())["environment"];
    anim.set_state(SnapshotAnimState::STATE_PLAYING);
    anim.set_playback_speed(
            std::numeric_limits<float>::quiet_NaN());  // Non-finite ignored
    anim.set_playback_position_us(1'250'000);

    writeSnapshotPb(vs);
    ASSERT_TRUE(mSnapshot->load());

    EXPECT_EQ(mCalls.reloadWithAnimationStateCount, 0);
    EXPECT_EQ(mCalls.reloadEnvironmentCount, 0);
    EXPECT_EQ(mCalls.updateAnimationInfoCount, 1);
    ASSERT_TRUE(mCalls.lastStandaloneUpdate.has_value());
    EXPECT_TRUE(mCalls.lastStandaloneUpdate->hasState);
    EXPECT_EQ(mCalls.lastStandaloneUpdate->state,
              VIRTUAL_SCENE_ANIMATION_STATE_PLAYING);
    EXPECT_FALSE(mCalls.lastStandaloneUpdate->hasPlaybackSpeed);
    EXPECT_TRUE(mCalls.lastStandaloneUpdate->hasPlaybackPositionUs);
    EXPECT_EQ(mCalls.lastStandaloneUpdate->playbackPositionUs, 1'250'000u);
}

TEST_F(SnapshotVirtualSceneLoadTest,
       SavesVirtualSceneAnimationStateAndFiltersNonAnimatedScenes) {
    using SnapshotAnimState =
            emulator_snapshot::VirtualEnvironmentScene::AnimationState;

    // 1. When durationUs == 0 (and avdInfo() is nullptr),
    // virtual_environment_scene is omitted rather than written empty.
    mCalls.mockAnimationInfo = VirtualSceneAnimationInfo{
            "environment", VIRTUAL_SCENE_ANIMATION_STATE_PLAYING, 1.0f, 0, 0,
    };
    mSnapshot->initProto();
    mSnapshot->saveVirtualSceneState();
    ASSERT_TRUE(mSnapshot->writeSnapshotToDisk());

    reload();
    const auto* infoWithoutAnim = mSnapshot->getGeneralInfo();
    ASSERT_NE(infoWithoutAnim, nullptr);
    EXPECT_FALSE(infoWithoutAnim->has_virtual_environment_scene());

    // 2. When an animated scene (durationUs > 0) is active, animation state,
    // speed, and position in microseconds are persisted.
    mCalls.mockAnimationInfo = VirtualSceneAnimationInfo{
            "environment", VIRTUAL_SCENE_ANIMATION_STATE_PAUSED,
            -2.0f,         3'200'000,
            10'000'000,
    };
    mSnapshot->initProto();
    mSnapshot->saveVirtualSceneState();
    ASSERT_TRUE(mSnapshot->writeSnapshotToDisk());

    reload();
    const auto* infoWithAnim = mSnapshot->getGeneralInfo();
    ASSERT_NE(infoWithAnim, nullptr);
    ASSERT_TRUE(infoWithAnim->has_virtual_environment_scene());
    const auto& animMap =
            infoWithAnim->virtual_environment_scene().animation_states();
    auto it = animMap.find("environment");
    ASSERT_NE(it, animMap.end());
    EXPECT_EQ(it->second.state(), SnapshotAnimState::STATE_PAUSED);
    EXPECT_FLOAT_EQ(it->second.playback_speed(), -2.0f);
    EXPECT_EQ(it->second.playback_position_us(), 3'200'000u);
}

}  // namespace snapshot
}  // namespace android
