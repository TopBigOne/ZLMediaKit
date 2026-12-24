/*
 * Copyright (c) 2016-present The ZLMediaKit project authors. All Rights Reserved.
 *
 * This file is part of ZLMediaKit(https://github.com/ZLMediaKit/ZLMediaKit).
 *
 * Use of this source code is governed by MIT-like license that can be found in the
 * LICENSE file in the root of the source tree. All contributing project authors
 * may be found in the AUTHORS file in the root of the source tree.
 */

#ifndef ZLMEDIAKIT_WEBRTC_PROXY_PLAYER_H
#define ZLMEDIAKIT_WEBRTC_PROXY_PLAYER_H

/**
 * @file WebRtcProxyPlayer.h
 * @brief WebRTC 拉流播放器：让 zl 作为 WebRTC 客户端从远端(WHEP 或 zl 自定义 WebSocket 信令)拉流，
 *        接入 PlayerBase 体系，供拉流代理(addStreamProxy)等使用。
 * @note 具体实现类为 WebRtcProxyPlayerImp(见 WebRtcProxyPlayerImp.h)，由 PlayerBase::createPlayer 按 URL 创建。
 */

#include "Network/Socket.h"
#include "Player/PlayerBase.h"
#include "Poller/Timer.h"
#include "Util/TimeTicker.h"
#include "WebRtcClient.h"
#include <memory>
#include <string>

namespace mediakit {

// 实现了webrtc代理拉流功能
/**
 * @brief WebRTC 拉流播放器基类，组合 PlayerBase(播放器接口) 与 WebRtcClient(URL 解析、信令协商、ICE/DTLS 驱动)。
 *
 * 播放流程：
 * @code
 *   play(url)
 *     -> _url.parse()            失败: onResult(Err_other)
 *     -> startConnect()          子类创建 WebRtcPlayerClient 后调用 WebRtcClient::startConnect
 *     -> SDP 协商完成 onNegotiateFinish()
 *          -> onResult(Err_success)   子类在此挂接媒体源、等待 DTLS
 *     -> DTLS 完成 onStartWebRTC  子类回调 onPlayResult(success)
 *   teardown() -> doBye()       发送 bye / WHEP DELETE
 * @endcode
 *
 * - 线程模型：所有方法应在构造时传入的 poller 线程调用。
 * - 本类不实现 startConnect/onResult，由 WebRtcProxyPlayerImp 实现。
 */
class WebRtcProxyPlayer
    : public PlayerBase , public WebRtcClient {
public:
    /// 智能指针类型
    using Ptr = std::shared_ptr<WebRtcProxyPlayer>;

    /**
     * @brief 构造函数
     * @param poller 本播放器及其 transport 运行的事件循环线程
     */
    WebRtcProxyPlayer(const toolkit::EventPoller::Ptr &poller);

    /// 析构函数；transport 释放与 bye 由 WebRtcClient 析构负责
    ~WebRtcProxyPlayer() override;

    //// PlayerBase override////
    /**
     * @brief 开始播放：解析 WebRTC URL(格式见 WebRtcClient.cpp)，成功后发起连接
     * @param strUrl webrtc:// 或 webrtcs:// 开头的拉流地址
     * @note URL 非法时同步回调 onResult(Err_other)，不会抛出异常。
     */
    void play(const std::string &strUrl) override;

    /// 停止播放：调用 doBye() 通知对端结束会话
    void teardown() override;

    /**
     * @brief 暂停/恢复，WebRTC 拉流不支持，空实现(只打日志)
     * @param pause true 暂停，false 恢复
     */
    void pause(bool pause) override;

    /**
     * @brief 倍速播放，WebRTC 拉流不支持，空实现(只打日志)
     * @param speed 播放倍速
     */
    void speed(float speed) override;

    /**
     * @brief 获取当前网络连接信息
     * @return transport 当前选中的会话；transport 不存在或未选中会话时返回 nullptr
     */
    std::shared_ptr<toolkit::SockInfo> getSockInfo() const override { 
        return getWebRtcTransport() ? getWebRtcTransport()->getSession() : nullptr;
    }

    /**
     * @brief 获取接收速率
     * @return 接收速率(字节/秒)，transport 不存在时返回 0
     */
    size_t getRecvSpeed() override { 
        return getWebRtcTransport() ? getWebRtcTransport()->getRecvSpeed() : 0;
    }

    /**
     * @brief 获取累计接收字节数
     * @return 累计接收字节数，transport 不存在时返回 0
     */
    size_t getRecvTotalBytes() override { 
        return getWebRtcTransport() ? getWebRtcTransport()->getRecvTotalBytes() : 0; 
    }

protected:

    //// WebRtcClient override////
    /**
     * @brief 标识本客户端为拉流方(影响 URL 解析选择 whep 接口、SDP 方向等)
     * @return 恒为 true
     */
    bool isPlayer() override {return true;}

    /**
     * @brief 协商/连接超时时间，取自播放器参数 Client::kTimeoutMS
     * @return 超时时间(秒)
     */
    float getTimeOutSec() override;

    /// SDP 协商完成：先回调 onResult(Err_success)，再交给 WebRtcClient 标记协商完成并开始 ICE(收集 candidate 或直接连通性检查)
    void onNegotiateFinish() override;

protected:
    //是否为性能测试模式
    /// 播放成功时从 Client::kBenchmarkMode 读取；webrtc 代码中只赋值，未见其它使用
    bool _benchmark_mode = false;

    //超时功能实现
    /// 接收计时器；当前代码中未使用
    toolkit::Ticker _recv_ticker;
    /// 超时检查定时器；当前代码中未创建、未使用
    std::shared_ptr<toolkit::Timer> _check_timer;
};

} /* namespace mediakit */
#endif /* ZLMEDIAKIT_WEBRTC_PROXY_PLAYER_H */
