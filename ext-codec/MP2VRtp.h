/*
 * Copyright (c) 2016-present The ZLMediaKit project authors. All Rights Reserved.
 *
 * This file is part of ZLMediaKit(https://github.com/ZLMediaKit/ZLMediaKit).
 *
 * Use of this source code is governed by MIT-like license that can be found in the
 * LICENSE file in the root of the source tree. All contributing project authors
 * may be found in the AUTHORS file in the root of the source tree.
 */

#ifndef ZLMEDIAKIT_MP2VRTP_H
#define ZLMEDIAKIT_MP2VRTP_H

#include "MP2V.h"
#include "Common/Stamp.h"
#include "Rtsp/RtpCodec.h"

namespace mediakit {

// RFC 2250 MPEG Video-specific header (4 bytes)
//
//  0                   1                   2                   3
//  0 1 2 3 4 5 6 7 8 9 0 1 2 3 4 5 6 7 8 9 0 1 2 3 4 5 6 7 8 9 0 1
// +-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+
// |    MBZ  |T|         TR        |N|S|B|E|  P  | | BFC | | FFC |
// +-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+
//                                  AN             FBV     FFV
//
// 字段含义（RFC 2250 3.4）：
//   MBZ(5)  必须为 0
//   T(1)    1 = 后面还跟 4 字节 MPEG-2 扩展头（picture_coding_extension 的关键字段）
//   TR(10)  temporal_reference，图像在 GOP 内的显示序号
//   AN(1)   Active N：N 位是否有效（MPEG-1 必须为 0）
//   N(1)    New picture header：AN=1 时表示 picture header 内容有变化
//   S(1)    本包含 sequence header
//   B(1)    负载起点是 slice 开头（或 slice 前只有 sequence/GOP/picture header）
//   E(1)    负载最后一个字节是 slice 结尾
//   P(3)    picture_coding_type：1=I 2=P 3=B 4=D
//   FBV/BFC/FFV/FFC  来自 picture header 的 full_pel_*_vector 和 *_f_code（P/B 帧运动矢量参数）
// 帧边界：同一 picture 的所有包时间戳相同，最后一个包 RTP marker = 1。

static constexpr size_t kMP2VHeaderSize = 4; // 不含 T=1 时的 4 字节 MPEG-2 扩展头

/**
 * MP2V (MPEG-2 Video) RTP 解码器
 * 将 MPEG-2 Video over RTP 解复用出 MP2V Frame
 * RFC 2250
 *
 * 组帧策略：以"时间戳变化"或"marker 位"作为帧结束，剥掉 RFC 2250 头后拼接 ES；
 * 丢包时残缺帧整帧丢弃（丢到下一帧起点），并以 GOP 为单位丢弃（_gop_dropped），
 * 直到下一个 I 帧才恢复输出，避免花屏。
 */
class MP2VRtpDecoder : public RtpCodec {
public:
    using Ptr = std::shared_ptr<MP2VRtpDecoder>;

    MP2VRtpDecoder();

    /**
     * 输入 MPEG-2 Video RTP 包
     * @param rtp rtp包
     * @param key_pos 此参数忽略之
     */
    bool inputRtp(const RtpPacket::Ptr &rtp, bool key_pos = true) override;

private:
    bool decodeRtp(const RtpPacket::Ptr &rtp);
    void outputFrame(const RtpPacket::Ptr &rtp);
    void obtainFrame();

private:
    bool _gop_dropped = true;    // 当前 GOP 是否已因丢包作废；初始为 true，等第一个 I 帧才开始输出
    bool _drop_flag = false;     // 检测到丢包且未到下一帧起点，丢弃时间戳为 _drop_stamp 的剩余分片
    uint64_t _drop_stamp = 0;    // 被丢弃帧的时间戳（毫秒，与 _frame->_pts 同单位）
    uint16_t _last_seq = 0;      // 上一个 RTP 包序号，用于连续性检测
    uint8_t _picture_type = 0;   // 当前帧首包 RFC 2250 头中的 P 字段
    MP2VFrame::Ptr _frame;       // 正在拼接的帧
    DtsGenerator _dts_generator; // MPEG-2 有 B 帧，RTP 只带 pts，需要推算 dts
};

/**
 * MP2V (MPEG-2 Video) RTP 编码器
 * 将 MPEG-2 Video 帧打包为 RTP
 * RFC 2250
 *
 * 每帧先解析一次 picture header 填好 TR/P/运动矢量参数，再按 MTU 均匀切片；
 * 不发送 T=1 的 MPEG-2 扩展头，也不按 slice 边界对齐切分（实现简化）。
 * 已知限制：不完全符合 RFC 2250 对 MPEG-2 的建议（包不保证以 slice 开头，严格按 slice 重同步的
 * 接收端丢包后恢复变慢）；要符合需按 slice 起始码重写切片逻辑，当前未做。
 */
class MP2VRtpEncoder : public RtpCodec {
public:
    using Ptr = std::shared_ptr<MP2VRtpEncoder>;

    /**
     * 输入 MPEG-2 Video 帧
     * @param frame 帧数据
     */
    bool inputFrame(const Frame::Ptr &frame) override;

private:
    /**
     * 构建 RFC 2250 MPEG Video-specific header
     * @param buf 输出缓冲区，至少4字节
     * @param data MPEG-2 ES 数据
     * @param size 数据大小
     * @param is_begin_of_slice 是否为 slice 起始
     * @param is_end_of_slice 是否为 slice 结束
     */
    void buildMpvHeader(uint8_t *buf, const uint8_t *data, size_t size,
                        bool is_begin_of_slice, bool is_end_of_slice);

    /**
     * 解析当前帧信息（picture type, temporal reference 等）
     */
    void parsePictureInfo(const uint8_t *data, size_t size);

    /**
     * 查找 sequence header 是否存在
     */
    bool hasSequenceHeader(const uint8_t *data, size_t size);

private:
    // 以下字段每帧由 parsePictureInfo 刷新，同一帧所有分片共用
    uint16_t _temporal_ref = 0;   // TR
    uint8_t _picture_type = 0;    // P：1=I 2=P 3=B
    uint8_t _fbv = 0;             // full_pel_backward_vector（仅 B 帧）
    uint8_t _bfc = 0;             // backward_f_code（仅 B 帧）
    uint8_t _ffv = 0;             // full_pel_forward_vector（P/B 帧）
    uint8_t _ffc = 0;             // forward_f_code（P/B 帧）
    bool _has_seq_header = false; // 帧内是否带 sequence header（S 位）
};

} // namespace mediakit

#endif // ZLMEDIAKIT_MP2VRTP_H
