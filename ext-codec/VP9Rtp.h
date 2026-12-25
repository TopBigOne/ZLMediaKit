/*
 * Copyright (c) 2016-present The ZLMediaKit project authors. All Rights Reserved.
 *
 * This file is part of ZLMediaKit(https://github.com/ZLMediaKit/ZLMediaKit).
 *
 * Use of this source code is governed by MIT-like license that can be found in the
 * LICENSE file in the root of the source tree. All contributing project authors
 * may be found in the AUTHORS file in the root of the source tree.
 */

#ifndef ZLMEDIAKIT_VP9RTPCODEC_H
#define ZLMEDIAKIT_VP9RTPCODEC_H

#include "VP9.h"
// for DtsGenerator
#include "Common/Stamp.h"
#include "Rtsp/RtpCodec.h"

namespace mediakit {

/*
 * VP9 RTP 封装/解封装 (RFC 9628 / draft-ietf-payload-vp9)
 * RTP payload = VP9 payload descriptor + VP9 帧数据片段。
 * descriptor 首字节 I/P/L/F/B/E/V：B/E 标记"层帧"(layer frame)的首/末包，
 * marker=1 则标记整幅图像(可能含多个空间层)的最后一个包。
 */

/**
 * VP9 rtp解码类
 * 将 VP9 over rtsp-rtp 解复用出 VP9Frame
 * 策略：B=1 开始新帧，E=1 输出(以层帧为单位，而非 marker)；帧内丢包丢帧，
 * 检测到丢包或 descriptor 非法则丢弃至下一个关键帧。
 */
class VP9RtpDecoder : public RtpCodec {
public:
    using Ptr = std::shared_ptr<VP9RtpDecoder>;

    VP9RtpDecoder();

    /**
     * 输入VP9 rtp包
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
    // 当前帧无效(等待 B=1 首包)，初始为 true
    bool _frame_drop = true;
    // 上一个包序号，0 被当作"尚未收到"
    uint16_t _last_seq = 0;
    VP9Frame::Ptr _frame;
    DtsGenerator _dts_generator;
};

/**
 * VP9 rtp打包类
 * 非 flexible、无分层：descriptor 固定 3 字节(首字节 + 15bit PictureID)，首包 B=1，末包 E=1 且 marker=1
 */
class VP9RtpEncoder : public RtpCodec {
public:
    using Ptr = std::shared_ptr<VP9RtpEncoder>;

    bool inputFrame(const Frame::Ptr &frame) override;
private:
    // 15bit PictureID，每帧递增并回绕，接收端(如浏览器)用来检测丢帧
    uint16_t _pic_id = 0;
};

}//namespace mediakit

#endif //ZLMEDIAKIT_VP9RTPCODEC_H
