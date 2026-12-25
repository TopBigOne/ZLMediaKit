#include "VP9.h"
#include "VP9Rtp.h"
#include "VpxRtmp.h"
#include "Extension/Factory.h"

using namespace std;
using namespace toolkit;

/*
 * VP9 编码插件实现：VP9Track 的 vpcC 维护 + 导出 vp9_plugin(在 Factory.cpp 中 REGISTER_CODEC 注册)。
 * RTMP 封装复用 VpxRtmpEncoder/VpxRtmpDecoder(Enhanced RTMP FourCC 'vp09' 或国内扩展 codec id)。
 */
namespace mediakit {

// 仅关键帧包含完整的色彩配置和宽高，因此只在关键帧上解析并更新 vpcC
bool VP9Track::inputFrame(const Frame::Ptr &frame) {
    char *dataPtr = frame->data() + frame->prefixSize();
    if (frame->keyFrame()) {
        if (frame->size() - frame->prefixSize() < 10)
            return false;
        webm_vpx_codec_configuration_record_from_vp9(&_vpx, &_width, &_height, dataPtr, frame->size() - frame->prefixSize());
    }
    return VideoTrackImp::inputFrame(frame);
}

// vpcC：8 字节固定字段 + codecInitializationData(VP9 一般为空)
Buffer::Ptr VP9Track::getExtraData() const {
    auto ret = BufferRaw::create(8 + _vpx.codec_intialization_data_size);
    ret->setSize(webm_vpx_codec_configuration_record_save(&_vpx, (uint8_t *)ret->data(), ret->getCapacity()));
    return ret;
}

void VP9Track::setExtraData(const uint8_t *data, size_t size) {
    webm_vpx_codec_configuration_record_load(data, size, &_vpx);
}

// CodecPlugin 工厂回调
namespace {

CodecId getCodec() {
    return CodecVP9;
}

Track::Ptr getTrackByCodecId(int sample_rate, int channels, int sample_bit) {
    return std::make_shared<VP9Track>();
}

Track::Ptr getTrackBySdp(const SdpTrack::Ptr &track) {
    return std::make_shared<VP9Track>();
}

RtpCodec::Ptr getRtpEncoderByCodecId(uint8_t pt) {
    return std::make_shared<VP9RtpEncoder>();
}

RtpCodec::Ptr getRtpDecoderByCodecId() {
    return std::make_shared<VP9RtpDecoder>();
}

RtmpCodec::Ptr getRtmpEncoderByTrack(const Track::Ptr &track) {
    return std::make_shared<VpxRtmpEncoder>(track);
}

RtmpCodec::Ptr getRtmpDecoderByTrack(const Track::Ptr &track) {
    return std::make_shared<VpxRtmpDecoder>(track);
}

Frame::Ptr getFrameFromPtr(const char *data, size_t bytes, uint64_t dts, uint64_t pts) {
    return std::make_shared<VP9FrameNoCacheAble>((char *)data, bytes, dts, pts, 0);
}

} // namespace

CodecPlugin vp9_plugin = { getCodec,
                            getTrackByCodecId,
                            getTrackBySdp,
                            getRtpEncoderByCodecId,
                            getRtpDecoderByCodecId,
                            getRtmpEncoderByTrack,
                            getRtmpDecoderByTrack,
                            getFrameFromPtr };

} // namespace mediakit