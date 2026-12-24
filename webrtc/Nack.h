/*
 * Copyright (c) 2016-present The ZLMediaKit project authors. All Rights Reserved.
 *
 * This file is part of ZLMediaKit(https://github.com/ZLMediaKit/ZLMediaKit).
 *
 * Use of this source code is governed by MIT-like license that can be found in the
 * LICENSE file in the root of the source tree. All contributing project authors
 * may be found in the AUTHORS file in the root of the source tree.
 */

#ifndef ZLMEDIAKIT_NACK_H
#define ZLMEDIAKIT_NACK_H

/**
 * @file Nack.h
 * @brief WebRTC 丢包重传（NACK）的两端实现：发送端的 RTP 重传缓存 NackList 与接收端的 NACK 生成器 NackContext。
 *
 * 涉及协议：
 * - RFC 4585 §6.2.1 Generic NACK（RTPFB fmt=1）：每个 FCI 为 PID(16bit，首个丢失包序号) + BLP(16bit，
 *   其后 16 个包的丢失位图)，一个 FCI 最多描述 17 个包，见 Rtcp/RtcpFCI.h 中的 FCI_NACK；
 * - RFC 4588 RTX：重传包由 WebRtcTransportImp 以 RTX 的 pt/ssrc 发出（发送端），或在收到后还原为原始包
 *   并以 is_rtx=true 通知 NackContext（接收端）。
 *
 * 角色划分：
 * - zl 作为 RTP 发送端（如 WebRtcPlayer 向浏览器推流）：每个 MediaTrack 持有一个 NackList，缓存最近发出的 RTP；
 *   收到对端的 RTCP NACK 后通过 NackList::forEach() 找到被请求的包并重发；
 * - zl 作为 RTP 接收端（如 WebRtcPusher 接收浏览器推流）：每个 RtpChannel（WebRtcTransport.cpp）持有一个
 *   NackContext，根据收到的 seq 检测丢包、生成 NACK，并按 RTT 定时重发 NACK。
 *
 * 线程模型：两个类都不加锁，只在所属 WebRtcTransport 的 poller 线程中使用。
 */

#include <set>
#include <map>
#include <deque>
#include <unordered_map>
#include "Rtsp/Rtsp.h"
#include "Rtcp/RtcpFCI.h"

namespace mediakit {

// RTC配置项目  [AUTO-TRANSLATED:19940011]
// RTC configuration project
namespace Rtc {
// ~ nack发送端，rtp接收端  [AUTO-TRANSLATED:bb169205]
// ~ nack sender, rtp receiver
/// 配置键 "rtc.nackMaxSize"，单位：个，默认 2048；也被 WebRtcTransport.cpp 用作视频 jitter buffer 的最大缓存包数
// 最大保留的rtp丢包状态个数  [AUTO-TRANSLATED:70eee442]
// Maximum number of retained rtp packet loss states
extern const std::string kNackMaxSize;
/// 配置键 "rtc.nackMaxMS"，单位：ms，默认 3000；也被 WebRtcTransport.cpp 用作视频 jitter buffer 的最大延迟
// rtp丢包状态最长保留时间  [AUTO-TRANSLATED:f9306375]
// Maximum retention time for rtp packet loss states
extern const std::string kNackMaxMS;
} // namespace Rtc

/**
 * @brief RTP 发送端的重传缓存：保存最近发出的 RTP 包，供收到 NACK 时按 seq 查找并重发。
 *
 * - 持有关系：WebRtcTransport.h 中 MediaTrack::nack_list，随 MediaTrack 创建/销毁；
 *   WebRtcTransportImp::onSendRtp() 发送非 RTX 包时调用 pushBack()，onRtcp() 收到 RTPFB NACK 时调用 forEach()。
 * - 容量控制：按个数（配置 rtc.maxRtpCacheSize，默认 2048 个）和时长（配置 rtc.maxRtpCacheMS，默认 5000ms）双重限制，
 *   时长按包的 NTP 时间戳计算，每 100 个包检查一次以节省 CPU。
 * - 线程模型：不加锁，只在所属 WebRtcTransport 的 poller 线程中使用。
 */
class NackList {
public:
    /**
     * @brief 缓存一个刚发送的 RTP 包，并按个数 / 时长淘汰最旧的包。
     * @param rtp 已发送的 RTP 包（seq/timestamp 为最终发出的值）；以 seq 为 key 存放，
     *            同一 seq 已存在时 unordered_map::emplace 不会覆盖旧包
     */
    void pushBack(RtpPacket::Ptr rtp);
    /**
     * @brief 遍历一个 NACK FCI 中标记为丢失的 seq，对缓存中仍存在的包逐个回调。
     * @param nack NACK FCI（PID + BLP，最多描述 17 个 seq）
     * @param cb 对每个命中的缓存包调用一次，通常用于以 RTX 方式重发；缓存中已淘汰的 seq 静默跳过
     */
    void forEach(const FCI_NACK &nack, const std::function<void(const RtpPacket::Ptr &rtp)> &cb);

private:
    /// 淘汰最旧的一个缓存包（同时从 seq 队列和包表中删除），队列为空时什么也不做
    void popFront();
    /**
     * @brief 计算缓存中最新包与最旧包的 NTP 时间差。
     * @return 时间差（ms）；缓存不超过 2 个包时返回 0
     * @note 会顺带清理 seq 队列首尾已没有对应包的条目，以及时间戳回退（非法）的队首条目
     */
    uint32_t getCacheMS();
    /**
     * @brief 获取缓存中某 seq 包的 NTP 时间戳。
     * @param seq RTP 序号
     * @return NTP 时间戳（ms）；该 seq 不在缓存中时返回 -1
     */
    int64_t getNtpStamp(uint16_t seq);
    /**
     * @brief 按 seq 查找缓存包。
     * @param seq RTP 序号
     * @return 指向缓存中智能指针的指针；未找到返回 nullptr
     */
    RtpPacket::Ptr *getRtp(uint16_t seq);

private:
    /// 自上次检查缓存时长以来新增的包个数，达到 100 时检查一次并清零
    uint32_t _cache_ms_check = 0;
    /// 按发送顺序排列的 seq 队列，队首最旧，用于按个数 / 时长淘汰
    std::deque<uint16_t> _nack_cache_seq;
    /// seq -> RTP 包，用于 NACK 时 O(1) 查找
    std::unordered_map<uint16_t, RtpPacket::Ptr> _nack_cache_pkt;
};

/**
 * @brief RTP 接收端的 NACK 生成器：根据收到的 seq 检测丢包、生成 Generic NACK，并按 RTT 周期性重发 NACK。
 *
 * 工作方式：
 * - _nack_seq 表示「此序号及之前的包都已处理完毕（已收到或已发过 NACK）」；_seq 暂存 _nack_seq 之后乱序到达的 seq；
 * - received() 发现不连续时调用 makeNack()：只有缺口之后累计收到足够多的包（视频 rtc.nackRtpSize，默认 8；
 *   音频 rtc.nackAudioRtpSize，默认 4）才发出 NACK，以容忍轻微乱序；
 * - 发出的 NACK 记入 _nack_send_status，由外部定时器调用 reSendNack() 按 RTT 间隔重发，
 *   直到收到重传包、超过 rtc.nackMaxMS（默认 3000ms）或重发达到 rtc.nackMaxCount（默认 15 次）；
 * - 收到重传包（RTX 或 seq 回退的包）时，用「收到时间 - 首次 NACK 时间」估算 RTT。
 *
 * 持有关系：WebRtcTransport.cpp 中每个 RtpChannel（一个接收 SSRC）持有一个 NackContext；
 * RtpChannel 通过 setOnNack() 设置回调把 FCI_NACK 封装成 RTCP 发出，并启动以 reSendNack() 返回值为周期的定时器。
 * 线程模型：不加锁，只在所属 WebRtcTransport 的 poller 线程中使用。
 */
class NackContext {
public:
    using Ptr = std::shared_ptr<NackContext>;
    /// NACK 回调：参数为待发送的一个 NACK FCI（PID + BLP）
    using onNack = std::function<void(const FCI_NACK &nack)>;

    /**
     * @brief 构造。
     * @param type 媒体类型，决定触发 NACK 所需的最少后续包数（视频 / 音频分别取不同配置）
     */
    NackContext(TrackType type = TrackVideo);

    /**
     * @brief 通知收到一个 RTP 包，据此更新丢包状态并在需要时立即生成 NACK。
     * @param seq 收到包的 RTP 序号（RTX 包为还原后的原始序号）
     * @param is_rtx 是否为 RTX 重传包；为 true 时只清除该 seq 的 NACK 状态并更新 RTT
     * @note 能处理 65535 -> 0 的序号回绕；回绕后迟到的回绕前大序号包会被忽略。
     */
    void received(uint16_t seq, bool is_rtx = false);
    /**
     * @brief 设置 NACK 回调。
     * @param cb 回调；传入空函数时设置为空操作，保证内部调用无需判空
     */
    void setOnNack(onNack cb);
    /**
     * @brief 检查已发出的 NACK，对距上次请求超过 rtc.nackIntervalRatio * RTT 仍未收到的包再次发送 NACK。
     * @return 0 表示已没有待重传的包（调用方可停止定时器）；否则返回建议的下次调用间隔（ms，即当前 RTT 估计值）
     */
    uint64_t reSendNack();

private:
    /// 从 _seq 头部移除与 _nack_seq 连续的序号并推进 _nack_seq，使 _nack_seq + 1 成为第一个缺失的序号
    void eraseFrontSeq();
    /**
     * @brief 发送一个 NACK FCI（调用回调）。
     * @param nack 待发送的 FCI
     * @param record_nack 是否记录到 _nack_send_status（首次 NACK 为 true；reSendNack 重发时为 false，因状态已存在）
     */
    void doNack(const FCI_NACK &nack, bool record_nack);
    /**
     * @brief 记录一个首次发出的 NACK 中所有丢失 seq 的状态（首次时间、更新时间、次数=1）。
     * @param nack 首次发出的 FCI
     * @note 记录数超过 rtc.nackMaxSize（默认 2048）时从最小 seq 开始淘汰。
     */
    void recordNack(const FCI_NACK &nack);
    /**
     * @brief 收到重传包后清除该 seq 的 NACK 状态，并用其估算 RTT。
     * @param seq 收到的重传包序号；不在记录中时什么也不做
     */
    void clearNackStatus(uint16_t seq);
    /**
     * @brief 从 _nack_seq + 1 到 max 生成 NACK，每个 FCI 最多覆盖 17 个 seq，一次调用最多生成 5 个 FCI。
     * @param max 本次检查的最大序号（通常为已收到的最大 seq）
     * @param flush true 时即使后续包不足 nackRtpSize 个也强制生成（用于 seq 回绕前清空状态）
     */
    void makeNack(uint16_t max, bool flush = false);

private:
    /// 是否已收到第一个包（第一个包用于初始化 _nack_seq）
    bool _started = false;
    /// 当前 RTT 估计值（ms），初始 50，由 clearNackStatus() 更新并限制在 [10, nackMaxMS / nackMaxCount] 之间
    int _rtt = 50;
    /// 媒体类型（视频 / 音频）
    TrackType _type;
    /// NACK 回调，永不为空（见 setOnNack）
    onNack _cb;
    /// 已收到但尚未被 _nack_seq 覆盖的序号（乱序 / 缺口之后的包），按数值升序
    std::set<uint16_t> _seq;
    /// 补充：已处理到的最大连续序号，<= 该值的 seq 均已收到或已为其发过 NACK；首包到达时初始化为「首包 seq - 1」
    // 最新nack包中的rtp seq值  [AUTO-TRANSLATED:6984d95a]
    // RTP seq value in the latest nack packet
    uint16_t _nack_seq = 0;

    /// 单个丢失 seq 的 NACK 发送状态
    struct NackStatus {
        uint64_t first_stamp;    ///< 首次发送 NACK 的时间（ms，getCurrentMillisecond），用于超时判断和 RTT 估算
        uint64_t update_stamp;   ///< 最近一次发送 NACK 的时间（ms），用于控制重发间隔
        uint32_t nack_count = 0; ///< 已发送 NACK 的次数，达到 rtc.nackMaxCount 后放弃
    };
    /// 已发出 NACK、尚未收到重传的 seq 及其状态；std::map 按 seq 数值升序（不感知回绕）
    std::map<uint16_t /*seq*/, NackStatus> _nack_send_status;
};

} // namespace mediakit

#endif //ZLMEDIAKIT_NACK_H
