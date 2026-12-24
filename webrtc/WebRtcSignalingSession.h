/*
 * Copyright (c) 2016-present The ZLMediaKit project authors. All Rights Reserved.
 *
 * This file is part of ZLMediaKit(https://github.com/ZLMediaKit/ZLMediaKit).
 *
 * Use of this source code is governed by MIT-like license that can be found in the
 * LICENSE file in the root of the source tree. All contributing project authors
 * may be found in the AUTHORS file in the root of the source tree.
 */

#ifndef ZLMEDIAKIT_WEBRTC_SIGNALING_SESSION_H
#define ZLMEDIAKIT_WEBRTC_SIGNALING_SESSION_H

/**
 * @file WebRtcSignalingSession.h
 * @brief WebSocket P2P 信令服务端会话：房间注册/注销，以及在主叫、被叫之间转发 call、candidate、bye。
 *
 * zl 内置了一个简单的 P2P 信令服务器(配置项 rtc.signalingPort / rtc.signalingSslPort，
 * 在 server/main.cpp 中用 WebRtcWebcosktSignalingSession / WebRtcWebcosktSignalSslSession 启动)。
 * 客户端(浏览器、其它 zl 的 WebRtcSignalingPeer 等)通过 WebSocket 连上来后，
 * 每条连接对应一个 WebRtcSignalingSession 对象，消息格式见 WebRtcSignalingMsg.h 与 webrtcSignal.txt。
 *
 * 信令服务器本身不参与媒体协商，只做：
 *   1. register/unregister：维护全局房间表(room_id -> 会话)，注册成功时下发本机 STUN/TURN 服务器地址；
 *   2. call request/accept/reject：按 room_id 找到被叫会话并透传，按 guest_id 找回主叫会话并透传应答；
 *   3. candidate/bye indication：同样按 room_id/guest_id 路由后透传；
 *   4. 会话断开或注销时，主动给所有关联的对端发送 bye。
 *
 * 相关文件：WebRtcSignalingMsg.h(字段常量)、WebRtcSignalingPeer.h(信令客户端侧)、
 * Http/WebSocketSession.h(WebSocket 握手与分帧)、server/WebApi.cpp(listWebrtcRooms 接口)。
 */

#include "Network/Session.h"
#include "Http/WebSocketSession.h"
#include "webrtc/WebRtcSignalingMsg.h"

namespace mediakit {

// webrtc 信令, 基于websocket实现
/**
 * @brief 信令服务端的单条 WebSocket 会话，代表一个已连接的信令客户端(一个"房间")。
 *
 * 生命周期：
 *   - 由 WebSocketSession 模板在 WebSocket 握手成功后创建，并被其成员 _session 持有；
 *     onRecv 收到的是已经解帧的完整 WebSocket 文本负载(一条 JSON 消息)。
 *   - register 成功后，本对象的强引用还会存放在全局房间表 s_rooms(room_id -> 会话)中，
 *     直到 unregister 或连接出错(onError)时移除。
 *
 * 线程模型：每个会话的回调都在自己所属的 poller 线程中执行；成员 _tours/_guests
 * 只应在本会话 poller 线程中读写。跨会话转发(forwardXxx)通过目标会话的
 * getPoller()->async() 切换到目标线程后再修改目标会话的状态并发送数据。
 * 全局房间表 s_rooms 使用 ServiceController 内部的递归锁保护。
 *
 * 一次完整的 P2P 呼叫流程(A 为主叫，B 为被叫，g 为 A 为本次呼叫生成的 guest_id)：
 * @code
 *  Peer A(room ra)      SessionA(服务端)              SessionB(服务端)        Peer B(room rb)
 *     |-- request/register(ra) ->|                          |                       |
 *     |<- accept/register -------| s_rooms[ra]=A            |                       |
 *     |   (携带 ice_servers)     |                          |<- request/register ---|
 *     |                          |                          |-- accept/register --->|
 *     |-- request/call --------->| _tours[g]=rb             |                       |
 *     |   (room_id=rb,guest_id=g,|-- forwardCallRequest --->| _guests[g]=A          |
 *     |    type,sdp=offer)       |                          |-- request/call ------>|
 *     |                          |                          |<- accept/call --------|
 *     |                          |<-- forwardCallAccept ----|   (sdp=answer)        |
 *     |<- accept/call -----------|                          |                       |
 *     |== indication/candidate ==|===== forwardPacket ======|== 双向透传 ===========|
 *     |-- indication/bye ------->| _tours.erase(g)          |                       |
 *     |   (room_id=rb,guest_id=g)|-- forwardBye ----------->| _guests.erase(g)      |
 *     |                          |                          |-- indication/bye ---->|
 * @endcode
 * 路由规则：消息里的 room_id 等于本会话的 room_id 时，本会话是被叫方，用 guest_id 在
 * _guests 中找主叫会话；否则本会话是主叫方，用 room_id 在全局房间表中找被叫会话。
 */
class WebRtcSignalingSession : public toolkit::Session {
public:
    /**
     * @brief (class, method) 二元组的哈希函数，用作消息分发表 unordered_map 的 Hash 参数。
     * @param key first 为 class 字段值，second 为 method 字段值
     * @return 先把两个字符串哈希值异或(method 的哈希左移 1 位以区分顺序)，
     *         但返回类型声明为 bool，最终哈希值只有 0/1 两种；查找结果仍正确(由 operator== 比较)，
     *         只是所有表项集中在两个桶里，好在分发表只有十项以内。
     */
    struct ClassMethodHash {
        bool operator()(std::pair<std::string /*class*/, std::string /*method*/> key) const {
            std::size_t h = 0;
            h ^= std::hash<std::string>()(key.first) << 0;
            h ^= std::hash<std::string>()(key.second) << 1;
            return h;
        }
    };

    /// 会话强引用，全局房间表 s_rooms 中保存的就是该类型
    using Ptr = std::shared_ptr<WebRtcSignalingSession>;
    /// 会话弱引用，用于跨会话互相引用(_guests)和异步回调，避免循环引用延长对端会话寿命
    using WeakPtr = std::weak_ptr<WebRtcSignalingSession>;

    /**
     * @brief 构造信令会话，由 WebSocketSession 在 WebSocket 握手成功后调用。
     * @param sock 底层 TCP/TLS socket
     */
    WebRtcSignalingSession(const toolkit::Socket::Ptr &sock);
    virtual ~WebRtcSignalingSession();

    /**
     * @brief 生成本会话的状态信息，供 /index/api/listWebrtcRooms 接口展示。
     * @return JSON 对象：room_id，tours 数组(本端作为主叫的 guest_id 与对端 room_id)，
     *         guests 数组(作为被叫时连进来的主叫 guest_id)
     * @warning 该函数可能在 HTTP API 线程中被调用，而 _tours/_guests 只在本会话 poller 线程中修改，
     *          这里的拷贝没有加锁保护。
     */
    Json::Value makeInfoJson();

    /**
     * @brief 获取本会话注册的房间 id。
     * @return 房间 id；尚未 register 时为空串
     */
    std::string getRoomId() { return _room_id; };

    //// Session override////
    /**
     * @brief 收到一条完整的 WebSocket 文本消息，解析 JSON 并按 (class, method) 分发到 handleXxx。
     * @param buffer 一条完整信令消息(JSON 文本)
     * @note 处理函数抛出的异常(如 CHECK_ARGS 缺参数)在这里被捕获并打印告警，不会断开连接。
     */
    void onRecv(const toolkit::Buffer::Ptr &) override;
    /**
     * @brief 连接断开或出错：通知所有关联对端 bye，并从全局房间表中移除本房间。
     * @param err 断开原因
     */
    void onError(const toolkit::SockException &err) override;
    /**
     * @brief 定时管理回调，此处为空实现；心跳保活由 WebSocket 层的 PING/PONG 负责。
     */
    void onManager() override;

protected:
    /**
     * @brief 处理 request/register：注册房间并回复 accept(带 ice_servers) 或 reject。
     * @param allArgs 消息参数；room_id 为空时由服务端自动分配，已被占用时回复 reject("room id conflict")
     */
    void handleRegisterRequest(SIGNALING_MSG_ARGS);
    /**
     * @brief 处理 request/unregister：校验 room_id 后回复 accept，向所有关联对端发 bye，并移出房间表。
     * @param allArgs 消息参数，必须包含 room_id 且与本会话注册的一致
     */
    void handleUnregisterRequest(SIGNALING_MSG_ARGS);
    /**
     * @brief 处理主叫发来的 request/call：记录呼叫关系后转发给被叫房间的会话。
     * @param allArgs 必须包含 transaction_id、guest_id、room_id(被叫房间)、vhost、app、stream、type、sdp
     * @note 本端未注册或被叫房间不存在时直接回复 reject，被叫不会收到消息。
     */
    void handleCallRequest(SIGNALING_MSG_ARGS);
    /**
     * @brief 处理被叫发来的 accept/call(以及 reject/call，见下面的宏)：按 guest_id 找回主叫会话并原样转发。
     * @param allArgs 必须包含 guest_id、room_id、vhost、app、stream
     */
    void handleCallAccept(SIGNALING_MSG_ARGS);
    /**
     * reject/call 与 accept/call 的处理完全相同(都是按 guest_id 原样转发给主叫)，
     * 因此用宏把 handleCallReject 映射为 handleCallAccept。
     * @warning 该宏没有 #undef，会影响之后所有包含本头文件的翻译单元中名为 handleCallReject 的标识符
     *          (例如 WebRtcSignalingPeer::handleCallReject，若在本头文件之后才声明/使用就会被替换)。
     */
    #define handleCallReject handleCallAccept
    /**
     * @brief 处理 indication/bye：解除呼叫关系并把 bye 转发给对端会话。
     * @param allArgs 必须包含 guest_id、room_id；room_id 为本房间时本端是被叫，否则本端是主叫
     */
    void handleByeIndication(SIGNALING_MSG_ARGS);
    /**
     * @brief 处理 indication/candidate：校验已注册后交给 handleOtherMsg 路由转发。
     * @param allArgs 必须包含 transaction_id、guest_id、room_id、candidate、ufrag、pwd
     */
    void handleCandidateIndication(SIGNALING_MSG_ARGS);
    /**
     * @brief 通用的 indication 路由转发(当前只用于 candidate)：不修改呼叫关系，只透传消息。
     * @param allArgs 原始消息；room_id 为本房间时按 guest_id 转给主叫，否则按 room_id 转给被叫
     */
    void handleOtherMsg(SIGNALING_MSG_ARGS);

    /**
     * @brief 向本会话关联的所有对端会话发送 bye(reason 为 "peer unregister")。
     *
     * 本端作为被叫时，对 _guests 中每个主叫发送 room_id=本房间、guest_id=该主叫 的 bye；
     * 本端作为主叫时，对 _tours 中每个被叫房间发送 room_id=被叫房间、guest_id=本端 guest_id 的 bye。
     * 每条 bye 都生成新的 32 字节随机 transaction_id。本函数不清空自身的 _tours/_guests。
     */
    void notifyByeIndication();
    /**
     * @brief (在被叫会话上调用) 记录主叫会话并把 call 请求发给被叫客户端。
     * @param sender 主叫会话的弱引用，存入 _guests[guest_id]，用于之后回传 accept/candidate/bye
     * @param allArgs 原始 call 请求，原样转发
     * @note 可能在主叫会话的线程中被调用，内部会切换到本会话 poller 线程执行。
     */
    void forwardCallRequest(WebRtcSignalingSession::WeakPtr sender, SIGNALING_MSG_ARGS);
    /**
     * @brief (在主叫会话上调用) 把被叫的 call 应答原样发给主叫客户端。
     * @param allArgs 被叫发来的 accept/call 或 reject/call 消息
     * @note 内部切换到本会话 poller 线程执行。
     */
    void forwardCallAccept(SIGNALING_MSG_ARGS);
    /**
     * @brief 把 bye 转发给本会话客户端，同时清理本会话中对应的呼叫关系。
     * @param allArgs 收到的 bye 消息；room_id 等于本房间则从 _guests 删除 guest_id，否则从 _tours 删除
     * @note 内部切换到本会话 poller 线程执行。
     */
    void forwardBye(SIGNALING_MSG_ARGS);
    /**
     * @brief forwardBye 的 Json::Value 版本，供 notifyByeIndication 发送服务端主动构造的 bye。
     * @param allArgs 已构造好的 bye 消息(按值传入，异步 lambda 持有副本)
     */
    void forwardBye(Json::Value allArgs);
    /**
     * @brief 把消息原样发给本会话客户端，不修改任何呼叫关系(用于 candidate 透传)。
     * @param allArgs 待转发的原始消息
     * @note 内部切换到本会话 poller 线程执行。
     */
    void forwardPacket(SIGNALING_MSG_ARGS);

    /**
     * @brief 回复 accept/register，并在消息体中附上本机 STUN/TURN 服务器信息(ice_servers)。
     * @param body 已填好 method、room_id 的应答消息体，函数内补充 class、ice_servers
     * @param transaction_id 对应 register 请求的事务 id
     */
    void sendRegisterAccept(Json::Value& body, const std::string& transaction_id);
    /**
     * @brief 回复 accept 类应答。
     * @param body 应答消息体，函数内设置 class=accept
     * @param transaction_id 对应请求的事务 id
     */
    void sendAcceptResponse(Json::Value &body, const std::string& transaction_id);
    /**
     * @brief 回复 reject 类应答。
     * @param body 应答消息体，函数内设置 class=reject 和 reason
     * @param transaction_id 对应请求的事务 id
     * @param reason 拒绝原因，写入 reason 字段
     */
    void sendRejectResponse(Json::Value &body, const std::string& transaction_id, const std::string& reason);

    /**
     * @brief 写入 transaction_id 后发送应答。
     * @param body 应答消息体
     * @param transaction_id 对应请求的事务 id
     */
    void sendResponse(Json::Value &body, const std::string& transaction_id);
    /**
     * @brief 把 JSON 序列化后通过 WebSocket 发送(WebSocketSession 会拦截 send 并封装成文本帧)。
     * @param body 待发送的消息
     */
    void sendPacket(const Json::Value &body);

private:
    /// 本会话注册的房间 id，空串表示尚未注册；register 成功后作为全局房间表 s_rooms 的 key
    std::string _room_id; //
    /// 本端作为主叫时的呼叫表：key 为本端为该次呼叫生成的 guest_id，value 为被叫房间 id
    std::unordered_map<std::string /*guest id*/, std::string /*peer_room_id*/> _tours;  //作为主叫
    /// 本端作为被叫时的来访表：key 为主叫的 guest_id，value 为主叫会话的弱引用(用于回传应答/candidate/bye)
    std::unordered_map<std::string /*peer_guest_id*/, WebRtcSignalingSession::WeakPtr /*session*/> _guests; //作为被叫
};

/// 明文 ws 信令服务会话类型：先作为 HttpSession 完成 WebSocket 握手，再把文本帧交给 WebRtcSignalingSession(用于 rtc.signalingPort)
using WebRtcWebcosktSignalingSession = WebSocketSession<WebRtcSignalingSession, HttpSession>;
/// TLS(wss) 信令服务会话类型，用于 rtc.signalingSslPort
using WebRtcWebcosktSignalSslSession = WebSocketSession<WebRtcSignalingSession, HttpsSession>;

/**
 * @brief 遍历全局房间表中所有已注册的信令会话。
 * @param cb 回调，key 为 room_id，p 为对应会话；在持有房间表锁的情况下同步调用
 */
void listWebrtcRooms(const std::function<void(const std::string& key, const WebRtcSignalingSession::Ptr& p)> &cb);
/**
 * @brief 把信令会话转换为 JSON 描述，等价于 p->makeInfoJson()。
 * @param p 信令会话，不能为空
 * @return 会话状态 JSON
 */
Json::Value ToJson(const WebRtcSignalingSession::Ptr& p);
/**
 * @brief 按 room_id 查找已注册的信令会话(服务端侧)。
 * @param room_id 房间 id
 * @return 对应会话；未注册时返回 nullptr
 * @note 与 WebRtcSignalingPeer.h 中按 host/port 查找客户端侧房间保持器的同名函数是重载关系，含义不同。
 */
WebRtcSignalingSession::Ptr getWebrtcRoomKeeper(const std::string &room_id);
}// namespace mediakit

#endif //ZLMEDIAKIT_WEBRTC_SIGNALING_SESSION_H
