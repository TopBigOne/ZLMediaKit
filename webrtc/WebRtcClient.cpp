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
 * @file WebRtcClient.cpp
 * @brief WebRTCUrl 解析与 WebRtcClient 信令协商流程的实现，类说明与时序见 WebRtcClient.h。
 */

#include "Common/config.h"
#include "Common/Parser.h"
#include "Util/onceToken.h"
#include "WebRtcClient.h"

using namespace std;
using namespace toolkit;

namespace mediakit {

// 注意：下面格式说明中的 room_id 参数名与实际实现不一致，代码实际读取的是 peer_room_id 和 signaling_protocols
// # WebRTCUrl format
// ## whep/whip over http sfu: webrtc://server_host:server_port/{{app}}/{{streamid}}
// ## whep/whip over https sfu: webrtcs://server_host:server_port/{{app}}/{{streamid}}
// ## websocket p2p: webrtc://{{signaling_server_host}}:{{signaling_server_port}}/{{app}}/{{streamid}}?room_id={{peer_room_id}}
// ## websockets p2p: webrtcs://{{signaling_server_host}}:{{signaling_server_port}}/{{app}}/{{streamid}}?room_id={{peer_room_id}}
void WebRTCUrl::parse(const string &strUrl, bool isPlayer) {
    DebugL << "url: " << strUrl;
    _full_url = strUrl;
    // 1. 拆出 '?' 之后的参数串
    auto url = strUrl;
    auto pos = url.find("?");
    if (pos != string::npos) {
        _params = url.substr(pos + 1);
        url.erase(pos);
    }

    // 2. 解析 schema：webrtcs 表示 https/wss。没有 "://" 时把 schema_pos 设为 -3(size_t 回绕)，
    //    使下面 schema_pos + 3 恰好为 0，即从头开始解析；但这种情况下 _is_ssl 未被赋值
    auto schema_pos = url.find("://");
    if (schema_pos != string::npos) {
        auto schema = url.substr(0, schema_pos);
        _is_ssl = strcasecmp(schema.data(), "webrtcs") == 0;
    } else {
        schema_pos = -3;
    }
    // 3. 按 '/' 切分 "host[:port]/app/stream..."：第一段为 host:port，第二段为 app，其余拼回为 stream
    // set default port
    _port = _is_ssl ? 443 : 80;
    auto split_vec = split(url.substr(schema_pos + 3), "/");
    if (split_vec.size() > 0) {
        splitUrl(split_vec[0], _host, _port);
        _vhost = _host;
        if (_vhost == "localhost" || isIP(_vhost.data())) {
            // 如果访问的是localhost或ip，那么则为默认虚拟主机
            _vhost = DEFAULT_VHOST;
        }
    }
    if (split_vec.size() > 1) {
        _app = split_vec[1];
    }
    if (split_vec.size() > 2) {
        string stream_id;
        for (size_t i = 2; i < split_vec.size(); ++i) {
            stream_id.append(split_vec[i] + "/");
        }
        if (stream_id.back() == '/') {
            stream_id.pop_back();
        }
        _stream = stream_id;
    }

    // 4. 解析 URL 参数：vhost、peer_room_id、signaling_protocols
    // for vhost
    auto kv = Parser::parseArgs(_params);
    auto it = kv.find(VHOST_KEY);
    if (it != kv.end()) {
        _vhost = it->second;
    }

    GET_CONFIG(bool, enableVhost, General::kEnableVhost);
    if (!enableVhost || _vhost.empty()) {
        // 如果关闭虚拟主机或者虚拟主机为空，则设置虚拟主机为默认
        _vhost = DEFAULT_VHOST;
    }

    // for peer_room_id
    it = kv.find("peer_room_id");
    if (it != kv.end()) {
        _peer_room_id = it->second;
    }

    // 取值直接强转为枚举，不校验范围；非 0/1 的值会在 doNegotiate 时抛 invalid_argument，非数字时 stoi 抛异常
    it = kv.find("signaling_protocols");
    if (it != kv.end()) {
        _signaling_protocols = (WebRtcTransport::SignalingProtocols)(stoi(it->second));
    }

    // 5. 拼接 WHEP/WHIP 协商地址(按 zl 自身 HTTP API 路径)，原始参数原样追加；
    //    StrPrinter 的 << endl 只是把结果转成 std::string，并不会追加换行
    auto suffix = _host + ":" + to_string(_port);
    suffix += (isPlayer ? "/index/api/whep" : "/index/api/whip");
    suffix += "?app=" + _app + "&stream=" + _stream;
    if (!_params.empty()) {
        suffix += "&" + _params;
    }
    if (_is_ssl) {
        _negotiate_url = StrPrinter << "https://" << suffix << endl;
    } else {
        _negotiate_url = StrPrinter << "http://" << suffix << endl;
    }
}

////////////  WebRtcClient //////////////////////////

WebRtcClient::WebRtcClient(toolkit::EventPoller::Ptr poller) {
    DebugL;
    _poller = poller ? std::move(poller) : EventPollerPool::Instance().getPoller();
}

WebRtcClient::~WebRtcClient() {
    // 析构时虚函数已不再分派到子类，doBye 内部调用的 getTimeOutSec 使用的是本类实现
    doBye();
    DebugL;
}

void WebRtcClient::startConnect() {
    DebugL;
    doNegotiate();
}

void WebRtcClient::connectivityCheck() {
    DebugL;
    return _transport->connectivityCheckForSFU();
}

void WebRtcClient::onNegotiateFinish() {
    DebugL;
    // 先标记协商完成：此后的失败由子类按 onShutdown 处理，析构/teardown 时需要 doBye
    _is_negotiate_finished = true;
    if (WebRtcTransport::SignalingProtocols::WEBSOCKET == _url._signaling_protocols) {
        // P2P模式需要gathering candidates
        gatheringCandidate(_peer->getIceServer());
    } else if (WebRtcTransport::SignalingProtocols::WHEP_WHIP == _url._signaling_protocols) {
        // SFU模式不会存在IP不通的情况， answer中就携带了candidates, 直接进行connectivityCheck
        connectivityCheck();
    }
}

void WebRtcClient::doNegotiate() {
    DebugL;
    switch (_url._signaling_protocols) {
        case WebRtcTransport::SignalingProtocols::WHEP_WHIP: return doNegotiateWhepOrWhip();
        case WebRtcTransport::SignalingProtocols::WEBSOCKET: return doNegotiateWebsocket();
        default: throw std::invalid_argument(StrPrinter << "not support signaling_protocols: " << (int)_url._signaling_protocols);
    }
}

void WebRtcClient::doNegotiateWhepOrWhip() {
    DebugL << _url._negotiate_url;

    weak_ptr<WebRtcClient> weak_self = static_pointer_cast<WebRtcClient>(shared_from_this());
    // 1. 由子类创建好的 transport 生成 offer SDP
    auto offer_sdp = _transport->createOfferSdp();
    DebugL << "send offer:\n" << offer_sdp;

    // 2. 以 application/sdp 为 body POST 到协商地址；短连接，超时为 getTimeOutSec()。
    //    回调 lambda 持有 requester 自身(自持有，保证请求期间不被释放)，回调结束时再显式释放
    auto requester = make_shared<HttpRequester>();
    requester->setMethod("POST");
    requester->addHeader("Content-Type", "application/sdp");
    requester->setRequestKeepAlive(false);
    requester->setBody(std::move(offer_sdp));
    // 3. 处理应答：网络错误或非 201 状态以失败回调；成功则记录 Location 作为 DELETE 地址，
    //    设置 answer 后进入 onNegotiateFinish。客户端已析构时直接丢弃应答
    requester->startRequester(_url._negotiate_url, [weak_self, requester](const toolkit::SockException &ex, const Parser &response) mutable {
        // 回调结束即释放自持有的requester，显式打断循环引用
        onceToken token(nullptr, [&]() mutable { requester.reset(); });
        auto strong_self = weak_self.lock();
        if (!strong_self) {
            return;
        }
        if (ex) {
            WarnL << "network err:" << ex;
            strong_self->onResult(ex);
            return;
        }

        DebugL << "status:" << response.status() << "\r\n"
               << "Location:\r\n"
               << response.getHeader()["Location"] << "\r\nrecv answer:\n"
               << response.content();
        strong_self->_url._delete_url = response.getHeader()["Location"];
        if ("201" != response.status()) {
            strong_self->onResult(SockException(Err_other, response.content()));
            return;
        }
        strong_self->_transport->setAnswerSdp(response.content());
        strong_self->onNegotiateFinish();
    }, getTimeOutSec());
}

void WebRtcClient::doNegotiateWebsocket() {
    DebugL;
#if 0
    //TODO: 当前暂将每一路呼叫都使用一个独立的peer_connection,不复用
    _peer = getWebrtcRoomKeeper(_url._host, _url._port);
    if (_peer) {
        checkIn();
        return;
    }
#endif

    // 未注册的,先增加注册流程，并在此次播放结束后注销
    InfoL << (StrPrinter << "register to signaling server " << _url._host << "::" << _url._port << " first");
    // 1. 以随机房间 "ringing_<16 位随机串>" 新建一个信令客户端(不放入房间保持器全局表，由 _peer 持有)
    auto room_id = "ringing_" + makeRandStr(16);
    _peer = make_shared<WebRtcSignalingPeer>(_url._host, _url._port, _url._is_ssl, room_id);
    weak_ptr<WebRtcClient> weak_self = static_pointer_cast<WebRtcClient>(shared_from_this());
    // 2. 连接结果：失败直接回调 onResult；成功则注册房间，注册回调里发起呼叫。
    //    注意注册回调没有检查 ex，注册失败/超时也会继续 checkIn
    _peer->setOnConnect([weak_self](const SockException &ex) {
        if (auto strong_self = weak_self.lock()) {
            if (ex) {
                strong_self->onResult(ex);
                return;
            }

            auto cb = [weak_self](const SockException &ex, const string &key) {
                if (auto strong_self = weak_self.lock()) {
                    strong_self->checkIn();
                }
            };
            strong_self->_peer->regist(cb);
        }
    });
    // 3. 发起 WebSocket 连接
    _peer->connect();
}

void WebRtcClient::checkIn() {
    DebugL;
    weak_ptr<WebRtcClient> weak_self = static_pointer_cast<WebRtcClient>(shared_from_this());
    // 用 URL 中的 vhost/app/stream 作为呼叫目标流；transport identifier 用于之后把 candidate 与本端 transport 关联。
    // 收到 answer 后的处理与 WHEP/WHIP 相同：setAnswerSdp -> onNegotiateFinish；失败(被拒/超时)回调 onResult
    auto tuple = MediaTuple(_url._vhost, _url._app, _url._stream, _url._params);
    _peer->checkIn(_url._peer_room_id, tuple, _transport->getIdentifier(), _transport->createOfferSdp(), isPlayer(),
                   [weak_self](const SockException &ex, const std::string &answer) {
        auto strong_self = weak_self.lock();
        if (!strong_self) {
            return;
        }
        if (ex) {
            WarnL << "network err:" << ex;
            strong_self->onResult(ex);
            return;
        }

        strong_self->_transport->setAnswerSdp(answer);
        strong_self->onNegotiateFinish();
    }, getTimeOutSec());
}

void WebRtcClient::checkOut() {
    DebugL;
    // tuple 未被使用
    auto tuple = MediaTuple(_url._vhost, _url._app, _url._stream);
    // 发 bye、注销临时房间(结果忽略)；两者都是投递到 _peer 的 poller 异步执行，
    // 若 _peer 在任务执行前已被释放，消息就不会发出
    if (_peer) {
        _peer->checkOut(_url._peer_room_id);
        _peer->unregist([](const SockException &ex) {});
    }
}

void WebRtcClient::candidate(const std::string &candidate, const std::string &ufrag, const std::string &pwd) {
    _peer->candidate(_transport->getIdentifier(), candidate, ufrag, pwd);
}

void WebRtcClient::gatheringCandidate(IceServerInfo::Ptr ice_server) {
    DebugL;
    std::weak_ptr<WebRtcClient> weak_self = std::static_pointer_cast<WebRtcClient>(shared_from_this());
    // 每收集到一个本端 candidate(host/srflx/relay)就经信令发给对端；客户端已析构时丢弃
    _transport->gatheringCandidate(ice_server, [weak_self](const std::string& transport_identifier, const std::string& candidate,
        const std::string& ufrag, const std::string& pwd) {
        auto strong_self = weak_self.lock();
        if (!strong_self) {
            return;
        }
        strong_self->candidate(candidate, ufrag, pwd);
    });
}

void WebRtcClient::doBye() {
    DebugL;
    // 只在协商完成后执行一次(teardown 与析构都可能调用)；先清标志防止重复发送
    if (!_is_negotiate_finished) {
        return;
    }
    _is_negotiate_finished = false;

    switch (_url._signaling_protocols) {
        case WebRtcTransport::SignalingProtocols::WHEP_WHIP: return doByeWhepOrWhip();
        case WebRtcTransport::SignalingProtocols::WEBSOCKET: return checkOut();
        default: throw std::invalid_argument(StrPrinter << "not support signaling_protocols: " << (int)_url._signaling_protocols);
    }
}

void WebRtcClient::doByeWhepOrWhip() {
    DebugL;
    // 向协商时得到的资源地址发送 DELETE(Location 为空时请求会失败，只打印告警)；
    // 回调不依赖 this，客户端析构后请求仍会完成
    auto requester = make_shared<HttpRequester>();
    requester->setMethod("DELETE");
    requester->setRequestKeepAlive(false);
    try {
        requester->startRequester(_url._delete_url, [requester](const toolkit::SockException &ex, const Parser &response) mutable {
            // 回调结束即释放自持有的requester，显式打断循环引用
            onceToken token(nullptr, [&]() mutable { requester.reset(); });
            if (ex) {
                WarnL << "network err:" << ex;
                return;
            }
            DebugL << "status:" << response.status();
        }, getTimeOutSec());
    } catch (std::exception &ex) {
        // doBye()可能在~WebRtcClient()(noexcept)中被调用，吞掉异常防止std::terminate
        WarnL << "send delete_webrtc request failed:" << ex.what();
    }
}

float WebRtcClient::getTimeOutSec() {
    GET_CONFIG(uint32_t, timeout, Rtc::kTimeOutSec);
    if (timeout <= 0) {
        WarnL << "config rtc. " << Rtc::kTimeOutSec << ": " << timeout << " not vaild";
        return 5.0;
    }
    return (float)timeout;
}

} /* namespace mediakit */
