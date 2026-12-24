/*
 * Copyright (c) 2016-present The ZLMediaKit project authors. All Rights Reserved.
 *
 * This file is part of ZLMediaKit(https://github.com/ZLMediaKit/ZLMediaKit).
 *
 * Use of this source code is governed by MIT-like license that can be found in the
 * LICENSE file in the root of the source tree. All contributing project authors
 * may be found in the AUTHORS file in the root of the source tree.
 */


#ifndef ZLMEDIAKIT_WEBRTC_ICE_SESSION_H
#define ZLMEDIAKIT_WEBRTC_ICE_SESSION_H

/**
 * @file IceSession.hpp
 * @brief zl 内置 STUN/TURN 服务（配置项 rtc.icePort / rtc.iceTcpPort）的网络会话层。
 *
 * - IceSession：toolkit::Session 子类，由 server/main.cpp（或 api/mk_common.cpp）中的 UDP / TCP Server 以
 *   start<IceSession>() 方式在每个客户端连接（UDP 为每个对端地址）上创建；它持有一个 IceServer，
 *   把收到的数据交给 IceServer 处理 STUN Binding 及 TURN Allocate / Refresh / CreatePermission / ChannelBind /
 *   Send 指示与 ChannelData（协议见 IceTransport.hpp：STUN RFC 5389、TURN RFC 5766 / RFC 8656）。
 * - TCP 上使用 2 字节大端长度前缀分帧（与 WebRtcSession 相同，RFC 4571 风格），由 HttpRequestSplitter 完成拆包。
 * - IceSessionManager：按 STUN USERNAME 查找 IceSession 的全局表（目前仓库中没有调用 addItem 的地方）。
 *
 * 配合文件：IceTransport.hpp/.cpp（IceServer 实现）、StunPacket.hpp/.cpp（STUN 编解码）、
 * WebRtcTransport.cpp（rtc.iceUfrag / rtc.icePwd / rtc.iceSessionTimeoutSec 等配置定义）。
 */

#include "Network/Session.h"
#include "IceTransport.hpp"
#include "Http/HttpRequestSplitter.h"

namespace mediakit {

/**
 * @brief STUN/TURN 服务端的单个客户端会话。
 *
 * - 生命周期：由 toolkit::Server 在新连接（TCP）或新对端地址（UDP）到来时创建并持有；
 *   TCP 断开或出错时 onError()，UDP 空闲超过 rtc.iceSessionTimeoutSec 且没有 TURN allocation 时在 onManager() 中主动关闭。
 * - 持有关系：持有 IceServer（_ice_transport），并把自身作为 IceServer 的 Listener（裸指针，IceServer 生命周期不超过本对象）；
 *   _session_pair 持有指向本会话 socket 的 Pair，与本对象构成循环引用，在 onError() / 超时关闭时置空打破。
 * - 线程模型：所有回调都在本会话所属的 poller 线程执行，不加锁。
 */
class IceSession : public toolkit::Session, public RTC::IceTransport::Listener, public HttpRequestSplitter {
public:
    using Ptr = std::shared_ptr<IceSession>;
    using WeakPtr = std::weak_ptr<IceSession>;
    /**
     * @brief 构造：判断传输类型，并用配置 rtc.iceUfrag / rtc.icePwd 作为认证凭据创建并初始化 IceServer。
     * @param sock 本会话的 socket（UDP 或 TCP）
     */
    IceSession(const toolkit::Socket::Ptr &sock);
    ~IceSession() override;

    /**
     * @brief 根据 UDP 首包选择会话所属 poller（用于多线程 UDP 服务按会话分配线程）。
     * @param buffer 收到的数据，应为 STUN 报文
     * @return 按 STUN USERNAME 在 IceSessionManager 中找到的会话的 poller；解析失败或未找到时返回 nullptr
     * @note 目前仓库中没有调用此函数的地方，且 IceSessionManager 未被填充，实际总是返回 nullptr。
     */
    static toolkit::EventPoller::Ptr queryPoller(const toolkit::Buffer::Ptr &buffer);

    //// Session override////
    // void attachServer(const Server &server) override;
    /**
     * @brief 收到网络数据：TCP 先经 HttpRequestSplitter 按 2 字节长度前缀拆包，UDP 直接处理。
     * @param buffer 收到的数据
     */
    void onRecv(const toolkit::Buffer::Ptr &) override;
    /**
     * @brief 会话出错或断开：释放 IceServer 的会话与 TURN relay 资源，并置空 _session_pair 打破循环引用。
     * @param err 错误原因
     */
    void onError(const toolkit::SockException &err) override;
    /**
     * @brief 定时管理回调（由 Server 周期调用）：仅对 UDP 会话做空闲超时检查。
     * @note 超时阈值为 rtc.iceSessionTimeoutSec（秒，0 表示不检查）；存在 TURN allocation 时不关闭，
     *       等 IceServer 的 allocation 超时释放后再在下一次检查时关闭。TCP 会话直接返回。
     */
    void onManager() override;

    // ice related callbacks ///
    /**
     * @brief IceTransport::Listener 回调：IceServer 通知收到数据时，原样再交给 IceServer::processSocketData() 处理。
     * @param buffer 数据
     * @param pair 数据来源的收发对
     * @note TURN relay socket 的数据在 IceServer 内部直接处理（processRelayPacket），一般不会走到这里。
     */
    void onIceTransportRecvData(const toolkit::Buffer::Ptr& buffer, const RTC::IceTransport::Pair::Ptr& pair) override;
    /**
     * @brief IceTransport::Listener 回调：收集到 candidate，服务端只打印调试日志。
     * @param pair 收发对
     * @param candidate candidate 信息
     */
    void onIceTransportGatheringCandidate(const RTC::IceTransport::Pair::Ptr& pair, const RTC::CandidateInfo& candidate) override;
    /// IceTransport::Listener 回调：ICE 断开，服务端只打印日志
    void onIceTransportDisconnected() override;
    /// IceTransport::Listener 回调：ICE 完成，服务端只打印日志
    void onIceTransportCompleted() override;

    //// HttpRequestSplitter override ////
    /**
     * @brief TCP 拆出一个完整帧后回调：跳过 2 字节长度前缀，把负载交给 onRecv_l()。
     * @param data 帧起始（含 2 字节长度前缀）
     * @param len 帧总长度（含前缀）
     * @return 0，表示本帧没有额外的 content 部分
     */
    ssize_t onRecvHeader(const char *data, size_t len) override;
    /**
     * @brief TCP 拆包：根据 2 字节大端长度前缀查找帧尾。
     * @param data 缓冲数据
     * @param len 缓冲长度
     * @return 帧尾（前缀 + 负载之后）的位置；数据不足一帧时返回 nullptr，等待更多数据
     */
    const char *onSearchPacketTail(const char *data, size_t len) override;

    /**
     * @brief 处理一个完整的 STUN / TURN ChannelData 报文：刷新存活时间，必要时创建会话 Pair，交给 IceServer。
     * @param data 报文数据（TCP 时已去掉长度前缀）
     * @param len 报文长度
     */
    void onRecv_l(const char *data, size_t len);
protected:
    /// 是否为 TCP 会话（决定是否需要分帧，以及是否做 UDP 空闲超时检查）
    bool _over_tcp = false;
    /// 最近一次收到数据的计时器，用于 UDP 空闲超时判断
    toolkit::Ticker _alive_ticker;

    /// 指向本会话 socket 的收发对，首次收到数据时创建，作为 IceServer 回复客户端的通道；与本对象构成循环引用，关闭时置空
    RTC::IceTransport::Pair::Ptr _session_pair = nullptr;
    /// 本会话的 STUN/TURN 服务端实例（命名沿用 transport）
    RTC::IceServer::Ptr _ice_transport;
};

/**
 * @brief IceSession 的全局索引（单例）：key 为 STUN USERNAME，value 为会话弱引用，互斥锁保护，可跨线程访问。
 * @note 目前仓库中只有 getItem() 被 queryPoller 间接使用，没有 addItem() 的调用方。
 */
class IceSessionManager {
public:
    /// 获取全局单例
    static IceSessionManager &Instance();
    /**
     * @brief 按 key 查找会话。
     * @param key STUN USERNAME，不能为空（assert）
     * @return 会话强引用；不存在或已释放时返回 nullptr
     */
    IceSession::Ptr getItem(const std::string& key);
    /**
     * @brief 添加或覆盖一个会话索引。
     * @param key STUN USERNAME
     * @param ptr 会话（内部只保存弱引用）
     */
    void addItem(const std::string& key, const IceSession::Ptr &ptr);
    /**
     * @brief 删除一个会话索引。
     * @param key STUN USERNAME
     */
    void removeItem(const std::string& key);

private:
    IceSessionManager() = default;

private:
    /// 保护 _map 的互斥锁
    std::mutex _mtx;
    /// USERNAME -> 会话弱引用
    std::unordered_map<std::string, std::weak_ptr<IceSession>> _map;
};
}// namespace mediakit

#endif //ZLMEDIAKIT_WEBRTC_ICE_SESSION_H
