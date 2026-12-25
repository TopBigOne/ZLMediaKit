/*
 * Copyright (c) 2016-present The ZLMediaKit project authors. All Rights Reserved.
 *
 * This file is part of ZLMediaKit(https://github.com/ZLMediaKit/ZLMediaKit).
 *
 * Use of this source code is governed by MIT-like license that can be found in the
 * LICENSE file in the root of the source tree. All contributing project authors
 * may be found in the AUTHORS file in the root of the source tree.
 */

#include "Rtmp/utils.h"
#include "H264Rtmp.h"

using namespace std;
using namespace toolkit;

namespace mediakit {

// tag body 布局见 H264Rtmp.h 中 H264RtmpDecoder 的类注释
void H264RtmpDecoder::inputRtmp(const RtmpPacket::Ptr &pkt) {
    if (pkt->isConfigFrame()) {
        // AVC sequence header：跳过 5 字节 tag 头，余下是 AVCDecoderConfigurationRecord，直接交给 Track 解析 SPS/PPS
        CHECK_RET(pkt->size() > 5);
        if (pkt->size() >= 10) {
            // AVCDecoderConfigurationRecord 第 5 字节（tag body 第 10 字节）低 2 位为 lengthSizeMinusOne
            _nal_size_len = ((uint8_t)pkt->data()[9] & 0x03) + 1;
        }
        getTrack()->setExtraData((uint8_t *)pkt->data() + 5, pkt->size() - 5);
        return;
    }

    // 5 字节 tag 头 + 至少 _nal_size_len 字节 NALU 长度 + 1 字节数据
    CHECK_RET(pkt->size() > 5 + _nal_size_len);
    uint8_t *cts_ptr = (uint8_t *)(pkt->buffer.data() + 2);
    // 24 位有符号数符号扩展：先加 0xff800000 再异或 0xff800000，
    // 最高位(bit23)为 0 时结果不变，为 1 时高 8 位被置 1，得到负的 int32（B 帧前的帧可能出现负 cts）
    int32_t cts = (((cts_ptr[0] << 16) | (cts_ptr[1] << 8) | (cts_ptr[2])) + 0xff800000) ^ 0xff800000;
    auto pts = pkt->time_stamp + cts;
    splitFrame((uint8_t *)pkt->data() + 5, pkt->size() - 5, pkt->time_stamp, pts);
}

/*
 * 拆分 AVCC 格式：[NB 大端 NALU 长度][NALU][NB 长度][NALU]...，每个 NALU 单独输出，共享同一 dts/pts。
 * N 为 sequence header 中的 lengthSizeMinusOne + 1（_nal_size_len，默认 4）。
 * 长度为 0 的 NALU 跳过（避免输出只有起始码的空帧）；长度越界时直接丢弃该包剩余部分。
 */
void H264RtmpDecoder::splitFrame(const uint8_t *data, size_t size, uint32_t dts, uint32_t pts) {
    auto end = data + size;
    while (data + _nal_size_len < end) {
        uint32_t frame_len = 0;
        for (size_t i = 0; i < _nal_size_len; ++i) {
            frame_len = (frame_len << 8) | data[i];
        }
        data += _nal_size_len;
        if (frame_len > (size_t)(end - data)) {
            break;
        }
        if (frame_len) {
            outputFrame((const char *)data, frame_len, dts, pts);
        }
        data += frame_len;
    }
}

// 把 AVCC 的 NALU 转为 zl 内部统一的 Annex-B 格式（加 4 字节起始码），输出到 Track
void H264RtmpDecoder::outputFrame(const char *data, size_t len, uint32_t dts, uint32_t pts) {
    auto frame = FrameImp::create<H264Frame>();
    frame->_prefix_size = 4;
    frame->_dts = dts;
    frame->_pts = pts;
    frame->_buffer.assign("\x00\x00\x00\x01", 4); // 添加264头
    frame->_buffer.append(data, len);
    RtmpCodec::inputFrame(frame);
}

////////////////////////////////////////////////////////////////////////

// 传入 nullptr 让 FrameMerger 立即输出缓存中的最后一个 AU
void H264RtmpEncoder::flush() {
    inputFrame(nullptr);
}

/*
 * FrameMerger 缓存同一 AU 的 NALU，当遇到新 AU（dts 变化 / 新的首 slice / 配置帧）时，把之前缓存的 NALU
 * 以 [4B 长度 + NALU] 形式追加到 _rtmp_packet->buffer（第 5 字节之后），并回调输出；
 * 因此输出的总是“上一个 AU”，回调里的 dts/pts 也是上一个 AU 的。
 * 输出后 _rtmp_packet 置空，下次调用再新建一个，保证已交给下游的包不再被修改。
 * 注：SPS/PPS 也会作为普通 NALU 进入合帧，被打包进关键帧的 NALU 包里（in-band 参数集）。
 */
bool H264RtmpEncoder::inputFrame(const Frame::Ptr &frame) {
    if (!_rtmp_packet) {
        _rtmp_packet = RtmpPacket::create();
        // flags/not config/cts预占位  [AUTO-TRANSLATED:7effb692]
        // flags/not config/cts placeholder
        _rtmp_packet->buffer.resize(5);
    }

    return _merger.inputFrame(frame, [this](uint64_t dts, uint64_t pts, const Buffer::Ptr &, bool have_key_frame) {
            // flags
            _rtmp_packet->buffer[0] = (uint8_t)RtmpVideoCodec::h264 | ((uint8_t)(have_key_frame ? RtmpFrameType::key_frame : RtmpFrameType::inter_frame) << 4);
            _rtmp_packet->buffer[1] = (uint8_t)RtmpH264PacketType::h264_nalu;
            // cts = pts - dts，可能为负（理论上），set_be24 写入低 24 位即为补码表示
            int32_t cts = pts - dts;
            // cts
            set_be24(&_rtmp_packet->buffer[2], cts);
            _rtmp_packet->time_stamp = dts;
            _rtmp_packet->body_size = _rtmp_packet->buffer.size();
            _rtmp_packet->chunk_id = CHUNK_VIDEO;
            _rtmp_packet->stream_index = STREAM_MEDIA;
            _rtmp_packet->type_id = MSG_VIDEO;
            // 输出rtmp packet  [AUTO-TRANSLATED:d72e89a7]
            // Output rtmp packet
            RtmpCodec::inputRtmp(_rtmp_packet);
            _rtmp_packet = nullptr;
        }, &_rtmp_packet->buffer);
}

/*
 * 生成 AVC sequence header：tag 头(flags=关键帧|AVC, AVCPacketType=0, cts=0) + AVCDecoderConfigurationRecord。
 * 播放器必须先收到它才能初始化解码器；RtmpMediaSource 会单独保存该包，新播放者连接时先下发。
 * getExtraData 在参数集异常时可能返回 nullptr，此时 CHECK 抛异常。
 */
void H264RtmpEncoder::makeConfigPacket() {
    auto flags = (uint8_t)RtmpVideoCodec::h264;
    flags |= ((uint8_t)RtmpFrameType::key_frame << 4);
    auto pkt = RtmpPacket::create();
    // header
    pkt->buffer.push_back(flags);
    pkt->buffer.push_back((uint8_t)RtmpH264PacketType::h264_config_header);
    // cts
    pkt->buffer.append("\x0\x0\x0", 3);
    // AVCDecoderConfigurationRecord start
    auto extra_data = getTrack()->getExtraData();
    CHECK(extra_data);
    pkt->buffer.append(extra_data->data(), extra_data->size());

    pkt->body_size = pkt->buffer.size();
    pkt->chunk_id = CHUNK_VIDEO;
    pkt->stream_index = STREAM_MEDIA;
    pkt->time_stamp = 0;
    pkt->type_id = MSG_VIDEO;
    RtmpCodec::inputRtmp(pkt);
}

}//namespace mediakit
