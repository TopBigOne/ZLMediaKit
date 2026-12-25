/*
 * Copyright (c) 2016-present The ZLMediaKit project authors. All Rights Reserved.
 *
 * This file is part of ZLMediaKit(https://github.com/ZLMediaKit/ZLMediaKit).
 *
 * Use of this source code is governed by MIT-like license that can be found in the
 * LICENSE file in the root of the source tree. All contributing project authors
 * may be found in the AUTHORS file in the root of the source tree.
 */

#include "MP2VRtp.h"
#include "Common/config.h"

namespace mediakit {

// ======================== MP2VRtpDecoder ========================

MP2VRtpDecoder::MP2VRtpDecoder() {
    obtainFrame();
}

// 每输出一帧就换一个新对象（从对象池取），因为旧帧已交给下游异步持有
void MP2VRtpDecoder::obtainFrame() {
    _frame = FrameImp::create<MP2VFrame>();
}

/**
 * 外层负责 GOP 级丢包管理：
 *   - 先 decodeRtp 拼帧（其返回值 = 本包是否结束了一个 I 帧）；
 *   - 再检查 seq 连续性，不连续则把 _gop_dropped 置位，此后直到下一个 I 帧前的帧都不输出；
 *   - 返回值告诉上层（RtpReceiver / RtpRing）这是否是可作为 GOP 起点的位置，
 *     用调用前的 _gop_dropped 判断，保证"恢复后的第一个 I 帧"不会被误报。
 * _last_seq == 0 被当作"尚未初始化"跳过检测（seq 恰好回绕到 0 时会漏检一次）。
 */
bool MP2VRtpDecoder::inputRtp(const RtpPacket::Ptr &rtp, bool key_pos) {
    auto seq = rtp->getSeq();
    auto last_gop_dropped = _gop_dropped;
    bool is_gop_start = decodeRtp(rtp);
    if (!_gop_dropped && seq != (uint16_t)(_last_seq + 1) && _last_seq) {
        _gop_dropped = true;
        WarnL << "start drop mp2v gop, last seq:" << _last_seq << ", rtp:\r\n" << rtp->dumpString();
    }
    _last_seq = seq;
    return is_gop_start && !last_gop_dropped;
}

/**
 * RFC 2250 MPEG Video-specific header (4 bytes):
 *
 *  0                   1                   2                   3
 *  0 1 2 3 4 5 6 7 8 9 0 1 2 3 4 5 6 7 8 9 0 1 2 3 4 5 6 7 8 9 0 1
 * +-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+
 * |    MBZ  |T|         TR        |AN|N|S|B|E|  P  | | BFC | | FFC |
 * +-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+
 *                                                    FBV     FFV
 *
 * T: MPEG-2 specific header extension present (1 bit)
 * TR: Temporal Reference (10 bits)
 * AN: Active N bit (1 bit)
 * N: New picture header (1 bit)
 * S: Sequence-header-present (1 bit)
 * B: Beginning-of-slice (1 bit)
 * E: End-of-slice (1 bit)
 * P: Picture-Type (3 bits): I(1), P(2), B(3), D(4)
 * FBV: full_pel_backward_vector (1 bit)
 * BFC: backward_f_code (3 bits)
 * FFV: full_pel_forward_vector (1 bit)
 * FFC: forward_f_code (3 bits)
 *
 * 解码只用到 T（决定头长）和 P（帧类型），其余字段对重组 ES 无影响，故注释掉。
 * 帧边界两种判定：
 *   1. 时间戳变化：兼容不置 marker 的发送端（seq 连续时才输出旧帧，再开始新帧）；
 *   2. marker 位：正常的帧结束，立即输出，减少一帧延迟。
 * 丢包（seq 跳变）：丢弃正在拼接的残缺帧；若跳变后的包不是帧起点，继续丢弃同一时间戳的分片，
 * 直到时间戳变化或收到该帧 marker（_drop_flag/_drop_stamp），保证残缺帧不会被输出。
 */
// 负载是否以 sequence header(B3) / GOP header(B8) / picture header(00) 开头，即一帧的起点
static bool isFrameStart(const uint8_t *data, size_t size) {
    return size >= 4 && data[0] == 0x00 && data[1] == 0x00 && data[2] == 0x01
        && (data[3] == 0xB3 || data[3] == 0xB8 || data[3] == 0x00);
}

bool MP2VRtpDecoder::decodeRtp(const RtpPacket::Ptr &rtp) {
    auto payload_size = rtp->getPayloadSize();
    if (payload_size <= (ssize_t)kMP2VHeaderSize) {
        // 负载太小，不包含有效数据
        return false;
    }
    auto payload = rtp->getPayload();
    auto stamp = rtp->getStampMS(); // 90kHz RTP 时间戳换算成毫秒，作为 pts
    auto seq = rtp->getSeq();

    // 解析 RFC 2250 MPEG Video-specific header
    // byte0 = MBZ(5) | T(1) | TR 高 2 位，T 在 bit2
    bool t_bit = (payload[0] >> 2) & 0x01;
    // uint16_t temporal_ref = ((payload[0] & 0x03) << 8) | payload[1];
    // bool seq_header_present = (payload[2] >> 5) & 0x01;
    // bool begin_of_slice = (payload[2] >> 4) & 0x01;
    // bool end_of_slice = (payload[2] >> 3) & 0x01;
    uint8_t picture_type = (payload[2] & 0x07); // byte2 = AN|N|S|B|E|P(3)

    // 如果 T bit 置位，还有 4 字节的 MPEG-2 扩展头需要跳过
    size_t header_size = kMP2VHeaderSize + (t_bit ? 4 : 0);
    if (payload_size <= (ssize_t)header_size) {
        return false;
    }

    auto es_data = payload + header_size;
    auto es_size = payload_size - header_size;

    // 先检测 seq 不连续，再处理时间戳切帧：否则上一帧 marker 包丢失时，
    // 新帧首包会先触发"时间戳变化输出上一帧"，把缺尾的帧输出出去
    if (seq != (uint16_t)(_last_seq + 1) && _last_seq) {
        bool new_frame = _frame->_buffer.empty() || stamp != _frame->_pts;
        // 正在拼接的帧（如有）已残缺，整帧丢弃
        _frame->_buffer.clear();
        // 本包若是新帧起点（时间戳变了且负载以 sequence/GOP/picture header 开头），从本包开始正常组帧；
        // 否则本包是某帧的中间分片，丢弃同一时间戳的后续分片，直到下一帧起点
        _drop_flag = !(new_frame && isFrameStart(es_data, es_size));
        _drop_stamp = stamp;
    }

    if (_drop_flag) {
        if (stamp == _drop_stamp) {
            if (rtp->getHeader()->mark) {
                // 被丢弃帧的最后一个分片，下一个包即新帧起点
                _drop_flag = false;
            }
            return false;
        }
        // 时间戳变化 = 被丢弃帧已结束，本包是新帧起点
        _drop_flag = false;
    }

    // 检查是否为新帧（时间戳变化）
    if (!_frame->_buffer.empty() && stamp != _frame->_pts) {
        // 时间戳变化而上一帧没收到 marker：seq 连续（丢包已在上面处理），说明发送端未置 marker，上一帧完整，输出
        outputFrame(rtp);
    }

    if (_frame->_buffer.empty()) {
        // 新帧开始
        _frame->_pts = stamp;
        _picture_type = picture_type;
    }

    // 追加 ES 数据
    _frame->_buffer.append((char *)es_data, es_size);

    // RTP mark bit 标识帧结束
    if (rtp->getHeader()->mark) {
        outputFrame(rtp);
        return _picture_type == 1; // I-Picture；用 RTP 头的 P 字段判断，不重新扫描 ES
    }

    return false;
}

/**
 * 输出当前拼好的帧：推算 dts -> 判定是否 I 帧（扫描 ES 中的 picture header）
 * -> 若处于 GOP 丢弃状态，遇到 I 帧才解除；丢弃状态下的帧直接扔掉。
 * rtp 参数仅用于打日志。
 */
void MP2VRtpDecoder::outputFrame(const RtpPacket::Ptr &rtp) {
    if (_frame->_buffer.empty()) {
        return;
    }

    // 生成 DTS（MPEG-2 有 B 帧，PTS 和 DTS 不一定相同）
    _dts_generator.getDts(_frame->_pts, _frame->_dts);

    bool is_key = _frame->keyFrame();
    if (is_key && _gop_dropped) {
        _gop_dropped = false;
        InfoL << "new mp2v gop received, rtp:\r\n" << rtp->dumpString();
    }
    if (!_gop_dropped) {
        RtpCodec::inputFrame(_frame);
    }
    obtainFrame();
}

// ======================== MP2VRtpEncoder ========================

bool MP2VRtpEncoder::hasSequenceHeader(const uint8_t *data, size_t size) {
    // 查找 sequence header start code: 00 00 01 B3
    for (size_t i = 0; i + 3 < size; ++i) {
        if (data[i] == 0x00 && data[i + 1] == 0x00 && data[i + 2] == 0x01 && data[i + 3] == 0xB3) {
            return true;
        }
    }
    return false;
}

/**
 * 从帧内第一个 picture header 提取 RFC 2250 头所需字段。
 * picture_header 起始码后的位布局（以 data[i+4] 的最高位为 bit0）：
 *   bit0~9   temporal_reference
 *   bit10~12 picture_coding_type
 *   bit13~28 vbv_delay
 *   bit29    full_pel_forward_vector  （仅 P/B）
 *   bit30~32 forward_f_code           （仅 P/B）
 *   bit33    full_pel_backward_vector （仅 B）
 *   bit34~36 backward_f_code          （仅 B）
 * 注：MPEG-2 中这些 f_code 字段固定为 full_pel=0/f_code=7，真实值在 picture_coding_extension。
 */
void MP2VRtpEncoder::parsePictureInfo(const uint8_t *data, size_t size) {
    _temporal_ref = 0;
    _picture_type = 0;
    _fbv = 0;
    _bfc = 0;
    _ffv = 0;
    _ffc = 0;
    _has_seq_header = hasSequenceHeader(data, size);

    // 查找 picture start code: 00 00 01 00
    for (size_t i = 0; i + 5 < size; ++i) {
        if (data[i] == 0x00 && data[i + 1] == 0x00 && data[i + 2] == 0x01 && data[i + 3] == 0x00) {
            // temporal_reference: 10 bits, picture_coding_type: 3 bits
            _temporal_ref = (data[i + 4] << 2) | ((data[i + 5] >> 6) & 0x03);
            _picture_type = (data[i + 5] >> 3) & 0x07;

            // 解析 motion vector codes (vbv_delay 之后)
            // picture header: temporal_reference(10) + picture_coding_type(3) + vbv_delay(16)
            // 按上面的位布局：full_pel_forward_vector 位于 bit29，即 data[i+7] 的 (>>2)&1，
            // forward_f_code 跨 data[i+7] 低 2 位与 data[i+8] 最高位；backward 两个字段在 data[i+8] 的 bit6~3
            if (i + 7 < size) {
                uint8_t extra_byte = data[i + 7];
                if (_picture_type == 2 /* P */ || _picture_type == 3 /* B */) {
                    // full_pel_forward_vector(1) + forward_f_code(3)
                    _ffv = (extra_byte >> 2) & 0x01;
                    _ffc = ((extra_byte & 0x03) << 1);
                    if (i + 8 < size) {
                        _ffc |= (data[i + 8] >> 7) & 0x01;
                    }
                }
                if (_picture_type == 3 /* B */) {
                    // full_pel_backward_vector(1) + backward_f_code(3) 紧跟在 forward 之后
                    if (i + 8 < size) {
                        _fbv = (data[i + 8] >> 6) & 0x01;
                        _bfc = (data[i + 8] >> 3) & 0x07;
                    }
                }
            }
            return;
        }
    }
}

void MP2VRtpEncoder::buildMpvHeader(uint8_t *buf, const uint8_t *data, size_t size,
                                     bool is_begin_of_slice, bool is_end_of_slice) {
    // RFC 2250 Section 3.4
    // Byte 0: MBZ(5) + T(1) + TR high 2 bits
    // T = 0 (不发送 MPEG-2 扩展头)
    // data/size 参数当前未使用：头字段都来自 parsePictureInfo 缓存的整帧信息
    buf[0] = (_temporal_ref >> 8) & 0x03;

    // Byte 1: TR low 8 bits
    buf[1] = _temporal_ref & 0xFF;

    // Byte 2: AN(1) + N(1) + S(1) + B(1) + E(1) + P(3)
    uint8_t byte2 = 0;
    // AN = 0, N = 0
    if (_has_seq_header) {
        byte2 |= 0x20; // S bit
    }
    if (is_begin_of_slice) {
        byte2 |= 0x10; // B bit
    }
    if (is_end_of_slice) {
        byte2 |= 0x08; // E bit
    }
    byte2 |= (_picture_type & 0x07);
    buf[2] = byte2;

    // Byte 3: FBV(1) + BFC(3) + FFV(1) + FFC(3)
    buf[3] = ((_fbv & 0x01) << 7) | ((_bfc & 0x07) << 4) | ((_ffv & 0x01) << 3) | (_ffc & 0x07);
}

/**
 * 编码入口：一帧 -> N 个 RTP 包。
 *   - 首片置 B 位（负载以 header/slice 开头），末片置 E 位与 RTP marker；中间片 B=E=0（slice 被拆开）；
 *   - 所有分片共用帧的 pts 作为 RTP 时间戳（makeRtp 内部换算成 90kHz）；
 *   - 关键帧的首片以 key_pos=true 送入 RtpCodec，供 RTP 环形缓存标记 GOP 起点（秒开用）。
 */
bool MP2VRtpEncoder::inputFrame(const Frame::Ptr &frame) {
    auto ptr = (const uint8_t *)frame->data() + frame->prefixSize();
    auto size = frame->size() - frame->prefixSize();
    if (size == 0) {
        return false;
    }

    // 解析帧信息（picture type, temporal reference 等）
    parsePictureInfo(ptr, size);

    bool is_key = frame->keyFrame();
    auto max_payload = getRtpInfo().getMaxSize() - kMP2VHeaderSize;
    size_t offset = 0;

    while (offset < size) {
        bool is_first = (offset == 0);
        size_t payload_size;
        bool is_last;

        if (size - offset <= max_payload) {
            payload_size = size - offset;
            is_last = true;
        } else {
            payload_size = max_payload;
            is_last = false;
        }

        // 构建 MPEG Video-specific header
        uint8_t mpv_header[kMP2VHeaderSize];
        buildMpvHeader(mpv_header, ptr + offset, payload_size, is_first, is_last);

        // 创建 RTP 包：MPEG header + ES data
        auto rtp = getRtpInfo().makeRtp(TrackVideo, nullptr, kMP2VHeaderSize + payload_size, is_last, frame->pts());
        auto rtp_payload = rtp->getPayload();

        // 写入 MPEG Video-specific header
        memcpy(rtp_payload, mpv_header, kMP2VHeaderSize);
        // 写入 ES 数据
        memcpy(rtp_payload + kMP2VHeaderSize, ptr + offset, payload_size);

        // 输入到 RTP 环形缓存
        RtpCodec::inputRtp(rtp, is_key && is_first);

        offset += payload_size;
    }

    return true;
}

} // namespace mediakit
