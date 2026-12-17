/*
 * Copyright (C) 2026 The Android Open Source Project
 *
 * Licensed under the Apache License, Version 2.0 (the "License");
 * you may not use this file except in compliance with the License.
 * You may obtain a copy of the License at
 *
 *      http://www.apache.org/licenses/LICENSE-2.0
 *
 * Unless required by applicable law or agreed to in writing, software
 * distributed under the License is distributed on an "AS IS" BASIS,
 * WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
 * See the License for the specific language governing permissions and
 * limitations under the License.
 */

#include "android-base/file.h"

#if !defined(_WIN32)

#include <errno.h>
#include <stdlib.h>
#include <unistd.h>

#include <cstddef>
#include <memory>
#include <string>
#include <vector>

namespace android {
namespace base {
namespace {

struct FreeDeleter {
    void operator()(char* ptr) const noexcept { ::free(ptr); }
};

}  // namespace

bool Readlink(const std::string& path, std::string* result) {
    if (result == nullptr) {
        errno = EINVAL;
        return false;
    }
    result->clear();

    constexpr size_t kInitialBufSize = 256;
    constexpr size_t kMaxBufSize = 64 * 1024;
    std::vector<char> buf(kInitialBufSize);

    while (true) {
        const ssize_t size = ::readlink(path.c_str(), buf.data(), buf.size());
        if (size < 0) {
            if (errno == EINTR) {
                continue;
            }
            return false;
        }
        if (static_cast<size_t>(size) < buf.size()) {
            result->assign(buf.data(), static_cast<size_t>(size));
            return true;
        }
        if (buf.size() >= kMaxBufSize) {
            errno = ENAMETOOLONG;
            return false;
        }
        buf.resize(buf.size() * 2);
    }
}

bool Realpath(const std::string& path, std::string* result) {
    if (result == nullptr) {
        errno = EINVAL;
        return false;
    }
    result->clear();

    char* resolved = nullptr;
    do {
        resolved = ::realpath(path.c_str(), nullptr);
    } while (resolved == nullptr && errno == EINTR);

    if (resolved == nullptr) {
        return false;
    }
    std::unique_ptr<char, FreeDeleter> guard(resolved);
    result->assign(guard.get());
    return true;
}

}  // namespace base
}  // namespace android

#endif  // !defined(_WIN32)
