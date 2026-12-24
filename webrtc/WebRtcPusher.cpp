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
 * @file WebRtcPusher.cpp
 * @brief WebRtcPusher（WebRTC 推流接收会话）与 WebRtcPlayerClient（WebRTC 拉流客户端）的实现，接口说明见 WebRtcPusher.h。
 */

#include "WebRtcPusher.h"
#include "Common/config.h"
#include "Rtsp/RtspMediaSourceImp.h"

using namespace std;
using namespace toolkit;

namespace mediakit {

WebRtcPusher::Ptr WebRtcPusher::create(const EventPoller::Ptr &poller,
                                       const RtspMediaSource::Ptr &src,
                                       const std::shared_ptr<void> &ownership,
                                       const MediaInfo &info,
                                       const ProtocolOption &option,
                                       WebRtcTransport::Role role,
                                       WebRtcTransport::SignalingProtocols signaling_protocols) {
    // 自定义删除器：析构前先调用虚函数 onDestory()，完成统计与断连续推处理
    WebRtcPusher::Ptr pusher(new WebRtcPusher(poller, src, ownership, info, option), [](WebRtcPusher *ptr) {
        ptr->onDestory();
        delete ptr;
    });

    // 角色与信令协议需在 onCreate() 之前设置
    pusher->setRole(role);
    pusher->setSignalingProtocols(signaling_protocols);
    pusher->onCreate();
    return pusher;
}

WebRtcPusher::WebRtcPusher(const EventPoller::Ptr &poller,
                           const RtspMediaSource::Ptr &src,
                           const std::shared_ptr<void> &ownership,
                           const MediaInfo &info,
                           const ProtocolOption &option) : WebRtcTransportImp(poller) {
    _media_info = info;
    _push_src = src;
    _push_src_ownership = ownership;
    _continue_push_ms = option.continue_push_ms;
    CHECK(_push_src);
}

bool WebRtcPusher::close(MediaSource &sender) {
    onShutdown(SockException(Err_shutdown, "close media: " + sender.getUrl()));
    // 主动关闭推流，那么不延时注销  [AUTO-TRANSLATED:ee7cc580]
    // Actively close the stream, then do not delay the logout
    _push_src = nullptr;
    return true;
}

int WebRtcPusher::totalReaderCount(MediaSource &sender) {
    // 主源读者数 + simulcast 各克隆源读者数（克隆源表可能在 poller 线程中被修改，需加锁）
    // 注：此处读取 _push_src 未加锁，而 _push_src 会在 poller 线程中被置空
    auto total_count = _push_src ? _push_src->totalReaderCount() : 0;
    if (_simulcast) {
        std::lock_guard<std::recursive_mutex> lock(_mtx);
        for (auto &src : _push_src_sim) {
            total_count += src.second->totalReaderCount();
        }
    }
    return total_count;
}

MediaOriginType WebRtcPusher::getOriginType(MediaSource &sender) const {
    return MediaOriginType::rtc_push;
}

string WebRtcPusher::getOriginUrl(MediaSource &sender) const {
    return _media_info.full_url;
}

std::shared_ptr<SockInfo> WebRtcPusher::getOriginSock(MediaSource &sender) const {
    return static_pointer_cast<SockInfo>(getSession());
}

toolkit::EventPoller::Ptr WebRtcPusher::getOwnerPoller(MediaSource &sender) {
    return getPoller();
}

void WebRtcPusher::onRecvRtp(MediaTrack &track, const string &rid, RtpPacket::Ptr rtp) {
    // 1. 非 simulcast：直接写入主源；keyPos 传 false，由 RtspMediaSourceImp 内部解析判断关键帧
    //    注：_push_src 可能已被 close()/onShutdown() 置空，release 构建下 assert 不生效
    if (!_simulcast) {
        assert(_push_src);
        _push_src->onWrite(rtp, false);
        return;
    }

    // 2. simulcast 音频：只有一路，复制写入所有已创建的克隆源（视频层出现前到达的音频会被丢弃）
    //    注：此处遍历 _push_src_sim 未加 _mtx
    if (rtp->type == TrackAudio) {
        // 音频  [AUTO-TRANSLATED:a577d8e1]
        // Audio
        for (auto &pr : _push_src_sim) {
            pr.second->onWrite(rtp, false);
        }
    } else {
        // 视频  [AUTO-TRANSLATED:904730ac]
        // Video
        // 3. simulcast 视频：按 rid 找对应层的源，首次出现时从主源克隆（复用 SDP 与协议选项），
        //    流名为 stream_rid（rid 为空时与主源同名），并把本对象设为其监听者、保存所有权
        std::lock_guard<std::recursive_mutex> lock(_mtx);
        auto &src = _push_src_sim[rid];
        if (!src) {
            const auto& stream = _push_src->getMediaTuple().stream;
            auto src_imp = _push_src->clone(rid.empty() ? stream : stream + '_' + rid);
            _push_src_sim_ownership[rid] = src_imp->getOwnership();
            src_imp->setListener(static_pointer_cast<WebRtcPusher>(shared_from_this()));
            src = src_imp;
        }
        src->onWrite(std::move(rtp), false);
    }
}

void WebRtcPusher::onStartWebRTC() {
    WebRtcTransportImp::onStartWebRTC();
    // 协商结果中任一 m-line 有 rid 或 SIM ssrc 组即视为 simulcast；可接收时用 answer SDP 转成的 RTSP SDP 初始化主源
    _simulcast = _answer_sdp->supportSimulcast();
    if (canRecvRtp() && _push_src) {
        _push_src->setSdp(_answer_sdp->toRtspSdp());
    }
}

void WebRtcPusher::onDestory() {
    auto duration = getDuration();
    auto bytes_usage = getBytesUsage();
    // 流量统计事件广播  [AUTO-TRANSLATED:6b0b1234]
    // Traffic statistics event broadcast
    GET_CONFIG(uint32_t, iFlowThreshold, General::kFlowThreshold);

    // 1. 推流统计：流量超过 general.flowThreshold（KB）时广播（isPlayer=false）
    if (getSession()) {
        WarnL << "RTC推流器(" << _media_info.shortUrl() << ")结束推流,耗时(s):" << duration;
        if (bytes_usage >= iFlowThreshold * 1024) {
            NOTICE_EMIT(BroadcastFlowReportArgs, Broadcast::kBroadcastFlowReport, _media_info, bytes_usage, duration, false, *getSession());
        }
    }

    // 2. 断连续推：_push_src 仍在（非主动关闭）且配置了延时，则先释放所有权允许新推流接管，
    //    再由一个只执行一次（返回 0）的延时任务持有源 _continue_push_ms 毫秒，到期后释放引用使源注销。
    //    实际延时为 _continue_push_ms，并非固定 10 秒；simulcast 克隆源不参与延时保留
    if (_push_src && _continue_push_ms) {
        // 取消所有权  [AUTO-TRANSLATED:4895d8fa]
        // Cancel ownership
        _push_src_ownership = nullptr;
        // 延时10秒注销流  [AUTO-TRANSLATED:e1bb11f9]
        // Delay 10 seconds to log out the stream
        auto push_src = std::move(_push_src);
        getPoller()->doDelayTask(_continue_push_ms, [push_src]() { return 0; });
    }
    WebRtcTransportImp::onDestory();
}

void WebRtcPusher::onRtcConfigure(RtcConfigure &configure) const {
    WebRtcTransportImp::onRtcConfigure(configure);
    // 这只是推流  [AUTO-TRANSLATED:f877bf98]
    // This is just pushing the stream
    configure.audio.direction = configure.video.direction = RtpDirection::recvonly;
}

float WebRtcPusher::getLossRate(MediaSource &sender,TrackType type) {
    return WebRtcTransportImp::getLossRate(type);
}

void WebRtcPusher::OnDtlsTransportClosed(const RTC::DtlsTransport *dtlsTransport) {
   // 主动关闭推流，那么不等待重推  [AUTO-TRANSLATED:1ff514d7]
   // Actively close the stream, then do not wait for re-pushing
    _push_src = nullptr;
    WebRtcTransportImp::OnDtlsTransportClosed(dtlsTransport);
}

void WebRtcPusher::onRtcpBye() {
     WebRtcTransportImp::onRtcpBye();
}

void WebRtcPusher::onShutdown(const SockException &ex) {
     _push_src = nullptr;
     WebRtcTransportImp::onShutdown(ex);
}

////////////////////////////////////////////////////////////////////////////////////////

WebRtcPlayerClient::Ptr WebRtcPlayerClient::create(const EventPoller::Ptr &poller, WebRtcTransport::Role role,
                                                   WebRtcTransport::SignalingProtocols signaling_protocols) {
    WebRtcPlayerClient::Ptr pusher(new WebRtcPlayerClient(poller), [](WebRtcPlayerClient *ptr) {
        ptr->onDestory();
        delete ptr;
    });

    pusher->setRole(role);
    pusher->setSignalingProtocols(signaling_protocols);
    pusher->onCreate();
    return pusher;
}

WebRtcPlayerClient::WebRtcPlayerClient(const EventPoller::Ptr &poller)
    : WebRtcTransportImp(poller) {
    _demuxer = std::make_shared<RtspDemuxer>();
}

void WebRtcPlayerClient::onRecvRtp(MediaTrack &track, const string &rid, RtpPacket::Ptr rtp) {
    // demuxer 返回该包是否为关键帧的第一个包，作为 keyPos 传给媒体源（用于 GOP 缓存切分）
    auto key_pos = _demuxer->inputRtp(rtp);
    if (_push_src) {
        _push_src->onWrite(rtp, key_pos);
    }
}

void WebRtcPlayerClient::onStartWebRTC() {
    WebRtcTransportImp::onStartWebRTC();
    // 拉流客户端不支持 simulcast，协商出 simulcast 时抛异常
    CHECK(!_answer_sdp->supportSimulcast());
    auto sdp = _answer_sdp->toRtspSdp();
    if (canRecvRtp()) {
        if (_push_src) {
            _push_src->setSdp(sdp);
        }
        _demuxer->loadSdp(sdp);
    }
}

void WebRtcPlayerClient::onRtcConfigure(RtcConfigure &configure) const {
    WebRtcTransportImp::onRtcConfigure(configure);
    // 这只是推流  [AUTO-TRANSLATED:f877bf98]
    // This is just pushing the stream
    configure.audio.direction = configure.video.direction = RtpDirection::recvonly;
}

vector<Track::Ptr> WebRtcPlayerClient::getTracks(bool ready) const {
    return _demuxer->getTracks(ready);
}

void WebRtcPlayerClient::setMediaSource(RtspMediaSource::Ptr src) {
    _push_src = std::move(src);
    if (_push_src && canRecvRtp()) {
        _push_src->setSdp(_answer_sdp->toRtspSdp());
    }
}

}// namespace mediakit
