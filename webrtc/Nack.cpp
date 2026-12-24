/*
 * Copyright (c) 2016-present The ZLMediaKit project authors. All Rights Reserved.
 *
 * This file is part of ZLMediaKit(https://github.com/ZLMediaKit/ZLMediaKit).
 *
 * Use of this source code is governed by MIT-like license that can be found in the
 * LICENSE file in the root of the source tree. All contributing project authors
 * may be found in the AUTHORS file in the root of the source tree.
 */

/**
 * @file Nack.cpp
 * @brief NackList（发送端重传缓存）与 NackContext（接收端 NACK 生成器）的实现，接口说明见 Nack.h。
 *
 * 本文件还定义并注册了 NACK 相关的配置项（rtc.maxRtpCacheMS、rtc.nackMaxCount 等）的默认值。
 * 序号比较说明：RTP seq 为 16bit，本文件中大量使用 (uint16_t) 强转来保证 seq + 1 等运算按 65536 取模回绕。
 */

#include "Nack.h"
#include "Common/config.h"

using namespace std;
using namespace toolkit;

namespace mediakit {

// RTC配置项目  [AUTO-TRANSLATED:19940011]
// RTC configuration project
namespace Rtc {
#define RTC_FIELD "rtc."
// ~ nack接收端, rtp发送端  [AUTO-TRANSLATED:e1065811]
// ~ nack receiver, rtp sender
/// 配置键 "rtc.maxRtpCacheMS"，NackList 缓存的最大时长（按 NTP 时间戳计算），单位 ms，默认 5000
// rtp重发缓存列队最大长度，单位毫秒  [AUTO-TRANSLATED:80bccd26]
// rtp retransmission cache queue maximum length, in milliseconds
const string kMaxRtpCacheMS = RTC_FIELD "maxRtpCacheMS";
/// 配置键 "rtc.maxRtpCacheSize"，NackList 缓存的最大包数，单位：个，默认 2048
// rtp重发缓存列队最大长度，单位个数  [AUTO-TRANSLATED:7d710bf5]
// rtp retransmission cache queue maximum length, in number
const string kMaxRtpCacheSize = RTC_FIELD "maxRtpCacheSize";

// ~ nack发送端，rtp接收端  [AUTO-TRANSLATED:bb169205]
// ~ nack sender, rtp receiver
/// 配置键 "rtc.nackMaxSize"，_nack_send_status 最多记录的丢包数，单位：个，默认 2048
// 最大保留的rtp丢包状态个数  [AUTO-TRANSLATED:3aeb53f8]
// Maximum number of rtp packet loss states to keep
const string kNackMaxSize = RTC_FIELD "nackMaxSize";
/// 配置键 "rtc.nackMaxMS"，某个丢包从首次 NACK 起最多持续请求的时长，单位 ms，默认 3000
// rtp丢包状态最长保留时间  [AUTO-TRANSLATED:f9306375]
// Maximum retention time for rtp packet loss state
const string kNackMaxMS = RTC_FIELD "nackMaxMS";
/// 配置键 "rtc.nackMaxCount"，单个丢包最多发送 NACK 的次数，单位：次，默认 15；nackMaxMS / nackMaxCount 也是 RTT 估计的上限
// nack最多请求重传次数  [AUTO-TRANSLATED:300be0d0]
// Maximum number of nack retransmission requests
const string kNackMaxCount = RTC_FIELD "nackMaxCount";
/// 配置键 "rtc.nackIntervalRatio"，浮点数，默认 1.0：两次 NACK 之间至少间隔 ratio * RTT
// nack重传频率，rtt的倍数  [AUTO-TRANSLATED:924d53d2]
// Nack retransmission frequency, multiple of rtt
const string kNackIntervalRatio = RTC_FIELD "nackIntervalRatio";
/// 配置键 "rtc.nackRtpSize"，视频：已收到的最大 seq 与首个丢失 seq 的差值达到该值才发首次 NACK（容忍轻微乱序），单位：个，默认 8，超过 16 按 16 处理
// nack包中rtp个数，减小此值可以让nack包响应更灵敏  [AUTO-TRANSLATED:12393868]
// Number of rtp in nack packet, reducing this value can make nack packet response more sensitive
const string kNackRtpSize = RTC_FIELD "nackRtpSize";
/// 配置键 "rtc.nackAudioRtpSize"，含义同 kNackRtpSize，用于音频，单位：个，默认 4
const string kNackAudioRtpSize = RTC_FIELD "nackAudioRtpSize";

/// 静态初始化时向全局配置注册以上配置项的默认值（配置文件中的值会覆盖这些默认值）
static onceToken token([]() {
    mINI::Instance()[kMaxRtpCacheMS] = 5 * 1000;
    mINI::Instance()[kMaxRtpCacheSize] = 2048;
    mINI::Instance()[kNackMaxSize] = 2048;
    mINI::Instance()[kNackMaxMS] = 3 * 1000;
    mINI::Instance()[kNackMaxCount] = 15;
    mINI::Instance()[kNackIntervalRatio] = 1.0f;
    mINI::Instance()[kNackRtpSize] = 8;
    mINI::Instance()[kNackAudioRtpSize] = 4;
});

} // namespace Rtc

void NackList::pushBack(RtpPacket::Ptr rtp) {
    GET_CONFIG(uint32_t, max_rtp_cache_ms, Rtc::kMaxRtpCacheMS);
    GET_CONFIG(uint32_t, max_rtp_cache_size, Rtc::kMaxRtpCacheSize);

    // 1. 入队：seq 追加到队尾，包按 seq 放入查找表（seq 已存在时 emplace 不覆盖旧包）
    // 记录rtp  [AUTO-TRANSLATED:f08e12e2]
    // Record rtp
    auto seq = rtp->getSeq();
    _nack_cache_seq.emplace_back(seq);
    _nack_cache_pkt.emplace(seq, std::move(rtp));

    // 2. 按个数淘汰：每次最多淘汰一个，保证不超过 max_rtp_cache_size

    // 限制rtp缓存最大个数  [AUTO-TRANSLATED:a6bb50f5]
    // Limit the maximum number of rtp cache
    if (_nack_cache_seq.size() > max_rtp_cache_size) {
        popFront();
    }

    if (++_cache_ms_check < 100) {
        // 每100个rtp包检测下缓存长度，节省cpu资源  [AUTO-TRANSLATED:6399c705]
        // Check the cache length every 100 rtp packets to save cpu resources
        return;
    }
    _cache_ms_check = 0;
    // 3. 按时长淘汰：循环淘汰队首直到缓存跨度 < max_rtp_cache_ms
    // 限制rtp缓存最大时长  [AUTO-TRANSLATED:83e5be93]
    // Limit the maximum duration of rtp cache
    while (getCacheMS() >= max_rtp_cache_ms) {
        popFront();
    }
}

void NackList::forEach(const FCI_NACK &nack, const function<void(const RtpPacket::Ptr &rtp)> &func) {
    // getBitArray() 返回 17 个标志：[0] 对应 PID（恒为丢失），[1..16] 对应 BLP 的 bit0..bit15，即 PID+1..PID+16；
    // seq 为 uint16_t，++seq 在 65535 后自然回绕到 0
    auto seq = nack.getPid();
    for (auto bit : nack.getBitArray()) {
        if (bit) {
            // 丢包  [AUTO-TRANSLATED:ac2c9d55]
            // Packet loss
            RtpPacket::Ptr *ptr = getRtp(seq);
            if (ptr) {
                func(*ptr);
            }
        }
        ++seq;
    }
}

void NackList::popFront() {
    if (_nack_cache_seq.empty()) {
        return;
    }
    _nack_cache_pkt.erase(_nack_cache_seq.front());
    _nack_cache_seq.pop_front();
}

RtpPacket::Ptr *NackList::getRtp(uint16_t seq) {
    auto it = _nack_cache_pkt.find(seq);
    if (it == _nack_cache_pkt.end()) {
        return nullptr;
    }
    return &it->second;
}

uint32_t NackList::getCacheMS() {
    while (_nack_cache_seq.size() > 2) {
        // 1. 队尾 seq 在查找表中已没有对应包（如重复 seq 的包已被 popFront 删除），丢弃该队尾条目后重试
        auto back_stamp = getNtpStamp(_nack_cache_seq.back());
        if (back_stamp == -1) {
            _nack_cache_seq.pop_back();
            continue;
        }

        // 2. 队首同理
        auto front_stamp = getNtpStamp(_nack_cache_seq.front());
        if (front_stamp == -1) {
            _nack_cache_seq.pop_front();
            continue;
        }

        // 3. 正常情况：返回首尾 NTP 时间差（ms）
        if (back_stamp >= front_stamp) {
            return back_stamp - front_stamp;
        }
        // 4. 时间戳回退：只弹出队首 seq，注意此处没有同步删除 _nack_cache_pkt 中对应的包
        // ntp时间戳回退了，非法数据，丢掉  [AUTO-TRANSLATED:79ddf252]
        // Ntp timestamp has been rolled back, illegal data, discard
        _nack_cache_seq.pop_front();
    }
    return 0;
}

int64_t NackList::getNtpStamp(uint16_t seq) {
    auto it = _nack_cache_pkt.find(seq);
    if (it == _nack_cache_pkt.end()) {
        return -1;
    }
    // 使用ntp时间戳，不会回退  [AUTO-TRANSLATED:2d509f8f]
    // Use ntp timestamp, will not roll back
    return it->second->getStampMS(true);
}

////////////////////////////////////////////////////////////////////////////////////////////////

NackContext::NackContext(TrackType type) {
    _type = type;
    // 设置空操作回调，保证 _cb 永不为空
    setOnNack(nullptr);
}

void NackContext::received(uint16_t seq, bool is_rtx) {
    // 1. 首包：把 _nack_seq 设为 seq - 1，使首包被视为「连续的下一个包」（seq 为 0 时回绕为 65535）
    if (!_started) {
        // 记录第一个seq  [AUTO-TRANSLATED:410c831f]
        // Record the first seq
        _started = true;
        _nack_seq = seq - 1;
    }

    // 2. 序号回绕判定：已处理位置在 [64512, 65534] 而新包落在 [0, 1023]，认为发生了 65535 -> 0 回绕。
    //    此时以 flush 方式为回绕前剩余的缺口强制生成 NACK（最多 5 个 FCI；未处理完时下一个回绕后的包会再次进入此分支），
    //    然后把新包放入 _seq，等 _nack_seq 推进到 65535 后再按正常逻辑处理
    if (seq < _nack_seq && _nack_seq != UINT16_MAX && seq < 1024 && _nack_seq > UINT16_MAX - 1024) {
        // seq回环,清空回环前状态  [AUTO-TRANSLATED:4cb8027e]
        // Seq loop, clear the state before the loop
        makeNack(UINT16_MAX, true);
        _seq.emplace(seq);
        return;
    }

    // 3. RTX 包，或序号落后于已处理位置的非回绕旧包：视为对已发 NACK 的响应，清除其 NACK 状态并更新 RTT，
    //    不再参与丢包检测（_nack_seq == 65535 时任何更小的 seq 都不走此分支，因为它们可能是回绕后的新包）
    //    注：seq == _nack_seq 的重复包不满足 seq < _nack_seq，会落入下面的正常处理流程
    if (is_rtx || (seq < _nack_seq && _nack_seq != UINT16_MAX)) {
        // seq非回环回退包，猜测其为重传包，清空其nack状态  [AUTO-TRANSLATED:74c7b706]
        // Seq non-loop rollback packet, guess it is a retransmission packet, clear its nack state
        clearNackStatus(seq);
        return;
    }

    // 4. 新包放入待处理集合；集合中已存在说明是重复包
    auto pr = _seq.emplace(seq);
    if (!pr.second) {
        // seq重复, 忽略  [AUTO-TRANSLATED:95ec10db]
        // Seq duplicate, ignore
        return;
    }

    // 5. 集合跨度超过半个序号空间：说明回绕后又收到了回绕前的大序号包（std::set 按数值排序不感知回绕），丢弃该最大值
    auto max_seq = *_seq.rbegin();
    auto min_seq = *_seq.begin();
    auto diff = max_seq - min_seq;
    if (diff > (UINT16_MAX >> 1)) {
        // 回环后，收到回环前的大值seq, 忽略掉  [AUTO-TRANSLATED:6a30b91f]
        // After the loop, receive a large seq value before the loop, ignore it
        _seq.erase(max_seq);
        return;
    }
    // 6. 集合从 _nack_seq + 1 开始且中间没有空洞（元素个数 == 跨度 + 1）：无丢包，直接推进 _nack_seq（常见的顺序到达路径）；
    //    否则存在缺口，交给 makeNack() 判断是否已满足发送 NACK 的条件
    if (min_seq == (uint16_t)(_nack_seq + 1) && _seq.size() == (size_t)diff + 1) {
        // 都是连续的seq，未丢包  [AUTO-TRANSLATED:62d3ffbd]
        // All are continuous seq, no packet loss
        _seq.clear();
        _nack_seq = max_seq;
    } else {
        // seq不连续，有丢包  [AUTO-TRANSLATED:ba1bfbc2]
        // Seq is not continuous, there is packet loss
        makeNack(max_seq, false);
    }
}

void NackContext::makeNack(uint16_t max_seq, bool flush) {
    // 尝试移除前面部分连续的seq  [AUTO-TRANSLATED:04593c1b]
    // Try to remove the continuous seq in front
    // 1. 推进 _nack_seq 跳过已连续收到的部分，此后 _nack_seq + 1 即第一个缺失的 seq（作为 FCI 的 PID）
    eraseFrontSeq();
    // 最多生成5个nack包，防止seq大幅跳跃导致一直循环  [AUTO-TRANSLATED:9cc5da25]
    // Generate at most 5 nack packets to prevent seq from jumping significantly and causing continuous loops
    auto max_nack = 5u;
    // 2. 触发阈值：视频 / 音频分别取配置，且不超过一个 FCI 的 BLP 位数（16）
    GET_CONFIG(uint32_t, nack_video_rtpsize, Rtc::kNackRtpSize);
    GET_CONFIG(uint32_t, nack_audio_rtpsize, Rtc::kNackAudioRtpSize);
    auto nack_rtpsize = _type == TrackVideo ? nack_video_rtpsize : nack_audio_rtpsize;
    // kNackRtpSize must between 0 and 16
    nack_rtpsize = std::min<uint32_t>(nack_rtpsize, FCI_NACK::kBitSize);
    // 3. 每轮生成一个 FCI：PID = _nack_seq + 1，BLP 覆盖其后最多 16 个 seq（直到 max_seq）
    while (_nack_seq != max_seq && max_nack--) {
        // 一次不能发送超过16+1个rtp的状态  [AUTO-TRANSLATED:1954831a]
        // Cannot send more than 16+1 rtp states at a time
        // PID 之后到 max_seq 的 seq 个数（uint16_t 运算自动处理回绕），上限 16
        uint16_t nack_rtp_count = std::min<uint16_t>(FCI_NACK::kBitSize, max_seq - (uint16_t)(_nack_seq + 1));
        if (!flush && nack_rtp_count < nack_rtpsize) {
            // 非flush状态下，seq个数不足以发送一次nack  [AUTO-TRANSLATED:94f561c1]
            // In non-flush state, the number of seq is not enough to send a nack
            break;
        }
        // 3.1 构造 BLP：vec[i] 对应 seq = PID + 1 + i，不在 _seq 中即为丢失
        vector<bool> vec;
        vec.resize(nack_rtp_count, false);
        for (size_t i = 0; i < nack_rtp_count; ++i) {
            vec[i] = _seq.find((uint16_t)(_nack_seq + i + 2)) == _seq.end();
        }
        // 3.2 发送并记录状态（供 reSendNack 定时重发、clearNackStatus 估算 RTT）
        //     注：只有第一轮的 PID 经过 eraseFrontSeq 保证确实缺失，后续轮次的 PID 未再校验，可能是已收到的包
        doNack(FCI_NACK(_nack_seq + 1, vec), true);
        // 3.3 本 FCI 覆盖的 1 + nack_rtp_count 个 seq 均视为已处理，推进 _nack_seq 并清理 _seq 中不再需要的序号
        _nack_seq += nack_rtp_count + 1;
        // 返回第一个比_last_max_seq大的元素  [AUTO-TRANSLATED:425c4e63]
        // Return the first element greater than _last_max_seq
        auto it = _seq.upper_bound(_nack_seq);
        // 移除 <=_last_max_seq 的seq  [AUTO-TRANSLATED:a64ff3fd]
        // Remove seq <= _last_max_seq
        _seq.erase(_seq.begin(), it);
    }
}

void NackContext::setOnNack(onNack cb) {
    if (cb) {
        _cb = std::move(cb);
    } else {
        _cb = [](const FCI_NACK &nack) {};
    }
}

void NackContext::doNack(const FCI_NACK &nack, bool record_nack) {
    // 先记录状态再回调：回调中（RtpChannel::onNack）会启动 reSendNack 定时器，届时状态已就绪
    if (record_nack) {
        recordNack(nack);
    }
    _cb(nack);
}

void NackContext::eraseFrontSeq() {
    // 前面部分seq是连续的，未丢包，移除之  [AUTO-TRANSLATED:ef3eed87]
    // The previous part of the sequence is continuous and has no packet loss, remove it.
    for (auto it = _seq.begin(); it != _seq.end();) {
        if (*it != (uint16_t)(_nack_seq + 1)) {
            // seq不连续，丢包了  [AUTO-TRANSLATED:dcee49fe]
            // The sequence is not continuous, there is packet loss.
            break;
        }
        _nack_seq = *it;
        it = _seq.erase(it);
    }
}

void NackContext::clearNackStatus(uint16_t seq) {
    auto it = _nack_send_status.find(seq);
    if (it == _nack_send_status.end()) {
        return;
    }
    // 收到重传包与第一个nack包间的时间约等于rtt时间  [AUTO-TRANSLATED:f702811e]
    // The time between receiving the retransmitted packet and the first nack packet is approximately equal to the rtt time.
    auto rtt = getCurrentMillisecond() - it->second.first_stamp;
    _nack_send_status.erase(it);

    // 上限 nackMaxMS / nackMaxCount（默认 3000 / 15 = 200ms）保证在 nackMaxMS 内能发满 nackMaxCount 次 NACK；下限 10ms
    // 限定rtt在合理有效范围内  [AUTO-TRANSLATED:42fbed04]
    // Limit the rtt within a reasonable and valid range.
    GET_CONFIG(uint32_t, nack_maxms, Rtc::kNackMaxMS);
    GET_CONFIG(uint32_t, nack_maxcount, Rtc::kNackMaxCount);
    _rtt = max<int>(10, min<int>(rtt, nack_maxms / nack_maxcount));
}

void NackContext::recordNack(const FCI_NACK &nack) {
    auto now = getCurrentMillisecond();
    // i 为 uint16_t，从 PID 开始逐个对应 BitArray 中的 17 个标志，++i 自动回绕
    auto i = nack.getPid();
    for (auto flag : nack.getBitArray()) {
        if (flag) {
            auto &ref = _nack_send_status[i];
            ref.first_stamp = now;
            ref.update_stamp = now;
            ref.nack_count = 1;
        }
        ++i;
    }
    // 记录太多了，移除一部分早期的记录  [AUTO-TRANSLATED:6f4ea62d]
    // There are too many records, remove some of the earlier records.
    // 按 map 顺序从最小 seq 开始淘汰；序号回绕附近「最小」并不等于「最早」
    GET_CONFIG(uint32_t, nack_maxsize, Rtc::kNackMaxSize);
    while (_nack_send_status.size() > nack_maxsize) {
        _nack_send_status.erase(_nack_send_status.begin());
    }
}

uint64_t NackContext::reSendNack() {
    set<uint16_t> nack_rtp;
    auto now = getCurrentMillisecond();
    GET_CONFIG(uint32_t, nack_maxms, Rtc::kNackMaxMS);
    GET_CONFIG(uint32_t, nack_maxcount, Rtc::kNackMaxCount);
    GET_CONFIG(float, nack_intervalratio, Rtc::kNackIntervalRatio);
    // 1. 遍历所有未收到重传的丢包，筛选出本轮需要再次请求的 seq
    for (auto it = _nack_send_status.begin(); it != _nack_send_status.end();) {
        // 1.1 超时放弃：从首次 NACK 起已超过 nackMaxMS
        if (now - it->second.first_stamp > nack_maxms) {
            // 该rtp丢失太久了，不再要求重传  [AUTO-TRANSLATED:a0a1e471]
            // This rtp has been lost for too long, no longer require retransmission.
            it = _nack_send_status.erase(it);
            continue;
        }
        // 1.2 间隔未到：距上次 NACK 不足 nackIntervalRatio * RTT（默认 1 倍 RTT），说明重传包可能还在路上
        if (now - it->second.update_stamp < nack_intervalratio * _rtt) {
            // 距离上次nack不足2倍的rtt，不用再发送nack  [AUTO-TRANSLATED:0e7edf4d]
            // The distance from the last nack is less than 2 times the rtt, no need to send nack again.
            ++it;
            continue;
        }
        // 1.3 需要重发：加入本轮列表、更新时间戳并累加次数；达到 nackMaxCount 时本轮仍会发送，之后不再跟踪
        // 此rtp需要请求重传  [AUTO-TRANSLATED:c29d8eb5]
        // This rtp needs to request retransmission.
        nack_rtp.emplace(it->first);
        // 更新nack发送时间戳  [AUTO-TRANSLATED:16ef9fac]
        // Update the nack sending timestamp.
        it->second.update_stamp = now;
        if (++(it->second.nack_count) == nack_maxcount) {
            // nack次数太多，移除之  [AUTO-TRANSLATED:1b684a9c]
            // Too many nack times, remove it.
            it = _nack_send_status.erase(it);
            continue;
        }
        ++it;
    }

    // 2. 把升序的待重发 seq 打包成若干 FCI_NACK：
    //    第一个 seq 作为 PID，与 PID 相差 1~16 的 seq 置入 BLP 的对应位；相差超过 16 时先发出当前 FCI，
    //    并以当前 seq 作为下一个 FCI 的 PID（该分支不递增迭代器，下一轮循环重新处理当前 seq）。
    //    std::set 按数值排序，跨 65535 -> 0 回绕的 seq 会被拆到不同 FCI 中，只影响打包效率
    int pid = -1;
    vector<bool> vec;
    for (auto it = nack_rtp.begin(); it != nack_rtp.end();) {
        if (pid == -1) {
            pid = *it;
            vec.assign(FCI_NACK::kBitSize, false);
            ++it;
            continue;
        }
        auto inc = *it - pid;
        if (inc > (ssize_t)FCI_NACK::kBitSize) {
            // 新的nack包  [AUTO-TRANSLATED:aec9b818]
            // New nack packet.
            doNack(FCI_NACK(pid, vec), false);
            pid = -1;
            continue;
        }
        // 这个包丢了  [AUTO-TRANSLATED:60f91f2f]
        // This packet is lost.
        vec[inc - 1] = true;
        ++it;
    }
    // 3. 发出最后一个尚未发送的 FCI（record_nack=false：状态已在第 1 步更新）
    if (pid != -1) {
        doNack(FCI_NACK(pid, vec), false);
    }

    // 4. 返回值作为 RtpChannel 中 NACK 定时器的下次触发间隔；_rtt 下限为 10ms
    // 没有任何包需要重传时返回0，否则返回下次重传间隔(不得低于5ms)  [AUTO-TRANSLATED:c326264d]
    // Return 0 when there are no packets to retransmit, otherwise return the next retransmission interval (not less than 5ms).
    return _nack_send_status.empty() ? 0 : _rtt;
}

} // namespace mediakit
