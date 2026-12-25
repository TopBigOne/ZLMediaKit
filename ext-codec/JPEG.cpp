#include "JPEG.h"
#include "JPEGRtp.h"
#include "Rtsp/Rtsp.h"
#include "Util/util.h"
#include "Extension/Factory.h"

using namespace toolkit;

namespace mediakit {

/**
 * JPEG 没有 SPS 之类的配置帧，Track 的就绪靠"看帧"推断：
 *   阶段 1：分辨率未知 -> 扫描本帧 SOF0 段拿宽高；
 *   阶段 2：记录下一帧 dts 到 _tmp；
 *   阶段 3：再下一帧用 dts 差（毫秒）算 fps，fps > 0 即 ready。
 *           dts 相同或回退时无法估算（避免除零得 inf / 无符号下溢），以该帧 dts 重新起算。
 * 就绪前的帧全部丢弃（返回 false），所以开头会丢 2~3 帧。
 */
bool JPEGTrack::inputFrame(const Frame::Ptr &frame) {
    if (!ready()) {
        if (_height > 0 && _width > 0) {
            if (_tmp == 0) _tmp = frame->dts();
            else if (frame->dts() > _tmp) _fps = 1000.0 / (frame->dts() - _tmp); // 只用相邻两帧估算，dts 单位为毫秒
            else _tmp = frame->dts();
        } else getVideoResolution((uint8_t*)frame->data(), frame->size());
        return false;
    }
    return VideoTrack::inputFrame(frame);
}

/**
 * 在 JPEG 码流中查找 SOF0（FF C0，baseline DCT）段并取出宽高。
 * SOF0 段布局：FF C0 | Lf(2) | P 精度(1) | Y 高(2) | X 宽(2) | Nf 分量数(1) | ...
 * 因此 buf[i+5..6] 为高、buf[i+7..8] 为宽（大端）。
 * 注意只认 SOF0，progressive(SOF2) 等其它 SOF 类型拿不到分辨率，Track 将永远不 ready。
 */
void JPEGTrack::getVideoResolution(const uint8_t *buf, int len) {
    for (int i = 0; i < len - 8; i++) {
        if (buf[i] != 0xff)
            continue;
        if (buf[i + 1] == 0xC0 /*SOF0*/) {
            _height = buf[i + 5] * 256 + buf[i + 6];
            _width = buf[i + 7] * 256 + buf[i + 8];
            return;
        }
    }
}

// JPEG 在 RTSP 中一般使用静态 payload type 26（RFC 3551），无需 fmtp，DefaultSdp 足够
Sdp::Ptr JPEGTrack::getSdp(uint8_t pt) const {
    return std::make_shared<DefaultSdp>(pt, *this);
}

// 以下为 CodecPlugin 的各个工厂函数，供 Factory 按 CodecId 分发
namespace {

CodecId getCodec() {
    return CodecJPEG;
}

Track::Ptr getTrackByCodecId(int sample_rate, int channels, int sample_bit) {
    return std::make_shared<JPEGTrack>();
}

Track::Ptr getTrackBySdp(const SdpTrack::Ptr &track) {
    return std::make_shared<JPEGTrack>();
}

RtpCodec::Ptr getRtpEncoderByCodecId(uint8_t pt) {
    return std::make_shared<JPEGRtpEncoder>();
}

RtpCodec::Ptr getRtpDecoderByCodecId() {
    return std::make_shared<JPEGRtpDecoder>();
}

RtmpCodec::Ptr getRtmpEncoderByTrack(const Track::Ptr &track) {
    WarnL << "Unsupported jpeg rtmp encoder";
    return nullptr;
}

RtmpCodec::Ptr getRtmpDecoderByTrack(const Track::Ptr &track) {
    WarnL << "Unsupported jpeg rtmp decoder";
    return nullptr;
}

// 外部（如 C API / 推流输入）直接给出整张 JPEG 内存时使用；此时不知道采样格式，pix_type 传默认值 1
// （RFC 2435 type 1 = 4:2:0，MJPEG 最常见）。RTP 编码时以 SOF0 中 Y 的采样因子为准，该值仅在 SOF0 无法判定时兜底
Frame::Ptr getFrameFromPtr(const char *data, size_t bytes, uint64_t dts, uint64_t pts) {
    return std::make_shared<JPEGFrame<FrameFromPtr>>(1, CodecJPEG, (char *)data, bytes, dts, pts);
}

} // namespace

CodecPlugin jpeg_plugin = { getCodec,
                            getTrackByCodecId,
                            getTrackBySdp,
                            getRtpEncoderByCodecId,
                            getRtpDecoderByCodecId,
                            getRtmpEncoderByTrack,
                            getRtmpDecoderByTrack,
                            getFrameFromPtr };

} // namespace mediakit
