/*
 * Copyright (c) 2021 The ZLMediaKit project authors. All Rights Reserved.
 *
 * This file is part of ZLMediaKit(https://github.com/ZLMediaKit/ZLMediaKit).
 *
 * Use of this source code is governed by MIT-like license that can be found in the
 * LICENSE file in the root of the source tree. All contributing project authors
 * may be found in the AUTHORS file in the root of the source tree.
 */

/**
 * @file TwccContext.cpp
 * @brief TwccContext 的实现（TWCC 反馈生成），接口与协议说明见 TwccContext.h。
 */

#include "TwccContext.h"
#include "Rtcp/RtcpFCI.h"

namespace mediakit {

/**
 * @brief 新到达的 transport-wide 序号相对缓存中最大序号的状态，仅供 checkSeqStatus() / onRtp() 内部使用。
 */
enum class ExtSeqStatus : int {
    normal = 0, ///< 正常：递增，或落在缓存范围内的乱序包，直接记录
    looped,     ///< 回绕：序号从 65535 附近回到 0 附近，需先把旧缓存作为一次反馈发出
    jumped,     ///< 异常跳变：如回绕后又收到回绕前的大序号包，无法放入同一反馈，丢弃
};

void TwccContext::onRtp(uint32_t ssrc, uint16_t twcc_ext_seq, uint64_t stamp_ms) {
    // 1. 序号状态检查：回绕时先发出回绕前的缓存（反馈中 base seq 到最大 seq 必须是连续区间），跳变包直接丢弃
    switch ((ExtSeqStatus) checkSeqStatus(twcc_ext_seq)) {
        case ExtSeqStatus::jumped: /*seq异常,过滤掉*/ return;
        case ExtSeqStatus::looped: /*回环，触发发送twcc rtcp*/ onSendTwcc(ssrc); break;
        case ExtSeqStatus::normal: break;
        default: /*不可达*/assert(0); break;
    }

    // 2. 记录到达时间；重复序号保留第一次的到达时间
    auto result = _rtp_recv_status.emplace(twcc_ext_seq, stamp_ms);
    if (!result.second) {
        WarnL << "recv same twcc ext seq:" << twcc_ext_seq;
        return;
    }

    // 3. 更新时间跨度：_min_stamp 为本批第一个被记录的包的到达时间（按到达顺序，不一定是最小序号的包）
    _max_stamp = result.first->second;
    if (!_min_stamp) {
        _min_stamp = _max_stamp;
    }

    // 4. 数量或时间跨度达到阈值时立即生成反馈
    if (needSendTwcc()) {
        // 其他匹配条件立即发送twcc  [AUTO-TRANSLATED:959d22b6]
        // Send twcc immediately if other matching conditions are met
        onSendTwcc(ssrc);
    }
}

bool TwccContext::needSendTwcc() const {
    if (_rtp_recv_status.empty()) {
        return false;
    }
    return (_rtp_recv_status.size() >= kMaxSeqSize) || (_max_stamp - _min_stamp >= kMaxTimeDelta);
}

int TwccContext::checkSeqStatus(uint16_t twcc_ext_seq) const {
    // 1. 缓存为空：任何序号都可以作为新一批的起点
    if (_rtp_recv_status.empty()) {
        return (int) ExtSeqStatus::normal;
    }
    // 2. 与缓存中最大序号做差（int32 运算，取值范围 -65535 ~ 65535）
    auto max = _rtp_recv_status.rbegin()->first;
    auto delta = (int32_t) twcc_ext_seq - (int32_t) max;
    // 2.1 向前增长不足半个序号空间（< 32767）：正常
    if (delta > 0 && delta < 0xFFFF / 2) {
        // 正常增长  [AUTO-TRANSLATED:7699c37d]
        // Normal growth
        return (int) ExtSeqStatus::normal;
    }
    // 2.2 大幅回退（< -65280，即从 65280 以上回到 255 以下附近）：判定为 65535 -> 0 回绕
    if (delta < -0xFF00) {
        // 回环  [AUTO-TRANSLATED:82956e03]
        // Loop
        TraceL << "rtp twcc ext seq looped:" << max << " -> " << twcc_ext_seq;
        return (int) ExtSeqStatus::looped;
    }
    // 2.3 大幅前进（> 65280）：缓存中已是回绕后的小序号，又来了回绕前的大序号
    if (delta > 0xFF00) {
        // 回环后收到前面大的乱序的包，无法处理，丢弃  [AUTO-TRANSLATED:512cc269]
        // Discard packets that are out of order and large after looping back, as they cannot be processed
        TraceL << "rtp twcc ext seq jumped after looped:" << max << " -> " << twcc_ext_seq;
        return (int) ExtSeqStatus::jumped;
    }
    // 2.4 其余情况（delta <= 0 的乱序 / 重复包，或 32767 <= delta <= 65280 的大幅前进）
    //     注：由于 min <= max，下面的 || 条件对任何序号都成立，因此其后的 jumped 分支实际不可达，
    //     这些情况全部按 normal 处理（若意图是「落在 [min, max] 内」，应为 &&）
    auto min = _rtp_recv_status.begin()->first;
    if (min <= twcc_ext_seq || twcc_ext_seq <= max) {
        // 正常回退  [AUTO-TRANSLATED:c8c6803f]
        // Normal rollback
        return (int) ExtSeqStatus::normal;
    }
    // seq莫名的大幅增加或减少，无法处理，丢弃  [AUTO-TRANSLATED:44dbbd28]
    // Discard packets with a large increase or decrease in seq, as they cannot be processed
    TraceL << "rtp twcc ext seq jumped:" << max << " -> " << twcc_ext_seq;
    return (int) ExtSeqStatus::jumped;
}

void TwccContext::onSendTwcc(uint32_t ssrc) {
    // 1. 反馈覆盖的序号区间 [min, max]：min 即 FCI 的 base sequence number
    auto max = _rtp_recv_status.rbegin()->first;
    auto begin = _rtp_recv_status.begin();
    auto min = begin->first;
    // 2. reference time 取 base seq 包的到达时间，按 64ms 向下取整；
    //    第一个包的 recv delta 相对于取整后的时间计算，因此落在 0~63ms 之间
    // 参考时间戳的最小单位是64ms  [AUTO-TRANSLATED:2e701a8c]
    // The minimum unit of the reference timestamp is 64ms
    auto ref_time = begin->second >> 6;
    // 还原基准时间戳  [AUTO-TRANSLATED:bab53195]
    // Restore the baseline timestamp
    auto last_time = ref_time << 6;
    // 3. 逐个序号生成状态：未收到的为 not_received；收到的计算相对上一个已收到包的到达时间增量
    //    （seq 为 uint32_t 且 max <= 65535，循环不会因回绕而死循环；区间内每个序号都会产生一项）
    FCI_TWCC::TwccPacketStatus status;
    for (auto seq = min; seq <= max; ++seq) {
        int16_t delta = 0;
        SymbolStatus symbol = SymbolStatus::not_received;
        auto it = _rtp_recv_status.find(seq);
        if (it != _rtp_recv_status.end()) {
            // recv delta,单位为250us,1ms等于4x250us  [AUTO-TRANSLATED:46a0e186]
            // recv delta, unit is 250us, 1ms equals 4x250us
            // 截断为 int16_t，可表示约 ±8191ms；超出范围会溢出（kMaxTimeDelta 限制了正常情况下的跨度）
            delta = (int16_t) (4 * ((int64_t) it->second - (int64_t) last_time));
            // 0~255（0~63.75ms）可用 1 字节 small delta 表示；负值或更大值需 2 字节有符号 large delta
            if (delta < 0 || delta > 0xFF) {
                symbol = SymbolStatus::large_delta;
            } else {
                symbol = SymbolStatus::small_delta;
            }
            last_time = it->second;
        }
        status.emplace(seq, std::make_pair(symbol, delta));
    }
    // 4. 编码 FCI（packet chunk + recv delta），feedback packet count 自增；回调发出后清空缓存，开始下一批
    auto fci = FCI_TWCC::create(ref_time, _twcc_pkt_count++, status);
    if (_cb) {
        _cb(ssrc, std::move(fci));
    }
    clearStatus();
}

void TwccContext::clearStatus() {
    _rtp_recv_status.clear();
    _min_stamp = 0;
}

void TwccContext::setOnSendTwccCB(TwccContext::onSendTwccCB cb) {
    _cb = std::move(cb);
}

}// namespace mediakit