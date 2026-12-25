/*
 * Copyright (c) 2016-present The ZLMediaKit project authors. All Rights Reserved.
 *
 * This file is part of ZLMediaKit(https://github.com/ZLMediaKit/ZLMediaKit).
 *
 * Use of this source code is governed by MIT-like license that can be found in the
 * LICENSE file in the root of the source tree. All contributing project authors
 * may be found in the AUTHORS file in the root of the source tree.
 */

#ifndef ZLMEDIAKIT_L16_H
#define ZLMEDIAKIT_L16_H

#include "Extension/Frame.h"
#include "Extension/Track.h"

namespace mediakit {

/**
 * L16音频通道
 * L16 audio channel
 
 
 * [AUTO-TRANSLATED:7a4b086f]
 */
// L16（RFC 3551）：16bit 线性 PCM，网络字节序（大端），多声道按采样交织。
// zl 不做字节序转换，负载原样透传，因此进入 L16Track 的数据应已是大端 PCM
// （例如 GB28181/RTSP 设备直接给的 L16；本地小端 PCM 需上游自行转换）。
// 无 extradata，采样率/声道来自 SDP rtpmap（如 L16/44100/2）或 demuxer。
// 静态 PT 10/11 在 Rtsp.h 中映射为 CodecInvalid，所以实际只支持动态 PT。
class L16Track : public AudioTrackImp{
public:
    using Ptr = std::shared_ptr<L16Track>;
    L16Track(int sample_rate, int channels) : AudioTrackImp(CodecL16,sample_rate,channels,16){}

private:
    Sdp::Ptr getSdp(uint8_t payload_type) const override;
    Track::Ptr clone() const override;
};

}//namespace mediakit
#endif //ZLMEDIAKIT_L16_H