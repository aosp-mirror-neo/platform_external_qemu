// Copyright 2026 The Android Open Source Project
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

#include "host-common/address_space_host_media.h"

#include "aemu/base/files/MemStream.h"

#include <gtest/gtest.h>

#include <cstdint>
#include <cstring>
#include <unordered_map>

namespace android {
namespace emulation {
namespace {

constexpr uint64_t kGuestAddr = 0x10000000ULL;
constexpr uint32_t kSectionFooterSentinel = 0x7E00001Du;

std::unordered_map<uint64_t, void*>& getFakeMappings() {
    static std::unordered_map<uint64_t, void*> mappings;
    return mappings;
}

int& getFakeMapCalls() {
    static int calls = 0;
    return calls;
}

int fakeAddMemoryMapping(uint64_t gpa, void* ptr, uint64_t size) {
    ++getFakeMapCalls();
    if (getFakeMappings().count(gpa)) {
        return 0;
    }
    if (ptr && size >= 1024) {
        std::memset(ptr, 0, 1024);
    }
    getFakeMappings()[gpa] = ptr;
    return 1;
}

int fakeRemoveMemoryMapping(uint64_t gpa, void* /*ptr*/, uint64_t /*size*/) {
    getFakeMappings().erase(gpa);
    return 1;
}

void* fakeGetHostPtr(uint64_t gpa) {
    auto it = getFakeMappings().find(gpa);
    return it == getFakeMappings().end() ? nullptr : it->second;
}

address_space_device_control_ops makeControlOps() {
    address_space_device_control_ops ops = {};
    ops.add_memory_mapping = &fakeAddMemoryMapping;
    ops.remove_memory_mapping = &fakeRemoveMemoryMapping;
    ops.get_host_ptr = &fakeGetHostPtr;
    return ops;
}

AddressSpaceDevicePingInfo makeFlushPing(MediaCodecType codec, uint64_t gpa) {
    AddressSpaceDevicePingInfo info = {};
    info.phys_addr = gpa;
    info.metadata = (static_cast<uint64_t>(codec) << 56) |
                    static_cast<uint64_t>(MediaOperation::Flush);
    return info;
}

class AddressSpaceHostMediaContextTest : public ::testing::Test {
protected:
    void SetUp() override {
        getFakeMappings().clear();
        getFakeMapCalls() = 0;
        mOps = makeControlOps();
    }

    void TearDown() override { getFakeMappings().clear(); }

    address_space_device_control_ops mOps = {};
};

TEST_F(AddressSpaceHostMediaContextTest,
       HevcSnapshotRoundTripPreservesStreamAlignment) {
    base::MemStream saved;
    size_t payloadSize = 0;
    {
        AddressSpaceCreateInfo create = {};
        create.type = AddressSpaceDeviceType::Media;
        create.physAddr = kGuestAddr;
        create.fromSnapshot = false;

        AddressSpaceHostMediaContext ctx(create, &mOps);
        auto ping = makeFlushPing(MediaCodecType::HevcCodec, kGuestAddr);
        ctx.perform(&ping);

        ctx.save(&saved);
        payloadSize = saved.writtenSize();
        saved.putBe32(kSectionFooterSentinel);
    }
    ASSERT_TRUE(getFakeMappings().empty());

    // Inspect the saved decoder count (after 8-byte mGuestAddr).
    saved.rewind();
    EXPECT_EQ(kGuestAddr, saved.getBe64());
    EXPECT_EQ(1u, saved.getBe32());

    // Load into a snapshot-constructed context and verify the stream stops
    // right before the trailing section footer sentinel.
    saved.rewind();
    AddressSpaceCreateInfo loadCreate = {};
    loadCreate.type = AddressSpaceDeviceType::Media;
    loadCreate.fromSnapshot = true;
    AddressSpaceHostMediaContext loaded(loadCreate, &mOps);
    ASSERT_TRUE(loaded.load(&saved));
    EXPECT_EQ(1u, getFakeMappings().count(kGuestAddr));
    EXPECT_EQ(payloadSize, saved.readPos());
    EXPECT_EQ(kSectionFooterSentinel, saved.getBe32());
    EXPECT_EQ(saved.writtenSize(), saved.readPos());

    // Re-saving must produce the identical byte stream.
    base::MemStream resaved;
    loaded.save(&resaved);
    ASSERT_EQ(payloadSize, resaved.writtenSize());
    EXPECT_EQ(0, std::memcmp(saved.buffer().data(), resaved.buffer().data(),
                             payloadSize));
}

TEST_F(AddressSpaceHostMediaContextTest, AllDecodersSnapshotRoundTrip) {
    base::MemStream saved;
    size_t payloadSize = 0;
    {
        AddressSpaceCreateInfo create = {};
        create.type = AddressSpaceDeviceType::Media;
        create.physAddr = kGuestAddr;
        create.fromSnapshot = false;

        AddressSpaceHostMediaContext ctx(create, &mOps);
        for (MediaCodecType codec :
             {MediaCodecType::VP8Codec, MediaCodecType::H264Codec,
              MediaCodecType::HevcCodec}) {
            auto ping = makeFlushPing(codec, kGuestAddr);
            ctx.perform(&ping);
        }

        ctx.save(&saved);
        payloadSize = saved.writtenSize();
        saved.putBe32(kSectionFooterSentinel);
    }
    ASSERT_TRUE(getFakeMappings().empty());

    saved.rewind();
    EXPECT_EQ(kGuestAddr, saved.getBe64());
    EXPECT_EQ(3u, saved.getBe32());

    saved.rewind();
    AddressSpaceCreateInfo loadCreate = {};
    loadCreate.type = AddressSpaceDeviceType::Media;
    loadCreate.fromSnapshot = true;
    AddressSpaceHostMediaContext loaded(loadCreate, &mOps);
    ASSERT_TRUE(loaded.load(&saved));
    EXPECT_EQ(1u, getFakeMappings().count(kGuestAddr));
    EXPECT_EQ(payloadSize, saved.readPos());
    EXPECT_EQ(kSectionFooterSentinel, saved.getBe32());
    EXPECT_EQ(saved.writtenSize(), saved.readPos());

    // Re-saving must produce the identical byte stream for all 3 decoders.
    base::MemStream resaved;
    loaded.save(&resaved);
    ASSERT_EQ(payloadSize, resaved.writtenSize());
    EXPECT_EQ(0, std::memcmp(saved.buffer().data(), resaved.buffer().data(),
                             payloadSize));
}

TEST_F(AddressSpaceHostMediaContextTest, LoadRejectsInvalidCountAndTag) {
    AddressSpaceCreateInfo loadCreate = {};
    loadCreate.type = AddressSpaceDeviceType::Media;
    loadCreate.fromSnapshot = true;

    for (uint32_t badCount : {4u, 0xFFFFFFFFu}) {
        base::MemStream s;
        s.putBe64(kGuestAddr);
        s.putBe32(badCount);
        s.rewind();
        AddressSpaceHostMediaContext ctx(loadCreate, &mOps);
        EXPECT_FALSE(ctx.load(&s)) << "count=" << badCount;
    }

    for (uint32_t badTag : {3u, 99u, 0x100u, 0x101u, 0x102u, 0xFFFFFFFFu}) {
        base::MemStream s;
        s.putBe64(kGuestAddr);
        s.putBe32(1u);
        s.putBe32(badTag);
        s.rewind();
        AddressSpaceHostMediaContext ctx(loadCreate, &mOps);
        EXPECT_FALSE(ctx.load(&s)) << "tag=" << badTag;
    }

    // Invalid loads must not allocate or map guest pages.
    EXPECT_EQ(0, getFakeMapCalls());
    EXPECT_TRUE(getFakeMappings().empty());
}

TEST_F(AddressSpaceHostMediaContextTest,
       LoadRejectsDuplicateTagsAndTruncatedStreams) {
    AddressSpaceCreateInfo loadCreate = {};
    loadCreate.type = AddressSpaceDeviceType::Media;
    loadCreate.fromSnapshot = true;

    // Duplicate VPX tag (0) with empty decoder payload (be32 size = 0).
    {
        base::MemStream s;
        s.putBe64(kGuestAddr);
        s.putBe32(2u);
        s.putBe32(0u);  // Vpx
        s.putBe32(0u);  // 0 active vpx instances
        s.putBe32(0u);  // Duplicate Vpx
        s.putBe32(0u);
        s.rewind();
        AddressSpaceHostMediaContext ctx(loadCreate, &mOps);
        EXPECT_FALSE(ctx.load(&s));
    }

    // Duplicate HEVC tag (2) with empty decoder payload (mId=0, size=0).
    {
        base::MemStream s;
        s.putBe64(kGuestAddr);
        s.putBe32(2u);
        s.putBe32(2u);  // Hevc
        s.putBe64(0u);  // mId
        s.putBe32(0u);  // 0 active hevc instances
        s.putBe32(2u);  // Duplicate Hevc
        s.putBe64(0u);
        s.putBe32(0u);
        s.rewind();
        AddressSpaceHostMediaContext ctx(loadCreate, &mOps);
        EXPECT_FALSE(ctx.load(&s));

        // Failed mid-loop load must leave no partially loaded decoders.
        base::MemStream resaved;
        ctx.save(&resaved);
        EXPECT_EQ(12u, resaved.writtenSize());
        resaved.rewind();
        EXPECT_EQ(0u, resaved.getBe64());
        EXPECT_EQ(0u, resaved.getBe32());
    }

    // Truncated streams: empty, partial guestAddr, missing/partial count,
    // missing/partial decoder tag after numActiveDecoders=1.
    const uint8_t kTruncatedRaw[] = {
        0x00, 0x00, 0x00, 0x00, 0x10, 0x00, 0x00, 0x00,  // kGuestAddr
        0x00, 0x00, 0x00, 0x01,                          // numActiveDecoders=1
        0x00, 0x00,                                      // partial tag (2B)
    };
    for (size_t len : {size_t{0}, size_t{4}, size_t{8}, size_t{10},
                       size_t{12}, size_t{14}}) {
        base::MemStream s;
        if (len > 0) {
            s.write(kTruncatedRaw, len);
        }
        s.rewind();
        AddressSpaceHostMediaContext ctx(loadCreate, &mOps);
        EXPECT_FALSE(ctx.load(&s)) << "truncated len=" << len;
    }

    EXPECT_EQ(0, getFakeMapCalls());
    EXPECT_TRUE(getFakeMappings().empty());
}

TEST_F(AddressSpaceHostMediaContextTest, LoadClearsPreviouslyActiveDecoders) {
    AddressSpaceCreateInfo create = {};
    create.type = AddressSpaceDeviceType::Media;
    create.physAddr = kGuestAddr;
    create.fromSnapshot = false;

    AddressSpaceHostMediaContext ctx(create, &mOps);
    auto ping = makeFlushPing(MediaCodecType::HevcCodec, kGuestAddr);
    ctx.perform(&ping);

    base::MemStream empty;
    empty.putBe64(kGuestAddr);
    empty.putBe32(0u);
    empty.rewind();
    ASSERT_TRUE(ctx.load(&empty));

    base::MemStream resaved;
    ctx.save(&resaved);
    EXPECT_EQ(12u, resaved.writtenSize());
    resaved.rewind();
    EXPECT_EQ(kGuestAddr, resaved.getBe64());
    EXPECT_EQ(0u, resaved.getBe32());
}

}  // namespace
}  // namespace emulation
}  // namespace android
