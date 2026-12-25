/*
 * Copyright (c) 2016-present The ZLMediaKit project authors. All Rights Reserved.
 *
 * This file is part of ZLMediaKit(https://github.com/ZLMediaKit/ZLMediaKit).
 *
 * Use of this source code is governed by MIT-like license that can be found in the
 * LICENSE file in the root of the source tree. All contributing project authors
 * may be found in the AUTHORS file in the root of the source tree.
 */

#ifndef ZLMEDIAKIT_OPUS_RTMPCODEC_H
#define ZLMEDIAKIT_OPUS_RTMPCODEC_H

#include "Rtmp/RtmpCodec.h"
#include "Extension/Track.h"

/*
 * Opus over RTMP。FLV 规范本身没有 Opus，存在两种扩展封装：
 *  1) enhanced-RTMP（veovera 规范，配置项 rtmp.enhanced=1）：
 *       byte0 高 4bit = 9(ExHeader)，低 4bit = AudioPacketType（0 SequenceStart / 1 CodedFrames）
 *       byte1~4 = FourCC 'Opus'；SequenceStart 后跟 OpusHead，CodedFrames 后跟一个 Opus 包
 *  2) 国内扩展（非 enhanced）：byte0 高 4bit = 13，其后直接是 Opus 包，没有 config 包
 * 解码端还兼容把 Opus 伪装成 AAC 封装（SoundFormat=10 + AACPacketType）的推流端。
 * 时间戳单位 ms，pts=dts。
 */
namespace mediakit {
/**
 * Rtmp解码类
 * 将 Opus over rtmp 解复用出 OpusFrame
 */
class OpusRtmpDecoder : public RtmpCodec {
public:
    using Ptr = std::shared_ptr<OpusRtmpDecoder>;

    OpusRtmpDecoder(const Track::Ptr &track) : RtmpCodec(track) {}

    void inputRtmp(const RtmpPacket::Ptr &rtmp) override;

protected:
    void outputFrame(const char *data, size_t size, uint32_t dts, uint32_t pts);
};

/**
 * Rtmp打包类
 */
class OpusRtmpEncoder : public RtmpCodec {
    bool _enhanced = false;   // 构造时读取 Rtmp::kEnhanced，决定使用 enhanced-RTMP 还是国内扩展封装
public:
    using Ptr = std::shared_ptr<OpusRtmpEncoder>;

    OpusRtmpEncoder(const Track::Ptr &track);

    bool inputFrame(const Frame::Ptr &frame) override;

    void makeConfigPacket() override;
};

} // namespace mediakit

#endif // ZLMEDIAKIT_OPUS_RTMPCODEC_H
