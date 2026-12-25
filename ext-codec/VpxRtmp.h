/*
 * Copyright (c) 2016-present The ZLMediaKit project authors. All Rights Reserved.
 *
 * This file is part of ZLMediaKit(https://github.com/ZLMediaKit/ZLMediaKit).
 *
 * Use of this source code is governed by MIT-like license that can be found in the
 * LICENSE file in the root of the source tree. All contributing project authors
 * may be found in the AUTHORS file in the root of the source tree.
 */

#ifndef ZLMEDIAKIT_VPX_RTMPCODEC_H
#define ZLMEDIAKIT_VPX_RTMPCODEC_H

#include "Rtmp/RtmpCodec.h"
#include "Extension/Track.h"

/*
 * VP8 / VP9 / AV1 共用的 RTMP 封装，支持两种格式：
 *
 * 1) Enhanced RTMP(veovera/enhanced-rtmp)：首字节 IsExHeader(1bit)=1 | FrameType(3) | PacketType(4)，
 *    随后 4 字节 FourCC('vp08'/'vp09'/'av01') 标识编码，共 5 字节头。
 *    PacketType: SequenceStart(0) 携带 vpcC/av1C；CodedFrames(1)/CodedFramesX(3) 携带帧数据。
 *    对 VP8/VP9/AV1，CodedFrames 后面不带 SI24 composition time(只有 AVC/HEVC/VVC 才有)。
 *
 * 2) 国内扩展(经典 FLV 头)：首字节 FrameType(4) | CodecID(4)，CodecID 用私有值(AV1=13, VP8=14, VP9=15)，
 *    然后仿照 AVC：1 字节 PacketType(0=配置,1=帧) + 3 字节 CTS，共 5 字节头。
 *
 * 编码端格式由配置 rtmp.enhanced 决定；解码端根据首个包自动识别。
 */
namespace mediakit {
/**
 * Rtmp解码类
 * 将 Vpx over rtmp 解复用出 VpxFrame
 * 配置包 → Track::setExtraData(vpcC/av1C)；帧包 → 通过 Factory::getFrameFromPtr 构造对应编码的帧向下游输出
 */
class VpxRtmpDecoder : public RtmpCodec {
public:
    using Ptr = std::shared_ptr<VpxRtmpDecoder>;

    VpxRtmpDecoder(const Track::Ptr &track) : RtmpCodec(track) {}

    void inputRtmp(const RtmpPacket::Ptr &rtmp) override;

protected:
    void outputFrame(const char *data, size_t size, uint32_t dts, uint32_t pts);

protected:
    // 首个可识别包的解析结果，决定后续按 enhanced 还是经典格式处理
    RtmpPacketInfo _info;
};

/**
 * Rtmp打包类
 * Frame → RtmpPacket；makeConfigPacket 生成序列头(SequenceStart / AVC 风格 config)
 */
class VpxRtmpEncoder : public RtmpCodec {
    // 是否输出 Enhanced RTMP 格式(取自配置 Rtmp::kEnhanced，构造时确定)
    bool _enhanced = false;
public:
    using Ptr = std::shared_ptr<VpxRtmpEncoder>;

    VpxRtmpEncoder(const Track::Ptr &track);

    bool inputFrame(const Frame::Ptr &frame) override;

    void makeConfigPacket() override;
};

} // namespace mediakit

#endif // ZLMEDIAKIT_VPX_RTMPCODEC_H
