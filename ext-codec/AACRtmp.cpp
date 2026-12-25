/*
 * Copyright (c) 2016-present The ZLMediaKit project authors. All Rights Reserved.
 *
 * This file is part of ZLMediaKit(https://github.com/ZLMediaKit/ZLMediaKit).
 *
 * Use of this source code is governed by MIT-like license that can be found in the
 * LICENSE file in the root of the source tree. All contributing project authors
 * may be found in the AUTHORS file in the root of the source tree.
 */

#include "AACRtmp.h"
#include "Rtmp/Rtmp.h"

using namespace std;
using namespace toolkit;

namespace mediakit {

/*
 * RTMP 音频包 -> AAC：
 *  - sequence header：跳过 2 字节 FLV 头，剩余为 ASC，写入 track（更新采样率/声道）；
 *  - raw：跳过 2 字节头得到裸 AAC，prefix=0、pts=dts=RTMP 时间戳；
 *    下游 AACTrack::inputFrame 发现没有 ADTS 头会用 ASC 补上。
 */
void AACRtmpDecoder::inputRtmp(const RtmpPacket::Ptr &pkt) {
    CHECK_RET(pkt->size() > 2);
    if (pkt->isConfigFrame()) {
        getTrack()->setExtraData((uint8_t *)pkt->data() + 2, pkt->size() - 2);
        return;
    }
    // 引用 pkt 内存、不拷贝；AACTrack 补 ADTS 头时会生成新的缓存帧
    RtmpCodec::inputFrame(std::make_shared<FrameFromPtr>(CodecAAC, pkt->buffer.data() + 2, pkt->buffer.size() - 2, pkt->time_stamp));
}

/////////////////////////////////////////////////////////////////////////////////////

// AAC 帧 -> RTMP raw 包：剥掉 ADTS 头（prefixSize），前置 2 字节 FLV 音频头
// 依赖 makeConfigPacket 已先被调用以设置 _audio_flv_flags（RtmpMuxer 在 addTrackCompleted 时统一生成 config 包）
bool AACRtmpEncoder::inputFrame(const Frame::Ptr &frame) {
    auto pkt = RtmpPacket::create();
    // header
    pkt->buffer.push_back(_audio_flv_flags);
    pkt->buffer.push_back((uint8_t)RtmpAACPacketType::aac_raw);
    // aac data
    pkt->buffer.append(frame->data() + frame->prefixSize(), frame->size() - frame->prefixSize());
    pkt->body_size = pkt->buffer.size();
    pkt->chunk_id = CHUNK_AUDIO;
    pkt->stream_index = STREAM_MEDIA;
    pkt->time_stamp = frame->dts();
    pkt->type_id = MSG_AUDIO;
    RtmpCodec::inputRtmp(pkt);
    return true;
}

// 生成 AAC sequence header（AACPacketType=0 + ASC），播放器必须先收到它才能初始化解码器；时间戳固定 0
void AACRtmpEncoder::makeConfigPacket() {
    _audio_flv_flags = getAudioRtmpFlags(getTrack());
    auto pkt = RtmpPacket::create();
    // header
    pkt->buffer.push_back(_audio_flv_flags);
    pkt->buffer.push_back((uint8_t)RtmpAACPacketType::aac_config_header);

    // aac config
    auto extra_data = getTrack()->getExtraData();
    CHECK(extra_data);
    pkt->buffer.append(extra_data->data(), extra_data->size());

    pkt->body_size = pkt->buffer.size();
    pkt->chunk_id = CHUNK_AUDIO;
    pkt->stream_index = STREAM_MEDIA;
    pkt->time_stamp = 0;
    pkt->type_id = MSG_AUDIO;
    RtmpCodec::inputRtmp(pkt);
}

}//namespace mediakit