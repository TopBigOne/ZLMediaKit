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
 * @file IceSession.cpp
 * @brief IceSession（STUN/TURN 服务会话）与 IceSessionManager 的实现，接口说明见 IceSession.hpp。
 */

#include "IceSession.hpp"
#include "Util/util.h"
#include "Common/config.h"
#include "WebRtcTransport.h"

using namespace std;
using namespace toolkit;

namespace mediakit {

/**
 * @brief 解析 STUN 报文并按其 USERNAME 属性在 IceSessionManager 中查找会话（仅供 IceSession::queryPoller 使用）。
 * @param data 报文数据
 * @param size 报文长度
 * @return 找到的会话；不是 STUN 报文或未找到时返回 nullptr
 * @warning 报文不含 USERNAME 时 getUsername() 返回空串，会触发 getItem() 中的 assert（debug 构建）。
 */
static IceSession::Ptr queryIceTransport(uint8_t *data, size_t size) {
    auto packet = RTC::StunPacket::parse((const uint8_t *)data, size);
    if (!packet) {
        WarnL << "parse stun error";
        return nullptr;
    }

    auto username = packet->getUsername();
    return IceSessionManager::Instance().getItem(username);
}

////////////  IceSession //////////////////////////
IceSession::IceSession(const Socket::Ptr &sock) : Session(sock) {
    TraceL << getIdentifier();
    _over_tcp = sock->sockType() == SockNum::Sock_TCP;
    // 所有会话共用配置中的固定 ufrag / pwd 作为 STUN / TURN 认证凭据；IceServer 绑定本会话的 poller
    GET_CONFIG(string, iceUfrag, Rtc::kIceUfrag);
    GET_CONFIG(string, icePwd, Rtc::kIcePwd);
    _ice_transport = std::make_shared<IceServer>(this, iceUfrag, icePwd, getPoller());
    _ice_transport->initialize();
}

IceSession::~IceSession() {
    TraceL << getIdentifier();
}

EventPoller::Ptr IceSession::queryPoller(const Buffer::Ptr &buffer) {
    auto transport = queryIceTransport((uint8_t *)buffer->data(), buffer->size());
    return transport ? transport->getPoller() : nullptr;
}

void IceSession::onRecv(const Buffer::Ptr &buffer) {
    // TraceL;
    if (_over_tcp) {
        input(buffer->data(), buffer->size());
    }
    else{
        onRecv_l(buffer->data(), buffer->size());
    }
}

void IceSession::onRecv_l(const char* buffer, size_t size) {
    _alive_ticker.resetTime();
    // 首次收到数据时创建指向本会话 socket 的 Pair（不带对端地址，回复时直接用该 socket 发送）
    if (!_session_pair) {
        _session_pair = std::make_shared<IceTransport::Pair>(shared_from_this());
    }
    _ice_transport->processSocketData((const uint8_t *)buffer, size, _session_pair);
}

void IceSession::onError(const SockException &err) {
    InfoL;
    if (_ice_transport) {
        _ice_transport->releaseSessionResources();
    }
    // 消除循环引用
    _session_pair = nullptr;
}

void IceSession::onManager() {
    // 1. TCP 会话的存活由连接本身决定，不做空闲检查
    if (_over_tcp) {
        return;
    }

    // 2. 超时配置为 0 表示关闭 UDP 空闲超时
    GET_CONFIG(uint32_t, ice_session_timeout_sec, Rtc::kIceSessionTimeoutSec);
    if (!ice_session_timeout_sec) {
        return;
    }

    // 3. 距最近一次收到数据未超过阈值（秒转 ms）则保持
    if (_alive_ticker.elapsedTime() <= static_cast<uint64_t>(ice_session_timeout_sec) * 1000) {
        return;
    }

    if (_ice_transport && _ice_transport->hasAllocation()) {
        // Keep the UDP ICE session alive while TURN allocation exists. After the allocation timer releases
        // relay resources, the next manager tick closes this idle session.
        return;
    }

    // 4. 超时：释放 IceServer 资源、打破循环引用，然后关闭会话
    InfoL << "ICE UDP session timeout: " << getIdentifier();
    if (_ice_transport) {
        _ice_transport->releaseSessionResources();
    }
    _session_pair = nullptr;
    shutdown(SockException(Err_timeout, "ice udp session timeout"));
}

ssize_t IceSession::onRecvHeader(const char *data, size_t len) {
    // len 包含 2 字节长度前缀（onSearchPacketTail 保证 len >= 2）
    onRecv_l(data + 2, len - 2);
    return 0;
}

const char *IceSession::onSearchPacketTail(const char *data, size_t len) {
    if (len < 2) {
        // Not enough data
        return nullptr;
    }
    // 2 字节大端长度前缀，表示其后负载的字节数
    // 注：标准 TURN over TCP（RFC 5766）中 STUN / ChannelData 自带长度、不加此前缀，这里的分帧方式与之不同
    uint16_t length = (((uint8_t *)data)[0] << 8) | ((uint8_t *)data)[1];
    if (len < (size_t)(length + 2)) {
        // Not enough data
        return nullptr;
    }
    // Return the end of the RTP packet
    return data + 2 + length;
}

void IceSession::onIceTransportRecvData(const toolkit::Buffer::Ptr& buffer, const IceTransport::Pair::Ptr& pair) {
    _ice_transport->processSocketData((const uint8_t *)buffer->data(), buffer->size(), pair);
}

void IceSession::onIceTransportGatheringCandidate(const IceTransport::Pair::Ptr& pair, const CandidateInfo& candidate) {
    DebugL << candidate.dumpString();
}

void IceSession::onIceTransportDisconnected() {
    InfoL << getIdentifier();
}

void IceSession::onIceTransportCompleted() {
    InfoL << getIdentifier();
}

////////////  IceSessionManager //////////////////////////

IceSessionManager &IceSessionManager::Instance() {
    static IceSessionManager s_instance;
    return s_instance;
}

// 以下三个函数均在 _mtx 保护下访问 _map，可跨线程调用；_map 只保存弱引用，不影响会话生命周期
void IceSessionManager::addItem(const std::string& key, const IceSession::Ptr &ptr) {
    std::lock_guard<std::mutex> lck(_mtx);
    _map[key] = ptr;
}

IceSession::Ptr IceSessionManager::getItem(const std::string& key) {
    assert(!key.empty());
    std::lock_guard<std::mutex> lck(_mtx);
    auto it = _map.find(key);
    if (it == _map.end()) {
        return nullptr;
    }
    return it->second.lock();
}

void IceSessionManager::removeItem(const std::string& key) {
    std::lock_guard<std::mutex> lck(_mtx);
    _map.erase(key);
}

}// namespace mediakit
