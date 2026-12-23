// Copyright 2019 The Android Open Source Project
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
#include "host-common/vm_operations.h"
#include "aemu/base/AlignedBuf.h"
#include "aemu/base/logging/Log.h"

#define AS_DEVICE_DEBUG 0

#if AS_DEVICE_DEBUG
#define AS_DEVICE_DPRINT(fmt,...) fprintf(stderr, "%s:%d " fmt "\n", __func__, __LINE__, ##__VA_ARGS__);
#else
#define AS_DEVICE_DPRINT(fmt,...)
#endif

namespace android {
namespace emulation {

enum class DecoderType : uint8_t {
    Vpx = 0,
    H264 = 1,
    Hevc = 2,
};

namespace {

// One per DecoderType; update when adding a decoder.
constexpr uint32_t kNumDecoderTypes =
        static_cast<uint32_t>(DecoderType::Hevc) + 1;

bool readBe32(base::Stream* stream, uint32_t* out) {
    uint8_t buf[4];
    if (stream->read(buf, sizeof(buf)) != static_cast<ssize_t>(sizeof(buf))) {
        return false;
    }
    *out = (static_cast<uint32_t>(buf[0]) << 24) |
           (static_cast<uint32_t>(buf[1]) << 16) |
           (static_cast<uint32_t>(buf[2]) << 8) |
           static_cast<uint32_t>(buf[3]);
    return true;
}

bool readBe64(base::Stream* stream, uint64_t* out) {
    uint8_t buf[8];
    if (stream->read(buf, sizeof(buf)) != static_cast<ssize_t>(sizeof(buf))) {
        return false;
    }
    *out = (static_cast<uint64_t>(buf[0]) << 56) |
           (static_cast<uint64_t>(buf[1]) << 48) |
           (static_cast<uint64_t>(buf[2]) << 40) |
           (static_cast<uint64_t>(buf[3]) << 32) |
           (static_cast<uint64_t>(buf[4]) << 24) |
           (static_cast<uint64_t>(buf[5]) << 16) |
           (static_cast<uint64_t>(buf[6]) << 8) |
           static_cast<uint64_t>(buf[7]);
    return true;
}

}  // namespace

AddressSpaceHostMediaContext::AddressSpaceHostMediaContext(
    const struct AddressSpaceCreateInfo& create, const address_space_device_control_ops* ops)
    : mControlOps(ops) {
    // The memory is allocated in the snapshot load if called from a snapshot load().
    if (!create.fromSnapshot) {
        mGuestAddr = create.physAddr;
        allocatePages(create.physAddr, kNumPages);
    }
}

AddressSpaceHostMediaContext::~AddressSpaceHostMediaContext() {
    deallocatePages(mGuestAddr, kNumPages);
}

void AddressSpaceHostMediaContext::perform(AddressSpaceDevicePingInfo *info) {
    handleMediaRequest(info);
}

AddressSpaceDeviceType AddressSpaceHostMediaContext::getDeviceType() const {
    return AddressSpaceDeviceType::Media;
}

void AddressSpaceHostMediaContext::save(base::Stream* stream) const {
    AS_DEVICE_DPRINT("Saving Host Media snapshot");
    stream->putBe64(mGuestAddr);
    int numActiveDecoders = 0;
    if (mVpxDecoder != nullptr) {
        ++ numActiveDecoders;
    }
    if (mH264Decoder != nullptr) {
        ++ numActiveDecoders;
    }
    if (mHevcDecoder != nullptr) {
        ++ numActiveDecoders;
    }

    stream->putBe32(numActiveDecoders);
    if (mVpxDecoder != nullptr) {
        AS_DEVICE_DPRINT("Saving VpxDecoder snapshot");
        stream->putBe32((uint32_t)DecoderType::Vpx);
        mVpxDecoder->save(stream);
    }
    if (mH264Decoder != nullptr) {
        AS_DEVICE_DPRINT("Saving H264Decoder snapshot");
        stream->putBe32((uint32_t)DecoderType::H264);
        mH264Decoder->save(stream);
    }
    if (mHevcDecoder != nullptr) {
        AS_DEVICE_DPRINT("Saving HevcDecoder snapshot");
        stream->putBe32((uint32_t)DecoderType::Hevc);
        mHevcDecoder->save(stream);
    }
}

bool AddressSpaceHostMediaContext::load(base::Stream* stream) {
    deallocatePages(mGuestAddr, kNumPages);
    mGuestAddr = 0;
    mVpxDecoder.reset();
    mH264Decoder.reset();
    mHevcDecoder.reset();
    AS_DEVICE_DPRINT("Loading Host Media snapshot");

    if (!stream) {
        dwarning("%s: null snapshot stream", __func__);
        return false;
    }

    uint64_t guestAddr = 0;
    uint32_t numActiveDecoders = 0;
    if (!readBe64(stream, &guestAddr) ||
        !readBe32(stream, &numActiveDecoders)) {
        dwarning("%s: truncated host media snapshot header", __func__);
        return false;
    }
    if (numActiveDecoders > kNumDecoderTypes) {
        dwarning("%s: invalid numActiveDecoders=%u (max %u)",
                 __func__, numActiveDecoders, kNumDecoderTypes);
        return false;
    }

    std::unique_ptr<MediaVpxDecoder> vpx;
    std::unique_ptr<MediaH264Decoder> h264;
    std::unique_ptr<MediaHevcDecoder> hevc;

    for (uint32_t i = 0; i < numActiveDecoders; ++i) {
        uint32_t rawType = 0;
        if (!readBe32(stream, &rawType)) {
            dwarning("%s: truncated decoder type at index %u/%u",
                     __func__, i, numActiveDecoders);
            return false;
        }
        switch (rawType) {
        case static_cast<uint32_t>(DecoderType::Vpx):
            if (vpx) {
                dwarning("%s: duplicate VPX decoder tag in snapshot", __func__);
                return false;
            }
            AS_DEVICE_DPRINT("Loading VpxDecoder snapshot");
            vpx.reset(MediaVpxDecoder::create());
            if (!vpx || !vpx->load(stream)) {
                dwarning("%s: failed to load VPX decoder snapshot", __func__);
                return false;
            }
            break;
        case static_cast<uint32_t>(DecoderType::H264):
            if (h264) {
                dwarning("%s: duplicate H264 decoder tag in snapshot", __func__);
                return false;
            }
            AS_DEVICE_DPRINT("Loading H264Decoder snapshot");
            h264.reset(MediaH264Decoder::create());
            if (!h264 || !h264->load(stream)) {
                dwarning("%s: failed to load H264 decoder snapshot", __func__);
                return false;
            }
            break;
        case static_cast<uint32_t>(DecoderType::Hevc):
            if (hevc) {
                dwarning("%s: duplicate HEVC decoder tag in snapshot", __func__);
                return false;
            }
            AS_DEVICE_DPRINT("Loading HevcDecoder snapshot");
            hevc.reset(MediaHevcDecoder::create());
            if (!hevc || !hevc->load(stream)) {
                dwarning("%s: failed to load HEVC decoder snapshot", __func__);
                return false;
            }
            break;
        default:
            dwarning("%s: unknown decoder type tag %u at index %u/%u",
                     __func__, rawType, i, numActiveDecoders);
            return false;
        }
    }

    mGuestAddr = guestAddr;
    allocatePages(mGuestAddr, kNumPages);
    mVpxDecoder = std::move(vpx);
    mH264Decoder = std::move(h264);
    mHevcDecoder = std::move(hevc);
    return true;
}

void AddressSpaceHostMediaContext::allocatePages(uint64_t phys_addr, int num_pages) {
    mHostBuffer = android::aligned_buf_alloc(kAlignment, num_pages * kPageSize);
    mControlOps->add_memory_mapping(
        phys_addr, mHostBuffer, num_pages * kPageSize);
    AS_DEVICE_DPRINT("Allocating host memory for media context: guest_addr 0x%" PRIx64 ", 0x%" PRIx64,
                     (uint64_t)phys_addr, (uint64_t)mHostBuffer);
}

void AddressSpaceHostMediaContext::deallocatePages(uint64_t phys_addr,
                                                   int num_pages) {
    if (mHostBuffer == nullptr) {
        return;
    }

    mControlOps->remove_memory_mapping(phys_addr, mHostBuffer,
                                       num_pages * kPageSize);
    android::aligned_buf_free(mHostBuffer);
    mHostBuffer = nullptr;
    AS_DEVICE_DPRINT(
            "De-Allocating host memory for media context: guest_addr 0x%" PRIx64
            ", 0x%" PRIx64,
            (uint64_t)phys_addr, (uint64_t)mHostBuffer);
}

// static
MediaCodecType AddressSpaceHostMediaContext::getMediaCodecType(uint64_t metadata) {
    // Metadata has the following structure:
    // - Upper 8 bits has the codec type (MediaCodecType)
    // - Lower 56 bits has metadata specifically for that codec
    //
    // We need to hand the data off to the right codec depending on which
    // codec type we get.
    uint8_t ret = (uint8_t)(metadata >> (64 - 8));
    return ret > static_cast<uint8_t>(MediaCodecType::Max) ?
            MediaCodecType::Max : (MediaCodecType)ret;
}

// static
MediaOperation AddressSpaceHostMediaContext::getMediaOperation(uint64_t metadata) {
    // Metadata has the following structure:
    // - Upper 8 bits has the codec type (MediaCodecType)
    // - Lower 56 bits has metadata specifically for that codec
    //
    // We need to hand the data off to the right codec depending on which
    // codec type we get.
    uint8_t ret = (uint8_t)(metadata & 0xFF);
    return ret > static_cast<uint8_t>(MediaOperation::Max) ?
            MediaOperation::Max : (MediaOperation)ret;
}

static uint64_t getAddrSlot(uint64_t metadata) {
    uint64_t ret = metadata << 8;  // get rid of typecode
    ret = ret >> 16;               // get rid of opcode
    return ret;
}

void AddressSpaceHostMediaContext::handleMediaRequest(AddressSpaceDevicePingInfo *info) {
    auto codecType = getMediaCodecType(info->metadata);
    auto op = getMediaOperation(info->metadata);
    auto slot = getAddrSlot(info->metadata);
    uint64_t offSetAddr = slot << 20;

    AS_DEVICE_DPRINT("Got media request (type=%u, op=%u, slot=%lld)",
                     static_cast<uint8_t>(codecType), static_cast<uint8_t>(op),
                     (long long)(getAddrSlot(info->metadata)));

    switch (codecType) {
        case MediaCodecType::VP8Codec:
        case MediaCodecType::VP9Codec:
            if (!mVpxDecoder) {
                mVpxDecoder.reset(MediaVpxDecoder::create());
            }
            mVpxDecoder->handlePing(
                    codecType, op,
                    (uint8_t*)(mControlOps->get_host_ptr(info->phys_addr)) +
                            offSetAddr);
            break;
        case MediaCodecType::H264Codec:
            if (!mH264Decoder) {
                mH264Decoder.reset(MediaH264Decoder::create());
            }
            mH264Decoder->handlePing(
                    codecType, op,
                    (uint8_t*)(mControlOps->get_host_ptr(info->phys_addr)) +
                            offSetAddr);
            break;
        case MediaCodecType::HevcCodec:
            if (!mHevcDecoder) {
                mHevcDecoder.reset(MediaHevcDecoder::create());
            }
            mHevcDecoder->handlePing(
                    codecType, op,
                    (uint8_t*)(mControlOps->get_host_ptr(info->phys_addr)) +
                            offSetAddr);
            break;
        default:
            AS_DEVICE_DPRINT("codec type %d not implemented", (int)codecType);
            break;
    }
}

}  // namespace emulation
}  // namespace android
