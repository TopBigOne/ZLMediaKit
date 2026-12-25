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
// 构造函数无视传入参数，强制 8000Hz/单声道/16bit（描述的是解码后 PCM 位宽），
// 这也是 RFC 3551 静态 PT 0(PCMU)/8(PCMA) 的规格；只有 setExtraData（如 MP4 的 WAVEFORMATEX）能改写。
class G711Track : public AudioTrackImp{
public:
    using Ptr = std::shared_ptr<G711Track>;
    G711Track(CodecId codecId, int sample_rate, int channels, int sample_bit) : AudioTrackImp(codecId, 8000, 1, 16) {}

    // extradata 采用 WAVEFORMATEX（riff-acm），用于 MP4 等容器描述 G711

    toolkit::Buffer::Ptr getExtraData() const override;
    void setExtraData(const uint8_t *data, size_t size) override;
private:
    Track::Ptr clone() const override { return std::make_shared<G711Track>(*this); }
};

}//namespace mediakit
#endif //ZLMEDIAKIT_G711_H