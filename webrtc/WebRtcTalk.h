/*
 * Copyright (c) 2016-present The ZLMediaKit project authors. All Rights Reserved.
 *
 * This file is part of ZLMediaKit(https://github.com/ZLMediaKit/ZLMediaKit).
 *
 * Use of this source code is governed by MIT-like license that can be found in the
 * LICENSE file in the root of the source tree. All contributing project authors
 * may be found in the AUTHORS file in the root of the source tree.
 */

#ifndef ZLMEDIAKIT_WEBRTC_TALK_H
#define ZLMEDIAKIT_WEBRTC_TALK_H

/**
 * @file WebRtcTalk.h
 * @brief WebRTC 双向语音对讲：浏览器通过 WebRTC 播放设备的流，同时把麦克风音频经设备的推流链路回送给设备。
 *
 * 通过 WebRtcPluginManager 的 "talk" 插件创建(见 WebRtcTransport.cpp 中 registerWebrtcPluginOnce，
 * 与 "play" 共用 play_plugin 模板，因此同样会走播放鉴权、按 rtsp 协议查找媒体源)。
 * 被播放的媒体源必须是由 RtpProcess 产生的(例如 GB28181/RTP 推流)，因为回送语音使用
 * RtpSender 的 kVoiceTalk 模式：复用该媒体源 RtpProcess 的 socket，把音频 RTP 发回给推流设备。
 *
 * 相关文件：WebRtcPlayer.h(普通 WebRTC 播放)、Rtp/RtpSender.h、Rtsp/RtspDemuxer.h。
 */

#include "WebRtcTransport.h"
#include "Rtsp/RtspMediaSource.h"
#include "Rtsp/RtspDemuxer.h"
#include "Rtp/RtpSender.h"

namespace mediakit {

/**
 * @brief WebRTC 语音对讲 transport：向浏览器发送 RTSP 源的 RTP，接收浏览器的音频并转发给设备。
 *
 * 媒体方向：
 *   - 发送：读取 RTSP 媒体源的环形缓冲(_reader)，把 RTP 发给浏览器(与 WebRtcPlayer 类似)；
 *   - 接收：只接收音频(视频 RTP 丢弃)，经 _demuxer 解成音频帧，再由 _sender 打包为 RTP
 *     (格式由 URL 参数 data_type / pt / ssrc 指定)通过设备推流链路回送。
 *
 * 生命周期：由 create() 创建，删除器中先调用 onDestory() 再 delete；创建后被 WebRtcTransportManager
 * 登记，并通过 WebRtcTransportImp 的自我强引用存活，直到 shutdown。
 * 线程模型：所有回调都在构造时指定的 poller 线程中执行。
 */
class WebRtcTalk : public WebRtcTransportImp {
public:
    /// 对讲 transport 强引用
    using Ptr = std::shared_ptr<WebRtcTalk>;
    /**
     * @brief 创建对讲 transport 并调用 onCreate()(注册到 WebRtcTransportManager、启动超时定时器)。
     * @param poller 运行所在 poller
     * @param src 要播放的 RTSP 媒体源(必须非空，构造时 CHECK)
     * @param info 播放 URL 信息，其 params 中可带 data_type、pt、ssrc 参数控制回送 RTP 的格式
     * @param role transport 角色(插件中为 Role::PEER)
     * @param signaling_protocols 信令协议(插件中为 WHEP_WHIP)
     * @return 对讲 transport
     */
    static Ptr create(const toolkit::EventPoller::Ptr &poller, const RtspMediaSource::Ptr &src, const MediaInfo &info,
                      WebRtcTransport::Role role, WebRtcTransport::SignalingProtocols signaling_protocols);

protected:
    ///////WebRtcTransportImp override///////
    /**
     * @brief DTLS 完成、SRTP 就绪后调用：加载 answer SDP 到解复用器，启动回送 RtpSender，并开始向浏览器发送媒体源的 RTP。
     * @note 媒体源已释放时直接 shutdown；answer 支持 simulcast 或不含音频 track 时 CHECK 失败抛异常。
     */
    void onStartWebRTC() override;
    /**
     * @brief 销毁前回调：播放过(存在 _reader 与会话)且流量达到阈值(general.flowThreshold，KB)时广播流量统计事件。
     */
    void onDestory() override;
    /**
     * @brief SDP 能力配置：以 RTSP 源的 SDP 作为发送能力，关闭视频接收方向，打开音频接收方向。
     * @param configure 待修改的 RTC 配置
     */
    void onRtcConfigure(RtcConfigure &configure) const override;
    /**
     * @brief 收到排序后的 RTP：音频交给解复用器，视频丢弃。
     * @param track 所属媒体 track
     * @param rid simulcast rid(对讲不支持 simulcast)
     * @param rtp RTP 包
     */
    void onRecvRtp(MediaTrack &track, const std::string &rid, RtpPacket::Ptr rtp) override;

private:
    /**
     * @brief 构造函数，只能通过 create() 调用。
     * @param poller 运行所在 poller
     * @param src 要播放的 RTSP 媒体源，为空时 CHECK 失败
     * @param info 播放 URL 信息
     */
    WebRtcTalk(const toolkit::EventPoller::Ptr &poller, const RtspMediaSource::Ptr &src, const MediaInfo &info);

private:
    /// 播放 URL 信息；params 中的 data_type/pt/ssrc 用于配置回送 RTP，shortUrl 用于日志和流量统计
    // 媒体相关元数据  [AUTO-TRANSLATED:f4cf8045]
    // Media related metadata
    MediaInfo _media_info;
    /// 弱引用，不延长媒体源寿命；使用时 lock，失效则 shutdown
    // 播放的rtsp源  [AUTO-TRANSLATED:9963eed1]
    // Playing rtsp source
    std::weak_ptr<RtspMediaSource> _play_src;

    /// 只在 canSendRtp() 为真时创建；detach 时 shutdown 本 transport
    // 播放rtsp源的reader对象  [AUTO-TRANSLATED:7b305055]
    // Reader object for playing rtsp source
    RtspMediaSource::RingType::RingReader::Ptr _reader;

    /// 构造时创建；在 onStartWebRTC 中用 answer SDP(转为 RTSP SDP)初始化，其音频 track 的输出帧交给 _sender
    // 解析对讲语音rtp流为帧数据
    RtspDemuxer::Ptr _demuxer;
    /// 在 onStartWebRTC 中创建，con_type 为 kVoiceTalk、only_audio；发送失败时 shutdown 本 transport
    // 打包语音帧数据为特定rtp并回复过去
    RtpSender::Ptr _sender;
};

}// namespace mediakit
#endif // ZLMEDIAKIT_WEBRTC_TALK_H
