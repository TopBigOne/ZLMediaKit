/*
 * Copyright (c) 2016-present The ZLMediaKit project authors. All Rights Reserved.
 *
 * This file is part of ZLMediaKit(https://github.com/ZLMediaKit/ZLMediaKit).
 *
 * Use of this source code is governed by MIT-like license that can be found in the
 * LICENSE file in the root of the source tree. All contributing project authors
 * may be found in the AUTHORS file in the root of the source tree.
 */

#include "Opus.h"
#include "Extension/Factory.h"
#include "Extension/CommonRtp.h"
#include "OpusRtmp.h"
#include "opus-head.h"
using namespace std;
using namespace toolkit;

namespace mediakit {

/*
 * 解析 OpusHead（"OpusHead" 魔数 + version + channels + pre_skip + input_sample_rate + gain + mapping_family）。
 * 注意 input_sample_rate 只是“原始输入采样率”的提示信息，Opus 解码/RTP 时钟始终是 48k；
 * 这里把它写入 _sample_rate 后，若 OpusHead 中不是 48000，默认 SDP 会输出 opus/<非48000>，与 RFC 7587 不符。
 */
void OpusTrack::setExtraData(const uint8_t *data, size_t size) {
    opus_head_t header;
    if (opus_head_load(data, size, &header) > 0) {
        // Successfully parsed Opus header
        _sample_rate = header.input_sample_rate;
        _channels = header.channels;
    }
}

// 由当前声道/采样率合成一个最小 OpusHead（19 字节，mapping_family=0 即单/双声道），供 MP4/enhanced-RTMP 使用
Buffer::Ptr OpusTrack::getExtraData() const {
    struct opus_head_t opus {};
    opus.version = 1;
    opus.channels = getAudioChannel();
    opus.input_sample_rate = getAudioSampleRate();
    // opus.pre_skip = 120;
    opus.channel_mapping_family = 0;
    auto ret = BufferRaw::create(29);
    ret->setSize(opus_head_save(&opus, (uint8_t *)ret->data(), ret->getCapacity()));
    return ret;
}

namespace {

CodecId getCodec() {
    return CodecOpus;
}

Track::Ptr getTrackByCodecId(int sample_rate, int channels, int sample_bit) {
    return std::make_shared<OpusTrack>();
}

// 无论外部给出何种参数都固定为 48000/2（见 OpusTrack 说明）
Track::Ptr getTrackBySdp(const SdpTrack::Ptr &track) {
    return std::make_shared<OpusTrack>();
}

// 一个 Opus 包通常只有几十到几百字节，通用封装即“一帧一包”；RTP 时间戳按 48k 时钟由 ms 换算
RtpCodec::Ptr getRtpEncoderByCodecId(uint8_t pt) {
    return std::make_shared<CommonRtpEncoder>();
}

RtpCodec::Ptr getRtpDecoderByCodecId() {
    return std::make_shared<CommonRtpDecoder>(CodecOpus);
}

// RTMP 原生不支持 Opus，使用专门的 OpusRtmp（enhanced-RTMP FourCC 'Opus' 或国内扩展 SoundFormat=13）
RtmpCodec::Ptr getRtmpEncoderByTrack(const Track::Ptr &track) {
    return std::make_shared<OpusRtmpEncoder>(track);
}

RtmpCodec::Ptr getRtmpDecoderByTrack(const Track::Ptr &track) {
    return std::make_shared<OpusRtmpDecoder>(track);
}

Frame::Ptr getFrameFromPtr(const char *data, size_t bytes, uint64_t dts, uint64_t pts) {
    return std::make_shared<FrameFromPtr>(CodecOpus, (char *)data, bytes, dts, pts);
}

} // namespace

CodecPlugin opus_plugin = { getCodec,
                            getTrackByCodecId,
                            getTrackBySdp,
                            getRtpEncoderByCodecId,
                            getRtpDecoderByCodecId,
                            getRtmpEncoderByTrack,
                            getRtmpDecoderByTrack,
                            getFrameFromPtr };

}//namespace mediakit