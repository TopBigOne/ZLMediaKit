#ifndef ZLMEDIAKIT_JPEGRTP_H
#define ZLMEDIAKIT_JPEGRTP_H

#include "Rtsp/RtpCodec.h"
#include "Extension/Frame.h"

/*
 * RFC 2435 RTP Payload Format for JPEG（实现移植自 FFmpeg rtpdec_jpeg.c / rtpenc_jpeg.c）
 *
 * RFC 2435 不在 RTP 里传完整 JFIF 头（DQT/DHT/SOF/SOS 等），只传扫描数据（entropy-coded data），
 * 外加一个 8 字节主头，接收端根据主头里的 type/Q/宽高 + 标准 Huffman 表重建 JFIF 头。
 *
 * 主头（每个 RTP 包都有，8 字节）：
 *   0                   1                   2                   3
 *   0 1 2 3 4 5 6 7 8 9 0 1 2 3 4 5 6 7 8 9 0 1 2 3 4 5 6 7 8 9 0 1
 *  +-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+
 *  | Type-specific |              Fragment Offset                  |
 *  +-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+
 *  |      Type     |       Q       |     Width     |     Height    |
 *  +-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+
 *   - Fragment Offset：本包扫描数据在整帧扫描数据中的字节偏移（24 bit），用于分片重组和丢包检测；
 *   - Type：0 = 4:2:2，1 = 4:2:0；64~127 表示同样的采样但额外带 Restart Marker 头（type & 0x40）；
 *   - Q：1~99 用标准量化表按质量因子缩放；128~255 表示量化表在包内（量化表头）或沿用之前收到的；
 *   - Width/Height：以 8 像素为单位，所以最大 2040 像素。
 *
 * Restart Marker 头（type 64~127 时紧跟主头，4 字节）：
 *  | Restart Interval(16) |F|L| Restart Count(14) |
 *
 * 量化表头（仅 offset == 0 且 Q >= 128 时出现，4 字节 + 表数据）：
 *  | MBZ(8) | Precision(8) | Length(16) | Quantization Table Data ... |
 *
 * 帧边界：同一帧所有包时间戳相同，最后一个包 RTP marker = 1。
 */
namespace mediakit {

/**
 * RTP/JPEG specific private data.
 * 解码器跨包保持的重组状态：
 *   frame     ：已重建的 JFIF 头 + 已收到的扫描数据，收到 marker 包后补 EOI 作为完整帧输出；
 *   timestamp ：当前帧 RTP 时间戳，中途变化说明丢了起始包或结束包；
 *   hdr_size  ：重建头的长度，frame.size() - hdr_size 即"期望的下一个 fragment offset"；
 *   qtables   ：按 Q-128 缓存带内量化表，后续帧 Q 相同且 Length=0 时可复用（RFC 2435 3.1.8）。
 */
struct PayloadContext {
    std::string frame;         ///< current frame buffer
    uint32_t timestamp;      ///< current frame timestamp
    int hdr_size;       ///< size of the current frame header
    uint8_t qtables[128][128];
    uint8_t qtables_len[128];
};

/**
 * 通用 rtp解码类
 * General rtp decoding class
 
 * [AUTO-TRANSLATED:41b57089]
 */
/**
 * JPEG RTP 解码器：RTP 包 -> 完整 JPEG 帧（带重建的 JFIF 头）
 * 数据流：RtspPlayer/RtpProcess 收到 RTP -> inputRtp -> jpeg_parse_packet 重组
 *        -> 收到 marker 包时生成 JPEGFrame，经 RtpCodec::inputFrame 分发给 Track/MediaSink。
 */
class JPEGRtpDecoder : public RtpCodec {
public:
    typedef std::shared_ptr <JPEGRtpDecoder> Ptr;

    JPEGRtpDecoder();

    /**
     * 输入rtp并解码
     * @param rtp rtp数据包
     * @param key_pos 此参数内部强制转换为false,请忽略之
     * Input rtp and decode
     * @param rtp rtp data packet
     * @param key_pos This parameter is internally forced to false, please ignore it
     
     
     * [AUTO-TRANSLATED:2993fcbe]
     */
    bool inputRtp(const RtpPacket::Ptr &rtp, bool key_pos = false) override;

private:
    struct PayloadContext _ctx;
};

/**
 * JPEG RTP 编码器：完整 JPEG 帧 -> 若干 RTP 包
 * 按标记段解析 JPEG 头（APPn/COM 等整段跳过），只发 SOS 之后的扫描数据；
 * 有 DQT 时 Q 填 255 并在首包携带量化表（DQT 里抠出来的），无 DQT 时 Q 填 50（标准量化表）；
 * 按 MTU 分片，fragment offset 递增，最后一片置 marker。
 * 宽高超过 2040 像素时 RTP 主头会截断（RFC 2435 本身的限制），只告警一次。
 */
class JPEGRtpEncoder : public RtpCodec {
public:
    using Ptr = std::shared_ptr<JPEGRtpEncoder>;

    bool inputFrame(const Frame::Ptr &frame) override;

private:
    // buf/size 为从 SOI 开始的整帧 JPEG，type 为 RFC 2435 type 初值（0:4:2:2, 1:4:2:0），SOF0 能判定时以 SOF0 为准
    void rtpSendJpeg(const uint8_t *buf, int size, uint64_t pts, uint8_t type);

private:
    bool _size_warned = false; // 是否已告警过宽高超出 RFC 2435 上限
};
}//namespace mediakit
#endif //ZLMEDIAKIT_JPEGRTP_H
