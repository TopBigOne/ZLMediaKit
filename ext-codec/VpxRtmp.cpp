/*
 * Copyright (c) 2016-present The ZLMediaKit project authors. All Rights Reserved.
 *
 * This file is part of ZLMediaKit(https://github.com/ZLMediaKit/ZLMediaKit).
 *
 * Use of this source code is governed by MIT-like license that can be found in the
 * LICENSE file in the root of the source tree. All contributing project authors
 * may be found in the AUTHORS file in the root of the source tree.
 */

#include "VpxRtmp.h"
#include "Rtmp/utils.h"
#include "Common/config.h"
#include "Extension/Factory.h"
using namespace std;
using namespace toolkit;

namespace mediakit {

/**
 * 解析一个 RTMP 视频包。
 * 首包(或尚未识别出编码时)先探测格式；enhanced 流此后每个包都重新解析头部，
 * 以获取逐包变化的 PacketType/FrameType，并校验 FourCC 与 Track 编码一致。
 */
void VpxRtmpDecoder::inputRtmp(const RtmpPacket::Ptr &pkt) {
    if (_info.codec == CodecInvalid) {
        // First, determine if it is an enhanced rtmp
        parseVideoRtmpPacket((uint8_t *)pkt->data(), pkt->size(), &_info);
    }

    if (_info.is_enhanced) {
        // Enhanced rtmp
        parseVideoRtmpPacket((uint8_t *)pkt->data(), pkt->size(), &_info);
        if (!_info.is_enhanced || _info.codec != getTrack()->getCodecId()) {
            throw std::invalid_argument("Invalid enhanced-rtmp packet!");
        }

        // 跳过 1 字节标志 + 4 字节 FourCC
        auto data = (uint8_t *)pkt->data() + RtmpPacketInfo::kEnhancedRtmpHeaderSize;
        auto size = pkt->size() - RtmpPacketInfo::kEnhancedRtmpHeaderSize;
        switch (_info.video.pkt_type) {
            case RtmpPacketType::PacketTypeSequenceStart: {
                // 序列头：VP8/VP9 为 vpcC，AV1 为 av1C
                getTrack()->setExtraData(data, size);
                break;
            }

            case RtmpPacketType::PacketTypeCodedFramesX:
            case RtmpPacketType::PacketTypeCodedFrames: {
                // Enhanced AV1/VP8/VP9 carry coded data immediately after FourCC.
                // Only AVC/HEVC/VVC CodedFrames have an SI24 composition offset.
                // Older ZLM CodedFrames with an SI24 prefix are intentionally
                // unsupported: the wire format cannot identify that legacy layout.
                // 无 CTS，pts=dts=RTMP 时间戳
                outputFrame((char*)data, size, pkt->time_stamp, pkt->time_stamp);
                break;
            }
            default: 
                WarnL << "Unknown pkt_type: " << (int)_info.video.pkt_type; 
                break;
        }
    } else {
        // 经典格式：flags(1) + PacketType(1) + CTS(3) 共 5 字节头
        CHECK_RET(pkt->size() > 5);
        uint8_t *cts_ptr = (uint8_t *)(pkt->buffer.data() + 2);
        // SI24 符号扩展为 int32：加 0xff800000 再异或，等价于把 bit23 作为符号位扩展到高 8 位
        int32_t cts = (load_be24(cts_ptr) + 0xff800000) ^ 0xff800000;
        // 国内扩展 Vpx rtmp：CodecID AV1=13 / VP8=14 / VP9=15
        // 关键帧且 PacketType=0(AVC 风格 config header，与 makeConfigPacket 对应)即配置包，
        // 判断逻辑在 RtmpPacket::isConfigFrame()，RtmpMediaSourceImp 缓存配置包也用它，两边保持一致
        if (pkt->isConfigFrame()) {
            getTrack()->setExtraData((uint8_t *)pkt->data() + 5, pkt->size() - 5);
        } else {
            outputFrame(pkt->data() + 5, pkt->size() - 5, pkt->time_stamp, pkt->time_stamp + cts);
        }
    }
}

// 通过 Factory 按 Track 编码类型构造零拷贝帧(VP8/VP9/AV1 各自的 FrameNoCacheAble)
void VpxRtmpDecoder::outputFrame(const char *data, size_t size, uint32_t dts, uint32_t pts) {
    RtmpCodec::inputFrame(Factory::getFrameFromPtr(getTrack()->getCodecId(), data, size, dts, pts));
}

////////////////////////////////////////////////////////////////////////
VpxRtmpEncoder::VpxRtmpEncoder(const Track::Ptr &track) : RtmpCodec(track) {
    GET_CONFIG(bool, enhanced, Rtmp::kEnhanced)
    _enhanced = enhanced;
}

/**
 * 帧 → RTMP 包。两种格式头部都是 5 字节：
 *  - enhanced：IsExHeader=1 | FrameType | PacketType=CodedFrames，+ FourCC；时间戳用 pts(没有 CTS 字段可表达 pts-dts)
 *  - 经典：flags(FrameType<<4 | 私有 CodecID) + PacketType=1(帧) + CTS(pts-dts)；时间戳用 dts
 */
bool VpxRtmpEncoder::inputFrame(const Frame::Ptr &frame) {
    auto packet = RtmpPacket::create();
    auto payload = frame->data() + frame->prefixSize();
    auto payload_size = frame->size() - frame->prefixSize();
    // 一次性按"头部 + 载荷"的实际长度分配，全程一次分配、一次 memcpy。
    auto header_size = _enhanced ? (size_t)RtmpPacketInfo::kEnhancedRtmpHeaderSize : (size_t)5;
    packet->buffer.resize(header_size + payload_size);
    auto buff = packet->data();
    if (_enhanced) {
        // RtmpVideoHeaderEnhanced 是 pack(1) 的位域结构，正好 5 字节
        auto header = (RtmpVideoHeaderEnhanced *)buff;
        header->enhanced = 1;
        header->frame_type = frame->keyFrame() ? (int)RtmpFrameType::key_frame : (int)RtmpFrameType::inter_frame;
        // FourCC 按大端写入，如 'v''p''0''9'
        header->fourcc = htonl(getCodecFourCC(frame->getCodecId()));
        // Enhanced AV1/VP8/VP9 have no composition offset, so always use CodedFrames.
        header->pkt_type = (uint8_t)RtmpPacketType::PacketTypeCodedFrames;
    } else {
        // flags
        uint8_t flags = getCodecFlags(frame->getCodecId());
        flags |= (uint8_t)(frame->keyFrame() ? RtmpFrameType::key_frame : RtmpFrameType::inter_frame) << 4;

        buff[0] = flags;
        buff[1] = (uint8_t)RtmpH264PacketType::h264_nalu;
        // Preserve the low 24 bits of the signed composition offset, including
        // negative offsets, without narrowing an unsigned difference to int32_t.
        auto cts = static_cast<uint32_t>(frame->pts() - frame->dts());
        set_be24(&buff[2], cts);
    }
    memcpy(buff + header_size, payload, payload_size);

    packet->time_stamp = _enhanced ? frame->pts() : frame->dts();
    packet->body_size = packet->buffer.size();
    packet->chunk_id = CHUNK_VIDEO;
    packet->stream_index = STREAM_MEDIA;
    packet->type_id = MSG_VIDEO;
    // Output rtmp packet
    RtmpCodec::inputRtmp(packet);
    return true;
}

/**
 * 生成序列头包：enhanced 用 PacketTypeSequenceStart，经典格式用 AVC 风格 config header(PacketType=0)；
 * 负载为 Track 的 extra data(vpcC / av1C)。Track 尚未拿到配置(如 AV1 未收到 Sequence Header)时不发送。
 */
void VpxRtmpEncoder::makeConfigPacket() {
    auto extra_data = getTrack()->getExtraData();
    if (!extra_data || !extra_data->size())
        return;
    auto pkt = RtmpPacket::create();
    pkt->body_size = 5 + extra_data->size();
    pkt->buffer.resize(pkt->body_size);
    auto buff = pkt->buffer.data();
    if (_enhanced) {
        auto header = (RtmpVideoHeaderEnhanced *)buff;
        header->enhanced = 1;
        header->pkt_type = (int)RtmpPacketType::PacketTypeSequenceStart;
        header->frame_type = (int)RtmpFrameType::key_frame;
        header->fourcc = htonl(getCodecFourCC(getTrack()->getCodecId()));
    } else {
        uint8_t flags = getCodecFlags(getTrack()->getCodecId());
        flags |= ((uint8_t)RtmpFrameType::key_frame << 4);
        buff[0] = flags;
        buff[1] = (uint8_t)RtmpH264PacketType::h264_config_header;
        // cts
        memset(buff + 2, 0, 3);
    }
    memcpy(buff+5, extra_data->data(), extra_data->size());
    pkt->chunk_id = CHUNK_VIDEO;
    pkt->stream_index = STREAM_MEDIA;
    pkt->time_stamp = 0;
    pkt->type_id = MSG_VIDEO;
    RtmpCodec::inputRtmp(pkt);
}

} // namespace mediakit
