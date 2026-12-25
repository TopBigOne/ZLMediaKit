/*
 * Copyright (c) 2016-present The ZLMediaKit project authors. All Rights Reserved.
 *
 * This file is part of ZLMediaKit(https://github.com/ZLMediaKit/ZLMediaKit).
 *
 * Use of this source code is governed by MIT-like license that can be found in the
 * LICENSE file in the root of the source tree. All contributing project authors
 * may be found in the AUTHORS file in the root of the source tree.
 */

#ifndef ZLMEDIAKIT_H264RTPCODEC_H
#define ZLMEDIAKIT_H264RTPCODEC_H

#include "H264.h"
// for DtsGenerator
#include "Common/Stamp.h"
#include "Rtsp/RtpCodec.h"

namespace mediakit {

/**
 * h264 rtp解码类
 * 将 h264 over rtsp-rtp 解复用出 h264-Frame
 * rfc3984
 * h264 rtp decoder class
 * Demultiplex h264-Frame from h264 over rtsp-rtp
 * rfc3984
 
 * [AUTO-TRANSLATED:84b4831b]
 */
/*
 * 角色：RTSP 拉流 / RTSP 推流服务端 / WebRTC 推流 收到的 H264 RTP 包 -> inputRtp -> 重组出带 4 字节起始码的
 * 单个 NALU 帧 -> RtpCodec::inputFrame -> H264Track。
 * 支持 RFC 6184（取代 RFC 3984）中的 Single NALU(1~23)、STAP-A(24)、FU-A(28)；STAP-B/MTAP/FU-B 等交错模式不支持。
 * 时间戳：使用 RtpPacket 的毫秒时间戳（ntp_stamp）作为 pts，RTP 里没有 dts，由 DtsGenerator 根据 pts 序列推算（处理 B 帧重排）。
 * 丢包处理：检测到 seq 不连续就进入 "_gop_dropped" 状态，丢弃后续非配置帧直到下一个关键帧，避免花屏。
 */
class H264RtpDecoder : public RtpCodec{
public:
    using Ptr = std::shared_ptr<H264RtpDecoder>;

    H264RtpDecoder();

    /**
     * 输入264 rtp包
     * @param rtp rtp包
     * @param key_pos 此参数忽略之
     * Input 264 rtp packet
     * @param rtp rtp packet
     * @param key_pos This parameter is ignored
     
     * [AUTO-TRANSLATED:a9ed29db]
     */
    bool inputRtp(const RtpPacket::Ptr &rtp, bool key_pos = true) override;

private:
    bool singleFrame(const RtpPacket::Ptr &rtp, const uint8_t *ptr, ssize_t size, uint64_t stamp);
    bool unpackStapA(const RtpPacket::Ptr &rtp, const uint8_t *ptr, ssize_t size, uint64_t stamp);
    bool mergeFu(const RtpPacket::Ptr &rtp, const uint8_t *ptr, ssize_t size, uint64_t stamp, uint16_t seq);

    bool decodeRtp(const RtpPacket::Ptr &rtp);
    H264Frame::Ptr obtainFrame();
    void outputFrame(const RtpPacket::Ptr &rtp, const H264Frame::Ptr &frame);

private:
    // 上一个 rtp 包是否属于“GOP 起点”（含 SPS/PPS/IDR），用于只在 GOP 起点的第一个包返回 true
    bool _is_gop = false;
    // 因丢包/非法包进入丢帧状态，直到收到下一个关键帧才恢复
    bool _gop_dropped = false;
    // 当前 FU-A 分片序列是否已失效；初始为 true，必须收到带 S 位的首个分片才开始组帧
    bool _fu_dropped = true;
    // 上一个 rtp 包的 seq，0 视为“尚未收到”
    uint16_t _last_seq = 0;
    // 正在组装/待输出的帧，输出后立即换新（避免下游持有的帧被改写）
    H264Frame::Ptr _frame;
    DtsGenerator _dts_generator;
};

/**
 * 264 rtp打包类
 * 264 rtp packaging class
 
 * [AUTO-TRANSLATED:baed5b50]
 */
/*
 * 角色：H264Track 分发出来的帧 -> inputFrame -> 按 MTU 拆成 RTP 包 -> RtpCodec::inputRtp -> RtspMediaSource 的 RTP 环形缓存
 * （供 RTSP 播放、WebRTC 播放等使用）。
 * 打包策略（RFC 6184）：
 *   - NALU 能放进一个包：配置 rtp.h264_stap_a=1 时用只含一个 NALU 的 STAP-A（兼容 WebRTC），否则用 Single NALU；
 *     STAP-A 多出的 3 字节放不下、但 Single NALU 放得下时，改用 Single NALU，保证不超过 MaxSize；
 *   - 放不下：FU-A 分片。
 * marker 位：一个访问单元（同一时间戳的所有 NALU）的最后一个 RTP 包置 1。由于事先不知道某个 NALU 是否是 AU 的最后一个，
 *   普通模式下会缓存一帧（_last_frame），等下一帧到来比较 pts 再决定；低延迟模式则每个 NALU 都置 marker。
 * SPS/PPS 不直接打包，而是缓存起来在每个关键帧前插入，保证 RTP 的 GOP 缓存总以 SPS 开头。
 */
class H264RtpEncoder : public RtpCodec {
public:
    using Ptr = std::shared_ptr<H264RtpEncoder>;

    /**
     * 输入264帧
     * @param frame 帧数据，必须
     * Input 264 frame
     * @param frame Frame data, required
     
     * [AUTO-TRANSLATED:1190bc60]
     */
    bool inputFrame(const Frame::Ptr &frame) override;

    /**
     * 刷新输出所有frame缓存
     * Flush all frame buffers in the output
     
     
     * [AUTO-TRANSLATED:adaea568]
     */
    void flush() override;

private:
    void insertConfigFrame(uint64_t pts);
    bool inputFrame_l(const Frame::Ptr &frame, bool is_mark);
    void packRtp(const char *data, size_t len, uint64_t pts, bool is_mark, bool gop_pos);
    void packRtpFu(const char *data, size_t len, uint64_t pts, bool is_mark, bool gop_pos);
    void packRtpStapA(const char *data, size_t len, uint64_t pts, bool is_mark, bool gop_pos);
    void packRtpSingleNalu(const char *data, size_t len, uint64_t pts, bool is_mark, bool gop_pos);
    void packRtpSmallFrame(const char *data, size_t len, uint64_t pts, bool is_mark, bool gop_pos);

private:
    Frame::Ptr _sps;
    Frame::Ptr _pps;
    // 延迟一帧输出，用于判断 marker 位（见类注释）
    Frame::Ptr _last_frame;
};

}//namespace mediakit

#endif //ZLMEDIAKIT_H264RTPCODEC_H
