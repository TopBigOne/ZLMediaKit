/*
 * Copyright (c) 2016-present The ZLMediaKit project authors. All Rights Reserved.
 *
 * This file is part of ZLMediaKit(https://github.com/ZLMediaKit/ZLMediaKit).
 *
 * Use of this source code is governed by MIT-like license that can be found in the
 * LICENSE file in the root of the source tree. All contributing project authors
 * may be found in the AUTHORS file in the root of the source tree.
 */

#ifndef ZLMEDIAKIT_WEBRTCPUSHER_H
#define ZLMEDIAKIT_WEBRTCPUSHER_H

/**
 * @file WebRtcPusher.h
 * @brief WebRTC 推流（接收）会话：zl 作为 RTP 接收端，把对端推上来的媒体写入 RtspMediaSource。
 *
 * - WebRtcPusher：浏览器通过 WHIP（/index/api/whip）或 /index/api/webrtc?type=push 推流时，
 *   由 WebRtcTransport.cpp 中注册的 "push" 插件（push_plugin<WebRtcPusher>）在推流鉴权通过后创建，
 *   收到的 RTP 写入 RtspMediaSourceImp，再由 zl 转换为其它协议分发；支持 simulcast（每个 rid 一个源）与断连续推。
 * - WebRtcPlayerClient：zl 作为 WebRTC 客户端从外部服务器拉流（WebRtcProxyPlayer 使用），
 *   收到的 RTP 经 RtspDemuxer 解析出 Track，并写入外部设置的 RtspMediaSource。
 *
 * 配合文件：WebRtcTransport.h/.cpp（传输层基类、NACK/TWCC/RTX 处理与插件注册）、
 * Rtsp/RtspMediaSourceImp.h（写入目标）、WebRtcProxyPlayer.cpp（WebRtcPlayerClient 的使用方）。
 */

#include "WebRtcTransport.h"
#include "Rtsp/RtspDemuxer.h"
#include "Rtsp/RtspMediaSource.h"

namespace mediakit {

/**
 * @brief WebRTC 推流会话：接收对端（recvonly 方向）的 RTP 并写入 RTSP 媒体源，同时作为该源的 MediaSourceEvent 监听者。
 *
 * 生命周期：
 * - 只能通过 create() 创建，返回的 shared_ptr 带自定义删除器，销毁前先调用 onDestory()；
 * - 创建者 push_plugin 会把 src 的监听者设为本对象（setListener），因此 close / 读者数 / 丢包率等查询会回调到这里；
 * - 断连续推：onDestory() 时若 continue_push_ms 非 0，放弃所有权但把源再保留 continue_push_ms 毫秒，
 *   期间同一路流重新推流可复用该源（push_plugin 中通过 getOwnership() 接管），播放者不断开。
 *
 * 线程模型：RTP 回调在本 transport 的 poller 线程执行；MediaSourceEvent 回调可能来自其它线程（如 HTTP API），
 * 其中访问 simulcast 源表时使用 _mtx 加锁。
 */
class WebRtcPusher : public WebRtcTransportImp, public MediaSourceEvent {
public:
    using Ptr = std::shared_ptr<WebRtcPusher>;
    /**
     * @brief 创建推流会话（工厂函数）。
     * @param poller 绑定的事件循环线程
     * @param src 写入目标 RTSP 媒体源，不能为空（构造函数中 CHECK）
     * @param ownership 该源的所有权凭证，持有期间其它推流者无法接管该源
     * @param info 推流 url 解析出的媒体信息
     * @param option 推流鉴权返回的协议选项，这里使用其中的 continue_push_ms（断连续推延时，ms）
     * @param role 角色：PEER（浏览器推流给 zl）或 CLIENT
     * @param signaling_protocols 信令协议：WHEP_WHIP 或 WEBSOCKET
     * @return 已调用 onCreate() 的会话对象
     */
    static Ptr create(const toolkit::EventPoller::Ptr &poller, const RtspMediaSource::Ptr &src,
                      const std::shared_ptr<void> &ownership, const MediaInfo &info, const ProtocolOption &option, 
                      WebRtcTransport::Role role, WebRtcTransport::SignalingProtocols signaling_protocols);

protected:
    ///////WebRtcTransportImp override///////
    /**
     * @brief 建连完成回调：判断 answer SDP 是否启用 simulcast，可接收时用 answer SDP 转换出的 RTSP SDP 初始化源。
     */
    void onStartWebRTC() override;
    /**
     * @brief 销毁前回调：推流时长 / 流量统计（超过 general.flowThreshold KB 时广播 kBroadcastFlowReport），
     *        并按 continue_push_ms 决定立即释放源还是延时释放（断连续推）。
     */
    void onDestory() override;
    /**
     * @brief 本地能力配置：在基类配置基础上把音视频方向设为 recvonly。
     * @param configure 输出：RTC 能力配置
     */
    void onRtcConfigure(RtcConfigure &configure) const override;
    /**
     * @brief 收到一个已排序（经 jitter buffer、NACK 重传恢复）的 RTP 包。
     * @param track 所属媒体轨道
     * @param rid simulcast 的 rid，非 simulcast 时为空
     * @param rtp RTP 包
     * @note 非 simulcast：直接写入 _push_src；simulcast：视频按 rid 写入各自的克隆源（首次出现时创建，流名为 stream_rid，
     *       rid 为空时沿用原流名），音频写入所有已创建的克隆源。
     */
    void onRecvRtp(MediaTrack &track, const std::string &rid, RtpPacket::Ptr rtp) override;
    /**
     * @brief 会话关闭：置空 _push_src（不再延时注销），再交给基类处理。
     * @param ex 关闭原因
     */
    void onShutdown(const toolkit::SockException &ex) override;
    /// 收到对端 RTCP BYE：直接交给基类处理
    void onRtcpBye() override;
    /**
     * @brief DTLS 被对端关闭：视为主动结束推流，置空 _push_src 使 onDestory() 不再延时注销，再交给基类处理。
     * @param dtlsTransport DTLS 传输对象
     */
    // //  dtls相关的回调 ////  [AUTO-TRANSLATED:31a1f32c]
    // //  dtls related callbacks ////
    void OnDtlsTransportClosed(const RTC::DtlsTransport *dtlsTransport) override;

protected:
    ///////MediaSourceEvent override///////
    /**
     * @param sender 被要求关闭的媒体源
     * @return 总是 true
     * @note 关闭会话并置空 _push_src，使 onDestory() 不再延时注销（主动关闭不走断连续推）。
     */
    // 关闭  [AUTO-TRANSLATED:92392f02]
    // Close
    bool close(MediaSource &sender) override;
    /**
     * @param sender 媒体源
     * @return 主源读者数，simulcast 时再加上各克隆源的读者数
     */
    // 播放总人数  [AUTO-TRANSLATED:c42a3161]
    // Total number of players
    int totalReaderCount(MediaSource &sender) override;
    /// @return 固定为 MediaOriginType::rtc_push
    // 获取媒体源类型  [AUTO-TRANSLATED:34290a69]
    // Get media source type
    MediaOriginType getOriginType(MediaSource &sender) const override;
    /// @return 推流时的完整 url（MediaInfo::full_url）
    // 获取媒体源url或者文件路径  [AUTO-TRANSLATED:fa34d795]
    // Get media source url or file path
    std::string getOriginUrl(MediaSource &sender) const override;
    /// @return 当前关联的 Session（作为 SockInfo），可能为空
    // 获取媒体源客户端相关信息  [AUTO-TRANSLATED:037ef910]
    // Get media source client related information
    std::shared_ptr<toolkit::SockInfo> getOriginSock(MediaSource &sender) const override;
    /// @return 本 transport 的 poller
    // 由于支持断连续推，存在OwnerPoller变更的可能  [AUTO-TRANSLATED:1c863b40]
    // Due to support for discontinuous pushing, there is a possibility of OwnerPoller changes
    toolkit::EventPoller::Ptr getOwnerPoller(MediaSource &sender) override;
    /**
     * @param sender 媒体源
     * @param type 轨道类型
     * @return 由 WebRtcTransportImp::getLossRate() 统计的接收丢包率
     */
    // 获取丢包率  [AUTO-TRANSLATED:ec61b378]
    // Get packet loss rate
    float getLossRate(MediaSource &sender,TrackType type) override;

private:
    /**
     * @brief 构造（私有，只能经由 create() 调用）。
     * @param poller 事件循环线程
     * @param src 写入目标 RTSP 源，为空时 CHECK 抛异常
     * @param ownership 源所有权凭证
     * @param info 媒体信息
     * @param option 协议选项（读取 continue_push_ms）
     */
    WebRtcPusher(const toolkit::EventPoller::Ptr &poller, const RtspMediaSource::Ptr &src,
                 const std::shared_ptr<void> &ownership, const MediaInfo &info, const ProtocolOption &option);

private:
    /// answer SDP 是否启用 simulcast（任一 m-line 带 rid 或 ssrc-group:SIM），在 onStartWebRTC() 中确定
    bool _simulcast = false;
    /// 补充：单位 ms，0 表示不启用断连续推（会话结束立即释放源）
    // 断连续推延时  [AUTO-TRANSLATED:13ad578a]
    // Discontinuous pushing delay
    uint32_t _continue_push_ms = 0;
    // 媒体相关元数据  [AUTO-TRANSLATED:f4cf8045]
    // Media related metadata
    MediaInfo _media_info;
    /// 补充：强引用；被 close() / onShutdown() / OnDtlsTransportClosed() 置空，置空后 onDestory() 不再延时保留源
    // 推流的rtsp源  [AUTO-TRANSLATED:4f976bca]
    // Rtsp source of the stream
    RtspMediaSource::Ptr _push_src;
    /// 补充：持有期间其它推流者无法接管 _push_src；断连续推时在 onDestory() 中提前释放，以便新推流接管
    // 推流所有权  [AUTO-TRANSLATED:d0ddf5c7]
    // Stream ownership
    std::shared_ptr<void> _push_src_ownership;
    /// 补充：_mtx 保护下面两个 simulcast 表（递归锁），在 onRecvRtp() 视频分支与 totalReaderCount() 中加锁
    // 推流的rtsp源,支持simulcast  [AUTO-TRANSLATED:44be9120]
    // Rtsp source of the stream, supports simulcast
    std::recursive_mutex _mtx;
    /// simulcast 各层的媒体源：rid -> 从 _push_src 克隆出的源（流名 stream_rid），监听者为本对象
    std::unordered_map<std::string/*rid*/, RtspMediaSource::Ptr> _push_src_sim;
    /// simulcast 各层源的所有权凭证：rid -> ownership
    std::unordered_map<std::string/*rid*/, std::shared_ptr<void> > _push_src_sim_ownership;
};

/**
 * @brief WebRTC 拉流客户端：zl 以 recvonly 方向从外部 WebRTC 服务器拉流，把收到的 RTP 写入本地 RTSP 媒体源。
 *
 * - 创建者：WebRtcProxyPlayer（拉流代理），以 Role::CLIENT 通过 create() 创建；建连成功后由其调用 setMediaSource() 设置写入目标；
 * - 内部用 RtspDemuxer 解析 RTP 以获得 Track 信息（getTracks）并判断关键帧位置；
 * - 不支持 simulcast（onStartWebRTC 中 CHECK）。
 * 线程模型：回调都在本 transport 的 poller 线程执行，不加锁。
 */
class WebRtcPlayerClient : public WebRtcTransportImp {
public:
    using Ptr = std::shared_ptr<WebRtcPlayerClient>;
    /**
     * @brief 创建拉流客户端（工厂函数），返回的 shared_ptr 销毁前会先调用 onDestory()。
     * @param poller 绑定的事件循环线程
     * @param role 角色，通常为 CLIENT
     * @param signaling_protocols 信令协议
     * @return 已调用 onCreate() 的对象
     */
    static Ptr create(const toolkit::EventPoller::Ptr &poller, WebRtcTransport::Role role, WebRtcTransport::SignalingProtocols signaling_protocols);

    /**
     * @brief 设置收到的 RTP 的写入目标。
     * @param src RTSP 媒体源，可为空（为空时收到的 RTP 只喂给 demuxer）
     * @note 若此时已可接收 RTP（canRecvRtp），立即用 answer SDP 转换出的 RTSP SDP 初始化该源。
     */
    void setMediaSource(RtspMediaSource::Ptr src);
    /**
     * @brief 获取 demuxer 解析出的媒体轨道。
     * @param ready true 时只返回已就绪（已解析出必要参数）的轨道
     * @return 轨道列表
     */
    std::vector<Track::Ptr> getTracks(bool ready) const;

protected:
    ///////WebRtcTransportImp override///////
    /**
     * @brief 建连完成回调：CHECK 不支持 simulcast；可接收时用 answer SDP 生成的 RTSP SDP 初始化源（若已设置）与 demuxer。
     */
    void onStartWebRTC() override;
    /**
     * @brief 本地能力配置：音视频方向设为 recvonly。
     * @param configure 输出：RTC 能力配置
     */
    void onRtcConfigure(RtcConfigure &configure) const override;
    /**
     * @brief 收到已排序的 RTP：先送入 demuxer（得到是否为关键帧起始包），再写入媒体源（若已设置）。
     * @param track 所属媒体轨道
     * @param rid simulcast rid（不支持 simulcast，通常为空）
     * @param rtp RTP 包
     */
    void onRecvRtp(MediaTrack &track, const std::string &rid, RtpPacket::Ptr rtp) override;

private:
    /**
     * @brief 构造（私有），创建内部 RtspDemuxer。
     * @param poller 事件循环线程
     */
    WebRtcPlayerClient(const toolkit::EventPoller::Ptr &poller);

private:
    /// RTSP 解复用器：用 answer SDP 初始化，解析 RTP 得到 Track 与关键帧位置
    RtspDemuxer::Ptr _demuxer;
    /// 补充：由 setMediaSource() 设置的写入目标，可为空
    // 推流的rtsp源  [AUTO-TRANSLATED:4f976bca]
    // Rtsp source of the stream
    RtspMediaSource::Ptr _push_src;
};

}// namespace mediakit
#endif //ZLMEDIAKIT_WEBRTCPUSHER_H
