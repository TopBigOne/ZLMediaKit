/*
 * Copyright (c) 2016-present The ZLMediaKit project authors. All Rights Reserved.
 *
 * This file is part of ZLMediaKit(https://github.com/ZLMediaKit/ZLMediaKit).
 *
 * Use of this source code is governed by MIT-like license that can be found in the
 * LICENSE file in the root of the source tree. All contributing project authors
 * may be found in the AUTHORS file in the root of the source tree.
 */


#ifndef ZLMEDIAKIT_WEBRTC_SIGNALING_MSG_H
#define ZLMEDIAKIT_WEBRTC_SIGNALING_MSG_H

/**
 * @file WebRtcSignalingMsg.h
 * @brief zl 自定义 WebSocket P2P 信令协议的消息字段名与取值常量。
 *
 * zl 的 P2P 模式使用一套基于 WebSocket 文本帧、消息体为 JSON 的自定义信令协议
 * (格式说明见同目录 webrtcSignal.txt 与 USAGE.md)。每条消息都有：
 *   - "class"          : 消息类别，request / accept / reject / indication
 *   - "method"         : 消息方法，register / unregister / call / candidate / bye
 *   - "transaction_id" : 事务 id，request 与其应答(accept/reject)用同一个 id 配对
 * 其余字段随 method 不同而不同(room_id、guest_id、sdp、candidate 等)。
 *
 * 本文件只声明常量，定义在 WebRtcSignalingMsg.cpp。使用方：
 *   - WebRtcSignalingSession(.h/.cpp)：信令服务端，负责房间注册与消息转发；
 *   - WebRtcSignalingPeer(.h/.cpp)   ：信令客户端，zl 以"房间"身份注册到信令服务器，
 *                                      作为主叫或被叫与对端交换 SDP、ICE candidate。
 */

#include "server/WebApi.h"

namespace mediakit {
namespace Rtc {

/**
 * @brief 信令消息处理函数统一的形参列表。
 *
 * 收到的 JSON 消息体被包装成 HttpAllArgs<Json::Value>(Parser 为空)，
 * 这样可以直接复用 WebApi 中的 CHECK_ARGS 宏(缺参数时抛 InvalidArgsException)
 * 以及 allArgs[key] 取值(返回 toolkit::variant，字段不存在时为空串)。
 */
#define SIGNALING_MSG_ARGS const HttpAllArgs<Json::Value>& allArgs

// WebRTC 信令消息键名和值常量声明
/// 字段名 "class"：消息类别，取值为下面的 CLASS_VALUE_*
extern const char* const CLASS_KEY;
/// "request"：请求，需要对端用同一 transaction_id 回复 accept 或 reject
extern const char* const CLASS_VALUE_REQUEST;
extern const char* const CLASS_VALUE_INDICATION;        // 指示类型,不需要应答
extern const char* const CLASS_VALUE_ACCEPT;            // 作为CLASS_VALUE_REQUEST的应答
extern const char* const CLASS_VALUE_REJECT;            // 作为CLASS_VALUE_REQUEST的应答
/// 字段名 "method"：消息方法，取值为下面的 METHOD_VALUE_*
extern const char* const METHOD_KEY;
extern const char* const METHOD_VALUE_REGISTER;         // 注册
extern const char* const METHOD_VALUE_UNREGISTER;       // 注销
extern const char* const METHOD_VALUE_CALL;             // 呼叫(取流或推流)

extern const char* const METHOD_VALUE_BYE;              //  挂断
/// "candidate"：indication 类消息，在主叫与被叫之间透传本端收集到的 ICE candidate
extern const char* const METHOD_VALUE_CANDIDATE;
extern const char* const TRANSACTION_ID_KEY;            // 消息id,每条消息拥有一个唯一的id
/// 字段名 "room_id"：房间 id。register 时为本端要注册的房间；call/candidate/bye 时为被叫方的房间 id
extern const char* const ROOM_ID_KEY;
extern const char* const GUEST_ID_KEY;                 // 每个独立的会话，会拥有一个唯一的guest_id
/// 字段名 "sender"：发送者标识(主叫填自己的 guest_id，被叫填自己的 room_id)，服务端只透传不校验
extern const char* const SENDER_KEY;
/// 字段名 "type"：call 消息的业务类型，取值 TYPE_VALUE_PLAY / TYPE_VALUE_PUSH，
/// 被叫方用它作为 WebRtcPluginManager 的插件类型("play"/"push")来创建 transport
extern const char* const TYPE_KEY;
extern const char* const TYPE_VALUE_PLAY;              // 拉流
extern const char* const TYPE_VALUE_PUSH;              // 推流
/// 字段名 "reason"：reject 应答或 bye 指示中的原因描述(可读字符串)
extern const char* const REASON_KEY;
/// 字段名 "vhost"：call 消息中目标流的虚拟主机
extern const char* const CALL_VHOST_KEY;
/// 字段名 "app"：call 消息中目标流的应用名
extern const char* const CALL_APP_KEY;
/// 字段名 "stream"：call 消息中目标流的流 id
extern const char* const CALL_STREAM_KEY;
/// 字段名 "sdp"：call request 中携带主叫的 offer SDP，call accept 中携带被叫的 answer SDP
extern const char* const SDP_KEY;

/// 字段名 "ice_servers"：register accept 中服务端下发的 STUN/TURN 服务器数组，元素含 url/ufrag/pwd
extern const char* const ICE_SERVERS_KEY;
/// 字段名 "candidate"：candidate 指示中的 candidate 属性串(SDP a=candidate 冒号之后的部分)
extern const char* const CANDIDATE_KEY;
/// 字段名 "url"：ice_servers 元素中的服务器地址，如 "turn:host:port?transport=udp" 或 "stun:..."
extern const char* const URL_KEY;
/// 字段名 "ufrag"：ice_servers 元素中为 STUN/TURN 认证用户名；candidate 指示中为该 candidate 所属的 ICE ufrag
extern const char* const UFRAG_KEY;
/// 字段名 "pwd"：ice_servers 元素中为 STUN/TURN 认证密码；candidate 指示中为对应的 ICE pwd
extern const char* const PWD_KEY;

} // namespace Rtc
} // namespace mediakit
//

#endif //ZLMEDIAKIT_WEBRTC_SIGNALING_PEER_H
