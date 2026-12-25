/*
 * Copyright (c) 2016-present The ZLMediaKit project authors. All Rights Reserved.
 *
 * This file is part of ZLMediaKit(https://github.com/ZLMediaKit/ZLMediaKit).
 *
 * Use of this source code is governed by MIT-like license that can be found in the
 * LICENSE file in the root of the source tree. All contributing project authors
 * may be found in the AUTHORS file in the root of the source tree.
 */

#ifndef ZLMEDIAKIT_H265RTMPCODEC_H
#define ZLMEDIAKIT_H265RTMPCODEC_H

#include "H265.h"
#include "Rtmp/RtmpCodec.h"
#include "Extension/Track.h"

namespace mediakit {
/**
 * h265 Rtmp解码类
 * 将 h265 over rtmp 解复用出 h265-Frame
 * h265 Rtmp decoder class
 * Demultiplex h265-Frame from h265 over rtmp
 
 * [AUTO-TRANSLATED:2768e4bd]
 */
// 数据流：RtmpSession/RtmpPlayer 收到 video tag -> inputRtmp() -> 拆出 NALU -> RtmpCodec::inputFrame() -> H265Track。
// H265 over RTMP 有两种封装，都能解：
//   1) 国内扩展：传统 FLV 视频头，CodecID=12（非官方标准），后跟 AVCPacketType(1)+CTS(3)，与 H264 相同布局；
//   2) Enhanced RTMP（veovera/enhanced-rtmp）：首字节最高位 IsExHeader=1，低 4 位为 PacketType，
//      随后 4 字节 FourCC='hvc1'；CodedFrames 类型才带 3 字节 CTS，CodedFramesX 省略（CTS=0）。
// 载荷均为 AVCC 格式：[4 字节大端长度 + NALU]...，sequence header 载荷为 HEVCDecoderConfigurationRecord。
class H265RtmpDecoder : public RtmpCodec {
public:
    using Ptr = std::shared_ptr<H265RtmpDecoder>;

    H265RtmpDecoder(const Track::Ptr &track) : RtmpCodec(track) {}

    /**
     * 输入265 Rtmp包
     * @param rtmp Rtmp包
     * Input 265 Rtmp packet
     * @param rtmp Rtmp packet
     
     * [AUTO-TRANSLATED:63dbe33f]
     */
    void inputRtmp(const RtmpPacket::Ptr &rtmp) override;

protected:
    void outputFrame(const char *data, size_t size, uint32_t dts, uint32_t pts);
    void splitFrame(const uint8_t *data, size_t size, uint32_t dts, uint32_t pts);

protected:
    RtmpPacketInfo _info; // 首包解析出的封装信息（是否 enhanced、codec），之后据此选择解析分支
};

/**
 * 265 Rtmp打包类
 * 265 Rtmp packaging class
 
 * [AUTO-TRANSLATED:5891c800]
 */
// 数据流：H265Track -> inputFrame(单个 NALU) -> FrameMerger 把同一帧(同 dts)的多个 NALU 合并为 AVCC 格式
//        -> 填写 FLV 视频头 -> RtmpCodec::inputRtmp() -> RtmpMediaSource。
// 配置 rtmp.enhanced 决定输出 Enhanced RTMP('hvc1') 还是国内扩展 CodecID=12；
// sequence header 由 makeConfigPacket 用 Track::getExtraData()（hvcC）生成；extra_data 为空时告警并跳过。
class H265RtmpEncoder : public RtmpCodec {
public:
    using Ptr = std::shared_ptr<H265RtmpEncoder>;

    /**
     * 构造函数，track可以为空，此时则在inputFrame时输入sps pps
     * 如果track不为空且包含sps pps信息，
     * 那么inputFrame时可以不输入sps pps
     * @param track
     * Constructor, track can be empty, in which case sps pps is input when inputFrame
     * If track is not empty and contains sps pps information,
     * Then sps pps can be omitted when inputFrame
     * @param track
     
     * [AUTO-TRANSLATED:e61fdfed]
     */
    H265RtmpEncoder(const Track::Ptr &track) : RtmpCodec(track) {}

    /**
     * 输入265帧，可以不带sps pps
     * @param frame 帧数据
     * Input 265 frame, sps pps can be omitted
     * @param frame Frame data
     
     * [AUTO-TRANSLATED:7d1be1e7]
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
     * Generate config packet
     
     
     * [AUTO-TRANSLATED:8f851364]
     */
    void makeConfigPacket() override;

private:
    RtmpPacket::Ptr _rtmp_packet; // 正在组装的包：先预留视频头空间，FrameMerger 直接往其 buffer 追加 NALU
    FrameMerger _merger { FrameMerger::mp4_nal_size }; // 每个 NALU 前写 4 字节长度（AVCC），按帧合并
};

} // namespace mediakit

#endif // ZLMEDIAKIT_H265RTMPCODEC_H
