/*
 * Copyright (c) 2016-present The ZLMediaKit project authors. All Rights Reserved.
 *
 * This file is part of ZLMediaKit(https://github.com/ZLMediaKit/ZLMediaKit).
 *
 * Use of this source code is governed by MIT-like license that can be found in the
 * LICENSE file in the root of the source tree. All contributing project authors
 * may be found in the AUTHORS file in the root of the source tree.
 */

#ifndef ZLMEDIAKIT_AAC_H
#define ZLMEDIAKIT_AAC_H

#include "Extension/Frame.h"
#include "Extension/Track.h"
// ADTS 头固定 7 字节（protection_absent=1，不带 2 字节 CRC 的情况）；zl 内部统一按 7 字节处理
#define ADTS_HEADER_LEN 7

namespace mediakit{

/**
 * aac音频通道
 * AAC audio channel
 
 * [AUTO-TRANSLATED:0d58b638]
 */
// AACTrack 的核心状态就是 _cfg（AudioSpecificConfig，通常 2 字节，即 extradata）：
// - 来源：SDP 的 fmtp config=、RTMP 的 AAC sequence header、MP4 esds，或从首个 ADTS 头反推；
// - 用途：解析出采样率/声道数；给无 ADTS 头的裸 AAC 帧补 ADTS 头；生成 SDP / RTMP config 包。
// zl 内部流转的 AAC 帧统一“带 ADTS 头”（prefixSize()==7），各协议打包时再按需剥离。
class AACTrack : public AudioTrack {
public:
    using Ptr = std::shared_ptr<AACTrack>;

    AACTrack() = default;

    /**
     * 通过aac extra data 构造对象
     * Construct object through AAC extra data
     
     
     * [AUTO-TRANSLATED:1fa035c8]
     */
    AACTrack(const std::string &aac_cfg);

    bool ready() const override;
    CodecId getCodecId() const override;
    int getAudioChannel() const override;
    int getAudioSampleRate() const override;
    int getAudioSampleBit() const override;
    bool inputFrame(const Frame::Ptr &frame) override;
    toolkit::Buffer::Ptr getExtraData() const override;
    void setExtraData(const uint8_t *data, size_t size) override;
    bool update() override;

private:
    Sdp::Ptr getSdp(uint8_t payload_type) const override;
    Track::Ptr clone() const override;
    bool inputFrame_l(const Frame::Ptr &frame);

private:
    std::string _cfg;        // AudioSpecificConfig 原始字节；为空表示 track 未 ready
    int _channel = 0;        // 由 _cfg 解析得到
    int _sampleRate = 0;     // 由 _cfg 解析得到；也是 ADTS 分帧时推算时间戳的依据
    int _sampleBit = 16;     // AAC 解码输出固定按 16bit 描述
};

}//namespace mediakit
#endif //ZLMEDIAKIT_AAC_H