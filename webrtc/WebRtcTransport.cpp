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
 * @file WebRtcTransport.cpp
 * @brief WebRtcTransport / WebRtcTransportImp / WebRtcTransportManager / WebRtcPluginManager 的实现，
 *        以及 [rtc] 配置项默认值、ICE candidate 辅助函数、接收流处理器 RtpChannel 和内置 push/play/talk/echo 插件。
 *        类型与接口说明见 WebRtcTransport.h。
 */

#include <iostream>
#include <functional>
#include <algorithm>
#include <cctype>
#include <srtp2/srtp.h>
#include "Util/base64.h"
#include "Network/sockutil.h"
#include "Common/config.h"
#include "Nack.h"
#include "RtpExt.h"
#include "Rtcp/Rtcp.h"
#include "Rtcp/RtcpFCI.h"
#include "Rtcp/RtcpContext.h"
#include "Rtsp/Rtsp.h"
#include "Rtsp/RtpReceiver.h"
#include "WebRtcTransport.h"

#include "WebRtcEchoTest.h"
#include "WebRtcPlayer.h"
#include "WebRtcPusher.h"
#include "WebRtcTalk.h"
#include "Rtsp/RtspMediaSourceImp.h"

/// 本端发送 SSRC 的基准偏移：ssrc = TrackType + RTP_SSRC_OFFSET + mline_index * 4（视频起始为 1、音频为 2），见 onCheckAnswer
#define RTP_SSRC_OFFSET 1
/// rtx SSRC 相对媒体 SSRC 的偏移：rtx_ssrc = ssrc + 2，与上面的步长 4 配合保证多 m-line 下 SSRC 互不冲突
#define RTX_SSRC_OFFSET 2
/// answer 中 a=ssrc:<ssrc> cname 的取值（RFC 5576）
#define RTP_CNAME "zlmediakit-cname"
/// a=ssrc label 前缀，实际值为 "zlmediakit-track-<mid>"
#define RTP_LABEL "zlmediakit-track"
/// a=ssrc mslabel（MediaStream id），msid 由 "mslabel label" 拼成
#define RTP_MSLABEL "zlmediakit-stream"

using namespace std;

using namespace toolkit;
namespace mediakit {

// RTC配置项目  [AUTO-TRANSLATED:19940011]
// RTC configuration project
namespace Rtc {
/// [rtc] 配置段键名前缀
#define RTC_FIELD "rtc."
// rtp和rtcp接受超时时间  [AUTO-TRANSLATED:0f318cc0]
// rtp and rtcp receive timeout
const string kTimeOutSec = RTC_FIELD "timeoutSec";  ///< 单位秒，默认 15
// 服务器外网ip  [AUTO-TRANSLATED:23283ba6]
// Server external network ip
const string kExternIP = RTC_FIELD "externIP";      ///< 逗号分隔的 IP 列表，支持 "$ENV"，默认空（自动获取）
const string kInterfaces = RTC_FIELD "interfaces";  ///< ICE 绑定网卡 IP，默认空
// 设置remb比特率，非0时关闭twcc并开启remb。该设置在rtc推流时有效，可以控制推流画质  [AUTO-TRANSLATED:412801db]
// Set remb bitrate, when it is not 0, turn off twcc and turn on remb. This setting is valid when rtc pushes the stream, and can control the pushing stream quality
const string kRembBitRate = RTC_FIELD "rembBitRate"; ///< 单位 bps，默认 0（使用 TWCC）
// webrtc单端口udp服务器  [AUTO-TRANSLATED:d17271ea]
// webrtc single-port udp server
const string kPort = RTC_FIELD "port";              ///< UDP 端口，默认 8000，0 表示不生成 UDP candidate
const string kTcpPort = RTC_FIELD "tcpPort";        ///< TCP 端口，默认 8000，0 表示不生成 TCP candidate
// webrtc SignalingServerPort udp server
const string kSignalingPort = RTC_FIELD "signalingPort";       ///< WebSocket 信令端口，默认 0（关闭）
const string kSignalingSslPort = RTC_FIELD "signalingSslPort"; ///< WebSocket over SSL 信令端口，默认 0（关闭）
// webrtc iceServer udp server
const string kIcePort = RTC_FIELD "icePort";        ///< 内置 STUN/TURN UDP 端口，默认 0（关闭）
const string kIceTcpPort = RTC_FIELD "iceTcpPort";  ///< 内置 STUN/TURN TCP 端口，默认 0（关闭）
// webrtc enable turn or only enable stun
const string kEnableTurn = RTC_FIELD "enableTurn";  ///< 默认 1
// webrtc ice ufrag and pwd  [AUTO-TRANSLATED:2f0d1b3c]
const string kIceUfrag = RTC_FIELD "iceUfrag";      ///< 内置 ICE 服务的 ufrag，默认 "ZLMediaKit"
const string kIcePwd = RTC_FIELD "icePwd";          ///< 内置 ICE 服务的密码，默认 "ZLMediaKit"
const string kIceTransportPolicy = RTC_FIELD "iceTransportPolicy"; ///< 0 不限制 / 1 仅 relay / 2 仅 P2P，默认 0
// UDP ICE 会话空闲超时(秒)，0 为关闭
const string kIceSessionTimeoutSec = RTC_FIELD "iceSessionTimeoutSec"; ///< 默认 60

// 比特率设置  [AUTO-TRANSLATED:2c75f5bc]
// Bitrate setting
const string kStartBitrate = RTC_FIELD "start_bitrate"; ///< 非 0 时写入 answer 视频 fmtp 的 x-google-start-bitrate（Chrome 私有参数，单位 kbps），默认 0 不写
const string kMaxBitrate = RTC_FIELD "max_bitrate";     ///< 非 0 时写入 x-google-max-bitrate（单位 kbps），默认 0 不写
const string kMinBitrate = RTC_FIELD "min_bitrate";     ///< 非 0 时写入 x-google-min-bitrate（单位 kbps），默认 0 不写

// 数据通道设置  [AUTO-TRANSLATED:2dc48bc3]
// Data channel setting
const string kDataChannelEcho = RTC_FIELD "datachannel_echo"; ///< 是否把收到的 datachannel 消息原样回显（测试用），默认 true
const string kPreferredTcp = RTC_FIELD "preferred_tcp";       ///< 信令参数未指定 preferred_tcp 时的默认值，默认 0（UDP 优先）

// 音频jitter buffer参数  [AUTO-TRANSLATED]
// Audio jitter buffer parameters
// 音频包最大排序缓存个数  [AUTO-TRANSLATED]
// Maximum number of audio rtp sort cache
const string kJitterAudioMaxCache = RTC_FIELD "jitterAudioMaxCache"; ///< 单位：包，默认 10
// 音频jitter buffer最大延迟，单位毫秒  [AUTO-TRANSLATED]
// Audio jitter buffer maximum latency, in milliseconds
const string kJitterAudioMaxMS = RTC_FIELD "jitterAudioMaxMS";       ///< 单位：毫秒，默认 300
// 音频jitter buffer最大跳跃rtp包数  [AUTO-TRANSLATED]
// Audio jitter buffer maximum rtp packet jump
const string kJitterAudioMaxJump = RTC_FIELD "jitterAudioMaxJump";   ///< 单位：包（seq 距离），默认 5

/**
 * @brief 静态初始化时向全局配置 mINI 写入上述 [rtc] 配置项的默认值（配置文件中的值随后会覆盖它们）。
 */
static onceToken token([]() {
    mINI::Instance()[kTimeOutSec] = 15;
    mINI::Instance()[kExternIP] = "";
    mINI::Instance()[kInterfaces] = "";
    mINI::Instance()[kRembBitRate] = 0;
    mINI::Instance()[kPort] = 8000;
    mINI::Instance()[kTcpPort] = 8000;

    mINI::Instance()[kStartBitrate] = 0;
    mINI::Instance()[kMaxBitrate] = 0;
    mINI::Instance()[kMinBitrate] = 0;

    mINI::Instance()[kDataChannelEcho] = true;

    mINI::Instance()[kSignalingPort] = 0;
    mINI::Instance()[kSignalingSslPort] = 0;
    mINI::Instance()[kIcePort] = 0;
    mINI::Instance()[kIceTcpPort] = 0;
    mINI::Instance()[kEnableTurn] = 1;
    mINI::Instance()[kIceTransportPolicy] = 0;  // 默认值：不限制(kAll)
    mINI::Instance()[kIceSessionTimeoutSec] = 60;
    mINI::Instance()[kIceUfrag] = "ZLMediaKit";
    mINI::Instance()[kIcePwd] = "ZLMediaKit";
    mINI::Instance()[kPreferredTcp] = 0;

    mINI::Instance()[kJitterAudioMaxCache] = 10;
    mINI::Instance()[kJitterAudioMaxMS] = 300;
    mINI::Instance()[kJitterAudioMaxJump] = 5;
});

} // namespace Rtc

/// transport 标识符的全局自增序号，保证同一进程内标识符唯一（多线程构造 transport，故使用原子量）
static atomic<uint64_t> s_key { 0 };

/**
 * @brief 生成 transport 标识符（即本端 ICE ufrag）的前缀：base64(本机 IPv4 4 字节 + 网络序 udp 端口 + 网络序 tcp 端口)，
 *        去掉 '=' 填充后追加 '/' 分隔符；调用方再拼接自增序号。
 *
 * 前缀中编码了本机地址与端口，只用于让不同服务器生成的标识符不同；字符集满足 RFC 5245 §15.4 的 ice-char 要求。
 * @return 前缀字符串（8 字节 base64 编码去填充后为 11 个字符，再加 '/'）
 * @note 每次调用都会读取配置、获取本机 IP 并打印一条日志；当前实现在每个 WebRtcTransport 构造时都会调用。
 */
static std::string getServerPrefix() {
    // stun_user_name格式: base64(ip+udp_port+tcp_port) + _ + number  [AUTO-TRANSLATED:cc3c5902]
    // stun_user_name format: base64(ip+udp_port+tcp_port) + _ + number
    // 其中ip为二进制char[4], udp_port/tcp_port为大端 uint16.  [AUTO-TRANSLATED:92ea5521]
    // Where ip is binary char[4], udp_port/tcp_port is big-endian uint16.
    // number为自增长数，确保短时间内唯一  [AUTO-TRANSLATED:d31aada9]
    // number is an auto-incrementing number, ensuring uniqueness in a short period of time
    GET_CONFIG(uint16_t, udp_port, Rtc::kPort);
    GET_CONFIG(uint16_t, tcp_port, Rtc::kTcpPort);
    char buf[8];
    auto host = SockUtil::get_local_ip();
    auto addr = SockUtil::make_sockaddr(host.data(), udp_port);
    // 拷贝ipv4地址  [AUTO-TRANSLATED:49c16eed]
    // Copy ipv4 address
    memcpy(buf, &(reinterpret_cast<sockaddr_in *>(&addr)->sin_addr), 4);
    // 拷贝udp端口  [AUTO-TRANSLATED:ebb750d3]
    // Copy udp port
    memcpy(buf + 4, &(reinterpret_cast<sockaddr_in *>(&addr)->sin_port), 2);
    // tcp端口转大端模式  [AUTO-TRANSLATED:4f2293de]
    // Convert tcp port to big-endian mode
    addr = SockUtil::make_sockaddr(host.data(), tcp_port);
    // 拷贝tcp端口  [AUTO-TRANSLATED:23191878]
    // Copy tcp port
    memcpy(buf + 6, &(reinterpret_cast<sockaddr_in *>(&addr)->sin_port), 2);
    // RFC 5245 §15.4: ice-char = ALPHA / DIGIT / "+" / "/"
    auto ret = encodeBase64(string(buf, 8));
    // Remove base64 '=' padding (not a valid ice-char)
    ret.erase(std::remove(ret.begin(), ret.end(), '='), ret.end());
    // Use '/' separator instead of '_' (not a valid ice-char)
    ret += '/';
    InfoL << "MediaServer(" << host << ":" << udp_port << ":" << tcp_port << ") prefix: " << ret;
    return ret;
}

/**
 * @brief ICE candidate 类型枚举转换为 SDP 中 "typ" 字段的取值（RFC 5245 §15.1）。
 * @param type candidate 类型
 * @return "host" / "srflx" / "prflx" / "relay"，未知类型返回 "invalid"
 */
static std::string mappingCandidateTypeEnum2Str(CandidateInfo::AddressType type) {
    switch (type) {
        case CandidateInfo::AddressType::HOST: return "host";
        case CandidateInfo::AddressType::SRFLX: return "srflx";
        case CandidateInfo::AddressType::PRFLX: return "prflx";
        case CandidateInfo::AddressType::RELAY: return "relay";
        default: break;
    }
    return "invalid";
}

/**
 * @brief SDP candidate 的 "typ" 字段字符串转换为枚举（大小写不敏感，需完全匹配）。
 * @param type typ 字段取值
 * @return 对应的 candidate 类型；无法识别时返回 INVALID
 */
static CandidateInfo::AddressType mappingCandidateTypeStr2Enum(const std::string &type) {
    if (strcasecmp(type.c_str(), "host") == 0) {
        return CandidateInfo::AddressType::HOST;
    }
    if (strcasecmp(type.c_str(), "srflx") == 0) {
        return CandidateInfo::AddressType::SRFLX;
    }
    if (strcasecmp(type.c_str(), "prflx") == 0) {
        return CandidateInfo::AddressType::PRFLX;
    }
    if (strcasecmp(type.c_str(), "relay") == 0) {
        return CandidateInfo::AddressType::RELAY;
    }
    return CandidateInfo::AddressType::INVALID;
}

// 根据RFC 5245标准计算foundation
// 1. IP地址类型（IPv4/IPv6）
// 2. 传输协议（UDP/TCP）
// 3. 候选类型（host/srflx/prflx/relay）
// 4. STUN/TURN服务器地址（对于srflx和relay类型）
/**
 * @brief 计算 candidate 的 foundation（RFC 5245 §4.1.1.3：类型、地址、传输协议、STUN/TURN 服务器都相同的 candidate 应有相同 foundation）。
 * @param ip candidate 地址（注意：使用的是 candidate 自身地址而非 base 地址）
 * @param proto 传输协议，"udp" / "tcp"
 * @param type candidate 类型，"host" / "srflx" / "prflx" / "relay"
 * @param stun_server srflx / relay 类型时参与计算的 STUN/TURN 服务器地址，可为空
 * @return 8 位十六进制字符串（std::hash 结果的低 32 位），满足 foundation 1~32 个 ice-char 的要求
 */
static std::string calculateFoundation(const std::string& ip, const std::string& proto, const std::string& type, const std::string& stun_server = "") {
    // 将协议和类型转换为小写以确保一致性
    std::string proto_lower = proto;
    std::string type_lower = type;
    std::transform(proto_lower.begin(), proto_lower.end(), proto_lower.begin(), ::tolower);
    std::transform(type_lower.begin(), type_lower.end(), type_lower.begin(), ::tolower);

    std::string foundation_base = type_lower + "-" + ip + "-" + proto_lower;

    // 对于server reflexive和relay候选，需要包含STUN/TURN服务器地址
    if ((type_lower == "srflx" || type_lower == "relay") && !stun_server.empty()) {
        foundation_base += "-" + stun_server;
    }

    // 取 hash 低 32 位格式化为 8 位十六进制；std::hash 的结果只在同一进程内稳定，足以满足 foundation 只需本端内部一致的要求
    std::hash<std::string> hasher;
    size_t hash_value = hasher(foundation_base);
    char foundation_str[9];
    snprintf(foundation_str, sizeof(foundation_str), "%08x", (unsigned int)(hash_value & 0xFFFFFFFF));
    return foundation_str;
}

/**
 * @brief 构造一个 SDP a=candidate 属性。
 * @param ip candidate 地址
 * @param port candidate 端口
 * @param priority candidate 优先级（这里直接使用小整数，如 UDP 120 / TCP 115~125，只用于相对排序）
 * @param proto 传输协议 "udp" / "tcp"；TCP 时 typ 后追加 "tcptype passive"（RFC 6544，服务端只被动接受连接）
 * @param type candidate 类型 "host" / "srflx" / "prflx" / "relay"
 * @param base_host 非 host 类型时的 base 地址，写入 raddr
 * @param base_port 非 host 类型时的 base 端口，写入 rport
 * @param stun_server 参与 foundation 计算的 STUN/TURN 服务器地址
 * @return candidate 属性对象；component 固定为 1（rtcp-mux 下只有 RTP 分量）
 */
static SdpAttrCandidate::Ptr makeIceCandidate(std::string ip, uint16_t port, uint32_t priority = 100,
    const std::string &proto = "udp", const std::string &type = "host",
    const std::string &base_host = "", uint16_t base_port = 0, const std::string &stun_server = "") {
    // 1. 基本字段：foundation 依据地址/协议/类型计算，component 固定为 1
    auto candidate = std::make_shared<SdpAttrCandidate>();
    candidate->foundation = calculateFoundation(ip, proto, type, stun_server);
    candidate->component = 1;
    candidate->transport = proto;
    candidate->priority = priority;
    candidate->address = std::move(ip);
    candidate->port = port;
    candidate->type = type;
    // 2. TCP candidate：直接拼在 type 后面，toString 输出为 "typ host tcptype passive"
    if (strcasecmp(proto.c_str(), "tcp") == 0) {
        candidate->type += " tcptype passive";
    }

    // 3. 非 host 类型且提供了 base 地址时，附加 raddr/rport 扩展属性
    if (type != "host" && !base_host.empty() && base_port > 0) {
        candidate->arr.emplace_back("raddr", base_host);
        candidate->arr.emplace_back("rport", std::to_string(base_port));
    }

    return candidate;
}

/**
 * @brief 把远端 SDP / trickle 收到的 candidate 属性转换为 IceAgent 使用的 CandidateInfo。
 * @param candidate_attr SDP candidate 属性
 * @param ufrag 远端 ICE ufrag（连通性检查时用于 STUN USERNAME / 消息完整性）
 * @param pwd 远端 ICE pwd
 * @return CandidateInfo；transport 既非 udp 也非 tcp 时保留默认传输类型
 */
static CandidateInfo::Ptr makeCandidateInfoBySdpAttr(const SdpAttrCandidate& candidate_attr, const std::string& ufrag, const std::string& pwd) {
    // 1. 类型、优先级、地址、凭据；base 地址先默认等于 candidate 地址
    auto candidate = std::make_shared<CandidateInfo>();
    candidate->_type = mappingCandidateTypeStr2Enum(candidate_attr.type);
    candidate->_priority = candidate_attr.priority;

    candidate->_addr._host = candidate_attr.address;
    candidate->_addr._port = candidate_attr.port;
    candidate->_base_addr._host = candidate->_addr._host;
    candidate->_base_addr._port = candidate->_addr._port;
    candidate->_priority = candidate_attr.priority;
    candidate->_ufrag = ufrag;
    candidate->_pwd = pwd;

    // 2. 非 host 类型从 raddr/rport 扩展属性中取 base 地址
    if (CandidateInfo::AddressType::HOST == candidate->_type) {
        candidate->_base_addr = candidate->_addr;
    } else {
        for (auto &pr : candidate_attr.arr) {
            if (pr.first == "raddr") {
                candidate->_base_addr._host = pr.second;
            }
            if (pr.first == "rport") {
                candidate->_base_addr._port = atoi(pr.second.data());
            }
        }
    }

    // 3. 传输协议映射（均为非加密传输）
    if (strcasecmp(candidate_attr.transport.c_str(), "udp") == 0) {
        candidate->_transport = CandidateTuple::TransportType::UDP;
        candidate->_secure = CandidateTuple::SecureType::NOT_SECURE;
    } else if (strcasecmp(candidate_attr.transport.c_str(), "tcp") == 0) {
        candidate->_transport = CandidateTuple::TransportType::TCP;
        candidate->_secure = CandidateTuple::SecureType::NOT_SECURE;
    }

    return candidate;
}

const char* WebRtcTransport::SignalingProtocolsStr(SignalingProtocols protocol) {
    switch (protocol) {
        case SignalingProtocols::WHEP_WHIP: return "whep_whip";
        case SignalingProtocols::WEBSOCKET: return "websocket";
        default: return "invalid";
    }
}

const char* WebRtcTransport::RoleStr(Role role) {
    switch (role) {
    case Role::CLIENT: return "client";
    case Role::PEER:   return "peer";
    default:           return "none";
    }
}

WebRtcTransport::WebRtcTransport(const EventPoller::Ptr &poller) {
    _poller = poller;
    // 注意：下面的 getServerPrefix() 实际在每次构造时都会调用（并未缓存为只执行一次）
    // 防止ip发生变化，getServerPrefix()函数只执行一次获取ip
    _identifier = getServerPrefix() + to_string(++s_key);
    // 发送缓冲对象池最多缓存 64 个 BufferRaw，供 sendRtpPacket / sendRtcpPacket / sendSockData 复用
    _packet_pool.setSize(64);
}

void WebRtcTransport::onCreate() {
    // 1. DTLS：先创建，等 ICE 完成后再按 a=setup 决定以 client 还是 server 身份 Run
    _dtls_transport = std::make_shared<RTC::DtlsTransport>(_poller, this);
    // 2. ICE 角色与实现方式（RFC 8445）：
    //    CLIENT（发起 offer）为 controlling + Full；
    //    PEER（应答方）为 controlled；HTTP 一次性信令（WHEP/WHIP）下服务端有公网地址，用 ICE-Lite 只响应检查，
    //    WebSocket P2P 信令下双方都可能在 NAT 后，需 Full ICE 主动做连通性检查。
    IceAgent::Role role = IceAgent::Role::Controlling;
    IceAgent::Implementation implementation = IceAgent::Implementation::Full;

    if (_role == Role::PEER) {
        role = IceAgent::Role::Controlled;
        if (_signaling_protocols == SignalingProtocols::WHEP_WHIP) {
            implementation = IceAgent::Implementation::Lite;
        }
    }

    // 3. 本端 ICE ufrag 即 transport 标识符（WebRtcSession 据此路由数据包），pwd 为 24 字节随机串
    _ice_agent = std::make_shared<RTC::IceAgent>(this, implementation, role, _identifier, makeRandStr(24), getPoller());
    _ice_agent->initialize();
}

void WebRtcTransport::onDestory() {
#ifdef ENABLE_SCTP
    _sctp = nullptr;
#endif
    _dtls_transport = nullptr;
    _ice_agent = nullptr;
}

const string &WebRtcTransport::getIdentifier() const {
    return _identifier;
}

const std::string &WebRtcTransport::deleteRandStr() const {
    // 惰性生成且之后不再变化；首次调用发生在 WHIP/WHEP 应答时（生成 Location 中的 token），
    // 之后 DELETE 请求再读取同一个值做比对。此处没有加锁。
    if (_delete_rand_str.empty()) {
        _delete_rand_str = makeRandStr(32);
    }
    return _delete_rand_str;
}

void WebRtcTransport::getTransportInfo(const std::function<void(Json::Value)>& callback) const {
    if (!callback) {
        return;
    }

    // 1. 成员只能在 poller 线程安全访问，因此投递到 poller 异步采集；以 weak_ptr 捕获，避免延长对象生命周期
    std::weak_ptr<const WebRtcTransport> weak_self = shared_from_this();
    _poller->async([weak_self, callback]() {
        Json::Value result;
        auto strong_self = weak_self.lock();
        if (!strong_self) {
            // 2. 投递期间对象已销毁：只返回 error 字段
            result["error"] = "Transport object destroyed";
            callback(std::move(result));
            return;
        }

        // 3. 采集基础状态；任何异常都转为 error 字段，保证回调一定被调用
        try {
            result["transport_id"] = strong_self->_identifier;
            result["role"] = RoleStr(strong_self->_role);
            result["signaling_protocol"] = SignalingProtocolsStr(strong_self->_signaling_protocols);

            result["has_offer_sdp"] = (strong_self->_offer_sdp != nullptr);
            result["has_answer_sdp"] = (strong_self->_answer_sdp != nullptr);
            // 注意：这里只判断 DtlsTransport 对象是否存在（onCreate 后即存在），并不代表 DTLS 握手已完成；
            // 握手是否完成应参考下面的 srtp_*_ready 字段
            result["dtls_state"] = strong_self->_dtls_transport? "connected" : "disconnected";
            result["srtp_send_ready"] = (strong_self->_srtp_session_send != nullptr);
            result["srtp_recv_ready"] = (strong_self->_srtp_session_recv != nullptr);

            // ICE 连接检查列表信息
            if (strong_self->_ice_agent) {
                Json::Value ice_info = strong_self->_ice_agent->getChecklistInfo();
                result["ice_checklists"] = ice_info;
            } else {
                result["ice_checklists"] = Json::nullValue;
            }


        } catch (const std::exception& ex) {
            result["error"] = std::string("Exception occurred: ") + ex.what();
        }

        callback(std::move(result));
    });
}

void WebRtcTransport::gatheringCandidate(IceServerInfo::Ptr ice_server, onGatheringCandidateCB cb) {
    // 保存回调（onIceTransportGatheringCandidate 中使用），记录 ICE 服务器后开始收集：
    // 总是收集 srflx；仅当服务器为 TURN 时才申请 relay candidate
    _on_gathering_candidate = std::move(cb);
    _ice_agent->setIceServer(ice_server);
    return _ice_agent->gatheringCandidate(ice_server, true, ice_server->_schema == IceServerInfo::SchemaType::TURN);
}

void WebRtcTransport::connectivityCheck(SdpAttrCandidate candidate_attr, const std::string& ufrag, const std::string& pwd) {
    DebugL;
    // 远端 candidate 连同其 ufrag/pwd 一起转换，交给 ICE agent 组成 candidate pair 并发起 STUN Binding 检查
    auto candidate = makeCandidateInfoBySdpAttr(candidate_attr, ufrag, pwd);
    return _ice_agent->connectivityCheck(*candidate);
}

void WebRtcTransport::connectivityCheckForSFU() {
    DebugL;
    // Connectivity Checks 连通性测试

    auto answer_sdp = answerSdp();
    // TODO: 暂不支持每个媒体源,RTP,RTCP独立的candidates
    // 遍历远端 answer 每个 m-line 的 candidate（BUNDLE 下各 m-line 一般相同，会重复处理）：
    // 先以该 candidate 地址为目标在本机各网卡上建 socket 得到 host candidate（不收集 srflx/relay），再发起连通性检查
    for (auto &media : answer_sdp->media) {
        for (auto &item : media.candidate) {
            auto candidate = makeCandidateInfoBySdpAttr(item, media.ice_ufrag, media.ice_pwd);
            _ice_agent->gatheringCandidate(candidate, false, false);
            _ice_agent->connectivityCheck(*candidate);
        }
    }
}

//////////////////////////////////////////////////////////////////////////////////////////////////////////////////////

void WebRtcTransport::onIceTransportCompleted() {
    InfoL << getIdentifier();

    // 1. DTLS 角色依赖 answer 中的 a=setup，answer 尚未就绪（协商未完成就连通）视为异常
    if (!_answer_sdp) {
        onShutdown(SockException(Err_other, "answer sdp not ready"));
        return;
    }

    // 2. 启动接收超时检测：每 timeout/2 秒检查一次，距最近一次收到任意网络数据超过 timeout 秒则关闭；
    //    定时器以 weak_ptr 捕获，对象销毁后自动停止；触发关闭后返回 false 停止定时器
    _recv_ticker.resetTime();
    auto timeout = getTimeOutSec();
    weak_ptr<WebRtcTransport> weakSelf = static_pointer_cast<WebRtcTransport>(shared_from_this());
    _check_timer = std::make_shared<Timer>(timeout / 2, [weakSelf, timeout]() {
        auto strongSelf = weakSelf.lock();
        if (!strongSelf) {
            return false;
        }
        if (strongSelf->_recv_ticker.elapsedTime() > timeout * 1000) {
            // 接收媒体数据包超时
            strongSelf->onShutdown(SockException(Err_timeout, "webrtc data receive timeout"));
            return false;
        }

        return true;
    }, getPoller());

    // 3. 启动 DTLS 握手（RFC 5763 §5：a=setup:active 一方发起握手即 DTLS client，passive 一方为 server）。
    //    PEER：answer 是本端写的，本端 passive 则本端为 server；
    //    CLIENT：answer 是远端写的，远端 active 则本端为 server；其余情况本端为 client。
    //    只看第一个 m-line 的 setup 属性（BUNDLE 下所有 m-line 共用一条 DTLS 连接）。
    if ((getRole() == Role::PEER && _answer_sdp->media[0].role == DtlsRole::passive)
        || (getRole() == Role::CLIENT && _answer_sdp->media[0].role == DtlsRole::active)) {
        _dtls_transport->Run(RTC::DtlsTransport::Role::SERVER);
    } else {
        _dtls_transport->Run(RTC::DtlsTransport::Role::CLIENT);
    }
}

void WebRtcTransport::onIceTransportDisconnected() {
    InfoL << getIdentifier();
}

void WebRtcTransport::onIceTransportSelectedTuple(const IceTransport::Pair::Ptr& pair) {
    // 关闭自动 flush：媒体发送时由调用方通过 flush 参数控制，便于一帧的多个 RTP 包合并 flush，减少系统调用
    if (pair && pair->_socket) {
        pair->_socket->setSendFlushFlag(false);
    }
}

void WebRtcTransport::onIceTransportGatheringCandidate(const IceTransport::Pair::Ptr &pair, const CandidateInfo &candidate) {
    InfoL << getIdentifier() << " get local candidate type " << candidate.dumpString();
    // 转换为 SDP candidate 文本上报给信令层（trickle ICE）；注意传输协议固定写为 "udp"
    if (_on_gathering_candidate) {
        auto type = mappingCandidateTypeEnum2Str(candidate._type);
        auto sdpAttrCandidate = makeIceCandidate(candidate._addr._host, candidate._addr._port, candidate._priority, "udp", type, candidate._base_addr._host, candidate._base_addr._port);
        _on_gathering_candidate(getIdentifier(), sdpAttrCandidate->toString(), candidate._ufrag, candidate._pwd);
    }
}

//////////////////////////////////////////////////////////////////////////////////////////////////////////////////////

void WebRtcTransport::setOnStartWebRTC(std::function<void()> on_start) {
    _on_start = std::move(on_start);
}

void WebRtcTransport::setRembBitrate(size_t remb_bitrate) {
    _remb_bitrate = remb_bitrate;
}

void WebRtcTransport::OnDtlsTransportConnected(
    const RTC::DtlsTransport *dtlsTransport, RTC::SrtpSession::CryptoSuite srtpCryptoSuite, uint8_t *srtpLocalKey,
    size_t srtpLocalKeyLen, uint8_t *srtpRemoteKey, size_t srtpRemoteKeyLen, std::string &remoteCert) {
    InfoL << getIdentifier();
    // 1. 用 DTLS-SRTP 导出的密钥建立收发两个方向的 SRTP 会话；此后 inputSockData / sendRtpPacket 才开始处理媒体
    _srtp_session_send = std::make_shared<RTC::SrtpSession>(
        RTC::SrtpSession::Type::OUTBOUND, srtpCryptoSuite, srtpLocalKey, srtpLocalKeyLen);
    _srtp_session_recv = std::make_shared<RTC::SrtpSession>(
        RTC::SrtpSession::Type::INBOUND, srtpCryptoSuite, srtpRemoteKey, srtpRemoteKeyLen);
#ifdef ENABLE_SCTP
    // 2. 建立 datachannel 的 SCTP association：OS/MIS 各 128 条流，最大消息 262144 字节，isDataChannel=true
    _sctp = std::make_shared<RTC::SctpAssociationImp>(getPoller(), this, 128, 128, 262144, true);
    _sctp->TransportConnected();
#endif
    // 3. 通知子类建立媒体路由，再通知外部使用者
    onStartWebRTC();
    if (_on_start) {
        _on_start();
    }
}

/**
 * @brief DTLS record 头（RFC 6347 §4.1，共 13 字节），按 1 字节对齐以便直接映射网络数据。
 * 仅在 OnDtlsTransportSendData 中用于读取 length 字段以切分连续的 record。
 */
#pragma pack(push, 1)
struct DtlsHeader {
    uint8_t content_type;  ///< 内容类型：20 change_cipher_spec / 21 alert / 22 handshake / 23 application_data
    uint16_t dtls_version; ///< 协议版本（网络序），如 0xFEFD 表示 DTLS 1.2
    uint16_t epoch;        ///< epoch（网络序），每次切换密钥状态加 1
    uint8_t seq[6];        ///< 48 位 record 序列号
    uint16_t length;       ///< 其后 fragment 的长度（网络序），单位字节
    uint8_t payload[1];    ///< fragment 起始位置（变长），offsetof(DtlsHeader, payload) 即头长度 13
};
#pragma pack(pop)

void WebRtcTransport::OnDtlsTransportSendData(const RTC::DtlsTransport *dtlsTransport, const uint8_t *data, size_t len) {
    // OpenSSL 一次可能输出多条连续的 record（如 ServerHello...ServerHelloDone），这里按 record 头的 length 逐条切分，
    // 每条 record 单独作为一个数据包发送。
    // 注意：没有校验剩余长度是否足够容纳 13 字节头及 length 声明的长度，依赖 OpenSSL 输出的数据完整。
    size_t offset = 0;
    while (offset < len) {
        auto *header = reinterpret_cast<const DtlsHeader *>(data + offset);
        auto length = ntohs(header->length) + offsetof(DtlsHeader, payload);
        sendSockData((char *)data + offset, length);
        offset += length;
    }
}

void WebRtcTransport::OnDtlsTransportConnecting(const RTC::DtlsTransport *dtlsTransport) {
    InfoL << getIdentifier();
}

void WebRtcTransport::OnDtlsTransportFailed(const RTC::DtlsTransport *dtlsTransport) {
    InfoL << getIdentifier();
    onShutdown(SockException(Err_shutdown, "dtls transport failed"));
}

void WebRtcTransport::OnDtlsTransportClosed(const RTC::DtlsTransport *dtlsTransport) {
    InfoL << getIdentifier();
    onShutdown(SockException(Err_shutdown, "dtls close notify received"));
}

void WebRtcTransport::OnDtlsTransportApplicationDataReceived(
    const RTC::DtlsTransport *dtlsTransport, const uint8_t *data, size_t len) {
#ifdef ENABLE_SCTP
    _sctp->ProcessSctpData(data, len);
#else
    InfoL << hexdump(data, len);
#endif
}

//////////////////////////////////////////////////////////////////////////////////////////////////////////////////////
#ifdef ENABLE_SCTP
// 以下 SCTP 回调都会通过 NoticeCenter 广播对应事件（参数见 Common/config.h 中 BroadcastRtcSctp*Args），
// 并捕获监听者抛出的异常，避免影响 SCTP 状态机
void WebRtcTransport::OnSctpAssociationConnecting(RTC::SctpAssociation *sctpAssociation) {
    TraceL << getIdentifier();
    try {
        NOTICE_EMIT(BroadcastRtcSctpConnectArgs, Broadcast::kBroadcastRtcSctpConnecting, *this);
    } catch (std::exception &ex) {
        WarnL << "Exception occurred: " << ex.what();
    }
}

void WebRtcTransport::OnSctpAssociationConnected(RTC::SctpAssociation *sctpAssociation) {
    InfoL << getIdentifier();
    try {
        NOTICE_EMIT(BroadcastRtcSctpConnectArgs, Broadcast::kBroadcastRtcSctpConnected, *this);
    } catch (std::exception &ex) {
        WarnL << "Exception occurred: " << ex.what();
    }
}

void WebRtcTransport::OnSctpAssociationFailed(RTC::SctpAssociation *sctpAssociation) {
    WarnL << getIdentifier();
    try {
        NOTICE_EMIT(BroadcastRtcSctpConnectArgs, Broadcast::kBroadcastRtcSctpFailed, *this);
    } catch (std::exception &ex) {
        WarnL << "Exception occurred: " << ex.what();
    }
}

void WebRtcTransport::OnSctpAssociationClosed(RTC::SctpAssociation *sctpAssociation) {
    InfoL << getIdentifier();
    try {
        NOTICE_EMIT(BroadcastRtcSctpConnectArgs, Broadcast::kBroadcastRtcSctpClosed, *this);
    } catch (std::exception &ex) {
        WarnL << "Exception occurred: " << ex.what();
    }
}

void WebRtcTransport::OnSctpAssociationSendData(
    RTC::SctpAssociation *sctpAssociation, const uint8_t *data, size_t len) {
    // 1. 先广播发送事件（data/len 以引用传给监听者）
    try {
        NOTICE_EMIT(BroadcastRtcSctpSendArgs, Broadcast::kBroadcastRtcSctpSend, *this, data, len);
    } catch (std::exception &ex) {
        WarnL << "Exception occurred: " << ex.what();
    }
    // 2. SCTP 包作为 DTLS application_data 加密后发出（RFC 8261 SCTP over DTLS）
    _dtls_transport->SendApplicationData(data, len);
}

void WebRtcTransport::OnSctpAssociationMessageReceived(
    RTC::SctpAssociation *sctpAssociation, uint16_t streamId, uint32_t ppid, const uint8_t *msg, size_t len) {
    InfoL << getIdentifier() << " " << streamId << " " << ppid << " " << len << " " << string((char *)msg, len);
    RTC::SctpStreamParameters params;
    params.streamId = streamId;

    // 1. 测试用回显：在同一 stream、以相同 ppid 原样发回（默认开启）
    GET_CONFIG(bool, datachannel_echo, Rtc::kDataChannelEcho);
    if (datachannel_echo) {
        // 回显数据  [AUTO-TRANSLATED:7868d3a4]
        // Echo data
        _sctp->SendSctpMessage(params, ppid, msg, len);
    }

    // 2. 广播收到消息事件，供业务（如 WebHook、插件）处理
    try {
        NOTICE_EMIT(BroadcastRtcSctpReceivedArgs, Broadcast::kBroadcastRtcSctpReceived, *this, streamId, ppid, msg, len);
    } catch (std::exception &ex) {
        WarnL << "Exception occurred: " << ex.what();
    }
}
#endif

void WebRtcTransport::sendDatachannel(uint16_t streamId, uint32_t ppid, const char *msg, size_t len) {
#ifdef ENABLE_SCTP
    if (_sctp) {
        RTC::SctpStreamParameters params;
        params.streamId = streamId;
        _sctp->SendSctpMessage(params, ppid, (uint8_t *)msg, len);
    }
#else
    WarnL << "WebRTC datachannel disabled!";
#endif
}

//////////////////////////////////////////////////////////////////////////////////////////////////////////////////////

void WebRtcTransport::sendSockData(const char *buf, size_t len, const IceTransport::Pair::Ptr &pair) {
    auto pkt = _packet_pool.obtain2();
    pkt->assign(buf, len);
    onSendSockData(std::move(pkt), true, pair);
}

Session::Ptr WebRtcTransport::getSession() const {
    auto pair = _ice_agent->getSelectedPair();
    return pair ? static_pointer_cast<Session>(pair->_socket->shared_from_this()) : nullptr;
}

void WebRtcTransport::removePair(const SocketHelper *socket) {
    _ice_agent->removePair(socket);
}

void WebRtcTransport::setOnShutdown(function<void(const SockException &ex)> cb) {
    _on_shutdown = cb ? std::move(cb) : [](const SockException &) {};
}

void WebRtcTransport::onShutdown(const SockException &ex) {
    TraceL << ex;
    // 1. 记录关闭原因：此后 inputSockData 会直接抛出它，让网络会话断开
    _ex = ex;
    // 2. 通知外部（代理拉流/推流、信令 peer 等）
    if (_on_shutdown) {
        _on_shutdown(ex);
    }
    // 3. 关闭所有 ICE pair 使用的 socket；本函数没有防重入标志，重复调用会重复执行上述步骤
    if (_ice_agent) {
        for (auto &pair : _ice_agent->getPairs()) {
            if (pair->_socket) {
                pair->_socket->shutdown(ex);
            }
        }
    }
}

void WebRtcTransport::sendRtcpRemb(uint32_t ssrc, size_t bit_rate) {
    // FCI 中列出被限速的 SSRC 和码率（指数 + 尾数编码）；packet sender SSRC 填 0，media source SSRC 填被限速的 SSRC
    auto remb = FCI_REMB::create({ ssrc }, (uint32_t)bit_rate);
    auto fb = RtcpFB::create(PSFBType::RTCP_PSFB_REMB, remb.data(), remb.size());
    fb->ssrc = htonl(0);
    fb->ssrc_media = htonl(ssrc);
    sendRtcpPacket((char *)fb.get(), fb->getSize(), true);
}

void WebRtcTransport::sendRtcpPli(uint32_t ssrc) {
    // PLI 没有 FCI；packet sender SSRC 填 0，media source SSRC 为需要关键帧的流
    auto pli = RtcpFB::create(PSFBType::RTCP_PSFB_PLI);
    pli->ssrc = htonl(0);
    pli->ssrc_media = htonl(ssrc);
    sendRtcpPacket((char *)pli.get(), pli->getSize(), true);
}

/**
 * @brief 获取本端 DTLS 证书在指定 hash 算法下的指纹，用于 SDP 的 a=fingerprint（RFC 4572 / RFC 8122）。
 * @param algorithm_str 算法名，如 "sha-256"
 * @param transport 本端 DtlsTransport
 * @return 指纹字符串（冒号分隔的十六进制）
 * @warning 本端证书不支持该算法时抛出 std::invalid_argument，会导致 SDP 协商失败。
 */
string getFingerprint(const string &algorithm_str, const std::shared_ptr<RTC::DtlsTransport> &transport) {
    auto algorithm = RTC::DtlsTransport::GetFingerprintAlgorithm(algorithm_str);
    for (auto &finger_prints : transport->GetLocalFingerprints()) {
        if (finger_prints.algorithm == algorithm) {
            return finger_prints.value;
        }
    }
    throw std::invalid_argument(StrPrinter << "不支持的加密算法:" << algorithm_str);
}

void WebRtcTransport::setRemoteDtlsFingerprint(SdpType type, const RtcSession &remote) {
    // 设置远端dtls签名  [AUTO-TRANSLATED:746d5f9c]
    // Set remote dtls signature
    auto &media = (type == SdpType::answer) ? _answer_sdp->media[0] : _offer_sdp->media[0];
    RTC::DtlsTransport::Fingerprint remote_fingerprint;
    remote_fingerprint.algorithm = RTC::DtlsTransport::GetFingerprintAlgorithm(media.fingerprint.algorithm);
    remote_fingerprint.value = media.fingerprint.hash;
    _dtls_transport->SetRemoteFingerprint(remote_fingerprint);
}

void WebRtcTransport::onRtcConfigure(RtcConfigure &configure) const {
    // 1. 指纹算法：作为应答方时跟随 offer 中的算法，作为发起方（尚无 offer）时默认 sha-256
    SdpAttrFingerprint fingerprint;
    fingerprint.algorithm = _offer_sdp ? _offer_sdp->media[0].fingerprint.algorithm : "sha-256";
    fingerprint.hash = getFingerprint(fingerprint.algorithm, _dtls_transport);
    // 2. 所有 m-line 共用本端 ICE ufrag/pwd、默认方向 sendrecv（由 createAnswer 再按 offer 方向收敛）和 DTLS 指纹
    configure.setDefaultSetting(_ice_agent->getUfrag(), _ice_agent->getPassword(), RtpDirection::sendrecv, fingerprint);

    // 3. REMB 码率惰性取配置（-1 表示信令参数也未设置）；码率非 0 时关闭 TWCC
    if (_remb_bitrate == -1) {
        // 开启remb后关闭twcc，因为开启twcc后remb无效  [AUTO-TRANSLATED:8a8feca2]
        // Turn off twcc after turning on remb, because remb is invalid after turning on twcc
        GET_CONFIG(size_t, remb_bit_rate, Rtc::kRembBitRate);
        _remb_bitrate = remb_bit_rate;
    }
    configure.enableTWCC(!_remb_bitrate);
}

/**
 * @brief 按配置 rtc.max_bitrate / min_bitrate / start_bitrate 在 answer 的视频 m-line 首选编码 fmtp 中
 *        写入 x-google-max/min/start-bitrate（Chrome 私有参数，单位 kbps，用于约束浏览器推流码率）。
 * @param sdp answer SDP；只处理第一个视频 m-line 的 plan[0]，配置为 0 的项不写入
 */
static void setSdpBitrate(RtcSession &sdp) {
    GET_CONFIG(size_t, max_bitrate, Rtc::kMaxBitrate);
    GET_CONFIG(size_t, min_bitrate, Rtc::kMinBitrate);
    GET_CONFIG(size_t, start_bitrate, Rtc::kStartBitrate);

    auto m = (RtcMedia *)(sdp.getMedia(TrackType::TrackVideo));
    if (m) {
        auto &plan = m->plan[0];
        if (max_bitrate) plan.fmtp["x-google-max-bitrate"] = std::to_string(max_bitrate);
        if (min_bitrate) plan.fmtp["x-google-min-bitrate"] = std::to_string(min_bitrate);
        if (start_bitrate) plan.fmtp["x-google-start-bitrate"] = std::to_string(start_bitrate);
    }
}

std::string WebRtcTransport::createOfferSdp() {
    // 任何异常（如指纹算法不支持）都先关闭 transport 再继续抛给信令层
    try {
        RtcConfigure configure;
        onRtcConfigure(configure);
        _offer_sdp = configure.createOffer();
        return _offer_sdp->toString();
    } catch (exception &ex) {
        onShutdown(SockException(Err_shutdown, ex.what()));
        throw;
    }
}

std::string WebRtcTransport::getAnswerSdp(const string &offer) {
    try {
        // 1. 解析远端 offer → 子类校验 → 合法性检查 → 记录远端 DTLS 指纹（握手时校验对端证书）
        // // 解析offer sdp ////  [AUTO-TRANSLATED:87c1f337]
        // // Parse offer sdp ////
        _offer_sdp = std::make_shared<RtcSession>();
        _offer_sdp->loadFrom(offer);
        onCheckSdp(SdpType::offer, *_offer_sdp);
        _offer_sdp->checkValid();
        setRemoteDtlsFingerprint(SdpType::offer, *_offer_sdp);

        // 2. 由子类填充本端能力（ICE 凭据、指纹、编码偏好、candidate、方向等）
        // // sdp 配置 ////  [AUTO-TRANSLATED:718a72e2]
        // // sdp configuration ////
        RtcConfigure configure;
        onRtcConfigure(configure);

        // 3. 与 offer 求交集生成 answer，子类改写地址/SSRC，写入码率限制后再做合法性检查
        // // 生成answer sdp ////  [AUTO-TRANSLATED:a139475e]
        // // Generate answer sdp ////
        _answer_sdp = configure.createAnswer(*_offer_sdp);
        onCheckSdp(SdpType::answer, *_answer_sdp);
        setSdpBitrate(*_answer_sdp);
        _answer_sdp->checkValid();
        return _answer_sdp->toString();
    } catch (exception &ex) {
        // 4. 失败路径：关闭 transport（释放自持有），异常继续抛给信令层返回错误
        onShutdown(SockException(Err_shutdown, ex.what()));
        throw;
    }
}

void WebRtcTransport::setAnswerSdp(const std::string &answer) {
    // 解析远端 answer → 子类校验/改写 → 合法性检查 → 记录远端 DTLS 指纹；失败时关闭并继续抛出
    try {
        _answer_sdp = std::make_shared<RtcSession>();
        _answer_sdp->loadFrom(answer);
        onCheckSdp(SdpType::answer, *_answer_sdp);
        _answer_sdp->checkValid();
        setRemoteDtlsFingerprint(SdpType::answer, *_answer_sdp);
    } catch (exception &ex) {
        onShutdown(SockException(Err_shutdown, ex.what()));
        throw;
    }
}

/**
 * @brief 按首字节判断是否为 DTLS record（RFC 7983 §7：首字节 20~63 为 DTLS，0~3 STUN，64~79 TURN Channel，128~191 RTP/RTCP）。
 * @param buf 数据包首地址，调用方需保证至少 1 字节
 * @return true 表示 DTLS
 */
bool isDtls(const char *buf) {
    return ((*buf > 19) && (*buf < 64));
}

void WebRtcTransport::inputSockData(const char *buf, int len, const SocketHelper::Ptr& socket, struct sockaddr *addr, int addr_len) {
    // 已关闭：抛出关闭原因，由网络会话捕获后断开
    if (_ex) {
        throw _ex;
    }
    // UDP 单端口服务器上多个对端共用一个 socket，需用本包的源地址构造 pair；TCP 直接用 socket 的对端地址
    IceTransport::Pair::Ptr pair;
    if (addr != nullptr) {
        auto peer_host = SockUtil::inet_ntoa(addr);
        auto peer_port = SockUtil::inet_port(addr);
        pair = std::make_shared<IceTransport::Pair>(socket, std::move(peer_host), peer_port);
    } else {
        pair = std::make_shared<IceTransport::Pair>(socket);
    }
    return inputSockData(buf, len, pair);
}

void WebRtcTransport::inputSockData(const char *buf, int len, const IceTransport::Pair::Ptr& pair) {
    // DebugL;
    // 0. 任何数据（含 STUN 保活）都刷新接收超时计时
    _recv_ticker.resetTime();
    // 1. STUN 消息或 TURN ChannelData 由 ICE agent 处理；中继数据解出后会经 onIceTransportRecvData 再次进入本函数
    if (_ice_agent->processSocketData((const uint8_t *)buf, len, pair)) {
        return;
    }
    // 2. DTLS 握手 / alert / application_data（SCTP）
    if (isDtls(buf)) {
        _dtls_transport->ProcessDtlsData((uint8_t *)buf, len);
        return;
    }
    // 3. RTP/RTCP 复用同一端口（RFC 5761 §4）：按第二字节的 PT 区分，64~95（即 RTCP 类型 192~223）为 RTCP，其余为 RTP
    if (isRtp(buf, len)) {
        // DTLS 未完成时没有 SRTP 密钥，无法解密，直接丢弃
        if (!_srtp_session_recv) {
            WarnL << "received rtp packet when dtls not completed from:" << pair->get_peer_ip();
            return;
        }
        // 原地解密，len 更新为去掉 SRTP auth tag 后的明文长度；解密/认证失败（含重放）则丢弃
        if (_srtp_session_recv->DecryptSrtp((uint8_t *)buf, &len)) {
            onRtp(buf, len, _ticker.createdTime());
        }
        return;
    }
    // 4. SRTCP：同样需要 DTLS 完成后才能解密
    if (isRtcp(buf, len)) {
        if (!_srtp_session_recv) {
            WarnL << "received rtcp packet when dtls not completed from:" << pair->get_peer_ip();
            return;
        }
        if (_srtp_session_recv->DecryptSrtcp((uint8_t *)buf, &len)) {
            onRtcp(buf, len);
        }
        return;
    }
    // 5. 其余无法识别的数据静默丢弃
}

void WebRtcTransport::sendRtpPacket(const char *buf, int len, bool flush, void *ctx) {
    // DTLS 未完成（无 SRTP 发送会话）时静默丢弃
    if (_srtp_session_send) {
        // 1. 拷贝到对象池缓冲，容量 = 原长 + SRTP trailer（auth tag 等）+ RTX OSN 2 字节，保证原地改写/加密不越界
        auto pkt = _packet_pool.obtain2();
        // 预留rtx加入的两个字节  [AUTO-TRANSLATED:d1eb5cd7]
        // Reserve two bytes for rtx joining
        pkt->setCapacity((size_t)len + SRTP_MAX_TRAILER_LEN + 2);
        memcpy(pkt->data(), buf, len);
        // 2. 子类改写包头（PT/SSRC/头扩展 id，重传包封装 RTX 时 len 增加 2）
        onBeforeEncryptRtp(pkt->data(), len, ctx);
        // 3. SRTP 原地加密（len 增加 auth tag 长度），成功后交给 ICE 发送
        if (_srtp_session_send->EncryptRtp(reinterpret_cast<uint8_t *>(pkt->data()), &len)) {
            pkt->setSize(len);
            onSendSockData(std::move(pkt), flush);
        }
    }
}

void WebRtcTransport::sendRtcpPacket(const char *buf, int len, bool flush, void *ctx) {
    // 流程同 sendRtpPacket：拷贝 → 子类改写 → SRTCP 加密（追加 E 标志 + SRTCP index + auth tag）→ 发送；DTLS 未完成时丢弃
    if (_srtp_session_send) {
        auto pkt = _packet_pool.obtain2();
        // 预留rtx加入的两个字节  [AUTO-TRANSLATED:d1eb5cd7]
        // Reserve two bytes for rtx joining
        pkt->setCapacity((size_t)len + SRTP_MAX_TRAILER_LEN + 2);
        memcpy(pkt->data(), buf, len);
        onBeforeEncryptRtcp(pkt->data(), len, ctx);
        if (_srtp_session_send->EncryptRtcp(reinterpret_cast<uint8_t *>(pkt->data()), &len)) {
            pkt->setSize(len);
            onSendSockData(std::move(pkt), flush);
        }
    }
}

///////////////////////////////////////////////////////////////////////////////////

void WebRtcTransportImp::onCreate() {
    // 1. 创建 ICE/DTLS，并自持有 + 注册到全局表（此后才能被 WebRtcSession 按 ufrag 找到）
    WebRtcTransport::onCreate();
    registerSelf();

    // 2. 媒体活跃度超时检测：每 timeoutSec/2 秒检查一次，_alive_ticker 超过 timeoutSec 秒未刷新则关闭。
    //    注意：触发关闭后定时器仍返回 true 继续运行，只要对象未被销毁，之后每个周期都会再次调用 onShutdown；
    //    且这里未像 getTimeOutSec() 那样处理配置为 0 的情况。
    weak_ptr<WebRtcTransportImp> weak_self = static_pointer_cast<WebRtcTransportImp>(shared_from_this());
    GET_CONFIG(float, timeoutSec, Rtc::kTimeOutSec);
    _timer = std::make_shared<Timer>(
        timeoutSec / 2,
        [weak_self]() {
            auto strong_self = weak_self.lock();
            if (!strong_self) {
                return false;
            }
            if (strong_self->_alive_ticker.elapsedTime() > timeoutSec * 1000) {
                strong_self->onShutdown(SockException(Err_timeout, "接受rtp/rtcp/datachannel超时"));
            }
            return true;
        },
        getPoller());

    // 3. TWCC 反馈包由 TwccContext 按收包情况生成，经此回调以 RTPFB 发出（_twcc_ctx 是成员，捕获 this 安全）
    _twcc_ctx.setOnSendTwccCB([this](uint32_t ssrc, string fci) { onSendTwcc(ssrc, fci); });
}

void WebRtcTransportImp::OnDtlsTransportApplicationDataReceived(const RTC::DtlsTransport *dtlsTransport, const uint8_t *data, size_t len) {
    WebRtcTransport::OnDtlsTransportApplicationDataReceived(dtlsTransport, data, len);
#ifdef ENABLE_SCTP
    // 纯 datachannel 连接没有 RTP/RTCP，需用 SCTP 数据刷新存活计时，否则会被超时定时器关闭
    if (_answer_sdp->isOnlyDatachannel()) {
        _alive_ticker.resetTime();
    }
#endif
}

WebRtcTransportImp::WebRtcTransportImp(const EventPoller::Ptr &poller) : WebRtcTransport(poller) {
    InfoL << getIdentifier();
}

WebRtcTransportImp::~WebRtcTransportImp() {
    InfoL << getIdentifier();
}

void WebRtcTransportImp::onDestory() {
    WebRtcTransport::onDestory();
    unregisterSelf();
}

void WebRtcTransportImp::onSendSockData(Buffer::Ptr buf, bool flush, const IceTransport::Pair::Ptr& pair) {
    return _ice_agent->sendSocketData(buf, pair, flush);
}

///////////////////////////////////////////////////////////////////
bool WebRtcTransportImp::canSendRtp(const RtcMedia& m) const {
    return (getRole() == WebRtcTransport::Role::PEER && m.direction == RtpDirection::sendonly)
            || (getRole() == WebRtcTransport::Role::CLIENT && m.direction == RtpDirection::recvonly)
            || (m.direction == RtpDirection::sendrecv);
}

bool WebRtcTransportImp::canRecvRtp(const RtcMedia& m) const {
    return (getRole() == WebRtcTransport::Role::PEER && m.direction == RtpDirection::recvonly)
            || (getRole() == WebRtcTransport::Role::CLIENT && m.direction == RtpDirection::sendonly)
            || (m.direction == RtpDirection::sendrecv);
}

bool WebRtcTransportImp::canSendRtp() const {
    for (auto &m : _answer_sdp->media) {
        if (canSendRtp(m)) {
            return true;
        }
    }
    return false;
}

bool WebRtcTransportImp::canRecvRtp() const {
    for (auto &m : _answer_sdp->media) {
        if (canRecvRtp(m)) {
            return true;
        }
    }
    return false;
}

void WebRtcTransportImp::onStartWebRTC() {
    // 获取ssrc和pt相关信息,届时收到rtp和rtcp时分别可以根据pt和ssrc找到相关的信息  [AUTO-TRANSLATED:39828247]
    // Get ssrc and pt related information, so that when receiving rtp and rtcp, you can find the relevant information according to pt and ssrc respectively
    for (auto &m_answer : _answer_sdp->media) {
        // datachannel 的 m-line 不涉及 RTP
        if (m_answer.type == TrackApplication) {
            continue;
        }
        // 1. 找到与该 answer m-line 对应的 offer m-line
        //    注意：当前实现只调用 getMediaByMid 按 mid 精确匹配，并没有"按类型回退"的逻辑，找不到时 CHECK 抛异常
        // 多mline场景按mid精确匹配offer/answer mline，匹配失败时回退按类型匹配(单mline兼容)
        auto m_offer = _offer_sdp->getMediaByMid(m_answer.mid);
        CHECK(m_offer, "got mline from offer sdp failed");

        // 2. 创建轨道：编码与本端发送 SSRC 取自 answer，对端 SSRC 取自 offer；plan/media 指针指向 _answer_sdp 内部
        auto track = std::make_shared<MediaTrack>();
        track->media = &m_answer;
        track->answer_ssrc_rtp = m_answer.getRtpSSRC();
        track->answer_ssrc_rtx = m_answer.getRtxSSRC();
        track->offer_ssrc_rtp = m_offer->getRtpSSRC();
        track->offer_ssrc_rtx = m_offer->getRtxSSRC();
        track->plan_rtp = &m_answer.plan[0];
        track->plan_rtx = m_answer.getRelatedRtxPlan(track->plan_rtp->pt);

        // 3. 发送方向：建立发送统计上下文，登记本端媒体/rtx SSRC → 轨道（用于处理对端 RR、NACK、XR）
        // rtp track type --> MediaTrack
        if (canSendRtp(m_answer)) {
            // 该类型的track 才支持发送  [AUTO-TRANSLATED:b7c1e631]
            // This type of track supports sending
            track->rtcp_context_send = std::make_shared<RtcpContextForSend>();

            // send ssrc --> MediaTrack
            if (track->answer_ssrc_rtp) {
                _ssrc_to_track_send[track->answer_ssrc_rtp] = track;
                InfoL << "register outgoing rtp stream: " << track->answer_ssrc_rtp << ", pt: " << (int)track->plan_rtp->pt << ", mid: " << track->media->mid << ", codec: " << track->plan_rtp->codec;
            }
            if (track->plan_rtx && track->answer_ssrc_rtx) {
                _ssrc_to_track_send[track->answer_ssrc_rtx] = track;
                InfoL << "register outgoing rtp stream: " << track->answer_ssrc_rtx << ", pt: " << (int)track->plan_rtx->pt << ", mid: " << track->media->mid << ", codec: " << track->plan_rtx->codec;
            }
        }

        // 4. 接收方向：建立 mid+pt → 包处理器的路由，以及对端 SSRC → 轨道的映射
        if (canRecvRtp(m_answer)) {
            // rtp pt --> MediaTrack
            _mid_to_track_recv[track->media->mid][track->plan_rtp->pt] = std::unique_ptr<WrappedMediaTrack>(new WrappedRtpTrack(track, *this));
            if (track->plan_rtx) {
                // rtx pt --> MediaTrack
                _mid_to_track_recv[track->media->mid][track->plan_rtx->pt] = std::unique_ptr<WrappedMediaTrack>(new WrappedRtxTrack(track, *this));
            }
            // red pt --> MediaTrack (RFC 2198 音频冗余编码FEC)
            auto plan_red = m_answer.getPlan("red");
            if (plan_red && m_answer.type == TrackAudio) {
                _mid_to_track_recv[track->media->mid][plan_red->pt] = std::unique_ptr<WrappedMediaTrack>(new WrappedRedTrack(track, *this));
            }

            // recv ssrc --> MediaTrack
            if (track->offer_ssrc_rtp) {
                _ssrc_to_track_recv[track->offer_ssrc_rtp] = track;
                InfoL << "register incoming rtp stream: " << track->offer_ssrc_rtp << ", pt: " << (int)track->plan_rtp->pt << ", mid: " << track->media->mid << ", codec: " << track->plan_rtp->codec;
            }
            if (track->plan_rtx && track->offer_ssrc_rtx) {
                _ssrc_to_track_recv[track->offer_ssrc_rtx] = track;
                InfoL << "register incoming rtp stream: " << track->offer_ssrc_rtx << ", pt: " << (int)track->plan_rtx->pt << ", mid: " << track->media->mid << ", codec: " << track->plan_rtx->codec;
            }

            // simulcast 收流ssrc到track/rid映射相关设置
            // 5. simulcast（RFC 8853）：offer 用 a=ssrc-group:SIM 列出各层 SSRC 时，按下标与 a=rid 对应；
            //    没有 rid（SDP munging 方式）时生成 "r0"/"r1"... 并写回 answer 的 rtp_rids
            size_t index = 0;
            for (auto &ssrc : m_offer->rtp_ssrc_sim) {
                // 记录ssrc对应的MediaTrack  [AUTO-TRANSLATED:8e344bc1]
                // Record the MediaTrack corresponding to ssrc
                if (ssrc.ssrc) {
                    _ssrc_to_track_recv[ssrc.ssrc] = track;
                    InfoL << "register incoming rtp simulcast stream: " << ssrc.ssrc << ", pt: " << (int)track->plan_rtp->pt << ", mid: " << track->media->mid << ", codec: " << track->plan_rtp->codec;
                }
                if (m_offer->rtp_rids.size() > index) {
                    // 支持firefox的simulcast, 提前映射好ssrc和rid的关系  [AUTO-TRANSLATED:86f3e5bf]
                    // Support firefox's simulcast, map the relationship between ssrc and rid in advance
                    _rtp_ext_ctx.setRid(ssrc.ssrc, m_offer->rtp_rids[index]);
                } else {
                    // SDP munging没有rid, 它通过group-ssrc:SIM给出ssrc列表;  [AUTO-TRANSLATED:d6cd0b5b]
                    // SDP munging does not have rid, it gives the ssrc list through group-ssrc:SIM;
                    // 系统又要有rid，这里手工生成rid，并为其绑定ssrc  [AUTO-TRANSLATED:f4988139]
                    // The system also needs a rid, so we manually generate a rid and bind it to the ssrc
                    std::string rid = "r" + std::to_string(index);
                    _rtp_ext_ctx.setRid(ssrc.ssrc, rid);
                    m_answer.rtp_rids.emplace_back(rid);
                    if (ssrc.rtx_ssrc) {
                        _rtp_ext_ctx.setRid(ssrc.rtx_ssrc, rid);
                    }
                }
                ++index;
            }
        }

        // 6. 登记该 m-line 的 a=extmap（BUNDLE 下各 m-line 共用同一个 _rtp_ext_ctx）
        // 记录rtp ext类型与id的关系，方便接收或发送rtp时修改rtp ext id  [AUTO-TRANSLATED:5736bd34]
        // Record the relationship between rtp ext type and id, which is convenient for modifying rtp ext id when receiving or sending rtp
        _rtp_ext_ctx.addExtMap(m_answer);
    }
}

void WebRtcTransportImp::onCheckAnswer(RtcSession &sdp) {
    // 注意：CLIENT 角色下 setAnswerSdp 也会走到这里，此时改写的是远端返回的 answer
    // 1. 改写每个 m-line 的 c= / a=rtcp 地址与端口，以及 o= 地址
    //    地址优先级：externIP 列表第一个 > 信令 Host IP > 自动获取的本机 IP；
    //    端口：被拒绝的 m-line（port 为 0）保持 0，否则优先 rtc.port，未开启 UDP 时用 rtc.tcpPort
    // 修改answer sdp的ip、端口信息  [AUTO-TRANSLATED:ff72ec1e]
    // Modify the ip and port information of the answer sdp
    GET_CONFIG_FUNC(std::vector<std::string>, extern_ips, Rtc::kExternIP, [](string str) {
        std::vector<std::string> ret;
        if (str.length()) {
            ret = split(str, ",");
        }
        translateIPFromEnv(ret);
        return ret;
    });
    for (auto &m : sdp.media) {
        m.addr.reset();
        m.addr.address = extern_ips.empty() ? _local_ip.empty() ? SockUtil::get_local_ip() : _local_ip : extern_ips[0];
        m.rtcp_addr.reset();
        m.rtcp_addr.address = m.addr.address;

        GET_CONFIG(uint16_t, udp_port, Rtc::kPort);
        GET_CONFIG(uint16_t, tcp_port, Rtc::kTcpPort);
        m.port = m.port ? (udp_port ? udp_port : tcp_port) : 0;
        if (m.type != TrackApplication) {
            m.rtcp_addr.port = m.port;
        }
        sdp.origin.address = m.addr.address;
    }

    // 2. 本端没有任何可发送的 m-line 时无需生成发送 SSRC
    if (!canSendRtp()) {
        // 设置我们发送的rtp的ssrc  [AUTO-TRANSLATED:3704484a]
        // Set the ssrc of the rtp we send
        return;
    }

    // 3. 为尚无 SSRC 的音视频 m-line 生成发送 SSRC（及 rtx SSRC）、cname、label、msid（RFC 5576 a=ssrc 属性）。
    //    SSRC = TrackType(视频0/音频1) + 1 + mline_index * 4，rtx = SSRC + 2：
    //    每条 m-line 占用 4 个连续值，媒体与 rtx SSRC 落在不同的模 4 余数上，因此多 m-line 时也不会冲突。
    //    注意：这里只判断了"整体是否可发送"，并未逐个判断 m-line 方向，本端只接收的 m-line 也会被写入 SSRC。
    uint32_t mline_index = 0;
    for (auto &m : sdp.media) {
        if (m.type == TrackApplication) {
            continue;
        }
        if (!m.rtp_rtx_ssrc.empty()) {
            // 已经生成了ssrc  [AUTO-TRANSLATED:5883cab8]
            // The ssrc has been generated
            ++mline_index;
            continue;
        }
        // 添加answer sdp的ssrc信息  [AUTO-TRANSLATED:ab4c3fad]
        // Add the ssrc information to the answer sdp
        m.rtp_rtx_ssrc.emplace_back();
        auto &ssrc = m.rtp_rtx_ssrc.back();
        // 发送的ssrc我们随便定义，因为在发送rtp时会修改为此值  [AUTO-TRANSLATED:ee8d77f0]
        // We can define the ssrc we send at will, because it will be modified to this value when sending rtp
        // 多mline场景下按mline索引错开，确保同类型多条mline的ssrc互不冲突
        ssrc.ssrc = m.type + RTP_SSRC_OFFSET + mline_index * 4;
        ssrc.cname = RTP_CNAME;
        ssrc.label = std::string(RTP_LABEL) + '-' + m.mid;
        ssrc.mslabel = std::string(RTP_MSLABEL);
        ssrc.msid = ssrc.mslabel + ' ' + ssrc.label;

        if (m.getRelatedRtxPlan(m.plan[0].pt)) {
            // rtx ssrc
            ssrc.rtx_ssrc = ssrc.ssrc + RTX_SSRC_OFFSET;
        }
        ++mline_index;
        InfoL << "register outgoing rtp stream: " << ssrc.ssrc << ", pt: " << (int)m.plan[0].pt << ", mid: " << m.mid << ", codec: " << m.plan[0].codec;
    }
}

void WebRtcTransportImp::onCheckSdp(SdpType type, RtcSession &sdp) {
    switch (type) {
    case SdpType::answer:
        onCheckAnswer(sdp);
        break;
    case SdpType::offer:
        break;
    default: /*不可达*/
        assert(0);
        break;
    }
}


void WebRtcTransportImp::onRtcConfigure(RtcConfigure &configure) const {
    WebRtcTransport::onRtcConfigure(configure);
    // 1. 信令参数（cand_udp / cand_tcp）指定了 candidate：只使用这些
    if (!_cands.empty()) {
        for (auto &cand : _cands) {
            configure.addCandidate(cand);
        }
        return;
    }

    // 2. 仅 WHEP_WHIP 信令在 answer 中直接携带服务端 candidate（WebSocket P2P 模式走 trickle）
    //P2P的不直接在answer中返回candication
    if (getSignalingProtocols() == SignalingProtocols::WHEP_WHIP) {

        GET_CONFIG(uint16_t, local_udp_port, Rtc::kPort);
        GET_CONFIG(uint16_t, local_tcp_port, Rtc::kTcpPort);
        // 添加接收端口candidate信息  [AUTO-TRANSLATED:cc9a6a90]
        // Add the receiving port candidate information
        GET_CONFIG_FUNC(std::vector<std::string>, extern_ips, Rtc::kExternIP, [](string str) {
            std::vector<std::string> ret;
            if (str.length()) {
                ret = split(str, ",");
            }
            translateIPFromEnv(ret);
            return ret;
        });
        if (extern_ips.empty()) {
            // 2.1 未配置 externIP：使用信令 Host IP（或本机 IP），UDP 优先级 120，TCP 为 115（优先 TCP 时 125）
            std::string local_ip = _local_ip.empty() ? SockUtil::get_local_ip() : _local_ip;
            if (local_udp_port) {
                configure.addCandidate(*makeIceCandidate(local_ip, local_udp_port, 120, "udp"));
            }
            if (local_tcp_port) {
                configure.addCandidate(*makeIceCandidate(local_ip, local_tcp_port, _preferred_tcp ? 125 : 115, "tcp"));
            }
        } else {
            // 2.2 配置了 N 个 externIP：按配置顺序优先级递减，第一个 IP 为 100 + 10N，之后每个减 10；
            //     同一 IP 的 TCP candidate 比 UDP 低 5（优先 TCP 时高 5）
            const uint32_t delta = 10;
            uint32_t priority = 100 + delta * extern_ips.size();
            for (auto ip : extern_ips) {
                if (local_udp_port) {
                    configure.addCandidate(*makeIceCandidate(ip, local_udp_port, priority, "udp"));
                }
                if (local_tcp_port) {
                    configure.addCandidate(*makeIceCandidate(ip, local_tcp_port, priority - (_preferred_tcp ? -5 : 5), "tcp"));
                }
                priority -= delta;
            }
        }
    }
}

void WebRtcTransportImp::setPreferredTcp(bool flag) {
    _preferred_tcp = flag;
}

void WebRtcTransportImp::setLocalIp(std::string local_ip) {
    _local_ip = std::move(local_ip);
}

void WebRtcTransportImp::setIceCandidate(vector<SdpAttrCandidate> cands) {
    _cands = std::move(cands);
}

void WebRtcTransportImp::setOriginRtpSdp(const std::string &origin_sdp) {
    // 1. 解析源流 SDP（失败抛异常），把所有音视频 m-line 的 extmap 合并到一个 RtpExtContext
    auto offer_sdp = std::make_shared<RtcSession>();
    offer_sdp->loadFrom(origin_sdp);
    auto origin_rtp_ext_ctx = std::make_shared<RtpExtContext>();
    for (auto &mline : offer_sdp->media) {
        if (mline.type == TrackApplication) {
            continue;
        }
        // 记录rtp ext类型与id的关系
        origin_rtp_ext_ctx->addExtMap(mline);
    }
    // 2. 所有发送轨道共享同一个源映射；发送前 onBeforeEncryptRtp 据此把扩展 id 改写为 answer 中的 id
    for (auto &pr : _ssrc_to_track_send) {
        pr.second->origin_rtp_ext_ctx = origin_rtp_ext_ctx;
    }
}

const RtpExtContext &WebRtcTransportImp::getExtContext() const {
    return _rtp_ext_ctx;
}

///////////////////////////////////////////////////////////////////

/**
 * @brief 接收方向单路 RTP 流（一个 track 的一个 rid）的处理器。
 *
 * 职责：
 *  - 继承 RtpTrackImp：校验 RTP、锁定 PT/SSRC、换算 NTP 时间戳，并用 PacketSortor 做 jitter buffer 排序，
 *    排序后通过 OnSorted 回调（WebRtcTransportImp::onSortedRtp）输出；
 *  - NackContext：根据 seq 空洞生成 Generic NACK（RFC 4585），并按 RTT 周期重发 NACK；
 *  - RtcpContextForRecv：统计接收情况，处理对端 SR，生成 RR，计算区间丢包率。
 *
 * 生命周期：由 WebRtcTransportImp::createRtpChannel 创建，以 shared_ptr 保存在 MediaTrack::rtp_channel /
 * rtp_channel_ssrc 中，随 MediaTrack 释放；NACK 重发定时任务以 weak_ptr 引用本对象。
 * 线程模型：只在 transport 的 poller 线程使用。
 */
class RtpChannel : public RtpTrackImp, public std::enable_shared_from_this<RtpChannel> {
public:
    /**
     * @brief 构造并按媒体类型设置 jitter buffer 参数。
     * @param type 媒体类型；视频使用 rtc.nackMaxSize / nackMaxMS（最大跳跃距离取 nackMaxSize/2），
     *        音频使用 rtc.jitterAudioMaxCache / jitterAudioMaxMS / jitterAudioMaxJump
     * @param poller 所属事件循环，用于 NACK 重发定时任务
     * @param cb 排序完成后的输出回调
     * @param on_nack 需要发送 NACK 时的回调（参数为已打包的 FCI）
     */
    RtpChannel(TrackType type, EventPoller::Ptr poller, RtpTrackImp::OnSorted cb, function<void(const FCI_NACK &nack)> on_nack) : _nack_ctx(type){
        _poller = std::move(poller);
        _on_nack = std::move(on_nack);
        setOnSorted(std::move(cb));
        // 设置jitter buffer参数  [AUTO-TRANSLATED:eede98b6]
        // Set jitter buffer parameters
        // setParams 参数依次为：最大缓存包数、最长缓存时间（ms）、seq 最大跳跃距离
        if (type == TrackVideo) {
            GET_CONFIG(uint32_t, nack_max_rtp, Rtc::kNackMaxSize);
            GET_CONFIG(uint32_t, nack_maxms, Rtc::kNackMaxMS);
            RtpTrackImp::setParams(nack_max_rtp, nack_maxms, nack_max_rtp / 2);
        } else {
            // 音频jitter buffer参数：最大排序缓存个数、最大延迟ms、最大跳跃rtp包数
            // Audio jitter buffer parameters: max sort cache, max latency ms, max rtp jump
            GET_CONFIG(uint32_t, audio_max_cache, Rtc::kJitterAudioMaxCache);
            GET_CONFIG(uint32_t, audio_max_ms, Rtc::kJitterAudioMaxMS);
            GET_CONFIG(uint32_t, audio_max_jump, Rtc::kJitterAudioMaxJump);
            RtpTrackImp::setParams(audio_max_cache, audio_max_ms, audio_max_jump);
        }
        // NACK 上下文是成员，回调捕获 this 安全
        _nack_ctx.setOnNack([this](const FCI_NACK &nack) { onNack(nack); });
    }

    /**
     * @brief 输入一个 RTP 包：校验并送入 jitter buffer 排序（可能同步触发排序输出回调），再更新 NACK 与接收统计。
     * @param type 媒体类型
     * @param sample_rate 时钟频率（Hz），为 0 时 RtpTrack 无法换算时间戳会直接丢弃
     * @param ptr RTP 包（不含 RTP over TCP 前缀）
     * @param len 包长，单位字节
     * @param is_rtx 是否为重传/冗余恢复出的包：仅用于清除对应 seq 的 NACK 状态，不计入 RR 统计
     * @return 解析出的 RtpPacket；PT/SSRC 不匹配、版本错误、超长等被丢弃时返回 nullptr
     * @warning 包长小于 12 字节或 payload 长度非法时 RtpTrack::inputRtp 会抛出 BadRtpException。
     */
    RtpPacket::Ptr inputRtp(TrackType type, int sample_rate, uint8_t *ptr, size_t len, bool is_rtx) {
        auto rtp = RtpTrack::inputRtp(type, sample_rate, ptr, len);
        if (!rtp) {
            return rtp;
        }
        auto seq = rtp->getSeq();
        _nack_ctx.received(seq, is_rtx);
        if (!is_rtx) {
            // 统计rtp接受情况，便于生成nack rtcp包  [AUTO-TRANSLATED:57e0f80d]
            // Statistics of rtp reception, which is convenient for generating nack rtcp packets
            _rtcp_context.onRtp(seq, rtp->getStamp(), rtp->ntp_stamp, sample_rate, len);
        }
        return rtp;
    }

    /**
     * @brief 处理对端发来的 SR（记录 LSR 与接收时刻，供 RR 计算 DLSR）。
     * @param sr RTCP SR 包（已转换为主机字节序）
     */
    void onRtcp(RtcpHeader *sr) {
        _rtcp_context.onRtcp(sr);
    }

    /**
     * @brief 生成一个针对本流的 RR（RFC 3550 §6.4.2）。
     * @param ssrc RR 中报告块所描述的媒体源 SSRC（调用方传入 rtp_channel_ssrc 的 key）
     * @return RR 包；RR 包头的 sender SSRC 取本流锁定的 SSRC（getSSRC()）
     */
    Buffer::Ptr createRtcpRR(uint32_t ssrc) {
        return _rtcp_context.createRtcpRR(ssrc, getSSRC());
    }

    /**
     * @brief 计算自上次调用以来的区间丢包率。
     * @return 丢包百分比（整数除法结果，0~100）；区间内无期望包时返回 -1
     * @note 会推进区间统计的基准，与 RR 使用的基准相互独立。
     */
    float getLossRate() {
        auto expected = _rtcp_context.getExpectedPacketsInterval();
        if (!expected) {
            return -1;
        }
        return _rtcp_context.getLostInterval() * 100 / expected;
    }

private:
    /**
     * @brief 启动 NACK 重发定时任务（已在运行则忽略）：首次 10ms 后执行，之后间隔为 reSendNack() 返回的 RTT（ms），
     *        没有待重传的 seq 时返回 0 结束任务。
     */
    void starNackTimer() {
        if (_delay_task) {
            return;
        }
        weak_ptr<RtpChannel> weak_self = shared_from_this();
        _delay_task = _poller->doDelayTask(10, [weak_self]() -> uint64_t {
            auto strong_self = weak_self.lock();
            if (!strong_self) {
                return 0;
            }
            auto ret = strong_self->_nack_ctx.reSendNack();
            if (!ret) {
                strong_self->_delay_task = nullptr;
            }
            return ret;
        });
    }

    /**
     * @brief NackContext 检测到丢包时的回调：立即发送一次 NACK，并确保重发定时任务在运行。
     * @param nack NACK FCI（PID + BLP）
     */
    void onNack(const FCI_NACK &nack) {
        _on_nack(nack);
        starNackTimer();
    }

private:
    NackContext _nack_ctx;                 ///< NACK 生成与重发状态（按 seq 记录丢包、重发次数与时间）
    RtcpContextForRecv _rtcp_context;      ///< 接收统计：期望/实际包数、jitter、SR 记录，用于 RR 与丢包率
    EventPoller::Ptr _poller;              ///< 所属事件循环，用于 NACK 重发定时任务
    EventPoller::DelayTask::Ptr _delay_task; ///< 正在运行的 NACK 重发定时任务，空表示未运行
    function<void(const FCI_NACK &nack)> _on_nack; ///< 发送 NACK 的回调（WebRtcTransportImp::onSendNack）
};

std::shared_ptr<RtpChannel> MediaTrack::getRtpChannel(uint32_t ssrc) const {
    auto it_chn = rtp_channel_ssrc.find(ssrc);
    if (it_chn == rtp_channel_ssrc.end()) {
        return nullptr;
    }
    return it_chn->second;
}

float WebRtcTransportImp::getLossRate(TrackType type) {
    // 遍历对端 SSRC，取第一个存在 RtpChannel 且媒体类型匹配的流（unordered_map 遍历顺序不确定，simulcast 时取哪一层不固定）
    for (auto &pr : _ssrc_to_track_recv) {
        auto ssrc = pr.first;
        auto &track = pr.second;
        auto rtp_chn = track->getRtpChannel(ssrc);
        if (rtp_chn) {
            if (track->media && type == track->media->type) {
                return rtp_chn->getLossRate();
            }
        }
    }
    return -1;
}

void WebRtcTransportImp::onRtcp(const char *buf, size_t len) {
    _bytes_usage += len;
    // 拆分复合 RTCP 包，各子包已转换为主机字节序
    auto rtcps = RtcpHeader::loadFromBytes((char *)buf, len);
    for (auto rtcp : rtcps) {
        switch ((RtcpType)rtcp->pt) {
        // 1. SR（RFC 3550 §6.4.1）：建立 RTP 时间戳与 NTP 时间的对应关系（音视频同步），并记录供 RR 计算 DLSR
        case RtcpType::RTCP_SR: {
            _alive_ticker.resetTime();
            // 对方汇报rtp发送情况  [AUTO-TRANSLATED:1389b0c8]
            // The other party reports the rtp sending situation
            RtcpSR *sr = (RtcpSR *)rtcp;
            auto it = _ssrc_to_track_recv.find(sr->ssrc);
            if (it != _ssrc_to_track_recv.end()) {
                auto &track = it->second;
                auto rtp_chn = track->getRtpChannel(sr->ssrc);
                if (!rtp_chn) {
                    WarnL << "未识别的sr rtcp包:" << rtcp->dumpString();
                } else {
                    // 设置rtp时间戳与ntp时间戳的对应关系  [AUTO-TRANSLATED:e92f4749]
                    // Set the correspondence between rtp timestamp and ntp timestamp
                    rtp_chn->setNtpStamp(sr->rtpts, sr->getNtpUnixStampMS());
                    rtp_chn->onRtcp(sr);
                }
            } else {
                WarnL << "未识别的sr rtcp包:" << rtcp->dumpString();
            }
            break;
        }
        // 2. RR（RFC 3550 §6.4.2）：对端反馈我方发送流的接收质量；按 report block 的 ssrc 找到我方发送 track 交给 RtcpContext 计算 RTT/丢包
        case RtcpType::RTCP_RR: {
            _alive_ticker.resetTime();
            // 对方汇报rtp接收情况  [AUTO-TRANSLATED:77f50a28]
            // The other party reports the rtp receiving situation
            RtcpRR *rr = (RtcpRR *)rtcp;
            for (auto item : rr->getItemList()) {
                auto it = _ssrc_to_track_send.find(item->ssrc);
                if (it != _ssrc_to_track_send.end()) {
                    auto &track = it->second;
                    if (!track->rtcp_context_send) {
                        WarnL << "track is recvonly: " << track->media->mid;
                    } else {
                        track->rtcp_context_send->onRtcp(rtcp);
                    }
                } else {
                    WarnL << "未识别的rr rtcp包:" << rtcp->dumpString();
                }
            }
            break;
        }
        // 3. BYE（RFC 3550 §6.6）：从收/发两张 SSRC 映射表中移除对应条目（RtpChannel 等对象随 MediaTrack 保留），再通知子类
        case RtcpType::RTCP_BYE: {
            // 对方汇报停止发送rtp  [AUTO-TRANSLATED:96ad0cf3]
            // The other party reports the stop sending rtp
            RtcpBye *bye = (RtcpBye *)rtcp;
            for (auto ssrc : bye->getSSRC()) {
                {
                    auto it = _ssrc_to_track_recv.find(*ssrc);
                    if (it != _ssrc_to_track_recv.end()) {
                        _ssrc_to_track_recv.erase(it);
                    }
                }
                {
                    auto it = _ssrc_to_track_send.find(*ssrc);
                    if (it != _ssrc_to_track_send.end()) {
                        _ssrc_to_track_send.erase(it);
                    }
                }
            }
            onRtcpBye();
            // bye 会在 sender audio track mute 时出现, 因此不能作为 shutdown 的依据  [AUTO-TRANSLATED:d9fdfaac]
            // Bye will appear when the sender audio track is muted, so it cannot be used as the basis for shutdown
            break;
        }
        // 4. 反馈报文（RFC 4585）：PSFB（PLI/FIR/REMB 等）在本类直接忽略，由子类（如 WebRtcPlayer）自行覆写处理
        case RtcpType::RTCP_PSFB:
        case RtcpType::RTCP_RTPFB: {
            if ((RtcpType)rtcp->pt == RtcpType::RTCP_PSFB) {
                break;
            }
            // RTPFB
            // FMT 字段复用 RTCP 头的 report_count 位
            switch ((RTPFBType)rtcp->report_count) {
            // 4.1 Generic NACK（RFC 4585 §6.2.1）：按 media ssrc 找到发送 track，从其 NackList 缓存中取出被请求的包重传
            case RTPFBType::RTCP_RTPFB_NACK: {
                RtcpFB *fb = (RtcpFB *)rtcp;
                auto it = _ssrc_to_track_send.find(fb->ssrc_media);
                if (it == _ssrc_to_track_send.end()) {
                    // 用 break 而非 return：只跳过当前子包，复合包中后续的 RTCP 子包继续处理
                    WarnL << "未识别的 rtcp包:" << rtcp->dumpString();
                    break;
                }
                auto &track = it->second;
                auto &fci = fb->getFci<FCI_NACK>();
                track->nack_list.forEach(fci, [&](const RtpPacket::Ptr &rtp) {
                    // rtp重传  [AUTO-TRANSLATED:62a37e46]
                    // rtp retransmission
                    onSendRtp(rtp, true, true, track.get());
                });
                break;
            }
            default:
                break;
            }
            break;
        }
        // 5. XR（RFC 3611）：只处理 RRTR 块（BT=4），以 DLRR 块应答，使对端（作为接收方）也能计算 RTT
        case RtcpType::RTCP_XR: {
            RtcpXRRRTR *xr = (RtcpXRRRTR *)rtcp;
            if (xr->bt != 4) {
                break;
            }
            auto it = _ssrc_to_track_send.find(xr->ssrc);
            if (it == _ssrc_to_track_send.end()) {
                // 同 NACK 分支：用 break 只跳过当前子包，不丢弃复合包中剩余的子包
                WarnL << "未识别的 rtcp包:" << rtcp->dumpString();
                break;
            }
            auto &track = it->second;
            if (!track->rtcp_context_send) {
                WarnL << "track is recvonly: " << track->media->mid;
                break;
            }
            track->rtcp_context_send->onRtcp(rtcp);
            auto xrdlrr = track->rtcp_context_send->createRtcpXRDLRR(track->answer_ssrc_rtp, track->answer_ssrc_rtp);
            sendRtcpPacket(xrdlrr->data(), xrdlrr->size(), true);
            break;
        }
        default:
            break;
        }
    }
}

///////////////////////////////////////////////////////////////////

void WebRtcTransportImp::createRtpChannel(const string &rid, uint32_t ssrc, const MediaTrack::Ptr &track) {
    // 1. 以 rid 为 key 在 track 中占位（非 simulcast 时 rid 为空串）
    // rid --> RtpReceiverImp
    auto &ref = track->rtp_channel[rid];
    weak_ptr<WebRtcTransportImp> weak_self = static_pointer_cast<WebRtcTransportImp>(shared_from_this());
    // 使用 weak_ptr 捕获 track，打破 MediaTrack <-> RtpChannel 的循环引用：
    // MediaTrack 通过 rtp_channel/rtp_channel_ssrc 强引用 RtpChannel，
    // 若回调再强引用 track，则两者引用计数永不归零，导致内存泄漏。
    weak_ptr<MediaTrack> weak_track = track;
    // 2. 创建 RtpChannel：排序后输出回调 -> onSortedRtp；需要请求重传时回调 -> onSendNack
    //    注意排序回调捕获的是裸 this（由 RtpChannel 同步触发，生命周期受 transport 持有 track 保证）
    ref = std::make_shared<RtpChannel>(track->media->type,
        getPoller(), [weak_track, this, rid](RtpPacket::Ptr rtp) mutable {
            if (auto track = weak_track.lock()) {
                onSortedRtp(*track, rid, std::move(rtp));
            }
        },
        [weak_track, weak_self, ssrc](const FCI_NACK &nack) mutable {
            // nack发送可能由定时器异步触发  [AUTO-TRANSLATED:186d6723]
            // Nack sending may be triggered asynchronously by a timer
            auto strong_self = weak_self.lock();
            auto track = weak_track.lock();
            if (strong_self && track) {
                strong_self->onSendNack(*track, nack, ssrc);
            }
        });
    // 3. 同时建立 ssrc -> RtpChannel 索引，用于定时生成 RR
    track->rtp_channel_ssrc[ssrc] = ref;
}

void WebRtcTransportImp::updateTicker() {
    _alive_ticker.resetTime();
}

void WebRtcTransportImp::onRtp(const char *buf, size_t len, uint64_t stamp_ms) {
    _bytes_usage += len;
    _alive_ticker.resetTime();

    // 1. 解析 RTP 头扩展（mid / rid / transport-cc 等，按 SDP extmap 协商的 id 识别）
    string mid;
    RtpHeader *rtp = (RtpHeader *)buf;
    auto ssrc = ntohl(rtp->ssrc);
    _rtp_ext_ctx.parseRtpExt(rtp, len);

    auto &ext_mid = _rtp_ext_ctx.getRtpExt(RtpExtType::sdes_mid);
    auto &ext_twcc = _rtp_ext_ctx.getRtpExt(RtpExtType::transport_cc);
    // 2. 携带 transport-wide seq 时记录到达时间，供 TwccContext 生成 TWCC 反馈
    if (ext_twcc) {
        _twcc_ctx.onRtp(ssrc, ext_twcc.getTransportCCSeq(), stamp_ms);
    }

    // 3. 确定该包所属的 m-line（mid），优先级：mid 扩展 > 已注册 ssrc > 遍历所有 m-line 按 pt 匹配（取第一个可接收的）
    if (ext_mid) {
        // got mid from rtp ext
        mid = ext_mid.getSdesMid();
        // 清除mid，因为原始mid和目标mid可能不一致，原始rtp包可能也放不下目标mid
        const_cast<RtpExt&>(ext_mid).clearExt();
    } else {
        auto it = _ssrc_to_track_recv.find(ssrc);
        if (it == _ssrc_to_track_recv.end()) {
            for (auto &pr : _mid_to_track_recv) {
                auto it2 = pr.second.find(rtp->pt);
                if (it2 != pr.second.end() && canRecvRtp(*(it2->second->track->media))) {
                    // got mid by pt
                    mid = pr.first;
                    break;
                }
            }
            if (mid.empty()) {
                WarnL << "mid ext not found: " << rtp->dumpString(len);
                return;
            }
        } else {
            // got mid by ssrc
            mid = it->second->media->mid;
        }
    }

    // 4. 按 mid + pt 找到 WrappedMediaTrack（普通 RTP / RTX / RED 各自对应不同的包装类型）
    auto it_pt = _mid_to_track_recv.find(mid);
    if (it_pt == _mid_to_track_recv.end()) {
        WarnL << "mid not existed: " << mid << ", rtp: " << rtp->dumpString(len);
        return;
    }
    auto it_track = it_pt->second.find(rtp->pt);
    if (it_track == it_pt->second.end()) {
        WarnL << "pt not existed, mid: " << mid << ", rtp: " << rtp->dumpString(len);
        return;
    }
    auto &track = it_track->second;
    // 5. 首次见到该 ssrc 时登记 ssrc -> MediaTrack 映射（RTX 的 ssrc 也会登记到同一 MediaTrack）
    auto &m_track = _ssrc_to_track_recv[ssrc];
    if (!m_track) {
        // 建立ssrc到MediaTrack的映射
        m_track = track->track;
        InfoL << "register incoming rtp stream: " << ssrc << ", pt: " << (int)rtp->pt << ", mid: " << mid << ", rid: " << _rtp_ext_ctx.getRid() << ", codec: " << m_track->plan_rtp->codec;
    }
    // 6. 交给包装 track 处理（解 RTX / 拆 RED / 送入 RtpChannel 排序）
    // 如果是rtx包，会移动rtp payload
    track->inputRtp(buf, len, stamp_ms, rtp, _rtp_ext_ctx.getRid());

    // 7. 每个 MediaTrack 每 5000ms 为其下所有接收 ssrc 发送一次 RR（由收包驱动，无包时不发）
    if (m_track->rtcp_rr_send_ticker.elapsedTime() > 5000) {
        m_track->rtcp_rr_send_ticker.resetTime();
        for (auto &pr : m_track->rtp_channel_ssrc) {
            auto rr = pr.second->createRtcpRR(pr.first);
            if (rr && rr->size() > 0) {
                sendRtcpPacket(rr->data(), rr->size(), true);
            }
        }
    }
}

void WrappedRtpTrack::inputRtp(const char *buf, size_t len, uint64_t stamp_ms, RtpHeader *rtp, const std::string &rid) {
#if 0
    auto seq = ntohs(rtp->seq);
    if (track->media->type == TrackVideo && seq % 100 == 0) {
        // 此处模拟接受丢包  [AUTO-TRANSLATED:7e8c2e5c]
        // Simulate packet loss here
        return;
    }
#endif

    auto ssrc = ntohl(rtp->ssrc);
    // 每个 rid 首包到达时懒创建 RtpChannel（ref 为 map 内引用，创建后即非空）
    auto &ref = track->rtp_channel[rid];
    if (!ref) {
        _transport.createRtpChannel(rid, ssrc, track);
    }
    // 解析并排序rtp  [AUTO-TRANSLATED:d382b65d]
    // Parse and sort rtp
    ref->inputRtp(track->media->type, track->plan_rtp->sample_rate, (uint8_t *)buf, len, false);
}

void WrappedRtxTrack::inputRtp(const char *buf, size_t len, uint64_t stamp_ms, RtpHeader *rtp, const std::string &rid) {
    // 1. RTX 只能还原到已存在的主流 RtpChannel（需借用其 SSRC），不存在时丢弃，仅首次告警
    auto &ref = track->rtp_channel[rid];
    if (!ref) {
        // 再接收到对应的rtp前，丢弃rtx包  [AUTO-TRANSLATED:d4ca6d69]
        // Discard rtx packets before receiving the corresponding rtp
        if (waring) {
            waring = false;
            WarnL << "unknown rtx rtp, rid:" << rid << ", codec:" << track->plan_rtp->codec
                  << ", rtp:" << rtp->dumpString(len);
        }
        return;
    }

    // 这里是rtx重传包  [AUTO-TRANSLATED:6efd3766]
    // This is the rtx retransmission packet
    //  https://datatracker.ietf.org/doc/html/rfc4588#section-4
    auto payload = rtp->getPayloadData();
    auto size = rtp->getPayloadSize(len);
    if (size < 2) {
        return;
    }

    // 前两个字节是原始的rtp的seq  [AUTO-TRANSLATED:c57ff92d]
    // The first two bytes are the original rtp seq
    auto origin_seq = payload[0] << 8 | payload[1];
    // 2. 原地改写头部为主流的 pt/seq/ssrc（timestamp 与原包一致，RFC 4588 规定无需改动）
    // rtx 转换为 rtp  [AUTO-TRANSLATED:be27f61b]
    // rtx converted to rtp
    rtp->pt = track->plan_rtp->pt;
    rtp->seq = htons(origin_seq);
    rtp->ssrc = htonl(ref->getSSRC());

    // 3. 把 RTP 头（含 CSRC/扩展）整体后移 2 字节覆盖 OSN，起始地址后移 2 字节，得到与原始包等价的 RTP
    //    注意：若带 padding，padding 长度仍以包尾字节为准，不受影响
    memmove((uint8_t *)buf + 2, buf, payload - (uint8_t *)buf);
    buf += 2;
    len -= 2;
    // 4. 以 is_rtx=true 送入主流 RtpChannel 排序
    ref->inputRtp(track->media->type, track->plan_rtp->sample_rate, (uint8_t *)buf, len, true);
}

// RFC 2198: RTP Payload for Redundant Audio Data
// RED header format (non-last block):
//  0                   1                   2                   3
//  0 1 2 3 4 5 6 7 8 9 0 1 2 3 4 5 6 7 8 9 0 1 2 3 4 5 6 7 8 9 0 1
// +-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+
// |1|   block PT  |  timestamp offset         |   block length    |
// +-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+
// last block header (1 byte):
// |0|   block PT  |
void WrappedRedTrack::inputRtp(const char *buf, size_t len, uint64_t stamp_ms, RtpHeader *rtp, const std::string &rid) {
    auto &ref = track->rtp_channel[rid];
    if (!ref) {
        _transport.createRtpChannel(rid, ntohl(rtp->ssrc), track);
    }

    // 解析RED块头，提取主块和冗余块
    // RFC 2198: payload = [RED headers...] [block data...]
    auto *payload = rtp->getPayloadData();
    auto payload_size = rtp->getPayloadSize(len);
    if (payload_size == 0) {
        return;
    }

    // 解析所有块头，最后一个块头只有1字节（F=0）
    /// 单个 RED 块头解析结果（RFC 2198 §3）
    struct RedBlockInfo {
        uint8_t pt;                 ///< 块内载荷的 payload type（7 bit）
        uint16_t timestamp_offset; // 仅冗余块有效
        uint16_t block_len;        // 仅冗余块有效；主块长度为剩余payload
        bool is_primary;            ///< true 表示最后一个块（F=0），即主块
    };

    std::vector<RedBlockInfo> blocks;
    const uint8_t *p = payload;
    const uint8_t *payload_end = payload + payload_size;

    // 1. 解析块头：F=1 为 4 字节冗余块头，F=0 为 1 字节主块头且为最后一个；头部被截断时提前结束
    // 解析块头
    while (p < payload_end) {
        RedBlockInfo info;
        if ((*p & 0x80) == 0) {
            // F=0，最后一个块（主块），只有1字节头
            info.pt = *p & 0x7F;
            info.timestamp_offset = 0;
            info.block_len = 0; // 将在之后计算
            info.is_primary = true;
            p++;
            blocks.push_back(info);
            break;
        } else {
            // F=1，冗余块，4字节头
            if (p + 4 > payload_end) {
                break;
            }
            info.pt = *p & 0x7F;
            info.timestamp_offset = (((uint16_t)(p[1] & 0xFF) << 6) | ((p[2] >> 2) & 0x3F));
            info.block_len = (((uint16_t)(p[2] & 0x03) << 8) | p[3]);
            info.is_primary = false;
            p += 4;
            blocks.push_back(info);
        }
    }

    if (blocks.empty()) {
        return;
    }

    // p 现在指向数据区起始
    const uint8_t *data_ptr = p;

    // 2. 校验冗余块长度之和不超过数据区；越界时把整包 pt 改回主编码 pt 原样送入（此时载荷仍含 RED 头，解码可能出错）
    // 计算主块长度（数据区剩余字节）
    size_t redundant_total = 0;
    for (auto &b : blocks) {
        if (!b.is_primary) {
            redundant_total += b.block_len;
        }
    }
    if (data_ptr + redundant_total > payload_end) {
        // 数据区不足，退回到原始RTP pt直接处理
        rtp->pt = track->plan_rtp->pt;
        ref->inputRtp(track->media->type, track->plan_rtp->sample_rate, (uint8_t *)buf, len, false);
        return;
    }

    // 复用一个栈上缓冲区，将冗余/主块重新包装成独立RTP包
    // 策略：先处理冗余块（历史帧），再处理主块（当前帧）
    // 为保证RtpChannel能正确排序，冗余块以is_rtx=true传入（不重置nack）
    const uint8_t *block_data = data_ptr;
    uint32_t primary_ts = ntohl(rtp->stamp);

    // 构造一个临时RTP缓冲区（复用原包头部）
    // 最大音频块不超过1500字节，使用栈缓冲足够
    static const size_t kMaxAudioFrameSize = 1500;
    uint8_t tmp_buf[sizeof(RtpHeader) + kMaxAudioFrameSize];
    size_t header_size = (uint8_t *)payload - (uint8_t *)rtp; // RTP固定头 + 扩展头

    // 3. 依次把每个块拆成独立 RTP 包送入 RtpChannel
    //    注意：所有拆出的包共用 RED 包的 seq，排序器可能把后到的主块视为重复/回退包丢弃；
    //    且只清除了 X 位，CC（CSRC 数）与 P（padding）位未清除，header_size 也可能大于 sizeof(RtpHeader)
    for (auto &b : blocks) {
        // 主块长度 = 数据区剩余全部字节（含可能的 padding）
        size_t block_data_len = b.is_primary ? (size_t)(payload_end - block_data) : b.block_len;

        if (block_data_len == 0 || block_data_len > kMaxAudioFrameSize) {
            block_data += block_data_len;
            continue;
        }
        if (header_size + block_data_len > sizeof(tmp_buf)) {
            block_data += block_data_len;
            continue;
        }

        // 复制RTP头
        memcpy(tmp_buf, rtp, header_size);
        auto *fake_rtp = (RtpHeader *)tmp_buf;
        fake_rtp->pt = b.pt;
        if (!b.is_primary) {
            // 冗余块时间戳 = 主块时间戳 - offset
            uint32_t redundant_ts = primary_ts - b.timestamp_offset;
            fake_rtp->stamp = htonl(redundant_ts);
        }
        // 清除扩展头标志，避免解析错误
        fake_rtp->ext = 0;
        size_t fake_header_size = sizeof(RtpHeader); // 去掉扩展头后的纯头大小

        memcpy(tmp_buf + fake_header_size, block_data, block_data_len);
        size_t fake_len = fake_header_size + block_data_len;

        // 冗余块作为重传包传入（is_rtx=true跳过nack统计）
        ref->inputRtp(track->media->type, track->plan_rtp->sample_rate,
                      tmp_buf, fake_len, !b.is_primary);

        block_data += block_data_len;
    }
}

void WebRtcTransportImp::onSendNack(MediaTrack &track, const FCI_NACK &nack, uint32_t ssrc) {
    // Generic NACK（RFC 4585 §6.2.1）：sender ssrc 用我方 answer 中该 track 的 ssrc，media ssrc 为丢包流的 ssrc
    auto rtcp = RtcpFB::create(RTPFBType::RTCP_RTPFB_NACK, &nack, FCI_NACK::kSize);
    rtcp->ssrc = htonl(track.answer_ssrc_rtp);
    rtcp->ssrc_media = htonl(ssrc);
    sendRtcpPacket((char *)rtcp.get(), rtcp->getSize(), true);
}

void WebRtcTransportImp::onSendTwcc(uint32_t ssrc, const string &twcc_fci) {
    // TWCC 反馈（RTPFB FMT=15）：sender ssrc 填 0，media ssrc 为 TwccContext 记录的最近 ssrc
    auto rtcp = RtcpFB::create(RTPFBType::RTCP_RTPFB_TWCC, twcc_fci.data(), twcc_fci.size());
    rtcp->ssrc = htonl(0);
    rtcp->ssrc_media = htonl(ssrc);
    sendRtcpPacket((char *)rtcp.get(), rtcp->getSize(), true);
}

///////////////////////////////////////////////////////////////////

void WebRtcTransportImp::onSortedRtp(MediaTrack &track, const string &rid, RtpPacket::Ptr rtp) {
    // 1. 视频 track 每 2000ms 对其所有接收 ssrc 发送 PLI；_remb_bitrate 首次（-1）从配置加载，
    //    非 0 且对端支持 goog-remb 时一并发送 REMB 限制码率（单位 bps）
    if (track.media->type == TrackVideo && track.pli_ticker.elapsedTime() > 2000) {
        // 定期发送pli请求关键帧，方便非rtc等协议  [AUTO-TRANSLATED:b992f020]
        // Regularly send pli requests for key frames, which is convenient for non-rtc protocols
        track.pli_ticker.resetTime();
        for (auto &pr : track.rtp_channel_ssrc) {
            sendRtcpPli(pr.first);

            if (_remb_bitrate == -1) {
                // 开启remb，则发送remb包调节比特率  [AUTO-TRANSLATED:20e98cea]
                // If remb is enabled, send remb packets to adjust the bitrate
                GET_CONFIG(size_t, remb_bit_rate, Rtc::kRembBitRate);
                _remb_bitrate = remb_bit_rate;
            }
            if (_remb_bitrate && _answer_sdp->supportRtcpFb(SdpConst::kRembRtcpFb)) {
                sendRtcpRemb(pr.first, _remb_bitrate);
            }
        }
    }

    // 2. 交给子类（推流端解复用、对讲等）处理已排序的 RTP
    onRecvRtp(track, rid, std::move(rtp));
}

///////////////////////////////////////////////////////////////////

void WebRtcTransportImp::clearSendRtpMap() {
    // 清空源流 track 绑定，并让每个发送 track 进入“待切换”状态，以便切源后 seq/ts 连续
    _send_rtp_map.clear();
    for (auto &pr : _ssrc_to_track_send) {
        if (!pr.second->rtp_id.empty()) {
            pr.second->rtp_id.clear();
            // 显式通知校正器：该 track 与旧源流的绑定已解除，下一次绑定的源流视为“源切换”。
            // 此处仅置位切换信号，seq/ts 固定映射偏移会在切换后第一个包到达时重算
            // （那时才同时具备上次输出值与新源流首包原始值）。
            pr.second->switch_corrector.onSourceSwitch();
        }
        pr.second->origin_rtp_ext_ctx = nullptr;
    }
}

Json::Value WebRtcTransportImp::getSendTrackInfoList() const {
    Json::Value result(Json::arrayValue);
    for (const auto &pr : _send_rtp_map) {
        const auto &track = pr.second;
        Json::Value item;
        item["ssrc"] = track->answer_ssrc_rtp;
        item["mid"] = track->media ? track->media->mid : "";
        item["rtp_id"] = track->rtp_id;
        if (track->rtcp_context_send) {
            item["bytes"] = (Json::UInt64)track->rtcp_context_send->getBytes();
            item["packets"] = (Json::UInt64)track->rtcp_context_send->getPackets();
            item["last_rtp_stamp"] = track->rtcp_context_send->getLastRtpStamp();
            item["last_ntp_stamp_ms"] = (Json::UInt64)track->rtcp_context_send->getLastNtpStampMs();
        } else {
            item["bytes"] = (Json::UInt64)0;
            item["packets"] = (Json::UInt64)0;
            item["last_rtp_stamp"] = (uint32_t)0;
            item["last_ntp_stamp_ms"] = (Json::UInt64)0;
        }
        result.append(std::move(item));
    }
    return result;
}

void WebRtcTransportImp::onSendRtp(const RtpPacket::Ptr &rtp_in, bool flush, bool rtx, MediaTrack *track, const RtpExtContext *ext_ctx, const std::string *rtp_id, const std::string *bind_mid) {
    auto rtp = rtp_in;
    // 1. 未指定 track 时按源流标识（rtp_id，缺省用源 ssrc 的 4 字节原始内存）查找绑定；
    //    尚未绑定则选第一个同媒体类型、未被占用（rtp_id 为空）且 mid 匹配（若指定 bind_mid）的发送 track 进行绑定
    if (!track) {
        auto ssrc = rtp->getSSRC();
        std::string ssrc_str;
        if (rtp_id) {
            ssrc_str = *rtp_id;
        } else {
            ssrc_str.assign((char *)&ssrc, sizeof(ssrc));
        }
        auto it = _send_rtp_map.find(ssrc_str);
        if (it != _send_rtp_map.end()) {
            track = it->second.get();
        } else {
            for (auto &pr : _ssrc_to_track_send) {
                auto &m_track = pr.second;
                if (m_track->media->type != rtp->type || !m_track->rtp_id.empty()) {
                    continue;
                }
                if (bind_mid && !bind_mid->empty() && m_track->media->mid != *bind_mid) {
                    // mid不匹配
                    continue;
                }
                // 注意：rtp_id 为空时 map key 是 ssrc 的原始字节，而 track->rtp_id 记录的是十进制字符串，两者形式不同
                m_track->rtp_id = rtp_id ? *rtp_id : std::to_string(ssrc);
                if (ext_ctx) {
                    m_track->origin_rtp_ext_ctx = std::make_shared<RtpExtContext>(*ext_ctx);
                }
                track = m_track.get();
                _send_rtp_map.emplace(ssrc_str, m_track);
                InfoL << "send ssrc: " << m_track->rtp_id << " mapped to track: " << track->answer_ssrc_rtp << ", mid: " << track->media->mid << ", codec: " << track->plan_rtp->codec;
                break;
            }
        }
    }
    // 2. 无可用 track 或 track 不可发送（recvonly，无 rtcp_context_send）时丢弃
    if (!track) {
        // 忽略，对方不支持该编码类型  [AUTO-TRANSLATED:498ee936]
        // Ignore, the other party does not support this encoding type
        return;
    }
    if (!track->rtcp_context_send) {
        WarnL << "track is recvonly: " << track->media->mid;
        return;
    }

    // 3. 非重传包：seq/ts 源切换校正 -> 发送统计（供 SR）-> 存入 NackList 以备重传
    if (!rtx) {
        // RTP seq/timestamp 源切换校正：
        // 同一输出 track（MID）可能先后复用多个上游源流，各源流 seq/ts 独立编号，
        // 直接转发会让接收端 jitter buffer 误判丢包或卡帧。源切换由 clearSendRtpMap
        // 显式触发（switch_corrector.onSourceSwitch）：切换后据上次输出值重算固定偏移，
        // 未切换时偏移恒定，输出 = 输入 + 偏移，完整保留源流内部 seq/ts 相对变化。
        // 注意：RTX 重传包来自 nack_list，已携带校正后的 seq/ts，不能再次校正，
        //       否则会重复叠加偏移并破坏 OSN 与接收端已见 seq 的一致性，故仅对非 RTX 处理。
        auto seq = rtp->getSeq();
        auto stamp = rtp->getStamp();
        bool first_pkt = !track->switch_corrector.isInitialized();
        // 源切换：已建立基准（非首包）且收到 clearSendRtpMap 的切换信号，本包将重算固定偏移
        bool source_switch = !first_pkt && track->switch_corrector.isSwitchPending();

        uint16_t corrected_seq = seq;
        uint32_t corrected_stamp = stamp;
        track->switch_corrector.input(seq, stamp, corrected_seq, corrected_stamp);

        // 诊断日志：仅在“源切换”重算偏移时打印（首包偏移为 0、无实际校正，不打印以免噪声）
        if (source_switch) {
            InfoL << "[mid=" << track->media->mid << "] source_switch"
                  << " rtp_id=" << track->rtp_id << " seq=" << seq << "->" << corrected_seq
                  << " stamp=" << stamp << "->" << corrected_stamp;
        }

        // 仅在 seq 或 timestamp 确实被修改时才克隆包（避免污染共享的 rtp_in）
        if (corrected_seq != seq || corrected_stamp != stamp) {
            // 这里拷贝rtp 原因是onSendRtp发送rtp时，可能mid随时切换不同的rtp流，内部会修改seq/ts，
            // 会导致seq/ts互相干扰；但是这样比较影响性能
            auto copy = RtpPacket::create();
            copy->clone(*rtp);
            rtp = std::move(copy);
            // 应用固定映射偏移（未改变的一侧回写原值，等价于保持不变）
            rtp->getHeader()->seq = htons(corrected_seq);
            rtp->getHeader()->stamp = htonl(corrected_stamp);
        }

        // 统计rtp发送情况，好做sr汇报  [AUTO-TRANSLATED:142028b2]
        // Statistics of RTP sending, for SR reporting
        track->rtcp_context_send->onRtp(
            rtp->getSeq(), rtp->getStamp(), rtp->ntp_stamp, rtp->sample_rate,
            rtp->size() - RtpPacket::kRtpTcpHeaderSize);
        track->nack_list.pushBack(rtp);
#if 0
        // 此处模拟发送丢包  [AUTO-TRANSLATED:9612f08e]
        // Simulate packet loss here
        if (rtp->type == TrackVideo && rtp->getSeq() % 100 == 0) {
            return;
        }
#endif
    } else {
        // 发送rtx重传包  [AUTO-TRANSLATED:ae60e1fd]
        // Send RTX retransmission packets
        // TraceL << "send rtx rtp:" << rtp->getSeq();
    }
    // 4. 跳过 4 字节 RTP-over-TCP 头发送；ctx 透传给 onBeforeEncryptRtp，在拷贝后的缓冲上改写 pt/ssrc/扩展
    pair<bool /*rtx*/, MediaTrack *> ctx { rtx, track };
    sendRtpPacket(rtp->data() + RtpPacket::kRtpTcpHeaderSize, rtp->size() - RtpPacket::kRtpTcpHeaderSize, flush, &ctx);
    _bytes_usage += rtp->size() - RtpPacket::kRtpTcpHeaderSize;

    // 5. 每个发送 track 每 5000ms 发送一次 SR（由发包驱动）
    if (track->rtcp_sr_send_ticker.elapsedTime() > 5000) {
        track->rtcp_sr_send_ticker.resetTime();
        auto sr = track->rtcp_context_send->createRtcpSR(track->answer_ssrc_rtp);
        if (sr && sr->size() > 0) {
            sendRtcpPacket(sr->data(), sr->size(), true);
        }
    }
}

void WebRtcTransportImp::onBeforeEncryptRtp(const char *buf, int &len, void *ctx) {
    auto pr = (pair<bool /*rtx*/, MediaTrack *> *)ctx;
    auto header = (RtpHeader *)buf;

    // 1. 若源流带有扩展上下文，把源流中的扩展 id 映射为与本端协商的 extmap id
    if (pr->second->origin_rtp_ext_ctx) {
        pr->second->origin_rtp_ext_ctx->parseRtpExt(header, len);
        // ext id从本机映射到客户端
        pr->second->origin_rtp_ext_ctx->changeRtpExt(_rtp_ext_ctx);
    }

    // 2. 普通包（或对端未协商 RTX，重传包也按原流发送）：改写为 answer 中的 pt/ssrc
    // 3. 重传包且协商了 RTX：按 RFC 4588 §4 封装——改用 RTX 的 pt/ssrc、独立递增的 seq，并在载荷前插入 2 字节 OSN
    //    （缓冲区由 sendRtpPacket 预留了额外 2 字节，len 原地加 2）
    if (!pr->first || !pr->second->plan_rtx) {
        // 普通的rtp,或者不支持rtx, 修改目标pt和ssrc  [AUTO-TRANSLATED:e1264971]
        // Ordinary RTP, or does not support RTX, modify the target PT and SSRC
        header->pt = pr->second->plan_rtp->pt;
        header->ssrc = htonl(pr->second->answer_ssrc_rtp);
    } else {
        // 重传的rtp, rtx  [AUTO-TRANSLATED:e863a518]
        // Retransmitted RTP, RTX
        header->pt = pr->second->plan_rtx->pt;
        if (pr->second->answer_ssrc_rtx) {
            // 有rtx单独的ssrc,有些情况下，浏览器支持rtx，但是未指定rtx单独的ssrc  [AUTO-TRANSLATED:181cee9a]
            // RTX has a separate SSRC, in some cases, the browser supports RTX, but does not specify a separate SSRC for RTX
            header->ssrc = htonl(pr->second->answer_ssrc_rtx);
        } else {
            // 未单独指定rtx的ssrc，那么使用rtp的ssrc  [AUTO-TRANSLATED:dcafdd75]
            // If RTX SSRC is not specified separately, use the RTP SSRC
            header->ssrc = htonl(pr->second->answer_ssrc_rtp);
        }

        auto origin_seq = ntohs(header->seq);
        // seq跟原来的不一样  [AUTO-TRANSLATED:803f9a5e]
        // The sequence is different from the original
        header->seq = htons(pr->second->rtx_seq);
        ++pr->second->rtx_seq;

        auto payload = header->getPayloadData();
        auto payload_size = header->getPayloadSize(len);
        if (payload_size) {
            // rtp负载后移两个字节，这两个字节用于存放osn  [AUTO-TRANSLATED:b7eed70e]
            // The RTP payload is shifted two bytes, these two bytes are used to store OSN
            // https://datatracker.ietf.org/doc/html/rfc4588#section-4
            memmove(payload + 2, payload, payload_size);
        }
        payload[0] = origin_seq >> 8;
        payload[1] = origin_seq & 0xFF;
        len += 2;
    }
}

void WebRtcTransportImp::safeShutdown(const SockException &ex) {
    std::weak_ptr<WebRtcTransportImp> weak_self = static_pointer_cast<WebRtcTransportImp>(shared_from_this());
    getPoller()->async([ex, weak_self]() {
        if (auto strong_self = weak_self.lock()) {
            strong_self->onShutdown(ex);
        }
    });
}

void WebRtcTransportImp::onShutdown(const SockException &ex) {
    WarnL << ex;
    // 先执行基类清理（DTLS/SCTP/ICE），再释放自持引用；若外部已无引用，对象将在本次调用栈结束后析构
    WebRtcTransport::onShutdown(ex);
    unrefSelf();
}

uint64_t WebRtcTransportImp::getBytesUsage() const {
    return _bytes_usage;
}

uint64_t WebRtcTransportImp::getDuration() const {
    // createdTime() 为 ticker 创建至今的毫秒数，换算为秒
    return _alive_ticker.createdTime() / 1000;
}

void WebRtcTransportImp::onRtcpBye(){}

/////////////////////////////////////////////////////////////////////////////////////////////

void WebRtcTransportImp::registerSelf() {
    // 自持强引用保活（直到 onShutdown/unregisterSelf），管理器中只存 weak_ptr
    _self = static_pointer_cast<WebRtcTransportImp>(shared_from_this());
    WebRtcTransportManager::Instance().addItem(getIdentifier(), _self);
}

void WebRtcTransportImp::unrefSelf() {
    _self = nullptr;
}

void WebRtcTransportImp::unregisterSelf() {
    DebugL;
    unrefSelf();
    WebRtcTransportManager::Instance().removeItem(getIdentifier());
}

WebRtcTransportManager &WebRtcTransportManager::Instance() {
    static WebRtcTransportManager s_instance;
    return s_instance;
}

void WebRtcTransportManager::addItem(const string &key, const WebRtcTransportImp::Ptr &ptr) {
    lock_guard<mutex> lck(_mtx);
    // 同名 key（ICE ufrag）直接覆盖
    _map[key] = ptr;
}

WebRtcTransportImp::Ptr WebRtcTransportManager::getItem(const string &key) {
    if (key.empty()) {
        return nullptr;
    }
    lock_guard<mutex> lck(_mtx);
    auto it = _map.find(key);
    if (it == _map.end()) {
        return nullptr;
    }
    // 对象可能已析构但条目未移除（未调用 unregisterSelf），此时 lock() 返回空
    return it->second.lock();
}

void WebRtcTransportManager::removeItem(const string &key) {
    lock_guard<mutex> lck(_mtx);
    _map.erase(key);
}

//////////////////////////////////////////////////////////////////////////////////////////////

WebRtcPluginManager &WebRtcPluginManager::Instance() {
    static WebRtcPluginManager s_instance;
    return s_instance;
}

void WebRtcPluginManager::registerPlugin(const string &type, Plugin cb) {
    InfoL << "Load webrtc plugin:" << type;
    lock_guard<mutex> lck(_mtx_creator);
    _map_creator[type] = std::move(cb);
}

void WebRtcPluginManager::setListener(Listener cb) {
    lock_guard<mutex> lck(_mtx_creator);
    _listener = std::move(cb);
}

// 插件注册改为首次协商时懒加载，避免静态初始化顺序问题  [AUTO-TRANSLATED:1c7b6f2c]
// Plugin registration is deferred to the first negotiation to avoid static initialization order issues
static void registerWebrtcPluginOnce();

void WebRtcPluginManager::negotiateSdp(SocketHelper& sender, const string &type, const WebRtcArgs &args, const onCreateWebRtc &cb_in) {
    // 1. 确保内置插件已注册（只执行一次）
    registerWebrtcPluginOnce();

    // 2. 若设置了监听器，则包装回调：先通知监听器，再回调调用方；sender/args 以 shared_ptr 捕获以支持异步回调
    //    注意：整个函数持有 _mtx_creator，插件及其同步回调都在锁内执行
    onCreateWebRtc cb;
    lock_guard<mutex> lck(_mtx_creator);
    if (_listener) {
        auto listener = _listener;
        auto args_ptr = args.shared_from_this();
        auto sender_ptr = static_pointer_cast<SocketHelper>(sender.shared_from_this());
        cb = [listener, sender_ptr, type, args_ptr, cb_in](const WebRtcInterface &rtc) {
            listener(*sender_ptr, type, *args_ptr, rtc);
            cb_in(rtc);
        };
    } else {
        cb = cb_in;
    }

    // 3. 按 type 查找插件；不支持时直接以 WebRtcException 回调原始 cb_in（不经过监听器）
    auto it = _map_creator.find(type);
    if (it == _map_creator.end()) {
        cb_in(WebRtcException(SockException(Err_other, "the type can not supported")));
        return;
    }
    it->second(sender, type, args, cb);
}

/**
 * @brief "echo" 类型插件：创建 WebRtcEchoTest（把收到的 RTP/RTCP 原样回送），用于连通性测试
 * @param sender 发起请求的会话（未使用）
 * @param type 插件类型（未使用）
 * @param args 请求参数（未使用）
 * @param cb 创建完成回调，同步调用
 */
void echo_plugin(SocketHelper& sender, const std::string &type, const WebRtcArgs &args, const onCreateWebRtc &cb) {
    cb(*WebRtcEchoTest::create(EventPollerPool::Instance().getPoller()));
}

/**
 * @brief 推流类插件模板：鉴权通过后创建/复用 RtspMediaSourceImp，并创建推流端 WebRTC 对象
 * @tparam Type 推流端实现类（如 WebRtcPusher），需提供与下方调用一致的静态 create()
 * @param sender 发起请求的会话，用于鉴权事件
 * @param type 插件类型（捕获但未使用）
 * @param args 请求参数，读取 "url" 解析出 vhost/app/stream
 * @param cb 创建完成或失败回调；鉴权可能异步，回调可能在其他线程执行
 * @note 创建的对象固定为 Role::PEER + SignalingProtocols::WHEP_WHIP。
 *       若同名 RTSP 源已存在：是 RtspMediaSourceImp 且能取得所有权（原推流者已断开）则复用以续推，否则回调 "already publishing"
 */
template<typename Type>
void push_plugin(SocketHelper& sender, const std::string &type, const WebRtcArgs &args, const onCreateWebRtc &cb) {
    MediaInfo info(args["url"]);
    // 1. 鉴权结果回调：失败直接回调错误
    Broadcast::PublishAuthInvoker invoker = [cb, info, type](const string &err, const ProtocolOption &option) mutable {
        if (!err.empty()) {
            cb(WebRtcException(SockException(Err_other, err)));
            return;
        }

        // 2. 查找同名 RTSP 源，尝试获取其所有权以实现断线续推（while 仅用作可 break 的单次块）
        RtspMediaSourceImp::Ptr push_src;
        std::shared_ptr<void> push_src_ownership;
        auto src = MediaSource::find(RTSP_SCHEMA, info.vhost, info.app, info.stream);
        auto push_failed = (bool)src;

        while (src) {
            // 尝试断连后继续推流  [AUTO-TRANSLATED:9eaaa6dd]
            // Try to continue streaming after disconnecting
            auto rtsp_src = dynamic_pointer_cast<RtspMediaSourceImp>(src);
            if (!rtsp_src) {
                // 源不是rtsp推流产生的  [AUTO-TRANSLATED:47b87993]
                // The source is not generated by RTSP streaming
                break;
            }
            auto ownership = rtsp_src->getOwnership();
            if (!ownership) {
                // 获取推流源所有权失败  [AUTO-TRANSLATED:256190b2]
                // Failed to get the ownership of the streaming source
                break;
            }
            push_src = std::move(rtsp_src);
            push_src_ownership = std::move(ownership);
            push_failed = false;
            break;
        }

        if (push_failed) {
            cb(WebRtcException(SockException(Err_other, "already publishing")));
            return;
        }

        // 3. 无可复用源则新建并应用鉴权返回的协议选项；随后创建推流对象并设为源的事件监听者
        if (!push_src) {
            push_src = std::make_shared<RtspMediaSourceImp>(info);
            push_src_ownership = push_src->getOwnership();
            push_src->setProtocolOption(option);
        }
        auto rtc = Type::create(EventPollerPool::Instance().getPoller(), push_src, push_src_ownership, info, option,
            WebRtcTransport::Role::PEER, WebRtcTransport::SignalingProtocols::WHEP_WHIP);
        push_src->setListener(rtc);
        cb(*rtc);
    };

    // 4. 广播推流鉴权事件（来源类型 rtc_push）；无监听者时默认放行
    // rtsp推流需要鉴权  [AUTO-TRANSLATED:c2cbb7ed]
    // RTSP streaming requires authentication
    auto flag = NOTICE_EMIT(BroadcastMediaPublishArgs, Broadcast::kBroadcastMediaPublish, MediaOriginType::rtc_push, info, invoker, sender);
    if (!flag) {
        // 该事件无人监听,默认不鉴权  [AUTO-TRANSLATED:e1fbc6ae]
        // No one is listening to this event, authentication is not enabled by default
        invoker("", ProtocolOption());
    }
}

/**
 * @brief 播放类插件模板（play/talk 共用）：播放鉴权通过后异步查找 RTSP 源并创建播放端 WebRTC 对象
 * @tparam Type 播放端实现类（WebRtcPlayer / WebRtcTalk），需提供与下方调用一致的静态 create()
 * @param sender 发起请求的会话；必须实际是 Session 子类（被 static_pointer_cast 为 Session 用于 findAsync 等待流注册）
 * @param type 插件类型（未使用）
 * @param args 请求参数，读取 "url"
 * @param cb 创建完成或失败回调；鉴权与查找源均可能异步
 * @note 创建的对象固定为 Role::PEER + SignalingProtocols::WHEP_WHIP；
 *       查找时 schema 临时改为 rtsp，创建对象前改回 "rtc"，以便 hook 中识别播放协议
 */
template<typename Type>
void play_plugin(SocketHelper &sender, const std::string &type, const WebRtcArgs &args, const onCreateWebRtc &cb) {

    MediaInfo info(args["url"]);
    auto session_ptr = static_pointer_cast<Session>(sender.shared_from_this());
    // 1. 鉴权结果回调：失败回调错误；成功则 findAsync 查找（或等待）RTSP 源，找不到回调 "stream not found"
    Broadcast::AuthInvoker invoker = [cb, info, session_ptr](const string &err) mutable {
        if (!err.empty()) {
            cb(WebRtcException(SockException(Err_other, err)));
            return;
        }

        // webrtc播放的是rtsp的源  [AUTO-TRANSLATED:649ae489]
        // WebRTC plays the RTSP source
        info.schema = RTSP_SCHEMA;
        MediaSource::findAsync(info, session_ptr, [=](const MediaSource::Ptr &src_in) mutable {
            auto src = dynamic_pointer_cast<RtspMediaSource>(src_in);
            if (!src) {
                cb(WebRtcException(SockException(Err_other, "stream not found")));
                return;
            }
            // 还原成rtc，目的是为了hook时识别哪种播放协议  [AUTO-TRANSLATED:fe8dd2dc]
            // Restore to RTC, the purpose is to identify which playback protocol during hooking
            info.schema = "rtc";
            auto rtc = Type::create(EventPollerPool::Instance().getPoller(), src, info,
                WebRtcTransport::Role::PEER, WebRtcTransport::SignalingProtocols::WHEP_WHIP);
            cb(*rtc);
        });
    };

    // 2. 广播播放鉴权事件；无监听者时默认放行
    // 广播通用播放url鉴权事件  [AUTO-TRANSLATED:81e24be4]
    // Broadcast a universal playback URL authentication event
    auto flag = NOTICE_EMIT(BroadcastMediaPlayedArgs, Broadcast::kBroadcastMediaPlayed, info, invoker, sender);
    if (!flag) {
        // 该事件无人监听,默认不鉴权  [AUTO-TRANSLATED:e1fbc6ae]
        // No one is listening to this event, authentication is not enabled by default
        invoker("");
    }
}

/**
 * @brief 把 HTTP 请求参数应用到新建的 WebRTC 对象（由 registerWebrtcPluginOnce 注册的监听器在插件回调时调用）
 * @param args 请求参数：Host、preferred_tcp、remb_bitrate、cand_udp、cand_tcp（"ip:port"）
 * @param rtc 新建的 WebRTC 对象；若为 WebRtcException，则调用的是接口的默认实现
 */
static void setWebRtcArgs(const WebRtcArgs &args, WebRtcInterface &rtc) {
    // 1. 从 Host 头取出本机 IP（去掉端口）作为默认 candidate 地址；非 IPv4 点分格式（含 IPv6、域名）或 127.0.0.1 时置空
    {
        static auto is_vaild_ip = [](const std::string &ip) -> bool {
            int a, b, c, d;
            return sscanf(ip.c_str(), "%d.%d.%d.%d", &a, &b, &c, &d) == 4;
        };
        std::string host = args["Host"];
        if (!host.empty()) {
            auto local_ip = host.substr(0, host.find(':'));
            if (!is_vaild_ip(local_ip) || local_ip == "127.0.0.1") {
                local_ip = "";
            }
            rtc.setLocalIp(std::move(local_ip));
        }
    }

    // 2. TCP 优先：请求参数优先，缺省取配置 rtc.preferredTcp
    auto preferred_tcp = args["preferred_tcp"];
    if (!preferred_tcp.empty()) {
        rtc.setPreferredTcp(preferred_tcp);
    } else {
        GET_CONFIG(bool, s_preferred_tcp, Rtc::kPreferredTcp);
        rtc.setPreferredTcp(s_preferred_tcp);
    }

    // 3. 请求指定的 REMB 码率（bps），缺省时由 onSortedRtp 取配置
    auto remb_bitrate = args["remb_bitrate"];
    if (!remb_bitrate.empty()) {
        rtc.setRembBitrate(remb_bitrate);
    }

    // 4. 请求显式指定的 candidate（覆盖配置的 extern_ip）：优先的传输方式 priority=120，另一种为 100
    //    注意：这里的三元判断使用请求参数 preferred_tcp 本身，未传该参数时不会回落到配置值
    {
        vector<SdpAttrCandidate> cands;
        {
            auto cand_str = trim(args["cand_udp"]);
            auto ip_port = toolkit::split(cand_str, ":");
            if (ip_port.size() == 2) {
                // udp优先  [AUTO-TRANSLATED:b428f63d]
                // UDP priority
                auto ice_cand = makeIceCandidate(ip_port[0], atoi(ip_port[1].data()), preferred_tcp ? 100 : 120, "udp");
                cands.emplace_back(std::move(*ice_cand));
            }
        }
        {
            auto cand_str = trim(args["cand_tcp"]);
            auto ip_port = toolkit::split(cand_str, ":");
            if (ip_port.size() == 2) {
                // tcp模式  [AUTO-TRANSLATED:62fddf91]
                // TCP mode
                auto ice_cand = makeIceCandidate(ip_port[0], atoi(ip_port[1].data()), preferred_tcp ? 120 : 100, "tcp");
                cands.emplace_back(std::move(*ice_cand));
            }
        }
        if (!cands.empty()) {
            // udp优先  [AUTO-TRANSLATED:b428f63d]
            // UDP priority
            rtc.setIceCandidate(std::move(cands));
        }
    }
}

float WebRtcTransport::getTimeOutSec() {
    GET_CONFIG(uint32_t, timeout, Rtc::kTimeOutSec);
    // 无符号数，实际只在配置为 0 时回落到默认 5 秒
    if (timeout <= 0) {
        WarnL << "config rtc. " << Rtc::kTimeOutSec << ": " << timeout << " not vaild";
        return 5;
    }
    return (float)timeout;
}

/**
 * @brief 注册内置 WebRTC 插件与监听器，进程内只执行一次（函数内静态 onceToken，C++11 起线程安全初始化）
 * @note 注册 push(WebRtcPusher)、play(WebRtcPlayer)、talk(WebRtcTalk)，echo 仅在非 NDEBUG 构建中注册；
 *       监听器在每次插件创建回调时调用 setWebRtcArgs，会覆盖此前通过 setListener 设置的监听器
 */
static void registerWebrtcPluginOnce() {
    static onceToken s_rtc_auto_register([]() {
#if !defined (NDEBUG)
        // debug模式才开启echo插件  [AUTO-TRANSLATED:48fcb116]
        // Enable echo plugin only in debug mode
        WebRtcPluginManager::Instance().registerPlugin("echo", echo_plugin);
#endif
        WebRtcPluginManager::Instance().registerPlugin("push", push_plugin<WebRtcPusher>);
        WebRtcPluginManager::Instance().registerPlugin("play", play_plugin<WebRtcPlayer>);
        WebRtcPluginManager::Instance().registerPlugin("talk", play_plugin<WebRtcTalk>);

        WebRtcPluginManager::Instance().setListener([](SocketHelper &sender, const std::string &type, const WebRtcArgs &args, const WebRtcInterface &rtc) {
            setWebRtcArgs(args, const_cast<WebRtcInterface &>(rtc));
        });
    });
}

void WebRtcTransport::onIceTransportRecvData(const toolkit::Buffer::Ptr& buffer, const IceTransport::Pair::Ptr& pair) {
    // IceTransport 上抛的应用数据，回灌到统一的解复用入口 inputSockData
    return inputSockData(buffer->data(), buffer->size(), pair);
}

void translateIPFromEnv(std::vector<std::string> &v) {
    // 以 '$' 开头的项视为环境变量名：取到值则原地替换，取不到则删除该项；其余项保持不变
    for (auto iter = v.begin(); iter != v.end();) {
        if (start_with(*iter, "$")) {
            auto ip = toolkit::getEnv(*iter);
            if (ip.empty()) {
                iter = v.erase(iter);
            } else {
                *iter++ = ip;
            }
        } else {
            ++iter;
        }
    }
}

}// namespace mediakit
