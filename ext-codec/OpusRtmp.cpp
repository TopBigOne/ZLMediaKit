/*
 * Copyright (c) 2016-present The ZLMediaKit project authors. All Rights Reserved.
 *
 * This file is part of ZLMediaKit(https://github.com/ZLMediaKit/ZLMediaKit).
 *
 * Use of this source code is governed by MIT-like license that can be found in the
 * LICENSE file in the root of the source tree. All contributing project authors
 * may be found in the AUTHORS file in the root of the source tree.
 */

#include "OpusRtmp.h"
#include "Rtmp/utils.h"
#include "Common/config.h"
#include "Extension/Factory.h"

using namespace std;
using namespace toolkit;

namespace mediakit {

/*
 * 根据首字节高 4bit 分三路：
 *   ExHeader(9)  -> 跳过 4 字节 FourCC；SequenceStart 为 OpusHead，否则为 Opus 包
 *   AAC(10)      -> 兼容“套 AAC 壳”的推流：再跳 1 字节 AACPacketType，config 当作 extradata
 *   其它(如 13)  -> 去掉 1 字节头即为 Opus 包
 * 数据来自远端推流，每剥一层头之前都校验剩余长度，长度不足（含剥完后为空）的包直接丢弃。
 */
void OpusRtmpDecoder::inputRtmp(const RtmpPacket::Ptr &pkt) {
    auto data = pkt->data();
    int size = pkt->size();
    if (size < 1) {
        return;
    }
    auto flags = (uint8_t)data[0];
    auto codec = (RtmpAudioCodec)(flags >> 4);
    auto type = flags & 0x0F;   // enhanced 模式下是 AudioPacketType；传统模式下是 rate/size/type 位
    data++; size--;
    if (codec == RtmpAudioCodec::ex_header) {
        // @todo parse enhance audio header and check fourcc
        if (size <= 4) {
            WarnL << "Invalid enhanced rtmp opus packet, size: " << pkt->size();
            return;
        }
        data += 4;   // FourCC，当前不校验是否真的是 'Opus'
        size -= 4;
        // AudioPacketType 与视频 PacketType 的 0/1 取值相同，所以借用 RtmpPacketType 枚举；
        // MultichannelConfig(4)/Multitrack(5) 等其它类型会被误当作音频帧
        if (type == (uint8_t)RtmpPacketType::PacketTypeSequenceStart) {
            getTrack()->setExtraData((uint8_t *)data, size);
        } else {
            outputFrame(data, size, pkt->time_stamp, pkt->time_stamp);
        }
    } else {
        if (codec == RtmpAudioCodec::aac) {
            if (size <= 1) {
                return;
            }
            uint8_t pkt_type = *data;
            data++; size--;
            if (pkt_type == (uint8_t)RtmpAACPacketType::aac_config_header) {
                getTrack()->setExtraData((uint8_t *)data, size);
                return;
            }
        }
        if (size <= 0) {
            return;
        }
        outputFrame(data, size, pkt->time_stamp, pkt->time_stamp);
    }
}

// 通过 Factory 按 track 的 codec 构造帧（引用 pkt 内存、不拷贝）
void OpusRtmpDecoder::outputFrame(const char *data, size_t size, uint32_t dts, uint32_t pts) {
    RtmpCodec::inputFrame(Factory::getFrameFromPtr(getTrack()->getCodecId(), data, size, dts, pts));
}

////////////////////////////////////////////////////////////////////////
OpusRtmpEncoder::OpusRtmpEncoder(const Track::Ptr &track) : RtmpCodec(track) {
    GET_CONFIG(bool, enhanced, Rtmp::kEnhanced)
    _enhanced = enhanced;
}

/*
 * Opus 包 -> RTMP 音频消息：
 *   enhanced：[ExHeader|CodedFrames] + 'Opus' + payload（FourCC 按大端写入，所以要 htonl）
 *   传统    ：getAudioRtmpFlags 得到的 1 字节头（Opus 映射为 13，rate/size/type 固定 44k/16bit/stereo）+ payload
 * 代码里的 CodecAAC 分支是通用模板遗留，OpusRtmpEncoder 只会被 Opus 插件创建，实际不会进入。
 */
bool OpusRtmpEncoder::inputFrame(const Frame::Ptr &frame) {
    auto packet = RtmpPacket::create();
    if (_enhanced) {
        uint8_t flags = ((uint8_t)RtmpAudioCodec::ex_header << 4) | (uint8_t)RtmpPacketType::PacketTypeCodedFrames;
        packet->buffer.push_back(flags);
        uint32_t fourcc = htonl(getCodecFourCC(getTrack()->getCodecId()));
        packet->buffer.append(reinterpret_cast<char *>(&fourcc), 4);
    } else {
        uint8_t flags = getAudioRtmpFlags(getTrack());
        packet->buffer.push_back(flags);
        if (getTrack()->getCodecId() == CodecAAC) {
            packet->buffer.push_back((uint8_t)RtmpAACPacketType::aac_raw);
        }
    }
    packet->buffer.append(frame->data(), frame->size());
    packet->body_size = packet->buffer.size();
    packet->time_stamp = frame->dts();
    packet->chunk_id = CHUNK_AUDIO;
    packet->stream_index = STREAM_MEDIA;
    packet->type_id = MSG_AUDIO;
    // Output rtmp packet
    RtmpCodec::inputRtmp(packet);
    return true;
}

/*
 * 只有 enhanced 模式才发送 SequenceStart（内容为 OpusHead）；
 * 传统国内扩展没有 config 包的约定，非 AAC 时直接 return 不发送。
 */
void OpusRtmpEncoder::makeConfigPacket() {
    auto extra_data = getTrack()->getExtraData();
    if (!extra_data || !extra_data->size())
        return;
    auto packet = RtmpPacket::create();
    if (_enhanced) {
        uint8_t flags = ((uint8_t)RtmpAudioCodec::ex_header << 4) | (uint8_t)RtmpPacketType::PacketTypeSequenceStart;
        packet->buffer.push_back(flags);
        uint32_t fourcc = htonl(getCodecFourCC(getTrack()->getCodecId()));
        packet->buffer.append(reinterpret_cast<char *>(&fourcc), 4);
    } else {
        uint8_t flags = getAudioRtmpFlags(getTrack());
        packet->buffer.push_back(flags);
        if (getTrack()->getCodecId() == CodecAAC) {
            packet->buffer.push_back((uint8_t)RtmpAACPacketType::aac_config_header);
        }
        else{
            return ;
        }
    }
    packet->buffer.append(extra_data->data(), extra_data->size());
    packet->body_size = packet->buffer.size();
    packet->chunk_id = CHUNK_AUDIO;
    packet->stream_index = STREAM_MEDIA;
    packet->time_stamp = 0;
    packet->type_id = MSG_AUDIO;
    RtmpCodec::inputRtmp(packet);
}

} // namespace mediakit
