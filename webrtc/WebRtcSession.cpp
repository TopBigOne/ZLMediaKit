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
 * @file WebRtcSession.cpp
 * @brief WebRTC 媒体端口 UDP/TCP 会话的实现，设计说明见 WebRtcSession.h。
 */

#include "WebRtcSession.h"
#include "Util/util.h"
#include "Network/TcpServer.h"
#include "Common/config.h"
#include "IceTransport.hpp"
#include "WebRtcTransport.h"

using namespace std;
using namespace toolkit;

namespace mediakit {

/**
 * @brief 从 STUN 包的 USERNAME 属性中取出本端 ICE ufrag，用作 WebRtcTransportManager 的查找 key。
 *
 * 对端发来的连通性检查 Binding Request 中，USERNAME = "接收方(本端)ufrag:发送方(对端)ufrag"
 * (RFC 8445 §7.2.2)，取冒号前的部分即本端 ufrag，也就是 transport 的 identifier。
 * @param buf 数据包
 * @param len 数据包长度，单位字节
 * @return 本端 ufrag；不是 STUN 包或解析失败时返回空串；没有 USERNAME 属性时也是空串
 * @note 这里不检查消息类型，也不校验 MESSAGE-INTEGRITY，只用于路由。
 */
static string getUserName(const char *buf, size_t len) {
    if (!RTC::StunPacket::isStun((const uint8_t *) buf, len)) {
        return "";
    }
    auto packet = RTC::StunPacket::parse((const uint8_t *) buf, len);
    if (!packet) {
        return "";
    }

    // 收到binding request请求  [AUTO-TRANSLATED:eff4d773]
    // Received binding request
    auto vec = split(packet->getUsername(), ":");
    return vec[0];
}

EventPoller::Ptr WebRtcSession::queryPoller(const Buffer::Ptr &buffer) {
    // UDP 首包必须是携带 USERNAME 的 STUN 包，才能据此找到 transport 及其 poller
    auto user_name = getUserName(buffer->data(), buffer->size());
    if (user_name.empty()) {
        return nullptr;
    }
    auto ret = WebRtcTransportManager::Instance().getItem(user_name);
    return ret ? ret->getPoller() : nullptr;
}

////////////////////////////////////////////////////////////////////////////////

WebRtcSession::WebRtcSession(const Socket::Ptr &sock) : Session(sock) {
    _over_tcp = sock->sockType() == SockNum::Sock_TCP;
}

void WebRtcSession::attachServer(const Server &server) {
    // 对 UdpServer 也会做这个 static_pointer_cast，但 _server 只在 TCP 迁移路径中使用
    _server = std::static_pointer_cast<toolkit::TcpServer>(const_cast<Server &>(server).shared_from_this());
}

void WebRtcSession::onRecv_l(const char *data, size_t len) {
    if (_find_transport) {
        // 只允许寻找一次transport  [AUTO-TRANSLATED:446fae53]
        // Only allow searching for transport once
        _find_transport = false;
        // 1. 用首包 STUN USERNAME 中的本端 ufrag 查找 transport；找不到时 CHECK 抛异常，会话被关闭
        auto user_name = getUserName(data, len);
        auto transport = WebRtcTransportManager::Instance().getItem(user_name);
        CHECK(transport);

        // WebRtcTransport在其他poller线程上，需要切换poller线程并重新创建WebRtcSession对象  [AUTO-TRANSLATED:7e5534cf]
        // WebRtcTransport is on another poller thread, need to switch poller thread and recreate WebRtcSession object
        // 2. 线程不一致时迁移(实际只会发生在 TCP，UDP 已由 queryPoller 保证在同一线程)
        if (!transport->getPoller()->isCurrentThread()) {
            auto sock = Socket::createSocket(transport->getPoller(), false);
            // 1、克隆socket(fd不变)，切换poller线程到WebRtcTransport所在线程  [AUTO-TRANSLATED:f930bfab]
            // 1. Clone socket (fd remains unchanged), switch poller thread to the thread where WebRtcTransport is located
            auto on_complete = sock->cloneSocket(*(getSock()));
            auto server = _server;
            // 拷贝首包，以便在新会话中重放
            std::string str(data, len);
            // on_complete在创建WebRtcSession后才析构(才开始网络事件监听)
            // 在 transport 所在线程执行：服务器已销毁时什么也不做(克隆的 socket 随 lambda 释放)
            sock->getPoller()->async([sock, server, str, on_complete](){
                auto strong_server = server.lock();
                if (strong_server) {
                    auto session = static_pointer_cast<WebRtcSession>(strong_server->createSession(sock));
                    // 2、创建新的WebRtcSession对象(绑定到WebRtcTransport所在线程)，重新处理一遍ice binding request命令  [AUTO-TRANSLATED:c75203bb]
                    // 2. Create a new WebRtcSession object (bound to the thread where WebRtcTransport is located), reprocess the ice binding request command
                    session->onRecv_l(str.data(), str.size());
                }
            });
            // 3、销毁原先的socket和WebRtcSession(原先的对象跟WebRtcTransport不在同一条线程)  [AUTO-TRANSLATED:a6d6d63f]
            // 3. Destroy the original socket and WebRtcSession (the original object is not on the same thread as WebRtcTransport)
            throw std::runtime_error("webrtc over tcp change poller: " + getPoller()->getThreadName() + " -> " + sock->getPoller()->getThreadName());
        }
        // 3. 同一线程：绑定 transport
        _transport = std::move(transport);
        InfoP(this);
    }
    // 4. 刷新活跃时间并把数据交给 transport(内部区分 STUN/DTLS/SRTP/SRTCP)；
    //    传入自身作为 socket，transport 据此建立/更新 ICE 候选对
    _ticker.resetTime();
    CHECK(_transport);
    auto self = static_pointer_cast<WebRtcSession>(shared_from_this());
    _transport->inputSockData(data, len, self);
}

void WebRtcSession::onRecv(const Buffer::Ptr &buffer) {
    if (_over_tcp) {
        input(buffer->data(), buffer->size());
    } else {
        onRecv_l(buffer->data(), buffer->size());
    }
}

void WebRtcSession::onError(const SockException &err) {
    // udp链接超时，但是rtc链接不一定超时，因为可能存在链接迁移的情况  [AUTO-TRANSLATED:aaa9672f]
    // UDP connection timeout, but RTC connection may not timeout, because there may be connection migration
    // 在udp链接迁移时，新的WebRtcSession对象将接管WebRtcTransport对象的生命周期  [AUTO-TRANSLATED:7e7d19df]
    // When UDP connection migrates, the new WebRtcSession object will take over the life cycle of the WebRtcTransport object
    // 本WebRtcSession对象将在超时后自动销毁  [AUTO-TRANSLATED:bc903a06]
    // This WebRtcSession object will be automatically destroyed after timeout
    WarnP(this) << err;

    // 从未绑定 transport 的会话无需清理
    if (!_transport) {
        return;
    }
    // 把 transport 引用转移到异步任务(may_sync=false，确保在当前调用栈退出后才执行)
    auto self = static_pointer_cast<WebRtcSession>(shared_from_this());
    auto transport = std::move(_transport);
    getPoller()->async([transport, self]() mutable {
        // 延时减引用，防止使用transport对象时，销毁对象  [AUTO-TRANSLATED:09dd6609]
        // Delay decrementing the reference count to prevent the object from being destroyed when using the transport object
        transport->removePair(self.get());
        // 确保transport在Session对象前销毁，防止WebRtcTransport::onDestory()时获取不到Session对象  [AUTO-TRANSLATED:acd8bd77]
        // Ensure that the transport is destroyed before the Session object to prevent WebRtcTransport::onDestory() from not being able to get the Session object
        transport = nullptr;
    }, false);
}

void WebRtcSession::onManager() {
    GET_CONFIG(float, timeoutSec, Rtc::kTimeOutSec);
    // 1. 建立超过 timeoutSec 秒仍未绑定 transport：视为非法连接
    // 2. 超过 timeoutSec 秒未收到任何数据：视为超时
    if (!_transport && _ticker.createdTime() > timeoutSec * 1000) {
        shutdown(SockException(Err_timeout, "illegal webrtc connection"));
        return;
    }
    if (_ticker.elapsedTime() > timeoutSec * 1000) {
        shutdown(SockException(Err_timeout, "webrtc connection timeout"));
        return;
    }
}

ssize_t WebRtcSession::onRecvHeader(const char *data, size_t len) {
    // 跳过 RFC 4571 的 2 字节长度头
    onRecv_l(data + 2, len - 2);
    return 0;
}

const char *WebRtcSession::onSearchPacketTail(const char *data, size_t len) {
    if (len < 2) {
        // 数据不够  [AUTO-TRANSLATED:830a2785]
        // Not enough data
        return nullptr;
    }
    // RFC 4571 §2：16 位大端长度，不含长度字段本身
    uint16_t length = (((uint8_t *)data)[0] << 8) | ((uint8_t *)data)[1];
    if (len < (size_t)(length + 2)) {
        // 数据不够  [AUTO-TRANSLATED:830a2785]
        // Not enough data
        return nullptr;
    }
    // 返回rtp包末尾  [AUTO-TRANSLATED:5134cf6f]
    // Return the end of the RTP packet
    return data + 2 + length;
}

}// namespace mediakit
