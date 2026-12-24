/*
 * Copyright (c) 2016-present The ZLMediaKit project authors. All Rights Reserved.
 *
 * This file is part of ZLMediaKit(https://github.com/ZLMediaKit/ZLMediaKit).
 *
 * Use of this source code is governed by MIT-like license that can be found in the
 * LICENSE file in the root of the source tree. All contributing project authors
 * may be found in the AUTHORS file in the root of the source tree.
 */

#ifndef ZLMEDIAKIT_RTPEXT_H
#define ZLMEDIAKIT_RTPEXT_H

/**
 * @file RtpExt.h
 * @brief RTP 头扩展（RTP header extension）的解析、id 改写与构建。
 *
 * 本文件是 zl WebRTC 模块中处理 RTP 头扩展的基础设施，主要职责：
 * - 解析 RFC 8285（取代 RFC 5285）定义的两种扩展元素格式：
 *   one-byte header（扩展头保留字为 0xBEDE）与 two-byte header（保留字高 12bit 为 0x100，低 4bit 为 appbits）；
 * - 按 SDP 中 a=extmap 协商出的「扩展 id <-> URI」映射，把包内扩展 id 翻译为 RtpExtType，
 *   并提供各扩展字段的取值接口：abs-send-time、transport-wide-cc、sdes:mid、
 *   rtp-stream-id / repaired-rtp-stream-id（rid）、audio-level（RFC 6464）、toffset（RFC 5450）、
 *   video-timing、video-content-type、video-orientation、playout-delay、framemarking 等；
 * - 转发 RTP 时把扩展 id 从「来源端的协商 id」原地改写为「目标端的协商 id」，目标端不支持的扩展原地抹成 padding；
 * - 从零构建扩展头（RtpExtBuilder）。
 *
 * RTP 扩展头整体布局（RFC 3550 §5.3.1，位于 RTP 固定头与 CSRC 列表之后）：
 * @verbatim
     0                   1                   2                   3
     0 1 2 3 4 5 6 7 8 9 0 1 2 3 4 5 6 7 8 9 0 1 2 3 4 5 6 7 8 9 0 1
    +-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+
    |  0xBEDE  or  0x100|appbits     |   length (in 32-bit words)    |
    +-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+
    |              extension elements ... + zero padding            |
    +-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+

    one-byte element : | ID (4bit) | L (4bit) | data: L+1 bytes |   ID 1~14 有效，15 保留
    two-byte element : | ID (8bit) | L (8bit) | data: L bytes   |   ID 1~255 有效
    两种格式中值为 0 的字节都是 padding，解析时逐字节跳过。
   @endverbatim
 *
 * 配合文件：
 * - Sdp.h/.cpp：RtcMedia::extmap 提供 a=extmap 协商结果；
 * - WebRtcTransport.cpp：WebRtcTransportImp::onRtp() 解析收到的扩展（取 mid / twcc 序号 / rid），
 *   onBeforeEncryptRtp() 在发送前把源流的扩展 id 改写为与对端协商的 id；
 * - TwccContext.h：使用 transport-cc 扩展中的序号生成 TWCC 反馈；
 * - Rtsp/Rtsp.h：RtpHeader 提供扩展头的定位（getExtSize / getExtReserved / getExtData）。
 */

#include <stdint.h>
#include <map>
#include <string>
#include "Common/macros.h"
#include "Rtsp/Rtsp.h"

namespace mediakit {

/**
 * @brief zl 可识别的 RTP 头扩展列表（X-macro 表）。
 *
 * 每一项为 XX(枚举名, 扩展 URI)，URI 即 SDP 中 a=extmap:<id> <URI> 的 URI 部分。
 * 该表会被展开为：RtpExtType 的枚举值、RtpExt.cpp 中 type<->URI 的双向查找表，以及 getExtName() 的 switch 分支；
 * 新增扩展只需在表中追加一行。各项含义：
 * - ssrc_audio_level：RFC 6464 客户端到混音器的音频电平（1bit V(VAD 标志) + 7bit level，单位 -dBov）；
 * - abs_send_time：webrtc 实验扩展，3 字节、6.18 定点格式的发送绝对时间（秒），约 64s 回绕；
 * - transport_cc：draft-holmer-rmcat-transport-wide-cc-extensions-01 的 16bit transport-wide 序号，供 TWCC 反馈使用；
 * - sdes_mid：BUNDLE 场景下的 MID，标识 RTP 包属于哪个 m-line；
 * - sdes_rtp_stream_id：RtpStreamId（rid），simulcast 时区分同一 m-line 下的不同编码层；
 * - sdes_repaired_rtp_stream_id：RepairedRtpStreamId，RTX 等修复流所修复的原始流 rid；
 * - video_timing：webrtc 实验扩展，帧编码/打包/离开 pacer 等阶段相对采集时间的增量（ms）；
 * - color_space：webrtc 实验扩展，色彩空间信息（本文件未提供解析接口）；
 * - csrc_audio_level：RFC 6465 混音器到客户端的各 CSRC 音频电平（本文件未提供解析接口）；
 * - framemarking：draft-ietf-avtext-framemarking-07，帧起止/关键帧/可丢弃/时域层等标记；
 * - video_content_type：webrtc 实验扩展，0x00 未指定、0x01 屏幕共享；
 * - playout_delay：webrtc 实验扩展，发送端建议接收端采用的最小/最大播放延迟（各 12bit，粒度 10ms）；
 * - video_orientation：3GPP TS 26.114 定义的 CVO（Coordination of Video Orientation），视频旋转/翻转信息；
 * - toffset：RFC 5450 传输时间偏移（24bit，RTP 时间戳单位）；
 * - av1：AV1 RTP 规范的 Dependency Descriptor（本文件未提供解析接口）；
 * - encrypt：RFC 6904 SRTP 头扩展加密（本文件未提供解析接口）。
 * @warning 该宏使用反斜杠续行，宏体内部不能插入任何注释，补充说明请写在此处。
 */
#define RTP_EXT_MAP(XX) \
    XX(ssrc_audio_level,            "urn:ietf:params:rtp-hdrext:ssrc-audio-level") \
    XX(abs_send_time,               "http://www.webrtc.org/experiments/rtp-hdrext/abs-send-time") \
    XX(transport_cc,                "http://www.ietf.org/id/draft-holmer-rmcat-transport-wide-cc-extensions-01") \
    XX(sdes_mid,                    "urn:ietf:params:rtp-hdrext:sdes:mid") \
    XX(sdes_rtp_stream_id,          "urn:ietf:params:rtp-hdrext:sdes:rtp-stream-id") \
    XX(sdes_repaired_rtp_stream_id, "urn:ietf:params:rtp-hdrext:sdes:repaired-rtp-stream-id") \
    XX(video_timing,                "http://www.webrtc.org/experiments/rtp-hdrext/video-timing") \
    XX(color_space,                 "http://www.webrtc.org/experiments/rtp-hdrext/color-space") \
    XX(csrc_audio_level,            "urn:ietf:params:rtp-hdrext:csrc-audio-level") \
    XX(framemarking,                "http://tools.ietf.org/html/draft-ietf-avtext-framemarking-07") \
    XX(video_content_type,          "http://www.webrtc.org/experiments/rtp-hdrext/video-content-type") \
    XX(playout_delay,               "http://www.webrtc.org/experiments/rtp-hdrext/playout-delay") \
    XX(video_orientation,           "urn:3gpp:video-orientation") \
    XX(toffset,                     "urn:ietf:params:rtp-hdrext:toffset") \
    XX(av1,                         "https://aomediacodec.github.io/av1-rtp-spec/#dependency-descriptor-rtp-header-extension") \
    XX(encrypt,                     "urn:ietf:params:rtp-hdrext:encrypt")

/**
 * @brief RTP 头扩展类型（zl 内部编号）。
 *
 * 由 RTP_EXT_MAP 展开生成。枚举值只是 zl 内部编号，与 SDP 中协商的扩展 id 无关，
 * 二者之间的映射由 RtpExtContext 按 a=extmap 维护。底层类型为 uint8_t。
 */
enum class RtpExtType : uint8_t {
    /// 0：padding。既对应 RFC 8285 中值为 0 的填充字节，也用作「未识别 / 无效扩展」的类型值
    padding = 0,
    // 其余枚举值按 RTP_EXT_MAP 中的顺序依次展开：ssrc_audio_level = 1, abs_send_time = 2, ...
#define XX(type, uri) type,
    RTP_EXT_MAP(XX)
#undef XX
};

/// 前置声明：SDP 中的一个 m-line（见 Sdp.h），addExtMap() 从中读取 a=extmap
class RtcMedia;

/**
 * @brief 单个 RTP 头扩展元素的视图，可原地改写其 id 或将其抹成 padding。
 *
 * - 不拷贝数据：_ext 指向 RTP 包内该扩展元素的首字节（ID/L 所在字节），_data/_size 指向其数据部分，
 *   因此对象不能比其引用的 RTP 包内存活得更久（见下方原有说明）。
 * - 构造函数为 private，只能通过 getExtValue()（内部调用 appendExt 模板）批量创建，
 *   或经由 RtpExtContext::getRtpExt() / getExtMap() 获得。
 * - 刚创建时类型为 RtpExtType::padding，需由 RtpExtContext::parseRtpExt() 根据 SDP extmap 映射调用 setType()；
 *   各 getXxx() 取值接口会 CHECK 类型和数据长度，不满足时抛出异常（AssertFailedException）。
 * - 非线程安全；在 zl 中由 WebRtcTransportImp 在其 poller 线程内使用。
 */
// 使用次对象的方法前需保证RtpHeader内存未释放  [AUTO-TRANSLATED:0378877f]
// Ensure that the RtpHeader memory has not been released before using the methods of this object
class RtpExt {
public:
    /// 友元：RtpExt.cpp 中的扩展元素遍历模板（Type 为 RtpExtOneByte / RtpExtTwoByte），需调用私有构造函数
    template<typename Type>
    friend void appendExt(std::map<uint8_t, RtpExt> &ret, uint8_t *ptr, const uint8_t *end);
    /// 友元：RtpExtContext 需要持有默认构造的空对象 _empty_ext
    friend class RtpExtContext;

    /**
     * @brief 解析一个 RTP 包内的全部头扩展元素。
     * @param header 指向 RTP 固定头（不含 RTP over TCP 的 4 字节 interleaved 前缀）
     * @param len RTP 数据报实际长度（字节），含义见下方原有说明
     * @return 以「包内原始扩展 id」为 key 的扩展元素表；以下情况返回空表：
     *         X 位未置、扩展头 4 字节越界、扩展长度为 0 或越界、保留字既非 0xBEDE 也非 0x100x
     * @note 返回的 RtpExt 类型均为 RtpExtType::padding，需调用方按 extmap 映射调用 setType()；
     *       返回的对象引用 header 指向的内存。
     * @warning 单个扩展元素的长度越界时内部 CHECK 失败并抛出异常，由调用方处理。
     */
    // len为rtp数据报实际长度, 用于校验包内声明的扩展长度, 防止堆越界读写
    static std::map<uint8_t/*id*/, RtpExt/*data*/> getExtValue(const RtpHeader *header, size_t len);
    /**
     * @brief 根据扩展 URI 查找扩展类型。
     * @param url SDP a=extmap 中的 URI
     * @return 对应的 RtpExtType；未识别时打印警告并返回 RtpExtType::padding
     */
    static RtpExtType getExtType(const std::string &url);
    /**
     * @brief 根据扩展类型查找其 URI。
     * @param type 扩展类型
     * @return URI 字符串的引用（指向静态表，长期有效）
     * @throw std::invalid_argument 类型不在 RTP_EXT_MAP 中（包括 padding）
     */
    static const std::string& getExtUrl(RtpExtType type);
    /**
     * @brief 获取扩展类型的枚举名，用于日志。
     * @param type 扩展类型
     * @return 枚举名字符串（如 "abs_send_time"）；未识别时返回 "unknown ext type"
     */
    static const char *getExtName(RtpExtType type);

    /**
     * @brief 设置本扩展元素的类型（由 RtpExtContext 根据 extmap 映射得到）。
     * @param type 扩展类型
     */
    void setType(RtpExtType type);
    /**
     * @brief 获取本扩展元素的类型。
     * @return 扩展类型；未设置或已被 clearExt() 清除时为 RtpExtType::padding
     */
    RtpExtType getType() const;
    /**
     * @brief 按类型把扩展内容格式化为可读字符串，用于调试日志。
     * @return 格式化后的字符串；没有专门解析接口的类型输出枚举名 + 数据十六进制
     */
    std::string dumpString() const;

    /**
     * @brief 读取 ssrc-audio-level 扩展（RFC 6464）。
     * @param vad 输出参数，可为 nullptr；返回 V 位（voice activity，发送端认为该包含有语音时为 true）
     * @return 音频电平 0~127，单位 -dBov（0 表示最响，127 表示静音）
     * @warning 类型不是 ssrc_audio_level 或数据长度 < 1 时抛异常
     */
    uint8_t getAudioLevel(bool *vad) const;
    /**
     * @brief 读取 abs-send-time 扩展。
     * @return 24bit 原始值：6.18 定点格式的秒数（高 6bit 为整数秒，低 18bit 为小数），约 64s 回绕，分辨率约 3.8us
     * @warning 类型不匹配或数据长度 < 3 时抛异常
     */
    uint32_t getAbsSendTime() const;
    /**
     * @brief 读取 transport-wide-cc 扩展中的序号。
     * @return 16bit transport-wide 序号（已从网络字节序转换），同一 transport 上所有 SSRC 共用一个递增序列
     * @warning 类型不匹配或数据长度 < 2 时抛异常
     */
    uint16_t getTransportCCSeq() const;
    /**
     * @brief 读取 sdes:mid 扩展。
     * @return MID 字符串（包内为 UTF-8、无结尾 0，这里按数据长度拷贝）
     * @warning 类型不匹配或数据长度 < 1 时抛异常
     */
    std::string getSdesMid() const;
    /**
     * @brief 读取 sdes:rtp-stream-id 扩展（rid），用于 simulcast。
     * @return rid 字符串
     * @warning 类型不匹配或数据长度 < 1 时抛异常
     */
    std::string getRtpStreamId() const;
    /**
     * @brief 读取 sdes:repaired-rtp-stream-id 扩展，即 RTX 等修复流所修复的原始流 rid。
     * @return repaired rid 字符串
     * @warning 类型不匹配或数据长度 < 1 时抛异常
     */
    std::string getRepairedRtpStreamId() const;

    /**
     * @brief 读取 video-timing 扩展（13 字节：1 字节 flags + 6 个 16bit 大端时间增量）。
     * @param flags 输出：标志位，0x01 表示因定时器设置，0x02 表示因帧比平时大而设置
     * @param encode_start 输出：编码开始时刻相对采集时间的增量（ms）
     * @param encode_finish 输出：编码结束时刻的增量（ms）
     * @param packetization_complete 输出：打包完成时刻的增量（ms）
     * @param last_pkt_left_pacer 输出：最后一个包离开 pacer 时刻的增量（ms）
     * @param reserved_net0 输出：保留给网络节点使用的时间戳
     * @param reserved_net1 输出：保留给网络节点使用的时间戳(2)
     * @warning 类型不匹配或数据长度 < 13 时抛异常
     */
    void getVideoTiming(uint8_t &flags,
                        uint16_t &encode_start,
                        uint16_t &encode_finish,
                        uint16_t &packetization_complete,
                        uint16_t &last_pkt_left_pacer,
                        uint16_t &reserved_net0,
                        uint16_t &reserved_net1) const;

    /**
     * @brief 读取 video-content-type 扩展。
     * @return 内容类型：0x00 未指定（与没有该扩展等价），0x01 屏幕共享
     * @warning 类型不匹配或数据长度 < 1 时抛异常
     */
    uint8_t getVideoContentType() const;

    /**
     * @brief 读取 video-orientation（3GPP CVO）扩展，取第 1 字节的低 4bit。
     * @param camera_bit 输出：C 位（bit3），0 前置摄像头，1 后置摄像头
     * @param flip_bit 输出：F 位（bit2），是否水平翻转
     * @param first_rotation 输出：R1 位（bit1），旋转角度高位
     * @param second_rotation 输出：R0 位（bit0），旋转角度低位；(R1,R0) 组合表示 0/90/180/270 度
     * @warning 类型不匹配或数据长度 < 1 时抛异常
     */
    void getVideoOrientation(bool &camera_bit,
                             bool &flip_bit,
                             bool &first_rotation,
                             bool &second_rotation) const;

    /**
     * @brief 读取 playout-delay 扩展（3 字节：12bit MIN + 12bit MAX）。
     * @param min_delay 输出：最小播放延迟原始值，单位 10ms（未换算成 ms）
     * @param max_delay 输出：最大播放延迟原始值，单位 10ms（未换算成 ms）
     * @warning 类型不匹配或数据长度 < 3 时抛异常
     */
    void getPlayoutDelay(uint16_t &min_delay, uint16_t &max_delay) const;

    /**
     * @brief 读取 toffset 扩展（RFC 5450 transmission time offset）。
     * @return 24bit 原始值，单位为 RTP 时间戳时钟；协议中为有符号数，这里未做符号扩展
     * @warning 类型不匹配或数据长度 < 3 时抛异常
     */
    uint32_t getTransmissionOffset() const;

    /**
     * @brief 读取 framemarking 扩展中的 TID（时域层 id，第 1 字节低 3bit）。
     * @return TID，取值 0~7
     * @warning 只支持 3 字节的长格式（用于可分层流），数据长度 < 3 或类型不匹配时抛异常
     */
    uint8_t getFramemarkingTID() const;

    /**
     * @brief 原地改写 RTP 包内本扩展元素的 id（转发时把源端 id 映射为目标端协商的 id）。
     * @param ext_id 新的扩展 id，必须 > 0
     * @note one-byte 格式只能表示 1~14，ext_id >= 15 时无法改写，会打印警告并调用 clearExt() 把整个元素抹成 padding；
     *       two-byte 格式直接写入。
     */
    void setExtId(uint8_t ext_id);
    /**
     * @brief 把 RTP 包内本扩展元素（头 + 数据）全部置 0，变成 padding 字节，接收端解析时会逐字节跳过。
     * @note 调用后 _ext 置空、类型置为 padding，operator bool 返回 false；包长度不变。
     */
    void clearExt();
    /**
     * @brief 本对象是否引用一个有效的扩展元素。
     * @return 默认构造或已 clearExt() 时返回 false
     */
    operator bool () const;

    /**
     * @brief 获取扩展数据部分首地址（不含 ID/L 头）。
     * @return 指向 RTP 包内存的指针
     */
    const char *data() const;
    /**
     * @brief 获取扩展数据部分长度。
     * @return 字节数：one-byte 格式为 L+1（1~16），two-byte 格式为 L（0~255）
     */
    size_t size() const;

private:
    /// 默认构造：不引用任何扩展元素，仅供 RtpExtContext::_empty_ext 使用（_data/_size 未初始化，不应访问）
    RtpExt() = default;
    /**
     * @brief 构造一个引用包内扩展元素的视图。
     * @param ptr 扩展元素首字节（ID/L 所在字节）
     * @param one_byte_ext 是否 one-byte 格式
     * @param str 数据部分首地址
     * @param size 数据部分长度（字节）
     */
    RtpExt(void *ptr, bool one_byte_ext, const char *str, size_t size);
    /**
     * @brief 按下标读取数据字节。
     * @param pos 下标，必须 < size()，否则 CHECK 抛异常
     * @return 数据字节的引用
     */
    const uint8_t& operator[](size_t pos) const;
    /// 把数据部分拷贝为 std::string（用于 mid / rid 等文本类扩展）
    operator std::string() const;

private:
    /// 指向 RTP 包内扩展元素首字节（RtpExtOneByte / RtpExtTwoByte），nullptr 表示无效或已被清除
    void *_ext = nullptr;
    /// 指向扩展数据部分（RTP 包内存，不拥有）；默认构造时未初始化
    const char *_data;
    /// 扩展数据部分长度，单位字节；默认构造时未初始化
    size_t _size;
    /// true：one-byte 格式（0xBEDE）；false：two-byte 格式（0x100x）
    bool _one_byte_ext = true;
    /// 扩展类型，由 setType() 设置，默认 padding（未识别）
    RtpExtType _type = RtpExtType::padding;
};

/**
 * @brief 一个 WebRTC 会话（或一路上游源流）的 RTP 头扩展上下文。
 *
 * 职责：
 * - 记录 SDP a=extmap 协商出的「扩展 id <-> RtpExtType」双向映射（addExtMap）；
 * - 解析单个 RTP 包的扩展并缓存结果，供 getRtpExt() / getExtMap() 查询（parseRtpExt）；
 * - 维护 simulcast 的 ssrc -> rid 映射，并给出当前包所属的 rid（getRid）；
 * - 转发时把扩展 id 从本上下文的映射改写为目标上下文的映射（changeRtpExt）。
 *
 * 持有关系：
 * - WebRtcTransportImp::_rtp_ext_ctx：与对端协商的映射（来自 answer SDP），用于解析收到的 RTP，
 *   同时作为发送时 changeRtpExt() 的目标映射；
 * - MediaTrack::origin_rtp_ext_ctx（shared_ptr）：上游源流（如 RTSP 源 SDP）的映射，
 *   在 WebRtcTransportImp::onBeforeEncryptRtp() 中先 parseRtpExt() 再 changeRtpExt(_rtp_ext_ctx)。
 *
 * 线程模型：非线程安全，只在所属 WebRtcTransportImp 的 poller 线程中使用。
 * @note parseRtpExt() 的结果引用传入的 RTP 包内存，包被释放或复用后不能再使用 getRtpExt() / getExtMap() 的返回值。
 */
class RtpExtContext {
public:
    using Ptr = std::shared_ptr<RtpExtContext>;

    RtpExtContext() = default;
    /**
     * @brief 记录一个 m-line 中全部 a=extmap 的 id 与类型映射。
     * @param media SDP 中的一个 m-line
     * @note 内部使用 emplace，已存在的 id 或类型不会被覆盖（多个 m-line 重复声明时以先加入者为准）；
     *       未识别的 URI 会被映射为 RtpExtType::padding；出现 id > 15 时标记需要 two-byte 格式。
     */
    void addExtMap(const RtcMedia &media);

    /**
     * @brief 预先绑定 simulcast 某个 ssrc 对应的 rid。
     * @param ssrc RTP 或 RTX 的 SSRC
     * @param rid  rid 字符串；用于 SDP 中通过 a=ssrc-group:SIM 给出 ssrc、但 RTP 包内不带 rid 扩展的场景
     */
    void setRid(uint32_t ssrc, const std::string &rid);
    /**
     * @brief 获取最近一次 parseRtpExt() 得到的 rid。
     * @return rid 字符串引用，非 simulcast 时通常为空串
     */
    const std::string &getRid() const;

    /**
     * @brief 解析一个 RTP 包的头扩展，并据此更新当前 rid 与 ssrc -> rid 映射。
     * @param header 指向 RTP 固定头
     * @param len RTP 数据报实际长度（字节），用于防止越界
     * @note 不在本上下文 extmap 中的扩展会被原地 clearExt()（改写了包内容）；
     *       rid 取值优先级：rid 扩展 > repaired-rid 扩展 > 该 ssrc 之前记录 / 预绑定的 rid。
     */
    void parseRtpExt(const RtpHeader *header, size_t len);
    /**
     * @brief 把最近一次 parseRtpExt() 得到的各扩展 id 原地改写为目标上下文中协商的 id。
     * @param to 目标上下文（通常是与对端协商的 WebRtcTransportImp::_rtp_ext_ctx）
     * @note 目标端不支持的扩展类型会被抹成 padding；必须在 parseRtpExt() 之后、RTP 包内存仍有效时调用。
     */
    void changeRtpExt(const RtpExtContext &to);
    /**
     * @brief 获取当前已解析 RTP 包中指定类型的扩展。
     * @param type 扩展类型
     * @return 扩展元素引用；未协商该类型或当前包中没有该扩展时返回内部空对象（operator bool 为 false）
     */
    const RtpExt& getRtpExt(RtpExtType type) const;
    /**
     * @brief 协商的 extmap 中是否存在 > 15 的 id，从而需要 two-byte 格式。
     * @return true 表示需要 two-byte 格式
     */
    bool needTwoBytesExt() const;
    /**
     * @brief 获取当前已解析 RTP 包的全部扩展元素。
     * @return 以包内原始扩展 id 为 key 的扩展表
     */
    const std::map<uint8_t/*id*/, RtpExt/*data*/> &getExtMap() const;
    /**
     * @brief 查询某扩展类型协商的 id。
     * @param type 扩展类型
     * @return 协商的 id（1~255）；未协商时返回 -1
     */
    int getExtId(RtpExtType type) const;

private:
    // 发送rtp时需要修改rtp ext id  [AUTO-TRANSLATED:b92a494b]
    // Modify the rtp ext id when sending rtp
    std::map<RtpExtType, uint8_t> _rtp_ext_type_to_id;
    // 接收rtp时需要修改rtp ext id  [AUTO-TRANSLATED:685e7a01]
    // Modify the rtp ext id when receiving rtp
    std::map<uint8_t, RtpExtType> _rtp_ext_id_to_type;
    /// 协商的 extmap 中是否存在 > 15 的 id（需要 two-byte 格式），由 addExtMap() 设置
    bool _need_two_bytes_ext = false;
    //ssrc --> rid
    /// 由 setRid() 预绑定，或在 parseRtpExt() 中根据包内 rid 扩展学习得到；只增不减
    std::map<uint32_t/*simulcast ssrc*/, std::string/*rid*/> _ssrc_to_rid;

    // 当前解析的rtp的rid
    std::string _rid;
    // 当前解析的rtp的扩展列表
    /// 空扩展对象，getRtpExt() 找不到时返回其引用（_ext 为 nullptr）
    RtpExt _empty_ext;
    /// 最近一次 parseRtpExt() 的解析结果，key 为包内原始扩展 id，value 引用 RTP 包内存
    std::map<uint8_t/*id*/, RtpExt/*data*/> _rtp_ext_map;
};

/**
 * @brief 补充说明：按 RFC 8285 从零拼装一段完整的 RTP 头扩展（含 4 字节扩展头），使用流程为
 *        构造 -> 多次 appendExt() -> build() -> buffer()。
 *
 * 产物布局：[保留字 2 字节][length 2 字节][扩展元素 ...][0 填充至 4 字节对齐]，
 * 可直接拼接在 RTP 固定头（及 CSRC）之后；RTP 头的 X 位需由调用方自行设置。
 * 非线程安全，临时对象使用即可。
 */
// RTP扩展头构建器，用于组装one-byte或two-byte格式的RTP header extension
// RTP extension header builder for assembling one-byte or two-byte format extensions
class RtpExtBuilder {
public:
    /**
     * @brief 构造并写入 4 字节扩展头（保留字 + 待回填的 length）。
     * @param two_byte_ext true 使用 two-byte 格式（保留字 0x1000），false 使用 one-byte 格式（保留字 0xBEDE）
     */
    explicit RtpExtBuilder(bool two_byte_ext);

    /**
     * @param id 扩展 id；one-byte 格式下应为 1~14，two-byte 格式下为 1~255（内部不做范围校验）
     * @param data 扩展数据；size > 0 时必须有效
     * @param size 数据长度（字节）；one-byte 格式下应为 1~16（size 为 0 时整项被跳过），two-byte 格式下为 0~255
     * @warning 实际代码只判断 id == 0 时跳过，并不检查 data 是否为空（与下方原有说明不完全一致）；
     *          one-byte 格式下 size > 16 或 id >= 15 会写出错误的 ID/L 字节，调用方需自行保证。
     */
    // 追加一个扩展项，id为0或data为空时跳过
    // Append an extension item, skipped when id is 0 or data is null
    void appendExt(uint8_t id, const char *data, uint8_t size);

    /**
     * @note 只能调用一次；build() 之后不应再调用 appendExt()，否则填充字节会夹在扩展元素中间、length 也不会更新。
     */
    // 完成构建：填充padding并对齐到4字节边界，回填ext length字段
    // Finalize: pad to 4-byte boundary and fill in the ext length field
    void build();

    /**
     * @return 扩展头完整字节串的引用，生命周期与本对象相同
     */
    // 获取构建后的ext buffer（需在build()之后调用）
    // Get the built ext buffer (call after build())
    const std::string &buffer() const;

private:
    /// 是否使用 two-byte 格式
    bool _two_byte_ext;
    /// 正在构建的扩展头字节串（前 4 字节为保留字与 length）
    std::string _buffer;
};

} //namespace mediakit
#endif //ZLMEDIAKIT_RTPEXT_H
