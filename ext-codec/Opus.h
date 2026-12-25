/*
 * Copyright (c) 2016-present The ZLMediaKit project authors. All Rights Reserved.
 *
 * This file is part of ZLMediaKit(https://github.com/ZLMediaKit/ZLMediaKit).
 *
 * Use of this source code is governed by MIT-like license that can be found in the
 * LICENSE file in the root of the source tree. All contributing project authors
 * may be found in the AUTHORS file in the root of the source tree.
 */

#ifndef ZLMEDIAKIT_OPUS_H
#define ZLMEDIAKIT_OPUS_H

#include "Extension/Frame.h"
#include "Extension/Track.h"

namespace mediakit {

/**
 * Opus帧音频通道
 * Opus frame audio channel
 */
// Opus（RFC 6716）在 RTP 中（RFC 7587）规定：rtpmap 必须写 opus/48000/2，RTP 时钟恒为 48kHz，
// 与编码器实际输入采样率、声道数无关（解码端可自行选择输出规格）。因此 track 默认固定 48000/2。
// 每个 Opus 包自描述（TOC 字节），一个 RTP 包恰好一个 Opus 包，无需分片。
// extradata 为 OpusHead（Ogg/MP4/enhanced-RTMP 使用）。
class OpusTrack : public AudioTrackImp {
public:
    using Ptr = std::shared_ptr<OpusTrack>;
    OpusTrack() : AudioTrackImp(CodecOpus,48000,2,16){}

private:
    // Clone this Track
    Track::Ptr clone() const override {
        return std::make_shared<OpusTrack>(*this);
    }

    toolkit::Buffer::Ptr getExtraData() const override;
    void setExtraData(const uint8_t *data, size_t size) override;
};

}//namespace mediakit
#endif //ZLMEDIAKIT_OPUS_H
