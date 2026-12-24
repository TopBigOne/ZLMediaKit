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
 * @file WebRtcSignalingPeer.cpp
 * @brief WebSocket P2P 信令客户端(房间保持器 / 主叫)的实现，类说明与完整呼叫时序见 WebRtcSignalingPeer.h。
 */

#include "WebRtcSignalingPeer.h"
#include "WebRtcSignalingMsg.h"
#include "Util/util.h"
#include "Common/config.h"
#include "json/value.h"

using namespace std;
using namespace toolkit;
using namespace mediakit::Rtc;

namespace mediakit {

// 注册到的信令服务器列表
// 不允许注册到同一个服务器地址
/// 房间保持器全局表："host:port" -> WebRtcSignalingPeer(强引用)，内部有递归锁
static ServiceController<WebRtcSignalingPeer> s_room_keepers;

/**
 * @brief 生成房间保持器的 key。
 * @param host 信令服务器地址
 * @param port 信令服务器端口
 * @return "host:port"
 */
static inline string getRoomKeepersKey(const string &host, uint16_t &port) {
    return host + ":" + std::to_string(port);
}

void addWebrtcRoomKeeper(const string &host, uint16_t port, const std::string& room_id, bool ssl,
                         const function<void(const SockException &ex, const string &key)> &cb) {
    DebugL;
    // 1. 同一个信令服务器地址只允许一个房间保持器，已存在时直接返回成功
    auto key = getRoomKeepersKey(host, port);
    if (s_room_keepers.find(key)) {
        //已经发起注册了
        cb(SockException(Err_success), key);
        return;
    }
    // 2. 创建并加入全局表(poller 为空，由 TcpClient 从线程池选取)
    auto peer = s_room_keepers.make(key, host, port, ssl, room_id);
    // 注册被服务端拒绝时(handleRegisterReject -> onShutdown)把自己移出全局表
    peer->setOnShutdown([key] (const SockException &ex) {
        InfoL << "webrtc peer shutdown, key: " << key << ", " << ex.what();
        s_room_keepers.erase(key);
    });

    // 3. WebSocket 连接完成后立即发起注册，注册结果通过 cb 返回给 HTTP API 调用方。
    //    注意：这里没有检查 ex(连接失败时也会调用 regist)；并且 lambda 强引用捕获了 peer，
    //    而该 lambda 又保存在 peer 自己的 _on_connect 中，形成循环引用
    peer->setOnConnect([peer, cb] (const SockException &ex) {
        peer->regist(cb);
    });
    // 4. 发起连接
    peer->connect();
}

void delWebrtcRoomKeeper(const std::string &key, const std::function<void(const SockException &ex)> &cb) {
    auto peer = s_room_keepers.find(key);
    if (!peer) {
        return cb(SockException(Err_other, "room_key not exist"));
    }
    // 先异步发送 unregister(cb 在收到应答或超时后回调)，再立即从全局表移除；
    // 此后 WebSocket 连接并不会被主动关闭
    peer->unregist(cb);
    s_room_keepers.erase(key);
}

void listWebrtcRoomKeepers(const std::function<void(const std::string& key, const WebRtcSignalingPeer::Ptr& p)> &cb) {
    s_room_keepers.for_each(cb);
}

Json::Value ToJson(const WebRtcSignalingPeer::Ptr& p) {
    return p->makeInfoJson();
}

WebRtcSignalingPeer::Ptr getWebrtcRoomKeeper(const string &host, uint16_t port) {
    return s_room_keepers.find(getRoomKeepersKey(host, port));
}

////////////  WebRtcSignalingPeer //////////////////////////

WebRtcSignalingPeer::WebRtcSignalingPeer(const std::string &host, uint16_t port, bool ssl, const std::string &room_id, const EventPoller::Ptr &poller)
    : WebSocketClient<TcpClient>(poller)
    , _room_id(room_id) {
    TraceL;
    // 信令服务的 WebSocket 路径固定为 /signaling
    // TODO: not support wss now
    _ws_url = StrPrinter << (ssl ? "wss://" : "ws://") + host << ":" << port << "/signaling";
    _room_key = getRoomKeepersKey(host, port);
}

WebRtcSignalingPeer::~WebRtcSignalingPeer() {
    DebugL << "room_id: " << _room_id;
}

void WebRtcSignalingPeer::connect() {
    DebugL;
    startWebSocket(_ws_url);
}

void WebRtcSignalingPeer::regist(const function<void(const SockException &ex, const string &key)> &cb) {
    DebugL;
    std::weak_ptr<WebRtcSignalingPeer> weak_self = std::static_pointer_cast<WebRtcSignalingPeer>(shared_from_this());
    // 切到本对象 poller 线程发送；cb 签名(ex, key) 与 ResponseTrigger(ex, msg) 兼容，可直接作为应答回调
    getPoller()->async([weak_self, cb]() mutable {
        if (auto strong_self = weak_self.lock()) {
            strong_self->sendRegisterRequest(std::move(cb));
        }
    });
}

void WebRtcSignalingPeer::unregist(const function<void(const SockException &ex)> &cb) {
    DebugL;
    // 把只关心 ex 的回调适配为 ResponseTrigger(ex, msg)，丢弃 msg
    auto trigger = [cb](const SockException &ex, std::string msg) { cb(ex); };
    std::weak_ptr<WebRtcSignalingPeer> weak_self = std::static_pointer_cast<WebRtcSignalingPeer>(shared_from_this());
    // 切到本对象 poller 线程发送；对象已析构则什么也不做
    getPoller()->async([weak_self, trigger]() mutable {
        if (auto strong_self = weak_self.lock()) {
            strong_self->sendUnregisterRequest(std::move(trigger));
        }
    });
}

void WebRtcSignalingPeer::checkIn(const std::string& peer_room_id, const MediaTuple &tuple, const std::string& identifier,
                                  const std::string& offer, bool is_play,
                                  const function<void(const SockException &ex, const std::string& answer)> &cb, float timeout_sec) {
    DebugL;
    std::weak_ptr<WebRtcSignalingPeer> weak_self = std::static_pointer_cast<WebRtcSignalingPeer>(shared_from_this());
    // 切到 poller 线程后再修改 _tours 并发送请求(按值捕获全部参数；timeout_sec 在这里没有被使用)
    getPoller()->async([=] () mutable {
        TraceL;
        if (auto strong_self = weak_self.lock()) {
            // 1. 为本次呼叫生成 guest_id("<本端 room_id>_<16 位随机串>")，并登记主叫关系，
            //    之后收发 candidate 时靠它把消息与本端 transport 关联起来。
            //    若同一 peer_room_id 已有记录，emplace 不会覆盖旧记录
            auto guest_id = strong_self->_room_id + "_" + makeRandStr(16);
            strong_self->_tours.emplace(peer_room_id, std::make_pair(guest_id, identifier));
            // 2. 包装应答回调：失败(被拒/超时)时清除主叫关系，成功时保留(挂断时由 checkOut 清除)
            auto trigger = ([cb, peer_room_id, weak_self](const SockException &ex, const std::string &msg) {
                auto strong_self = weak_self.lock();
                if (ex && strong_self) {
                    strong_self->_tours.erase(peer_room_id);
                }
                return cb(ex, msg);
            });
            // 3. 发送 call 请求，应答超时为 sendRequest 默认的 10 秒
            strong_self->sendCallRequest(peer_room_id, guest_id, tuple, offer, is_play, std::move(trigger));
        }
    });
}

void WebRtcSignalingPeer::checkOut(const std::string& peer_room_id) {
    DebugL;
    std::weak_ptr<WebRtcSignalingPeer> weak_self = std::static_pointer_cast<WebRtcSignalingPeer>(shared_from_this());
    // 切到 poller 线程：存在呼叫记录才发送 bye，并删除记录；本端 transport 的关闭由调用方负责
    getPoller()->async([=] () {
        TraceL;
        if (auto strong_self = weak_self.lock()) {
            auto it = strong_self->_tours.find(peer_room_id);
            if (it != strong_self->_tours.end()) {
                auto &guest_id = it->second.first;
                strong_self->sendByeIndication(peer_room_id, guest_id);
                strong_self->_tours.erase(it);
            }
        }
    });
}

void WebRtcSignalingPeer::candidate(const std::string& transport_identifier, const std::string& candidate, const std::string& ice_ufrag, const std::string& ice_pwd) {
    std::weak_ptr<WebRtcSignalingPeer> weak_self = std::static_pointer_cast<WebRtcSignalingPeer>(shared_from_this());
    // candidate 通常由 transport 所在 poller 线程回调上来，这里切到信令连接的 poller 线程再发送
    getPoller()->async([=] () {
        if (auto strong_self = weak_self.lock()) {
            strong_self->sendCandidateIndication(transport_identifier, candidate, ice_ufrag, ice_pwd);
        }
    });
}

void WebRtcSignalingPeer::processOffer(SIGNALING_MSG_ARGS, WebRtcInterface &transport) {
    try {
        // 1. 用主叫的 offer 生成 answer(插件失败时 transport 为 WebRtcException，这里会抛异常)
        auto sdp = transport.getAnswerSdp((const std::string )allArgs[SDP_KEY]);
        // 2. 登记被叫关系并回复 accept/call(带 answer SDP)
        auto tuple = MediaTuple(allArgs[CALL_VHOST_KEY], allArgs[CALL_APP_KEY], allArgs[CALL_STREAM_KEY]);
        answer(allArgs[GUEST_ID_KEY], tuple, transport.getIdentifier(), sdp, allArgs[TYPE_KEY] == TYPE_VALUE_PLAY, allArgs[TRANSACTION_ID_KEY]);

        // 3. 用注册时得到的 STUN/TURN 服务器开始收集本端 candidate，
        //    每收集到一个就通过 candidate() 经信令发给主叫(trickle ICE)
        std::weak_ptr<WebRtcSignalingPeer> weak_self = std::static_pointer_cast<WebRtcSignalingPeer>(shared_from_this());
        transport.gatheringCandidate(_ice_server, [weak_self](const std::string& transport_identifier,
                                                              const std::string& candidate, const std::string& ufrag, const std::string& pwd) {
            if (auto strong_self = weak_self.lock()) {
                strong_self->candidate(transport_identifier, candidate, ufrag, pwd);
            }
        });
    } catch (std::exception &ex) {
        // 4. 失败路径：回复 reject/call，回显呼叫的关键字段，reason 为异常描述。
        //    注意若异常在第 2 步之后才抛出，主叫会先后收到同一事务的 accept 和 reject
        Json::Value body;
        body[METHOD_KEY]   = allArgs[METHOD_KEY];
        body[ROOM_ID_KEY]  = allArgs[ROOM_ID_KEY];
        body[GUEST_ID_KEY] = allArgs[GUEST_ID_KEY];
        body[CALL_VHOST_KEY] = allArgs[CALL_VHOST_KEY];
        body[CALL_APP_KEY] = allArgs[CALL_APP_KEY];
        body[CALL_STREAM_KEY] = allArgs[CALL_STREAM_KEY];
        body[TYPE_KEY] = allArgs[TYPE_KEY];
        sendRefusesResponse(body, allArgs[TRANSACTION_ID_KEY], ex.what());
    }
}

void WebRtcSignalingPeer::answer(const std::string& guest_id, const MediaTuple &tuple, const std::string& identifier, const std::string& sdp, bool is_play, const std::string& transaction_id) {
    // 先登记 guest_id -> transport，之后的 candidate/bye 都靠它找到本端 transport
    _peer_guests.emplace(guest_id, identifier);
    sendCallAccept(guest_id, tuple, sdp, is_play, transaction_id);
}

void WebRtcSignalingPeer::setOnConnect(function<void(const SockException &ex)> cb) {
    _on_connect = cb ? std::move(cb) : [](const SockException &) {};
}

void WebRtcSignalingPeer::onConnect(const SockException &ex) {
    TraceL;
    // 先通知上层(通常会在回调里发起 register)，再启动应答超时检查；
    // 两者都在同一 poller 线程中，register 请求的超时计时不受影响
    if (_on_connect) {
        _on_connect(ex);
    }
    if (!ex) {
        createResponseExpiredTimer();
    }
}

void WebRtcSignalingPeer::setOnShutdown(function<void(const SockException &ex)> cb) {
    _on_shutdown = cb ? std::move(cb) : [](const SockException &) {};
}

void WebRtcSignalingPeer::onShutdown(const SockException &ex) {
    TraceL;
    if (_on_shutdown) {
        _on_shutdown(ex);
    }
}

void WebRtcSignalingPeer::onRecv(const Buffer::Ptr &buffer) {
    TraceL << "recv msg:\r\n" << buffer->data();

    // 1. 解析 JSON 并包装为 HttpAllArgs(Parser 为空)，以复用 CHECK_ARGS 与 allArgs[key]
    Json::Value args;
    Json::Reader reader;
    reader.parse(buffer->data(), args);
    Parser parser;
    HttpAllArgs<decltype(args)> allArgs(parser, args);

    // 2. 公共字段校验；缺字段时抛异常，未在本函数捕获(见头文件 @warning)
    CHECK_ARGS(METHOD_KEY, TRANSACTION_ID_KEY);

    // 3. (class, method) -> 处理函数 的分发表，进程内只初始化一次
    /// 消息处理成员函数指针类型
    using MsgHandler = void (WebRtcSignalingPeer::*)(SIGNALING_MSG_ARGS);
    /// 消息分发表，函数内静态变量，初始化后只读
    static std::unordered_map<std::pair<std::string /*class*/, std::string /*method*/>, MsgHandler, ClassMethodHash> s_msg_handlers;

    // 客户端需要处理的消息：自己请求的应答(register/unregister/call 的 accept/reject)、
    // 别人发来的 call 请求，以及 candidate/bye 指示
    static onceToken token([]() {
        s_msg_handlers.emplace(std::make_pair(CLASS_VALUE_ACCEPT, METHOD_VALUE_REGISTER), &WebRtcSignalingPeer::handleRegisterAccept);
        s_msg_handlers.emplace(std::make_pair(CLASS_VALUE_REJECT, METHOD_VALUE_REGISTER), &WebRtcSignalingPeer::handleRegisterReject);
        s_msg_handlers.emplace(std::make_pair(CLASS_VALUE_ACCEPT, METHOD_VALUE_UNREGISTER), &WebRtcSignalingPeer::handleUnregisterAccept);
        s_msg_handlers.emplace(std::make_pair(CLASS_VALUE_REJECT, METHOD_VALUE_UNREGISTER), &WebRtcSignalingPeer::handleUnregisterReject);

        s_msg_handlers.emplace(std::make_pair(CLASS_VALUE_REQUEST, METHOD_VALUE_CALL), &WebRtcSignalingPeer::handleCallRequest);
        s_msg_handlers.emplace(std::make_pair(CLASS_VALUE_ACCEPT, METHOD_VALUE_CALL), &WebRtcSignalingPeer::handleCallAccept);
        s_msg_handlers.emplace(std::make_pair(CLASS_VALUE_REJECT, METHOD_VALUE_CALL), &WebRtcSignalingPeer::handleCallReject);

        s_msg_handlers.emplace(std::make_pair(CLASS_VALUE_INDICATION, METHOD_VALUE_CANDIDATE), &WebRtcSignalingPeer::handleCandidateIndication);
        s_msg_handlers.emplace(std::make_pair(CLASS_VALUE_INDICATION, METHOD_VALUE_BYE), &WebRtcSignalingPeer::handleByeIndication);
    });

    // 4. 分发；未知消息只打印告警
    auto it = s_msg_handlers.find(std::make_pair(allArgs[CLASS_KEY], allArgs[METHOD_KEY]));
    if (it == s_msg_handlers.end()) {
        WarnL << "unsupported class: "<< allArgs[CLASS_KEY] << ", method: " << allArgs[METHOD_KEY] << ", ignore";
        return;
    }
    return (this->*(it->second))(allArgs);
}

void WebRtcSignalingPeer::onError(const SockException &err) {
    WarnL << "room_id: " << _room_id;
    // 按 room_key 从房间保持器表中移除。对于 WebRtcClient 临时创建的主叫 Peer，它本不在表中，
    // 但若同一 host:port 上恰好有房间保持器，会把那个房间保持器误删
    s_room_keepers.erase(_room_key);
    // 除非对端显式的发送了注销执行,否则因为网络异常导致的会话中断，不影响已经进行通信的webrtc会话,仅作移除
}

bool WebRtcSignalingPeer::responseFilter(SIGNALING_MSG_ARGS, ResponseTrigger& trigger) {
    // 1. 只有 accept/reject 才是应答
    if (allArgs[CLASS_KEY] != CLASS_VALUE_ACCEPT && allArgs[CLASS_KEY] != CLASS_VALUE_REJECT) {
        return false;
    }

    // 2. 线性查找同 transaction_id 的等待请求(空 transaction_id 的条目视为通配，正常不会出现)；
    //    method 不一致时保留该请求，让它继续等待直至超时
    for (auto &pr : _response_list) {
        auto &transaction_id = pr.first;
        // mismatch transaction_id
        if (transaction_id != allArgs[TRANSACTION_ID_KEY] && !transaction_id.empty()) {
            continue;
        }

        auto &handle = pr.second;
        if (allArgs[METHOD_KEY] != handle.method) {
            WarnL << "recv response method: " << allArgs[METHOD_KEY] << " mismatch request method: " << handle.method;
            return false;
        }

        // 3. 命中：取出回调并移除该请求，之后不会再触发超时回调
        trigger = std::move(handle.cb);
        _response_list.erase(transaction_id);
        return true;
    }
    return false;
}

void WebRtcSignalingPeer::sendRegisterRequest(ResponseTrigger trigger) {
    TraceL;
    Json::Value body;
    body[CLASS_KEY]   = CLASS_VALUE_REQUEST;
    body[METHOD_KEY]  = METHOD_VALUE_REGISTER;
    body[ROOM_ID_KEY] = getRoomId();
    sendRequest(body, std::move(trigger));
}

void WebRtcSignalingPeer::handleRegisterAccept(SIGNALING_MSG_ARGS) {
    TraceL;
    // 1. 配对 register 请求，非本端发出的应答直接忽略
    ResponseTrigger trigger;
    if (!responseFilter(allArgs, trigger)) {
        return;
    }

    // 2. 校验 ice_servers 必须是非空数组，否则按注册失败回调(此时服务端那边其实已注册成功)
    auto jsonArgs = allArgs.getArgs();
    auto ice_servers = jsonArgs[ICE_SERVERS_KEY];
    if (ice_servers.type() != Json::ValueType::arrayValue) {
        _StrPrinter msg;
        msg << "illegal \"" << ICE_SERVERS_KEY << "\" point";
        WarnL << msg;
        trigger(SockException(Err_other, msg), getRoomKey());
        return;
    }

    if (ice_servers.empty()) {
        _StrPrinter msg;
        msg << "no ice server found in \"" << ICE_SERVERS_KEY << "\" point";
        WarnL << msg;
        trigger(SockException(Err_other, msg), getRoomKey());
        return;
    }

    // 3. 解析 ICE server：url 由 IceServerInfo 解析出 stun/turn 类型和地址，ufrag/pwd 为认证凭证。
    //    有多个元素时后面的会覆盖前面的，最终只保留最后一个。
    //    url 非法时 IceServerInfo 构造会抛异常，此时 trigger 已被取出却不会被回调
    for (auto &ice_server : ice_servers) {
        // only support 1 ice_server now
        auto url = ice_server[URL_KEY].asString();
        _ice_server = std::make_shared<RTC::IceServerInfo>(url);
        _ice_server->_ufrag = ice_server[UFRAG_KEY].asString();
        _ice_server->_pwd = ice_server[PWD_KEY].asString();
    }

    trigger(SockException(Err_success), getRoomKey());
}

void WebRtcSignalingPeer::handleRegisterReject(SIGNALING_MSG_ARGS) {
    TraceL;
    ResponseTrigger trigger;
    if (!responseFilter(allArgs, trigger)) {
        return;
    }

    auto ex = SockException(Err_other, StrPrinter << "register refuses by server, reason: " << allArgs[REASON_KEY]);
    trigger(ex, getRoomKey());
    // 注册被拒(如 room_id 冲突)：通知上层移除本对象(房间保持器会把自己移出全局表)
    onShutdown(ex);
}

void WebRtcSignalingPeer::sendUnregisterRequest(ResponseTrigger trigger) {
    TraceL;
    Json::Value body;
    body[CLASS_KEY]   = CLASS_VALUE_REQUEST;
    body[METHOD_KEY]  = METHOD_VALUE_UNREGISTER;
    body[ROOM_ID_KEY] = _room_id;
    sendRequest(body, std::move(trigger));
}

void WebRtcSignalingPeer::handleUnregisterAccept(SIGNALING_MSG_ARGS) {
    ResponseTrigger trigger;
    if (!responseFilter(allArgs, trigger)) {
        return;
    }

    trigger(SockException(Err_success), getRoomKey());
}

void WebRtcSignalingPeer::handleUnregisterReject(SIGNALING_MSG_ARGS) {
    ResponseTrigger trigger;
    if (!responseFilter(allArgs, trigger)) {
        return;
    }

    auto ex = SockException(Err_other, StrPrinter << "unregister refuses by server, reason: " << allArgs[REASON_KEY]);
    trigger(ex, getRoomKey());
}

void WebRtcSignalingPeer::sendCallRequest(const std::string& peer_room_id, const std::string& guest_id, const MediaTuple &tuple, const std::string& sdp, bool is_play, ResponseTrigger trigger) {
    DebugL;
    Json::Value body;
    body[CLASS_KEY]       = CLASS_VALUE_REQUEST;
    body[METHOD_KEY]      = METHOD_VALUE_CALL;
    body[TYPE_KEY]        = is_play? TYPE_VALUE_PLAY : TYPE_VALUE_PUSH;
    body[GUEST_ID_KEY]    = guest_id; //our guest id
    // room_id 填被叫房间，信令服务器据此路由
    body[ROOM_ID_KEY]     = peer_room_id;
    body[CALL_VHOST_KEY]  = tuple.vhost;
    body[CALL_APP_KEY]    = tuple.app;
    body[CALL_STREAM_KEY] = tuple.stream;
    body[SDP_KEY]         = sdp;
    sendRequest(body, std::move(trigger));
}

void WebRtcSignalingPeer::sendCallAccept(const std::string& peer_guest_id, const MediaTuple &tuple, const std::string& sdp, bool is_play, const std::string& transaction_id) {
    DebugL;
    Json::Value body;
    body[CLASS_KEY]          = CLASS_VALUE_ACCEPT;
    body[METHOD_KEY]         = METHOD_VALUE_CALL;
    body[TRANSACTION_ID_KEY] = transaction_id;
    body[TYPE_KEY]           = is_play? TYPE_VALUE_PLAY : TYPE_VALUE_PUSH;
    body[GUEST_ID_KEY]       = peer_guest_id;
    body[ROOM_ID_KEY]        = _room_id;       //our room id
    body[CALL_VHOST_KEY]     = tuple.vhost;
    body[CALL_APP_KEY]       = tuple.app;
    body[CALL_STREAM_KEY]    = tuple.stream;
    body[SDP_KEY]            = sdp;
    // 应答直接 sendPacket(transaction_id 已在上面填好)，不经过 sendResponse
    sendPacket(body);
}

void WebRtcSignalingPeer::handleCallRequest(SIGNALING_MSG_ARGS) {
    DebugL;
    CHECK_ARGS(GUEST_ID_KEY, ROOM_ID_KEY, CALL_VHOST_KEY, CALL_APP_KEY, CALL_STREAM_KEY, TYPE_KEY);

    // 1. 只接受呼叫本房间的请求，否则静默丢弃(不回复 reject)
    if (allArgs[ROOM_ID_KEY] != getRoomId()) {
        WarnL << "target room_id: " << allArgs[ROOM_ID_KEY] << "mismatch our room_id: " << getRoomId();
        return;
    }

    // 2. 复用 HTTP 接口的 WebRtc 插件机制创建 transport：参数包装为 WebRtcArgsImp，
    //    session_id 用主叫 guest_id；type(play/push)选择插件，插件内部会做播放/推流鉴权、查找媒体源。
    //    play/push 插件以 Role::PEER、SignalingProtocols::WHEP_WHIP 创建 transport(按 WebRtcTransport::onCreate，
    //    这种组合使用 ICE Lite)；结果(成功的 transport 或 WebRtcException)在回调中交给 processOffer
    auto args = std::make_shared<WebRtcArgsImp<Json::Value>>(allArgs, allArgs[GUEST_ID_KEY]);
    std::weak_ptr<WebRtcSignalingPeer> weak_self = std::static_pointer_cast<WebRtcSignalingPeer>(shared_from_this());
    WebRtcPluginManager::Instance().negotiateSdp(*this, allArgs[TYPE_KEY], *args, [allArgs, weak_self](const WebRtcInterface &exchanger) mutable {
        if (auto strong_self = weak_self.lock()) {
            strong_self->processOffer(allArgs, const_cast<WebRtcInterface &>(exchanger));
        }
    });
}

void WebRtcSignalingPeer::handleCallAccept(SIGNALING_MSG_ARGS) {
    DebugL;
    // 1. 按 transaction_id 配对 call 请求(配对成功即从 _response_list 中移除)
    ResponseTrigger trigger;
    if (!responseFilter(allArgs, trigger)) {
        return;
    }

    // 2. 校验字段与呼叫记录(room_id 为被叫房间，guest_id 必须是本端生成的)。
    //    注意下面任一校验失败(含 CHECK_ARGS 抛异常)都直接返回，已取出的 trigger 不会被回调，
    //    checkIn 的调用方将收不到任何结果
    CHECK_ARGS(GUEST_ID_KEY, ROOM_ID_KEY, CALL_VHOST_KEY, CALL_APP_KEY, CALL_STREAM_KEY, TYPE_KEY);

    auto room_id = allArgs[ROOM_ID_KEY];
    auto it = _tours.find(room_id);
    if (it == _tours.end()) {
        WarnL << "not found room_id: " << room_id << " in tours";
        return;
    }

    auto &guest_id = it->second.first;
    if (allArgs[GUEST_ID_KEY] != guest_id) {
        WarnL << "guest_id: " << allArgs[GUEST_ID_KEY] << "mismatch our guest_id: " << guest_id;
        return;
    }

    // 3. 回调 answer SDP；呼叫记录 _tours 保留，供后续 candidate/bye 使用
    trigger(SockException(Err_success), allArgs[SDP_KEY]);
}

void WebRtcSignalingPeer::handleCallReject(SIGNALING_MSG_ARGS) {
    DebugL;
    // 1. 按 transaction_id 配对 call 请求
    ResponseTrigger trigger;
    if (!responseFilter(allArgs, trigger)) {
        return;
    }

    // 2. 校验同 handleCallAccept(失败时同样不会回调 trigger)
    CHECK_ARGS(GUEST_ID_KEY, ROOM_ID_KEY, CALL_VHOST_KEY, CALL_APP_KEY, CALL_STREAM_KEY, TYPE_KEY);

    auto room_id = allArgs[ROOM_ID_KEY];
    auto it = _tours.find(room_id);
    if (it == _tours.end()) {
        WarnL << "not found room_id: " << room_id << " in tours";
        return;
    }

    auto &guest_id = it->second.first;
    if (allArgs[GUEST_ID_KEY] != guest_id) {
        WarnL << "guest_id: " << allArgs[GUEST_ID_KEY] << "mismatch our guest_id: " << guest_id;
        return;
    }

    // 3. 删除呼叫记录并以失败回调(checkIn 中包装的 trigger 也会再 erase 一次，无副作用)
    _tours.erase(room_id);
    trigger(SockException(Err_other, StrPrinter << "call refuses by server, reason: " << allArgs[REASON_KEY]), "");
}

void WebRtcSignalingPeer::handleCandidateIndication(SIGNALING_MSG_ARGS) {
    DebugL;
    CHECK_ARGS(GUEST_ID_KEY, ROOM_ID_KEY, CANDIDATE_KEY, UFRAG_KEY, PWD_KEY);

    // 1. 根据 room_id/guest_id 找到本端对应的 transport identifier：
    //    room_id 是本房间 -> 本端为被叫，用主叫 guest_id 查 _peer_guests；
    //    否则本端为主叫，room_id 是被叫房间，查 _tours 并核对 guest_id
    std::string identifier;
    std::string room_id = allArgs[ROOM_ID_KEY];
    std::string guest_id = allArgs[GUEST_ID_KEY];
    //作为被叫
    if (room_id == getRoomId()) {
        auto it = _peer_guests.find(guest_id);
        if (it == _peer_guests.end()) {
            WarnL << "not found guest_id: " << guest_id;
            return;
        }
        identifier = it->second;
    } else {
        //作为主叫
        for (auto it : _tours) {
            if (room_id != it.first) {
                continue;
            }

            auto info = it.second;
            if (guest_id != info.first) {
                break;
            }
            identifier = info.second;
        }
    }

    TraceL << "recv remote candidate: " << allArgs[CANDIDATE_KEY];

    if (identifier.empty()) {
        WarnL << "target room_id: " << room_id << " not match our room_id: " << getRoomId()
            << ", and target guest_id: " << guest_id << " not match";
        return;
    }

    // 2. 通过全局 transport 表找到 transport(可能已销毁)，解析远端 candidate，
    //    并用消息里的 ufrag/pwd 作为远端 ICE 凭证发起连通性检查。
    //    这里没有切换到 transport 的 poller 线程，是直接在信令线程中调用的
    auto transport = WebRtcTransportManager::Instance().getItem(identifier);
    if (transport) {
        SdpAttrCandidate candidate_attr;
        candidate_attr.parse(allArgs[CANDIDATE_KEY]);
        transport->connectivityCheck(candidate_attr, allArgs[UFRAG_KEY], allArgs[PWD_KEY]);
    }

}

void WebRtcSignalingPeer::handleByeIndication(SIGNALING_MSG_ARGS) {
    DebugL;
    CHECK_ARGS(GUEST_ID_KEY, ROOM_ID_KEY);

    // 1. 只处理发给本房间的 bye(本端为被叫)；本端作为主叫时收到的 bye(room_id 为被叫房间)在这里被忽略
    if (allArgs[ROOM_ID_KEY] != getRoomId()) {
        WarnL << "target room_id: " << allArgs[ROOM_ID_KEY] << "not match our room_id: " << getRoomId();
        return;
    }

    // 2. 删除被叫关系
    auto it = _peer_guests.find(allArgs[GUEST_ID_KEY]);
    if (it == _peer_guests.end()) {
        WarnL << "not found guest_id: " << allArgs[GUEST_ID_KEY];
        return;
    }

    auto identifier = it->second;
    _peer_guests.erase(it);
    // 3. 关闭对应 transport；safeShutdown 会切到 transport 自己的 poller 线程执行
    auto obj = WebRtcTransportManager::Instance().getItem(identifier);
    if (obj) {
        obj->safeShutdown(SockException(Err_shutdown, "deleted by websocket signaling server"));
    }
}

void WebRtcSignalingPeer::sendByeIndication(const std::string& peer_room_id, const std::string &guest_id) {
    DebugL;
    Json::Value body;
    body[CLASS_KEY]    = CLASS_VALUE_INDICATION;
    body[METHOD_KEY]   = METHOD_VALUE_BYE;
    body[GUEST_ID_KEY] = guest_id; //our guest id
    // room_id 填被叫房间：信令服务器据此判断这是主叫发起的挂断
    body[ROOM_ID_KEY]  = peer_room_id;
    body[SENDER_KEY]  = guest_id;
    sendIndication(body);
}

void WebRtcSignalingPeer::sendCandidateIndication(const std::string& transport_identifier, const std::string& candidate, const std::string& ice_ufrag, const std::string& ice_pwd) {
    TraceL;
    Json::Value body;
    body[CLASS_KEY]  = CLASS_VALUE_INDICATION;
    body[METHOD_KEY] = METHOD_VALUE_CANDIDATE;
    body[CANDIDATE_KEY] = candidate;
    body[UFRAG_KEY] = ice_ufrag;
    body[PWD_KEY] = ice_pwd;

    // 按 transport_identifier 反查本端角色并填充路由字段(线性遍历)：
    //   被叫：room_id=本房间，guest_id=主叫的 guest_id，sender=本房间
    //   主叫：room_id=被叫房间，guest_id=本端 guest_id，sender=本端 guest_id
    // 两张表都找不到(例如呼叫已结束)时静默丢弃
    //作为被叫
    for (auto &pr : _peer_guests) {
        if (pr.second == transport_identifier) {
            body[ROOM_ID_KEY] = _room_id;
            body[GUEST_ID_KEY] = pr.first; //peer_guest_id
            body[SENDER_KEY]  = _room_id;
            return sendIndication(body);
        }
    }

    //作为主叫
    for (auto &pr : _tours) {
        auto &info = pr.second;
        if (info.second == transport_identifier) {
            body[ROOM_ID_KEY] = pr.first;    //peer room id
            body[GUEST_ID_KEY] = info.first; //our_guest_id
            body[SENDER_KEY]  = info.first;
            return sendIndication(body);
        }
    }
}

void WebRtcSignalingPeer::sendAcceptResponse(const std::string& method, const std::string& transaction_id, const std::string& room_id,
                                             const std::string& guest_id, const std::string& reason) {
    // TODO
}

void WebRtcSignalingPeer::sendRefusesResponse(Json::Value &body, const std::string& transaction_id, const std::string& reason) {
    body[CLASS_KEY]    = CLASS_VALUE_REJECT;
    body[REASON_KEY]   = reason;
    sendResponse(body, transaction_id);
}

void WebRtcSignalingPeer::sendRequest(Json::Value& body, ResponseTrigger trigger, float seconds) {
    auto transaction_id = makeRandStr(32);
    body[TRANSACTION_ID_KEY] = transaction_id;

    // 先登记等待应答(超时由 checkResponseExpired 处理)，再发送；发送失败不会立即回调，只能等超时
    ResponseTuple tuple;
    tuple.ttl_ms = seconds * 1000;
    tuple.method = body[METHOD_KEY].asString();
    tuple.cb = std::move(trigger);
    _response_list.emplace(std::move(transaction_id), std::move(tuple));
    sendPacket(body);
}

void WebRtcSignalingPeer::sendIndication(Json::Value &body) {
    auto transaction_id = makeRandStr(32);
    body[TRANSACTION_ID_KEY] = transaction_id;
    sendPacket(body);
}

void WebRtcSignalingPeer::sendResponse(Json::Value &body, const std::string& transaction_id) {
    body[TRANSACTION_ID_KEY] = transaction_id;
    sendPacket(body);
}

void WebRtcSignalingPeer::sendPacket(Json::Value& body) {
    auto msg = body.toStyledString();
    DebugL << "send msg: " << msg;
    // 经 ClientTypeImp::send 拦截，握手成功后会被封装为 WebSocket 文本帧；未连接时发送失败且无提示
    SockSender::send(std::move(msg));
}

Json::Value WebRtcSignalingPeer::makeInfoJson() {
    Json::Value item;
    item["room_id"] = getRoomId();
    item["room_key"] = getRoomKey();

    // 先拷贝再遍历(拷贝本身未加锁，见头文件 @warning)
    // guests：本端作为被叫时接入的主叫
    Json::Value peer_guests_obj(Json::arrayValue);
    auto peer_guests = _peer_guests;
    for(auto &guest : peer_guests) {
        Json::Value obj;
        obj["guest_id"] = guest.first;
        obj["transport_identifier"] = guest.second;
        peer_guests_obj.append(std::move(obj));
    }
    item["guests"] = std::move(peer_guests_obj);

    // tours：本端作为主叫发起的呼叫
    Json::Value tours_obj(Json::arrayValue);
    auto tours = _tours;
    for(auto &tour : tours){
        Json::Value obj;
        obj["room_id"] = tour.first;
        obj["guest_id"] = tour.second.first;
        obj["transport_identifier"] = tour.second.second;
        tours_obj.append(std::move(obj));
    }
    item["tours"] = std::move(tours_obj);
    return item;
}

void WebRtcSignalingPeer::createResponseExpiredTimer() {
    std::weak_ptr<WebRtcSignalingPeer> weak_self = std::static_pointer_cast<WebRtcSignalingPeer>(shared_from_this());
    // 周期 0.2 秒(200ms)，即超时判定精度约为 200ms；对象已析构时返回 false 停止定时器
    _expire_timer = std::make_shared<Timer>(0.2, [weak_self]() {
        if (auto strong_self = weak_self.lock()) {
            strong_self->checkResponseExpired();
            return true; // 继续定时器
        }
        return false;
    }, getPoller());
}

void WebRtcSignalingPeer::checkResponseExpired() {
    //FIXME: 移动到专门的超时timer中处理
#if 0
    // 设置计时器以检测 offer 响应超时
    _offer_timeout_timer = std::make_shared<Timer>(
        timeout_sec, 
        [this, cb, peer_room_id]() {
            _tours.erase(peer_room_id);
            return false; // 停止计时器
        }, 
        getPoller()
    );
#endif

    // 遍历所有等待中的请求，超时者以 Err_timeout 回调后移除(先回调再 erase)
    for (auto it = _response_list.begin(); it != _response_list.end();) {
        auto &tuple = it->second;
        if (!tuple.expired()) {
            ++it;
            continue;
        }
        // over time
        WarnL << "transaction_id: " << it->first << ", method: " << tuple.method << " recv response over time";
        tuple.cb(SockException(Err_timeout, "recv response timeout"), "");
        it = _response_list.erase(it);
    }
}

}// namespace mediakit
