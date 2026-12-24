/*
 * Copyright (c) 2016-present The ZLMediaKit project authors. All Rights Reserved.
 *
 * This file is part of ZLMediaKit(https://github.com/ZLMediaKit/ZLMediaKit).
 *
 * Use of this source code is governed by MIT-like license that can be found in the
 * LICENSE file in the root of the source tree. All contributing project authors
 * may be found in the AUTHORS file in the root of the source tree.
 */


#ifndef ZLMEDIAKIT_WEBRTC_SIGNALING_PEER_H
#define ZLMEDIAKIT_WEBRTC_SIGNALING_PEER_H

/**
 * @file WebRtcSignalingPeer.h
 * @brief WebSocket P2P 信令客户端：zl 以"房间"身份注册到信令服务器，作为主叫或被叫交换 SDP 与 ICE candidate。
 *
 * 协议格式见 WebRtcSignalingMsg.h / webrtcSignal.txt，服务端实现见 WebRtcSignalingSession.h。
 * WebRtcSignalingPeer 有两种用法：
 *   1. 房间保持器(room keeper)：通过 HTTP API /index/api/addWebrtcRoomKeeper 创建，长期注册在某个
 *      信令服务器上，作为被叫等待其它客户端 call 进来，再由 WebRtcPluginManager 按 type(play/push)
 *      创建 WebRtcTransport 生成 answer。全局按 "host:port" 管理，见本文件末尾的 addWebrtcRoomKeeper 等函数。
 *   2. 主叫：WebRtcClient(拉流/推流代理)在 P2P 模式(signaling_protocols=1)下临时创建一个 Peer，
 *      注册一个随机房间后用 checkIn 呼叫目标房间，结束时 checkOut + unregist。
 *
 * 相关文件：WebRtcClient.h(主叫用法)、WebRtcTransport.h(transport 的 SDP/ICE 接口)、
 * Http/WebSocketClient.h(WebSocket 握手与收发封装)、server/WebApi.cpp(房间保持器 HTTP 接口)。
 */

#include <chrono>
#include "Poller/Timer.h"
#include "Network/Session.h"
#include "Http/WebSocketClient.h"
#include "webrtc/WebRtcSignalingMsg.h"
#include "webrtc/WebRtcTransport.h"

namespace mediakit {

/**
 * @brief 基于 WebSocket 的 P2P 信令客户端，一个对象对应一条到信令服务器的连接和一个已注册的房间。
 *
 * 生命周期：
 *   - 房间保持器：由 addWebrtcRoomKeeper 通过全局表 s_room_keepers 创建并持有，key 为 "host:port"；
 *     连接出错(onError)、注册被拒(onShutdown)或 delWebrtcRoomKeeper 时从全局表移除。
 *   - 主叫用途：由 WebRtcClient::doNegotiateWebsocket 创建并保存在 WebRtcClient::_peer 中，随 WebRtcClient 释放。
 *
 * 线程模型：继承自 TcpClient，所有网络回调都在构造时选定的 poller 线程中执行。对外接口
 * regist/unregist/checkIn/checkOut/candidate 内部会先 async 切换到该 poller 线程再操作成员；
 * _tours/_peer_guests/_response_list 应只在该线程访问(makeInfoJson 例外，见其说明)。
 *
 * 请求/应答机制：sendRequest 为每个 request 生成 32 字节随机 transaction_id，并把回调存入 _response_list；
 * 收到同 transaction_id 的 accept/reject 时由 responseFilter 取出回调；连接成功后启动 200ms 周期定时器，
 * 由 checkResponseExpired 对超时(默认 10 秒)未应答的请求回调 Err_timeout。
 *
 * 一次完整的 P2P 拉流呼叫(左侧为 WebRtcClient 主叫，右侧为另一台 zl 上的房间保持器被叫)：
 * @code
 *  WebRtcClient        Peer(主叫)                信令服务器               Peer(被叫/房间保持器)
 *     |-- connect/regist ->|-- request/register --->|                          |
 *     |                    |<- accept/register -----|  (ice_servers 存入 _ice_server)
 *     |-- checkIn(offer) ->|-- request/call ------->|-- request/call --------->| handleCallRequest
 *     |                    |   _tours[peer_room]=   |                          |  -> negotiateSdp(type)
 *     |                    |   (guest_id,transport) |                          |  -> processOffer: 生成 answer
 *     |                    |                        |<- accept/call(answer) ---|  _peer_guests[guest_id]
 *     |<- cb(ex, answer) --|<- accept/call ---------|                          |  -> gatheringCandidate
 *     |  setAnswerSdp      |                        |                          |
 *     |  gatheringCandidate|== indication/candidate ==== 双向透传 =============|
 *     |-- candidate() ---->|                        |                          | connectivityCheck
 *     |   ...... ICE 连通性检查 -> DTLS 握手 -> SRTP 媒体直连(不经过信令服务器) ......
 *     |-- checkOut ------->|-- indication/bye ----->|-- indication/bye ------->| safeShutdown(transport)
 *     |-- unregist ------->|-- request/unregister ->|                          |
 * @endcode
 */
class WebRtcSignalingPeer : public WebSocketClient<toolkit::TcpClient>  {
public:
    /**
     * @brief (class, method) 二元组的哈希函数，用作消息分发表的 Hash 参数。
     * @param key first 为 class 字段值，second 为 method 字段值
     * @return 先把两个字符串哈希值异或(method 的哈希左移 1 位)，但返回类型声明为 bool，
     *         最终哈希值只有 0/1 两种；查找结果仍正确，只是表项集中在两个桶里。
     */
    struct ClassMethodHash {
        bool operator()(std::pair<std::string /*class*/, std::string /*method*/> key) const {
            std::size_t h = 0;
            h ^= std::hash<std::string>()(key.first) << 0;
            h ^= std::hash<std::string>()(key.second) << 1;
            return h;
        }
    };
    /// 信令客户端强引用
    using Ptr = std::shared_ptr<WebRtcSignalingPeer>;
    /**
     * @brief 构造信令客户端，只拼接 URL，不发起连接(需调用 connect)。
     * @param host 信令服务器地址(ip 或域名)
     * @param port 信令服务器端口
     * @param ssl 是否使用 wss；当前仅影响 URL 前缀，wss 暂不支持(见实现中的 TODO)
     * @param room_id 要注册的房间 id；为空时由服务端自动分配(但本类不会回写服务端分配的值)
     * @param poller 运行所在的 poller，为空时由 TcpClient 从 EventPollerPool 中选取
     */
    WebRtcSignalingPeer(const std::string &host, uint16_t port, bool ssl, const std::string &room_id, const toolkit::EventPoller::Ptr &poller = nullptr);
    virtual ~WebRtcSignalingPeer();

    /**
     * @brief 连接信令服务器 ws(s)://host:port/signaling 并完成 WebSocket 握手(超时 3 秒，WebSocketClient 默认值)。
     * @note 结果通过 onConnect 回调(进而调用 setOnConnect 设置的回调)通知。
     */
    void connect();
    /**
     * @brief 发送 register 请求注册房间。
     * @param cb 结果回调：ex 为空表示成功；key 为本对象的 room_key("host:port")。
     *           服务端拒绝、应答格式非法或 10 秒超时都会以非空 ex 回调
     * @note 异步切换到 poller 线程执行；本对象已析构时请求不会发出，cb 也不会被调用。
     * @warning 应答超时检查定时器只在 WebSocket 连接成功后才启动，若在连接失败的情况下调用，
     *          请求发不出去且 cb 永远不会被回调。
     */
    void regist(const std::function<void(const toolkit::SockException &ex, const std::string &key)> &cb);
    /**
     * @brief 发送 unregister 请求注销房间。
     * @param cb 结果回调，ex 为空表示服务端已接受注销
     * @note 异步切换到 poller 线程执行；本对象已析构时 cb 不会被调用。注销后连接不会主动断开。
     */
    void unregist(const std::function<void(const toolkit::SockException &ex)> &cb);
    /**
     * @brief 作为主叫向目标房间发起 call 请求，携带本端 offer SDP。
     * @param peer_room_id 被叫房间 id
     * @param tuple 要拉取/推送的流(vhost/app/stream)，写入 call 消息
     * @param identifier 本端 WebRtcTransport 的 identifier(即本端 ICE ufrag)，用于之后关联 candidate
     * @param offer 本端 offer SDP
     * @param is_play true 表示拉流(type=play)，false 表示推流(type=push)
     * @param cb 结果回调：成功时 answer 为被叫返回的 answer SDP；失败(被拒、超时)时 ex 非空，并删除 _tours 记录
     * @param timeout_sec 期望的应答超时时间(秒)
     * @warning timeout_sec 目前未被使用，call 请求实际使用 sendRequest 的默认 10 秒超时。
     * @note 内部生成 guest_id = "<本端 room_id>_<16 位随机串>"；同一 peer_room_id 同时只能有一个呼叫(_tours 以其为 key)。
     */
    void checkIn(const std::string& peer_room_id, const MediaTuple &tuple, const std::string& identifier,
                 const std::string& offer, bool is_play, const std::function<void(const toolkit::SockException &ex, const std::string& answer)> &cb, float timeout_sec);
    /**
     * @brief 主叫挂断：向被叫房间发送 bye 并删除对应的 _tours 记录。
     * @param peer_room_id 被叫房间 id；不在 _tours 中时什么也不做
     */
    void checkOut(const std::string& peer_room_id);
    /**
     * @brief 把本端收集到的一个 ICE candidate 通过 indication/candidate 发给对端。
     * @param transport_identifier 产生该 candidate 的 transport identifier，用于确定发给哪个对端
     * @param candidate candidate 属性串
     * @param ice_ufrag 该 candidate 对应的 ICE ufrag
     * @param ice_pwd 该 candidate 对应的 ICE pwd
     * @note 异步切换到 poller 线程执行。
     */
    void candidate(const std::string& transport_identifier, const std::string& candidate, const std::string& ice_ufrag, const std::string& ice_pwd);

    /**
     * @brief (被叫侧) 用插件创建好的 transport 处理 offer：生成 answer 并回复 accept/call，然后开始收集 candidate。
     * @param allArgs 收到的 call request
     * @param transport WebRtcPluginManager::negotiateSdp 回调给出的 transport；插件失败时为 WebRtcException，
     *                  调用其接口会抛异常，此时改为回复 reject/call，reason 为异常描述
     * @note 未切换线程，在 negotiateSdp 回调所在线程执行。
     */
    void processOffer(SIGNALING_MSG_ARGS, WebRtcInterface &transport);
    /**
     * @brief (被叫侧) 记录 guest_id 与 transport 的对应关系并回复 accept/call。
     * @param guest_id 主叫的 guest_id
     * @param tuple 呼叫的流信息，原样写回应答
     * @param identifier 本端 transport identifier
     * @param sdp 本端 answer SDP
     * @param is_play 呼叫类型是否为 play
     * @param transaction_id 对应 call request 的事务 id
     */
    void answer(const std::string& guest_id, const MediaTuple &tuple, const std::string& identifier, const std::string& sdp, bool is_play, const std::string& transaction_id);

    /**
     * @brief 获取房间保持器的 key。
     * @return "host:port" 形式的字符串，也是全局表 s_room_keepers 的 key
     */
    const std::string& getRoomKey() const {
        return _room_key;
    }

    /**
     * @brief 获取本端注册的房间 id。
     * @return 构造时传入的 room_id
     */
    const std::string& getRoomId() const {
        return _room_id;
    }

    /**
     * @brief 获取注册成功时服务端下发的 STUN/TURN 服务器信息。
     * @return ICE server 信息；尚未注册成功时为空指针
     */
    const RTC::IceServerInfo::Ptr& getIceServer() const {
        return _ice_server;
    }

    //// TcpClient override////
    /**
     * @brief 设置 WebSocket 连接结果回调。
     * @param cb 回调，ex 为空表示 WebSocket 握手成功；传入空函数时替换为空操作
     */
    void setOnConnect(std::function<void(const toolkit::SockException &ex)> cb);
    /**
     * @brief WebSocket 握手完成(或失败)回调：先通知 setOnConnect 设置的回调，成功时再启动应答超时检查定时器。
     * @param ex 连接/握手结果
     */
    void onConnect(const toolkit::SockException &ex) override;
    /**
     * @brief 设置"本对象需要被移除"的回调(注册被服务端拒绝时触发)。
     * @param cb 回调；传入空函数时替换为空操作
     */
    void setOnShutdown(std::function<void(const toolkit::SockException &ex)> cb);
    /**
     * @brief 触发 setOnShutdown 设置的回调。
     * @param ex 原因
     * @note 不是 TcpClient 的虚函数，也不会关闭连接；目前只在 handleRegisterReject 中调用。
     */
    void onShutdown(const toolkit::SockException &ex);
    /**
     * @brief 收到一条完整的 WebSocket 文本消息：解析 JSON 并按 (class, method) 分发到 handleXxx。
     * @param buffer 一条完整信令消息
     * @warning 这里的 CHECK_ARGS 及各 handleXxx 中的 CHECK_ARGS 抛出的异常没有在本函数内捕获，
     *          会传到 TcpClient 的读回调中，导致信令连接被 shutdown。
     */
    void onRecv(const toolkit::Buffer::Ptr &) override;
    /**
     * @brief 连接断开：只把自己从房间保持器全局表中移除，不影响已经建立的 WebRTC 会话。
     * @param err 断开原因
     */
    void onError(const toolkit::SockException &err) override;

    /**
     * @brief 生成本对象的状态信息，供 /index/api/listWebrtcRoomKeepers 展示。
     * @return JSON：room_id、room_key、guests(作为被叫的 guest_id 与 transport_identifier)、
     *         tours(作为主叫的对端 room_id、guest_id、transport_identifier)
     * @warning 可能在 HTTP API 线程中调用，对 _peer_guests/_tours 的拷贝没有加锁保护。
     */
    Json::Value makeInfoJson();

protected:
    /**
     * @brief 扫描 _response_list，对超过 ttl 仍未收到应答的请求回调 Err_timeout("recv response timeout") 并移除。
     * @note 由 createResponseExpiredTimer 创建的定时器每 200ms 调用一次。
     */
    void checkResponseExpired();
    /**
     * @brief 创建 200ms 周期的应答超时检查定时器(运行在本对象 poller 上，对象析构后自动停止)。
     * @note 只在 WebSocket 连接成功时(onConnect 且 ex 为空)创建。
     */
    void createResponseExpiredTimer();

    /**
     * @brief 请求的应答回调。
     *
     * ex 为空表示收到 accept；非空表示 reject、应答内容非法或超时(Err_timeout)。
     * msg 的含义随请求不同：register/unregister 为 room_key，call 为对端 answer SDP，失败时通常为空串。
     */
    using ResponseTrigger = std::function<void(const toolkit::SockException &ex, std::string /*msg*/)>;
    /**
     * @brief 一个等待应答的 request 的上下文，存放在 _response_list 中(key 为 transaction_id)。
     */
    struct ResponseTuple {
        toolkit::Ticker ticker;   ///< 计时起点为对象创建(即请求发出)时刻
        uint32_t ttl_ms;          ///< 应答超时时间，单位 ms，由 sendRequest 的 seconds 参数换算
        std::string method;       ///< 请求的 method，用于校验应答的 method 是否一致
        ResponseTrigger cb;       ///< 收到应答或超时时的回调，只会被调用一次

        /**
         * @brief 判断是否已超时。
         * @return 自请求发出起经过的时间大于 ttl_ms 时返回 true
         */
        bool expired() {
            return ticker.elapsedTime() > ttl_ms;
        }
    };

    /**
     * @brief 把收到的 accept/reject 与 _response_list 中等待的请求按 transaction_id 配对。
     * @param allArgs 收到的应答消息
     * @param trigger [out] 配对成功时被赋值为该请求的回调(同时从 _response_list 中移除)
     * @return 配对成功返回 true；消息不是 accept/reject、找不到对应事务，或 method 与请求不一致时返回 false
     */
    bool responseFilter(SIGNALING_MSG_ARGS, ResponseTrigger& trigger);

    /**
     * @brief 发送 request/register，room_id 为构造时指定的房间。
     * @param trigger 应答回调
     */
    void sendRegisterRequest(ResponseTrigger trigger);
    /**
     * @brief 处理 accept/register：解析 ice_servers 并保存为 _ice_server，然后回调成功。
     * @param allArgs 应答消息；ice_servers 不是数组或为空时以失败回调
     */
    void handleRegisterAccept(SIGNALING_MSG_ARGS);

    /**
     * @brief 处理 reject/register：以失败回调，并触发 onShutdown(房间保持器据此把自己移出全局表)。
     * @param allArgs 应答消息，reason 字段写入错误描述
     */
    void handleRegisterReject(SIGNALING_MSG_ARGS);
    /**
     * @brief 发送 request/unregister。
     * @param trigger 应答回调
     */
    void sendUnregisterRequest(ResponseTrigger trigger);
    /**
     * @brief 处理 accept/unregister：回调成功。
     * @param allArgs 应答消息
     */
    void handleUnregisterAccept(SIGNALING_MSG_ARGS);
    /**
     * @brief 处理 reject/unregister：以失败回调。
     * @param allArgs 应答消息，reason 字段写入错误描述
     */
    void handleUnregisterReject(SIGNALING_MSG_ARGS);

    /**
     * @brief (主叫侧) 发送 request/call。
     * @param peer_room_id 被叫房间 id，写入 room_id 字段
     * @param guest_id 本端为本次呼叫生成的 guest_id
     * @param tuple 流信息，写入 vhost/app/stream
     * @param sdp 本端 offer SDP
     * @param is_play true 时 type=play，否则 type=push
     * @param trigger 应答回调，超时时间固定为 sendRequest 默认的 10 秒
     */
    void sendCallRequest(const std::string& peer_room_id, const std::string& guest_id, const MediaTuple &tuple, const std::string& sdp, bool is_play, ResponseTrigger trigger);
    /**
     * @brief (被叫侧) 发送 accept/call。
     * @param peer_guest_id 主叫的 guest_id
     * @param tuple 流信息
     * @param sdp 本端 answer SDP
     * @param is_play 呼叫类型是否为 play
     * @param transaction_id 对应 call request 的事务 id
     */
    void sendCallAccept(const std::string& peer_guest_id, const MediaTuple &tuple, const std::string& sdp, bool is_play, const std::string& transaction_id);
    /**
     * @brief (被叫侧) 处理 request/call：校验目标房间是本房间后，交给 WebRtcPluginManager 按 type 创建 transport，
     *        创建结果在回调中交给 processOffer。
     * @param allArgs call 请求，必须包含 guest_id、room_id、vhost、app、stream、type
     * @note room_id 不是本房间时只打印告警，不回复。
     */
    void handleCallRequest(SIGNALING_MSG_ARGS);
    /**
     * @brief (主叫侧) 处理 accept/call：校验 room_id/guest_id 与 _tours 记录一致后，把 answer SDP 回调给 checkIn 的调用方。
     * @param allArgs 应答消息
     */
    void handleCallAccept(SIGNALING_MSG_ARGS);
    /**
     * @brief (主叫侧) 处理 reject/call：校验后删除 _tours 记录并以失败回调。
     * @param allArgs 应答消息，reason 字段写入错误描述
     */
    void handleCallReject(SIGNALING_MSG_ARGS);

    /**
     * @brief 发送 indication/candidate，根据 transport_identifier 判断本端角色并填充 room_id/guest_id/sender。
     * @param transport_identifier 产生 candidate 的 transport identifier；在 _peer_guests 与 _tours 中都找不到时不发送
     * @param candidate candidate 属性串
     * @param ice_ufrag 对应的 ICE ufrag
     * @param ice_pwd 对应的 ICE pwd
     */
    void sendCandidateIndication(const std::string& transport_identifier, const std::string& candidate, const std::string& ice_ufrag, const std::string& ice_pwd);
    /**
     * @brief 处理对端发来的 indication/candidate：找到对应的本端 transport，并对该远端 candidate 发起 ICE 连通性检查。
     * @param allArgs 必须包含 guest_id、room_id、candidate、ufrag、pwd
     */
    void handleCandidateIndication(SIGNALING_MSG_ARGS);

    /**
     * @brief (主叫侧) 发送 indication/bye。
     * @param peer_room_id 被叫房间 id
     * @param guest_id 本端为该呼叫生成的 guest_id
     */
    void sendByeIndication(const std::string& peer_room_id, const std::string &guest_id);
    /**
     * @brief (被叫侧) 处理 indication/bye：删除 _peer_guests 记录，并安全关闭对应的 transport。
     * @param allArgs 必须包含 guest_id、room_id
     * @note 只处理 room_id 等于本房间(本端为被叫)的 bye；本端作为主叫时收到的 bye 会被忽略。
     */
    void handleByeIndication(SIGNALING_MSG_ARGS);

    /**
     * @brief 预留的通用 accept 应答接口。
     * @param method 应答的 method
     * @param transaction_id 对应请求的事务 id
     * @param room_id 房间 id
     * @param guest_id guest_id
     * @param reason 原因
     * @note 尚未实现(TODO)，函数体为空。
     */
    void sendAcceptResponse(const std::string& method, const std::string& transaction_id, const std::string& room_id, const std::string& guest_id, const std::string& reason);
    /**
     * @brief 发送 reject 应答。
     * @param body 已填好业务字段的应答体，函数内补充 class=reject、reason、transaction_id
     * @param transaction_id 对应请求的事务 id
     * @param reason 拒绝原因
     */
    void sendRefusesResponse(Json::Value &body, const std::string& transaction_id, const std::string& reason);

    /**
     * @brief 发送 indication 消息(不需要应答)，自动生成 32 字节随机 transaction_id。
     * @param body 消息体
     */
    void sendIndication(Json::Value &body);
    /**
     * @brief 发送 request 消息：生成 32 字节随机 transaction_id，并登记到 _response_list 等待应答。
     * @param body 消息体，必须已包含 method
     * @param trigger 应答回调
     * @param seconds 应答超时时间，单位秒，默认 10
     */
    void sendRequest(Json::Value& body, ResponseTrigger trigger, float seconds = 10);
    /**
     * @brief 发送应答消息(accept/reject)，使用请求的 transaction_id。
     * @param body 消息体
     * @param transaction_id 对应请求的事务 id
     */
    void sendResponse(Json::Value &body, const std::string& transaction_id);
    /**
     * @brief 把 JSON 序列化后发送；WebSocketClient 会拦截 send 并封装为 WebSocket 文本帧。
     * @param body 消息体
     */
    void sendPacket(Json::Value& body);

private:
    /// 应答超时检查定时器(200ms 周期)，WebSocket 连接成功后创建
    toolkit::Timer::Ptr _expire_timer;
    /// 信令服务器地址，形如 "ws://host:port/signaling"(ssl 时为 wss://，但 wss 暂不支持)
    std::string _ws_url;
    /// 房间保持器 key，"host:port"，即 s_room_keepers 的 key
    std::string _room_key;
    /// 本端注册的房间 id
    std::string _room_id;
    /// 本端作为被叫时：主叫 guest_id -> 为其创建的本端 transport identifier
    std::unordered_map<std::string /*peer_guest_id*/, std::string /*transport_identifier*/> _peer_guests; //作为被叫
    /// 本端作为主叫时：被叫房间 id -> (本端 guest_id, 本端 transport identifier)；同一被叫房间只能有一个呼叫
    std::unordered_map<std::string /*peer_room_id*/, std::pair<std::string /*guest_id*/, std::string /*transport_identifier*/>> _tours;  //作为主叫
    /// 注册成功时服务端下发的 STUN/TURN 服务器信息(只取 ice_servers 数组的最后一个元素)，用于 transport 收集 candidate
    RTC::IceServerInfo::Ptr _ice_server;
    /// 等待应答的请求表：transaction_id -> 请求上下文
    std::unordered_map<std::string /*transcation ID*/, ResponseTuple> _response_list;

    /// WebSocket 连接结果回调，见 setOnConnect
    std::function<void(const toolkit::SockException &ex)> _on_connect;
    /// 需要移除本对象时的回调，见 setOnShutdown
    std::function<void(const toolkit::SockException &ex)> _on_shutdown;
    /// 预留的 offer 应答超时定时器，目前未使用(相关代码在 checkResponseExpired 的 #if 0 中)
    toolkit::Timer::Ptr _offer_timeout_timer = nullptr;
};

/**
 * @brief 创建一个房间保持器：连接 host:port 上的信令服务器，并以 room_id 注册房间，之后作为被叫接受呼叫。
 * @param host 信令服务器地址
 * @param port 信令服务器端口
 * @param room_id 要注册的房间 id
 * @param ssl 是否使用 wss(暂不支持)
 * @param cb 结果回调，key 为 "host:port"，可用于 delWebrtcRoomKeeper
 * @note 同一 host:port 只允许一个房间保持器；已存在时直接以成功回调(不论之前的注册是否成功)。
 */
void addWebrtcRoomKeeper(const std::string &host, uint16_t port, const std::string& room_id, bool ssl,
                         const std::function<void(const toolkit::SockException &ex, const std::string &key)> &cb);
/**
 * @brief 删除房间保持器：发送 unregister，并立即从全局表中移除。
 * @param key addWebrtcRoomKeeper 返回的 "host:port"
 * @param cb 结果回调；key 不存在时立即以 "room_key not exist" 失败回调，否则在收到 unregister 应答时回调
 */
void delWebrtcRoomKeeper(const std::string &key, const std::function<void(const toolkit::SockException &ex)> &cb);
/**
 * @brief 遍历所有房间保持器。
 * @param cb 回调，key 为 "host:port"；在持有全局表锁的情况下同步调用
 */
void listWebrtcRoomKeepers(const std::function<void(const std::string& key, const WebRtcSignalingPeer::Ptr& p)> &cb);
/**
 * @brief 把房间保持器转换为 JSON 描述，等价于 p->makeInfoJson()。
 * @param p 房间保持器，不能为空
 * @return 状态 JSON
 */
Json::Value ToJson(const WebRtcSignalingPeer::Ptr& p);
/**
 * @brief 按信令服务器地址查找房间保持器。
 * @param host 信令服务器地址
 * @param port 信令服务器端口
 * @return 对应的 WebRtcSignalingPeer；不存在时返回 nullptr
 */
WebRtcSignalingPeer::Ptr getWebrtcRoomKeeper(const std::string &host, uint16_t port);

} // namespace mediakit

#endif // ZLMEDIAKIT_WEBRTC_SIGNALING_PEER_H
