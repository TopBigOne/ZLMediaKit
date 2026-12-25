#ifndef ZLMEDIAKIT_VP9_H
#define ZLMEDIAKIT_VP9_H

#include "Extension/Frame.h"
#include "Extension/Track.h"
#include "webm-vpx.h"

/*
 * VP9 编码插件：帧 / Track 定义
 *
 * VP9 帧无起始码，以 uncompressed header 开头(profile 0~2 时位布局)：
 *   byte0: frame_marker(2bit,=0b10) | profile_low | profile_high | show_existing_frame |
 *          frame_type(0=关键帧) | show_frame | error_resilient_mode
 *   关键帧随后是 24bit 同步码 0x49 0x83 0x42，再后是色彩配置与宽高。
 *   profile 3 在 profile_high 后多一个 reserved_zero 位，其后字段(含同步码)整体后移 1bit。
 * 一个 zl 帧可能是 superframe(多个 VP9 帧 + 末尾索引)，判断关键帧时只看第一个子帧。
 *
 * 数据流角色：VP9Frame 由 RTP/RTMP 解码器产出；VP9Track 从关键帧中解析宽高并生成 vpcC。
 */
namespace mediakit {
template <typename Parent>
class VP9FrameHelper : public Parent {
public:
    friend class FrameImp;
    //friend class toolkit::ResourcePool_l<VP9FrameHelper>;
    using Ptr = std::shared_ptr<VP9FrameHelper>;

    template <typename... ARGS>
    VP9FrameHelper(ARGS &&...args)
        : Parent(std::forward<ARGS>(args)...) {
        this->_codec_id = CodecVP9;
    }

    /**
     * 关键帧：profile 0~2 时掩码 0xCC 取 frame_marker(bit7~6)、show_existing_frame(bit3)、frame_type(bit2)，
     * 要求 marker=0b10、非重复显示帧、frame_type=0(KEY_FRAME)，并校验同步码 49 83 42。
     * profile 3(profile_low=profile_high=1) 在 profile 后多一个 reserved_zero 位，后续字段整体后移 1bit：
     * 掩码 0xCE 取 marker、reserved_zero(bit3)、show_existing_frame(bit2)、frame_type(bit1)，
     * error_resilient_mode 落在 byte1 最高位，同步码从 byte1 的 bit6 开始，跨 byte1~4。
     */
    bool keyFrame() const override {
        auto ptr = (uint8_t *) this->data() + this->prefixSize();
        int size = this->size() - this->prefixSize();
        if (size < 4) {
            return false;
        }
        if ((*ptr & 0x30) == 0x30) {
            // profile 3
            if (size < 5 || (*ptr & 0xCE) != 0x80) {
                return false;
            }
            uint32_t bits = ((uint32_t)ptr[1] << 24) | ((uint32_t)ptr[2] << 16) | ((uint32_t)ptr[3] << 8) | ptr[4];
            return ((bits >> 7) & 0xFFFFFF) == 0x498342;
        }
        return (*ptr & 0xCC) == 0x80 && ptr[1] == 0x49 && ptr[2] == 0x83 && ptr[3] == 0x42;
    }
    bool configFrame() const override { return false; }
    bool dropAble() const override { return false; }
    bool decodeAble() const override { return true; }
};

/// VP9 帧类
using VP9Frame = VP9FrameHelper<FrameImp>;
using VP9FrameNoCacheAble = VP9FrameHelper<FrameFromPtr>;

/**
 * VP9视频通道：关键帧时通过 media-server 解析宽高并刷新 vpcC(extra data)
 */
class VP9Track : public VideoTrackImp {
public:
    VP9Track() : VideoTrackImp(CodecVP9) {};

    Track::Ptr clone() const override { return std::make_shared<VP9Track>(*this); }

    bool inputFrame(const Frame::Ptr &frame) override;
    toolkit::Buffer::Ptr getExtraData() const override;
    void setExtraData(const uint8_t *data, size_t size) override;
private:
    webm_vpx_t _vpx {};
};

} // namespace mediakit

#endif