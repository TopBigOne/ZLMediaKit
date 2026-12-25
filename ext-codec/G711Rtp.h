/*
 * Copyright (c) 2016-present The ZLMediaKit project authors. All Rights Reserved.
 *
 * This file is part of ZLMediaKit(https://github.com/ZLMediaKit/ZLMediaKit).
 *
 * Use of this source code is governed by MIT-like license that can be found in the
 * LICENSE file in the root of the source tree. All contributing project authors
 * may be found in the AUTHORS file in the root of the source tree.
 */

#ifndef ZLMEDIAKIT_G711RTP_H
#define ZLMEDIAKIT_G711RTP_H

#include "Rtsp/RtpCodec.h"
#include "Extension/Frame.h"
#include "Extension/CommonRtp.h"

namespace mediakit {

/**
 * G711 rtp编码类
 * G711 rtp encoding class
 
 * [AUTO-TRANSLATED:92aa6cf3]
 */
// 仅用于静态 PT 0/8。上游 G711 帧长度五花八门（TS/PS/RTMP 里常见 40ms、64ms、甚至 1024 字节），
// 这里先缓存再按固定时长（默认 20ms = 160 字节）重新切包，RTP 时钟 8000Hz。
class G711RtpEncoder : public RtpCodec {
public:
    using Ptr = std::shared_ptr<G711RtpEncoder>;

    /**
     * 构造函数
     * @param sample_rate 音频采样率
     * @param channels 通道数
     * @param sample_bit 音频采样位数
     * Constructor
     * @param sample_rate audio sample rate
     * @param channels Number of channels
     * @param sample_bit audio sample bits

     * [AUTO-TRANSLATED:dbbd593e]
     */
    G711RtpEncoder(int sample_rate = 8000, int channels = 1, int sample_bit = 16);

    /**
     * 输入帧数据并编码成rtp
     * Input frame data and encode it into rtp
     
     
     * [AUTO-TRANSLATED:02bc9009]
     */
    bool inputFrame(const Frame::Ptr &frame) override;

    void setOpt(int opt, const toolkit::Any &param) override;

private:
    int _channels;
    int _sample_rate;
    int _sample_bit;

    uint32_t _pkt_dur_ms = 20;            // 每个 RTP 包的时长，可通过 RTP_ENCODER_PKT_DUR_MS 设置（20~180，按 20 向上取整）
    uint32_t _pkt_bytes = 0;              // 每包字节数，首帧时按 _pkt_dur_ms 计算一次
    toolkit::BufferLikeString _buffer;    // 尚未凑满一包的残留数据
    bool _has_last_stamp = false;         // 是否已输出过包
    uint64_t _last_stamp = 0;             // 上一个输出包的时间戳(ms，已对齐到 _pkt_dur_ms 网格)
};

}//namespace mediakit
#endif //ZLMEDIAKIT_G711RTP_H
