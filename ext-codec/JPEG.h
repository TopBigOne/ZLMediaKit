#ifndef ZLMEDIAKIT_JPEG_H
#define ZLMEDIAKIT_JPEG_H

#include "Extension/Frame.h"
#include "Extension/Track.h"

/*
 * JPEG / MJPEG 编码插件（ext-codec 静态库的一部分）
 *
 * 数据流中的角色：
 *   - JPEGTrack   ：描述一路 JPEG 视频轨，从首帧 SOF0 段里解析宽高，从前两帧 dts 差估算帧率；
 *   - JPEGFrame<> ：一帧 = 一张完整的 JFIF 图片（SOI...EOI），每帧都是关键帧，没有配置帧；
 *   - JPEGRtpEncoder/Decoder（见 JPEGRtp.h）：按 RFC 2435 在 JPEG 帧与 RTP 包之间互转；
 *   - JPEG.cpp 末尾导出的 jpeg_plugin 在 src/Extension/Factory.cpp 中用 REGISTER_CODEC 注册。
 * RTMP 不支持 JPEG，对应的工厂函数返回 nullptr。
 */
namespace mediakit {

/**
 * JPEG 视频轨
 * ready() 条件是帧率 > 0：先要拿到分辨率（SOF0），再用后续两帧的时间戳差算出帧率；
 * 未 ready 之前输入的帧会被吞掉（inputFrame 返回 false），不会往下游分发。
 */
class JPEGTrack : public VideoTrack {
public:
    using Ptr = std::shared_ptr<JPEGTrack>;

    CodecId getCodecId() const override { return CodecJPEG; }
    int getVideoHeight() const override { return _height; }
    int getVideoWidth() const override { return _width; }
    float getVideoFps() const override { return _fps; }
    bool ready() const override { return _fps > 0; }
    bool inputFrame(const Frame::Ptr &frame) override;

private:
    Sdp::Ptr getSdp(uint8_t payload_type) const override;
    Track::Ptr clone() const override { return std::make_shared<JPEGTrack>(*this); }
    void getVideoResolution(const uint8_t *buf, int len);

private:
    int _width = 0;
    int _height = 0;
    float _fps = 0;
    uint64_t _tmp = 0; // 拿到分辨率后第一帧的 dts，用于和下一帧做差估算帧率
};

/**
 * JPEG 帧的"像素格式"接口，与具体 Frame 父类解耦，
 * 让 JPEGRtpEncoder 可以通过 dynamic_pointer_cast 取到 RFC 2435 的 type 字段值。
 */
class JPEGFrameType {
public:
    virtual ~JPEGFrameType() = default;
    virtual uint8_t pixType() const = 0;
};

/**
 * JPEG 帧模板：Parent 可以是 FrameFromPtr（不缓存，直接引用外部内存）
 * 或 FrameFromBuffer<FrameFromPtr>（RTP 解码器重建后持有自己的 buffer）。
 * _pix_type 即 RFC 2435 主头里的 type：0 = YUV 4:2:2（Y 采样 2x1），1 = YUV 4:2:0（Y 采样 2x2），
 * 解码端 jpeg_create_header 也是按这个含义生成 SOF0 采样因子的。
 */
template <typename Parent>
class JPEGFrame : public Parent, public JPEGFrameType {
public:
    // SOI(2 字节) + 标准 APP0/JFIF 段(2 字节 marker + 16 字节内容) = 20 字节；
    // RTP 编码时直接跳过这 20 字节，因为 RFC 2435 不传 JFIF 头，接收端会自行重建
    static constexpr auto kJFIFSize = 20u;
    /**
     *  JPEG/MJPEG帧
     * @param pix_type pixel format type; AV_PIX_FMT_YUVJ422P || (AVCOL_RANGE_JPEG && AV_PIX_FMT_YUV422P) : 1; AV_PIX_FMT_YUVJ420P || (AVCOL_RANGE_JPEG && AV_PIX_FMT_YUV420P) : 0
     *  JPEG/MJPEG frame
     * @param pix_type pixel format type; AV_PIX_FMT_YUVJ422P || (AVCOL_RANGE_JPEG && AV_PIX_FMT_YUV422P) : 1; AV_PIX_FMT_YUVJ420P || (AVCOL_RANGE_JPEG && AV_PIX_FMT_YUV420P) : 0
     
     * [AUTO-TRANSLATED:d746e541]
     */
    template <typename... ARGS>
    JPEGFrame(uint8_t pix_type, ARGS &&...args) : Parent(std::forward<ARGS>(args)...) {
        _pix_type = pix_type;
        // JFIF头固定20个字节长度  [AUTO-TRANSLATED:bd63b447]
        // JFIF header is fixed at 20 bytes in length
        CHECK(this->size() > kJFIFSize);
    }
    size_t prefixSize() const override { return 0; } // JPEG 没有 H264 那种 00 00 00 01 前缀
    bool keyFrame() const override { return true; }   // 每张 JPEG 独立可解，全部视为关键帧
    bool configFrame() const override { return false; }
    CodecId getCodecId() const override { return CodecJPEG; }
    uint8_t pixType() const override { return _pix_type; }

private:
    uint8_t _pix_type;
};

}//namespace mediakit

#endif //ZLMEDIAKIT_JPEG_H
