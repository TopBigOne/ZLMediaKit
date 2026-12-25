/*
 * Copyright (c) 2016-present The ZLMediaKit project authors. All Rights Reserved.
 *
 * This file is part of ZLMediaKit(https://github.com/ZLMediaKit/ZLMediaKit).
 *
 * Use of this source code is governed by MIT-like license that can be found in the
 * LICENSE file in the root of the source tree. All contributing project authors
 * may be found in the AUTHORS file in the root of the source tree.
 */

#ifndef ZLMEDIAKIT_H265_H
#define ZLMEDIAKIT_H265_H

#include "H264.h"
#include "Extension/Track.h"
#include "Extension/Frame.h"

/*
 * H265(HEVC) 编码插件 —— 帧/Track 定义
 *
 * 在 zl 数据流中的位置：
 *   - H265Frame：一帧 = 一个 NALU（带 00 00 00 01 / 00 00 01 起始码，prefixSize() 记录其长度），
 *     各协议解复用器（RTP/RTMP/TS/MP4 ...）产出、复用器消费的最小单位。
 *   - H265Track：从流里截获 VPS/SPS/PPS，解析出宽高/帧率，生成 SDP、HEVCDecoderConfigurationRecord(extra_data)，
 *     并在关键帧前补发参数集，保证下游任意从 GOP 起点开始的消费者都能解码。
 *   - 插件对象 h265_plugin 定义在 H265.cpp 末尾，经 src/Extension/Factory.cpp 的 REGISTER_CODEC 注册。
 *
 * H265 NALU header 为 2 字节（H264 只有 1 字节）：
 *   | F(1) | Type(6) | LayerId(6) | TID(3) |
 *   F 为 forbidden_zero_bit；Type 位于第 1 字节的 bit6..bit1，所以取类型要 (byte0 >> 1) & 0x3f。
 */
// 从 NALU 首字节取 nal_unit_type（6 bit）
#define H265_TYPE(v) (((uint8_t)(v) >> 1) & 0x3f)

namespace mediakit {

/**
 * H265 帧的通用行为模板：Parent 可以是 FrameImp（自带 buffer，可缓存）或 FrameFromPtr（只引用外部指针，零拷贝）。
 * 所有判断都只看 NALU header（以及 slice header 首 bit），不解析码流内容，代价极低，会在转发路径上被频繁调用。
 */
template<typename Parent>
class H265FrameHelper : public Parent{
public:
    friend class FrameImp;
    friend class toolkit::ResourcePool_l<H265FrameHelper>;
    using Ptr = std::shared_ptr<H265FrameHelper>;

    // nal_unit_type 取值（ITU-T H.265 表 7-1）：
    //   0..31  为 VCL（编码切片），其中 16..23 是 IRAP（随机接入点：BLA/IDR/CRA），即“关键帧”；
    //   32..40 为非 VCL：参数集(VPS/SPS/PPS)、AUD、SEI 等。
    enum {
        NAL_TRAIL_N = 0,
        NAL_TRAIL_R = 1,
        NAL_TSA_N = 2,
        NAL_TSA_R = 3,
        NAL_STSA_N = 4,
        NAL_STSA_R = 5,
        NAL_RADL_N = 6,
        NAL_RADL_R = 7,
        NAL_RASL_N = 8,
        NAL_RASL_R = 9,
        NAL_BLA_W_LP = 16,
        NAL_BLA_W_RADL = 17,
        NAL_BLA_N_LP = 18,
        NAL_IDR_W_RADL = 19,
        NAL_IDR_N_LP = 20,
        NAL_CRA_NUT = 21,
        NAL_RSV_IRAP_VCL22 = 22,
        NAL_RSV_IRAP_VCL23 = 23,

        NAL_VPS = 32,
        NAL_SPS = 33,
        NAL_PPS = 34,
        NAL_AUD = 35,
        NAL_EOS_NUT = 36,
        NAL_EOB_NUT = 37,
        NAL_FD_NUT = 38,
        NAL_SEI_PREFIX = 39,
        NAL_SEI_SUFFIX = 40,
    };

    template<typename ...ARGS>
    H265FrameHelper(ARGS &&...args): Parent(std::forward<ARGS>(args)...) {
        this->_codec_id = CodecH265;
    }

    // 关键帧 = IRAP 切片，且必须是一帧的第一个 slice（decodeAble），
    // 这样多 slice 的 IDR 只有首个 slice 被当作关键帧，避免 GOP 起点被重复判定。
    bool keyFrame() const override {
        auto nal_ptr = (uint8_t *) this->data() + this->prefixSize();
        auto type = H265_TYPE(*nal_ptr);
        // 参考自FFmpeg: IRAP VCL NAL unit types span the range  [AUTO-TRANSLATED:45413c06]
        // Referenced from FFmpeg: IRAP VCL NAL unit types span the range
        // [BLA_W_LP (16), RSV_IRAP_VCL23 (23)].
        return (type >= NAL_BLA_W_LP && type <= NAL_RSV_IRAP_VCL23) && decodeAble() ;
    }

    // 配置帧：VPS/SPS/PPS 三个参数集，H265Track 会截获缓存它们
    bool configFrame() const override {
        auto nal_ptr = (uint8_t *) this->data() + this->prefixSize();
        switch (H265_TYPE(*nal_ptr)) {
            case NAL_VPS:
            case NAL_SPS:
            case NAL_PPS : return true;
            default : return false;
        }
    }

    // 可丢弃帧：AUD/SEI 不影响解码，丢掉不会花屏；这类帧也不参与 dts 生成、不算作“一帧画面”
    bool dropAble() const override {
        auto nal_ptr = (uint8_t *) this->data() + this->prefixSize();
        switch (H265_TYPE(*nal_ptr)) {
            case NAL_AUD:
            case NAL_SEI_SUFFIX:
            case NAL_SEI_PREFIX: return true;
            default: return false;
        }
    }

    // 是否为“一帧画面的起点”：VCL 切片 且 first_slice_segment_in_pic_flag==1。
    // 该 flag 是 slice_segment_header 的第 1 个 bit，紧跟在 2 字节 NALU header 之后，故取 nal_ptr[2] 的最高位。
    // FrameMerger 依赖它把同一帧的多个 slice 合并成一个访问单元。
    bool decodeAble() const override {
        auto nal_ptr = (uint8_t *) this->data() + this->prefixSize();
        auto type = H265_TYPE(*nal_ptr);
        // 多slice情况下, first_slice_segment_in_pic_flag 表示其为一帧的开始  [AUTO-TRANSLATED:0427551b]
        // In the case of multiple slices, first_slice_segment_in_pic_flag indicates the beginning of a frame
        return type >= NAL_TRAIL_N && type <= NAL_RSV_IRAP_VCL23 && (nal_ptr[2] & 0x80);
    }
};

/**
 * 265帧类
 * 265 frame class
 
 * [AUTO-TRANSLATED:9141a4be]
 */
using H265Frame = H265FrameHelper<FrameImp>;

/**
 * 防止内存拷贝的H265类
 * 用户可以通过该类型快速把一个指针无拷贝的包装成Frame类
 * H265 class to prevent memory copying
 * Users can quickly wrap a pointer into a Frame class without copying through this type
 
 * [AUTO-TRANSLATED:44bde991]
 */
using H265FrameNoCacheAble = H265FrameHelper<FrameFromPtr>;

/**
* 265视频通道
 * 265 video channel
 
 * [AUTO-TRANSLATED:27c65a36]
*/
// H265Track：媒体源里代表一路 H265 视频。
//   输入：解复用器产出的 H265Frame（inputFrame），或 SDP/RTMP 配置头（构造函数/setExtraData）。
//   输出：经 VideoTrack::inputFrame 分发给所有复用器（RTSP/RTMP/HLS/MP4...）；
//         同时对外提供 getSdp（RTSP）、getExtraData（RTMP/MP4 的 hvcC）、getConfigFrames（新消费者首帧前补参数集）。
//   内部保存的 _vps/_sps/_pps 都是 **不带起始码** 的裸 NALU。
class H265Track : public VideoTrack {
public:
    using Ptr = std::shared_ptr<H265Track>;

    /**
     * 不指定sps pps构造h265类型的媒体
     * 在随后的inputFrame中获取sps pps
     * Construct a h265 media without specifying sps pps
     * Get sps pps in the subsequent inputFrame
     
     * [AUTO-TRANSLATED:bf86e048]
     */
    H265Track() = default;

    /**
     * 构造h265类型的媒体
     * @param vps vps帧数据
     * @param sps sps帧数据
     * @param pps pps帧数据
     * @param vps_prefix_len 265头长度，可以为3个或4个字节，一般为0x00 00 00 01
     * @param sps_prefix_len 265头长度，可以为3个或4个字节，一般为0x00 00 00 01
     * @param pps_prefix_len 265头长度，可以为3个或4个字节，一般为0x00 00 00 01
     * Construct a h265 media
     * @param vps vps frame data
     * @param sps sps frame data
     * @param pps pps frame data
     * @param vps_prefix_len 265 header length, can be 3 or 4 bytes, generally 0x00 00 00 01
     * @param sps_prefix_len 265 header length, can be 3 or 4 bytes, generally 0x00 00 00 01
     * @param pps_prefix_len 265 header length, can be 3 or 4 bytes, generally 0x00 00 00 01
     
     
     * [AUTO-TRANSLATED:a8c42d9f]
     */
    H265Track(const std::string &vps,const std::string &sps, const std::string &pps,int vps_prefix_len = 4, int sps_prefix_len = 4, int pps_prefix_len = 4);

    bool ready() const override;
    CodecId getCodecId() const override;
    int getVideoWidth() const override;
    int getVideoHeight() const override;
    float getVideoFps() const override;
    bool inputFrame(const Frame::Ptr &frame) override;
    toolkit::Buffer::Ptr getExtraData() const override;
    void setExtraData(const uint8_t *data, size_t size) override;
    bool update() override;
    std::vector<Frame::Ptr> getConfigFrames() const override;

private:
    Sdp::Ptr getSdp(uint8_t payload_type) const override;
    Track::Ptr clone() const override;
    bool inputFrame_l(const Frame::Ptr &frame);
    void insertConfigFrame(const Frame::Ptr &frame);

private:
    // 最近一个非可丢弃帧是否为参数集：若关键帧前流里已自带 VPS/SPS/PPS，就不再重复插入
    bool _latest_is_config_frame = false;
    int _width = 0;
    int _height = 0;
    float _fps = 0;
    std::string _vps; // 不含起始码
    std::string _sps; // 不含起始码
    std::string _pps; // 不含起始码
};

}//namespace mediakit
#endif //ZLMEDIAKIT_H265_H