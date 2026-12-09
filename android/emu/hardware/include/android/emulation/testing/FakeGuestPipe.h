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

#include <stddef.h>
#include <stdint.h>

#include <functional>
#include <string>
#include <utility>

#include "aemu/base/async/ThreadLooper.h"
#include "host-common/android_pipe_base.h"
#include "host-common/android_pipe_device.h"

namespace android {
namespace testing {

inline void drainThreadLooper() {
    base::Looper* looper = base::ThreadLooper::get();
    if (looper != nullptr) {
        looper->runWithDeadlineMs(base::Looper::kDurationInfinite);
    }
}

inline bool connectGuestPipe(void* hwpipe,
                             void** internalPipe,
                             const char* service) {
    *internalPipe = android_pipe_guest_open(hwpipe);
    if (*internalPipe == nullptr) {
        return false;
    }
    const std::string handshake = std::string("pipe:") + service;
    AndroidPipeBuffer buf = {
            reinterpret_cast<uint8_t*>(const_cast<char*>(handshake.c_str())),
            handshake.size() + 1,
    };
    const int len = static_cast<int>(handshake.size() + 1);
    if (android_pipe_guest_send(internalPipe, &buf, 1) != len) {
        if (*internalPipe != nullptr) {
            android_pipe_guest_close(*internalPipe, PIPE_CLOSE_GRACEFUL);
            *internalPipe = nullptr;
        }
        return false;
    }
    return true;
}

class ScopeCleanup {
public:
    explicit ScopeCleanup(std::function<void()> fn) : mFn(std::move(fn)) {}
    ~ScopeCleanup() {
        if (mFn) {
            mFn();
        }
    }
    ScopeCleanup(const ScopeCleanup&) = delete;
    ScopeCleanup& operator=(const ScopeCleanup&) = delete;

private:
    std::function<void()> mFn;
};

struct FakeGuestPipe {
    static constexpr size_t kRecvChunkBytes = 64;

    static void closeFromHostCallback(void* hwpipe) {
        // Real goldfish_pipe hardware signals PIPE_WAKE_CLOSED to the guest
        // kernel and defers teardown until the guest issues PIPE_CMD_CLOSE
        // (android_pipe_guest_close).
        auto* self = static_cast<FakeGuestPipe*>(hwpipe);
        self->closedByHost = true;
        ++self->closeFromHostCount;
    }
    static void signalWakeCallback(void* hwpipe, unsigned flags) {
        static_cast<FakeGuestPipe*>(hwpipe)->wakeFlags |= flags;
    }
    static int getPipeIdCallback(void* hwpipe) {
        return static_cast<FakeGuestPipe*>(hwpipe)->pipeId;
    }

    static constexpr AndroidPipeHwFuncs kVtbl = {
            &closeFromHostCallback,
            &signalWakeCallback,
            &getPipeIdCallback,
    };

    const AndroidPipeHwFuncs* vtbl = &kVtbl;
    int pipeId = 0;
    void* internalPipe = nullptr;
    bool closedByHost = false;
    int closeFromHostCount = 0;
    unsigned wakeFlags = 0;

    explicit FakeGuestPipe(int id) : pipeId(id) {}

    bool connect(const char* service) {
        return connectGuestPipe(this, &internalPipe, service);
    }

    int send(const char* data, size_t size) {
        AndroidPipeBuffer buf = {
                reinterpret_cast<uint8_t*>(const_cast<char*>(data)),
                size,
        };
        return android_pipe_guest_send(&internalPipe, &buf, 1);
    }

    std::string recvAll() {
        std::string out;
        uint8_t chunk[kRecvChunkBytes];
        while (internalPipe != nullptr) {
            AndroidPipeBuffer buf = {chunk, sizeof(chunk)};
            const int n = android_pipe_guest_recv(internalPipe, &buf, 1);
            if (n <= 0) {
                break;
            }
            out.append(reinterpret_cast<const char*>(chunk),
                       static_cast<size_t>(n));
        }
        return out;
    }

    void closeFromGuest() {
        if (internalPipe != nullptr) {
            android_pipe_guest_close(internalPipe, PIPE_CLOSE_GRACEFUL);
            internalPipe = nullptr;
        }
    }
};

// Models VirtIOVSockDev / VSockStream behavior:
// - signalWake on vtblMain() synchronously drains android_pipe_guest_recv().
// - During snapshot load, vtbl can point to vtblNoWake() (no-op signalWake)
//   and android_pipe_guest_pre_load/post_load are not called.
struct VsockLikeGuestPipe {
    static constexpr size_t kRecvChunkBytes = 64;

    static void closeFromHostCallback(void* hwpipe) {
        auto* self = static_cast<VsockLikeGuestPipe*>(hwpipe);
        self->closedByHost = true;
        ++self->closeFromHostCount;
        self->internalPipe = nullptr;
    }
    static void signalWakeMainCallback(void* hwpipe, unsigned flags) {
        auto* self = static_cast<VsockLikeGuestPipe*>(hwpipe);
        self->wakeFlags |= flags;
        if (self->internalPipe == nullptr) {
            return;
        }
        uint8_t chunk[kRecvChunkBytes];
        while (true) {
            AndroidPipeBuffer buf = {chunk, sizeof(chunk)};
            const int n = android_pipe_guest_recv(self->internalPipe, &buf, 1);
            if (n <= 0) {
                break;
            }
            self->hostToGuestBuf.append(reinterpret_cast<const char*>(chunk),
                                        static_cast<size_t>(n));
        }
    }
    static void signalWakeNoOpCallback(void* hwpipe, unsigned /*flags*/) {
        static_cast<VsockLikeGuestPipe*>(hwpipe)->droppedWakeCount++;
    }
    static int getPipeIdCallback(void* /*hwpipe*/) { return 0; }

    static const AndroidPipeHwFuncs* vtblMain() {
        static const AndroidPipeHwFuncs kVtbl = {
                &closeFromHostCallback,
                &signalWakeMainCallback,
                &getPipeIdCallback,
        };
        return &kVtbl;
    }
    static const AndroidPipeHwFuncs* vtblNoWake() {
        static const AndroidPipeHwFuncs kVtbl = {
                &closeFromHostCallback,
                &signalWakeNoOpCallback,
                &getPipeIdCallback,
        };
        return &kVtbl;
    }

    const AndroidPipeHwFuncs* vtbl = vtblMain();
    void* internalPipe = nullptr;
    bool closedByHost = false;
    int closeFromHostCount = 0;
    unsigned wakeFlags = 0;
    int droppedWakeCount = 0;
    std::string hostToGuestBuf;

    explicit VsockLikeGuestPipe(
            const AndroidPipeHwFuncs* initialVtbl = vtblMain())
        : vtbl(initialVtbl) {}

    bool connect(const char* service) {
        return connectGuestPipe(this, &internalPipe, service);
    }

    void closeFromGuest() {
        if (internalPipe != nullptr) {
            android_pipe_guest_close(internalPipe, PIPE_CLOSE_GRACEFUL);
            internalPipe = nullptr;
        }
    }
};

}  // namespace testing
}  // namespace android
