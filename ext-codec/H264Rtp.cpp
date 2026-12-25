/*
 * Copyright (c) 2016-present The ZLMediaKit project authors. All Rights Reserved.
 *
 * This file is part of ZLMediaKit(https://github.com/ZLMediaKit/ZLMediaKit).
 *
 * Use of this source code is governed by MIT-like license that can be found in the
 * LICENSE file in the root of the source tree. All contributing project authors
 * may be found in the AUTHORS file in the root of the source tree.
 */

#include "H264Rtp.h"
#include "Common/config.h"

namespace mediakit{

#pragma pack(push, 1)

/*
 * FU-A 结构（RFC 6184 5.8）：
 *   FU indicator (1B)        FU header (1B)
 *   +-+-+-+-+-+-+-+-+        +-+-+-+-+-+-+-+-+
 *   |F|NRI| Type=28 |        |S|E|R|  Type   |   + 原 NALU 去掉 header 后的分片数据
 *   +-+-+-+-+-+-+-+-+        +-+-+-+-+-+-+-+-+
 * FU indicator 的 F/NRI 取自原 NALU header；FU header 中 S=首分片，E=末分片，Type=原 NALU 类型。
 * 解码时原 NALU header = (FU indicator & 0xE0) | (FU header & 0x1F)。
 * FuFlags 用位域映射 FU header，位域在内存中的排列依赖字节序，所以按大小端分别声明。
 */
class FuFlags {
public:
#if __BYTE_ORDER == __BIG_ENDIAN
    unsigned start_bit: 1;
    unsigned end_bit: 1;
    unsigned reserved: 1;
    unsigned nal_type: 5;
#else
    unsigned nal_type: 5;
    unsigned reserved: 1;
    unsigned end_bit: 1;
    unsigned start_bit: 1;
#endif
};

#pragma pack(pop)

H264RtpDecoder::H264RtpDecoder() {
    _frame = obtainFrame();
}

H264Frame::Ptr H264RtpDecoder::obtainFrame() {
    auto frame = FrameImp::create<H264Frame>();
    frame->_prefix_size = 4;
    return frame;
}

/*
 * 返回值含义：本 rtp 包是否是 GOP 的起始位置（RtspMediaSource 据此清空/重建 GOP 缓存）。
 * decodeRtp 对 SPS/PPS/IDR 相关的包返回 true，连续多个这样的包（SPS、PPS、IDR 的若干 FU 分片）只在第一个返回 true，
 * 这样 GOP 缓存从 SPS 开始，而不会被 PPS/IDR 再次切断。
 */
bool H264RtpDecoder::inputRtp(const RtpPacket::Ptr &rtp, bool key_pos) {
    auto seq = rtp->getSeq();
    auto last_is_gop = _is_gop;
    _is_gop = decodeRtp(rtp);
    // seq 不连续说明丢包（uint16 回绕已由强转处理），进入丢 GOP 状态；_last_seq==0 视为首包不检查
    // 注意这里在 decodeRtp 之后才检查，所以造成丢包的那个包本身已经被解码输出（mergeFu 内部会自行检查分片连续性）
    if (!_gop_dropped && seq != (uint16_t)(_last_seq + 1) && _last_seq) {
        _gop_dropped = true;
        WarnL << "start drop h264 gop, last seq:" << _last_seq << ", rtp:\r\n" << rtp->dumpString();
    }
    _last_seq = seq;
    // 确保有sps rtp的时候，gop从sps开始；否则从关键帧开始  [AUTO-TRANSLATED:115ae07c]
    // cpp
// Ensure that when there is sps rtp, the gop starts from sps; otherwise, it starts from the key frame
    return _is_gop && !last_is_gop;
}

/*
RTF3984 5.2节  Common Structure of the RTP Payload Format
Table 1.  Summary of NAL unit types and their payload structures

   Type   Packet    Type name                        Section
   ---------------------------------------------------------
   0      undefined                                    -
   1-23   NAL unit  Single NAL unit packet per H.264   5.6
   24     STAP-A    Single-time aggregation packet     5.7.1
   25     STAP-B    Single-time aggregation packet     5.7.1
   26     MTAP16    Multi-time aggregation packet      5.7.2
   27     MTAP24    Multi-time aggregation packet      5.7.2
   28     FU-A      Fragmentation unit                 5.8
   29     FU-B      Fragmentation unit                 5.8
   30-31  undefined                                    -
 /*
 RTF3984 Section 5.2  Common Structure of the RTP Payload Format
 Table 1.  Summary of NAL unit types and their payload structures
 
 Type   Packet    Type name                        Section
 ---------------------------------------------------------
 0      undefined                                    -
 1-23   NAL unit  Single NAL unit packet per H.264   5.6
 24     STAP-A    Single-time aggregation packet     5.7.1
 25     STAP-B    Single-time aggregation packet     5.7.1
 26     MTAP16    Multi-time aggregation packet      5.7.2
 27     MTAP24    Multi-time aggregation packet      5.7.2
 28     FU-A      Fragmentation unit                 5.8
 29     FU-B      Fragmentation unit                 5.8
 30-31  undefined                                    -
 
 * [AUTO-TRANSLATED:57545317]
*/

// 单 NALU 包：RTP payload 就是完整的 NALU（含 header），前面补上 4 字节起始码即可输出
// 返回是否为关键帧或配置帧，用于上层判断 GOP 起点
bool H264RtpDecoder::singleFrame(const RtpPacket::Ptr &rtp, const uint8_t *ptr, ssize_t size, uint64_t stamp){
    _frame->_buffer.assign("\x00\x00\x00\x01", 4);
    _frame->_buffer.append((char *) ptr, size);
    _frame->_pts = stamp;
    auto key = _frame->keyFrame() || _frame->configFrame();
    outputFrame(rtp, _frame);
    return key;
}

/*
 * STAP-A（RFC 6184 5.7.1）：一个 RTP 包里聚合多个同一时间戳的 NALU（常见为 SPS+PPS，或 WebRTC 中的小帧）：
 *   [STAP-A NAL HDR(1B, type=24)] [NALU1 size(2B, 大端)] [NALU1] [NALU2 size(2B)] [NALU2] ...
 * 调用方已跳过首字节，这里 ptr 指向第一个 size 字段。所有子 NALU 共享 RTP 时间戳。
 */
bool H264RtpDecoder::unpackStapA(const RtpPacket::Ptr &rtp, const uint8_t *ptr, ssize_t size, uint64_t stamp) {
    // STAP-A 单一时间的组合包  [AUTO-TRANSLATED:cfa62307]
    // STAP-A single-time aggregation packet
    auto have_key_frame = false;
    auto end = ptr + size;
    while (ptr + 2 < end) {
        uint16_t len = (ptr[0] << 8) | ptr[1];
        // 需将随后的 2 字节 NALU size 字段计入边界，否则 ptr += 2 后读取 len 字节可越界最多 2 字节
        if (!len || ptr + 2 + len > end) {
            WarnL << "invalid rtp data size:" << len << ",rtp:\r\n" << rtp->dumpString();
            _gop_dropped = true;
            break;
        }
        ptr += 2;
        if (singleFrame(rtp, ptr, len, stamp)) {
            have_key_frame = true;
        }
        ptr += len;
    }
    return have_key_frame;
}

/*
 * FU-A 重组（结构见文件顶部 FuFlags 注释）：
 *   S=1：重建原 NALU header，开始新帧；
 *   中间包：seq 必须与上一包连续，否则整帧作废并等待下一个 S=1；
 *   E=1：帧完整，输出。
 * 注意这里用 _last_seq 判断连续性，_last_seq 在 inputRtp 中于 decodeRtp 之后才更新，因此此时仍是上一个包的 seq。
 * 返回值：仅首分片可能返回 true（该 NALU 是关键帧/配置帧），使 GOP 起点落在首分片上。
 */
bool H264RtpDecoder::mergeFu(const RtpPacket::Ptr &rtp, const uint8_t *ptr, ssize_t size, uint64_t stamp, uint16_t seq){
    if (size < 2) {
        WarnL << "FU-A payload too small: " << size << ", rtp:\r\n" << rtp->dumpString();
        _gop_dropped = true;
        return false;
    }
    // FU indicator 的高 3 位（F + NRI），与 FU header 的 Type 拼成原 NALU header
    auto nal_suffix = *ptr & (~0x1F);
    FuFlags *fu = (FuFlags *) (ptr + 1);
    if (fu->start_bit) {
        // 该帧的第一个rtp包  [AUTO-TRANSLATED:a9581a23]
        // The first rtp packet of this frame
        _frame->_buffer.assign("\x00\x00\x00\x01", 4);
        _frame->_buffer.push_back(nal_suffix | fu->nal_type);
        _frame->_pts = stamp;
        _fu_dropped = false;
    }

    if (_fu_dropped) {
        // 该帧不完整  [AUTO-TRANSLATED:6bd7eca7]
        // This frame is incomplete
        return false;
    }

    if (!fu->start_bit && seq != (uint16_t) (_last_seq + 1)) {
        // 中间的或末尾的rtp包，其seq必须连续，否则说明rtp丢包，那么该帧不完整，必须得丢弃  [AUTO-TRANSLATED:6953b332]
        // The middle or end rtp packet, its seq must be continuous, otherwise it indicates that the rtp packet is lost, then the frame is incomplete and must be discarded
        _fu_dropped = true;
        _frame->_buffer.clear();
        return false;
    }

    // 后面追加数据  [AUTO-TRANSLATED:248516e9]
    // Append data
    // 跳过 FU indicator + FU header 两个字节
    _frame->_buffer.append((char *) ptr + 2, size - 2);

    if (!fu->end_bit) {
        // 非末尾包  [AUTO-TRANSLATED:2e43ac3c]
        // Not the end packet
        return fu->start_bit ? (_frame->keyFrame() || _frame->configFrame()) : false;
    }

    // 确保下一次fu必须收到第一个包  [AUTO-TRANSLATED:491d81ec]
    // Ensure that the next fu must receive the first packet
    _fu_dropped = true;
    // 该帧最后一个rtp包,输出frame  [AUTO-TRANSLATED:a648aaa5]
    // The last rtp packet of this frame, output frame
    outputFrame(rtp, _frame);
    return false;
}

bool H264RtpDecoder::decodeRtp(const RtpPacket::Ptr &rtp) {
    auto payload_size = rtp->getPayloadSize();
    if (payload_size <= 0) {
        // 无实际负载  [AUTO-TRANSLATED:305af48f]
        // No actual payload
        return false;
    }
    auto frame = rtp->getPayload();
    // 毫秒 pts：getStampMS() 默认返回 ntp_stamp（RTCP SR 同步后的 NTP 时间或由 90kHz RTP 时间戳换算的时间，由接收端填充）
    auto stamp = rtp->getStampMS();
    auto seq = rtp->getSeq();
    // payload 首字节低 5 位：1~23 是普通 NALU 类型，24~29 是 RTP 打包类型
    int nal = H264_TYPE(frame[0]);

    switch (nal) {
        case 24:
            // 24 STAP-A Single-time aggregation packet 5.7.1
            return unpackStapA(rtp, frame + 1, payload_size - 1, stamp);

        case 28:
            // 28 FU-A Fragmentation unit
            if (payload_size < 2) {
                WarnL << "FU-A payload too small: " << payload_size << ", rtp:\r\n" << rtp->dumpString();
                _gop_dropped = true;
                return false;
            }
            return mergeFu(rtp, frame, payload_size, stamp, seq);

        default: {
            if (nal < 24) {
                //Single NAL Unit Packets
                return singleFrame(rtp, frame, payload_size, stamp);
            }
            _gop_dropped = true;
            WarnL << "不支持该类型的264 RTP包, nal type:" << nal << ", rtp:\r\n" << rtp->dumpString();
            return false;
        }
    }
}

/*
 * 输出一个完整 NALU：
 *   1. 生成 dts：SEI/AUD 不参与排序，直接 dts=pts；其他帧交给 DtsGenerator 根据 pts 规律推算（有 B 帧时 pts 非单调）；
 *   2. 丢 GOP 状态下遇到关键帧则恢复；丢弃期间仍放行 SPS/PPS，保证 Track 能及时拿到最新配置；
 *   3. 换一个新的 _frame 供下次组帧，已输出的帧交由下游持有。
 */
void H264RtpDecoder::outputFrame(const RtpPacket::Ptr &rtp, const H264Frame::Ptr &frame) {
    if (frame->dropAble()) {
        // 不参与dts生成  [AUTO-TRANSLATED:dff3b747]
        // Not involved in dts generation
        frame->_dts = frame->_pts;
    } else {
        // rtsp没有dts，那么根据pts排序算法生成dts  [AUTO-TRANSLATED:f37c17f3]
        // Rtsp does not have dts, so dts is generated according to the pts sorting algorithm
        _dts_generator.getDts(frame->_pts, frame->_dts);
    }

    if (frame->keyFrame() && _gop_dropped) {
        _gop_dropped = false;
        InfoL << "new gop received, rtp:\r\n" << rtp->dumpString();
    }
    if (!_gop_dropped || frame->configFrame()) {
        RtpCodec::inputFrame(frame);
    }
    _frame = obtainFrame();
}

////////////////////////////////////////////////////////////////////////

void H264RtpEncoder::insertConfigFrame(uint64_t pts){
    if (!_sps || !_pps) {
        return;
    }
    // gop缓存从sps开始，sps、pps后面还有时间戳相同的关键帧，所以mark bit为false  [AUTO-TRANSLATED:e8dcff77]
    // The gop cache starts from sps, sps, pps and then there are key frames with the same timestamp, so the mark bit is false
    packRtp(_sps->data() + _sps->prefixSize(), _sps->size() - _sps->prefixSize(), pts, false, true);
    packRtp(_pps->data() + _pps->prefixSize(), _pps->size() - _pps->prefixSize(), pts, false, false);
}

// 打包一个 NALU（不含起始码）。getMaxSize() 是单个 RTP payload 的最大字节数（由 MTU 配置推得）。
// len + 3：STAP-A 需要额外 1 字节 STAP-A header + 2 字节 NALU size；单 NALU 模式下这个阈值偏保守 3 字节，无害
// gop_pos：传给 RtpCodec::inputRtp，标识该包是否是 GOP 起点（只有 SPS 那个包为 true）
void H264RtpEncoder::packRtp(const char *ptr, size_t len, uint64_t pts, bool is_mark, bool gop_pos){
    if (len + 3 <= getRtpInfo().getMaxSize()) {
        // 采用STAP-A/Single NAL unit packet per H.264 模式  [AUTO-TRANSLATED:1a719984]
        // Use STAP-A/Single NAL unit packet per H.264 mode
        packRtpSmallFrame(ptr, len, pts, is_mark, gop_pos);
    } else {
        // STAP-A模式打包会大于MTU,所以采用FU-A模式  [AUTO-TRANSLATED:f3923abc]
        // STAP-A mode packaging will be larger than MTU, so FU-A mode is used
        packRtpFu(ptr, len, pts, is_mark, gop_pos);
    }
}

/*
 * FU-A 分片：原 NALU header（ptr[0]）不作为数据发送，而是拆进 FU indicator/FU header；
 * 剩余 len-1 字节按每包 packet_size(= maxSize - 2) 切分。
 * 只有最后一个分片的 marker 位才可能为 1（且需 is_mark 为 true，即该 NALU 是 AU 的最后一个）。
 */
void H264RtpEncoder::packRtpFu(const char *ptr, size_t len, uint64_t pts, bool is_mark, bool gop_pos){
    auto packet_size = getRtpInfo().getMaxSize() - 2;
    // len-1 <= packet_size 时一个 FU 包就能装下，FU-A 规定不能 S/E 同时置位，所以退回小包模式
    if (len <= packet_size + 1) {
        // 小于FU-A打包最小字节长度要求，采用STAP-A/Single NAL unit packet per H.264 模式  [AUTO-TRANSLATED:b83bb4d1]
        // Less than the minimum byte length requirement for FU-A packaging, use STAP-A/Single NAL unit packet per H.264 mode
        if (len + 3 <= getRtpInfo().getMaxSize()) {
            packRtpSmallFrame(ptr, len, pts, is_mark, gop_pos);
        } else {
            // STAP-A 包长 len+3 会超过 maxSize，而 len <= maxSize - 1，Single NALU 一定放得下（packetization-mode=1 也允许 1~23 类型的单 NALU 包）
            packRtpSingleNalu(ptr, len, pts, is_mark, gop_pos);
        }
        return;
    }

    // 末尾5bit为nalu type，固定为28(FU-A)  [AUTO-TRANSLATED:6293f1a9]
    // The last 5 bits are the nalu type, fixed to 28 (FU-A)
    auto fu_char_0 = (ptr[0] & (~0x1F)) | 28;
    auto fu_char_1 = H264_TYPE(ptr[0]);
    FuFlags *fu_flags = (FuFlags *) (&fu_char_1);
    fu_flags->start_bit = 1;

    // 从 1 开始：跳过原 NALU header
    size_t offset = 1;
    while (!fu_flags->end_bit) {
        // 剩余数据不超过一个分片时即为最后一片；首片因前面的长度判断不可能同时是末片
        if (!fu_flags->start_bit && len <= offset + packet_size) {
            //FU-A end
            packet_size = len - offset;
            fu_flags->end_bit = 1;
        }

        // 传入nullptr先不做payload的内存拷贝  [AUTO-TRANSLATED:1858cf77]
        // Pass in nullptr first, do not copy the payload memory
        auto rtp = getRtpInfo().makeRtp(TrackVideo, nullptr, packet_size + 2, fu_flags->end_bit && is_mark, pts);
        // rtp payload 负载部分  [AUTO-TRANSLATED:aecf73cc]
        // rtp payload load part
        uint8_t *payload = rtp->getPayload();
        // FU-A 第1个字节  [AUTO-TRANSLATED:b5558495]
        // FU-A first byte
        payload[0] = fu_char_0;
        // FU-A 第2个字节  [AUTO-TRANSLATED:6b4540bb]
        // FU-A second byte
        payload[1] = fu_char_1;
        // H264 数据  [AUTO-TRANSLATED:79204239]
        // H264 data
        memcpy(payload + 2, (uint8_t *) ptr + offset, packet_size);
        // 输入到rtp环形缓存  [AUTO-TRANSLATED:5208ef90]
        // Input to the rtp ring buffer
        RtpCodec::inputRtp(rtp, gop_pos);

        offset += packet_size;
        fu_flags->start_bit = 0;
    }
}

// 小于 MTU 的 NALU：按配置选择 STAP-A（packetization-mode=1）或 Single NALU（mode=0），与 SDP 中声明一致
void H264RtpEncoder::packRtpSmallFrame(const char *data, size_t len, uint64_t pts, bool is_mark, bool gop_pos) {
    GET_CONFIG(bool, h264_stap_a, Rtp::kH264StapA);
    if (h264_stap_a) {
        packRtpStapA(data, len, pts, is_mark, gop_pos);
    } else {
        packRtpSingleNalu(data, len, pts, is_mark, gop_pos);
    }
}

void H264RtpEncoder::packRtpStapA(const char *ptr, size_t len, uint64_t pts, bool is_mark, bool gop_pos){
    // 如果帧长度不超过mtu,为了兼容性 webrtc，采用STAP-A模式打包  [AUTO-TRANSLATED:a091199c]
    // If the frame length does not exceed mtu, for compatibility with webrtc, use STAP-A mode packaging
    auto rtp = getRtpInfo().makeRtp(TrackVideo, nullptr, len + 3, is_mark, pts);
    uint8_t *payload = rtp->getPayload();
    //STAP-A
    // STAP-A header：F/NRI 沿用该 NALU 的（RFC 要求取所聚合 NALU 中的最大 NRI，这里只聚合一个），type=24
    payload[0] = (ptr[0] & (~0x1F)) | 24;
    // 2 字节大端 NALU size，随后是完整 NALU
    // 注意 len 超过 65535 时会被截断，但只有 len+3 <= MTU 的小包才会走到这里
    payload[1] = (len >> 8) & 0xFF;
    payload[2] = len & 0xff;
    memcpy(payload + 3, (uint8_t *) ptr, len);

    RtpCodec::inputRtp(rtp, gop_pos);
}

void H264RtpEncoder::packRtpSingleNalu(const char *data, size_t len, uint64_t pts, bool is_mark, bool gop_pos) {
    // Single NAL unit packet per H.264 模式  [AUTO-TRANSLATED:9332a8e4]
    // Single NAL unit packet per H.264 mode
    RtpCodec::inputRtp(getRtpInfo().makeRtp(TrackVideo, data, len, is_mark, pts), gop_pos);
}

// 编码入口（上游：H264Track -> RtspMuxer）。每次输入一个 NALU（带起始码）。
bool H264RtpEncoder::inputFrame(const Frame::Ptr &frame) {
    auto ptr = frame->data() + frame->prefixSize();
    // SPS/PPS 只缓存不立即发送，由 insertConfigFrame 在每个关键帧前统一插入；getCacheAbleFrame 确保跨调用持有时内存有效
    switch (H264_TYPE(ptr[0])) {
        case H264Frame::NAL_SPS: {
            _sps = Frame::getCacheAbleFrame(frame);
            return true;
        }
        case H264Frame::NAL_PPS: {
            _pps = Frame::getCacheAbleFrame(frame);
            return true;
        }
        default: break;
    }

    // 低延迟模式：每个 NALU 立即发送且 marker=1，省去一帧缓存延迟；代价是多 slice 帧中途就置 marker，个别播放器会提前解码
    // 普通模式：缓存上一个 NALU，等当前 NALU 到来，若 pts 变了说明上一个是 AU 最后一个 NALU，marker=1
    GET_CONFIG(int,lowLatency,Rtp::kLowLatency);
    if (lowLatency) { // 低延迟模式
        if (_last_frame) {
            flush();
        }
        inputFrame_l(frame, true);
    } else {
        if (_last_frame) {
            // 如果时间戳发生了变化，那么markbit才置true  [AUTO-TRANSLATED:19b68429]
            // If the timestamp changes, then the markbit is set to true
            inputFrame_l(_last_frame, _last_frame->pts() != frame->pts());
        }
        _last_frame = Frame::getCacheAbleFrame(frame);
    }
    return true;
}

// 流结束或需要立即输出时调用：把缓存的最后一个 NALU 以 marker=1 发出
void H264RtpEncoder::flush() {
    if (_last_frame) {
        // 如果时间戳发生了变化，那么markbit才置true  [AUTO-TRANSLATED:6b1d0fe0]
        // If the timestamp changes, then the markbit is set to true
        inputFrame_l(_last_frame, true);
        _last_frame = nullptr;
    }
}

bool H264RtpEncoder::inputFrame_l(const Frame::Ptr &frame, bool is_mark){
    if (frame->keyFrame()) {
        // 保证每一个关键帧前都有SPS与PPS  [AUTO-TRANSLATED:9d1a9d5e]
        // Ensure that there are SPS and PPS before each key frame
        insertConfigFrame(frame->pts());
    }
    // 去掉起始码后打包；GOP 起点标记已由 insertConfigFrame 中的 SPS 包承担，所以这里 gop_pos 恒为 false
    // （没有 SPS/PPS 时关键帧也不会被标记为 GOP 起点）
    packRtp(frame->data() + frame->prefixSize(), frame->size() - frame->prefixSize(), frame->pts(), is_mark, false);
    return true;
}

}//namespace mediakit
