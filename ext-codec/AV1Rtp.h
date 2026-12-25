/*
 * Copyright (c) 2016-present The ZLMediaKit project authors. All Rights Reserved.
 *
 * This file is part of ZLMediaKit(https://github.com/ZLMediaKit/ZLMediaKit).
 *
 * Use of this source code is governed by MIT-like license that can be found in the
 * LICENSE file in the root of the source tree. All contributing project authors
 * may be found in the AUTHORS file in the root of the source tree.
 */

#ifndef ZLMEDIAKIT_AV1RTP_H
#define ZLMEDIAKIT_AV1RTP_H

#include "Rtsp/RtpCodec.h"
#include "Extension/Frame.h"
#include "Extension/CommonRtp.h"

/*
 * AV1 RTP 封装/解封装 (AV1 RTP Payload Format, AOMedia 规范)
 *
 * RTP payload = 1 字节聚合头(Aggregation Header) + 若干 OBU element：
 *    0 1 2 3 4 5 6 7
 *   +-+-+-+-+-+-+-+-+
 *   |Z|Y| W |N|-|-|-|
 *   +-+-+-+-+-+-+-+-+
 *   Z: 第一个 element 是上一个包中 OBU 的续片(分片的后续部分)
 *   Y: 最后一个 element 会在下一个包继续(分片未结束)
 *   W: element 个数(1~3)；W=0 表示个数任意，此时每个 element 前都有 leb128 长度
 *      W!=0 时最后一个 element 省略长度字段(占满剩余 payload)
 *   N: 本包是新的 coded video sequence 的第一个包(即关键帧 + Sequence Header)
 *
 * 每个 element 是一个"去掉 obu_size 字段"的 OBU(或其分片)：obu_has_size_field 应置 0，
 * 长度改由 element 前的 leb128 表示。Temporal Delimiter / Tile List / Padding OBU 不应传输。
 *
 * 数据流角色：
 *   AV1RtpEncoder：AV1Frame(带 obu_size 的 TU) → RTP 包序列(同一 TU 共用时间戳，末包 marker=1)
 *   AV1RtpDecoder：RTP 包序列 → 重组为带 obu_size 的 TU，输出 AV1Frame
 */
namespace mediakit {

/**
 * AV1 RTP编码器
 */
class AV1RtpEncoder : public RtpCodec {
public:
    using Ptr = std::shared_ptr<AV1RtpEncoder>;

    AV1RtpEncoder();
    ~AV1RtpEncoder() override = default;

    bool inputFrame(const Frame::Ptr &frame) override;

private:
    // AV1 OBU信息
    struct ObuInfo {
        uint8_t header;
        uint8_t extension_header;
        const uint8_t* payload_data;
        size_t payload_size;
        bool has_extension;
        bool has_size_field;
    };

    // 把 TU 拆成 OBU 列表，并剔除 TD/TileList/Padding
    std::vector<ObuInfo> parseObus(const uint8_t* data, size_t size);
    // 生成一个 RTP 包：聚合头 + 已拼好的 element 数据
    void outputRtp(const uint8_t* data, size_t len, bool mark, uint64_t stamp, uint8_t aggregation_header, bool key_pos);
    uint8_t makeAggregationHeader(bool first_obu_is_fragment, bool last_obu_is_fragment,
                                  int num_obu_elements, bool starts_new_coded_video_sequence);

private:
    // 是否已发送过带 Sequence Header 的帧；之前的帧接收端无法解码，直接丢弃
    bool _got_key_frame = false;
};

/**
 * AV1 RTP解码器
 * 以 RTP 时间戳划分时间单元：同一时间戳的包属于同一个 TU；marker=1 或时间戳变化时收尾输出。
 * 丢包策略：序号不连续 / 孤立续片 / payload 非法时丢弃当前 TU；若丢的是新序列起始 TU，
 * 则重置"已收到关键帧"标志，等待下一个 Sequence Header 再恢复输出，避免花屏。
 */
class AV1RtpDecoder : public RtpCodec {
public:
    using Ptr = std::shared_ptr<AV1RtpDecoder>;

    AV1RtpDecoder();
    ~AV1RtpDecoder() override = default;

    bool inputRtp(const RtpPacket::Ptr &rtp, bool key_pos = false) override;

private:
    struct AggregationHeader {
        bool first_obu_is_fragment;     // Z bit
        bool last_obu_is_fragment;      // Y bit
        int num_obu_elements;           // W field (0 = any number)
        bool starts_new_coded_video_sequence;  // N bit
    };

    AggregationHeader parseAggregationHeader(uint8_t header);
    // 申请新的输出帧对象，并清除"新序列"标志
    void obtainFrame();
    // 把一个完整 OBU 追加到当前帧，必要时补回 obu_size 字段
    bool emitObu(const uint8_t* data, size_t size);
    // 按聚合头遍历 payload 中的 element，处理分片拼接
    bool processPayload(const AggregationHeader& agg_header, const uint8_t* data,
                        size_t remaining);
    // 输出当前帧(pts=dts=stamp)并申请新帧
    void flushFrame(uint64_t stamp);
    // 清空所有组包/序号/时间戳状态，并要求重新等待 Sequence Header
    void resetState();

private:
    // 上一个包的毫秒时间戳，时间戳变化触发"无 marker 收尾"时用作帧时间戳
    uint64_t _last_dts = 0;
    // 正在组装的 TU
    FrameImp::Ptr _frame;
    // 跨包 OBU 分片的拼接缓冲(Y=1 时暂存，下一包 Z=1 时续接)
    std::vector<uint8_t> _fragment_buffer;
    // 是否有未结束的 OBU 分片
    bool _assembling_fragment = false;
    // 当前 TU 已确认残缺，后续同 TU 的包全部丢弃，直到 marker/时间戳变化
    bool _drop_frame = false;
    // 当前 TU 是否以 N=1 开始(携带新序列的 Sequence Header)
    bool _current_frame_starts_new_sequence = false;
    // 是否已收到 Sequence Header；未收到前输出的帧无法解码
    bool _received_keyframe = false;
    bool _has_last_stamp = false;
    // 上一个包的 RTP 原始时间戳，用于识别 TU 边界
    uint32_t _last_rtp_stamp = 0;
    // 上一个时间单元是否已经收到 marker 正常收尾，用于判断丢失的报文属于哪个时间单元
    bool _unit_completed = false;
    bool _has_last_seq = false;
    uint16_t _last_seq = 0;
    bool _has_last_ssrc = false;
    uint32_t _last_ssrc = 0;
};

}//namespace mediakit
#endif //ZLMEDIAKIT_AV1RTP_H
