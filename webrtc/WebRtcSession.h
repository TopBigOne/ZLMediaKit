/*
 * Copyright (c) 2016-present The ZLMediaKit project authors. All Rights Reserved.
 *
 * This file is part of ZLMediaKit(https://github.com/ZLMediaKit/ZLMediaKit).
 *
 * Use of this source code is governed by MIT-like license that can be found in the
 * LICENSE file in the root of the source tree. All contributing project authors
 * may be found in the AUTHORS file in the root of the source tree.
 */


#ifndef ZLMEDIAKIT_WEBRTCSESSION_H
#define ZLMEDIAKIT_WEBRTCSESSION_H

/**
 * @file WebRtcSession.h
 * @brief WebRTC 媒体端口(rtc.port 的 UDP 与 rtc.tcpPort 的 TCP)上的网络会话：把收到的数据交给对应的 WebRtcTransport。
 *
 * 一个 WebRtcTransport(一次 WebRTC 会话)可能对应多个 WebRtcSession(ICE 候选地址对、UDP 地址迁移等)。
 * 本会话通过对端发来的第一个 STUN Binding Request 中 USERNAME 属性("本端ufrag:对端ufrag"，
 * RFC 8445 §7.2.2)的本端 ufrag 部分，在 WebRtcTransportManager 中找到对应的 transport ——
 * zl 生成本端 ICE ufrag 时直接使用 transport 的 identifier(见 WebRtcTransport.cpp)。
 *
 * TCP 传输时按 RFC 4571 §2 分帧：每个包前面有 2 字节网络字节序的长度字段。
 *
 * 相关文件：WebRtcTransport.h(transport 与 WebRtcTransportManager)、StunPacket.hpp(STUN 解析)、
 * server/main.cpp(UdpServer 的 setOnCreateSocket 中调用 queryPoller，并启动本会话的 UDP/TCP 服务)。
 */

#include "WebRtcTransport.h"
#include "Network/Session.h"
#include "Http/HttpRequestSplitter.h"

namespace toolkit {
    class TcpServer;
}

namespace mediakit {

class WebRtcTransportImp;

/**
 * @brief WebRTC 媒体数据的 UDP/TCP 会话，负责定位 transport、TCP 分帧、poller 线程迁移和超时管理。
 *
 * 生命周期：由 UdpServer/TcpServer 在收到新的对端地址/新连接时创建并持有。会话通过 _transport
 * 强引用 transport；出错时在 onError 中把自己从 transport 的 ICE 候选对中移除并释放引用。
 *
 * 线程模型：所有处理都在本会话 poller 线程中进行，且要求与 transport 在同一 poller 线程：
 *   - UDP：UdpServer 创建会话 socket 前先调用 queryPoller()，直接在 transport 所在 poller 上创建；
 *   - TCP：连接已被分配到某个 poller，若与 transport 不同，则在 onRecv_l 中克隆 socket 到 transport 的
 *     poller、重建一个 WebRtcSession 并重放首包，然后抛异常销毁当前会话(见 onRecv_l)。
 */
class WebRtcSession : public toolkit::Session, public HttpRequestSplitter {
public:
    /**
     * @brief 构造会话，并根据 socket 类型记录是否为 TCP(决定是否启用 RFC 4571 分帧)。
     * @param sock 会话 socket
     */
    WebRtcSession(const toolkit::Socket::Ptr &sock);

    /**
     * @brief 记录所属服务器，TCP 迁移 poller 时需要用它重新创建会话。
     * @param server 所属服务器
     * @note 无论 UDP 还是 TCP 都会被 static_pointer_cast 为 TcpServer 保存，但只有 TCP 迁移路径会真正使用它。
     */
    void attachServer(const toolkit::Server &server) override;
    /**
     * @brief 收到网络数据：TCP 先经 HttpRequestSplitter 按 2 字节长度分帧，UDP 直接整包处理。
     * @param buffer 收到的数据
     */
    void onRecv(const toolkit::Buffer::Ptr &) override;
    /**
     * @brief 会话出错/断开：从 transport 中移除本会话对应的候选对并释放 transport 引用；transport 本身不一定结束。
     * @param err 错误原因
     */
    void onError(const toolkit::SockException &err) override;
    /**
     * @brief 定时检查：一直没有找到 transport 或长时间未收到数据时关闭会话。
     * @note 超时时间取配置 rtc.timeoutSec(秒)。
     */
    void onManager() override;
    /**
     * @brief 根据 UDP 首包查询应当处理它的 poller(供 UdpServer::setOnCreateSocket 使用)。
     * @param buffer 收到的第一个 UDP 包
     * @return 对应 transport 所在的 poller；不是 STUN 包、没有 USERNAME 或找不到 transport 时返回 nullptr
     *         (main.cpp 中此时会丢弃该包，不创建会话)
     */
    static toolkit::EventPoller::Ptr queryPoller(const toolkit::Buffer::Ptr &buffer);

protected:
    /// 本会话所属的 transport，在收到第一个包时通过 STUN USERNAME 查找得到；onError 时释放
    WebRtcTransportImp::Ptr _transport;

private:
    //// HttpRequestSplitter override ////
    /**
     * @brief 收到一个完整的 RFC 4571 帧(含 2 字节长度头)，去掉长度头后交给 onRecv_l。
     * @param data 帧起始地址(指向长度字段)
     * @param len 帧总长度(2 + 负载长度)
     * @return 固定返回 0，表示该"头"之后没有 content 部分，下一个包重新从帧头开始解析
     */
    ssize_t onRecvHeader(const char *data, size_t len) override;
    /**
     * @brief 在 TCP 字节流中查找一个完整帧的结尾。
     * @param data 缓存数据起始地址
     * @param len 缓存数据长度，单位字节
     * @return 完整帧的结尾指针(data + 2 + 负载长度)；数据不足 2 字节或不足一帧时返回 nullptr 等待更多数据
     */
    const char *onSearchPacketTail(const char *data, size_t len) override;

    /**
     * @brief 处理一个完整的包(STUN/DTLS/SRTP/SRTCP)：首次调用时定位 transport(必要时迁移线程)，之后交给 transport。
     * @param data 包数据
     * @param len 包长度，单位字节
     * @throw std::runtime_error TCP 会话需要切换 poller 时，在安排好新会话后抛出以销毁当前会话
     * @note 首包找不到 transport 时 CHECK 失败抛异常，会话被关闭。
     */
    void onRecv_l(const char *data, size_t len);

private:
    /// 是否为 TCP 会话(构造时根据 socket 类型确定)；TCP 时启用 RFC 4571 分帧
    bool _over_tcp = false;
    /// 是否还需要查找 transport；只在第一个包时查找一次，之后置为 false
    bool _find_transport = true;
    /// 计时器：createdTime 用于判断"建立后一直未绑定 transport"，elapsedTime 为距离上次收到数据的时间(ms)
    toolkit::Ticker _ticker;
    /// 所属服务器(弱引用)，TCP 迁移 poller 时用来创建新会话
    std::weak_ptr<toolkit::TcpServer> _server;
};

}// namespace mediakit

#endif //ZLMEDIAKIT_WEBRTCSESSION_H
