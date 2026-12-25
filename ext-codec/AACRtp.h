/*
 * Copyright (c) 2016-present The ZLMediaKit project authors. All Rights Reserved.
 *
 * This file is part of ZLMediaKit(https://github.com/ZLMediaKit/ZLMediaKit).
 *
 * Use of this source code is governed by MIT-like license that can be found in the
 * LICENSE file in the root of the source tree. All contributing project authors
 * may be found in the AUTHORS file in the root of the source tree.
 */

#ifndef ZLMEDIAKIT_AACRTPCODEC_H
#define ZLMEDIAKIT_AACRTPCODEC_H

#include "AAC.h"
#include "Rtsp/RtpCodec.h"

/*
 * AAC 的 RTP 封装：RFC 3640 mpeg4-generic，mode=AAC-hbr
 *
 * RTP payload 布局：
 *   | AU-headers-length(16bit，单位 bit) | AU-header[0] | AU-header[1] | ... | AU[0] | AU[1] | ... |
 *   每个 AU-header 16 bit = AU-size(13bit，字节数) + AU-index/AU-index-delta(3bit，通常为 0)
 * RTP 包里不带 ADTS 头，AAC 参数通过 SDP 的 config= 传递；RTP 时钟 = 音频采样率。
 *
 * 数据流位置：
 *   AACRtpEncoder：AACTrack(带 ADTS) -> 剥 ADTS -> RTP（RtspMediaSource / WebRTC 等）
 *   AACRtpDecoder：RTSP 拉流/推流收到的 RTP -> 裸 AAC 帧 -> AACTrack::inputFrame（再补 ADTS）
 */
namespace mediakit {
/**
 * aac rtp转adts类
 * aac rtp to adts class
 
 * [AUTO-TRANSLATED:8ff7580f]
 */
class AACRtpDecoder : public RtpCodec {
public:
    using Ptr = std::shared_ptr<AACRtpDecoder>;

    AACRtpDecoder();

    /**
     * 输入rtp并解码
     * @param rtp rtp数据包
     * @param key_pos 此参数内部强制转换为false,请忽略之
     * input rtp and decode
     * @param rtp rtp data packet
     * @param key_pos this parameter is internally forced to false, please ignore it
     
     * [AUTO-TRANSLATED:2993fcbe]
     */
    bool inputRtp(const RtpPacket::Ptr &rtp, bool key_pos = false) override;

private:
    void obtainFrame();
    void flushData();

private:
    uint64_t _last_dts = 0;   // 上一个 RTP 包的时间戳(ms)，用于估算一包多 AU 时每个 AU 的时间间隔
    uint16_t _last_seq = 0;   // 上一个 RTP 包的 seq，用于发现分片丢失
    FrameImp::Ptr _frame;     // 正在拼装的 AU（AU 跨多个 RTP 包分片时会累积多次）
};


/**
 * aac adts转rtp类
 * aac adts to rtp class
 
 * [AUTO-TRANSLATED:1ed889e2]
 */
class AACRtpEncoder : public RtpCodec {
public:
    using Ptr = std::shared_ptr<AACRtpEncoder>;

    /**
     * 输入aac 数据，必须带dats头
     * @param frame 带dats头的aac数据
     * input aac data, must have dats header
     * @param frame aac data with dats header
     
     
     * [AUTO-TRANSLATED:459bba30]
     */
    bool inputFrame(const Frame::Ptr &frame) override;

private:
    void outputRtp(const char *data, size_t len, size_t total_len, bool mark, uint64_t stamp);

};

}//namespace mediakit

#endif //ZLMEDIAKIT_AACRTPCODEC_H
