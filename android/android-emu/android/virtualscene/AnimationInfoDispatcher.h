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

#pragma once

#include <algorithm>
#include <cstdint>
#include <mutex>
#include <vector>

#include "android/emulation/control/virtual_scene_agent.h"

namespace android {
namespace virtualscene {

inline bool animationInfoEquals(const VirtualSceneAnimationInfo& a,
                                const VirtualSceneAnimationInfo& b) {
    return a.state == b.state && a.playbackSpeed == b.playbackSpeed &&
           a.playbackPositionUs == b.playbackPositionUs &&
           a.durationUs == b.durationUs;
}

// Thread-safe stateful dispatcher that delivers the latest sequence-ordered
// VirtualSceneAnimationInfo synchronously on subscribe and on every subsequent
// state change while dropping stale lower-sequence snapshots.
class AnimationInfoDispatcher {
public:
    uint64_t subscribe(uint64_t snapshotSeq,
                       const VirtualSceneAnimationInfo& snapshotInfo,
                       void* context,
                       AnimationInfoCallback callback) {
        if (!callback) {
            return 0;
        }
        std::lock_guard<std::mutex> lock(mMutex);
        advanceLocked(snapshotSeq, snapshotInfo);
        const uint64_t id = mNextId++;
        mSubscribers.push_back({id, context, callback});
        callback(context, &mCurrentInfo);
        return id;
    }

    void unsubscribe(uint64_t subscriptionId) {
        if (subscriptionId == 0) {
            return;
        }
        std::lock_guard<std::mutex> lock(mMutex);
        mSubscribers.erase(
                std::remove_if(mSubscribers.begin(), mSubscribers.end(),
                               [subscriptionId](const Subscriber& sub) {
                                   return sub.id == subscriptionId;
                               }),
                mSubscribers.end());
    }

    void publish(uint64_t seq, const VirtualSceneAnimationInfo& info) {
        std::lock_guard<std::mutex> lock(mMutex);
        advanceLocked(seq, info);
    }

    size_t subscriberCount() const {
        std::lock_guard<std::mutex> lock(mMutex);
        return mSubscribers.size();
    }

private:
    struct Subscriber {
        uint64_t id = 0;
        void* context = nullptr;
        AnimationInfoCallback callback = nullptr;
    };

    void advanceLocked(uint64_t seq, const VirtualSceneAnimationInfo& info) {
        if (seq <= mLastSeq) {
            return;
        }
        mLastSeq = seq;
        if (animationInfoEquals(info, mCurrentInfo)) {
            return;
        }
        mCurrentInfo = info;
        mCurrentInfo.scene = VIRTUAL_SCENE_ENVIRONMENT_NAME;
        for (const auto& sub : mSubscribers) {
            sub.callback(sub.context, &mCurrentInfo);
        }
    }

    mutable std::mutex mMutex;
    uint64_t mNextId = 1;
    uint64_t mLastSeq = 0;
    VirtualSceneAnimationInfo mCurrentInfo = {
            VIRTUAL_SCENE_ENVIRONMENT_NAME,
            VIRTUAL_SCENE_ANIMATION_STATE_UNKNOWN,
            0.0f,
            0,
            0,
    };
    std::vector<Subscriber> mSubscribers;
};

}  // namespace virtualscene
}  // namespace android
