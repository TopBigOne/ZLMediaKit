/*
 * Copyright (c) 2016-present The ZLMediaKit project authors. All Rights Reserved.
 *
 * This file is part of ZLMediaKit(https://github.com/ZLMediaKit/ZLMediaKit).
 *
 * Use of this source code is governed by MIT-like license that can be found in the
 * LICENSE file in the root of the source tree. All contributing project authors
 * may be found in the AUTHORS file in the root of the source tree.
 */

#ifndef ZLMEDIAKIT_H265RTPCODEC_H
#define ZLMEDIAKIT_H265RTPCODEC_H

#include "H265.h"
#include "Rtsp/RtpCodec.h"
// for DtsGenerator
#include "Common/Stamp.h"

namespace mediakit {

/**
 * h265 rtp解码类
 * 将 h265 over rtsp-rtp 解复用出 h265-Frame
 * 《草案（H265-over-RTP）draft-ietf-payload-rtp-h265-07.pdf》
 * h265 rtp decoder class
 * Demultiplex h265-Frame from h265 over rtsp-rtp
 * 《Draft (H265-over-RTP) draft-ietf-payload-rtp-h265-07.pdf》
 
 * [AUTO-TRANSLATED:24e7e278]
 */
// 数据流：RtspSession/RtpProcess 等收到 RTP -> inputRtp() -> 按 RFC 7798 拆/拼出完整 NALU
//        -> outputFrame() 生成 dts -> RtpCodec::inputFrame() -> H265Track。
// 支持三种载荷：单 NALU(type<48)、AP 聚合包(48)、FU 分片(49)；PACI(50) 与 DONL 字段不支持。
// 返回值语义：inputRtp 返回 true 表示该 RTP 是一个 GOP 起点，供上层 RTP 环形缓存定位 GOP。
class H265RtpDecoder : public RtpCodec {
public:
    using Ptr = std::shared_ptr<H265RtpDecoder>;

    H265RtpDecoder();

    /**
     * 输入265 rtp包
     * @param rtp rtp包
     * @param key_pos 此参数忽略之
     * Input 265 rtp packet
     * @param rtp rtp packet
     * @param key_pos This parameter is ignored
     
     * [AUTO-TRANSLATED:35e8fa1d]
     */
    bool inputRtp(const RtpPacket::Ptr &rtp, bool key_pos = true) override;

private:
    bool unpackAp(const RtpPacket::Ptr &rtp, const uint8_t *ptr, ssize_t size, uint64_t stamp);
    bool mergeFu(const RtpPacket::Ptr &rtp, const uint8_t *ptr, ssize_t size, uint64_t stamp, uint16_t seq);
    bool singleFrame(const RtpPacket::Ptr &rtp, const uint8_t *ptr, ssize_t size, uint64_t stamp);

    bool decodeRtp(const RtpPacket::Ptr &rtp);
    H265Frame::Ptr obtainFrame();
    void outputFrame(const RtpPacket::Ptr &rtp, const H265Frame::Ptr &frame);

private:
    bool _is_gop = false;           // 上一个 RTP 是否属于 GOP 起点，用于只在 GOP 第一个包返回 true
    // sprop-max-don-diff>0 时 AP/FU 会携带 DONL，目前恒为 false（未从 SDP 解析，DONL 不支持）；
    // 已知限制：对端开启 DONL 时 AP/FU 载荷解析会整体错位
    bool _using_donl_field = false;
    bool _gop_dropped = false;      // 检测到丢包后置 true，丢弃后续帧直到下一个关键帧，避免花屏
    bool _fu_dropped = true;        // 当前 FU 是否不完整；初始 true 表示必须先收到 S 位分片
    uint16_t _last_seq = 0;
    H265Frame::Ptr _frame;          // 正在组装/待输出的帧，输出后换新对象
    DtsGenerator _dts_generator;    // RTP 只有 pts(=时间戳)，B 帧场景需根据 pts 排序推算 dts
};

/**
 * 265 rtp打包类
 * 265 rtp packer class
 
 * [AUTO-TRANSLATED:4b3f96fe]
 */
// 数据流：H265Track -> inputFrame(单个 NALU) -> 小于 MTU 走单 NALU 包，否则 FU 分片
//        -> RtpCodec::inputRtp() -> RTP 环形缓存（RtspMediaSource 等）。
// 参数集不直接发送，而是缓存起来，在每个关键帧前插入（VPS->SPS->PPS），使 GOP 缓存自包含。
// marker 位：标记一个访问单元(一帧画面)的最后一个 RTP 包。非低延迟模式下缓存一帧，
//           看下一帧 pts 是否变化来决定当前 NALU 是不是该帧的最后一个（多 slice 同 pts）。
class H265RtpEncoder : public RtpCodec {
public:
    using Ptr = std::shared_ptr<H265RtpEncoder>;

    /**
     * 输入265帧
     * @param frame 帧数据，必须
     * Input 265 frame
     * @param frame Frame data, required
     
     * [AUTO-TRANSLATED:48454707]
     */
    bool inputFrame(const Frame::Ptr &frame) override;

    /**
     * 刷新输出所有frame缓存
     * Flush all frame cache in output
     
     
     * [AUTO-TRANSLATED:adaea568]
     */
    void flush() override;

private:
    void packRtp(const char *ptr, size_t len, uint64_t pts, bool is_mark, bool gop_pos);
    void packRtpFu(const char *ptr, size_t len, uint64_t pts, bool is_mark, bool gop_pos);
    void insertConfigFrame(uint64_t pts);
    bool inputFrame_l(const Frame::Ptr &frame, bool is_mark);
private:
    Frame::Ptr _sps;
    Frame::Ptr _pps;
    Frame::Ptr _vps;
    Frame::Ptr _last_frame; // 非低延迟模式下延迟一帧输出，用于判定 marker 位
};

}//namespace mediakit

#endif //ZLMEDIAKIT_H265RTPCODEC_H
