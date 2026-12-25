/*
 * Copyright (c) 2016-present The ZLMediaKit project authors. All Rights Reserved.
 *
 * This file is part of ZLMediaKit(https://github.com/ZLMediaKit/ZLMediaKit).
 *
 * Use of this source code is governed by MIT-like license that can be found in the
 * LICENSE file in the root of the source tree. All contributing project authors
 * may be found in the AUTHORS file in the root of the source tree.
 */

#ifndef ZLMEDIAKIT_MP3_H
#define ZLMEDIAKIT_MP3_H

#include "Extension/Frame.h"
#include "Extension/Track.h"

namespace mediakit {

/**
 * MP3音频通道
 */
// MP3（MPEG-1/2 Layer III）。帧自带同步字与参数，没有 extradata；采样率/声道完全依赖构造参数
// （来自 SDP、TS/MP4 demuxer 或 RTMP flags），不会像 MP2ATrack 那样从帧头自动修正。
// 数据流：RTSP 走 MP3RtpEncoder/Decoder（RFC 2250 头），RTMP 走 CommonRtmp（SoundFormat=2）。
class MP3Track : public AudioTrackImp{
public:
    using Ptr = std::shared_ptr<MP3Track>;
    MP3Track(int sample_rate, int channels) : AudioTrackImp(CodecMP3,sample_rate,channels,16){}

private:
    Sdp::Ptr getSdp(uint8_t payload_type) const override;
    Track::Ptr clone() const override;
};

}//namespace mediakit
#endif //ZLMEDIAKIT_MP3_H