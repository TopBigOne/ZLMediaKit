/*
 * Copyright (c) 2016-present The ZLMediaKit project authors. All Rights Reserved.
 *
 * This file is part of ZLMediaKit(https://github.com/ZLMediaKit/ZLMediaKit).
 *
 * Use of this source code is governed by MIT-like license that can be found in the
 * LICENSE file in the root of the source tree. All contributing project authors
 * may be found in the AUTHORS file in the root of the source tree.
 */

#ifndef ZLMEDIAKIT_AV1_H
#define ZLMEDIAKIT_AV1_H

#include "Extension/Frame.h"
#include "Extension/Track.h"
#include "aom-av1.h"

/*
 * AV1 编码插件：帧 / Track 定义
 *
 * AV1 码流由一个个 OBU(Open Bitstream Unit) 组成，zl 内部流转的 AV1 帧采用
 * "Low Overhead Bitstream Format"：每个 OBU 都带 obu_size 字段(obu_has_size_field=1)，
 * 一个 Frame 对应一个时间单元(Temporal Unit, TU)，即同一时刻的全部 OBU。
 *
 * OBU header (1 字节，可选再跟 1 字节 extension):
 *    0 1 2 3 4 5 6 7
 *   +-+-+-+-+-+-+-+-+
 *   |F| type  |X|S|-|   F=forbidden(0)  type=obu_type  X=has_extension  S=has_size_field
 *   +-+-+-+-+-+-+-+-+
 *   | T |  S  | rsv |   extension: temporal_id(3) spatial_id(2)，用于 SVC 分层
 *   +-+-+-+-+-+-+-+-+
 * 随后若 S=1 则为 leb128 编码的 obu_size，再后是 payload。
 *
 * 数据流角色：
 *   - AV1Frame / AV1FrameNoCacheAble：AV1 帧对象，RTP/RTMP 解码器产出、编码器消费；
 *   - AV1Track：从帧里解析 Sequence Header 得到宽高，并维护 AV1CodecConfigurationRecord(av1C)，
 *     供 RTMP/MP4 等需要 extra data 的封装使用。
 */
namespace mediakit {

template <typename Parent>
class AV1FrameHelper : public Parent {
public:
    friend class FrameImp;
    //friend class toolkit::ResourcePool_l<Av1FrameHelper>;
    using Ptr = std::shared_ptr<AV1FrameHelper>;

    template <typename... ARGS>
    AV1FrameHelper(ARGS &&...args)
        : Parent(std::forward<ARGS>(args)...) {
        this->_codec_id = CodecAV1;
    }

    /**
     * 关键帧判断：跳过开头的 Temporal Delimiter(2)/Metadata(5)/Padding(15) OBU，
     * 第一个其他 OBU 的 obu_type(bit3~6) 等于 1(OBU_SEQUENCE_HEADER) 即视为关键帧。
     * 原因：编码器在随机接入点(关键帧)前都会重复发送 Sequence Header，解码器拿到它才能开始解码，
     * 因此"以 Sequence Header 开头的 TU"就是可作为 GOP 起点的帧；这样不必深入解析 frame header 的 frame_type。
     * 被跳过的 OBU 必须带 obu_size 才能定位下一个 OBU；空帧或数据不足返回 false。
     */
    bool keyFrame() const override {
        auto ptr = (const uint8_t *) this->data() + this->prefixSize();
        auto end = (const uint8_t *) this->data() + this->size();
        while (ptr < end) {
            uint8_t header = *ptr++;
            int type = (header & 0x78) >> 3;
            if (type == 1) {
                return true;
            }
            if (type != 2 && type != 5 && type != 15) {
                return false;
            }
            if (header & 0x04) {
                // extension header
                ++ptr;
            }
            if (!(header & 0x02)) {
                // 无 obu_size，无法定位下一个 OBU
                return false;
            }
            // leb128 obu_size，最多 8 字节
            uint64_t obu_size = 0;
            bool done = false;
            for (int i = 0; i < 8 && ptr < end; ++i) {
                uint8_t byte = *ptr++;
                obu_size |= uint64_t(byte & 0x7F) << (7 * i);
                if (!(byte & 0x80)) {
                    done = true;
                    break;
                }
            }
            if (!done || obu_size > (uint64_t)(end - ptr)) {
                return false;
            }
            ptr += obu_size;
        }
        return false;
    }
    // Sequence Header 与图像数据在同一个 TU 内一起传输，不存在单独的"配置帧"
    bool configFrame() const override { return false; }
    bool dropAble() const override { return false; }
    bool decodeAble() const override { return true; }
};

/// Av1 帧类
using AV1Frame = AV1FrameHelper<FrameImp>;
using AV1FrameNoCacheAble = AV1FrameHelper<FrameFromPtr>;

/**
 * AV1视频通道
 * - inputFrame：每帧尝试解析 Sequence Header，更新宽高与 av1C 上下文；
 * - getExtraData/setExtraData：AV1CodecConfigurationRecord(av1C) 的序列化/反序列化，
 *   结构为 4 字节固定头(marker|version=0x81, seq_profile|seq_level_idx, 标志位...,
 *   initial_presentation_delay) + configOBUs(通常就是 Sequence Header OBU)。
 * 宽高初始为 0，由收到的首个 Sequence Header 填充。
 */
class AV1Track : public VideoTrackImp {
public:
    using Ptr = std::shared_ptr<AV1Track>;

    AV1Track() : VideoTrackImp(CodecAV1, 0, 0, 0) {}

    Track::Ptr clone() const override;

    bool inputFrame(const Frame::Ptr &frame) override;
    toolkit::Buffer::Ptr getExtraData() const override;
    void setExtraData(const uint8_t *data, size_t size) override;
protected:
    // media-server 的 av1C 上下文：保存 av1C 字段、configOBUs(data/bytes) 以及解析出的宽高
    aom_av1_t _context {};
};

} // namespace mediakit

#endif