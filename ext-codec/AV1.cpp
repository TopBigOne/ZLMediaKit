/*
 * Copyright (c) 2016-present The ZLMediaKit project authors. All Rights Reserved.
 *
 * This file is part of ZLMediaKit(https://github.com/ZLMediaKit/ZLMediaKit).
 *
 * Use of this source code is governed by MIT-like license that can be found in the
 * LICENSE file in the root of the source tree. All contributing project authors
 * may be found in the AUTHORS file in the root of the source tree.
 */

#include "AV1.h"
#include "AV1Rtp.h"
#include "VpxRtmp.h"
#include "Extension/Factory.h"

using namespace std;
using namespace toolkit;

/*
 * AV1 编码插件实现：AV1Track 的 av1C 维护 + 导出 av1_plugin。
 * av1_plugin 在 src/Extension/Factory.cpp 中通过 REGISTER_CODEC 注册，Factory 按 CodecAV1
 * 查到它后即可创建 Track / RTP 编解码器 / RTMP 编解码器 / 帧对象。
 * RTMP 封装与 VP8/VP9 共用 VpxRtmpEncoder/VpxRtmpDecoder(Enhanced RTMP FourCC 'av01')。
 */
namespace mediakit {

/**
 * 每帧都尝试按 Sequence Header 解析，成功且拿到宽高才更新上下文。
 * 为什么每帧都解析：AV1 没有独立的配置帧，Sequence Header 夹在关键帧 TU 里，
 * 且分辨率可能中途变化(新的 coded video sequence)，所以只能逐帧探测。
 */
bool AV1Track::inputFrame(const Frame::Ptr &frame) {
    char *dataPtr = frame->data() + frame->prefixSize();
    // init() appends configuration OBUs and may partially modify its context on
    // failure. Parse into a fresh context; ordinary inter frames have no dimensions.
    aom_av1_t context {};
    if (0 == aom_av1_codec_configuration_record_init(&context, dataPtr, frame->size() - frame->prefixSize())
        && context.width && context.height) {
        _context = context;
        _width = context.width;
        _height = context.height;
    }
    return VideoTrackImp::inputFrame(frame);
}

Track::Ptr AV1Track::clone() const {
    return std::make_shared<AV1Track>(*this);
}

// 序列化 av1C：4 字节固定头 + configOBUs；还没收到 Sequence Header 时返回空，
// 上层(如 RTMP makeConfigPacket)据此跳过配置包。
Buffer::Ptr AV1Track::getExtraData() const {
    if (_context.bytes <= 0)
        return nullptr;
    auto ret = BufferRaw::create(4 + _context.bytes);
    ret->setSize(aom_av1_codec_configuration_record_save(&_context, (uint8_t *)ret->data(), ret->getCapacity()));
    return ret;
}

/**
 * 从 av1C(来自 RTMP SequenceStart / MP4 av1C box 等)恢复上下文。
 * av1C 首字节 = marker(1bit,=1) | version(7bit,=1) = 0x81，不满足即视为非法 record。
 */
void AV1Track::setExtraData(const uint8_t *data, size_t size) {
    aom_av1_t context {};
    if (size < 4 || data[0] != 0x81 || aom_av1_codec_configuration_record_load(data, size, &context) <= 0) {
        WarnL << "Invalid AV1 codec configuration record, size: " << size << ", first byte: " << (size ? (int)data[0] : -1);
        return;
    }
    // load() only copies av1C fields/configOBUs; dimensions come from the
    // sequence header inside configOBUs. Use a separate context to avoid
    // appending into the same buffer that init() is reading.
    aom_av1_t parsed {};
    if (context.bytes && aom_av1_codec_configuration_record_init(&parsed, context.data, context.bytes) != 0) {
        return;
    }
    _context = context;
    // A valid av1C may omit the sequence header. Keep dimensions already
    // learned from frames until a new sequence header supplies replacements.
    if (parsed.width && parsed.height) {
        _width = parsed.width;
        _height = parsed.height;
    }
    _context.width = _width;
    _context.height = _height;
}

// 以下为 CodecPlugin 的各个工厂回调，供 Factory 按编码类型分发
namespace {

CodecId getCodec() {
    return CodecAV1;
}

Track::Ptr getTrackByCodecId(int sample_rate, int channels, int sample_bit) {
    return std::make_shared<AV1Track>();
}

// SDP 中的 fmtp(profile/level-idx/tier)未解析，宽高等信息等收到 Sequence Header 后再补齐
Track::Ptr getTrackBySdp(const SdpTrack::Ptr &track) {
    return std::make_shared<AV1Track>();
}

RtpCodec::Ptr getRtpEncoderByCodecId(uint8_t pt) {
    return std::make_shared<AV1RtpEncoder>();
}

RtpCodec::Ptr getRtpDecoderByCodecId() {
    return std::make_shared<AV1RtpDecoder>();
}

RtmpCodec::Ptr getRtmpEncoderByTrack(const Track::Ptr &track) {
    return std::make_shared<VpxRtmpEncoder>(track);
}

RtmpCodec::Ptr getRtmpDecoderByTrack(const Track::Ptr &track) {
    return std::make_shared<VpxRtmpDecoder>(track);
}

// 零拷贝包装外部内存为 AV1 帧(prefix=0，AV1 没有类似 H264 的起始码)，不可缓存
Frame::Ptr getFrameFromPtr(const char *data, size_t bytes, uint64_t dts, uint64_t pts) {
    return std::make_shared<AV1FrameNoCacheAble>((char *)data, bytes, dts, pts, 0);
}

} // namespace

CodecPlugin av1_plugin = { getCodec,
                           getTrackByCodecId,
                           getTrackBySdp,
                           getRtpEncoderByCodecId,
                           getRtpDecoderByCodecId,
                           getRtmpEncoderByTrack,
                           getRtmpDecoderByTrack,
                           getFrameFromPtr };

} // namespace mediakit