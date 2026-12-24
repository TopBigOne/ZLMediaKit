/*
 * Copyright (c) 2016-present The ZLMediaKit project authors. All Rights Reserved.
 *
 * This file is part of ZLMediaKit(https://github.com/ZLMediaKit/ZLMediaKit).
 *
 * Use of this source code is governed by MIT-like license that can be found in the
 * LICENSE file in the root of the source tree. All contributing project authors
 * may be found in the AUTHORS file in the root of the source tree.
 */

#ifndef ZLMEDIAKIT_WEBRTC_PROXY_PUSHER_H
#define ZLMEDIAKIT_WEBRTC_PROXY_PUSHER_H

/**
 * @file WebRtcProxyPusher.h
 * @brief WebRTC 推流器：让 zl 作为 WebRTC 客户端把本地 RTSP 媒体源推到远端(WHIP 或 zl 自定义 WebSocket 信令)，
 *        接入 PusherBase 体系，供推流代理(addStreamPusherProxy)等使用。
 */

#include "Network/Socket.h"
#include "Pusher/PusherBase.h"
#include "Poller/Timer.h"
#include "Util/TimeTicker.h"
#include "WebRtcClient.h"
#include <memory>
#include <string>

namespace mediakit {

// 实现了webrtc代理拉流功能
/**
 * @brief WebRTC 推流器，组合 PusherBase(推流器接口) 与 WebRtcClient(URL 解析、信令协商、ICE/DTLS 驱动)。
 * @note 上方原注释写"代理拉流"，实际功能为代理推流。
 *
 * 推流流程：
 * @code
 *   publish(url)
 *     -> _url.parse()            失败: onResult(Err_other) -> onPublishResult(err)
 *     -> startConnect()          创建 WebRtcPlayer(Role::CLIENT) 作为发送端 transport，发起协商
 *     -> SDP 协商完成 -> ICE -> DTLS 完成 onStartWebRTC
 *          -> onResult(success) -> onPublishResult(success)
 *   transport 关闭 -> onResult(err): 协商完成前 onPublishResult(err)，之后 onShutdown(err)
 * @endcode
 *
 * - 复用服务端播放用的 WebRtcPlayer 作为 transport：它从媒体源读取 RTP 发给远端。
 * - 线程模型：所有方法应在构造时传入的 poller 线程调用。
 */
class WebRtcProxyPusher
    : public PusherBase , public WebRtcClient {
public:
    /// 智能指针类型
    using Ptr = std::shared_ptr<WebRtcProxyPusher>;

    /**
     * @brief 构造函数
     * @param poller 推流器及其 transport 运行的事件循环线程
     * @param src 要推送的本地 RTSP 媒体源，本类只保存弱引用
     */
    WebRtcProxyPusher(const toolkit::EventPoller::Ptr &poller, const RtspMediaSource::Ptr &src);

    /// 析构函数：调用 teardown() 释放 transport；bye/DELETE 由 WebRtcClient 析构负责
    ~WebRtcProxyPusher() override;

    //// PusherBase override////
    /**
     * @brief 开始推流：解析 WebRTC URL(格式见 WebRtcClient.cpp)，成功后发起连接
     * @param url webrtc:// 或 webrtcs:// 开头的推流地址
     * @note URL 非法时同步回调 onResult(Err_other)，不会抛出异常。
     */
    void publish(const std::string &url) override;

    /// 停止推流：只释放 transport(_transport = nullptr)，不主动调用 doBye()
    void teardown() override;

    /**
     * @brief 获取发送速率
     * @return 发送速率(字节/秒)，transport 不存在时返回 0
     */
    size_t getSendSpeed() override { return getWebRtcTransport() ? getWebRtcTransport()->getSendSpeed() : 0; }

    /**
     * @brief 获取累计发送字节数
     * @return 累计发送字节数，transport 不存在时返回 0
     */
    size_t getSendTotalBytes() override { return getWebRtcTransport() ? getWebRtcTransport()->getSendTotalBytes() : 0; }

protected:
    //// WebRtcClient override////
    /// 创建 WebRtcPlayer(Role::CLIENT) 作为发送端 transport 并注册关闭/DTLS 完成回调，然后发起协商；媒体源已释放时回调失败
    void startConnect() override;

    /**
     * @brief 标识本客户端为推流方(URL 解析选择 whip 接口等)
     * @return 恒为 false
     */
    bool isPlayer() override { return false; }

    /**
     * @brief 统一的结果处理
     * @param ex 成功时回调 onPublishResult(success)；失败时协商完成前回调 onPublishResult(err)，之后回调 onShutdown(err)
     * @note 与拉流不同，这里不过滤 Err_shutdown。
     */
    void onResult(const toolkit::SockException &ex) override;

    /**
     * @brief 协商/连接超时时间，取自推流器参数 Client::kTimeoutMS
     * @return 超时时间(秒)
     */
    float getTimeOutSec() override;

protected:
    /// 要推送的本地媒体源(弱引用，不延长其生命周期)
    std::weak_ptr<RtspMediaSource> _push_src;
};

/// 实际使用的推流器类型，由 PusherBase::createPusher 识别到 webrtc URL 时创建
using WebRtcProxyPusherImp = PusherImp<WebRtcProxyPusher, PusherBase>;

} /* namespace mediakit */
#endif /* ZLMEDIAKIT_WEBRTC_PROXY_PUSHER_H */
