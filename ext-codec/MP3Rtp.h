/*
 * Copyright (c) 2016-present The ZLMediaKit project authors. All Rights Reserved.
 *
 * This file is part of ZLMediaKit(https://github.com/ZLMediaKit/ZLMediaKit).
 *
 * Use of this source code is governed by MIT-like license that can be found in the
 * LICENSE file in the root of the source tree. All contributing project authors
 * may be found in the AUTHORS file in the root of the source tree.
 */

#ifndef ZLMEDIAKIT_MP3RTP_H
#define ZLMEDIAKIT_MP3RTP_H

#include "Rtsp/RtpCodec.h"
#include "Extension/Frame.h"
#include "Extension/CommonRtp.h"

namespace mediakit {

/*
 * MP3 的 RTP 封装，使用 RFC 2250 3.5 的 4 字节 MPEG Audio-specific header（MBZ + Frag_offset）。
 * 编码：每个输入 Frame 当作一帧，超出 MTU 时按 Frag_offset 分片，最后一片置 mark；
 *      与 MP2ARtpEncoder 不同，这里不会把一个 Frame 中的多个 MP3 帧拆开。
 */
class MP3RtpEncoder : public RtpCodec {
public:
    using Ptr = std::shared_ptr<MP3RtpEncoder>;

    MP3RtpEncoder(int sample_rate = 44100, int channels = 2, int sample_bit = 16);

    void outputRtp(const char *data, size_t len, size_t offset, bool mark, uint64_t stamp);

    bool inputFrame(const Frame::Ptr &frame) override;

private:
    int _channels;
    int _sample_rate;
    int _sample_bit;
};


/*
 * 解码：去掉 4 字节头，按 Frag_offset 重组分片，出帧时间戳取帧首包的 RTP 时间戳（按 track 采样率时钟换算成 ms）；
 * 分片丢失或未收齐的帧整帧丢弃，不输出残缺帧。
 */
class MP3RtpDecoder : public RtpCodec {
public:
    using Ptr = std::shared_ptr<MP3RtpDecoder>;

    MP3RtpDecoder();

    bool inputRtp(const RtpPacket::Ptr &rtp, bool key_pos = false) override;

private:
    void obtainFrame();

    void flushData();

    size_t getFrameLength() const;

private:
    uint32_t _frag_stamp = 0;   // 正在重组的帧的 RTP 时间戳（RTP 时钟），用于校验后续分片属于同一帧
    FrameImp::Ptr _frame;       // 正在重组的帧
};

}//namespace mediakit
#endif //ZLMEDIAKIT_MP3RTP_H
