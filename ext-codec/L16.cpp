/*
 * Copyright (c) 2016-present The ZLMediaKit project authors. All Rights Reserved.
 *
 * This file is part of ZLMediaKit(https://github.com/ZLMediaKit/ZLMediaKit).
 *
 * Use of this source code is governed by MIT-like license that can be found in the
 * LICENSE file in the root of the source tree. All contributing project authors
 * may be found in the AUTHORS file in the root of the source tree.
 */

#include "L16.h"
#include "Extension/Factory.h"
#include "Extension/CommonRtp.h"
#include "Extension/CommonRtmp.h"

using namespace std;
using namespace toolkit;

namespace mediakit {

// DefaultSdp：a=rtpmap:<pt> L16/<采样率>/<声道>，RTP 时钟 = 采样率（每采样 +1，与声道数无关）
Sdp::Ptr L16Track::getSdp(uint8_t payload_type) const {
    return std::make_shared<DefaultSdp>(payload_type, *this);
}

Track::Ptr L16Track::clone() const {
    return std::make_shared<L16Track>(*this);
}

namespace {

CodecId getCodec() {
    return CodecL16;
}

Track::Ptr getTrackByCodecId(int sample_rate, int channels, int sample_bit) {
    return std::make_shared<L16Track>(sample_rate, channels);
}

Track::Ptr getTrackBySdp(const SdpTrack::Ptr &track) {
    return std::make_shared<L16Track>(track->_samplerate, track->_channel);
}

// PCM 无帧结构，通用 RTP 打包即可：超 MTU 按字节切分，同一帧的各包共用一个时间戳。
// 注意按字节切分可能把一个 16bit 采样拆到两个包里（MTU 为偶数时不会发生）
RtpCodec::Ptr getRtpEncoderByCodecId(uint8_t pt) {
    return std::make_shared<CommonRtpEncoder>();
}

// 解码：同一 RTP 时间戳的包拼成一帧，时间戳变化时输出上一帧

RtpCodec::Ptr getRtpDecoderByCodecId() {
    return std::make_shared<CommonRtpDecoder>(CodecL16);
}

// FLV 只有 Linear PCM 平台字节序(0)/小端(3)，与 L16 的大端不符，因此不支持 RTMP
RtmpCodec::Ptr getRtmpEncoderByTrack(const Track::Ptr &track) {
    WarnL << "Unsupported L16 rtmp encoder";
    return nullptr;
}

RtmpCodec::Ptr getRtmpDecoderByTrack(const Track::Ptr &track) {
    WarnL << "Unsupported L16 rtmp decoder";
    return nullptr;
}

Frame::Ptr getFrameFromPtr(const char *data, size_t bytes, uint64_t dts, uint64_t pts) {
    return std::make_shared<FrameFromPtr>(CodecL16, (char *)data, bytes, dts, pts);
}

} // namespace

CodecPlugin l16_plugin = { getCodec,
                           getTrackByCodecId,
                           getTrackBySdp,
                           getRtpEncoderByCodecId,
                           getRtpDecoderByCodecId,
                           getRtmpEncoderByTrack,
                           getRtmpDecoderByTrack,
                           getFrameFromPtr };

}//namespace mediakit


