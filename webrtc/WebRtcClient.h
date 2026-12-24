/*
 * Copyright (c) 2016-present The ZLMediaKit project authors. All Rights Reserved.
 *
 * This file is part of ZLMediaKit(https://github.com/ZLMediaKit/ZLMediaKit).
 *
 * Use of this source code is governed by MIT-like license that can be found in the
 * LICENSE file in the root of the source tree. All contributing project authors
 * may be found in the AUTHORS file in the root of the source tree.
 */

#ifndef ZLMEDIAKIT_WEBRTC_CLIENT_H
#define ZLMEDIAKIT_WEBRTC_CLIENT_H

/**
 * @file WebRtcClient.h
 * @brief zl 作为 WebRTC 客户端主动连接其它服务器的公共逻辑：解析 webrtc:// URL，并通过
 *        WHEP/WHIP(HTTP 信令，SFU 模式)或自定义 WebSocket 信令(P2P 模式)完成 SDP 协商和 ICE 建连。
 *
 * 具体的拉流/推流业务由子类实现：
 *   - WebRtcProxyPlayer(.h/.cpp)：从远端拉流，对接 PlayerProxy 体系；
 *   - WebRtcProxyPusher(.h/.cpp)：把本地流推到远端，对接 PusherProxy 体系。
 * 子类负责创建 _transport(WebRtcTransport 派生类，Role::CLIENT)，本类负责信令交互。
 * P2P 模式使用 WebRtcSignalingPeer(WebRtcSignalingPeer.h)作为主叫与信令服务器交互。
 */

#include "Http/HttpRequester.h"
#include "Sdp.h"
#include "WebRtcTransport.h"
#include "WebRtcSignalingPeer.h"
#include <memory>
#include <string>

namespace mediakit {

// 解析webrtc 信令url的工具类
/**
 * @brief 解析 webrtc 信令 URL，得到 WHEP/WHIP 协商地址或 P2P 信令服务器地址及目标房间。
 *
 * 支持的格式(见 WebRtcClient.cpp 中 parse 上方注释和 USAGE.md)：
 *   - webrtc[s]://host:port/app/stream?signaling_protocols=0             WHEP/WHIP(SFU)
 *   - webrtc[s]://host:port/app/stream?signaling_protocols=1&peer_room_id=xxx   WebSocket P2P
 * 只是一个数据结构，由 WebRtcClient 子类在 play/publish 时调用 parse 填充。
 */
class WebRTCUrl {
public:
    /// schema 是否为 webrtcs(不区分大小写)；URL 中没有 "://" 时该字段不会被赋值
    bool _is_ssl;
    /// 原始完整 URL
    std::string _full_url;
    /// WHEP/WHIP 协商地址："http(s)://host:port/index/api/whep(拉流)或 whip(推流)?app=..&stream=..[&原始参数]"，
    /// 即按 zl 自身的 HTTP API 路径拼接
    std::string _negotiate_url; // for whep or whip
    /// WHEP/WHIP 会话资源地址，取自协商应答的 Location 头，结束时向其发送 HTTP DELETE；需为绝对 URL
    std::string _delete_url; // for whep or whip
    /// 预留字段，目前未被使用
    std::string _target_secret;
    /// URL 中 '?' 之后的原始参数串(不含 '?')
    std::string _params;
    /// 服务器地址(ip 或域名)
    std::string _host;
    /// 服务器端口；URL 未指定时 webrtc 默认 80，webrtcs 默认 443
    uint16_t _port;
    /// 虚拟主机：默认取 host(为 localhost/IP 或未开启虚拟主机时为 __defaultVhost__)，可被参数 vhost 覆盖
    std::string _vhost;
    /// 应用名，URL 路径第一段
    std::string _app;
    /// 流 id，URL 路径第二段及之后的部分(可以包含 '/')
    std::string _stream;
    /// 信令协议，取自参数 signaling_protocols：0 为 WHEP/WHIP(默认)，1 为 WebSocket P2P
    WebRtcTransport::SignalingProtocols _signaling_protocols = WebRtcTransport::SignalingProtocols::WHEP_WHIP;
    /// P2P 模式下要呼叫的目标房间 id，取自参数 peer_room_id
    std::string _peer_room_id; // peer room_id

public:
    /**
     * @brief 解析 URL 并填充各字段。
     * @param url webrtc:// 或 webrtcs:// URL
     * @param isPlayer true 时协商地址使用 /index/api/whep，false 时使用 /index/api/whip
     * @note splitUrl、stoi 等在 URL 非法时可能抛异常，调用方(play/publish)会捕获并以失败回调。
     */
    void parse(const std::string &url, bool isPlayer);

private:
};

// 实现了webrtc代理功能
/**
 * @brief WebRTC 客户端基类：负责信令协商(WHEP/WHIP 或 WebSocket P2P)、ICE 建连触发和结束时的挂断。
 *
 * 生命周期：由子类(WebRtcProxyPlayerImp / WebRtcProxyPusherImp)通过 PlayerBase::createPlayer /
 * PusherBase::createPusher 创建，被 PlayerProxy / PusherProxy 持有；析构时调用 doBye() 通知远端结束会话。
 * _transport 由子类在 startConnect 中创建；WebRtcTransportImp 创建后会自我强引用，直到 shutdown 才释放。
 *
 * 线程模型：异步回调(HTTP 应答、信令应答)通过 weak_ptr 判断对象是否仍存活；
 * 回调运行在 HttpRequester / WebRtcSignalingPeer 各自的 poller 线程中，本类没有再切换线程。
 *
 * WHEP/WHIP 流程：
 * @code
 *  WebRtcClient                                  远端 zl HTTP 服务
 *     | _transport->createOfferSdp()                   |
 *     |-- POST _negotiate_url (application/sdp, offer) ->|
 *     |<- 201 + Location 头 + answer SDP ----------------|
 *     | setAnswerSdp -> onNegotiateFinish                 |
 *     | connectivityCheckForSFU(用 answer 中的 candidate) -> ICE -> DTLS -> SRTP
 *     |-- DELETE _delete_url(doBye) --------------------->|
 * @endcode
 * WebSocket P2P 流程见 WebRtcSignalingPeer.h 中的时序图：connect -> regist -> checkIn(offer) ->
 * 收到 answer -> onNegotiateFinish -> 用注册得到的 ICE server 收集 candidate 并经信令交换 -> checkOut/unregist。
 */
class WebRtcClient : public std::enable_shared_from_this<WebRtcClient> {
public:
    /// 客户端强引用
    using Ptr = std::shared_ptr<WebRtcClient>;

    /**
     * @brief 构造客户端。
     * @param poller 运行所在 poller；为空时从 EventPollerPool 中选取
     */
    WebRtcClient(toolkit::EventPoller::Ptr poller);
    /**
     * @brief 析构时调用 doBye()，协商完成过的会话会向远端发送 DELETE 或 bye/unregister。
     */
    virtual ~WebRtcClient();

    /**
     * @brief 获取所属 poller。
     * @return poller 引用
     */
    const toolkit::EventPoller::Ptr &getPoller() const { return _poller; }
    /**
     * @brief 替换所属 poller。
     * @param poller 新 poller
     */
    void setPoller(toolkit::EventPoller::Ptr poller) { _poller = std::move(poller); }

    // 获取WebRTC transport，用于API查询
    /**
     * @brief 获取当前的 WebRTC transport(供 getWebrtcProxyPlayerInfo 等接口及统计使用)。
     * @return transport；尚未创建或已被释放时为空
     */
    const WebRtcTransport::Ptr &getWebRtcTransport() const { return _transport; }

protected:
    /**
     * @brief 是否为拉流客户端。
     * @return true 为拉流(WHEP / call type=play)，false 为推流(WHIP / call type=push)
     */
    virtual bool isPlayer() = 0;
    /**
     * @brief 开始连接。基类实现只调用 doNegotiate()；子类重写时须先创建 _transport 再调用基类实现。
     */
    virtual void startConnect();
    /**
     * @brief 协商或连接结果回调，由子类转换成 onPlayResult / onPublishResult / onShutdown。
     * @param ex 结果，空表示成功
     */
    virtual void onResult(const toolkit::SockException &ex) = 0;
    /**
     * @brief 已收到并设置 answer SDP：置 _is_negotiate_finished，并按信令模式开始 ICE 建连。
     *
     * P2P 模式用注册时得到的 ICE server 收集本端 candidate，经信令发给对端；
     * WHEP/WHIP 模式直接对 answer 中携带的 candidate 做连通性检查。
     */
    virtual void onNegotiateFinish();
    /**
     * @brief 获取信令超时时间。
     * @return 秒；基类取配置 rtc.timeoutSec，配置值为 0 时返回 5 秒
     */
    virtual float getTimeOutSec();

    /**
     * @brief 根据 _url._signaling_protocols 选择协商方式。
     * @throw std::invalid_argument 信令协议既不是 WHEP_WHIP 也不是 WEBSOCKET 时抛出
     */
    void doNegotiate();
    /**
     * @brief P2P 模式：新建 WebRtcSignalingPeer，以随机房间 "ringing_<16 位随机串>" 注册后发起呼叫(checkIn)。
     * @note 当前每一路呼叫都使用独立的信令连接，不复用已有的房间保持器。
     */
    void doNegotiateWebsocket();
    /**
     * @brief WHEP/WHIP 模式：POST offer 到 _negotiate_url，201 时取 answer 和 Location，否则以失败回调。
     */
    void doNegotiateWhepOrWhip();
    /**
     * @brief P2P 模式：通过 _peer 向 _url._peer_room_id 发起 call，收到 answer 后 setAnswerSdp 并进入 onNegotiateFinish。
     */
    void checkIn();
    /**
     * @brief 结束会话：仅当协商已完成时执行一次，WHEP/WHIP 发 DELETE，P2P 发 bye 并注销房间。
     * @throw std::invalid_argument 信令协议非法时抛出(正常流程下协商完成意味着协议合法)
     */
    void doBye();
    /**
     * @brief WHEP/WHIP 模式：向 _delete_url 发送 HTTP DELETE，结果只打印日志；请求异常被吞掉(可能在析构中调用)。
     */
    void doByeWhepOrWhip();
    /**
     * @brief P2P 模式：发送 bye 并注销临时房间。
     */
    void checkOut();

    /**
     * @brief P2P 模式：让 _transport 用指定 ICE server 收集 candidate，每收集到一个就经信令发给对端。
     * @param ice_server 注册信令服务器时下发的 STUN/TURN 服务器
     */
    void gatheringCandidate(IceServerInfo::Ptr ice_server);
    /**
     * @brief WHEP/WHIP 模式：对 answer SDP 中的 candidate 逐个发起 ICE 连通性检查。
     */
    void connectivityCheck();
    /**
     * @brief 把本端收集到的 candidate 通过 _peer 发给对端。
     * @param candidate candidate 属性串
     * @param ufrag 对应 ICE ufrag
     * @param pwd 对应 ICE pwd
     */
    void candidate(const std::string &candidate, const std::string &ufrag, const std::string &pwd);

protected:
    /// 所属 poller
    toolkit::EventPoller::Ptr _poller;

    // for _negotiate_sdp
    /// 解析后的目标 URL 信息
    WebRTCUrl _url;
    /// P2P 模式下的信令客户端(主叫)，WHEP/WHIP 模式下为空
    WebRtcSignalingPeer::Ptr _peer = nullptr;
    /// WebRTC transport，由子类在 startConnect 中创建(拉流为 WebRtcPlayerClient，推流为 WebRtcPlayer)
    WebRtcTransport::Ptr _transport = nullptr;
    /// 是否已完成 SDP 协商；决定失败时走 onPlayResult/onPublishResult 还是 onShutdown，以及 doBye 是否需要执行
    bool _is_negotiate_finished = false;

};

} /*namespace mediakit */
#endif /* ZLMEDIAKIT_WEBRTC_CLIENT_H */
