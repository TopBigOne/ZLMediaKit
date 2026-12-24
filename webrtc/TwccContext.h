/*
 * Copyright (c) 2021 The ZLMediaKit project authors. All Rights Reserved.
 *
 * This file is part of ZLMediaKit(https://github.com/ZLMediaKit/ZLMediaKit).
 *
 * Use of this source code is governed by MIT-like license that can be found in the
 * LICENSE file in the root of the source tree. All contributing project authors
 * may be found in the AUTHORS file in the root of the source tree.
 */

#ifndef ZLMEDIAKIT_TWCCCONTEXT_H
#define ZLMEDIAKIT_TWCCCONTEXT_H

/**
 * @file TwccContext.h
 * @brief Transport-wide Congestion Control（TWCC）反馈的接收端生成器。
 *
 * 协议依据：draft-holmer-rmcat-transport-wide-cc-extensions-01。
 * - 发送端在每个 RTP 包的 transport-wide-cc 头扩展中携带一个在整条 transport 上（跨所有 SSRC）递增的 16bit 序号；
 * - 接收端（这里是 zl）记录每个序号的到达时间，周期性回送 RTCP RTPFB fmt=15 的 TWCC 反馈，
 *   其中包含 base sequence number、packet status count、24bit reference time（单位 64ms）、
 *   feedback packet count，以及每个包的接收状态（未收到 / small delta / large delta）和接收时间增量（单位 250us）；
 * - 发送端（如浏览器）据此做基于延迟的带宽估计（GCC）。
 *
 * 配合文件：
 * - RtpExt.h：RtpExt::getTransportCCSeq() 从头扩展中取出序号；
 * - Rtcp/RtcpFCI.h：FCI_TWCC::create() 负责把收包状态编码为 packet chunk / recv delta；
 * - WebRtcTransport.cpp：WebRtcTransportImp::onRtp() 调用 onRtp()，回调 onSendTwcc() 把 FCI 封装为 RtcpFB 发出。
 */

#include <stdint.h>
#include <map>
#include <functional>
#include <string>

namespace mediakit {

/**
 * @brief TWCC 反馈生成器：记录 transport-wide 序号的到达时间，攒够一定数量或时间跨度后生成一个 TWCC FCI。
 *
 * - 持有关系：作为 WebRtcTransportImp::_twcc_ctx 成员随 transport 创建 / 销毁，一个 transport 只有一个实例
 *   （TWCC 序号是 transport 级别的，与 SSRC 无关）。
 * - 触发条件：缓存的序号数 >= kMaxSeqSize，或首尾到达时间差 >= kMaxTimeDelta，或检测到序号回绕时立即生成反馈；
 *   没有定时器，只由收包驱动。
 * - 线程模型：不加锁，只在所属 WebRtcTransport 的 poller 线程中使用。
 */
class TwccContext {
public:
    /**
     * @brief TWCC 反馈回调。
     * @param ssrc 触发本次反馈的 RTP 包的媒体 SSRC（调用方用作 RTCP 的 media source SSRC）
     * @param fci 已编码好的 TWCC FCI 二进制数据（不含 RTCP 公共头和 SSRC 字段）
     */
    using onSendTwccCB = std::function<void(uint32_t ssrc, std::string fci)>;
    /// 补充：单位为「个」，即缓存的不同序号数达到该值就发送一次反馈
    // 每个twcc rtcp包最多表明的rtp ext seq增量  [AUTO-TRANSLATED:530d1e35]
    // Maximum RTP ext seq increment indicated by each twcc rtcp packet
    static constexpr size_t kMaxSeqSize = 20;
    /// 补充：按缓存中首个包与最新包的到达时间差计算
    // 每个twcc rtcp包发送的最大时间间隔，单位毫秒  [AUTO-TRANSLATED:e45656da]
    // Maximum time interval for sending each twcc rtcp packet, in milliseconds
    static constexpr size_t kMaxTimeDelta = 256;

    /**
     * @brief 记录一个携带 transport-cc 扩展的 RTP 包的到达，满足条件时立即生成并回调 TWCC 反馈。
     * @param ssrc 该 RTP 包的 SSRC
     * @param twcc_ext_seq transport-wide 序号（来自 RTP 头扩展）
     * @param stamp_ms 到达时间（ms）；WebRtcTransport 传入的是自 transport 创建以来经过的毫秒数，只需单调递增
     * @note 重复序号只打印警告并忽略；序号异常跳变（jumped）的包被丢弃，不计入反馈。
     */
    void onRtp(uint32_t ssrc, uint16_t twcc_ext_seq, uint64_t stamp_ms);
    /**
     * @brief 设置 TWCC 反馈回调。
     * @param cb 回调；未设置时生成的反馈被丢弃
     */
    void setOnSendTwccCB(onSendTwccCB cb);

private:
    /**
     * @brief 把当前缓存的全部收包状态编码为一个 TWCC FCI，回调发出后清空缓存。
     * @param ssrc 透传给回调的 SSRC
     * @warning 调用前缓存必须非空（内部直接解引用 begin() / rbegin()）。
     */
    void onSendTwcc(uint32_t ssrc);
    /**
     * @brief 判断是否已满足发送条件。
     * @return 缓存非空且（序号数 >= kMaxSeqSize 或时间跨度 >= kMaxTimeDelta）时返回 true
     */
    bool needSendTwcc() const;
    /**
     * @brief 根据新序号与缓存中最大序号的差值判断序号状态。
     * @param twcc_ext_seq 新到达的 transport-wide 序号
     * @return ExtSeqStatus（定义在 TwccContext.cpp）转成的 int：normal 正常 / looped 回绕 / jumped 异常跳变
     */
    int checkSeqStatus(uint16_t twcc_ext_seq) const;
    /// 清空收包缓存，并把 _min_stamp 置 0（下一个包重新作为时间跨度起点）
    void clearStatus();

private:
    /// 当前缓存中第一个包的到达时间（ms），0 表示尚未开始；用于计算时间跨度
    uint64_t _min_stamp = 0;
    /// 最近一个包的到达时间（ms）；首包到达前未初始化，needSendTwcc() 只在缓存非空时读取
    uint64_t _max_stamp;
    /// 尚未反馈的收包记录：transport-wide 序号 -> 到达时间（ms），按序号升序（key 虽为 uint32_t，实际取值 0~65535）
    std::map<uint32_t /*twcc_ext_seq*/, uint64_t/*recv time in ms*/> _rtp_recv_status;
    /// feedback packet count：已发送的 TWCC 反馈计数，8bit，每发一次加 1，255 后自然回绕到 0
    uint8_t _twcc_pkt_count = 0;
    /// TWCC 反馈回调
    onSendTwccCB _cb;
};

}// namespace mediakit
#endif //ZLMEDIAKIT_TWCCCONTEXT_H
