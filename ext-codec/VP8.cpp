#include "VP8.h"
#include "VP8Rtp.h"
#include "VpxRtmp.h"
#include "Extension/Factory.h"

using namespace std;
using namespace toolkit;

/*
 * VP8 编码插件实现：VP8Track 的 vpcC 维护 + 导出 vp8_plugin(在 Factory.cpp 中 REGISTER_CODEC 注册)。
 * RTMP 封装复用 VpxRtmpEncoder/VpxRtmpDecoder(Enhanced RTMP FourCC 'vp08' 或国内扩展 codec id)。
 */
namespace mediakit {

// 仅关键帧携带宽高：从帧头 byte6~9 读 14bit 宽高，再交给 media-server 生成 vpcC
bool VP8Track::inputFrame(const Frame::Ptr &frame) {
    char *dataPtr = frame->data() + frame->prefixSize();
    if (frame->keyFrame()) {
        if (frame->size() - frame->prefixSize() < 10)
            return false;
        // 按无符号字节取值，避免 char 符号扩展算错宽高(随后库函数也会用无符号方式重写 _width/_height)
        auto bytes = (const uint8_t *)dataPtr;
        _width = ((bytes[7] << 8) + bytes[6]) & 0x3FFF;
        _height = ((bytes[9] << 8) + bytes[8]) & 0x3FFF;
        webm_vpx_codec_configuration_record_from_vp8(&_vpx, &_width, &_height, dataPtr, frame->size() - frame->prefixSize());
        // InfoL << _width << "x" << _height;
    }
    return VideoTrackImp::inputFrame(frame);
}

// vpcC：8 字节固定字段(profile/level/bitDepth/chroma/色彩信息等) + codecInitializationData
Buffer::Ptr VP8Track::getExtraData() const {
    auto ret = BufferRaw::create(8 + _vpx.codec_intialization_data_size);
    ret->setSize(webm_vpx_codec_configuration_record_save(&_vpx, (uint8_t *)ret->data(), ret->getCapacity()));
    return ret;
}

void VP8Track::setExtraData(const uint8_t *data, size_t size) {
    webm_vpx_codec_configuration_record_load(data, size, &_vpx);
}

// CodecPlugin 工厂回调
namespace {

CodecId getCodec() {
    return CodecVP8;
}

Track::Ptr getTrackByCodecId(int sample_rate, int channels, int sample_bit) {
    return std::make_shared<VP8Track>();
}

Track::Ptr getTrackBySdp(const SdpTrack::Ptr &track) {
    return std::make_shared<VP8Track>();
}

RtpCodec::Ptr getRtpEncoderByCodecId(uint8_t pt) {
    return std::make_shared<VP8RtpEncoder>();
}

RtpCodec::Ptr getRtpDecoderByCodecId() {
    return std::make_shared<VP8RtpDecoder>();
}

RtmpCodec::Ptr getRtmpEncoderByTrack(const Track::Ptr &track) {
    return std::make_shared<VpxRtmpEncoder>(track);
}

RtmpCodec::Ptr getRtmpDecoderByTrack(const Track::Ptr &track) {
    return std::make_shared<VpxRtmpDecoder>(track);
}

Frame::Ptr getFrameFromPtr(const char *data, size_t bytes, uint64_t dts, uint64_t pts) {
    return std::make_shared<VP8FrameNoCacheAble>((char *)data, bytes, dts, pts, 0);
}

} // namespace

CodecPlugin vp8_plugin = { getCodec,
                            getTrackByCodecId,
                            getTrackBySdp,
                            getRtpEncoderByCodecId,
                            getRtpDecoderByCodecId,
                            getRtmpEncoderByTrack,
                            getRtmpDecoderByTrack,
                            getFrameFromPtr };

} // namespace mediakit