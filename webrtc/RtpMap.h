/*
 * Copyright (c) 2016-present The ZLMediaKit project authors. All Rights Reserved.
 *
 * This file is part of ZLMediaKit(https://github.com/ZLMediaKit/ZLMediaKit).
 *
 * Use of this source code is governed by MIT-like license that can be found in the
 * LICENSE file in the root of the source tree. All contributing project authors
 * may be found in the AUTHORS file in the root of the source tree.
 */

#ifndef ZLMEDIAKIT_RTPMAP_H
#define ZLMEDIAKIT_RTPMAP_H

/**
 * @file RtpMap.h
 * @brief WebRTC 生成 offer SDP 时使用的"本端编码能力模板"：payload type、编码名、时钟频率和默认 fmtp 参数。
 *
 * 本文件定义一组轻量的描述类，每个对象对应 offer SDP 中一组
 * `a=rtpmap:<pt> <encoding name>/<clock rate>` 加 `a=fmtp:<pt> <参数列表>`（RFC 8866 §6.6 / §6.15）。
 * 目前只有 Sdp.cpp 中的 RtcConfigure::createMediaOfferEach() 使用：它在一个函数内 static 的
 * multimap<CodecId, RtpMap::Ptr> 里登记全部候选编码（PCMU/PCMA/opus/AAC、H264/H265/AV1/VP8/VP9），
 * 再按 RtcConfigure 的偏好编码顺序（配置项 rtc.preferredCodecA / rtc.preferredCodecV）
 * 把它们转换成 RtcCodecPlan，写进 offer 的 m-line。视频编码还会自动追加 pt+1 的 rtx plan。
 *
 * 各编码 fmtp 参数的依据：
 * - H264：RFC 6184 §8.1（profile-level-id、packetization-mode、level-asymmetry-allowed）
 * - H265：RFC 7798 §7.1（profile-id、tier-flag、level-id）
 * - VP9 ：VP9 RTP payload 规范中的 profile-id
 * - AV1 ：AV1 RTP 规范（见 AV1RtpMap 的说明）
 *
 * 本文件只描述本端能力，不参与解析对端 SDP；解析结果保存在 Sdp.h 的 SdpAttrRtpMap / SdpAttrFmtp / RtcCodecPlan 中。
 */

#include <set>
#include <map>
#include <string>
#include <vector>
#include <memory>
#include <iostream>
#include <iomanip>
#include <cassert>
#include "Extension/Frame.h"

namespace mediakit {

/**
 * @brief 本端一种编码能力的抽象描述，对应 offer SDP 中一条 a=rtpmap 和可选的 a=fmtp。
 *
 * 示例（offer.sdp 中的写法）：
 * @code
 * a=rtpmap:102 H264/90000
 * a=fmtp:102 level-asymmetry-allowed=1;packetization-mode=1;profile-level-id=42001f
 * @endcode
 *
 * - 创建与持有：由 RtcConfigure::createMediaOfferEach()（Sdp.cpp）在函数内 static 的 multimap 中一次性
 *   创建（onceToken 保证只初始化一次），以 shared_ptr 形式常驻到进程退出。
 * - 线程模型：初始化完成后只读，多线程同时读取是安全的。
 * - 子类在构造函数中填好 _fmtp；基类只保存公共字段。
 * - 注意：本类不记录声道数，所以由它生成的音频 RtcCodecPlan 的 channel 为 0，a=rtpmap 不带 "/<channels>"
 *   （RTSP 转发场景下会被 RtcConfigure::_rtsp_audio_plan 覆盖）。
 */
class RtpMap {
public:
    /// 智能指针类型，模板表中以 shared_ptr 保存
    using Ptr = std::shared_ptr<RtpMap>;
    /**
     * @brief 构造编码模板
     * @param code_name  SDP 中的编码名（encoding name），如 "H264"、"opus"、"PCMA"、"mpeg4-generic"
     * @param payload    RTP payload type，取值 0~127；0~95 为 RFC 3551 静态分配，96~127 为动态分配
     * @param clock_rate RTP 时间戳时钟频率，单位 Hz；视频固定 90000，音频通常等于采样率（opus 为 48000）
     */
    RtpMap(std::string code_name, uint8_t payload, uint32_t clock_rate)
        : _code_name(std::move(code_name))
        , _payload(payload)
        , _clock_rate(clock_rate) {}
    virtual ~RtpMap() = default;

    /**
     * @brief 获取该编码所属的媒体类型
     * @return TrackVideo 或 TrackAudio，由子类 VideoRtpMap / AudioRtpMap 决定；
     *         createMediaOfferEach() 据此决定是否追加视频 rtx plan
     */
    virtual TrackType getType() = 0;

    /**
     * @brief 获取默认 fmtp 参数表
     * @return key -> value 的映射（区分大小写、按 key 字典序排列），value 为空表示只有参数名没有取值
     */
    const std::map<std::string /*key*/, std::string /*value*/> &getFmtp() const { return _fmtp; }

    /**
     * @brief 获取 SDP 编码名
     * @return a=rtpmap 中的 encoding name，如 "H264"
     */
    const std::string &getCodeName() const { return _code_name; }
    /**
     * @brief 获取 RTP payload type
     * @return payload type，取值 0~127
     */
    uint8_t getPayload() const { return _payload; }
    /**
     * @brief 获取 RTP 时钟频率
     * @return 时钟频率，单位 Hz
     */
    uint32_t getClockRate() const { return _clock_rate; }

protected:
    /// 默认 fmtp 参数（a=fmtp:<pt> 之后的 key=value 列表），由子类构造函数填充
    std::map<std::string /*key*/, std::string /*value*/> _fmtp;
    /// SDP 编码名（encoding name），大小写按 SDP 惯例书写，如 "H264"、"opus"
    std::string _code_name;
    /// RTP payload type，取值 0~127
    uint8_t _payload;
    /// RTP 时钟频率，单位 Hz
    uint32_t _clock_rate;
};

/**
 * @brief 视频编码模板基类，getType() 固定返回 TrackVideo。
 *
 * 不带任何 fmtp 的视频编码（如 VP8）可以直接实例化本类；需要 fmtp 的编码请使用
 * H264RtpMap / H265RtpMap / VP9RtpMap / AV1RtpMap 等子类。
 */
class VideoRtpMap : public RtpMap {
public:
    /**
     * @brief 构造视频编码模板
     * @param code_name  SDP 编码名，如 "VP8"
     * @param payload    RTP payload type（动态范围 96~127，AV1 示例使用 35）
     * @param clock_rate 时钟频率，视频固定 90000 Hz
     */
    VideoRtpMap(std::string code_name, uint8_t payload, uint32_t clock_rate)
        : RtpMap(std::move(code_name), payload, clock_rate) {};

    /// @return 固定返回 TrackVideo
    TrackType getType() override { return TrackVideo; }
};

/**
 * @brief 音频编码模板，getType() 固定返回 TrackAudio。
 *
 * 当前登记的音频模板（见 Sdp.cpp createMediaOfferEach）：
 * PCMU/0/8000、PCMA/8/8000、opus/111/48000、mpeg4-generic/112/48000，均不带 fmtp。
 */
class AudioRtpMap : public RtpMap {
public:
    /**
     * @brief 构造音频编码模板
     * @param code_name  SDP 编码名，如 "opus"、"PCMA"
     * @param payload    RTP payload type；PCMU=0、PCMA=8 为 RFC 3551 静态 pt
     * @param clock_rate 时钟频率，单位 Hz（G.711 为 8000，opus 为 48000）
     */
    AudioRtpMap( std::string code_name, uint8_t payload, uint32_t clock_rate)
       : RtpMap(std::move(code_name), payload, clock_rate) {};

    /// @return 固定返回 TrackAudio
    TrackType getType() override { return TrackAudio; };
};

/**
 * H264_PROFILE_IDC_MAP：H.264 profile_idc 的 X-macro 表，每项为 XX(枚举名, profile_idc 数值, 名称字符串)。
 * 数值来自 ITU-T H.264 Annex A，即 SPS 中的 profile_idc：
 * - 66  Baseline
 * - 77  Main
 * - 100 High
 * - 110 High 10
 * - 122 High 4:2:2
 * - 244 High 4:4:4 Predictive
 * 它是 RFC 6184 中 profile-level-id 的第 1 个字节（2 个十六进制字符）。下面的 H264ProfileIdc 枚举由它展开。
 * 注意：宏定义的最后一行以反斜杠结尾，紧随其后的空行也属于宏体。
 */
#define H264_PROFILE_IDC_MAP(XX) \
    XX(PROFILE_H264_BASELINE,  66,  "baseline")      \
    XX(PROFILE_H264_MAIN,      77,  "main")          \
    XX(PROFILE_H264_HIGH,      100, "high")          \
    XX(PROFILE_H264_HIGH10,    110, "high10")        \
    XX(PROFILE_H264_HIGH422,   122, "high422")       \
    XX(PROFILE_H264_HIGH444,   244, "high444")       \

/**
 * @brief H.264 profile_idc 枚举，由 H264_PROFILE_IDC_MAP 展开为 PROFILE_H264_BASELINE = 66 等枚举值。
 *
 * 用于 H264RtpMap 生成 profile-level-id 的 profile_idc 字节。
 */
typedef enum {
    /// 无效值
    H264ProfileIdcInvalid = -1,
    // 以下由 X-macro 展开：PROFILE_H264_BASELINE(66)、PROFILE_H264_MAIN(77)、PROFILE_H264_HIGH(100)、
    // PROFILE_H264_HIGH10(110)、PROFILE_H264_HIGH422(122)、PROFILE_H264_HIGH444(244)
#define XX(name, value, str) name = value,
    H264_PROFILE_IDC_MAP(XX)
#undef XX
    /// 哨兵值，等于最后一个枚举值加 1（245），不是合法的 profile_idc
    H264ProfileIdcMax
} H264ProfileIdc;

/**
 * H264_PROFILE_LEVEL_MAP：H.264 level_idc 的 X-macro 表，每项为 XX(level_idc)。
 * level_idc = level × 10，例如 31 表示 Level 3.1，51 表示 Level 5.1（ITU-T H.264 Annex A）。
 * 它是 RFC 6184 profile-level-id 的第 3 个字节。下面的 H264ProfileLevel 枚举由它展开。
 */
#define H264_PROFILE_LEVEL_MAP(XX) \
    XX(10) \
    XX(20) \
    XX(30) \
    XX(31) \
    XX(40) \
    XX(41) \
    XX(50) \
    XX(51)

/**
 * @brief H.264 level_idc 枚举，由 H264_PROFILE_LEVEL_MAP 展开为 H264_PROFILE_LEVEL_31 = 31 等枚举值。
 */
typedef enum {
    /// 无效值
    H264ProfileLevelInvalid = -1,
    // 以下由 X-macro 展开：H264_PROFILE_LEVEL_10/20/30/31/40/41/50/51，数值等于 level_idc
#define XX(value) H264_PROFILE_LEVEL_##value = value,
    H264_PROFILE_LEVEL_MAP(XX)
#undef XX
    /// 哨兵值，等于最后一个枚举值加 1（52），不是合法的 level_idc
    H264ProfileLevelMax
} H264ProfileLevel;

/**
 * @brief H.264 编码模板，构造时按 RFC 6184 §8.1 生成默认 fmtp。
 *
 * 生成的 fmtp 示例（profile_idc = 66 即 Baseline 时）：
 * @code
 * a=fmtp:102 level-asymmetry-allowed=1;packetization-mode=1;profile-level-id=42001f
 * @endcode
 * - level-asymmetry-allowed=1：允许收发两个方向使用不同的 level。
 * - packetization-mode=1：Non-Interleaved 模式，允许 Single NAL、STAP-A、FU-A 打包。
 * - profile-level-id：3 个字节的十六进制串，依次为 profile_idc、profile-iop（约束标志位）、level_idc。
 *   本类固定 profile-iop = 0x00、level_idc = 31（Level 3.1），因此 Baseline/Main/High
 *   分别得到 "42001f"、"4d001f"、"64001f"。
 */
class H264RtpMap : public VideoRtpMap {
public:
    /**
     * @brief 构造 H.264 编码模板并填充默认 fmtp
     * @param payload     RTP payload type（当前使用 102/104/106 分别对应 Baseline/Main/High）
     * @param clock_rate  时钟频率，固定传 90000 Hz
     * @param profile_idc H.264 profile_idc，决定 profile-level-id 的第 1 个字节
     */
    H264RtpMap(uint8_t payload, uint32_t clock_rate, H264ProfileIdc profile_idc)
        : VideoRtpMap("H264", payload, clock_rate)
        , _profile_idc(profile_idc) {
        // 1. 固定参数：允许 level 不对称，使用 Non-Interleaved 打包模式
        _fmtp.emplace("level-asymmetry-allowed", "1");
        _fmtp.emplace("packetization-mode", "1");

        // 2. 拼接 profile-level-id：每个字节输出为 2 位、补零的小写十六进制
        //    （setw 只对下一次输出生效，所以每个字段都重新设置一次）
        toolkit::_StrPrinter printer;
        printer << std::setw(2) << std::setfill('0') << std::hex << _profile_idc;
        printer << std::setw(2) << std::setfill('0') << std::hex << _profile_iop;
        printer << std::setw(2) << std::setfill('0') << std::hex << _profile_level;
        _fmtp.emplace("profile-level-id", printer);
    };

private:
    /// profile_idc，profile-level-id 的第 1 个字节
    H264ProfileIdc _profile_idc;
    /// profile-iop，即 SPS 中 constraint_set0~5_flag 等约束位组成的字节，profile-level-id 的第 2 个字节；固定为 0
    int _profile_iop = 0;
    /// level_idc，profile-level-id 的第 3 个字节；固定为 31（Level 3.1）
    H264ProfileLevel _profile_level = H264_PROFILE_LEVEL_31;
};

/**
 * H265_PROFILE_IDC_MAP：H.265 general_profile_idc 的 X-macro 表，每项为 XX(枚举名, profile_idc 数值, 名称字符串)。
 * 数值来自 ITU-T H.265 Annex A：1 Main、2 Main 10、3 Main Still Picture、4 Format Range Extensions、
 * 5 High Throughput、6 Multiview Main、7 Scalable Main、8 3D Main、9 Screen Content Coding、
 * 10 Scalable Format Range Extensions、11 High Throughput Screen Content Coding。
 * 对应 RFC 7798 fmtp 中的 profile-id 参数。下面的 H265ProfileIdc 枚举由它展开。
 */
#define H265_PROFILE_IDC_MAP(XX)                                                    \
    XX(PROFILE_H265_MAIN, 1, "main")                                                \
    XX(PROFILE_H265_MAIN10, 2, "main10")                                            \
    XX(PROFILE_H265_MAINSTILL, 3, "mainstill")                                      \
    XX(PROFILE_H265_RANGE_EXTS, 4, "RangeExtensions")                               \
    XX(PROFILE_H265_HIGH_THROUGHPUT, 5, "HighThroughput")                           \
    XX(PROFILE_H265_MULTIVIEW, 6, "MultiviewMain")                                  \
    XX(PROFILE_H265_SCALABLE_MAIN, 7, "ScalableMain")                               \
    XX(PROFILE_H265_3DMAIN, 8, "3dMain")                                            \
    XX(PROFILE_H265_SCREEN, 9, "ScreenContentCoding")                               \
    XX(PROFILE_H265_SCALABLE_RANGE_EXTENSIONS, 10, "ScalableRangeExtensions")       \
    XX(PROFILE_H265_HIGH_SCREEN, 11, "HighThroughputScreenContentCoding")

/**
 * @brief H.265 general_profile_idc 枚举，由 H265_PROFILE_IDC_MAP 展开为 PROFILE_H265_MAIN = 1 等枚举值。
 *
 * 用于 H265RtpMap 生成 fmtp 的 profile-id。
 */
typedef enum {
    /// 无效值
    H265ProfileIdcInvalid = -1,
    // 以下由 X-macro 展开：PROFILE_H265_MAIN(1) ~ PROFILE_H265_HIGH_SCREEN(11)
#define XX(name, value, str) name = value,
    H265_PROFILE_IDC_MAP(XX)
#undef XX
    /// 哨兵值，等于最后一个枚举值加 1（12），不是合法的 profile_idc
    H265ProfileIdcMax
} H265ProfileIdc;

/**
 * H265_PROFILE_LEVEL_MAP：H.265 general_level_idc 的 X-macro 表，每项为 XX(level_idc)。
 * general_level_idc = level × 30，例如 30 为 Level 1、93 为 Level 3.1、123 为 Level 4.1、
 * 153 为 Level 5.1、186 为 Level 6.2（ITU-T H.265 Annex A）。
 * 对应 RFC 7798 fmtp 中的 level-id 参数。下面的 H265ProfileLevel 枚举由它展开。
 */
#define H265_PROFILE_LEVEL_MAP(XX) \
    XX(30) \
    XX(60) \
    XX(63) \
    XX(90) \
    XX(93) \
    XX(120) \
    XX(123) \
    XX(150) \
    XX(153) \
    XX(156) \
    XX(180) \
    XX(183) \
    XX(186)

/**
 * @brief H.265 general_level_idc 枚举，由 H265_PROFILE_LEVEL_MAP 展开为 H265_PROFILE_LEVEL_93 = 93 等枚举值。
 */
typedef enum {
    /// 无效值
    H265ProfileLevelInvalid = -1,
    // 以下由 X-macro 展开：H265_PROFILE_LEVEL_30 ~ H265_PROFILE_LEVEL_186，数值等于 general_level_idc
#define XX(value) H265_PROFILE_LEVEL_##value = value,
    H265_PROFILE_LEVEL_MAP(XX)
#undef XX
    /// 哨兵值，等于最后一个枚举值加 1（187），不是合法的 level_idc
    H265ProfileLevelMax
} H265ProfileLevel;

/**
 * @brief H.265 编码模板，构造时生成默认 fmtp。
 *
 * 生成的 fmtp 示例（profile_idc = PROFILE_H265_MAIN 时）：
 * @code
 * a=fmtp:120 level-asymmetry-allowed=1;level-id=30;packetization-mode=1;profile-id=1;tier-flag=0
 * @endcode
 * - profile-id / tier-flag / level-id 是 RFC 7798 §7.1 定义的参数。
 * - level-asymmetry-allowed、packetization-mode 是 RFC 6184 中 H.264 的参数，RFC 7798 并未定义，
 *   这里沿用 H.264 的写法一起输出。
 * - level-id 固定为 30（Level 1），tier-flag 固定为 0（Main tier）。
 */
class H265RtpMap : public VideoRtpMap {
public:
    /**
     * @brief 构造 H.265 编码模板并填充默认 fmtp
     * @param payload     RTP payload type（当前使用 120/124/126 分别对应 Main/Main10/Screen Content）
     * @param clock_rate  时钟频率，固定传 90000 Hz
     * @param profile_idc H.265 general_profile_idc，写入 fmtp 的 profile-id
     */
    H265RtpMap(uint8_t payload, uint32_t clock_rate, H265ProfileIdc profile_idc)
        : VideoRtpMap("H265", payload, clock_rate)
        , _profile_idc(profile_idc) {
        // 1. 沿用 H.264 风格的通用参数
        _fmtp.emplace("level-asymmetry-allowed", "1");
        _fmtp.emplace("packetization-mode", "1");

        // 2. RFC 7798 定义的 profile/tier/level 参数，均以十进制输出
        _fmtp.emplace("profile-id", std::to_string(_profile_idc));
        _fmtp.emplace("tier-flag", std::to_string(_tier_flag));
        _fmtp.emplace("level-id", std::to_string(_profile_level));
    }

private:
    /// general_profile_idc，输出为 fmtp 的 profile-id
    H265ProfileIdc _profile_idc;
    /// general_tier_flag，输出为 fmtp 的 tier-flag，取值 0 或 1
    int _tier_flag = 0; // 0: main tier; 1: high tier
    /// general_level_idc，输出为 fmtp 的 level-id；固定为 30（Level 1）
    H265ProfileLevel _profile_level = H265_PROFILE_LEVEL_30;
};

/**
 * @brief VP9 编码模板，fmtp 只包含 profile-id。
 *
 * 生成示例：`a=rtpmap:98 VP9/90000` 加 `a=fmtp:98 profile-id=0`。
 * profile-id 取值 0~3：0 为 8bit 4:2:0，2 为 10/12bit 4:2:0（VP9 码流规范定义的 profile）。
 * 当前登记了 pt 98（profile 0）和 pt 100（profile 2）两个模板。
 */
class VP9RtpMap : public VideoRtpMap {
public:
    /**
     * @brief 构造 VP9 编码模板
     * @param payload    RTP payload type
     * @param clock_rate 时钟频率，固定传 90000 Hz
     * @param profile_id VP9 profile，取值 0~3，写入 fmtp 的 profile-id
     */
    VP9RtpMap(uint8_t payload, uint32_t clock_rate, int profile_id)
        : VideoRtpMap("VP9", payload, clock_rate)
        , _profile_id(profile_id) {
        _fmtp.emplace("profile-id", std::to_string(_profile_id));
    };

private:
    /// VP9 profile，取值 0~3；默认值 1 会被构造函数参数覆盖
    int _profile_id = 1; // 0-3
};

/**
 * @brief AV1 编码模板。
 *
 * 当前只输出一个 fmtp 参数 "profile-id"（取值 0~2：0 Main、1 High、2 Professional）。
 * @note AV1 RTP 规范（aomediacodec.github.io/av1-rtp-spec）中定义的 fmtp 参数名是 profile、level-idx、tier，
 *       见构造函数里保留的示例注释；本类输出的参数名 "profile-id" 与规范不同。
 */
class AV1RtpMap : public VideoRtpMap {
public:
    /**
     * @brief 构造 AV1 编码模板
     * @param payload    RTP payload type（当前使用 35，与 Chrome 默认值相同，rtx 为 36）
     * @param clock_rate 时钟频率，固定传 90000 Hz
     * @param profile_id AV1 seq_profile，取值 0~2
     */
    AV1RtpMap(uint8_t payload, uint32_t clock_rate, int profile_id)
        : VideoRtpMap("AV1", payload, clock_rate)
        , _profile_id(profile_id) {
        // a=fmtp:45 level-idx=5;profile=0;tier=0
        _fmtp.emplace("profile-id", std::to_string(_profile_id));
    };

private:
    /// AV1 seq_profile，取值 0~2；默认值 0 会被构造函数参数覆盖
    int _profile_id = 0; // 0-2
};
} // namespace mediakit

#endif // ZLMEDIAKIT_RTPMAP_H
