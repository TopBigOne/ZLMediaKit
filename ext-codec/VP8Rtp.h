/*
 * Copyright (c) 2016-present The ZLMediaKit project authors. All Rights Reserved.
 *
 * This file is part of ZLMediaKit(https://github.com/ZLMediaKit/ZLMediaKit).
 *
 * Use of this source code is governed by MIT-like license that can be found in the
 * LICENSE file in the root of the source tree. All contributing project authors
 * may be found in the AUTHORS file in the root of the source tree.
 */

#ifndef ZLMEDIAKIT_VP8RTPCODEC_H
#define ZLMEDIAKIT_VP8RTPCODEC_H

#include "VP8.h"
// for DtsGenerator
#include "Common/Stamp.h"
#include "Rtsp/RtpCodec.h"

namespace mediakit {

/*
 * VP8 RTP 封装/解封装 (RFC 7741)
 * RTP payload = VP8 payload descriptor(1~6 字节) + VP8 帧数据片段，
 * 同一帧的所有包共用 RTP 时间戳，最后一个包 marker=1；帧起点由 descriptor 的 S=1 且 PID=0 标识。
 */

/**
 * vp8 rtp解码类
 * 将 vp8 over rtsp-rtp 解复用出 VP8Frame
 * 策略：S=1&&PID=0 开始新帧，marker=1 输出；帧内序号不连续则丢该帧；
 * 一旦发现丢包则整个 GOP 丢弃，直到下一个关键帧(VP8 帧间强依赖，丢参考帧会花屏)。
 */
class VP8RtpDecoder : public RtpCodec {
public:
    using Ptr = std::shared_ptr<VP8RtpDecoder>;

    VP8RtpDecoder();

    /**
     * 输入vp8 rtp包
     * @param rtp rtp包
     * @param key_pos 此参数忽略之
     */
    bool inputRtp(const RtpPacket::Ptr &rtp, bool key_pos = true) override;

private:
    bool decodeRtp(const RtpPacket::Ptr &rtp);
    void outputFrame(const RtpPacket::Ptr &rtp);
    void obtainFrame();

private:
    // 检测到丢包后置位，直到收到关键帧才恢复输出
    bool _gop_dropped = false;
    // 当前帧无效(未收到帧首包或中途丢包)，初始为 true 以等待第一个帧首包
    bool _frame_drop = true;
    // 是否已收到过包(_last_seq 是否有效)；不用 _last_seq==0 判断，避免 seq 回绕到 0 时漏检丢包
    bool _has_last_seq = false;
    // 上一个包的序号
    uint16_t _last_seq = 0;
    VP8Frame::Ptr _frame;
    DtsGenerator _dts_generator;
};

/**
 * vp8 rtp打包类
 * 按 MTU 均分切片，每包带最简 descriptor(仅首字节)，首包 S=1，末包 marker=1，不分 partition(PID 恒为 0)
 */
class VP8RtpEncoder : public RtpCodec {
public:
    using Ptr = std::shared_ptr<VP8RtpEncoder>;

    bool inputFrame(const Frame::Ptr &frame) override;
};

}//namespace mediakit

#endif //ZLMEDIAKIT_VP8RTPCODEC_H
