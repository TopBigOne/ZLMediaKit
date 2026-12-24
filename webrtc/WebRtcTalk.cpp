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
 * @file WebRtcTalk.cpp
 * @brief WebRTC 双向语音对讲 transport 的实现，设计说明见 WebRtcTalk.h。
 */

#include "WebRtcTalk.h"

#include "Util/base64.h"
#include "Common/config.h"
#include "Extension/Factory.h"
#include "Common/MultiMediaSourceMuxer.h"

using namespace std;
using namespace toolkit;

namespace mediakit {

WebRtcTalk::Ptr WebRtcTalk::create(
    const EventPoller::Ptr &poller, const RtspMediaSource::Ptr &src, const MediaInfo &info, WebRtcTransport::Role role,
    WebRtcTransport::SignalingProtocols signaling_protocols) {
    // 自定义删除器：析构前先调用虚函数 onDestory()(此时对象仍完整，可以安全地做流量统计和反注册)
    WebRtcTalk::Ptr ret(new WebRtcTalk(poller, src, info), [](WebRtcTalk *ptr) {
        ptr->onDestory();
        delete ptr;
    });
    // 角色和信令协议必须在 onCreate 之前设置，onCreate 据此决定 ICE 角色与 Full/Lite 实现
    ret->setRole(role);
    ret->setSignalingProtocols(signaling_protocols);
    ret->onCreate();
    return ret;
}

WebRtcTalk::WebRtcTalk(const EventPoller::Ptr &poller, const RtspMediaSource::Ptr &src, const MediaInfo &info)
    : WebRtcTransportImp(poller) {
    _media_info = info;
    _play_src = src;
    CHECK(src);
    _demuxer = std::make_shared<RtspDemuxer>();
}

void WebRtcTalk::onStartWebRTC() {
    // 1. 媒体源已被释放则直接结束
    auto playSrc = _play_src.lock();
    if (!playSrc) {
        onShutdown(SockException(Err_shutdown, "rtsp media source was shutdown"));
        return;
    }
    // 2. 基类建立 ssrc/pt 与 track 的映射，然后用 answer SDP 初始化解复用器并取出音频 track
    WebRtcTransportImp::onStartWebRTC();
    // 不支持simulcast
    CHECK(!_answer_sdp->supportSimulcast());
    auto sdp = _answer_sdp->toRtspSdp();
    _demuxer->loadSdp(sdp);
    auto audio_track = _demuxer->getTrack(TrackAudio, false);
    // 必须包含音频track
    CHECK(audio_track);
    // 解出的每个音频帧都交给 _sender 回送。捕获裸 this：track 归 _demuxer 所有，与本对象同生命周期；
    // _sender 在下面才创建，但帧只会在收到 RTP 之后产生
    audio_track->addDelegate([this](const Frame::Ptr &frame) {
        // 发送对讲语音rtp流
        _sender->inputFrame(frame);
        return true;
    });

    // 3. 配置回送参数：kVoiceTalk 模式下 RtpSender 会按 recv_stream_* 找到被播放的流，
    //    复用其 RtpProcess 的 socket 发送；data_type(0 ES/1 PS/2 TS)、pt、ssrc 取自播放 URL 参数，
    //    缺省时 atoi 得到 0(即 ES、pt=0)，ssrc 为空串
    MediaSourceEvent::SendRtpArgs args;
    args.con_type = MediaSourceEvent::SendRtpArgs::kVoiceTalk;
    args.recv_stream_vhost = playSrc->getMediaTuple().vhost;
    args.recv_stream_app = playSrc->getMediaTuple().app;
    args.recv_stream_id = playSrc->getMediaTuple().stream;
    auto url_args = Parser::parseArgs(_media_info.params);
    args.data_type = static_cast<MediaSourceEvent::SendRtpArgs::DataType>(atoi(url_args["data_type"].data()));
    args.only_audio = true;
    args.pt = static_cast<uint8_t>(atoi(url_args["pt"].data()));
    args.ssrc = url_args["ssrc"];

    // 4. 启动 RtpSender：只关心失败(如媒体源不是 RtpProcess 产生的)，失败时结束对讲
    std::weak_ptr<WebRtcTalk> weak_self = static_pointer_cast<WebRtcTalk>(shared_from_this());
    _sender = std::make_shared<RtpSender>(getPoller());
    _sender->startSend(*(playSrc->getMuxer()), args, [weak_self](uint16_t local_port, const SockException &ex) {
        if (!ex) {
            return;
        }
        if (auto strong_self = weak_self.lock()) {
            strong_self->onShutdown(ex);
        }
    });

    _sender->addTrack(audio_track);
    _sender->addTrackCompleted();

    // 5. answer 中有本端可发送的媒体时，挂到媒体源环形缓冲上把 RTP 发给浏览器(流程同 WebRtcPlayer)
    if (canSendRtp()) {
        playSrc->pause(false);
        _reader = playSrc->getRing()->attach(getPoller(), true);
        weak_ptr<WebRtcTalk> weak_self = static_pointer_cast<WebRtcTalk>(shared_from_this());
        weak_ptr<Session> weak_session = static_pointer_cast<Session>(getSession());
        // 供播放者列表等查询使用：返回当前选中的网络会话
        _reader->setGetInfoCB([weak_session]() {
            Any ret;
            ret.set(static_pointer_cast<Session>(weak_session.lock()));
            return ret;
        });
        // 每次收到一组 RTP：逐个发送，只在最后一个包时 flush
        _reader->setReadCB([weak_self](const RtspMediaSource::RingDataType &pkt) {
            auto strong_self = weak_self.lock();
            if (!strong_self) {
                return;
            }

            size_t i = 0;
            pkt->for_each([&](const RtpPacket::Ptr &rtp) { strong_self->onSendRtp(rtp, ++i == pkt->size()); });
        });
        // 媒体源注销导致 reader 被分离时结束对讲
        _reader->setDetachCB([weak_self]() {
            auto strong_self = weak_self.lock();
            if (!strong_self) {
                return;
            }
            strong_self->onShutdown(SockException(Err_shutdown, "rtsp ring buffer detached"));
        });

        // 媒体源广播的消息：Buffer 类型通过 DataChannel(stream 0，PPID 51 文本)发给浏览器，其它类型告警忽略
        _reader->setMessageCB([weak_self](const toolkit::Any &data) {
            auto strong_self = weak_self.lock();
            if (!strong_self) {
                return;
            }
            if (data.is<Buffer>()) {
                auto &buffer = data.get<Buffer>();
                // PPID 51: 文本string  [AUTO-TRANSLATED:69a8cf81]
                // PPID 51: Text string
                // PPID 53: 二进制  [AUTO-TRANSLATED:faf00c3e]
                // PPID 53: Binary
                strong_self->sendDatachannel(0, 51, buffer.data(), buffer.size());
            } else {
                WarnL << "Send unknown message type to webrtc player: " << data.type_name();
            }
        });
    }
}
void WebRtcTalk::onDestory() {
    auto duration = getDuration();
    auto bytes_usage = getBytesUsage();
    // 流量统计事件广播  [AUTO-TRANSLATED:6b0b1234]
    // Traffic statistics event broadcast
    GET_CONFIG(uint32_t, iFlowThreshold, General::kFlowThreshold);
    // 只有真正播放过(_reader 存在)且仍有选中的网络会话时才统计；阈值单位为 KB
    auto session = getSession();
    if (_reader && session) {
        WarnL << "RTC对讲(" << _media_info.shortUrl() << ")结束播放,耗时(s):" << duration;
        if (bytes_usage >= iFlowThreshold * 1024) {
            NOTICE_EMIT(BroadcastFlowReportArgs, Broadcast::kBroadcastFlowReport, _media_info, bytes_usage, duration, true, *session);
        }
    }
    WebRtcTransportImp::onDestory();
}

void WebRtcTalk::onRtcConfigure(RtcConfigure &configure) const {
    WebRtcTransportImp::onRtcConfigure(configure);
    // 用 RTSP 源的 SDP 限定本端可发送的编码
    auto playSrc = _play_src.lock();
    if (playSrc) {
        configure.setPlayRtspInfo(playSrc->getSdp());
    }

    // 不接收视频
    configure.video.direction = static_cast<RtpDirection>(static_cast<int8_t>(configure.video.direction) & ~static_cast<int8_t>(RtpDirection::recvonly));
    // 开启音频接收
    configure.audio.direction = static_cast<RtpDirection>(static_cast<int8_t>(configure.audio.direction) | static_cast<int8_t>(RtpDirection::recvonly));
}

void WebRtcTalk::onRecvRtp(MediaTrack &track, const std::string &rid, RtpPacket::Ptr rtp) {
    // rtp解析为音频，视频丢弃
    if (rtp->type == TrackAudio) {
        _demuxer->inputRtp(rtp);
    }
}


} // namespace mediakit