#ifndef ZLMEDIAKIT_VP8_H
#define ZLMEDIAKIT_VP8_H

#include "Extension/Frame.h"
#include "Extension/Track.h"
#include "webm-vpx.h"

/*
 * VP8 编码插件：帧 / Track 定义
 *
 * VP8 帧没有起始码，帧头为 RFC 6386 9.1 的 "uncompressed data chunk"：
 *   byte0~2: frame tag(小端 24bit) = key_frame反(1bit,0=关键帧) | version(3) | show_frame(1) | first_part_size(19)
 *   关键帧额外跟：byte3~5 起始码 0x9D 0x01 0x2A，byte6~7 宽(14bit)+水平缩放(2bit)，byte8~9 高+垂直缩放
 * 因此关键帧至少 10 字节。
 *
 * 数据流角色：VP8Frame 由 RTP/RTMP 解码器产出；VP8Track 从关键帧中取宽高并生成
 * VPCodecConfigurationRecord(vpcC)，供 RTMP/MP4 等封装作为 extra data。
 */
namespace mediakit {
template <typename Parent>
class VP8FrameHelper : public Parent {
public:
    friend class FrameImp;
    //friend class toolkit::ResourcePool_l<VP8FrameHelper>;
    using Ptr = std::shared_ptr<VP8FrameHelper>;

    template <typename... ARGS>
    VP8FrameHelper(ARGS &&...args)
        : Parent(std::forward<ARGS>(args)...) {
        this->_codec_id = CodecVP8;
    }

    // 关键帧：frame tag 的 bit0(P 位)为 0，且 byte3~5 为起始码 9D 01 2A
    bool keyFrame() const override {
        auto ptr = (uint8_t *) this->data() + this->prefixSize();
        int size = this->size() - this->prefixSize();
        if (size < 10) {
            return false;
        }
        return !(*ptr & 0x01) && ptr[3] == 0x9D && ptr[4] == 0x01 && ptr[5] == 0x2A;
    }
    // VP8 无独立配置帧(参数随关键帧携带)
    bool configFrame() const override { return false; }
    // 未解析 frame header 中的 refresh 标志，保守地认为所有帧都被参考、不可丢
    bool dropAble() const override { return false; }
    bool decodeAble() const override { return true; }
};

/// VP8 帧类
using VP8Frame = VP8FrameHelper<FrameImp>;
using VP8FrameNoCacheAble = VP8FrameHelper<FrameFromPtr>;

/**
 * VP8视频通道：关键帧时刷新宽高与 vpcC，extra data 即 vpcC(VPCodecConfigurationRecord)
 */
class VP8Track : public VideoTrackImp {
public:
    VP8Track() : VideoTrackImp(CodecVP8) {}
    
    Track::Ptr clone() const override { return std::make_shared<VP8Track>(*this); }

    bool inputFrame(const Frame::Ptr &frame) override;
    toolkit::Buffer::Ptr getExtraData() const override;
    void setExtraData(const uint8_t *data, size_t size) override;
private:
    webm_vpx_t _vpx {};
};

} // namespace mediakit

#endif