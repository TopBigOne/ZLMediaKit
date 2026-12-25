/*
 * Copyright (c) 2016-present The ZLMediaKit project authors. All Rights Reserved.
 *
 * This file is part of ZLMediaKit(https://github.com/ZLMediaKit/ZLMediaKit).
 *
 * Use of this source code is governed by MIT-like license that can be found in the
 * LICENSE file in the root of the source tree. All contributing project authors
 * may be found in the AUTHORS file in the root of the source tree.
 */

#ifndef ZLMEDIAKIT_H264RTMPCODEC_H
#define ZLMEDIAKIT_H264RTMPCODEC_H

#include "H264.h"
#include "Rtmp/RtmpCodec.h"
#include "Extension/Track.h"

namespace mediakit {
/**
 * h264 Rtmp解码类
 * 将 h264 over rtmp 解复用出 h264-Frame
 * h264 Rtmp decoder class
 * Demultiplex h264-Frame from h264 over rtmp
 
 * [AUTO-TRANSLATED:4908a1f3]
 */
/*
 * 角色：RTMP 推流/拉流、FLV 读取得到的视频 RtmpPacket -> inputRtmp -> H264Frame -> RtmpCodec::inputFrame -> H264Track。
 * FLV/RTMP 视频 tag body（AVC）布局：
 *   byte0: FrameType(高 4 位, 1=关键帧 2=非关键帧) | CodecID(低 4 位, 7=AVC)
 *   byte1: AVCPacketType  0=sequence header(AVCDecoderConfigurationRecord) 1=NALU 2=end of sequence
 *   byte2~4: CompositionTime(cts)，有符号 24 位大端，pts = dts + cts
 *   byte5~ : type=0 时为 AVCDecoderConfigurationRecord；type=1 时为若干 [N 字节大端长度 + NALU]（AVCC 格式），
 *            N = lengthSizeMinusOne + 1，取自 sequence header（AVCDecoderConfigurationRecord 第 5 字节低 2 位），默认 4
 * RTMP 消息时间戳即 dts（毫秒）。
 */
class H264RtmpDecoder : public RtmpCodec {
public:
    using Ptr = std::shared_ptr<H264RtmpDecoder>;

    H264RtmpDecoder(const Track::Ptr &track) : RtmpCodec(track) {}

    /**
     * 输入264 Rtmp包
     * @param rtmp Rtmp包
     * Input 264 Rtmp package
     * @param rtmp Rtmp package
     
     * [AUTO-TRANSLATED:06f3e94c]
     */
    void inputRtmp(const RtmpPacket::Ptr &rtmp) override;

private:
    void outputFrame(const char *data, size_t len, uint32_t dts, uint32_t pts);
    void splitFrame(const uint8_t *data, size_t size, uint32_t dts, uint32_t pts);

private:
    // AVCC 中 NALU 长度字段的字节数（lengthSizeMinusOne + 1），收到 sequence header 时更新；未收到时按最常见的 4 字节
    size_t _nal_size_len = 4;
};

/**
 * 264 Rtmp打包类
 * 264 Rtmp packaging class
 
 * [AUTO-TRANSLATED:e5bc7c66]
 */
/*
 * 角色：H264Track 分发的 Annex-B 单 NALU 帧 -> inputFrame -> FrameMerger 把同一 AU 的多个 NALU 合成一个
 * AVCC 格式（4 字节长度前缀）的 RTMP 视频包 -> RtmpCodec::inputRtmp -> RtmpMediaSource（供 RTMP/FLV 播放、录制）。
 * 另由 makeConfigPacket 生成 AVC sequence header（RtmpMuxer 在 Track ready 后调用）。
 */
class H264RtmpEncoder : public RtmpCodec {
public:
    using Ptr = std::shared_ptr<H264RtmpEncoder>;

    /**
     * 构造函数，track可以为空，此时则在inputFrame时输入sps pps
     * 如果track不为空且包含sps pps信息，
     * 那么inputFrame时可以不输入sps pps
     * @param track
     * Constructor, track can be empty, in which case sps pps is input when inputFrame
     * If track is not empty and contains sps pps information,
     * then sps pps can be omitted when inputFrame
     * @param track
     
     * [AUTO-TRANSLATED:e61fdfed]
     */
    H264RtmpEncoder(const Track::Ptr &track) : RtmpCodec(track) {}

    /**
     * 输入264帧，可以不带sps pps
     * @param frame 帧数据
     * Input 264 frame, sps pps can be omitted
     * @param frame Frame data
     
     * [AUTO-TRANSLATED:caefd055]
     */
    bool inputFrame(const Frame::Ptr &frame) override;

    /**
     * 刷新输出所有frame缓存
     * Flush all frame cache output
     
     * [AUTO-TRANSLATED:adaea568]
     */
    void flush() override;

    /**
     * 生成config包
     * Generate config package
     
     
     * [AUTO-TRANSLATED:8f851364]
     */
    void makeConfigPacket() override;

private:
    // 正在填充的输出包：前 5 字节为 tag 头占位，FrameMerger 直接把合并后的 NALU 追加到其 buffer 中，省一次拷贝
    RtmpPacket::Ptr _rtmp_packet;
    // mp4_nal_size：合帧时每个 NALU 去掉起始码、改为 4 字节大端长度前缀（AVCC），与 sequence header 中 lengthSizeMinusOne=3 对应
    FrameMerger _merger { FrameMerger::mp4_nal_size };
};

}//namespace mediakit

#endif //ZLMEDIAKIT_H264RTMPCODEC_H
