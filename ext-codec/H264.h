/*
 * Copyright (c) 2016-present The ZLMediaKit project authors. All Rights Reserved.
 *
 * This file is part of ZLMediaKit(https://github.com/ZLMediaKit/ZLMediaKit).
 *
 * Use of this source code is governed by MIT-like license that can be found in the
 * LICENSE file in the root of the source tree. All contributing project authors
 * may be found in the AUTHORS file in the root of the source tree.
 */

#ifndef ZLMEDIAKIT_H264_H
#define ZLMEDIAKIT_H264_H

#include "Extension/Frame.h"
#include "Extension/Track.h"

/*
 * H264 编码插件概述（zl ext-codec）
 *
 * 本头文件定义 H264 在 zl 内部的两个核心抽象：
 *   - H264FrameHelper<Parent>：一帧 H264 NALU（内部统一为 Annex-B 格式，即 "00 00 00 01" 或 "00 00 01" 起始码 + NALU），
 *     负责根据 NALU type 回答 keyFrame/configFrame/dropAble/decodeAble 等问题，供 GOP 缓存、合帧、封装器使用；
 *   - H264Track：一路 H264 视频轨道，缓存 SPS/PPS，解析出宽高/帧率，生成 SDP 与 extra_data（AVCDecoderConfigurationRecord），
 *     并在关键帧前自动补 SPS/PPS。
 *
 * 数据流中的位置：
 *   RTSP/RTP  --H264RtpDecoder-->  H264Frame  --H264Track::inputFrame-->  MediaSink/MultiMediaSourceMuxer
 *   RTMP/FLV  --H264RtmpDecoder->  H264Frame  ----^                                   |
 *                                                    各协议封装器 <-- H264RtpEncoder / H264RtmpEncoder <--+
 * 插件入口是 H264.cpp 末尾的 h264_plugin（CodecPlugin），由 src/Extension/Factory.cpp 的 REGISTER_CODEC 注册。
 *
 * NALU header（1 字节）位域，H.264 7.3.1：
 *   +---------------+
 *   |0|1|2|3|4|5|6|7|
 *   +-+-+-+-+-+-+-+-+
 *   |F|NRI|  Type   |   F: forbidden_zero_bit；NRI: nal_ref_idc（重要性）；Type: nal_unit_type（低 5 位）
 *   +---------------+
 */
// 取 NALU header 低 5 位得到 nal_unit_type
#define H264_TYPE(v) ((uint8_t)(v) & 0x1F)

namespace mediakit{

/**
 * 按 Annex-B 起始码把一段可能粘连了多个 NALU 的数据切成单个 NALU。
 * @param ptr    数据起始（指向第一个 NALU 的起始码）
 * @param len    数据总长
 * @param prefix 第一个 NALU 起始码长度（3 或 4，也可能为 0）
 * @param cb     每个 NALU 回调一次：(含起始码的指针, 含起始码的长度, 该 NALU 起始码长度)
 */
void splitH264(const char *ptr, size_t len, size_t prefix, const std::function<void(const char *, size_t, size_t)> &cb);
// 探测数据开头的 Annex-B 起始码长度：00 00 00 01 返回 4，00 00 01 返回 3，否则 0
size_t prefixSize(const char *ptr, size_t len);

/**
 * H264 帧通用实现：Parent 可以是 FrameImp（自带 buffer，可缓存）或 FrameFromPtr（仅引用外部指针，零拷贝）。
 * 所有判断都基于“跳过起始码后的第一个字节”即 NALU header，所以要求一个 Frame 只承载一个 NALU
 * （粘连的多 NALU 数据需先经 splitH264 切分，见 H264Track::inputFrame）。
 */
template<typename Parent>
class H264FrameHelper : public Parent{
public:
    friend class FrameImp;
    friend class toolkit::ResourcePool_l<H264FrameHelper>;
    using Ptr = std::shared_ptr<H264FrameHelper>;

    // 只列出 zl 关心的 nal_unit_type；2~4 是数据分区（Data Partitioning）切片，实际流里几乎见不到
    enum {
        NAL_IDR = 5, // IDR 图像的切片：解码器在此清空参考帧，可作为随机接入点
        NAL_SEI = 6, // 补充增强信息，不影响解码
        NAL_SPS = 7, // 序列参数集：宽高、profile/level、VUI 帧率等
        NAL_PPS = 8, // 图像参数集
        NAL_AUD = 9, // 访问单元分隔符，仅做分隔用
        NAL_B_P = 1, // 非 IDR 图像的切片（P/B，也可能是非 IDR 的 I 切片）
    };

    template<typename ...ARGS>
    H264FrameHelper(ARGS &&...args): Parent(std::forward<ARGS>(args)...) {
        this->_codec_id = CodecH264;
    }

    // 关键帧 = IDR 切片且是一帧的第一个 slice（多 slice 时只把首个 slice 视为关键帧，避免 GOP 被重复切分）
    bool keyFrame() const override {
        auto nal_ptr = (uint8_t *) this->data() + this->prefixSize();
        return H264_TYPE(*nal_ptr) == NAL_IDR && decodeAble();
    }

    // SPS/PPS 属于配置帧：GOP 缓存、RTP/RTMP 封装会单独保存它们，并在关键帧前重新插入
    bool configFrame() const override {
        auto nal_ptr = (uint8_t *) this->data() + this->prefixSize();
        switch (H264_TYPE(*nal_ptr)) {
            case NAL_SPS:
            case NAL_PPS: return true;
            default: return false;
        }
    }

    // SEI/AUD 丢掉也不影响解码：不参与 dts 生成、不影响合帧时“上一帧是否是配置帧”的判断
    bool dropAble() const override {
        auto nal_ptr = (uint8_t *) this->data() + this->prefixSize();
        switch (H264_TYPE(*nal_ptr)) {
            case NAL_SEI:
            case NAL_AUD: return true;
            default: return false;
        }
    }

    /*
     * “可解码帧”= 一帧图像的第一个 slice，FrameMerger 用它判断访问单元(AU)的边界。
     * slice header 第一个语法元素是 ue(v) 编码的 first_mb_in_slice：
     * 值为 0 时 Exp-Golomb 编码就是单个比特 '1'，所以 NALU header 后第一个字节最高位为 1
     * 等价于 first_mb_in_slice == 0，即该 slice 是图像的起始 slice。
     */
    bool decodeAble() const override {
        auto nal_ptr = (uint8_t *) this->data() + this->prefixSize();
        auto type = H264_TYPE(*nal_ptr);
        // 多slice情况下, first_mb_in_slice 表示其为一帧的开始  [AUTO-TRANSLATED:80e88e88]
        // // In the case of multiple slices, first_mb_in_slice indicates the start of a frame
        return type >= NAL_B_P && type <= NAL_IDR && (nal_ptr[1] & 0x80);
    }
};

/**
 * 264帧类
 * 264 frame class
 
 * [AUTO-TRANSLATED:342ccb1e]
 */
using H264Frame = H264FrameHelper<FrameImp>;

/**
 * 防止内存拷贝的H264类
 * 用户可以通过该类型快速把一个指针无拷贝的包装成Frame类
 * H264 class that prevents memory copying
 * Users can quickly wrap a pointer into a Frame class without copying using this type
 
 * [AUTO-TRANSLATED:ff9be1c8]
 */
using H264FrameNoCacheAble = H264FrameHelper<FrameFromPtr>;

/**
 * 264视频通道
 * 264 video channel
 
 * [AUTO-TRANSLATED:6936e76d]
 */
/*
 * H264Track 在数据流里的职责：
 *   - 作为 MediaSink 的一路 Track，所有 H264 帧都会经过 inputFrame；
 *   - 从帧流或 SDP(sprop-parameter-sets) 或 RTMP/MP4 extra_data 中提取并缓存 SPS/PPS（不含起始码），
 *     SPS/PPS 都拿到后 ready() 为 true，下游复用器才会开始工作；
 *   - 解析 SPS 得到宽高/帧率；
 *   - 保证每个关键帧前都有 SPS/PPS（insertConfigFrame），便于播放器从任意 GOP 开始解码；
 *   - 对外提供 getSdp()/getExtraData()/getConfigFrames() 给 RTSP、RTMP/FLV、MP4 等封装使用。
 */
class H264Track : public VideoTrack {
public:
    using Ptr = std::shared_ptr<H264Track>;

    /**
     * 不指定sps pps构造h264类型的媒体
     * 在随后的inputFrame中获取sps pps
     * Construct a media of h264 type without specifying sps pps
     * Get sps pps in the subsequent inputFrame
     
     * [AUTO-TRANSLATED:84d01c7f]
     */
    H264Track() = default;

    /**
     * 构造h264类型的媒体
     * @param sps sps帧数据
     * @param pps pps帧数据
     * @param sps_prefix_len 264头长度，可以为3个或4个字节，一般为0x00 00 00 01
     * @param pps_prefix_len 264头长度，可以为3个或4个字节，一般为0x00 00 00 01
     * Construct a media of h264 type
     * @param sps sps frame data
     * @param pps pps frame data
     * @param sps_prefix_len 264 header length, can be 3 or 4 bytes, generally 0x00 00 00 01
     * @param pps_prefix_len 264 header length, can be 3 or 4 bytes, generally 0x00 00 00 01
     
     
     * [AUTO-TRANSLATED:702c1433]
     */
    H264Track(const std::string &sps, const std::string &pps, int sps_prefix_len = 4, int pps_prefix_len = 4);

    bool ready() const override;
    CodecId getCodecId() const override;
    int getVideoHeight() const override;
    int getVideoWidth() const override;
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

    bool latestIsConfigFrame();

private:
    // 最近输入的非可丢弃帧中是否刚收到过 SPS/PPS：两者都为 true 说明源流自己已在关键帧前带了配置帧，无需再补
    bool _latest_is_pps = false;
    bool _latest_is_sps = false;
    int _width = 0;
    int _height = 0;
    float _fps = 0;
    // 缓存的 SPS/PPS 均不含起始码，首字节就是 NALU header
    std::string _sps;
    std::string _pps;
};

// 由裸 SPS/PPS（不含起始码）构造一个带 4 字节起始码的配置帧，dts/index 跟随所插入的关键帧
template <typename FrameType>
Frame::Ptr createConfigFrame(const std::string &data, uint64_t dts, int index) {
    auto frame = FrameImp::create<FrameType>();
    frame->_prefix_size = 4;
    frame->_buffer.assign("\x00\x00\x00\x01", 4);
    frame->_buffer.append(data);
    frame->_dts = dts;
    frame->setIndex(index);
    return frame;
}

}//namespace mediakit

#endif //ZLMEDIAKIT_H264_H
