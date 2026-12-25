/*
 * Copyright (c) 2016-present The ZLMediaKit project authors. All Rights Reserved.
 *
 * This file is part of ZLMediaKit(https://github.com/ZLMediaKit/ZLMediaKit).
 *
 * Use of this source code is governed by MIT-like license that can be found in the
 * LICENSE file in the root of the source tree. All contributing project authors
 * may be found in the AUTHORS file in the root of the source tree.
 */

#include "MP3.h"
#include "MP3Rtp.h"
#include "Extension/Factory.h"
#include "Extension/CommonRtp.h"
#include "Extension/CommonRtmp.h"

using namespace std;
using namespace toolkit;

namespace mediakit {

/*
 * 使用 DefaultSdp：RTP 时钟 = track 采样率；PT<96 时不输出 rtpmap。
 * 注意与 RFC 3551 的差异：静态 PT 14 (MPA) 规定时钟为 90000，而 zl 的 Rtsp.h 把 PT 14 映射成 CodecMP3/44100，
 * 两端都是 zl 时能自洽，但对接按标准实现的第三方接收端时时间戳会按 90k 解释。动态 PT 时 rtpmap 名称为 "MP3"（非标准名）。
 * 这是已知差异，有意保持现状：改成 90k 会破坏与现有 zl 部署之间的互通。
 */
Sdp::Ptr MP3Track::getSdp(uint8_t payload_type) const {
    return std::make_shared<DefaultSdp>(payload_type, *this);
}

Track::Ptr MP3Track::clone() const {
    return std::make_shared<MP3Track>(*this);
}

namespace {

CodecId getCodec() {
    return CodecMP3;
}

Track::Ptr getTrackByCodecId(int sample_rate, int channels, int sample_bit) {
    return std::make_shared<MP3Track>(sample_rate, channels);
}

Track::Ptr getTrackBySdp(const SdpTrack::Ptr &track) {
    return std::make_shared<MP3Track>(track->_samplerate, track->_channel);
}

// 编码器构造参数取默认值，实际未参与打包逻辑（时钟由 RtpInfo/Sdp 决定）
RtpCodec::Ptr getRtpEncoderByCodecId(uint8_t pt) {
    return std::make_shared<MP3RtpEncoder>();
}

RtpCodec::Ptr getRtpDecoderByCodecId() {
    return std::make_shared<MP3RtpDecoder>();
}

// FLV 原生支持 MP3（SoundFormat=2），通用封装：1 字节音频头 + 原始 MP3 帧
RtmpCodec::Ptr getRtmpEncoderByTrack(const Track::Ptr &track) {
    return std::make_shared<CommonRtmpEncoder>(track);
}

RtmpCodec::Ptr getRtmpDecoderByTrack(const Track::Ptr &track) {
    return std::make_shared<CommonRtmpDecoder>(track);
}

Frame::Ptr getFrameFromPtr(const char *data, size_t bytes, uint64_t dts, uint64_t pts) {
    return std::make_shared<FrameFromPtr>(CodecMP3, (char *)data, bytes, dts, pts);
}

} // namespace

CodecPlugin mp3_plugin = { getCodec,
                           getTrackByCodecId,
                           getTrackBySdp,
                           getRtpEncoderByCodecId,
                           getRtpDecoderByCodecId,
                           getRtmpEncoderByTrack,
                           getRtmpDecoderByTrack,
                           getFrameFromPtr };

}//namespace mediakit


