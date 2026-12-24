/*
 * Copyright (c) 2016-present The ZLMediaKit project authors. All Rights Reserved.
 *
 * This file is part of ZLMediaKit(https://github.com/ZLMediaKit/ZLMediaKit).
 *
 * Use of this source code is governed by MIT-like license that can be found in the
 * LICENSE file in the root of the source tree. All contributing project authors
 * may be found in the AUTHORS file in the root of the source tree.
 */

#ifndef ZLMEDIAKIT_WEBRTC_PROXY_PLAYER_IMP_H
#define ZLMEDIAKIT_WEBRTC_PROXY_PLAYER_IMP_H

/**
 * @file WebRtcProxyPlayerImp.h
 * @brief WebRTC 拉流播放器的具体实现类：创建 WebRtcPlayerClient transport，并把播放结果转为 PlayerImp 回调。
 */

#include "WebRtcProxyPlayer.h"

namespace mediakit {

/**
 * @brief WebRTC 拉流播放器实现，PlayerBase::createPlayer 识别到 webrtc URL 时创建本类。
 *
 * - 媒体数据路径：WebRtcPlayerClient 收到 RTP 后写入上层通过 setMediaSource 设置的 RtspMediaSource，
 *   而不是通过本类的 TrackListener 接口，所以 addTrack/addTrackCompleted 为空实现。
 * - 结果回调：协商成功后等 DTLS 完成才回调 onPlayResult(success)；
 *   协商完成前失败回调 onPlayResult(err)，之后失败回调 onShutdown(err)；Err_shutdown(主动关闭)不回调。
 * - 线程模型：在构造时传入的 poller 线程运行。
 */
class WebRtcProxyPlayerImp
    : public PlayerImp<WebRtcProxyPlayer, PlayerBase>
    , private TrackListener {
public:
    /// 智能指针类型
    using Ptr = std::shared_ptr<WebRtcProxyPlayerImp>;
    /// 父类类型
    using Super = PlayerImp<WebRtcProxyPlayer, PlayerBase>;

    /**
     * @brief 构造函数
     * @param poller 播放器运行的事件循环线程
     */
    WebRtcProxyPlayerImp(const toolkit::EventPoller::Ptr &poller) : Super(poller) {}
    /// 析构函数，只打日志
    ~WebRtcProxyPlayerImp() override { DebugL; }

private:

    //// WebRtcProxyPlayer override////
    /// 创建 WebRtcPlayerClient(Role::CLIENT) 并注册关闭回调，然后调用 WebRtcClient::startConnect 发起协商
    void startConnect() override;

    //// PlayerBase override////
    /**
     * @brief 统一的结果处理(实际重写的是 WebRtcClient::onResult)
     * @param ex 成功时挂接媒体源并等待 DTLS 完成；失败时按是否已协商完成回调 onPlayResult 或 onShutdown
     */
    void onResult(const toolkit::SockException &ex) override;

    /**
     * @brief 获取播放器的 track 列表
     * @param ready 是否只返回已就绪的 track
     * @return transport 存在时返回 transport 的 track，否则返回父类结果
     */
    std::vector<Track::Ptr> getTracks(bool ready = true) const override;

    //// TrackListener override////
    /**
     * @brief 添加 track，空实现
     * @param track 媒体 track
     * @return 恒为 true
     */
    bool addTrack(const Track::Ptr &track) override { return true; }
    /// 所有 track 添加完毕，空实现
    void addTrackCompleted() override;
};

} /* namespace mediakit */
#endif /* ZLMEDIAKIT_WEBRTC_PROXY_PLAYER_IMP_H */
