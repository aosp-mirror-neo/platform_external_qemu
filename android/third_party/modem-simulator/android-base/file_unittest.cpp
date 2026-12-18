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

#include <android-base/file.h>

#include <gtest/gtest.h>

#if !defined(_WIN32)
#include <errno.h>
#include <fcntl.h>
#include <stdlib.h>
#include <sys/stat.h>
#include <unistd.h>

#include <string>
#include <vector>
#endif

namespace android {
namespace base {
namespace {

TEST(AndroidBaseFileTest, HeaderCompiles) {
    SUCCEED();
}

#if !defined(_WIN32)

class AndroidBaseFilePosixTest : public ::testing::Test {
protected:
    void SetUp() override {
        const char* tmp = std::getenv("TMPDIR");
        std::string base = (tmp != nullptr && tmp[0] != '\0') ? tmp : "/tmp";
        while (base.size() > 1 && base.back() == '/') {
            base.pop_back();
        }
        std::string tmpl = base + "/modem_sim_file_test.XXXXXX";
        std::vector<char> buf(tmpl.begin(), tmpl.end());
        buf.push_back('\0');
        char* created = ::mkdtemp(buf.data());
        ASSERT_NE(created, nullptr) << "mkdtemp failed: errno=" << errno;
        dir_ = created;

        char* resolved = ::realpath(dir_.c_str(), nullptr);
        ASSERT_NE(resolved, nullptr) << "realpath failed: errno=" << errno;
        canonical_dir_ = resolved;
        ::free(resolved);
    }

    void TearDown() override {
        for (auto it = files_to_unlink_.rbegin(); it != files_to_unlink_.rend();
             ++it) {
            ::unlink(it->c_str());
        }
        for (auto it = dirs_to_rmdir_.rbegin(); it != dirs_to_rmdir_.rend();
             ++it) {
            ::rmdir(it->c_str());
        }
        if (!dir_.empty()) {
            ::rmdir(dir_.c_str());
        }
    }

    std::string CreateDir(const std::string& rel_path) {
        const std::string full = dir_ + "/" + rel_path;
        EXPECT_EQ(::mkdir(full.c_str(), 0700), 0)
                << "mkdir(" << full << ") failed: errno=" << errno;
        dirs_to_rmdir_.push_back(full);
        return full;
    }

    std::string CreateFile(const std::string& rel_path) {
        const std::string full = dir_ + "/" + rel_path;
        const int fd = ::open(full.c_str(), O_CREAT | O_WRONLY | O_TRUNC, 0600);
        EXPECT_GE(fd, 0) << "open(" << full << ") failed: errno=" << errno;
        if (fd >= 0) {
            ::close(fd);
            files_to_unlink_.push_back(full);
        }
        return full;
    }

    std::string CreateSymlink(const std::string& target,
                              const std::string& rel_link_path) {
        const std::string link = dir_ + "/" + rel_link_path;
        EXPECT_EQ(::symlink(target.c_str(), link.c_str()), 0)
                << "symlink(" << target << " -> " << link
                << ") failed: errno=" << errno;
        files_to_unlink_.push_back(link);
        return link;
    }

    std::string dir_;
    std::string canonical_dir_;
    std::vector<std::string> files_to_unlink_;
    std::vector<std::string> dirs_to_rmdir_;
};

TEST_F(AndroidBaseFilePosixTest, ReadlinkReturnsAbsoluteAndRelativeTargets) {
    const std::string abs_link =
            CreateSymlink("/usr/share/zoneinfo/Etc/UTC", "localtime_abs");
    std::string target;
    EXPECT_TRUE(Readlink(abs_link, &target));
    EXPECT_EQ(target, "/usr/share/zoneinfo/Etc/UTC");

    const std::string rel_link = CreateSymlink(
            "../usr/share/zoneinfo/America/New_York", "localtime_rel");
    EXPECT_TRUE(Readlink(rel_link, &target));
    EXPECT_EQ(target, "../usr/share/zoneinfo/America/New_York");
}

TEST_F(AndroidBaseFilePosixTest, ReadlinkGrowsBufferForLongTargets) {
    // 256 bytes hits the exact initial buffer boundary; 600 bytes exercises
    // multiple doublings while staying below macOS PATH_MAX (1024).
    std::string exact_boundary;
    while (exact_boundary.size() + 8 <= 256) {
        exact_boundary += "/seg1234";
    }
    ASSERT_EQ(exact_boundary.size(), 256u);

    std::string multi_growth = exact_boundary;
    while (multi_growth.size() + 8 <= 600) {
        multi_growth += "/seg5678";
    }
    ASSERT_EQ(multi_growth.size(), 600u);

    const std::string link_256 = CreateSymlink(exact_boundary, "link_256");
    std::string target;
    EXPECT_TRUE(Readlink(link_256, &target));
    EXPECT_EQ(target, exact_boundary);

    const std::string link_600 = CreateSymlink(multi_growth, "link_600");
    EXPECT_TRUE(Readlink(link_600, &target));
    EXPECT_EQ(target, multi_growth);
}

TEST_F(AndroidBaseFilePosixTest, ReadlinkClearsResultOnError) {
    const std::string regular_file = CreateFile("regular");
    std::string target = "stale";
    EXPECT_FALSE(Readlink(regular_file, &target));
    EXPECT_TRUE(target.empty());

    target = "stale";
    EXPECT_FALSE(Readlink(dir_ + "/does_not_exist", &target));
    EXPECT_TRUE(target.empty());

    errno = 0;
    EXPECT_FALSE(Readlink(regular_file, nullptr));
    EXPECT_EQ(errno, EINVAL);
}

TEST_F(AndroidBaseFilePosixTest, RealpathResolvesChainedAndRelativeSymlinks) {
    CreateDir("zoneinfo");
    CreateDir("zoneinfo/Asia");
    const std::string real_file = CreateFile("zoneinfo/Asia/Tokyo");
    const std::string hop_link = CreateSymlink(real_file, "current_tz");
    const std::string localtime_link = CreateSymlink(hop_link, "localtime");

    std::string resolved;
    EXPECT_TRUE(Realpath(localtime_link, &resolved));
    EXPECT_EQ(resolved, canonical_dir_ + "/zoneinfo/Asia/Tokyo");

    CreateDir("etc");
    const std::string rel_link =
            CreateSymlink("../zoneinfo/Asia/Tokyo", "etc/localtime");
    EXPECT_TRUE(Realpath(rel_link, &resolved));
    EXPECT_EQ(resolved, canonical_dir_ + "/zoneinfo/Asia/Tokyo");
}

TEST_F(AndroidBaseFilePosixTest, RealpathClearsResultOnError) {
    const std::string dangling =
            CreateSymlink(dir_ + "/missing_target", "dangling_link");
    std::string resolved = "stale";
    EXPECT_FALSE(Realpath(dangling, &resolved));
    EXPECT_TRUE(resolved.empty());

    resolved = "stale";
    EXPECT_FALSE(Realpath(dir_ + "/does_not_exist", &resolved));
    EXPECT_TRUE(resolved.empty());

    errno = 0;
    EXPECT_FALSE(Realpath(dir_, nullptr));
    EXPECT_EQ(errno, EINVAL);
}

#endif  // !defined(_WIN32)

}  // namespace
}  // namespace base
}  // namespace android
