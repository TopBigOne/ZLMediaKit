/*
 * Copyright (c) 2016-present The ZLMediaKit project authors. All Rights Reserved.
 *
 * This file is part of ZLMediaKit(https://github.com/ZLMediaKit/ZLMediaKit).
 *
 * Use of this source code is governed by MIT-like license that can be found in the
 * LICENSE file in the root of the source tree. All contributing project authors
 * may be found in the AUTHORS file in the root of the source tree.
 */

#ifndef ZLMEDIAKIT_MP2V_H
#define ZLMEDIAKIT_MP2V_H

#include "Extension/Frame.h"
#include "Extension/Track.h"

/*
 * MPEG-2 Video（ISO/IEC 13818-2，H.262）编码插件
 *
 * 码流层级（均以 00 00 01 xx 起始码开头）：
 *   sequence_header (B3) -> [sequence_extension (B5)] -> [GOP header (B8)]
 *   -> picture_header (00) -> [picture_coding_extension (B5)] -> slice (01~AF) ... -> [sequence_end (B7)]
 * 一个 Frame 对应一个 picture（可能前面带着 sequence/GOP header）。
 *
 * 数据流中的角色：
 *   - MP2VFrameHelper：通过 picture header 的 picture_coding_type 判断 I 帧（keyFrame）；
 *   - MP2VTrack      ：从 sequence header 解析宽高、帧率；
 *   - MP2VRtpEncoder/Decoder（MP2VRtp.h）：RFC 2250 打包/解包；
 *   - mp2v_plugin 在 Factory.cpp 中 REGISTER_CODEC 注册；RTMP 不支持。
 */
namespace mediakit {

/**
 * MPEG-2 Video 帧辅助类模板
 * MPEG-2 Video frame helper class template
 */
template <typename Parent>
class MP2VFrameHelper : public Parent {
public:
    using Ptr = std::shared_ptr<MP2VFrameHelper>;

    template <typename... ARGS>
    MP2VFrameHelper(ARGS &&...args)
        : Parent(std::forward<ARGS>(args)...) {
        this->_codec_id = CodecMP2V;
    }

    /**
     * MPEG-2 视频起始码: 00 00 01 00 (picture_start_code)
     * I帧判断：picture_coding_type == 1 (I-Picture)
     * picture_coding_type 位于 picture header 的第 11-12 bit (从 temporal_reference 之后)
     *
     * MPEG-2 video start code: 00 00 01 00 (picture_start_code)
     * I-frame detection: picture_coding_type == 1 (I-Picture)
     */
    bool keyFrame() const override {
        auto data = (const uint8_t *)this->data() + this->prefixSize();
        auto size = this->size() - this->prefixSize();
        return isMP2VKeyFrame(data, size);
    }

    // sequence header 不单独成帧（与 picture 打包在一起），所以没有配置帧概念
    bool configFrame() const override { return false; }

    /**
     * picture_header 起始码后的布局：
     *   temporal_reference(10) | picture_coding_type(3) | vbv_delay(16) | ...
     * 起始码后第 2 个字节 data[i+5] 的 bit5~3（从高位数第 3~5 位）就是 picture_coding_type，故 (>>3)&7。
     * 只检查找到的第一个 picture header；找不到（如纯 sequence header 片段）返回 false。
     */
    static bool isMP2VKeyFrame(const uint8_t *data, size_t size) {
        // 查找 picture start code (00 00 01 00)，然后检查 picture_coding_type
        // Look for picture start code (00 00 01 00), then check picture_coding_type
        for (size_t i = 0; i + 5 < size; ++i) {
            if (data[i] == 0x00 && data[i + 1] == 0x00 && data[i + 2] == 0x01 && data[i + 3] == 0x00) {
                // picture header: temporal_reference(10bits) + picture_coding_type(3bits)
                // picture_coding_type: 001 = I, 010 = P, 011 = B
                uint8_t picture_coding_type = (data[i + 5] >> 3) & 0x07;
                return picture_coding_type == 1;
            }
        }
        return false;
    }
};

/// MPEG-2 Video 帧类
using MP2VFrame = MP2VFrameHelper<FrameImp>;                // 自带 buffer，RTP 解码器用来拼帧
using MP2VFrameNoCacheAble = MP2VFrameHelper<FrameFromPtr>; // 引用外部内存，不可缓存

/**
 * MPEG-2 Video Track
 * 基于 VideoTrackImp（宽高/帧率成员由父类管理），只额外做一次 sequence header 解析。
 */
class MP2VTrack : public VideoTrackImp {
public:
    using Ptr = std::shared_ptr<MP2VTrack>;

    MP2VTrack() : VideoTrackImp(CodecMP2V) {}

    Track::Ptr clone() const override { return std::make_shared<MP2VTrack>(*this); }

    bool inputFrame(const Frame::Ptr &frame) override;

private:
    Sdp::Ptr getSdp(uint8_t payload_type) const override;

    /**
     * 从 sequence header 中解析宽高和帧率
     * Parse width, height and fps from sequence header
     */
    void parseSequenceHeader(const uint8_t *data, size_t size);

private:
    bool _seq_header_parsed = false; // 只解析第一个 sequence header，后续分辨率变化不再跟踪
};

} // namespace mediakit

#endif // ZLMEDIAKIT_MP2V_H
