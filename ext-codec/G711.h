/*
 * Copyright (c) 2016-present The ZLMediaKit project authors. All Rights Reserved.
 *
 * This file is part of ZLMediaKit(https://github.com/ZLMediaKit/ZLMediaKit).
 *
 * Use of this source code is governed by MIT-like license that can be found in the
 * LICENSE file in the root of the source tree. All contributing project authors
 * may be found in the AUTHORS file in the root of the source tree.
 */

#ifndef ZLMEDIAKIT_G711_H
#define ZLMEDIAKIT_G711_H

#include "Extension/Frame.h"
#include "Extension/Track.h"

namespace mediakit{

/**
 * G711音频通道
 */
// G.711 A-law(PCMA, CodecG711A) / μ-law(PCMU, CodecG711U)：每个采样 1 字节（由 16bit PCM 对数压缩而来），
// 无帧结构、无 extradata，任意字节切分都是合法负载。
// 构造函数采用传入的采样率/声道（SDP rtpmap、MP4、API 等给出的真实规格），sample_bit 固定 16（描述的是解码后 PCM 位宽）。
// 非法值回退到 RFC 3551 静态 PT 0(PCMU)/8(PCMA) 的规格 8000Hz/单声道：
//  - 采样率 <=0（如 PS/TS 只知道编码不知道参数时传 0）或不是 8000 的整数倍：后者主要是 RTMP 的 FLV 音频头，
//    它只能表示 5512/11025/22050/44100，对 G711 没有意义（zl 自己发 8000Hz G711 时写的就是 5512）；
//  - 声道 <=0。
// 之后 setExtraData（如 MP4 的 WAVEFORMATEX）仍可改写。
class G711Track : public AudioTrackImp{
public:
    using Ptr = std::shared_ptr<G711Track>;
    G711Track(CodecId codecId, int sample_rate, int channels, int sample_bit)
        : AudioTrackImp(codecId, (sample_rate > 0 && sample_rate % 8000 == 0) ? sample_rate : 8000, channels > 0 ? channels : 1, 16) {}

    // extradata 采用 WAVEFORMATEX（riff-acm），用于 MP4 等容器描述 G711

    toolkit::Buffer::Ptr getExtraData() const override;
    void setExtraData(const uint8_t *data, size_t size) override;
private:
    Track::Ptr clone() const override { return std::make_shared<G711Track>(*this); }
};

}//namespace mediakit
#endif //ZLMEDIAKIT_G711_H