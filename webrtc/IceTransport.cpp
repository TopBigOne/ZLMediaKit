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
 * @file IceTransport.cpp
 * @brief IceServerInfo / IceTransport / IceServer / IceAgent 的实现，类与接口说明见 IceTransport.hpp。
 *
 * 本文件额外包含仅在实现内部使用的部分：
 * - rtc.port_range / rtc.max_stun_retry 配置项及 TURN allocation 相关常量；
 * - candidate 优先级计算、ICE 传输策略过滤等静态辅助函数；
 * - TURN relay 端口池 PortManager 与跨实例的 relayed session 注册表。
 */

#include <utility>
#include <random>
#include <algorithm>
#include <mutex>
#include "json/json.h"
#include "Util/onceToken.h"
#include "Network/UdpClient.h"
#include "Common/Parser.h"
#include "Common/config.h"
#include "IceTransport.hpp"
#include "WebRtcTransport.h"

using namespace std;
using namespace toolkit;
using namespace mediakit;

namespace RTC {

#define RTC_FIELD "rtc."
/// 配置项 rtc.port_range：TURN relay 端口池范围，格式 "min-max"，默认 "49152-65535"；
/// 按左闭右开 [min, max) 使用，要求至少 36 个端口（见 PortManager::setRange 中的 assert）
const string kPortRange = RTC_FIELD "port_range";
/// 配置项 rtc.max_stun_retry：STUN 请求最大重传次数（不含首次发送），默认 7
const string kMaxStunRetry = RTC_FIELD "max_stun_retry";
/// TURN allocation 生命周期（秒）：Allocate/Refresh 响应中的 LIFETIME，也是服务端空闲超时阈值（与 RFC 5766 默认 600 秒一致）
static constexpr uint32_t kTurnAllocationLifetimeSec = 600;
/// TURN allocation 生命周期（毫秒），用于与 Ticker::elapsedTime() 比较
static constexpr uint64_t kTurnAllocationLifetimeMs = kTurnAllocationLifetimeSec * 1000ULL;
/// TURN allocation 超时检查周期（秒）
static constexpr float kTurnAllocationCheckIntervalSec = 10.0f;
/// 进程启动时向全局配置注册本文件配置项的默认值
static onceToken token([]() {
    mINI::Instance()[kPortRange] = "49152-65535";
    mINI::Instance()[kMaxStunRetry] = 7;
});

/**
 * @brief 计算本地 candidate 优先级（RFC 8445 §5.1.2.1）。
 *
 * priority = 2^24 * type_preference + 2^8 * local_preference + (256 - component_id)。
 * type_preference 采用 RFC 8445 §5.1.2.2 推荐值：host 126、prflx 110、srflx 100、relay 0；
 * local_preference 固定为 100（未区分多网卡/IP 族）。
 * @param type candidate 类型
 * @param component_id 组件 ID，WebRTC 只用 RTP 组件（rtcp-mux），默认 1
 * @return candidate 优先级
 * @throw std::invalid_argument type 为 INVALID 或其他未知值时抛出
 */
static uint32_t calIceCandidatePriority(CandidateInfo::AddressType type, uint32_t component_id = 1) {
    uint32_t type_preference;
    switch (type) {
        case CandidateInfo::AddressType::HOST: type_preference = 126;  break;
        case CandidateInfo::AddressType::PRFLX: type_preference = 110; break;
        case CandidateInfo::AddressType::SRFLX: type_preference = 100; break;
        case CandidateInfo::AddressType::RELAY: type_preference = 0; break;
        default: throw std::invalid_argument(StrPrinter << "not support type :" << (uint32_t)type);
    }

    uint32_t local_preference = 100;
    return (type_preference << 24) + (local_preference << 8) + (256 - component_id);
}

uint64_t calCandidatePairPriority(uint32_t G, uint32_t D) {
    uint32_t min_p = (G < D) ? G : D;
    uint32_t max_p = (G > D) ? G : D;
    // 高 32 位放 MIN(G,D)，低位放 2*MAX(G,D)，最低位为 G>D 的平局区分位；
    // 因 candidate 优先级 < 2^31，2*MAX < 2^32 不会与高 32 位重叠，按位或等价于加法
    return ((uint64_t)min_p << 32) | (2 * (uint64_t)max_p) | (G > D ? 1 : 0);
}

/**
 * @brief 把 socket 地址格式化为 "ip:port" 字符串，用于日志。
 * @param addr socket 地址（IPv4 或 IPv6）
 * @return "ip:port" 字符串
 * @note 未声明为 static，具有外部链接，但头文件中没有声明。
 */
std::string addrToStr(const sockaddr_storage& addr) {
    return StrPrinter << SockUtil::inet_ntoa((const struct sockaddr*)&addr) 
        << ":" << SockUtil::inet_port((const struct sockaddr*)&addr);
}

/**
 * @brief 按配置 rtc.iceTransportPolicy 判断一个检查成功的 candidate pair 能否进入 valid list。
 *
 * - kAll(0)：不限制；
 * - kRelayOnly(1)：本地或远端至少一方为 relay candidate；
 * - kP2POnly(2)：本地和远端都不能是 relay candidate。
 * @param pair_info 待判断的 candidate pair
 * @param pair 对应的传输路径（目前未使用）
 * @return 允许返回 true；不允许时打印 Debug 日志并返回 false
 */
// 检查ICE传输策略是否允许该候选者对
static bool checkIceTransportPolicy(const IceAgent::CandidatePair& pair_info, const IceTransport::Pair::Ptr& pair) {
    // 1. 读取 rtc.iceTransportPolicy（GET_CONFIG 会监听配置热加载）
    GET_CONFIG(int, ice_transport_policy, Rtc::kIceTransportPolicy);
    
    // 优先使用新的统一配置参数
    switch (static_cast<IceTransportPolicy>(ice_transport_policy)) {
        case IceTransportPolicy::kRelayOnly:
            // 仅支持Relay转发：要求本地或远程是中继类型
            if (pair_info._local_candidate._type != CandidateInfo::AddressType::RELAY && 
                pair_info._remote_candidate._type != CandidateInfo::AddressType::RELAY) {
                DebugL << "relay only policy, skip pair: " << pair_info.dumpString();
                return false;
            }
            break;
            
        case IceTransportPolicy::kP2POnly:
            // 仅支持P2P直连：要求本地和远程都不是中继类型
            if (pair_info._local_candidate._type == CandidateInfo::AddressType::RELAY ||
                pair_info._remote_candidate._type == CandidateInfo::AddressType::RELAY) {
                DebugL << "p2p only policy, skip pair: " << pair_info.dumpString();
                return false;
            }
            break;
            
        case IceTransportPolicy::kAll:
        default: break;
    }
    
    return true;
}

////////////  IceServerInfo //////////////////////////
void IceServerInfo::parse(const std::string &url_in) {
    DebugL << url_in;

    _full_url = url_in;
    auto url = url_in;

    // 1. 解析 schema（第一个 ':' 之前的部分），决定服务器类型与是否加密；不支持的 schema 直接抛异常
    auto schema_pos = url.find(":");
    if (schema_pos == string::npos) {
        throw std::runtime_error(StrPrinter << "fail to parse schema in url: " << url_in);
    }

    auto schema = url.substr(0, schema_pos);
    if (strcasecmp(schema.data(), "turns") == 0) {
        _schema = SchemaType::TURN;
        _secure = CandidateTuple::SecureType::SECURE;
    } else if (strcasecmp(schema.data(), "turn") == 0) {
        _schema = SchemaType::TURN;
        _secure = CandidateTuple::SecureType::NOT_SECURE;
    } else if (strcasecmp(schema.data(), "stuns") == 0) {
        _schema = SchemaType::STUN;
        _secure = CandidateTuple::SecureType::SECURE;
    } else if (strcasecmp(schema.data(), "stun") == 0) {
        _schema = SchemaType::STUN;
        _secure = CandidateTuple::SecureType::NOT_SECURE;
    } else {
        throw std::runtime_error(StrPrinter << "not support schema: " << schema);
    }

    // 2. 截出 '?' 之后的查询参数，并从 url 中去掉
    // 解析了用户名密码之后再解析?参数，防止密码中的?被判为参数分隔符
    auto pos = url.find("?");
    if (pos != string::npos) {
        _param_strs = url.substr(pos + 1);
        url.erase(pos);
    }
    // 3. 解析 host[:port]：先填默认端口（明文 3478，加密 5349），URL 中带端口时由 splitUrl 覆盖；
    //    此时 url 已去掉查询参数，substr 的长度参数 pos 只要不小于剩余长度即可取到末尾
    _addr._port = (_secure == CandidateTuple::SecureType::NOT_SECURE) ? 3478 : 5349;
    auto host =  url.substr(schema_pos + 1, pos);
    mediakit::splitUrl(host, _addr._host, _addr._port);

    // 4. 解析 transport 参数（udp/tcp，大小写不敏感），缺省为 UDP，其他值抛异常
    auto params = mediakit::Parser::parseArgs(_param_strs);
    if (params.find("transport") != params.end()) {
        auto transport = params["transport"];
        if (strcasecmp(transport.data(), "udp") == 0) {
            _transport = CandidateTuple::TransportType::UDP;
        } else if (strcasecmp(transport.data(), "tcp") == 0) {
            _transport = CandidateTuple::TransportType::TCP;
        } else {
            throw std::runtime_error(StrPrinter <<"not support transport: " << transport);
        }
    } else {
        _transport = CandidateTuple::TransportType::UDP;
    }
}

////////////  IceTransport //////////////////////////

IceTransport::IceTransport(Listener* listener, std::string ufrag, std::string password, EventPoller::Ptr poller)
: _poller(std::move(poller)), _listener(listener), _ufrag(std::move(ufrag)), _password(std::move(password)) {
    TraceL;
    _identifier = makeRandStr(32);
    // 注册 Binding 请求处理函数：绑定的是虚函数指针，调用时按动态类型分派（IceAgent 会走其重写版本）；
    // 捕获裸 this 是安全的，因为分发表属于本对象，随对象一起销毁
    _request_handlers.emplace(std::make_pair(StunPacket::Class::REQUEST, StunPacket::Method::BINDING), 
                              std::bind(&IceTransport::handleBindingRequest, this, std::placeholders::_1, std::placeholders::_2));
}

void IceTransport::initialize() {
    // 定时器回调持有弱引用：对象销毁后回调返回 false 停止定时器，避免悬空访问
    weak_ptr<IceTransport> weak_self = static_pointer_cast<IceTransport>(shared_from_this());
    _retry_timer = std::make_shared<Timer>(0.1f, [weak_self]() {
        auto strong_self = weak_self.lock();
        if (!strong_self) {
            return false;
        }
        strong_self->checkRequestTimeouts();
        return true;
    }, getPoller());
}

void IceTransport::sendSocketData(const Buffer::Ptr& buf, const Pair::Ptr& pair, bool flush) {
    return sendSocketData_l(buf, pair, flush);
}

void IceTransport::sendSocketData_l(const Buffer::Ptr& buf, const Pair::Ptr& pair, bool flush) {
    // DebugL;
    // 1. 参数校验：pair 为空属于调用方错误，直接抛异常
    if (pair == nullptr) {
        throw std::invalid_argument("pair should not be nullptr");
    }

    // 2. TCP 需按 RFC 4571 加 2 字节大端长度头；长度超过 65535 时会被截断（htons 仅取低 16 位）
    // 一次性发送一帧的rtp数据，提高网络io性能  [AUTO-TRANSLATED:fbab421e]
    // Send one frame of rtp data at a time to improve network io performance
    if (pair->_socket->getSock()->sockType() == SockNum::Sock_TCP) {
        // 增加tcp两字节头
        uint16_t len = htons(buf->size());
        pair->_socket->SockSender::send((char *)&len, 2);
    }

#if 0
    TraceL << pair->dumpString(1) << " send " << buf->size();
    TraceL << "data: " << hexdump(buf->data(), buf->size());
#endif

    // 3. 显式指定目的地址发送：同一 UDP socket 可能被多个 pair 复用，不能依赖 socket 自身绑定的对端
    sockaddr_storage peer_addr;
    pair->get_peer_addr(peer_addr);
    auto addr_len = SockUtil::get_sock_len((const struct sockaddr*)&peer_addr);
    pair->_socket->sendto(buf, (struct sockaddr*)&peer_addr, addr_len);
    // 4. 按需立即 flush；批量发送 RTP 时上层可传 false 以合并系统调用
    if (flush) {
        pair->_socket->flushAll();
    }
}

bool IceTransport::processSocketData(const uint8_t* data, size_t len, const Pair::Ptr& pair) {
#if 0
    TraceL << pair->dumpString(0) << " data len: " << len;
    sockaddr_storage relay_peer_addr;
    if (pair->get_relayed_addr(relay_peer_addr)) {
        TraceL << "data relay from peer " << addrToStr(relay_peer_addr);
    }
#endif

    // 先按 STUN 解析，失败再尝试 TURN ChannelData（RFC 7983：首字节 0~3 为 STUN，64~79 为 TURN Channel）；
    // 两者都不是时返回 false，由上层继续判断 DTLS / RTP / RTCP
    auto packet = StunPacket::parse(data, len);
    if (!packet) {
        return processChannelData(data, len, pair);
    }
    processStunPacket(packet, pair);
    return true;
}

void IceTransport::processStunPacket(const StunPacket::Ptr& packet, const Pair::Ptr& pair) {
#if 0
    TraceL << "recv packet : " << packet->dumpString(true);
#endif
    if ((packet->getClass() == StunPacket::Class::REQUEST) || (packet->getClass() == StunPacket::Class::INDICATION)) {
        processRequest(packet, pair);
    } else {
        processResponse(packet, pair);
    }
}

StunPacket::Authentication IceTransport::checkRequestAuthentication(const StunPacket::Ptr& packet, const Pair::Ptr& pair) {
    // Indication 没有响应，也不要求 MESSAGE-INTEGRITY，直接放行
    if (packet->getClass() == StunPacket::Class::INDICATION) {
        return StunPacket::Authentication::OK;
    }
#if 0
    DebugL << "_ufrag: "  << _ufrag << ", _password: "  << _password;
#endif
    // 用本端凭据校验：TURN 方法要求 USERNAME == ufrag，ICE Binding 要求 USERNAME 形如 "本端ufrag:对端ufrag"；
    // 带 NONCE+REALM 时按长期凭据 MD5(user:realm:pass) 作为 HMAC key，否则直接用 password（短期凭据）
    // Check authentication.
    auto ret = packet->checkAuthentication(_ufrag, _password);
    if (ret != StunPacket::Authentication::OK) {
        sendUnauthorizedResponse(packet, pair);
    }
    return ret;
}

StunPacket::Authentication IceTransport::checkResponseAuthentication(const StunPacket::Ptr& request, const StunPacket::Ptr& packet, const Pair::Ptr& pair) {
    // 1. 响应必须带 FINGERPRINT，否则视为未认证
    if (!packet->hasAttribute(StunAttribute::Type::FINGERPRINT)) {
        sendUnauthorizedResponse(packet, pair);
        return StunPacket::Authentication::UNAUTHORIZED;
    }
#if 0
    DebugL << "peer_ufrag: "  << request->getPeerUfrag() << ", peer_password: "  << request->getPeerPassword();
#endif
    // 2. 响应的 MESSAGE-INTEGRITY 由对端用其 password 计算，因此用发请求时记录的对端凭据校验
    auto ret = packet->checkAuthentication(request->getPeerUfrag(), request->getPeerPassword());
    if (ret != StunPacket::Authentication::OK) {
        sendUnauthorizedResponse(packet, pair);
    }
    return ret;
}

void IceTransport::processResponse(const StunPacket::Ptr& packet, const Pair::Ptr& pair) {
    // TraceL;

    // 1. 按 transaction ID 匹配未完成事务；找不到（已超时放弃、重复响应或伪造响应）则丢弃。
    //    注意 key 由 .data() 构造，遇到 0 字节会截断，与 sendRequest() 的登记方式一致
    auto it = _response_handlers.find(packet->getTransactionId().data());
    if (it == _response_handlers.end()) {
        WarnL << "not support stun transaction_id ignore: " << packet->dumpString(true);
        return;
    }

    // 2. 取出请求与回调后立即移除事务，避免重复响应被处理两次、并停止重传
    auto request = std::move(it->second._request);
    auto handle = std::move(it->second._handler);
    // 收到响应后立即清理请求信息
    _response_handlers.erase(it);

    // 3. 错误响应：401 走长期凭据挑战流程（带 NONCE/REALM 重发）；其余错误码直接丢弃，不回调 handler
    if (packet->getClass() == StunPacket::Class::ERROR_RESPONSE) {
        if (StunAttrErrorCode::Code::Unauthorized == packet->getErrorCode()) {
            return processUnauthorizedResponse(packet, request, pair, std::move(handle));
        }
        return;
    }

    // 4. 成功响应：校验 FINGERPRINT 与 MESSAGE-INTEGRITY，通过后回调业务 handler
    if (StunPacket::Authentication::OK != checkResponseAuthentication(request, packet, pair)) {
        WarnL << "checkRequestAuthentication fail: " << packet->dumpString();
        return;
    }

    handle(packet, pair);
}

/**
 * @brief TURN ChannelData 消息头（RFC 5766/8656 Channels 章节），按 1 字节对齐，共 4 字节，字段均为网络字节序。
 *
 * 仅在本文件中用于 ChannelData 的解析（processChannelData）与封装（sendChannelData）。
 */
#pragma pack(push, 1)
struct ChannelDataHeader {
    uint16_t channel_number; ///< 通道号，合法范围 0x4000~0x7FFF（RFC 5766；RFC 8656 收窄为 0x4000~0x4FFF）
    uint16_t data_length;    ///< 负载长度（字节），不含 4 字节头与填充
};
#pragma pack(pop)

bool IceTransport::processChannelData(const uint8_t* data, size_t len, const Pair::Ptr& pair) {
    // DebugL;

    // 1. 长度不足 4 字节，既不是 STUN 也不是 ChannelData（DTLS/RTP 包不会这么短）
    // 检查数据长度是否足够
    if (len < 4) {
        WarnL << "Received data too short to be a valid STUN or ChannelData message";
        return false;
    }
    // 2. 拷贝出头部并转为主机字节序（结构体按 1 字节对齐，按值拷贝避免直接在原缓冲区上改写）
    ChannelDataHeader header = *(reinterpret_cast<const ChannelDataHeader *>(data));
    header.channel_number = ntohs(header.channel_number);
    header.data_length = ntohs(header.data_length);

    // 3. 通道号不在合法范围内说明是 DTLS(首字节 20~63) 或 RTP/RTCP(首字节 128~191) 等其他协议，交回上层
    // 检查是否是ChannelData消息
    // ChannelData消息的前两个字节是通道号，范围是0x4000-0x7FFF
    if (header.channel_number < 0x4000 || header.channel_number > 0x7FFF) {
        // WarnL << "Invalid channel number: " << header.channel_number;
        return false;
    }

    // 4. 负载被截断则丢弃；允许 len 大于 4 + data_length（TCP 场景下可能带有 4 字节对齐填充，直接忽略）
    // 这是一个ChannelData消息; 检查数据长度是否合法
    if (len < 4 + header.data_length) {
        WarnL << "ChannelData message truncated, len: " << len << ", data_length: " << header.data_length;
        return false;
    }

    // 5. 交给子类处理负载（IceServer 转发给 peer，IceAgent 交付给上层）
    handleChannelData(header.channel_number, (const char *)(data + 4), header.data_length, pair);
    return true;
}

void IceTransport::processUnauthorizedResponse(const StunPacket::Ptr& response, const StunPacket::Ptr& request, const Pair::Ptr& pair, MsgHandler handler) {
    // TraceL;
    // 1. 长期凭据挑战必须同时带 NONCE 与 REALM（RFC 5389 §10.2），缺一则无法重试，直接放弃（handler 不会被回调）
    auto attr_nonce = response->getAttribute<StunAttrNonce>();
    auto attr_realm = response->getAttribute<StunAttrRealm>();
    if (!attr_nonce || !attr_realm) {
        return;
    }

    // 2. 原地修改原请求：换新 transaction ID（新事务）、加上 NONCE/REALM、要求序列化时计算 MESSAGE-INTEGRITY
    //    （有 NONCE+REALM 时 key = MD5(username:realm:password)）。
    //    addAttribute 内部用 emplace，若请求里已有 NONCE/REALM（例如第二次 401），旧值不会被新值替换
    request->refreshTransactionId();
    request->addAttribute(std::move(attr_nonce));
    request->addAttribute(std::move(attr_realm));
    request->setNeedMessageIntegrity(true);
    // 3. 作为新事务重新发送，沿用原 handler；没有限制 401 重试次数
    sendRequest(request, pair, std::move(handler));
}

void IceTransport::processRequest(const StunPacket::Ptr& packet, const Pair::Ptr& pair) {
    // TraceL;
    // 1. 认证（失败时 checkRequestAuthentication 内部已回复 401）
    if (StunPacket::Authentication::OK != checkRequestAuthentication(packet, pair)) {
        WarnL << "checkRequestAuthentication fail: " << packet->dumpString();
        return;
    }

    // 2. 按 (Class, Method) 查找处理函数并分发；未注册的方法（如未开启 TURN 时的 Allocate）忽略
    auto it = _request_handlers.find(std::make_pair(packet->getClass(), packet->getMethod()));
    if (it == _request_handlers.end()) {
        WarnL << "ignore unsupport stun "<< packet->dumpString();
        return;
    }

    return (it->second)(packet, pair);
}

void IceTransport::handleBindingRequest(const StunPacket::Ptr& packet, const Pair::Ptr& pair) {
    // TraceL;

    // 1. 构造成功响应；响应的 MESSAGE-INTEGRITY 用本端凭据计算（StunPacket::serialize 对响应使用 _ufrag/_password）
    auto response = packet->createSuccessResponse();
    response->setUfrag(_ufrag);
    response->setPassword(_password);

    // 2. 确定请求方的"被看到的地址"：经 TURN 中继时为中继背后的远端 peer 地址，否则为 UDP/TCP 对端地址
    sockaddr_storage peer_addr;
    if (!pair->get_relayed_addr(peer_addr)) {
        pair->get_peer_addr(peer_addr);
    }

    // 3. 写入 XOR-MAPPED-ADDRESS 并原路回复
    // Add XOR-MAPPED-ADDRESS.
    auto attr_xor_mapped_address = std::make_shared<StunAttrXorMappedAddress>(response->getTransactionId());
    attr_xor_mapped_address->setAddr(peer_addr);
    response->addAttribute(std::move(attr_xor_mapped_address));

    sendPacket(response, pair);
}

void IceTransport::sendChannelData(uint16_t channel_number, const Buffer::Ptr& buffer, const Pair::Ptr& pair) {
    // TraceL;

    // ChannelData不是STUN消息，需要单独实现
    // ChannelData格式：2字节Channel Number + 2字节数据长度 + 数据内容
    auto data_len = buffer->size();
    size_t total_len = 4 + data_len;
    // 分配缓冲区：头部4字节 + 数据长度
    auto channel_data = toolkit::BufferRaw::create(total_len);
    auto header = reinterpret_cast<ChannelDataHeader *>(channel_data->data());
    // 设置Channel Number (前两字节，网络字节序)
    header->channel_number = htons(channel_number);
    // 设置数据长度 (中间两字节，网络字节序)
    header->data_length = htons(data_len);
    // 拷贝数据
    memcpy(channel_data->data() + 4, buffer->data(), data_len);
    channel_data->setSize(total_len);

#if 0
    TraceL << pair->dumpString(1) << " send channel " << channel_number << " data " << data_len;
    TraceL << "data: " << hexdump(buffer->data(), buffer->size());
#endif

    // 经虚函数 sendSocketData 发出（pair 不带 _relayed_addr，因此不会被 IceAgent 再次中继封装）
    sendSocketData(channel_data, pair);
}

void IceTransport::sendUnauthorizedResponse(const StunPacket::Ptr& packet, const Pair::Ptr& pair) {
    // TraceL;
    auto response = packet->createErrorResponse(StunAttrErrorCode::Code::Unauthorized);
    sendPacket(response, pair);
}

void IceTransport::sendErrorResponse(const StunPacket::Ptr& packet, const Pair::Ptr& pair, StunAttrErrorCode::Code errorCode) {
    // TraceL;
    auto response = packet->createErrorResponse(errorCode);
    sendPacket(response, pair);
}

void IceTransport::sendRequest(const StunPacket::Ptr& packet, const Pair::Ptr& pair, MsgHandler handler) {
    // TraceL;
    // 先登记事务（含首次超时时间）再发送，保证响应到达时一定能匹配上。
    // 注意：transaction ID 是 12 字节二进制随机数（可能含 0 字节），这里经 .data() 以 C 字符串构造 key，
    // 遇到 0 字节会被截断，截断后的 key 可能与其他未完成事务冲突（emplace 不会覆盖已有项）
    _response_handlers.emplace(packet->getTransactionId().data(), RequestInfo(packet, std::move(handler), pair));
    sendPacket(packet, pair);
}

void IceTransport::sendPacket(const StunPacket::Ptr& packet, const Pair::Ptr& pair) {
#if 0
     TraceL << pair->dumpString(1) << " send packet: " << packet->dumpString(true);
#endif
    // 每次发送都重新序列化（重传时也是），StunPacket 本身即 Buffer，可直接交给 socket 发送
    packet->serialize();
    sendSocketData(std::static_pointer_cast<toolkit::Buffer>(packet), pair);
}

bool IceTransport::hasPermission(const sockaddr_storage& addr) {
    // 按 IP + 端口精确匹配（SockAddrEqual 同时比较地址与端口）
    auto it = _permissions.find(addr);
    if (it == _permissions.end()) {
        return false;
    }

    // 惰性过期：查询时发现超过 300000ms 即删除并视为无权限（与 RFC 5766 权限生命周期 300 秒一致）
    // 权限有效期为5分钟
    uint64_t now = toolkit::getCurrentMillisecond();
    if (now - it->second > 5 * 60 * 1000) {
        DebugL << "permissions over time, ip:" << addrToStr(addr);
        _permissions.erase(it);
        return false;
    }
 
    return true;
}

void IceTransport::addPermission(const sockaddr_storage& addr) {
    _permissions[addr] = toolkit::getCurrentMillisecond();
}

bool IceTransport::hasChannelBind(uint16_t channel_number) {
    return _channel_bindings.find(channel_number) != _channel_bindings.end();
}

bool IceTransport::hasChannelBind(const sockaddr_storage& addr, uint16_t& channel_number) {
    for (const auto& binding : _channel_bindings) {
        if (SockUtil::is_same_addr(reinterpret_cast<const struct sockaddr*>(&binding.second),
                                   reinterpret_cast<const struct sockaddr*>(&addr))) {
            channel_number = binding.first;
            return true;
        }
    }
    return false;
}

void IceTransport::addChannelBind(uint16_t channel_number, const sockaddr_storage& addr) {
    _channel_bindings[channel_number] = addr;
    _channel_binding_times[channel_number] = toolkit::getCurrentMillisecond();
}

SocketHelper::Ptr IceTransport::createSocket(CandidateTuple::TransportType type, const std::string &peer_host, uint16_t peer_port, const std::string &local_ip, uint16_t local_port) {
    if (type != CandidateTuple::TransportType::UDP) {
        throw std::invalid_argument("not support transport type: TCP");
    }
    return createUdpSocket(peer_host, peer_port, local_ip, local_port);
}

SocketHelper::Ptr IceTransport::createUdpSocket(const std::string &peer_host, uint16_t peer_port, const std::string &local_ip, uint16_t local_port) {
    // 1. 在本对象的 poller 上创建 UDP 客户端
    auto socket = std::make_shared<UdpClient>(getPoller());

    // 2. 收包回调：以弱引用访问本对象；捕获 socket 裸指针而非 shared_ptr，避免 socket 持有自身造成循环引用。
    //    每个数据包都以 (socket, 来源地址) 新建一个 Pair，交给上层（WebRtcTransport）再回送 processSocketData() 解复用
    weak_ptr<IceTransport> weak_self = static_pointer_cast<IceTransport>(shared_from_this());
    auto ptr = socket.get();
    socket->setOnRecvFrom([weak_self, ptr](const Buffer::Ptr &buffer, struct sockaddr *addr, int addr_len) {
        auto strong_self = weak_self.lock();
        if (!strong_self) {
            return;
        }
        auto peer_host = SockUtil::inet_ntoa(addr);
        auto peer_port = SockUtil::inet_port(addr);
        auto pair = std::make_shared<Pair>(ptr->shared_from_this(), std::move(peer_host), peer_port);
        strong_self->_listener->onIceTransportRecvData(buffer, pair);
    });

    // 3. 错误回调：仅打印日志，不做恢复，也不通知上层
    socket->setOnError([weak_self](const SockException &err) {
        WarnL << err;
        auto strong_self = weak_self.lock();
        if (!strong_self) {
            return;
        }
    });

    // 4. 绑定本地网卡 IP 与端口，并软绑定对端地址（UdpClient::startConnect 不调用 connect()，可接收任意来源数据）；
    //    peer_host 必须是 IP 字面量，否则 make_sockaddr 抛异常；本地绑定失败只会打印告警
    socket->setNetAdapter(local_ip);
    socket->startConnect(peer_host, peer_port, local_port);

    return socket;
}


////////////  IceServer //////////////////////////

/// 标记变量有意未使用，消除编译器告警（若外部未定义）
#ifndef UNUSED
#define UNUSED(x) ((void)(x))
#endif

/**
 * @brief TURN relay 端口池（进程级单例），端口范围来自配置 rtc.port_range，支持配置热加载。
 *
 * - 端口以随机顺序存放在双端队列中，getSinglePort() 从队头取出一个端口；
 * - 返回的 shared_ptr<uint16_t> 带自定义删除器，最后一个引用释放时端口自动归还池尾
 *   （若此时端口已不在新的范围内则不归还）；
 * - 跨所有 IceServer 实例/所有 poller 线程共享，内部用递归互斥锁保护。
 * @tparam type 仅用于区分不同的单例实例，当前只使用 PortManager<0>
 * @note 只管理端口号，不检查端口是否已被系统中其他程序占用。
 */
template <int type>
class PortManager : public std::enable_shared_from_this<PortManager<type>> {
public:
    PortManager() = default;

    /**
     * @brief 获取单例；首次调用时注册配置监听并按当前配置初始化端口范围。
     * @return 单例引用（单例由函数内静态 shared_ptr 持有，进程退出时销毁）
     */
    static PortManager &Instance() {
        static auto instance = std::make_shared<PortManager>();
        static onceToken token([]() { instance->addListenConfigReload(); });
        return *instance;
    }

    /**
     * @brief 从池中取出一个端口。
     * @return 端口的共享指针，析构时自动归还；池为空时返回 nullptr
     */
    std::shared_ptr<uint16_t> getSinglePort() {
        // 1. 加锁，池空则返回 nullptr（调用方据此回复 508 Insufficient Capacity）
        lock_guard<recursive_mutex> lck(_pool_mtx);
        if (_port_pool.empty()) {
            return nullptr;
        }

        // 2. 从队头取出一个端口（入池时已随机打乱顺序）
        auto pos = _port_pool.front();
        _port_pool.pop_front();
        InfoL << "got port from pool:" << pos;

        // 3. 用自定义删除器包装：最后一个持有者释放时把端口归还池尾；
        //    删除器只持有端口池的弱引用，端口池已销毁（进程退出）时直接放弃归还
        weak_ptr<PortManager> weak_self = this->shared_from_this();
        std::shared_ptr<uint16_t> ret(new uint16_t(pos), [weak_self, pos](uint16_t *ptr) {
            delete ptr;
            auto strong_self = weak_self.lock();
            if (!strong_self) {
                return;
            }

            // 归还前检查端口仍在当前 [min, max) 范围内（配置可能已被热修改）
            lock_guard<recursive_mutex> lck(strong_self->_pool_mtx);
            if (pos >= strong_self->_min_port && pos < strong_self->_max_port) {
                InfoL << "return port:" << pos << " to pool";
                // 回收端口号
                strong_self->_port_pool.emplace_back(pos);
            } else {
                InfoL << "release port:" << pos << "[" << strong_self->_min_port << "-" << strong_self->_max_port << "]";
                // 端口范围修改过，该端口不在范围内了，不回收端口号
            }
        });
 
        return ret;
    }

private:
    /**
     * @brief 通过 GET_CONFIG_FUNC 监听 rtc.port_range：首次调用及每次配置热加载时解析 "min-max" 并调用 setRange()。
     *
     * 两个 GET_CONFIG_FUNC 分别解析出最小/最大端口（结果存入未使用的 dummy 变量），真正的副作用是调用 setRange()；
     * 同一次配置变化会触发两次 setRange()，第二次因范围未变直接返回。
     */
    void addListenConfigReload(){
        weak_ptr<PortManager> weak_self = this->shared_from_this();
        // 解析函数：sscanf 失败时保留默认值 49152/65535；端口池已销毁时只返回解析值不再设置范围
        static auto func = [weak_self](const string &str, int index) {
            uint16_t port[] = { 49152, 65535 };
            auto strong_self = weak_self.lock();
            if (!strong_self) {
                return port[index];
            }
            sscanf(str.data(), "%" SCNu16 "-%" SCNu16, port, port + 1);
            strong_self->setRange(port[0], port[1]);
            return port[index];
        };

        GET_CONFIG_FUNC(uint16_t, dummy_min_port, kPortRange, [](const string &str) { return func(str, 0); });
        GET_CONFIG_FUNC(uint16_t, dummy_max_port, kPortRange, [](const string &str) { return func(str, 1); });
        UNUSED(dummy_min_port);
        UNUSED(dummy_max_port);
    }

    /**
     * @brief 设置端口范围 [min_port, max_port)，尽量保留新旧范围交集内尚未分配的端口，只补充新增部分。
     * @param min_port 最小端口（含）
     * @param max_port 最大端口（不含）
     * @note 要求 max_port >= min_port + 35（assert，仅调试版生效）；已分配出去的端口不受影响，
     *       归还时若已不在新范围内则直接丢弃。
     */
    void setRange(uint16_t min_port, uint16_t max_port) {
        // 1. 参数检查与加锁；范围未变直接返回
        assert(max_port >= min_port + 36 - 1);
        lock_guard<recursive_mutex> lck(_pool_mtx);
        //端口范围未改变，不用处理
        if (min_port == _min_port && max_port == _max_port) {
            return;
        }

        InfoL << "setPortRange from [" << _min_port << "-" << _max_port << "] to [" << min_port << "-" << max_port << "]";

        // 2. [start_pos, end_pos) 表示本次需要新加入池中的端口区间，默认是整个新范围
        // 修改：直接使用端口值，不再除以2
        uint16_t start_pos = min_port;
        uint16_t end_pos = max_port;
        std::mt19937 rng(std::random_device {}());

        // 3. 新旧范围无交集（含首次初始化时旧范围为 [0,0) 的情况）：清空旧池，整段新范围都要加入
        //新指定的端口范围和原端口范围不交集,直接清除并重新增加
        if (max_port <= _min_port || min_port >= _max_port) {
            _port_pool.clear();
        } else {

            // 4. 有交集：先筛出旧池中落在新范围内的空闲端口，再按新旧范围的相对位置计算需要补充的区间
            //存在交集，先把交集范围内还未被分配的端口保留
            deque<uint16_t> port_pool;
            for (; !_port_pool.empty(); _port_pool.pop_front()) {
                auto pos = _port_pool.front();

                if (pos >= start_pos && pos < end_pos) {
                    port_pool.emplace_back(pos);
                }
            }
            _port_pool.swap(port_pool);

            if (_min_port <= min_port && _max_port < max_port) {
                // <_min_port|--------|********************|_max_port>
                //           <min_port|********************|++++++++|max_port|

                start_pos = _max_port + 1;
                end_pos = max_port;

            } else if (_max_port >= max_port && _min_port > min_port) {
                // <min_port|++++++++|********************|max_port>
                //         <_min_port|********************|--------|_max_port|

                start_pos = min_port;
                end_pos = _min_port;
            } else if (min_port < _min_port && max_port > _max_port) {
                // <min_port|++++++++|********************|++++++++|max_port|
                //         <_min_port|********************|_max_port|

                start_pos = min_port;
                end_pos = _min_port;

                auto it = _port_pool.begin();
                while (start_pos < end_pos) {
                    // 随机端口排序，防止重启后导致分配的端口重复
                    _port_pool.insert(it, start_pos++);
                    it = _port_pool.begin() + (rng() % (1 + _port_pool.size()));
                }

                start_pos = _max_port + 1;
                end_pos = max_port;

            } else {
                //           <min_port|********************|max_port|
                // <_min_port|--------|********************|--------|_max_port|
                end_pos = start_pos;
            }
            // 注：上面向上扩展的分支从 _max_port + 1 开始补充，而旧范围是左闭右开，端口 _max_port 本身不会被加入池
        }

        // 5. 把 [start_pos, end_pos) 逐个插入到池中的随机位置，打乱分配顺序
        auto it = _port_pool.begin();
        while (start_pos < end_pos) {
            // 随机端口排序，防止重启后导致分配的端口重复
            _port_pool.insert(it, start_pos++);
            it = _port_pool.begin() + (rng() % (1 + _port_pool.size()));
        }

        InfoL << "now idle port num: " << _port_pool.size();

        // 6. 记录新范围，供端口归还时判断是否仍在范围内
        _min_port = min_port;
        _max_port = max_port;
    }

private:
    //左闭右开
    uint16_t _min_port = 0;       ///< 当前范围最小端口（含），0 表示尚未初始化
    uint16_t _max_port = 0;       ///< 当前范围最大端口（不含）
    recursive_mutex _pool_mtx;    ///< 保护端口池与范围的互斥锁（多个 poller 线程会并发取/还端口）
    deque<uint16_t> _port_pool;   ///< 空闲端口队列，顺序已随机打乱
};

/// 保护 _relayed_session 的互斥锁（不同 IceServer 可能运行在不同 poller 线程）
static std::mutex s_relayed_session_mutex;
/// 全局 relayed session 注册表：TURN 客户端地址 -> 持有该 allocation 的 IceServer（弱引用）。
/// 由 allocateRelayed() 登记、removeRelayedSessions() 注销；原本用于跨实例查找转发目标，
/// 该查找逻辑（relayForwordingData 中）目前被 #if 0 禁用。非 static，具有外部链接
std::unordered_map<sockaddr_storage /*peer ip:port*/, IceServer::WeakPtr, toolkit::SockUtil::SockAddrHash, toolkit::SockUtil::SockAddrEqual> _relayed_session;

IceServer::IceServer(Listener* listener, std::string ufrag, std::string password, toolkit::EventPoller::Ptr poller)
    : IceTransport(listener, std::move(ufrag), std::move(password), std::move(poller)) {
    DebugL;

    // 仅在 rtc.enableTurn 开启时注册 TURN 方法；未注册的方法在 processRequest() 中会被忽略。
    // 注意 enable_turn 只在构造时读取一次，热修改配置只影响之后新建的 IceServer
    GET_CONFIG(bool, enable_turn, Rtc::kEnableTurn);
    if (enable_turn) {
        _request_handlers.emplace(std::make_pair(StunPacket::Class::REQUEST, StunPacket::Method::ALLOCATE), 
                                  std::bind(&IceServer::handleAllocateRequest, this, placeholders::_1, placeholders::_2));
        _request_handlers.emplace(std::make_pair(StunPacket::Class::REQUEST, StunPacket::Method::REFRESH), 
                                  std::bind(&IceServer::handleRefreshRequest, this, placeholders::_1, placeholders::_2));
        _request_handlers.emplace(std::make_pair(StunPacket::Class::REQUEST, StunPacket::Method::CREATEPERMISSION), 
                                  std::bind(&IceServer::handleCreatePermissionRequest, this, placeholders::_1, placeholders::_2));
        _request_handlers.emplace(std::make_pair(StunPacket::Class::REQUEST, StunPacket::Method::CHANNELBIND), 
                                  std::bind(&IceServer::handleChannelBindRequest, this, placeholders::_1, placeholders::_2));
        _request_handlers.emplace(std::make_pair(StunPacket::Class::INDICATION, StunPacket::Method::SEND), 
                                  std::bind(&IceServer::handleSendIndication, this, placeholders::_1, placeholders::_2));
    }

}

void IceServer::initialize() {
    // 1. 基类初始化：启动 STUN 重传定时器
    IceTransport::initialize();

    // 2. 未开启 TURN 时不需要 allocation 超时检查
    GET_CONFIG(bool, enable_turn, Rtc::kEnableTurn);
    if (!enable_turn) {
        return;
    }

    // 3. 每 10 秒检查一次 allocation 是否空闲超时；回调持有弱引用，对象销毁后自动停止
    weak_ptr<IceServer> weak_self = static_pointer_cast<IceServer>(shared_from_this());
    _allocation_timer = std::make_shared<Timer>(kTurnAllocationCheckIntervalSec, [weak_self]() {
        auto strong_self = weak_self.lock();
        if (!strong_self) {
            return false;
        }
        strong_self->checkAllocationTimeout();
        return true;
    }, getPoller());
}

bool IceServer::processSocketData(const uint8_t* data, size_t len, const Pair::Ptr& pair) {
    // 仅在会话 pair 尚未记录（或已失效）时记录，之后的包不会替换它；只保存弱引用，避免与 IceSession 循环引用
    if (_session_pair.expired()) {
        _session_pair = pair;
    }
    return IceTransport::processSocketData(data, len, pair);
}

void IceServer::releaseSessionResources() {
    // 先断开会话 pair，使 relay 方向收到的数据不再回送，再释放 allocation
    _session_pair.reset();
    releaseAllocation();
}

bool IceServer::hasAllocation() const {
    return !_relayed_pairs.empty();
}

void IceServer::removeRelayedSessions() {
    // 逐个 allocation 注销全局注册表条目，每个条目单独加锁
    // （在析构函数中调用时自身的弱引用已失效，lock() 为空，条目同样会被删除）
    for (const auto& relayed_pair : _relayed_pairs) {
        std::lock_guard<std::mutex> lck(s_relayed_session_mutex);
        auto it = _relayed_session.find(relayed_pair.first);
        if (it == _relayed_session.end()) {
            continue;
        }
        // 仅当注册表条目已失效或仍指向本会话时才删除，避免误删其他实例的新分配
        auto strong_session = it->second.lock();
        if (!strong_session || strong_session.get() == this) {
            _relayed_session.erase(it);
        }
    }
}

void IceServer::releaseAllocation() {
    if (_relayed_pairs.empty()) {
        return;
    }
    // 先注销全局注册表（需要遍历 _relayed_pairs），再清空 allocation：
    // relay Pair 释放后 relay socket 随之关闭，端口 shared_ptr 析构时自动归还端口池；
    // 权限与通道绑定依附于 allocation，一并清除
    removeRelayedSessions();
    _relayed_pairs.clear();
    _permissions.clear();
    _channel_bindings.clear();
    _channel_binding_times.clear();
    _allocation_transaction_id.clear();
}

void IceServer::touchAllocation() {
    // relay 数据面有流量即视为活跃，刷新存活时间，避免正在使用的转发被超时中断
    if (!_relayed_pairs.empty()) {
        _allocation_ticker.resetTime();
    }
}

void IceServer::checkAllocationTimeout() {
    if (_relayed_pairs.empty()) {
        return;
    }

    // 距上次 Allocate / Refresh / 数据面活动不超过 600 秒则仍有效（检测粒度为定时器周期 10 秒）
    if (_allocation_ticker.elapsedTime() <= kTurnAllocationLifetimeMs) {
        return;
    }

    InfoL << "TURN allocation timeout: " << getIdentifier();
    // Only relay resources are released here. The idle ICE session fd is closed by IceSession::onManager().
    releaseAllocation();
}

void IceServer::processRelayPacket(const Buffer::Ptr &buffer, const Pair::Ptr& pair) {
    // TraceL << pair->dumpString(0);

    // 1. 取发送方（远端 peer）地址，校验权限：TURN 只转发已授权 peer 的数据（RFC 中按 IP，此处按 IP+端口）
    sockaddr_storage peer_addr;
    pair->get_peer_addr(peer_addr);

    if (!hasPermission(peer_addr)) {
        WarnL << "No permission exists for peer: " << pair->get_peer_ip() << ":" << pair->get_peer_port();
        return;
    }

    // 2. 需要会话 socket 才能把数据送回 TURN 客户端；会话已结束（弱引用失效）则丢弃
    auto session_pair = _session_pair.lock();
    if (!session_pair || !session_pair->_socket) {
        WarnL << "No active ICE session pair for relayed packet";
        return;
    }

    // peer -> relay 方向的数据活动，同样作为 allocation 保活信号
    touchAllocation();

    // 3. 构造发往 TURN 客户端的路径：经会话 socket 发出，目的地址取 relay socket 软绑定的对端（即 TURN 客户端地址）
    auto forward_pair = std::make_shared<Pair>(session_pair->_socket, pair->_socket->get_peer_ip(), pair->_socket->get_peer_port());
    // 4. 已为该 peer 绑定通道则用开销更小的 ChannelData（4 字节头），否则用 Data indication
    uint16_t channel_number;
    if (hasChannelBind(peer_addr, channel_number)) {
        sendChannelData(channel_number, buffer, forward_pair);
    } else {
        sendDataIndication(peer_addr, buffer, forward_pair);
    }
}

bool IceServer::hasRelayedAllocation(const Pair::Ptr &pair) const {
    // 以客户端 IP:端口（make_sockaddr 构造，与 allocateRelayed() 中的 key 构造方式一致）查找
    auto peer_addr = SockUtil::make_sockaddr(pair->get_peer_ip().data(), pair->get_peer_port());
    return _relayed_pairs.find(peer_addr) != _relayed_pairs.end();
}

IceServer::AllocateRequestState IceServer::classifyAllocateRequest(const StunPacket::Ptr &packet,
                                                                   const Pair::Ptr &pair) const {
    if (!hasRelayedAllocation(pair)) {
        return AllocateRequestState::NewAllocation;
    }
    // 已有 allocation：transaction ID 与创建时相同说明是客户端重传（之前的成功响应丢失），否则是 5 元组冲突。
    // 注意 401 挑战后客户端重发的 Allocate 使用新的 transaction ID，_allocation_transaction_id 记录的是带凭据成功的那一次
    return packet->getTransactionId() == _allocation_transaction_id
               ? AllocateRequestState::Retransmission
               : AllocateRequestState::AllocationMismatch;
}

void IceServer::handleAllocateRequest(const StunPacket::Ptr& packet, const Pair::Ptr& pair) {
    // TraceL;
    // 1. 已有 allocation 且不是重传：回复 437 Allocation Mismatch
    auto request_state = classifyAllocateRequest(packet, pair);
    if (request_state == AllocateRequestState::AllocationMismatch) {
        sendErrorResponse(packet, pair, StunAttrErrorCode::Code::AllocationMismatch);
        return;
    }

    // 2. 构造成功响应（createSuccessResponse 会复制请求中的 REALM/NONCE，使响应按长期凭据签名）
    auto response = packet->createSuccessResponse();
    response->setUfrag(_ufrag);
    response->setPassword(_password);

    // 3. XOR-MAPPED-ADDRESS：客户端在服务器看来的地址（客户端可据此得到 srflx candidate）
    // Add XOR-MAPPED-ADDRESS.
    sockaddr_storage peer_addr;
    pair->get_peer_addr(peer_addr);

    auto attr_xor_mapped_address = std::make_shared<StunAttrXorMappedAddress>(response->getTransactionId());
    attr_xor_mapped_address->setAddr(peer_addr);
    response->addAttribute(std::move(attr_xor_mapped_address));

    // 4. 分配（或在重传时复用）relay socket；端口池耗尽时回复 508 Insufficient Capacity。
    //    只有新建时才记录 transaction ID，重传时保持不变
    // Add XOR-RELAYED-ADDRESS.
    auto socket = allocateRelayed(pair);
    if (!socket) {
        sendErrorResponse(packet, pair, StunAttrErrorCode::Code::InsuficientCapacity);
        return;
    }
    if (request_state == AllocateRequestState::NewAllocation) {
        _allocation_transaction_id = packet->getTransactionId();
    }

    // 5. XOR-RELAYED-ADDRESS：relay socket 实际绑定的本地 IP:端口
    sockaddr_storage relayed_addr = SockUtil::make_sockaddr(socket->get_local_ip().data(), socket->get_local_port());
    auto attr_xor_relayed_address = std::make_shared<StunAttrXorRelayedAddress>(response->getTransactionId());
    attr_xor_relayed_address->setAddr(relayed_addr);
    response->addAttribute(std::move(attr_xor_relayed_address));

    // 6. LIFETIME 固定为 600 秒（忽略请求中的 LIFETIME），随后回复
    auto attr_lifetime = std::make_shared<StunAttrLifeTime>();
    attr_lifetime->setLifetime(kTurnAllocationLifetimeSec);
    response->addAttribute(std::move(attr_lifetime));

    sendPacket(response, pair);
}

void IceServer::handleRefreshRequest(const StunPacket::Ptr& packet, const Pair::Ptr& pair) {
    // TraceL;
    // 1. 该客户端没有 allocation：回复 437
    auto attr_lifetime_request = packet->getAttribute<StunAttrLifeTime>();
    if (!hasRelayedAllocation(pair)) {
        sendErrorResponse(packet, pair, StunAttrErrorCode::Code::AllocationMismatch);
        return;
    }

    // 2. LIFETIME == 0 表示客户端主动删除 allocation（RFC 5766 Refresh），立即释放；
    //    否则刷新存活计时（不采用客户端请求的具体时长，统一为 600 秒）
    uint32_t lifetime = kTurnAllocationLifetimeSec;
    if (attr_lifetime_request && attr_lifetime_request->getLifetime() == 0) {
        lifetime = 0;
        releaseAllocation();
    } else {
        _allocation_ticker.resetTime();
    }

    // 3. 回复成功响应并携带实际生效的 LIFETIME
    auto response = packet->createSuccessResponse();
    response->setUfrag(_ufrag);
    response->setPassword(_password);

    auto attr_lifetime_response = std::make_shared<StunAttrLifeTime>();
    attr_lifetime_response->setLifetime(lifetime);
    response->addAttribute(std::move(attr_lifetime_response));

    sendPacket(response, pair);
}

void IceServer::handleCreatePermissionRequest(const StunPacket::Ptr& packet, const Pair::Ptr& pair) {
    // TraceL

    // 1. 校验 XOR-PEER-ADDRESS（StunPacket 每种属性只保留一个，多 peer 的 CreatePermission 只处理第一个）
    // 检查XOR-PEER-ADDRESS属性是否存在
    auto peer_addr = packet->getAttribute<StunAttrXorPeerAddress>();
    if (!peer_addr) {
        WarnL << "CreatePermission request missing XOR-PEER-ADDRESS attribute";
        sendErrorResponse(packet, pair, StunAttrErrorCode::Code::BadRequest);
        return;
    }

    // 2. 安装/刷新权限（有效期 5 分钟）；不检查该客户端是否已有 allocation
    addPermission(peer_addr->getAddr());

    // 3. 回复成功响应
    auto response = packet->createSuccessResponse();
    response->setUfrag(_ufrag);
    response->setPassword(_password);
    sendPacket(response, pair);
}

void IceServer::handleChannelBindRequest(const StunPacket::Ptr& packet, const Pair::Ptr& pair) {
    // TraceL

    // 检查必要的属性
    auto channel_number = packet->getAttribute<StunAttrChannelNumber>();
    auto peer_addr = packet->getAttribute<StunAttrXorPeerAddress>();
    if (!channel_number || !peer_addr) {
        WarnL << "ChannelBind request missing required attributes";
        sendErrorResponse(packet, pair, StunAttrErrorCode::Code::BadRequest);
        return;
    }

    // 验证通道号是否在有效范围内 (0x4000-0x7FFF)
    uint16_t number = channel_number->getChannelNumber();
    if (number < 0x4000 || number > 0x7FFF) {
        WarnL << "Invalid channel number: " << number;
        sendErrorResponse(packet, pair, StunAttrErrorCode::Code::BadRequest);
        return;
    }

    // 检查是否有对应peer地址的权限
    auto addr = peer_addr->getAddr();
    if (!hasPermission(addr)) {
        WarnL << "No permission exists for peer address";
        sendErrorResponse(packet, pair, StunAttrErrorCode::Code::Forbidden);
        return;
    }

    // 未检查"通道号已绑定到其他 peer"或"该 peer 已绑定到其他通道"的冲突情况，直接覆盖；也不检查 allocation 是否存在
    // 添加或更新通道绑定
    addChannelBind(number, addr);

    auto response = packet->createSuccessResponse();
    response->setUfrag(_ufrag);
    response->setPassword(_password);
    sendPacket(response, pair);
}

void IceServer::handleSendIndication(const StunPacket::Ptr& packet, const Pair::Ptr& pair) {
    // TraceL

    // 检查必要的属性
    auto peer_addr = packet->getAttribute<StunAttrXorPeerAddress>();
    auto data = packet->getAttribute<StunAttrData>();

    if (!peer_addr || !data) {
        WarnL << "Send indication missing required attributes";
        return;
    }

    // 检查是否有对应peer地址的权限
    auto addr = peer_addr->getAddr();
    if (!hasPermission(addr)) {
        WarnL << "No permission exists for peer address";
        return;
    }

    // DATA 属性的数据引用自原报文缓冲区，拷贝一份独立 Buffer 后再经 relay socket 转发给 peer
    auto buffer = data->getData();
    auto send_buffer = BufferRaw::create(buffer.size());
    send_buffer->assign(buffer.data(), buffer.size());
    return relayBackingData(send_buffer, pair, addr);
}

void IceServer::handleChannelData(uint16_t channel_number, const char* data, size_t len, const Pair::Ptr& pair) {
    // TraceL << "Received ChannelData message, channel number: " << channel_number;

    // 查找该通道号对应的目标地址
    auto it = _channel_bindings.find(channel_number);
    if (it == _channel_bindings.end()) {
        WarnL << "No binding found for channel number: " << channel_number;
        return;
    }
 
    // 获取目标地址
    sockaddr_storage peer_addr = it->second;
 
    // 创建一个新的缓冲区用于转发
    auto buffer = BufferRaw::create(len);
    buffer->assign(data, len);

    // 转发数据到目标地址
    relayBackingData(buffer, pair, peer_addr);
}

void IceServer::sendUnauthorizedResponse(const StunPacket::Ptr& packet, const Pair::Ptr& pair) {
    // TraceL

    // 1. Allocate：按长期凭据机制（RFC 5389 §10.2）回复 401，附带新生成的 NONCE 与固定 REALM，
    //    客户端据此计算 key = MD5(username:realm:password) 后重发。
    //    NONCE 只记录在 _nonce_list 中，后续认证并不校验 NONCE 是否由本服务器签发，也没有过期/清理
    if (packet->getMethod() == StunPacket::Method::ALLOCATE) {
        auto response = packet->createErrorResponse(StunAttrErrorCode::Code::Unauthorized);
        auto attr_nonce = std::make_shared<StunAttrNonce>();
        auto nonce = makeRandStr(80);
        _nonce_list.push_back(nonce);
        attr_nonce->setNonce(nonce);
        response->addAttribute(std::move(attr_nonce));

        auto attr_realm = std::make_shared<StunAttrRealm>(); 
        attr_realm->setRealm("ZLM"); //TODO: use config.ini
        response->addAttribute(std::move(attr_realm));
        sendPacket(response, pair);
        return;
    }

    // 2. 其他方法：普通 401（不带 NONCE/REALM）
    IceTransport::sendUnauthorizedResponse(packet, pair);
}

StunPacket::Authentication IceServer::checkRequestAuthentication(const StunPacket::Ptr& packet, const Pair::Ptr& pair) {
    // TraceL

    //ICE SERVER 不对BINDGING请求校验
    if (packet->getMethod() == StunPacket::Method::BINDING) {
        return  StunPacket::Authentication::OK;
    }

    return IceTransport::checkRequestAuthentication(packet, pair);
}

void IceServer::sendDataIndication(const sockaddr_storage& peer_addr, const Buffer::Ptr& buffer, const Pair::Ptr& pair) {
    // TraceL

    // Data indication 不需要响应、不登记事务；serialize 时会自动关闭 MESSAGE-INTEGRITY
    auto packet = std::make_shared<DataIndicationPacket>();

    // XOR-PEER-ADDRESS 告诉客户端数据来自哪个 peer；XOR 运算需要用到 transaction ID
    auto attr_peer_address = std::make_shared<StunAttrXorPeerAddress>(packet->getTransactionId());
    attr_peer_address->setAddr(peer_addr);
    packet->addAttribute(std::move(attr_peer_address));

    auto attr_data = std::make_shared<StunAttrData>();
    attr_data->setData((const char *)buffer->data(), buffer->size());
    packet->addAttribute(std::move(attr_data));

    sendPacket(packet, pair);
#if 0
    TraceL << pair->dumpString(1) << " Forward UDP data as DataIndication, size: " << buffer->size();
#endif
}

SocketHelper::Ptr IceServer::allocateRelayed(const Pair::Ptr& pair) {
    // DebugL;

    // 1. 以客户端地址为 key 查找已有 allocation，存在则直接复用（Allocate 重传场景）
    // only support udp
    auto peer_addr = SockUtil::make_sockaddr(pair->get_peer_ip().data(), pair->get_peer_port());
    auto relayed_it = _relayed_pairs.find(peer_addr);
    if (relayed_it != _relayed_pairs.end()) {
        return relayed_it->second.second->_socket;
    }

    // 2. 从全局端口池取一个 relay 端口，池空则失败
    auto port = PortManager<0>::Instance().getSinglePort();
    if (!port) {
        WarnL << "No available TURN relay port";
        return nullptr;
    }

    // 3. 选择 relay socket 绑定的本地 IP，优先级：
    //    a) rtc.interfaces 中第一个网卡名对应的 IP（跳过回环与全零地址）；
    //    b) rtc.externIP 中的第一个 IP（支持 $ENV 形式）；
    //    c) SockUtil::get_local_ip() 自动获取。
    //    注意：externIP 若是 NAT 映射的公网 IP（本机网卡上不存在），bind 可能失败
    std::string local_ip;

    GET_CONFIG_FUNC(std::vector<std::string>, interfaces, Rtc::kInterfaces, [](string str) {
        std::vector<std::string> ret;
        if (str.length()) {
            ret = split(str, ",");
        }
        translateIPFromEnv(ret);
        return ret;
    });

    //如果指定了对外的网卡，使用第一个对外网卡的ip
    if (!interfaces.empty()) {
        auto machine_interfaces = SockUtil::getInterfaceList();
        for (auto& obj : machine_interfaces) {
            std::string& interface_ip = obj["ip"];
            if (toolkit::start_with(obj["name"], "lo") || interface_ip == "0.0.0.0" || interface_ip == "::") {
                DebugL << "skip interace: " << obj["name"] << " " << interface_ip;
                continue;
            }
            if (obj["name"] == interfaces.front()) {
                DebugL << "use interace: " << obj["name"] << " " << interface_ip;
                local_ip = interface_ip;
                break;
            }
        }
    }

    if (interfaces.empty() || local_ip.empty()){
        GET_CONFIG_FUNC(std::vector<std::string>, extern_ips, Rtc::kExternIP, [](string str) {
            std::vector<std::string> ret;
            if (str.length()) {
                ret = split(str, ",");
            }
            translateIPFromEnv(ret);
            return ret;
        });

        if (!extern_ips.empty()) {
            local_ip = extern_ips.front();
        } else {
            local_ip = SockUtil::get_local_ip();
        }
    }

    // 4. 创建 relay socket（软绑定客户端地址），登记到本实例的 allocation 表；端口 shared_ptr 随表项一起保存
    auto socket = createRelayedUdpSocket(pair->get_peer_ip(), pair->get_peer_port(), local_ip, *port);
    auto relayed_pair = std::make_shared<Pair>(socket);
    weak_ptr<IceServer> weak_self = static_pointer_cast<IceServer>(shared_from_this());
    _relayed_pairs.emplace(peer_addr, std::make_pair(std::move(port), relayed_pair));
    // 5. 登记到全局注册表：先删除同 key 的旧条目再插入，保证指向最新的会话
    {
        std::lock_guard<std::mutex> lck(s_relayed_session_mutex);
        _relayed_session.erase(peer_addr);
        _relayed_session.emplace(peer_addr, weak_self);
    }
    // 6. 开始 allocation 存活计时
    _allocation_ticker.resetTime();

    InfoL << "Alloc relayed pair: " << relayed_pair->get_local_ip() << ":" <<  relayed_pair->get_local_port()
          << " for peer pair: " << pair->get_peer_ip() << ":" << pair->get_peer_port();
    return socket;
}

void IceServer::relayForwordingData(const toolkit::Buffer::Ptr& buffer, const sockaddr_storage& peer_addr) {
    TraceL;
    // 切换到本实例的 poller 线程执行（调用方可能在其他线程）；按值捕获 buffer 与地址，弱引用捕获自身
    weak_ptr<IceServer> weak_self = static_pointer_cast<IceServer>(shared_from_this());
    getPoller()->async([weak_self, buffer, peer_addr]() {
        auto strong_self = weak_self.lock();
        if (!strong_self) {
            return;
        }

        // 在本实例的 allocation 表中查找；找不到时原本打算转交给全局注册表中的其他实例（已禁用），现在只告警
        auto it = strong_self->_relayed_pairs.find(peer_addr);
        if (it == strong_self->_relayed_pairs.end()) {
#if 0
            //不是当前对象的转发,交给其他对象转发
            auto forword_it = _relayed_session.find(peer_addr);
            if (forword_it == _relayed_session.end()) {
                WarnL << "not relayed addr for peer addr: " << addrToStr(peer_addr);
            }

            auto forword_session = forword_it->second.lock();
            if (!forword_session) {
                WarnL << "forword session for peer addr " << addrToStr(peer_addr) << " is release";
                return;
            }

            if (getIdentifier() == forword_session->getIdentifier()) {
                //找到的会话就是当前会话，忽略
                return;
            }
            forword_session->relayForwordingData(buffer, peer_addr);
            return;
#else 
            WarnL << "not relayed addr for peer addr: " << addrToStr(peer_addr);
            return;
#endif
        }

        // relay Pair 只有 socket，没有 _peer_host，因此发往 relay socket 软绑定的对端地址
        strong_self->sendSocketData(buffer, it->second.second);
#if 0
        TraceL << "Forwarded ChannelData to peer: " << addrToStr(peer_addr);
#endif
    });
}

void IceServer::relayBackingData(const toolkit::Buffer::Ptr& buffer, const Pair::Ptr& pair, const sockaddr_storage& peer_addr) {
    // TraceL;

    // 1. 用 TURN 客户端地址定位 allocation；客户端没有 allocation 时丢弃
    sockaddr_storage addr;
    pair->get_peer_addr(addr);

    auto it = _relayed_pairs.find(addr);
    if (it == _relayed_pairs.end()) {
        WarnL << "not relayed addr for peer addr: " << addrToStr(addr);
        return;
    }

    // client -> relay 方向的数据活动，作为 allocation 保活信号
    touchAllocation();

    // 2. 经该 allocation 的 relay socket 发往远端 peer（远端看到的源地址即 relay 地址）
    auto forward_pair = std::make_shared<Pair>(it->second.second->_socket,
        SockUtil::inet_ntoa((const struct sockaddr *)&peer_addr), SockUtil::inet_port((const struct sockaddr *)&peer_addr));

    sendSocketData(buffer, forward_pair);
#if 0
    DebugL << "relay backing " << forward_pair->dumpString(1);
#endif
}

SocketHelper::Ptr IceServer::createRelayedUdpSocket(const std::string &peer_host, uint16_t peer_port, const std::string &local_ip, uint16_t local_port) {
    // 1. 在本实例的 poller 上创建 relay UDP socket
    auto socket = std::make_shared<UdpClient>(getPoller());

    // 2. 收包回调：远端 peer 发到 relay 地址的数据，以 (relay socket, peer 地址) 构造 Pair 交给 processRelayPacket()；
    //    捕获 socket 裸指针避免循环引用，弱引用访问本实例
    weak_ptr<IceServer> weak_self = static_pointer_cast<IceServer>(shared_from_this());
    auto ptr = socket.get();
    socket->setOnRecvFrom([weak_self, ptr](const Buffer::Ptr &buffer, struct sockaddr *addr, int addr_len) {
        auto strong_self = weak_self.lock();
        if (!strong_self) {
            return;
        }
        auto peer_host = SockUtil::inet_ntoa(addr);
        auto peer_port = SockUtil::inet_port(addr);
        auto pair = std::make_shared<Pair>(ptr->shared_from_this(), std::move(peer_host), peer_port);
        strong_self->processRelayPacket(buffer, pair);
    });

    // 3. 错误回调：空实现，既不打印日志也不释放 allocation（allocation 只靠超时或 Refresh(0) 释放）
    socket->setOnError([weak_self](const SockException &err) {
        auto strong_self = weak_self.lock();
        if (!strong_self) {
            return;
        }
    });

    // 4. 绑定 local_ip:local_port，并软绑定 TURN 客户端地址（不调用 connect()，因此能收到任意 peer 的数据）
    socket->setNetAdapter(local_ip);
    socket->startConnect(peer_host, peer_port, local_port);

    return socket;
}

////////////  IceAgent //////////////////////////

IceAgent::IceAgent(Listener* listener, Implementation implementation, Role role, std::string ufrag, std::string password, toolkit::EventPoller::Ptr poller)
: IceTransport(listener, std::move(ufrag), std::move(password), std::move(poller)), _implementation(implementation) ,_role(role) {
    DebugL;
    // 1. 生成 64 位随机 tiebreaker，用于角色冲突时比较（RFC 8445 ICE-CONTROLLING/ICE-CONTROLLED 属性值）
    _tiebreaker = makeRandNum();
    // 2. 作为 TURN 客户端需要处理服务器发来的 Data indication
    _request_handlers.emplace(std::make_pair(StunPacket::Class::INDICATION, StunPacket::Method::DATA),
                              std::bind(&IceAgent::handleDataIndication, this, placeholders::_1, placeholders::_2));
    // 3. 刷新定时器：回调捕获裸 this，定时器由本对象持有并随之析构，且只在同一 poller 线程触发
    // 创建定时器，每分钟检查一次权限和通道绑定是否需要刷新
    _refresh_timer = std::make_shared<Timer>(60.0f, [this]() {
        refreshPermissions();
        refreshChannelBindings();
        return true;
    }, getPoller());
}

void IceAgent::gatheringCandidate(const CandidateTuple::Ptr& candidate_tuple, bool gathering_rflx, bool gathering_relay) {
    // TraceL;

    // 1. 枚举本机网卡，跳过回环（名称以 lo 开头）和全零地址
    auto interfaces = SockUtil::getInterfaceList();
    for (auto obj : interfaces) {
        std::string local_ip = obj["ip"];
        if (toolkit::start_with(obj["name"], "lo") || local_ip == "0.0.0.0" || local_ip == "::") {
            DebugL << "skip interace: " << obj["name"] << " " << local_ip;
            continue;
        }

        try {
            // 2. host candidate：本端凭据 + 与目标相同的传输类型
            CandidateInfo candidate;
            candidate._type = CandidateInfo::AddressType::HOST;
            candidate._ufrag = getUfrag();
            candidate._pwd = getPassword();
            candidate._transport = candidate_tuple->_transport;

            // 3. 在该网卡上创建 socket（系统分配端口，软绑定到目标地址），host candidate 的地址与 base 都是该 socket 的本地地址
            auto socket = createSocket(candidate_tuple->_transport, candidate_tuple->_addr._host, candidate_tuple->_addr._port, local_ip);
            _socket_candidate_manager.addHostSocket(socket);
            candidate._addr._host = candidate._base_addr._host = local_ip;
            candidate._addr._port = candidate._base_addr._port = socket->get_local_port();

            TraceL << "gathering local candidate " << candidate.dumpString() << " from stun server " << candidate_tuple->_addr.dumpString();

            // 4. 上报 host candidate；需要时复用同一 socket 向 STUN 服务器请求 srflx（srflx 的 base 即该 host 地址）
            auto pair = std::make_shared<Pair>(std::move(socket));
            onGatheringCandidate(pair, candidate);
            if (gathering_rflx) {
                gatheringSrflxCandidate(pair);
            }

            // 5. 需要 relay 时另建一个 socket 专门与 TURN 服务器通信（与 host socket 分开，便于区分本地 candidate）
            if (gathering_relay) {
                //TODO: 代优化relay_socket 复用host socket当前SocketCandidateManager数据结构不支持
                auto relay_socket = createSocket(candidate_tuple->_transport, candidate_tuple->_addr._host, candidate_tuple->_addr._port, local_ip);
                _socket_candidate_manager.addRelaySocket(relay_socket);
                gatheringRelayCandidate(std::make_shared<Pair>(std::move(relay_socket)));
            }
        } catch (std::exception &ex) {
            // 单块网卡失败（如目标地址不是 IP 字面量、传输类型不支持）不影响其他网卡
            WarnL << ex.what();
        }
    }
}

void IceAgent::connectivityCheck(CandidateInfo& candidate) {
    TraceL << candidate.dumpString();
    // 1. 有新远端 candidate 时回到 Running（注意：即使已 Completed 也会被重置）
    setState(IceAgent::State::Running);
    // 2. 远端 candidate 去重（按地址/端口/优先级/传输/安全属性），重复的直接忽略
    auto ret = _remote_candidates.emplace(candidate);
    if (ret.second) {
        // 3. 与每个传输类型匹配的 host socket 组成 pair（对端地址即远端 candidate 地址），加入 check list 并立即检查
        bool udp = candidate._transport == CandidateTuple::TransportType::UDP;
        for (auto& socket : _socket_candidate_manager._host_sockets) {
            if (udp != (socket->getSock()->sockType() == SockNum::Sock_UDP)) {
                continue;
            }
            auto pair = std::make_shared<Pair>(socket, candidate._addr._host, candidate._addr._port);
            addToChecklist(pair, candidate);
        }

        // 4. 已有本地 relay candidate 时，再经 TURN 中继对该远端 candidate 做检查
        if (_socket_candidate_manager._has_relayed_candidate) {
            localRelayedConnectivityCheck(candidate);
        }
    }

}

void IceAgent::localRelayedConnectivityCheck(CandidateInfo& candidate) {
    TraceL << candidate.dumpString();
    for (auto &socket: _socket_candidate_manager._relay_sockets) {
        // 1. relay socket 的对端是 TURN 服务器
        auto local_relay_pair = std::make_shared<Pair>(socket, _ice_server->_addr._host, _ice_server->_addr._port);
        // 2. 先请求 TURN 服务器为远端地址安装权限（本地也会立即登记权限），否则服务器不会转发
        auto peer_addr = SockUtil::make_sockaddr(candidate._addr._host.data(), candidate._addr._port);
        sendCreatePermissionRequest(local_relay_pair, peer_addr);

        // 3. 标记中继目标后加入 check list：此后经该 pair 发出的 Binding 会被封装为 Send indication / ChannelData。
        //    由于不等待 CreatePermission 响应，首个检查可能早于服务器授权，失败后依赖 STUN 重传
        local_relay_pair->_relayed_addr = std::make_shared<sockaddr_storage>(peer_addr);
        addToChecklist(local_relay_pair, candidate);
    }
}

void IceAgent::nominated(const Pair::Ptr& pair, CandidateTuple& candidate) {
    // TraceL;
    // std::bind 按值保存 candidate（切片为 CandidateTuple 拷贝），响应回调时使用该拷贝，不依赖调用方对象的生命周期
    auto handler = std::bind(&IceAgent::handleNominatedResponse, this, placeholders::_1, placeholders::_2, candidate);
    sendBindRequest(pair, candidate, true, std::move(handler));
}

void IceAgent::sendSendIndication(const sockaddr_storage& peer_addr, const Buffer::Ptr& buffer, const Pair::Ptr& pair) {
    // TraceL;
    // Send indication 不需要响应、不登记事务；XOR-PEER-ADDRESS 指定远端 peer，DATA 携带负载
    auto packet = std::make_shared<SendIndicationPacket>();

    auto attr_peer_address = std::make_shared<StunAttrXorPeerAddress>(packet->getTransactionId());
    attr_peer_address->setAddr(peer_addr);
    packet->addAttribute(std::move(attr_peer_address));

    auto attr_data = std::make_shared<StunAttrData>();
    attr_data->setData(buffer->data(), buffer->size());
    packet->addAttribute(std::move(attr_data));

    sendPacket(packet, pair);
}

void IceAgent::gatheringSrflxCandidate(const Pair::Ptr& pair) {
    // TraceL;
    auto handle = std::bind(&IceAgent::handleGatheringCandidateResponse, this, placeholders::_1, placeholders::_2);
    sendBindRequest(pair, std::move(handle));
}

void IceAgent::gatheringRelayCandidate(const Pair::Ptr &pair) {
    // TraceL;
    sendAllocateRequest(pair);
}

void IceAgent::connectivityCheck(const Pair::Ptr &pair, CandidateTuple& candidate) {
    // TraceL;
    auto handler = std::bind(&IceAgent::handleConnectivityCheckResponse, this, placeholders::_1, placeholders::_2, candidate);
    sendBindRequest(pair, candidate, false, std::move(handler));
}

void IceAgent::tryTriggerredCheck(const Pair::Ptr& pair) {
    // DebugL;
    //FIXME 暂不实现,因为当前实现基本收到candidate就会发起check
}

void IceAgent::sendBindRequest(const Pair::Ptr& pair, MsgHandler handler) {
    // TraceL;
    auto packet = std::make_shared<BindingPacket>();
    packet->setUfrag(_ufrag);
    packet->setPassword(_password);
    packet->setPeerUfrag(_ice_server->_ufrag);
    packet->setPeerPassword(_ice_server->_pwd);

    // 发给公共 STUN 服务器的普通 Binding：不带 MESSAGE-INTEGRITY 与 FINGERPRINT。
    // 注意响应校验 checkResponseAuthentication() 要求响应带 FINGERPRINT，不带的 STUN 服务器响应会被拒绝
    packet->setNeedFingerprint(false);
    packet->setNeedMessageIntegrity(false);
    sendRequest(packet, pair, std::move(handler));
}

void IceAgent::sendBindRequest(const Pair::Ptr& pair, CandidateTuple& candidate, bool use_candidate, MsgHandler handler) {
    // TraceL;
    // 1. 凭据：请求的 MESSAGE-INTEGRITY 用对端 password 计算（serialize 对请求使用 peer 凭据），
    //    同时记录对端凭据供 checkResponseAuthentication() 校验响应
    auto packet = std::make_shared<BindingPacket>();
    packet->setUfrag(_ufrag);
    packet->setPassword(_password);
    packet->setPeerUfrag(candidate._ufrag);
    packet->setPeerPassword(candidate._pwd);

    // 2. USERNAME = "对端ufrag:本端ufrag"（RFC 8445 §7.2.2）
    auto attr_username = std::make_shared<StunAttrUserName>();
    attr_username->setUsername(candidate._ufrag + ":" + _ufrag);
    packet->addAttribute(std::move(attr_username));

    // 3. 按当前角色携带 ICE-CONTROLLING / ICE-CONTROLLED 及 tiebreaker，供对端检测角色冲突
    if (getRole() == Role::Controlling) {
        auto attr_icecontrolling = std::make_shared<StunAttrIceControlling>();
        attr_icecontrolling->setTiebreaker(_tiebreaker);
        packet->addAttribute(std::move(attr_icecontrolling));
    } else {
        auto attr_icecontrolled = std::make_shared<StunAttrIceControlled>();
        attr_icecontrolled->setTiebreaker(_tiebreaker);
        packet->addAttribute(std::move(attr_icecontrolled));
    }

    // 4. 提名时携带 USE-CANDIDATE
    if (use_candidate) {
        auto attr_use_candidate = std::make_shared<StunAttrUseCandidate>();
        packet->addAttribute(std::move(attr_use_candidate));
    }

    // 5. PRIORITY：这里填的是远端 candidate 的优先级；RFC 8445 §7.1.1 要求填写
    //    本端若产生 peer-reflexive candidate 时应有的优先级（type preference 110）
    if (candidate._priority != 0) {
        auto attr_priority = std::make_shared<StunAttrPriority>();
        attr_priority->setPriority(candidate._priority);
        packet->addAttribute(std::move(attr_priority));
    }

    sendRequest(packet, pair, std::move(handler));
}

void IceAgent::sendAllocateRequest(const Pair::Ptr& pair) {
    // TraceL;
    // 1. 首个 Allocate 不带 MESSAGE-INTEGRITY：TURN 服务器会回 401 + NONCE/REALM，
    //    随后 processUnauthorizedResponse() 用长期凭据（_ice_server 的用户名/密码）重发
    auto packet = std::make_shared<AllocatePacket>();
    packet->setNeedMessageIntegrity(false);
    packet->setUfrag(_ufrag);
    packet->setPassword(_password);
    packet->setPeerUfrag(_ice_server->_ufrag);
    packet->setPeerPassword(_ice_server->_pwd);

    // 2. USERNAME 为 TURN 用户名
    auto attr_username = std::make_shared<StunAttrUserName>();
    attr_username->setUsername(_ice_server->_ufrag);
    packet->addAttribute(std::move(attr_username));

    // 3. REQUESTED-TRANSPORT 固定为 UDP（WebRTC 媒体只走 UDP 中继）
    auto attr_requested_transport = std::make_shared<StunAttrRequestedTransport>();
    attr_requested_transport->setProtocol(StunAttrRequestedTransport::Protocol::UDP);
    packet->addAttribute(std::move(attr_requested_transport));

    auto handler = std::bind(&IceAgent::handleAllocateResponse, this, placeholders::_1,  placeholders::_2);
    sendRequest(packet, pair, std::move(handler));
}

void IceAgent::sendCreatePermissionRequest(const Pair::Ptr& pair, const sockaddr_storage& peer_addr) {
    // TraceL;

    // 1. 乐观地先在本地登记/刷新权限（不等服务器确认），使本端立刻允许向该 peer 发送中继数据
    addPermission(peer_addr);

    // 2. 构造 CreatePermission：USERNAME 为 TURN 用户名，XOR-PEER-ADDRESS 为要授权的 peer；
    //    未预先带 NONCE/REALM，标准 TURN 服务器会先回 401，再由 processUnauthorizedResponse() 重发
    auto packet = std::make_shared<CreatePermissionPacket>();
    packet->setUfrag(_ufrag);
    packet->setPassword(_password);
    packet->setPeerUfrag(_ice_server->_ufrag);
    packet->setPeerPassword(_ice_server->_pwd);

    auto attr_username = std::make_shared<StunAttrUserName>();
    attr_username->setUsername(_ice_server->_ufrag);
    packet->addAttribute(std::move(attr_username));
    auto attr_peer_address = std::make_shared<StunAttrXorPeerAddress>(packet->getTransactionId());
    attr_peer_address->setAddr(peer_addr);
    packet->addAttribute(std::move(attr_peer_address));

    auto handler = std::bind(&IceAgent::handleCreatePermissionResponse, this, placeholders::_1, placeholders::_2, peer_addr);
    sendRequest(packet, pair, std::move(handler));
}

void IceAgent::sendChannelBindRequest(const Pair::Ptr& pair, uint16_t channel_number, const sockaddr_storage& peer_addr) {
    // TraceL;
    // 构造 ChannelBind：USERNAME + CHANNEL-NUMBER + XOR-PEER-ADDRESS；成功后在 handleChannelBindResponse() 中登记绑定
    auto packet = std::make_shared<ChannelBindPacket>();
    packet->setUfrag(_ufrag);
    packet->setPassword(_password);
    packet->setPeerUfrag(_ice_server->_ufrag);
    packet->setPeerPassword(_ice_server->_pwd);

    auto attr_username = std::make_shared<StunAttrUserName>();
    attr_username->setUsername(_ice_server->_ufrag);
    packet->addAttribute(std::move(attr_username));

    auto attr_channel_number = std::make_shared<StunAttrChannelNumber>();
    attr_channel_number->setChannelNumber(channel_number);
    packet->addAttribute(std::move(attr_channel_number));

    auto attr_peer_address = std::make_shared<StunAttrXorPeerAddress>(packet->getTransactionId());
    attr_peer_address->setAddr(peer_addr);
    packet->addAttribute(std::move(attr_peer_address));

    auto handler = std::bind(&IceAgent::handleChannelBindResponse, this, placeholders::_1, placeholders::_2, channel_number, peer_addr);
    sendRequest(packet, pair, std::move(handler));
}

void IceAgent::handleBindingRequest(const StunPacket::Ptr& packet, const Pair::Ptr& pair) {
    // TraceL;
    // 1. 取出对端声明的角色属性（ICE-CONTROLLING / ICE-CONTROLLED）与 PRIORITY（PRIORITY 当前未使用）
    auto controlling = packet->getAttribute<StunAttrIceControlling>();
    auto controlled = packet->getAttribute<StunAttrIceControlled>();
    auto priority = packet->getAttribute<StunAttrPriority>();

    //角色冲突
    // 2. 角色冲突处理（双方声明同一角色时按 tiebreaker 比较）：
    //    - 双方都是 Controlling：对端 tiebreaker 大则本端降为 Controlled 并继续正常应答；否则回 487 Role Conflict
    //    - 双方都是 Controlled：对端 tiebreaker 大则本端升为 Controlling；否则回 487
    //    注意：Controlled 分支的胜负判定方向与 RFC 8445 §7.3.1.1 相反（RFC 中 tiebreaker 大的一方应成为 Controlling）
    if (controlling && getRole() == Role::Controlling) {
        if (controlling->getTiebreaker() > _tiebreaker) {
            setRole(Role::Controlled);
            InfoL << "role conflict, election fail, change role to controlled";
        } else {
            InfoL << "role conflict, election success in controlling, send error";
            auto response = packet->createErrorResponse(StunAttrErrorCode::Code::RoleConflict);
            response->setUfrag(_ufrag);
            response->setPassword(_password);
            auto attr_icecontrolling = std::make_shared<StunAttrIceControlling>();
            attr_icecontrolling->setTiebreaker(_tiebreaker);
            response->addAttribute(std::move(attr_icecontrolling));
            return sendPacket(response, pair);
        }
    } else if (controlled && getRole() == Role::Controlled) {
        if (controlled->getTiebreaker() > _tiebreaker) {
            setRole(Role::Controlling);
            InfoL << "rule conflict, election fail, change role to controlling";
        } else {
            InfoL << "rule conflict, election success in controlled, send error";
            auto response = packet->createErrorResponse(StunAttrErrorCode::Code::RoleConflict);
            response->setUfrag(_ufrag);
            response->setPassword(_password);
            auto attr_icecontrolled = std::make_shared<StunAttrIceControlled>();
            attr_icecontrolled->setTiebreaker(_tiebreaker);
            response->addAttribute(std::move(attr_icecontrolled));
            return sendPacket(response, pair);
        }
    }

    // 3. 构造 Binding Success Response，用本端 ICE 密码计算 MESSAGE-INTEGRITY
    auto response = packet->createSuccessResponse();
    response->setUfrag(_ufrag);
    response->setPassword(_password);

    // 4. 确定对端的反射地址：经 TURN 中继收到时取 relayed 地址（对端在中继上看到的真实地址），否则取 socket 层 peer 地址
    sockaddr_storage peer_addr;
    if (!pair->get_relayed_addr(peer_addr)) {
        pair->get_peer_addr(peer_addr);
    }

    // Add XOR-MAPPED-ADDRESS.
    auto attr_xor_mapped_address = std::make_shared<StunAttrXorMappedAddress>(response->getTransactionId());
    attr_xor_mapped_address->setAddr(peer_addr);
    response->addAttribute(std::move(attr_xor_mapped_address));

    // 5. 分支：
    //    - 带 USE-CANDIDATE 且本端为 Controlled：缓存应答到 _nominated_response，由 onCompleted() 选定该 pair 后再发送
    //    - 带 USE-CANDIDATE 但本端为 Controlling：不回任何应答（疑似遗漏，对端会一直重传）
    //    - 普通连通性检查：立即回应答，并对该 pair 发起 triggered check（RFC 8445 §7.3.1.4）
    if (packet->hasAttribute(StunAttribute::Type::USE_CANDIDATE)) {
        if (getRole() == Role::Controlled) {
            _nominated_response = response;
            onCompleted(pair);
        }
    } else {
        sendPacket(response, pair);
        tryTriggerredCheck(pair);
    }

}

void IceAgent::handleGatheringCandidateResponse(const StunPacket::Ptr& packet, const Pair::Ptr& pair) {
    // TraceL; 

    if (StunPacket::Class::SUCCESS_RESPONSE != packet->getClass()) {
        WarnL << "fail, get response: " << packet->dumpString();
        return;
    }

    // 1. 从 STUN 服务器应答中取 XOR-MAPPED-ADDRESS，即本端在 NAT 外的公网映射地址
    //    注意：缺失时 sendErrorResponse 对应答报文调用 createErrorResponse 会触发 CHECK 抛异常，且之后未 return，会解引用空指针
    auto srflx = packet->getAttribute<StunAttrXorMappedAddress>();
    if (!srflx) {
        WarnL << "Binding request missing XOR_MAPPED_ADDRESS attribute";
        sendErrorResponse(packet, pair, StunAttrErrorCode::Code::BadRequest);
    }

    // 2. 生成 SRFLX 候选：addr 为映射地址，base 为发出请求的本地 socket 地址，然后交给 onGatheringCandidate() 上报并入 checklist
    CandidateInfo candidate;
    candidate._type = CandidateInfo::AddressType::SRFLX;
    candidate._addr._host = srflx->getIp();
    candidate._addr._port = srflx->getPort();
    candidate._base_addr._host = pair->get_local_ip();
    candidate._base_addr._port = pair->get_local_port();
    candidate._ufrag = getUfrag();
    candidate._pwd = getPassword();
    onGatheringCandidate(pair, candidate);
}

void IceAgent::handleConnectivityCheckResponse(const StunPacket::Ptr& packet, const Pair::Ptr& pair, CandidateTuple& candidate) {
    // TraceL;

    // 1. 错误应答：仅处理 487 Role Conflict，按 tiebreaker 决定是否切换角色，切换后对同一候选重新发起连通性检查。
    //    注意：processResponse() 会在调用 handler 前丢弃非 401 的错误应答，因此本分支实际不可达
    if (StunPacket::Class::SUCCESS_RESPONSE != packet->getClass()) {
        WarnL << "fail, get response: " << packet->dumpString();
        if (packet->getErrorCode() == StunAttrErrorCode::Code::RoleConflict) {
            InfoL << "process Role Conflict";

            auto controlling = packet->getAttribute<StunAttrIceControlling>();
            auto controlled = packet->getAttribute<StunAttrIceControlled>();
            //角色冲突
            if (controlling && getRole() == Role::Controlling) {
                if (controlling->getTiebreaker() > _tiebreaker) {
                    InfoL << "rule conflict, election fail, change role to controlled";
                    setRole(Role::Controlled);
                } else {
                    InfoL << "rule conflict, election success in controlling, skip";
                    return;
                }
            } else if (controlled && getRole() == Role::Controlled) {
                if (controlled->getTiebreaker() > _tiebreaker) {
                    InfoL << "rule conflict, election fail, change role to controlling";
                    setRole(Role::Controlling);
                } else {
                    InfoL << "rule conflict, election success in controlled, skip";
                    return;
                }
            }
            connectivityCheck(pair, candidate);
        }
        return;
    }

    // 2. 成功应答：XOR-MAPPED-ADDRESS 是对端看到的本端地址（缺失时同样存在 CHECK 抛异常/空指针问题）
    auto srflx = packet->getAttribute<StunAttrXorMappedAddress>();
    if (!srflx) {
        WarnL << "Binding request missing XOR_MAPPED_ADDRESS attribute";
        sendErrorResponse(packet, pair, StunAttrErrorCode::Code::BadRequest);
    }

    // 3. 非中继路径时，把映射地址作为 PRFLX（peer reflexive）候选上报；去重由 onGatheringCandidate() 负责
    if (!pair->_relayed_addr) {
        //relay的消息不添加PRFLX candidaite
        CandidateInfo preflx_candidate;
        preflx_candidate._type = CandidateInfo::AddressType::PRFLX;
        preflx_candidate._addr._host = srflx->getIp();
        preflx_candidate._addr._port = srflx->getPort();
        preflx_candidate._base_addr._host = pair->get_local_ip();
        preflx_candidate._base_addr._port = pair->get_local_port();
        preflx_candidate._ufrag = getUfrag();
        preflx_candidate._pwd = getPassword();
        onGatheringCandidate(pair, preflx_candidate);
    }

    // 4. 连通性检查成功：交给 onConnected() 把该 pair 标为 Succeeded、加入 valid list，并在 Controlling 时触发提名
    DebugL << "get candidate type preflx: " << srflx->getIp() << ":" << srflx->getPort();
    onConnected(pair);
}

void IceAgent::handleNominatedResponse(const StunPacket::Ptr& packet, const Pair::Ptr& pair, CandidateTuple& candidate) {
    // TraceL;

    // 1. 错误应答：仅处理 487 Role Conflict。Controlling 方输掉选举时降为 Controlled 并直接返回（不再提名）；
    //    Controlled 方输掉时升为 Controlling 并重新提名。
    //    注意：非 487 的错误应答会落到下面的成功路径（不过 processResponse() 已提前丢弃这些应答，实际不可达）
    if (StunPacket::Class::SUCCESS_RESPONSE != packet->getClass()) {
        WarnL << "fail, get response: " << packet->dumpString();
        if (packet->getErrorCode() == StunAttrErrorCode::Code::RoleConflict) {
            //角色冲突
            InfoL << "process Role Conflict";
            auto controlling = packet->getAttribute<StunAttrIceControlling>();
            auto controlled = packet->getAttribute<StunAttrIceControlled>();
            if (controlling && getRole() == Role::Controlling) {
                if (controlling->getTiebreaker() > _tiebreaker) {
                    InfoL << "rule conflict, election fail, change role to controlled";
                    setRole(Role::Controlled);
                    return;
                } else {
                    InfoL << "rule conflict, election success in controlling, skip";
                    return;
                }
            } else if (controlled && getRole() == Role::Controlled) {
                if (controlled->getTiebreaker() > _tiebreaker) {
                    InfoL << "rule conflict, election fail, change role to controlling";
                    setRole(Role::Controlling);
                } else {
                    InfoL << "rule conflict, election success in controlled, skip";
                    return;
                }
            }
            nominated(pair, candidate);
            return;
        }
    }

    // 2. 提名请求（USE-CANDIDATE）得到成功应答：该 pair 成为选中 pair，ICE 完成
    auto srflx = packet->getAttribute<StunAttrXorMappedAddress>();
    if (!srflx) {
        WarnL << "Binding request missing XOR_MAPPED_ADDRESS attribute";
        sendErrorResponse(packet, pair, StunAttrErrorCode::Code::BadRequest);
    }

    onCompleted(pair);
}

void IceAgent::handleAllocateResponse(const StunPacket::Ptr& packet, const Pair::Ptr& pair) {
    // TraceL;

    // 1. 错误应答只打印日志（486 Allocation Quota Reached 也只是打印，未实现回退）；401 已在 processUnauthorizedResponse() 中处理
    if (StunPacket::Class::SUCCESS_RESPONSE != packet->getClass()) {
        WarnL << "fail, get response: " << packet->dumpString() << ", errorCode: " << (uint16_t)packet->getErrorCode();
        if (packet->getErrorCode() == StunAttrErrorCode::Code::AllocationQuotaReached) {
            InfoL << "use stun retry";
        }
        return;
    }

    // 2. Allocate 成功应答中的 XOR-MAPPED-ADDRESS（本端的 srflx 地址）；当前只做存在性检查，SRFLX 上报代码已被 #if 0 关闭
    auto srflx = packet->getAttribute<StunAttrXorMappedAddress>();
    if (!srflx) {
        WarnL << "Binding request missing XOR_MAPPED_ADDRESS attribute";
        sendErrorResponse(packet, pair, StunAttrErrorCode::Code::BadRequest);
    }

#if 0
    CandidateInfo candidate;
    candidate._type = CandidateInfo::AddressType::SRFLX;
    candidate._addr._host = srflx->getAddrString();
    candidate._addr._port = srflx->getPort();
    candidate._base_addr._host = pair->get_local_ip();
    candidate._base_addr._port = pair->get_local_port();
    candidate._ufrag = getUfrag();
    candidate._pwd = getPassword();
    onGatheringCandidate(pair, candidate);
#endif

    // 3. XOR-RELAYED-ADDRESS：TURN 服务器为本端分配的中继地址（缺失时同样存在 CHECK 抛异常/空指针问题）
    auto relay = packet->getAttribute<StunAttrXorRelayedAddress>();
    if (!relay) {
        WarnL << "Binding request missing XOR_RELAYED_ADDRESS attribute";
        sendErrorResponse(packet, pair, StunAttrErrorCode::Code::BadRequest);
    }

    // 4. 生成 RELAY 候选：addr 与 base 都填中继地址
    CandidateInfo candidate;
    candidate._type = CandidateInfo::AddressType::RELAY;
    candidate._addr._host = relay->getIp();
    candidate._addr._port = relay->getPort();
    candidate._base_addr._host = relay->getIp();
    candidate._base_addr._port = relay->getPort();
    candidate._ufrag = getUfrag();
    candidate._pwd = getPassword();

    TraceL << "get local candidate type "  << candidate.dumpString()
           << ", by srflx addr " << srflx->getIp() << " : " << srflx->getPort()
           << ", by host addr " << pair->get_local_ip() << " : " << pair->get_local_port();
    onGatheringCandidate(pair, candidate);
}

void IceAgent::handleCreatePermissionResponse(const StunPacket::Ptr& packet, const Pair::Ptr& pair, const sockaddr_storage& peer_addr) {
    // TraceL; 

    if (StunPacket::Class::SUCCESS_RESPONSE != packet->getClass()) {
        WarnL << "CreatePermission failed, response: " << packet->dumpString();
        return;
    }

    // TraceL << "CreatePermission successfully";

    // 权限建立成功后为该 peer 申请一个通道号并发 ChannelBind，以便后续用 4 字节头的 ChannelData 代替 Send/Data Indication。
    // 注意：next_channel 是函数内 static，被进程内所有 IceAgent 实例共享（仅在单 poller 线程下安全），
    // 且回绕后可能与仍在使用的绑定冲突；RFC 8656 已将上限收窄为 0x4FFF
    static uint16_t next_channel = 0x4000; // 有效范围是 0x4000-0x7FFF
    uint16_t channel_number = next_channel++;
    if (next_channel > 0x7FFF) {
        next_channel = 0x4000; // 循环使用通道号
    }

    sendChannelBindRequest(pair, channel_number, peer_addr);
}

void IceAgent::handleChannelBindResponse(const StunPacket::Ptr& packet, const Pair::Ptr& pair, uint16_t channel_number, const sockaddr_storage& peer_addr) {
    // TraceL;

    if (StunPacket::Class::SUCCESS_RESPONSE != packet->getClass()) {
        WarnL << "ChannelBind failed, response: " << packet->dumpString();
        return;
    }

    InfoL << "ChannelBind success, channel_number=" << channel_number 
          << ", peer_addr=" << addrToStr(peer_addr)
          << ", pair: " << pair->dumpString(2);

    // 服务器确认绑定后才在本地登记 channel -> peer 映射，此后 sendRelayPacket() 优先走 ChannelData
    addChannelBind(channel_number, peer_addr);
}

void IceAgent::handleDataIndication(const StunPacket::Ptr& packet, const Pair::Ptr& pair) {
    // TraceL;

    // 检查必要的属性
    auto peer_addr = packet->getAttribute<StunAttrXorPeerAddress>();
    auto data = packet->getAttribute<StunAttrData>();

    if (!peer_addr || !data) {
        WarnL << "Data indication missing required attributes";
        return;
    }

    // 获取对端地址
    auto addr = peer_addr->getAddr();

    // 检查是否有对应peer地址的权限
    if (!hasPermission(addr)) {
        WarnL << "No permission exists for peer address";
        return;
    }

    // 获取数据
    auto buffer = data->getData();

    // 创建一个新的缓冲区
    auto recv_buffer = BufferRaw::create(buffer.size());
    recv_buffer->assign(buffer.data(), buffer.size());

    DebugL << "Received Data indication from peer: " << addrToStr(addr) << ", size: " << buffer.size();

    // 通知上层收到数据
    // 注意：这里直接修改了调用方传入的 pair 的 _relayed_addr（handleChannelData 则是复制一份新 Pair 再修改），
    // 以便上层回包时经 TURN 中继发往真实 peer 地址
    pair->_relayed_addr = std::make_shared<sockaddr_storage>();
    memcpy(pair->_relayed_addr.get(), &addr, sizeof(addr));
    _listener->onIceTransportRecvData(recv_buffer, pair);
}

void IceAgent::handleChannelData(uint16_t channel_number, const char* data, size_t len, const Pair::Ptr& pair) {
    // TraceL << "Received ChannelData message, channel number: " << channel_number;

    // 查找该通道号对应的目标地址
    auto it = _channel_bindings.find(channel_number);
    if (it == _channel_bindings.end()) {
        WarnL << "No binding found for channel number: " << channel_number;
        return;
    }
 
    // 获取目标地址
    sockaddr_storage addr = it->second;

    // 创建一个新的缓冲区用于转发
    auto buffer = BufferRaw::create(len);
    buffer->assign(data, len);

    // 复制一份 Pair 并把 _relayed_addr 设为该通道绑定的 peer 地址，再交给上层（不修改原 pair）
    auto channel_pair = std::make_shared<Pair>(*pair);
    channel_pair->_relayed_addr = std::make_shared<sockaddr_storage>();
    memcpy(channel_pair->_relayed_addr.get(), &addr, sizeof(addr));
    _listener->onIceTransportRecvData(buffer, channel_pair);
}

void IceAgent::onGatheringCandidate(const Pair::Ptr& pair, CandidateInfo& candidate) {
    // 1. 按候选类型计算优先级（RFC 8445 §5.1.2.1 公式）
    candidate._priority = calIceCandidatePriority(candidate._type);
    InfoL << "got candidate "  << candidate.dumpString();

    // 使用_socket_candidate_manager替代_local_candidates进行5元组重复检查
    if (!_socket_candidate_manager.addMapping(pair->_socket, candidate)) {
        InfoL << "has same 5 tuple, skip";
        return;
    }

    // 2. 新候选通知上层（通常用于 trickle ICE 下发 candidate）
    _listener->onIceTransportGatheringCandidate(pair, candidate);

    // 3. 新得到 RELAY 候选时，对已知的所有远端候选补做经中继的连通性检查（内部会先 CreatePermission）
    //    注意：localRelayedConnectivityCheck() 遍历所有中继 socket，多次获得 RELAY 候选时可能重复加入 pair
    //如果是REALY,当前的所有PEER Candidate进行CreatePermission
    if (candidate._type == CandidateInfo::AddressType::RELAY) {
        _socket_candidate_manager._has_relayed_candidate = true;
        for (auto remote_candidate : _remote_candidates) {
            localRelayedConnectivityCheck(remote_candidate);
        }
    }
}

void IceAgent::onConnected(const IceTransport::Pair::Ptr& pair) {
    DebugL << "get connectivity check pair: " << pair->dumpString(2);

    // 1. 只在 Running 状态处理（Nominated/Completed 后的检查成功直接忽略）
    if (getState() != State::Running) {
        InfoL << "ice state: "<< stateToString(getState()) << " is not running, skip";
        return;
    }

    TraceL << "checklist size: " << _check_list.size();
    // 2. 在 checklist 中找与该 Pair 五元组相同的候选对：
    //    跳过 Frozen/Waiting（尚未发出检查），其余标记为 Succeeded，经 ICE 传输策略过滤后加入 valid list
    //    注意：策略不通过时用的是 return 而非 continue，会跳过剩余候选对以及第 4 步的 _nominated_pair 处理
    //判断ConnectivityCheck的pair是否在checklist中,存在的话加入到validlist
    for (auto &candidate_pair : _check_list) {
        auto &pair_it = candidate_pair->_local_pair;
        auto &remote_candidate = candidate_pair->_remote_candidate;
        auto &state = candidate_pair->_state;

        TraceL << "check pair " << candidate_pair->dumpString() << ", pair info: " << pair_it->dumpString(2);

        //即使是新的Peer 反射地址,也已经添加到_checklist中了
        //所以肯定会在_checklist中找到匹配项
        if (!Pair::is_same(pair_it.get(), pair.get())) {
            continue;
        }

        if (state == CandidateInfo::State::Frozen || state == CandidateInfo::State::Waiting) {
            continue;
        }

        state = CandidateInfo::State::Succeeded;

        // 检查ICE传输策略
        if (!checkIceTransportPolicy(*candidate_pair, pair)) {
            return;
        }

        InfoL << "push " << candidate_pair->dumpString() << " to valid_list";

        // 直接将候选者对添加到valid_list
        _valid_list.push_back(candidate_pair);

        // 3. Controlling 方：首个检查成功的候选对立即提名（发 USE-CANDIDATE），未按优先级择优（见 TODO）
        if (getRole() == Role::Controlling) {
            if (getState() != IceAgent::State::Nominated && getState() != IceAgent::State::Completed) {
                //TODO:need process priority
                setState(IceAgent::State::Nominated);
                nominated(pair, remote_candidate);
            }
        }
    }

    // 4. Controlled 方：若对端此前已提名但当时该 pair 不在 valid list（_nominated_pair 暂存），现在重试完成
    if (getRole() == Role::Controlled && _nominated_pair) {
        onCompleted(_nominated_pair);
    }
}

void IceAgent::onCompleted(const IceTransport::Pair::Ptr& pair) {
    // TraceL;
    // 1. Full 模式：被提名的 pair 必须已在 valid list 中（本端也检查成功过），找到则标记 _nominated 并记为选中候选对；
    //    找不到则先暂存到 _nominated_pair，等 onConnected() 再次调用。Lite 模式不做此校验
    bool found_in_valid_list = false;
    if (getImplementation() == Implementation::Full) {
        for (auto &candidate_pair : _valid_list) {
            auto &pair_it = candidate_pair->_local_pair;
            if (Pair::is_same(pair_it.get(), pair.get())) {
                candidate_pair->_nominated = true;
                _select_candidate_pair = candidate_pair;
                InfoL << "select pair: " << candidate_pair->dumpString();
                found_in_valid_list = true;
                break;
            }
        }

        if (!found_in_valid_list) {
            InfoL << "not found peer pair: ip: " << pair->get_peer_ip() << ", port: " << pair->get_peer_port() << "in valid_list, record first";
            //提名的candidate 未在_valid_list 中找到.先记录
            _nominated_pair = pair;
        }
    } else {
        //Lite 模式，不做candidate校验逻辑
        found_in_valid_list = true;
    }

    // 2. 切换选中 pair（与当前相同则不重复通知）；首次进入 Completed 并通知上层 onIceTransportCompleted()。
    //    选中 pair 发生变化时（如网络切换后重新提名）也会再次通知上层
    // 3. 若有 handleBindingRequest() 缓存的提名应答，此时才发给对端
    if (found_in_valid_list) { 

        if (setSelectedPair(pair)) {

            if (getState() != IceAgent::State::Completed) {
                setState(IceAgent::State::Completed);
            }

            _listener->onIceTransportCompleted();
            _nominated_pair = nullptr;
        }

        if (_nominated_response) {
            sendPacket(_nominated_response, pair);
            _nominated_response = nullptr;
        }
    }
}

void IceAgent::refreshPermissions() {
    if (!_ice_server || _ice_server->_schema != IceServerInfo::SchemaType::TURN) {
        return;
    }

    uint64_t now = toolkit::getCurrentMillisecond();

    // 1. 删除超过 5 分钟（TURN 权限有效期 300 s）未刷新的权限
    //    注意：sendCreatePermissionRequest() 在发送时就乐观刷新时间戳，刷新请求失败也不会让本地权限过期
    // 遍历所有权限，删除过期的权限
    for (auto it = _permissions.begin(); it != _permissions.end();) {
        if (now - it->second > 5 * 60 * 1000) {
            it = _permissions.erase(it);
        } else {
            ++it;
        }
    }

    // 2. 超过 4 分钟的权限提前刷新：用第一个中继 socket 重新发 CreatePermission
    //    （sendCreatePermissionRequest 内的 addPermission 会更新本 map 中已有 key 的时间戳）
    // 对于
    for (auto& permission : _permissions) {
        if (now - permission.second > 4 * 60 * 1000) {
            // 创建一个新的权限请求
            sockaddr_storage addr = permission.first;
            for (auto& socket : _socket_candidate_manager._relay_sockets) {
                auto pair = std::make_shared<Pair>(socket);
                sendCreatePermissionRequest(pair, addr);
                break; // 只需要使用一个本地候选项发送请求
            }
        }
    }
}

void IceAgent::refreshChannelBindings() {
    if (!_ice_server || _ice_server->_schema != IceServerInfo::SchemaType::TURN) {
        return;
    }
    uint64_t now = toolkit::getCurrentMillisecond();

    // 1. 删除超过 10 分钟的通道绑定（同时清理 _channel_bindings 与 _channel_binding_times）
    // 2. 超过 8 分钟的绑定用第一个中继 socket 重发 ChannelBind；时间戳在成功应答后由 addChannelBind() 更新
    // 遍历所有通道绑定，删除过期的绑定
    for (auto it = _channel_binding_times.begin(); it != _channel_binding_times.end();) {
        if (now - it->second > 10 * 60 * 1000) { // 通道绑定有效期为10分钟
            _channel_bindings.erase(it->first);
            it = _channel_binding_times.erase(it);
        } else {
            ++it;
        }
    }
 
    // 对于即将过期的通道绑定（例如还有2分钟过期），刷新它们
    for (auto& binding_time : _channel_binding_times) {
        if (now - binding_time.second > 8 * 60 * 1000) {
            uint16_t channel_number = binding_time.first;
            auto it = _channel_bindings.find(channel_number);
            if (it != _channel_bindings.end()) {
                sockaddr_storage addr = it->second;
                for (auto& socket : _socket_candidate_manager._relay_sockets) {
                    auto pair = std::make_shared<Pair>(socket);
                    sendChannelBindRequest(pair, channel_number, addr);
                    break; // 只需要使用一个本地候选项发送请求
                }
            }
        }
    }
}

IceAgent::Pair::Ptr IceAgent::getSelectedPair(bool try_last) {
    if (!try_last) {
        return _selected_pair;
    }
    // 回退：返回 _old_pairs 中第一个仍存活的历史 pair，顺便清理已失效的 weak_ptr
    for (auto it = _old_pairs.begin(); it != _old_pairs.end();) {
        auto pair = it->lock();
        if (!pair) {
            it = _old_pairs.erase(it);
            continue;
        }
        return pair;
    }
    return nullptr;
}

bool IceAgent::setSelectedPair(const Pair::Ptr &pair) {
    // 1. 与当前选中 pair 五元组相同则视为未变化
    if (_selected_pair && Pair::is_same(pair.get(), _selected_pair.get())) {
        return false;
    }

    // 2. 已有选中 pair：清理 _old_pairs 中失效或与旧选中 pair 重复的项，再把旧选中 pair 压到队首（weak_ptr，不延长其生命周期）
    if (_selected_pair) {
        InfoL << "Previous selected_pair: " << _selected_pair->dumpString(2);
        InfoL << "New selected_pair: " << pair->dumpString(2);
        for (auto it = _old_pairs.begin(); it != _old_pairs.end();) {
            auto pair = it->lock();
            if (!pair) {
                it = _old_pairs.erase(it);
                continue;
            }
            if (Pair::is_same(pair.get(), _selected_pair.get())) {
                // 移除和_selected_pair相同的pair，防止出现重复的pair
                it = _old_pairs.erase(it);
                continue;
            }
            ++it;
        }
        _old_pairs.push_front(_selected_pair);
    } else {
        InfoL << "Initial selected_pair: " << pair->dumpString(2);
    }
    // 3. 更新选中 pair 并通知上层
    _selected_pair = pair;
    _listener->onIceTransportSelectedTuple(_selected_pair);
    return true;
}

void IceAgent::removePair(const toolkit::SocketHelper *socket) {
    // 1. 断开的是当前选中 pair 的 socket：回退到 _old_pairs 中最近一个仍存活的 pair
    //    （getSelectedPair(true) 已清掉队首失效项，所以返回的就是队首，随后 pop_front 移除）
    // 2. 否则只从 _old_pairs 中删除使用该 socket 的项及失效项
    if (_selected_pair && _selected_pair->_socket.get() == socket) {
        _selected_pair = nullptr;
        _selected_pair = getSelectedPair(true);
        if (_selected_pair) {
            // 从旧pair列表中读取最新的pair的作为selected_pair，同时从旧pair列表中删除它
            _old_pairs.pop_front();
            _listener->onIceTransportSelectedTuple(_selected_pair);
        }
    } else {
        for (auto it = _old_pairs.begin(); it != _old_pairs.end();) {
            auto pair = it->lock();
            if (!pair) {
                it = _old_pairs.erase(it);
                continue;
            }
            // 从旧pair列表中删除socket
            if (pair->_socket.get() == socket) {
                it = _old_pairs.erase(it);
                continue;
            }
            ++it;
        }
    }
}

std::vector<IceAgent::Pair::Ptr> IceAgent::getPairs() {
    // 返回顺序：当前选中 pair 在前，其后为仍存活的历史 pair（由新到旧）；遍历时顺便清理失效项
    std::vector<Pair::Ptr> ret;
    if (_selected_pair) {
        ret.emplace_back(_selected_pair);
    }

    for (auto it = _old_pairs.begin(); it != _old_pairs.end();) {
        auto pair = it->lock();
        if (!pair) {
            it = _old_pairs.erase(it);
            continue;
        }
        ret.emplace_back(pair);
        ++it;
    }
    return ret;
}

void IceAgent::sendSocketData(const Buffer::Ptr& buf, const Pair::Ptr& pair, bool flush) {
    // 未指定 pair 时使用当前选中 pair；带 _relayed_addr 的 pair 需经 TURN 封装（ChannelData / Send Indication），否则直接发送
    auto use_pair = pair? pair : getSelectedPair();

    if (use_pair == nullptr) {
        WarnL << "pair should not be nullptr";
        return;
    }

    if (use_pair->_relayed_addr) {
        return sendRelayPacket(buf, use_pair, flush);
    }
    return sendSocketData_l(buf, use_pair, flush);
}

void IceAgent::sendRelayPacket(const Buffer::Ptr &buffer, const Pair::Ptr &pair, bool flush) {
    // TraceL;
    // 1. 复制 pair 并取出 _relayed_addr 作为真实 peer 地址；复制品清空 _relayed_addr，表示实际发往 TURN 服务器
    auto forward_pair = std::make_shared<Pair>(*pair);
    auto peer_addr = std::move(forward_pair->_relayed_addr);
    forward_pair->_relayed_addr = nullptr;

    // 2. 本地没有该 peer 的权限则丢弃（TURN 服务器也会丢弃无权限数据）
    if (!hasPermission(*peer_addr)) {
        WarnL << "No permission exists for peer: " << addrToStr(*peer_addr);
        return;
    }

    // 3. 已有通道绑定时用 ChannelData（4 字节头，开销小），否则退回 Send Indication（36 字节以上的 STUN 头）
    uint16_t channel_number;
    if (hasChannelBind(*peer_addr, channel_number)) {
        sendChannelData(channel_number, buffer, forward_pair);
    } else {
        sendSendIndication(*peer_addr, buffer, forward_pair);
    }
}

CandidateInfo IceAgent::getLocalCandidateInfo(const Pair::Ptr& pair) {
    // 从socket_candidate_manager中查找对应的本地候选者信息
    for (const auto& socket_candidates : _socket_candidate_manager.socket_to_candidates) {
        if (socket_candidates.first == pair->_socket) {
            // 找到对应socket的候选者列表，选择第一个(host类型)作为默认
            if (!socket_candidates.second.empty()) {
                return socket_candidates.second[0];
            }
        }
    }

    throw std::invalid_argument("No candidate found for the specified socket pair");
}

void IceAgent::addToChecklist(const Pair::Ptr& pair, CandidateInfo& remote_candidate) {
    // 1. 取该 socket 对应的本地候选（找不到时 getLocalCandidateInfo 抛 invalid_argument，被下方 catch 吞掉并打印）
    // 2. 构造 CandidatePair（复制一份 Pair 以免与调用方共享），直接置为 InProgress（未经 Frozen/Waiting 调度），加入 checklist
    // 3. 按 CandidatePair::operator< 重新排序 checklist
    // 4. 立即对该候选对发起连通性检查
    try {
        //TODO: 优化checklist
        CandidateInfo local_candidate = getLocalCandidateInfo(pair);
        auto candidate_pair = std::make_shared<CandidatePair>(std::make_shared<Pair>(*pair), remote_candidate, local_candidate);
        candidate_pair->_state = CandidateInfo::State::InProgress;
        _check_list.push_back(candidate_pair);

        std::sort(_check_list.begin(), _check_list.end(), [] (
            const std::shared_ptr<CandidatePair>& a, const std::shared_ptr<CandidatePair>& b) {
            return *a < *b;
        });

        InfoL << "connectivity check candidate pair " << candidate_pair->dumpString() << ", pair info: " << pair->dumpString(2);

        connectivityCheck(std::make_shared<Pair>(*pair), remote_candidate);
    } catch (std::exception &ex) {
        WarnL << ex.what();
    }
}

void IceTransport::checkRequestTimeouts() {
    uint64_t now = toolkit::getCurrentMillisecond();
    GET_CONFIG(uint32_t, max_retry, kMaxStunRetry);
    // 遍历所有未完成事务：到期且已达 max_retry 次重传则删除（不通知 handler，调用方无法感知超时）；否则重传
    for (auto it = _response_handlers.begin(); it != _response_handlers.end();) {
        auto& transaction_id = it->first;
        auto& req_info = it->second;
        
        // 检查是否超时
        if (now >= req_info._next_timeout) {
            if (req_info._retry_count >= max_retry) {
                // 超过最大重传次数，放弃请求并清理
                WarnL << "STUN request timeout after " << max_retry 
                      << " retries, transaction_id: " << hexdump(transaction_id.data(), transaction_id.size());
                it = _response_handlers.erase(it);
                continue;
            } else {
                // 执行重传
                retransmitRequest(transaction_id, req_info);
            }
        }
        ++it;
    }
}

void IceTransport::retransmitRequest(const std::string& transaction_id, RequestInfo& req_info) {
    // 增加重传次数
    req_info._retry_count++;
    
    // RTO翻倍（指数退避）
    req_info._rto *= 2;
    
    // 计算下次超时时间
    uint64_t now = toolkit::getCurrentMillisecond();
    req_info._next_timeout = now + req_info._rto;

#if 0
    TraceL << "Retransmitting STUN request (attempt " << req_info._retry_count
          << "/" << RequestInfo::MAX_RETRIES << "), RTO: " << req_info._rto
          << "ms, transaction_id: " << hexdump(transaction_id.data(), transaction_id.size());
#endif
    
    // 重新发送请求包
    sendPacket(req_info._request, req_info._pair);
}

Json::Value IceAgent::getChecklistInfo() const {
    // 按以下顺序组装 JSON（供 HTTP API 调试查看）：
    // 1. local_candidates：所有本地 socket 上收集到的候选
    // 2. remote_candidates：对端下发的候选
    // 3. checklists：每个候选对的状态/优先级/是否提名，以及 ice_state
    // 4. selected_pair：当前选中的五元组（含中继地址）及其对应的候选对；未选中时为 null
    Json::Value result;

    Json::Value local_candidates_array(Json::arrayValue);
    auto all_local_candidates = _socket_candidate_manager.getAllCandidates();
    for (const auto& local_candidate : all_local_candidates) {
        Json::Value candidate_info;
        candidate_info["type"] = CandidateInfo::getAddressTypeStr(local_candidate._type);
        candidate_info["host"] = local_candidate._addr._host;
        candidate_info["port"] = local_candidate._addr._port;
        candidate_info["priority"] = local_candidate._priority;
        if (!local_candidate._base_addr._host.empty()) {
            candidate_info["base_host"] = local_candidate._base_addr._host;
            candidate_info["base_port"] = local_candidate._base_addr._port;
        }
        local_candidates_array.append(candidate_info);
    }
    result["local_candidates"] = local_candidates_array;
    result["local_candidates_count"] = static_cast<Json::UInt64>(all_local_candidates.size());
    
    Json::Value remote_candidates_array(Json::arrayValue);
    for (const auto& remote_candidate : _remote_candidates) {
        Json::Value candidate_info;
        candidate_info["type"] = CandidateInfo::getAddressTypeStr(remote_candidate._type);
        candidate_info["host"] = remote_candidate._addr._host;
        candidate_info["port"] = remote_candidate._addr._port;
        candidate_info["priority"] = remote_candidate._priority;
        if (!remote_candidate._base_addr._host.empty()) {
            candidate_info["base_host"] = remote_candidate._base_addr._host;
            candidate_info["base_port"] = remote_candidate._base_addr._port;
        }
        remote_candidates_array.append(candidate_info);
    }
    result["remote_candidates"] = remote_candidates_array;
    result["remote_candidates_count"] = static_cast<Json::UInt64>(_remote_candidates.size());

    Json::Value checklist_array(Json::arrayValue);
    for (const auto& candidate_pair : _check_list) {
        Json::Value entry;
        entry["candidate_pair"] = candidate_pair->_local_candidate.dumpString() + " <-> " + candidate_pair->_remote_candidate.dumpString();
        entry["state"] = CandidateInfo::getStateStr(candidate_pair->_state);
        entry["priority"] = (Json::UInt64)candidate_pair->_priority;
        entry["nominated"] = candidate_pair->_nominated;
        checklist_array.append(entry);
    }
 
    result["checklists"] = checklist_array;
    result["checklists_count"] = (int)_check_list.size();
    result["ice_state"] = stateToString(_state);
    
    if (_selected_pair) {
        Json::Value selected_pair;
        selected_pair["local_addr"] = _selected_pair->get_local_ip() + ":" + std::to_string(_selected_pair->get_local_port());
        selected_pair["remote_addr"] = _selected_pair->get_peer_ip() + ":" + std::to_string(_selected_pair->get_peer_port());
        if (!_selected_pair->get_relayed_ip().empty()) {
            selected_pair["relayed_addr"] = _selected_pair->get_relayed_ip() + ":" + std::to_string(_selected_pair->get_relayed_port());
        }

        if (_select_candidate_pair) {
            selected_pair["candidate_pair"] = _select_candidate_pair->_local_candidate.dumpString() + " <-> " + _select_candidate_pair->_remote_candidate.dumpString();
        }
        
        result["selected_pair"] = selected_pair;
    } else {
        result["selected_pair"] = Json::nullValue;
    }
    return result;
}

// 以下四个统计函数都是把 SocketCandidateManager 中所有 socket（host + 中继）的对应统计值相加
size_t IceAgent::getRecvSpeed() {
    size_t ret = 0;
    for (auto s : _socket_candidate_manager.getAllSockets()) {
        if (s && s->getSock()) {
            ret += s->getSock()->getRecvSpeed();
        }
    }
    return ret;
}

size_t IceAgent::getRecvTotalBytes() {
    size_t ret = 0;
    for (auto s : _socket_candidate_manager.getAllSockets()) {
        if (s && s->getSock()) {
            ret += s->getSock()->getRecvTotalBytes();
        }
    }
    return ret;
}

size_t IceAgent::getSendSpeed() {
    size_t ret = 0;
    for (auto s : _socket_candidate_manager.getAllSockets()) {
        if (s && s->getSock()) {
            ret += s->getSock()->getSendSpeed();
        }
    }
    return ret;
}

size_t IceAgent::getSendTotalBytes() {
    size_t ret = 0;
    for (auto s : _socket_candidate_manager.getAllSockets()) {
        if (s && s->getSock()) {
            ret += s->getSock()->getSendTotalBytes();
        }
    }
    return ret;
}
} // namespace RTC
