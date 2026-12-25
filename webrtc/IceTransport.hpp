/*
 * Copyright (c) 2016-present The ZLMediaKit project authors. All Rights Reserved.
 *
 * This file is part of ZLMediaKit(https://github.com/ZLMediaKit/ZLMediaKit).
 *
 * Use of this source code is governed by MIT-like license that can be found in the
 * LICENSE file in the root of the source tree. All contributing project authors
 * may be found in the AUTHORS file in the root of the source tree.
*/

#ifndef ZLMEDIAKIT_WEBRTC_ICE_TRANSPORT_HPP
#define ZLMEDIAKIT_WEBRTC_ICE_TRANSPORT_HPP

/**
 * @file IceTransport.hpp
 * @brief WebRTC 模块的 ICE / STUN / TURN 传输层实现。
 *
 * 本文件定义了 zl WebRTC 模块中与 NAT 穿越相关的全部核心类型：
 * - CandidateAddr / CandidateTuple / CandidateInfo：candidate 的地址、传输属性、类型与连通性检查状态；
 * - IceServerInfo：外部 STUN/TURN 服务器 URL（stun/stuns/turn/turns）的解析结果；
 * - IceTransport：STUN 事务层基类，负责 STUN 报文收发、事务(transaction)匹配与超时重传、
 *   消息认证(MESSAGE-INTEGRITY / FINGERPRINT)、TURN ChannelData 解析，以及 TURN 权限/通道绑定表；
 * - IceServer：zl 内置的 STUN/TURN 服务器端实现(由 IceSession 持有)，
 *   处理 Binding 以及 TURN 的 Allocate / Refresh / CreatePermission / ChannelBind / Send 指示；
 * - IceAgent：WebRTC 会话侧的 ICE agent(由 WebRtcTransport 持有)，负责 candidate 收集
 *   (host / srflx / relay)、check list 维护、连通性检查、nomination、角色冲突处理、
 *   以及作为 TURN 客户端通过中继收发数据。
 *
 * 涉及协议：ICE (RFC 8445，含 ICE-lite)、STUN (RFC 5389)、TURN (RFC 5766 / RFC 8656)、
 * 首字节复用规则 (RFC 7983)。
 *
 * 配合文件：
 * - StunPacket.hpp/.cpp：STUN 报文与属性的编解码、认证计算；
 * - IceSession.hpp/.cpp：UDP/TCP 监听端口上的会话，持有 IceServer；
 * - WebRtcTransport.h/.cpp：持有 IceAgent，实现 IceTransport::Listener 回调，接收解复用后的数据；
 * - WebRtcSession.cpp：socket 关闭时调用 WebRtcTransport::removePair()。
 *
 * 线程模型：IceTransport 及其子类的所有状态都只在构造时传入的 EventPoller 线程中访问
 * (socket 回调、定时器、上层调用均在该 poller 上执行)，内部不加锁；
 * 例外是 .cpp 中跨实例共享的 TURN 端口池与 relayed session 注册表，它们自带互斥锁。
 */

#include <map>
#include <list>
#include <string>
#include <memory>
#include <algorithm>
#include <functional>
#include <unordered_map>
#include "json/json.h"
#include "Util/Byte.hpp"
#include "Util/TimeTicker.h"
#include "Poller/Timer.h"
#include "Poller/EventPoller.h"
#include "Network/Socket.h"
#include "Network/UdpClient.h"
#include "Network/Session.h"
#include "logger.h"
#include "StunPacket.hpp"

namespace RTC {

/**
 * @brief 计算 candidate pair 的优先级 (RFC 8445 §6.1.2.3)。
 *
 * 公式：priority = 2^32 * MIN(G, D) + 2 * MAX(G, D) + (G > D ? 1 : 0)，
 * 其中 G 为 controlling 一方 candidate 的优先级，D 为 controlled 一方 candidate 的优先级。
 * candidate 优先级按 RFC 取值范围为 1 ~ 2^31-1，因此实现中用按位或代替加法结果相同。
 *
 * @param G controlling 一方 candidate 的优先级
 * @param D controlled 一方 candidate 的优先级
 * @return 64 位 candidate pair 优先级，值越大越优先
 * @note 当前唯一调用方 IceAgent::CandidatePair 构造函数固定以本地 candidate 作为 G、
 *       远端 candidate 作为 D，并未按当前角色交换。
 */
uint64_t calCandidatePairPriority(uint32_t G, uint32_t D);

/**
 * @brief candidate 的传输地址 (IP + 端口)。
 *
 * 纯值类型，可自由拷贝；被 CandidateTuple 用作 candidate 地址，被 CandidateInfo 用作 base 地址。
 */
class CandidateAddr {
public:

    /**
     * @brief 判断两个地址是否相同（host 字符串与端口都相等）。
     * @param rhs 另一个地址
     * @return 相同返回 true
     * @note 仅做字符串比较，不做 IPv4/IPv6 规范化。
     */
    bool operator==(const CandidateAddr& rhs) const {
        return ((_host == rhs._host) && (_port == rhs._port));
    }

    /**
     * @brief 判断两个地址是否不同。
     * @param rhs 另一个地址
     * @return 不同返回 true
     */
    bool operator!=(const CandidateAddr& rhs) const {
        return !(*this == rhs);
    }

    /**
     * @brief 输出 "host:port" 形式的字符串，用于日志。
     * @return 地址字符串
     */
    std::string dumpString() const {
        return _host + ":" + std::to_string(_port);
    }

public:
    std::string _host;     ///< 主机地址，通常为 IP 字面量（IPv4 或 IPv6）；IceServerInfo 中也可能是域名
    uint16_t    _port = 0; ///< 端口号，主机字节序，0 表示未设置
};


/**
 * @brief candidate 的基础描述：传输地址 + 优先级 + 传输协议/安全属性 + ICE 凭据。
 *
 * 既作为 CandidateInfo（本地/远端 candidate）的基类，也作为 IceServerInfo（STUN/TURN 服务器）的基类。
 * IceAgent::gatheringCandidate() 的入参同样是 CandidateTuple：既可以是 STUN/TURN 服务器，
 * 也可以是 SFU 场景下的远端 candidate（见 WebRtcTransport::connectivityCheckForSFU）。
 * 纯值类型，可拷贝；通过 Ptr 共享时由调用方持有。
 */
class CandidateTuple {
public:
    using Ptr = std::shared_ptr<CandidateTuple>; ///< 共享指针类型
    CandidateTuple() = default;
    virtual ~CandidateTuple() = default;

    /**
     * @brief candidate 地址类型（RFC 8445 定义的四种 candidate 类型）。
     * @note 实际代码统一使用 CandidateInfo::AddressType（该子类同名枚举会隐藏本枚举），本枚举目前未被使用。
     */
    enum class AddressType {
        HOST = 1,  ///< host candidate：本机网卡地址
        SRFLX, //server reflexive
        PRFLX, //peer reflexive
        RELAY,     ///< relayed candidate：TURN 服务器分配的中继地址
    };

    /**
     * @brief 传输层是否加密（对应 URL schema 中的 stuns/turns）。
     */
    enum class SecureType {
        NOT_SECURE = 1, ///< 明文（stun: / turn:）
        SECURE,         ///< TLS/DTLS 加密（stuns: / turns:），目前仅解析，不支持实际建立
    };

    /**
     * @brief 传输层协议。
     */
    enum class TransportType {
        UDP = 1, ///< UDP
        TCP,     ///< TCP；IceTransport::createSocket() 目前不支持，会抛异常
    };

    /**
     * @brief 按 candidate 优先级比较（升序）。
     * @param rhs 另一个 tuple
     * @return 本对象优先级更低时返回 true
     */
    bool operator<(const CandidateTuple& rhs) const {
        return (_priority < rhs._priority);
    }

    /**
     * @brief 判断两个 tuple 是否相同：地址、优先级、传输协议、安全属性均相等。
     * @param rhs 另一个 tuple
     * @return 相同返回 true
     * @note 不比较 _ufrag/_pwd；优先级参与比较，但不参与 ClassHash 计算（相等必然同 hash，满足哈希容器要求）。
     */
    bool operator==(const CandidateTuple& rhs) const {
        return ((_addr == rhs._addr)
            && (_priority == rhs._priority)
            && (_transport == rhs._transport) && (_secure == rhs._secure));
    }

    /**
     * @brief 哈希函数对象，用于 unordered_map / unordered_set。
     *
     * 以 host + port + transport + secure 拼成字符串后做 std::hash。
     */
    struct ClassHash {
        /**
         * @brief 计算哈希值。
         * @param t 待计算的 tuple
         * @return 哈希值
         */
        std::size_t operator()(const CandidateTuple& t) const {
            std::string str = t._addr._host + std::to_string(t._addr._port) +
                std::to_string((uint32_t)t._transport) + std::to_string((uint32_t)t._secure);
            return std::hash<std::string>()(str);
        }
    };

    /**
     * @brief 相等比较函数对象，用于 unordered_map / unordered_set，转调 CandidateTuple::operator==。
     */
    struct ClassEqual {
        /**
         * @brief 判断两个 tuple 是否相同。
         * @param a 第一个 tuple
         * @param b 第二个 tuple
         * @return 相同返回 true
         */
        bool operator()(const CandidateTuple& a, const CandidateTuple& b) const {
            return a == b;
        }
    };

public:
    CandidateAddr _addr;                                  ///< candidate 传输地址；对 IceServerInfo 而言是服务器地址
    uint32_t      _priority  = 0;                         ///< candidate 优先级（RFC 8445 §5.1.2），0 表示未计算；有效值 1 ~ 2^31-1
    TransportType _transport = TransportType::UDP;        ///< 传输协议，默认 UDP
    SecureType    _secure    = SecureType::NOT_SECURE;    ///< 是否加密传输，默认不加密
    std::string   _ufrag;                                 ///< ICE ufrag；本地 candidate 为本端 ufrag，远端 candidate 为对端 ufrag，IceServerInfo 中为 TURN 用户名
    std::string   _pwd;                                   ///< ICE password；含义同 _ufrag，IceServerInfo 中为 TURN 密码
};

/**
 * @brief 完整的 candidate 描述：在 CandidateTuple 基础上增加 candidate 类型与 base 地址。
 *
 * 用途：
 * - 本地 candidate：由 IceAgent 在收集阶段生成（host / srflx / prflx / relay），
 *   保存在 IceAgent::_socket_candidate_manager 中，并通过 Listener::onIceTransportGatheringCandidate 通知上层；
 * - 远端 candidate：由 WebRtcTransport 根据 SDP / trickle 的 a=candidate 构造，
 *   传入 IceAgent::connectivityCheck()，保存在 IceAgent::_remote_candidates 中。
 * 纯值类型，按值拷贝存储。
 */
class CandidateInfo : public CandidateTuple {
public:
    using Ptr = std::shared_ptr<CandidateInfo>; ///< 共享指针类型
    CandidateInfo() = default;
    virtual ~CandidateInfo() = default;

    /**
     * @brief candidate 类型（RFC 8445），决定 type preference 及 SDP 中的 typ 字段。
     */
    enum class AddressType {
        INVALID = 0, ///< 无效/未知类型
        HOST = 1,    ///< host candidate：本机网卡地址
        SRFLX,  // server reflx
        PRFLX,  // peer reflx
        RELAY,       ///< relayed candidate：TURN 服务器分配的中继地址
    };

    /**
     * @brief candidate pair 的连通性检查状态（RFC 8445 §6.1.2.6）。
     *
     * 虽然定义在 CandidateInfo 中，实际用于 IceAgent::CandidatePair::_state。
     * 当前实现在加入 check list 时直接置为 InProgress 并立即发起检查，未使用 Frozen/Waiting 调度，
     * 也没有代码路径会把状态置为 Failed。
     */
    enum class State {
        Frozen = 1,         //尚未check,并还不需要check
        Waiting,            //尚未发送check,但也不是Frozen
        InProgress,         //已经发起check,但是仍在进行中
        Succeeded,          //check success
        Failed,             //check failed
    };

    /**
     * @brief 判断两个 candidate 是否相同：CandidateTuple 各字段相同且类型相同。
     * @param rhs 另一个 candidate
     * @return 相同返回 true
     * @note 哈希容器使用的是 CandidateTuple::ClassEqual（参数为基类引用），并不会调用本函数，即不比较类型。
     */
    bool operator==(const CandidateInfo& rhs) const {
        return CandidateTuple::operator==(rhs) && (_type == rhs._type);
    }

    /**
     * @brief 获取本 candidate 的类型字符串。
     * @return 类型字符串，见 getAddressTypeStr(AddressType)
     */
    std::string getAddressTypeStr() const {
        return getAddressTypeStr(_type);
    }

    /**
     * @brief 将 candidate 类型转换为字符串，用于日志与 getChecklistInfo() 的 JSON 输出。
     * @param type candidate 类型
     * @return "host" / "srflx" / "reflx" / "relay"，其他值返回 "invalid"
     * @note PRFLX 输出的是 "reflx" 而非 SDP 标准的 "prflx"；生成 SDP 时 WebRtcTransport 使用的是另一套映射函数。
     */
    // 获取候选者地址类型字符串的静态函数
    static std::string getAddressTypeStr(CandidateInfo::AddressType type) {
        switch (type) {
            case CandidateInfo::AddressType::HOST: return "host";
            case CandidateInfo::AddressType::SRFLX: return "srflx";
            case CandidateInfo::AddressType::PRFLX: return "reflx";
            case CandidateInfo::AddressType::RELAY: return "relay";
            default: return "invalid";
        }
    }

    /**
     * @brief 将连通性检查状态转换为字符串，用于 getChecklistInfo() 的 JSON 输出。
     * @param state 连通性检查状态
     * @return "frozen" / "waiting" / "in_progress" / "succeeded" / "failed"，非法值返回 "unknown"
     */
    static std::string getStateStr(State state) {
        switch (state) {
            case State::Frozen: return "frozen";
            case State::Waiting: return "waiting";
            case State::InProgress: return "in_progress";
            case State::Succeeded: return "succeeded";
            case State::Failed: return "failed";
            default: break;
        }
        return "unknown";
    }

    /**
     * @brief 输出 "类型 host:port" 形式的字符串，用于日志。
     * @return 描述字符串
     */
    std::string dumpString() const {
        return getAddressTypeStr() + " " + _addr.dumpString();
    }

public:
    AddressType _type = AddressType::HOST; ///< candidate 类型，默认 HOST
    /// base 地址（RFC 8445）：host 为自身地址；srflx/prflx 为发出请求的本地 socket 地址；
    /// 本地 relay candidate 在实现中取中继地址本身；远端 candidate 取自 SDP 的 raddr/rport
    CandidateAddr _base_addr;
};

/**
 * @brief STUN/TURN 服务器信息，由 URL 解析得到（URL 格式见下方原有注释）。
 *
 * 继承 CandidateTuple：_addr 为服务器地址，_transport 为传输协议，_secure 表示 stuns/turns；
 * _ufrag/_pwd 不由 URL 解析，而是由信令层（WebRtcSignalingPeer）另行赋值，作为 TURN 长期凭据的用户名/密码。
 * 由 WebRtcSignalingPeer 创建并持有，通过 IceAgent::setIceServer() 共享给 IceAgent。
 */
// ice stun/turn服务器配置
// 格式为: (stun/turn)[s]:host:port[?transport=(tcp/udp)], 默认udp模式
// 例如:
// stun:stun.l.google.com:19302 → 谷歌的 STUN 服务器（UDP）。
// turn:turn.example.com:3478?transport=tcp → 使用 TCP 的 TURN 服务器。
// turns:turn.example.com:5349 → 使用 TLS 的 TURN 服务器。
class IceServerInfo : public CandidateTuple {
public:
    using Ptr = std::shared_ptr<IceServerInfo>; ///< 共享指针类型
    IceServerInfo() = default;
    virtual ~IceServerInfo() = default;

    /**
     * @brief 由 URL 构造并立即解析。
     * @param url STUN/TURN 服务器 URL
     * @throw std::runtime_error schema 或 transport 参数不支持时抛出；host/port 非法时 splitUrl 也会抛异常
     */
    IceServerInfo(const std::string &url) { parse(url); }

    /**
     * @brief 解析 STUN/TURN 服务器 URL，填充 _schema、_secure、_addr、_transport、_param_strs、_full_url。
     *
     * 未指定端口时：非加密默认 3478，加密(stuns/turns)默认 5349；未指定 transport 时默认 UDP。
     * @param url 形如 "turn:host:port?transport=udp" 的 URL，schema 大小写不敏感
     * @throw std::runtime_error URL 中没有 ':'、schema 不是 stun/stuns/turn/turns、transport 不是 udp/tcp 时抛出
     * @note 不解析 URL 中的用户名/密码，凭据需另行设置 _ufrag/_pwd。
     */
    void parse(const std::string &url);

    /**
     * @brief 服务器类型。
     */
    enum class SchemaType {
        TURN = 1, ///< TURN 服务器：IceAgent 除 srflx 外还会向其申请 relay candidate
        STUN,     ///< STUN 服务器：仅用于收集 srflx candidate
    };

public:
    std::string   _full_url;                     ///< 原始完整 URL，仅作记录
    std::string   _param_strs;                   ///< '?' 之后的查询参数原文（如 "transport=tcp"），无参数时为空
    SchemaType    _schema = SchemaType::TURN;    ///< 服务器类型，默认 TURN
};

/**
 * @brief ICE/STUN/TURN 传输基类：STUN 事务层 + 认证 + TURN 公共数据结构。
 *
 * 职责：
 * - 收包解复用：processSocketData() 先尝试按 STUN 解析，失败再按 TURN ChannelData 解析，
 *   两者都不是则返回 false，交由上层（DTLS/RTP/RTCP）处理；
 * - STUN 请求分发：按 (Class, Method) 在 _request_handlers 中查找处理函数，基类默认只注册 Binding 请求；
 * - STUN 事务管理：sendRequest() 以 transaction ID 记录请求与回调，响应到达时匹配并回调；
 *   由 _retry_timer 每 100ms 扫描一次实现超时指数退避重传；
 * - 认证：请求使用短期凭据（_ufrag/_password）或 TURN 长期凭据校验，响应按请求中记录的对端凭据校验；
 *   收到 401 时自动带上 NONCE/REALM 重发请求；
 * - TURN 公共状态：权限表 _permissions、通道绑定表 _channel_bindings，供 IceServer（服务端）与 IceAgent（客户端）共用。
 *
 * 生命周期：通过 std::make_shared 创建（必须由 shared_ptr 管理，内部大量使用 shared_from_this），
 * 创建后必须调用 initialize() 启动重传定时器。IceServer 由 IceSession 持有，IceAgent 由 WebRtcTransport 持有。
 * 线程模型：所有成员只在 _poller 线程中访问，非线程安全。
 * 事件通过 Listener 回调通知上层，Listener 以裸指针保存，须保证其生命周期覆盖本对象。
 */
class IceTransport : public std::enable_shared_from_this<IceTransport> {
public:
    using Ptr = std::shared_ptr<IceTransport>; ///< 共享指针类型

    /**
     * @brief 一条传输路径：本地 socket + 对端地址（+ 可选的 TURN 中继对端地址）。
     *
     * 多个 Pair 可以复用同一个 socket（例如一个 UDP 端口与多个对端通信），因此对端地址单独保存。
     * 三种形态：
     * - 仅 _socket：对端地址取 socket 自身绑定的 peer（TCP 连接或软绑定的 UDP）；
     * - _socket + _peer_host/_peer_port：直接发往指定对端；
     * - 再加上 _relayed_addr：经 TURN 中继通信，_peer_host/_peer_port 为 TURN 服务器地址，
     *   _relayed_addr 为真正的远端 peer 地址（数据需封装为 Send indication 或 ChannelData）。
     * 通常每收到一个数据包就新建一个 Pair 对象，由 shared_ptr 共享；选中的 pair 由 IceAgent::_selected_pair 持有。
     */
    class Pair {
    public:
        using Ptr = std::shared_ptr<Pair>; ///< 共享指针类型

        Pair() = default;

        /**
         * @brief 仅以 socket 构造，对端地址取 socket 自身的 peer 地址。
         * @param socket 本地 socket
         */
        Pair(toolkit::SocketHelper::Ptr socket) : _socket(std::move(socket)) {}

        /**
         * @brief 以 socket + 指定对端地址构造。
         * @param socket 本地 socket
         * @param peer_host 对端 IP（必须是 IP 字面量，get_peer_addr() 中不做 DNS 解析，非 IP 会抛异常）
         * @param peer_port 对端端口
         * @param relayed_addr 经 TURN 中继时真正的远端 peer 地址，不经中继时为 nullptr
         */
        Pair(toolkit::SocketHelper::Ptr socket, std::string peer_host, uint16_t peer_port,
             std::shared_ptr<sockaddr_storage> relayed_addr = nullptr) :
            _socket(std::move(socket)), _peer_host(std::move(peer_host)), _peer_port(peer_port), _relayed_addr(std::move(relayed_addr)) {
        }

        /**
         * @brief 拷贝构造：共享 socket，深拷贝 _relayed_addr（避免拷贝后修改中继地址相互影响）。
         * @param that 被拷贝的 pair
         * @note 参数是非 const 引用。
         */
        Pair(Pair &that) {
            _socket = that._socket;
            _peer_host = that._peer_host;
            _peer_port = that._peer_port;
            _relayed_addr = nullptr;
            if (that._relayed_addr) {
                _relayed_addr = std::make_shared<sockaddr_storage>();
                memcpy(_relayed_addr.get(), that._relayed_addr.get(), sizeof(sockaddr_storage));
            }
        }
        virtual ~Pair() = default;

        /**
         * @brief 获取对端地址（直连对端或 TURN 服务器地址，不含 _relayed_addr）。
         *
         * 有 _peer_host 时由 _peer_host/_peer_port 构造；否则取 socket 的 peer 地址，
         * 若为 IPv4-mapped IPv6 地址（::ffff:a.b.c.d）则转换为纯 IPv4 地址，便于与其他地址比较/作为 map key。
         * @param peer_addr [out] 输出的对端地址
         * @throw std::invalid_argument _peer_host 不是合法 IP 字面量时（由 SockUtil::make_sockaddr 抛出）
         */
        void get_peer_addr(sockaddr_storage &peer_addr) const {
            if (!_peer_host.empty()) {
                peer_addr = toolkit::SockUtil::make_sockaddr(_peer_host.data(), _peer_port);
            } else {
                auto addr = _socket->get_peer_addr();
                if (addr->sa_family == AF_INET6 && IN6_IS_ADDR_V4MAPPED(&((struct sockaddr_in6 *)addr)->sin6_addr)) {
                    memset(&peer_addr, 0, sizeof(peer_addr));
                    // 转换IPv6 v4mapped地址为IPv4地址
                    struct sockaddr_in6 *addr6 = (struct sockaddr_in6 *)addr;
                    struct sockaddr_in *addr4 = (struct sockaddr_in *)&peer_addr;
                    addr4->sin_family = AF_INET;
                    addr4->sin_port = addr6->sin6_port;
                    memcpy(&addr4->sin_addr, &addr6->sin6_addr.s6_addr[12], 4);
                } else {
                    memcpy(&peer_addr, addr, toolkit::SockUtil::get_sock_len(addr));
                }
            }
        }

        /**
         * @brief 获取 TURN 中继背后真正的远端 peer 地址。
         * @param peerAddr [out] 输出的远端 peer 地址，仅在返回 true 时有效
         * @return 本 pair 经 TURN 中继时返回 true，否则返回 false
         */
        bool get_relayed_addr(sockaddr_storage &peerAddr) const {
            if (!_relayed_addr) {
                return false;
            }

            memcpy(&peerAddr, _relayed_addr.get(), sizeof(peerAddr));
            return true;
        }

        /**
         * @brief 获取本地 socket 绑定的 IP。
         * @return 本地 IP
         * @warning _socket 为空时会空指针解引用。
         */
        std::string get_local_ip() const { return _socket->get_local_ip(); }

        /**
         * @brief 获取本地 socket 绑定的端口。
         * @return 本地端口
         * @warning _socket 为空时会空指针解引用。
         */
        uint16_t get_local_port() const { return _socket->get_local_port(); }

        /**
         * @brief 获取对端 IP：优先 _peer_host，否则取 socket 的 peer IP。
         * @return 对端 IP（经中继时为 TURN 服务器 IP）
         */
        std::string get_peer_ip() const { return !_peer_host.empty() ? _peer_host : _socket->get_peer_ip(); }

        /**
         * @brief 获取对端端口：有 _peer_host 时取 _peer_port，否则取 socket 的 peer 端口。
         * @return 对端端口（经中继时为 TURN 服务器端口）
         */
        uint16_t get_peer_port() const { return !_peer_host.empty() ? _peer_port : _socket->get_peer_port(); }


        /**
         * @brief 获取中继背后远端 peer 的 IP。
         * @return 远端 peer IP；未经中继时返回空串
         */
        std::string get_relayed_ip() const { return _relayed_addr ? toolkit::SockUtil::inet_ntoa((const struct sockaddr *)_relayed_addr.get()) : ""; }

        /**
         * @brief 获取中继背后远端 peer 的端口。
         * @return 远端 peer 端口；未经中继时返回 0
         */
        uint16_t get_relayed_port() const { return _relayed_addr ? toolkit::SockUtil::inet_port((const struct sockaddr *)_relayed_addr.get()) : 0; }

        /**
         * @brief 判断两个 pair 的中继 peer 地址是否相同。
         * @param a 第一个 pair，不能为空
         * @param b 第二个 pair，不能为空
         * @return 两者都有中继地址且地址相同，或两者都没有中继地址时返回 true
         */
        static bool is_same_relayed_addr(Pair *a, Pair *b) {
            if (a->_relayed_addr && b->_relayed_addr) {
                return toolkit::SockUtil::is_same_addr(
                    reinterpret_cast<const struct sockaddr *>(a->_relayed_addr.get()), reinterpret_cast<const struct sockaddr *>(b->_relayed_addr.get()));
            }
            return (a->_relayed_addr == b->_relayed_addr);
        }

        /**
         * @brief 判断两个 pair 是否代表同一条传输路径：socket 指针相同、对端 IP/端口相同、中继地址相同。
         *
         * IceAgent 用它在 check list / valid list / 旧 pair 列表中查找匹配项（不能用指针比较，因为 Pair 常被逐包重建或拷贝）。
         * @param a 第一个 pair，不能为空
         * @param b 第二个 pair，不能为空
         * @return 相同返回 true
         */
        static bool is_same(Pair* a, Pair* b) {
            // FIXME: a->_socket == b->_socket条件成立后，后面get_peer_ip和get_peer_port一定相同
            if ((a->_socket == b->_socket)
                && (a->get_peer_ip() == b->get_peer_ip())
                && (a->get_peer_port() == b->get_peer_port()) 
                && (is_same_relayed_addr(a, b))) {
                return true;
            }
            return false;
        }

        /**
         * @brief 生成 "udp|tcp 本地ip:port 方向 对端ip:port [relay 中继ip:port]" 形式的日志字符串。
         * @param flag 方向标识：0 为 "<-"（接收），1 为 "->"（发送），2 为 "<->"（双向，且仅此时输出中继地址）；
         *             取值必须在 0~2，否则数组越界
         * @return 日志字符串
         */
        std::string dumpString(uint8_t flag) const { 
            toolkit::_StrPrinter sp;
            static const char* fStr[] = { "<-", "->", "<->" };
            sp << (_socket ? (_socket->getSock()->sockType() == toolkit::SockNum::Sock_TCP ? "tcp " : "udp ") : "")
               << get_local_ip() << ":" << get_local_port() << fStr[flag] << get_peer_ip() << ":" << get_peer_port();
            if (_relayed_addr && flag == 2) {
                sp << " relay " << get_relayed_ip() << ":" << get_relayed_port();
            }
            return sp;
        }
    public:
        /// 本地 socket（UDP 客户端 socket，或 IceSession / WebRtcSession 等会话对象），多个 Pair 可共享同一个
        toolkit::SocketHelper::Ptr _socket;
        //对端host:port 地址，因为多个pair会复用一个socket对象，因此可能会和_socket的创建bind信息不一致
        std::string _peer_host;
        uint16_t _peer_port; ///< 对端端口，主机字节序；仅在 _peer_host 非空时有效（未初始化，_peer_host 为空时不可读取其值）

        //中继后地址，用于实现TURN转发地址，当该地址不为空时，该地址为真正的peer地址,_peer_host和_peer_port表示中继地址
        std::shared_ptr<sockaddr_storage> _relayed_addr;
    };

    /**
     * @brief IceTransport 的事件回调接口，由持有者实现（WebRtcTransport、IceSession）。
     *
     * 所有回调都在 IceTransport 所属的 poller 线程中同步触发。
     */
    class Listener {
    public:
        virtual ~Listener() = default;

    public:
        /**
         * @brief 收到需要上层处理的数据。
         *
         * 触发场景：IceTransport 自建 UDP socket 收到的原始数据（上层需再回送给 processSocketData() 解复用）；
         * 或 IceAgent 从 TURN Data indication / ChannelData 中解出的远端负载（此时 pair 带 _relayed_addr）。
         * @param buffer 数据
         * @param pair 数据到达的路径
         */
        virtual void onIceTransportRecvData(const toolkit::Buffer::Ptr& buffer, const Pair::Ptr& pair) = 0;

        /**
         * @brief 收集到一个新的本地 candidate（host / srflx / prflx / relay），上层通常据此生成 a=candidate 发给对端。
         * @param pair candidate 所在的本地路径（第一个参数）
         * @param candidate 本地 candidate 信息，优先级已计算（第二个参数）
         */
        virtual void onIceTransportGatheringCandidate(const Pair::Ptr&, const CandidateInfo&) = 0;

        /**
         * @brief ICE 连接断开。
         * @note IceTransport.cpp 中目前没有任何调用点。
         */
        virtual void onIceTransportDisconnected() = 0;

        /**
         * @brief ICE 完成：已确定（或更换了）selected pair，上层可开始 DTLS 握手。
         * @note IceAgent 每次 setSelectedPair() 成功（selected pair 发生变化）都会触发一次，可能被调用多次。
         */
        virtual void onIceTransportCompleted() = 0;

        /**
         * @brief selected pair 发生变化（初次选定、重新提名、或原 pair 的 socket 被移除后回退到旧 pair）。
         * @param pair 新的 selected pair（第一个参数）
         */
        virtual void onIceTransportSelectedTuple(const Pair::Ptr&) {}
    };

public:
    /**
     * @brief STUN 消息处理函数类型：用于请求分发表（_request_handlers）和响应回调（RequestInfo::_handler）。
     *
     * 参数 1 为收到的 STUN 报文，参数 2 为报文到达的路径。
     */
    using MsgHandler = std::function<void(const StunPacket::Ptr&, const Pair::Ptr&)>;

    /**
     * @brief 一个未完成的 STUN 请求事务，用于响应匹配与超时重传。
     *
     * 以 transaction ID 为 key 保存在 IceTransport::_response_handlers 中；
     * 收到响应或超过最大重传次数时移除。重传策略：每次超时 RTO 翻倍（500ms 起），
     * 最大重传次数由配置项 rtc.max_stun_retry 决定（默认 7）。
     */
    struct RequestInfo {
        StunPacket::Ptr _request;        // 原始请求包
        MsgHandler _handler;             // 响应处理函数
        Pair::Ptr _pair;                 // 发送对
        uint64_t _send_time;             // 首次发送时间(毫秒)
        uint64_t _next_timeout;          // 下次超时时间(毫秒)
        uint32_t _retry_count;           // 当前重传次数
        uint32_t _rto = 500;             // 当前RTO值(毫秒) 初始RTO 500ms

        /**
         * @brief 创建事务记录，以当前时间为首次发送时间，首次超时时间 = 当前时间 + 初始 RTO(500ms)。
         * @param req 已构造好的请求包（重传时原样再次序列化发送）
         * @param h 收到响应（非 401 的成功/通过认证的响应）时的回调
         * @param p 发送请求所用的路径，重传时沿用
         */
        RequestInfo(StunPacket::Ptr req, MsgHandler h, Pair::Ptr p)
            : _request(std::move(req))
            , _handler(std::move(h))
            , _pair(std::move(p))
            , _retry_count(0) {
            _send_time = toolkit::getCurrentMillisecond();
            _next_timeout = _send_time + _rto;
        }
    };

    /**
     * @brief 构造 ICE 传输对象，生成随机 identifier，并注册默认的 Binding 请求处理函数。
     * @param listener 事件回调接收者，以裸指针保存，不能为空且生命周期须覆盖本对象
     * @param ufrag 本端 ICE ufrag（IceServer 中同时作为 TURN 用户名）
     * @param password 本端 ICE password（IceServer 中同时作为 TURN 密码）
     * @param poller 所属事件轮询线程，所有操作都在此线程执行
     * @note 构造后须再调用 initialize()；构造函数中不能使用 shared_from_this()。
     */
    IceTransport(Listener* listener, std::string ufrag, std::string password, toolkit::EventPoller::Ptr poller);
    virtual ~IceTransport() {}

    /**
     * @brief 二段式初始化：创建 100ms 周期的 STUN 请求超时重传定时器。
     * @note 必须在对象已被 shared_ptr 管理之后调用（内部使用 shared_from_this）；子类重写时需先调用基类版本。
     */
    virtual void initialize();

    /**
     * @brief 获取所属的事件轮询线程。
     * @return poller 引用
     */
    const toolkit::EventPoller::Ptr& getPoller() const { return _poller; }

    /**
     * @brief 获取本对象的随机标识（32 字节随机串），用于日志。
     * @return 标识字符串
     */
    const std::string& getIdentifier() const { return _identifier; }

    /**
     * @brief 获取本端 ICE ufrag。
     * @return ufrag
     */
    const std::string& getUfrag() const { return _ufrag; }

    /**
     * @brief 获取本端 ICE password。
     * @return password
     */
    const std::string& getPassword() const { return _password; }

    /**
     * @brief 设置本端 ICE ufrag。
     * @param ufrag 新的 ufrag
     */
    void setUfrag(std::string ufrag) { _ufrag = std::move(ufrag); }

    /**
     * @brief 设置本端 ICE password。
     * @param password 新的 password
     */
    void setPassword(std::string password) { _password = std::move(password); }

    /**
     * @brief 收包入口：尝试解析为 STUN 或 TURN ChannelData 并处理。
     * @param data 数据指针（UDP 数据报或已去掉 2 字节长度头的 TCP 帧）
     * @param len 数据长度（字节）
     * @param pair 数据到达的路径
     * @return 是 STUN 报文或合法 ChannelData 并已被处理时返回 true；
     *         否则返回 false，调用方应继续按 DTLS / RTP / RTCP 处理
     */
    virtual bool processSocketData(const uint8_t* data, size_t len, const Pair::Ptr& pair);

    /**
     * @brief 发送数据的可重写入口；基类直接转调 sendSocketData_l()，IceAgent 会重写以支持 TURN 中继封装。
     * @param buf 待发送数据
     * @param pair 发送路径
     * @param flush 是否立即 flush socket 发送缓存
     */
    virtual void sendSocketData(const toolkit::Buffer::Ptr& buf, const Pair::Ptr& pair, bool flush = true);

    /**
     * @brief 直接通过 pair 的 socket 发往 pair 的对端地址（不做中继封装）。
     *
     * TCP socket 会先发送 2 字节大端长度头（RFC 4571 分帧）。
     * @param buf 待发送数据；TCP 时长度不能超过 65535 字节（长度头为 16 位）
     * @param pair 发送路径，不能为空
     * @param flush 是否立即 flush socket 发送缓存
     * @throw std::invalid_argument pair 为空时抛出
     */
    void sendSocketData_l(const toolkit::Buffer::Ptr& buf, const Pair::Ptr& pair, bool flush = true);

protected:
    /**
     * @brief 按 STUN 消息类别分发：Request / Indication 交给 processRequest()，Success/Error Response 交给 processResponse()。
     * @param packet 已解析的 STUN 报文
     * @param pair 报文到达的路径
     */
    virtual void processStunPacket(const StunPacket::Ptr& packet, const Pair::Ptr& pair);

    /**
     * @brief 处理 STUN Request / Indication：先认证，再按 (Class, Method) 查 _request_handlers 分发。
     * @param packet STUN 请求或指示
     * @param pair 报文到达的路径
     * @note 认证失败时 checkRequestAuthentication() 已回复 401；没有注册处理函数的消息只打印告警并丢弃。
     */
    virtual void processRequest(const StunPacket::Ptr& packet, const Pair::Ptr& pair);

    /**
     * @brief 处理 STUN 响应：按 transaction ID 匹配未完成事务、移除事务、认证后回调事务的 handler。
     * @param packet STUN 成功/错误响应
     * @param pair 报文到达的路径（不一定是发送请求所用的 pair 对象）
     * @note 401 错误响应会触发 processUnauthorizedResponse() 带凭据重发；
     *       487 Role Conflict 且请求带 ICE-CONTROLLING/ICE-CONTROLLED 时，认证通过后先调用 onRoleConflictResponse()
     *       切换角色，再回调 handler 重发检查；其他错误响应直接丢弃，不会回调 handler。
     */
    virtual void processResponse(const StunPacket::Ptr& packet, const Pair::Ptr& pair);

    /**
     * @brief 收到 487 Role Conflict 错误响应时的角色切换钩子（RFC 8445 §7.2.5.1），在回调 handler 之前调用。
     * @param request 产生 487 的原始请求，按其中携带的 ICE-CONTROLLING / ICE-CONTROLLED 决定切换方向
     * @note 基类不处理；IceAgent 重写。
     */
    virtual void onRoleConflictResponse(const StunPacket::Ptr& request) {}

    /**
     * @brief 尝试按 TURN ChannelData 消息解析（4 字节头：2 字节通道号 + 2 字节数据长度）。
     * @param data 数据指针
     * @param len 数据长度（字节）
     * @param pair 数据到达的路径
     * @return 是合法 ChannelData（通道号在 0x4000~0x7FFF 且数据未截断）并已交给 handleChannelData() 时返回 true，否则返回 false
     */
    virtual bool processChannelData(const uint8_t* data, size_t len, const Pair::Ptr& pair);

    /**
     * @brief 校验收到的 STUN 请求的认证信息（MESSAGE-INTEGRITY / USERNAME / FINGERPRINT）。
     *
     * Indication 不校验直接通过；Request 使用本端 _ufrag/_password 校验，失败时回复 401。
     * @param packet 收到的请求或指示
     * @param pair 报文到达的路径（用于回复 401）
     * @return 认证结果
     */
    virtual StunPacket::Authentication checkRequestAuthentication(const StunPacket::Ptr& packet, const Pair::Ptr& pair);

    /**
     * @brief 校验收到的 STUN 响应：要求带 FINGERPRINT，并用请求中记录的对端凭据（peer ufrag/password）校验 MESSAGE-INTEGRITY。
     * @param request 与该响应匹配的原始请求
     * @param packet 收到的响应
     * @param pair 响应到达的路径
     * @return 认证结果；缺少 FINGERPRINT 时返回 UNAUTHORIZED
     * @warning 失败时会对"响应"调用 sendUnauthorizedResponse()，而 createErrorResponse() 要求报文必须是 Request，
     *          会触发 CHECK 抛出异常。
     */
    StunPacket::Authentication checkResponseAuthentication(const StunPacket::Ptr& request, const StunPacket::Ptr& packet, const Pair::Ptr& pair);

    /**
     * @brief 处理 401 Unauthorized 响应（STUN/TURN 长期凭据挑战）：把响应中的 NONCE、REALM 加到原请求，
     *        开启 MESSAGE-INTEGRITY，换新 transaction ID 后重新发送。
     * @param response 401 错误响应
     * @param request 原始请求（会被原地修改后重发）
     * @param pair 发送路径
     * @param handler 原事务的响应回调，转移给新事务
     * @note 响应中缺少 NONCE 或 REALM 时直接放弃；没有重试次数限制。
     */
    void processUnauthorizedResponse(const StunPacket::Ptr& response, const StunPacket::Ptr& request, const Pair::Ptr& pair, MsgHandler handler);

    /**
     * @brief 处理 Binding 请求：回复携带 XOR-MAPPED-ADDRESS 的成功响应（作为 STUN 服务器的基本行为）。
     *
     * XOR-MAPPED-ADDRESS 优先取 pair 的中继 peer 地址，否则取对端地址。
     * @param packet Binding 请求
     * @param pair 请求到达的路径
     * @note 在构造函数中以 std::bind(&IceTransport::handleBindingRequest, this, ...) 注册，调用时走虚函数分派，
     *       因此 IceAgent 重写的版本会生效。
     */
    virtual void handleBindingRequest(const StunPacket::Ptr& packet, const Pair::Ptr& pair);

    /**
     * @brief 处理已解析出的 TURN ChannelData 负载，基类为空实现，由 IceServer / IceAgent 重写。
     * @param channel_number 通道号（主机字节序）
     * @param data 负载数据（不含 4 字节头）
     * @param len 负载长度（字节）
     * @param pair 数据到达的路径
     */
    virtual void handleChannelData(uint16_t channel_number, const char* data, size_t len, const Pair::Ptr& pair) {};

    /**
     * @brief 将数据封装为 TURN ChannelData 消息（4 字节头 + 数据）后经 sendSocketData() 发送。
     * @param channel_number 通道号（主机字节序）
     * @param buffer 负载数据，长度不能超过 65535 字节
     * @param pair 发送路径（应为指向 TURN 服务器/客户端且不带 _relayed_addr 的 pair）
     * @note 未对 UDP 之外的传输做 4 字节对齐填充。
     */
    void sendChannelData(uint16_t channel_number, const toolkit::Buffer::Ptr &buffer, const Pair::Ptr& pair);

    /**
     * @brief 对请求回复 401 Unauthorized 错误响应；IceServer 会重写以在 Allocate 时附带 NONCE/REALM。
     * @param packet 认证失败的请求（必须是 Request 类，否则 createErrorResponse 会抛异常）
     * @param pair 回复路径
     */
    virtual void sendUnauthorizedResponse(const StunPacket::Ptr& packet, const Pair::Ptr& pair);

    /**
     * @brief 对请求回复指定错误码的错误响应。
     * @param packet 原请求（必须是 Request 类，否则 createErrorResponse 会抛异常）
     * @param pair 回复路径
     * @param errorCode STUN/TURN 错误码
     */
    void sendErrorResponse(const StunPacket::Ptr& packet, const Pair::Ptr& pair, StunAttrErrorCode::Code errorCode);

    /**
     * @brief 发送 STUN 请求并登记事务，响应到达时回调 handler，超时自动重传。
     * @param packet 请求包，其 transaction ID 作为事务 key
     * @param pair 发送路径
     * @param handler 响应回调
     * @note 使用 emplace 登记，若相同 transaction ID 的事务已存在则不会覆盖旧记录（但仍会发送）。
     */
    void sendRequest(const StunPacket::Ptr& packet, const Pair::Ptr& pair, MsgHandler handler);

    /**
     * @brief 序列化 STUN 报文（计算 MESSAGE-INTEGRITY / FINGERPRINT）并经 sendSocketData() 发送，不登记事务。
     * @param packet 待发送报文（响应、指示，或重传的请求）
     * @param pair 发送路径
     */
    void sendPacket(const StunPacket::Ptr& packet, const Pair::Ptr& pair);

    /**
     * @brief 查询是否存在指向该 peer 地址的有效 TURN 权限（有效期 5 分钟），过期条目在查询时顺便删除。
     * @param addr peer 地址（IP + 端口）
     * @return 存在且未过期返回 true
     * @note RFC 中权限只按 IP 生效，这里以 IP + 端口为 key。
     */
    // For permissions
    bool hasPermission(const sockaddr_storage& addr);

    /**
     * @brief 新增或刷新到该 peer 地址的 TURN 权限，记录当前时间。
     * @param addr peer 地址（IP + 端口）
     */
    void addPermission(const sockaddr_storage& addr);

    /**
     * @brief 查询某通道号是否已绑定。
     * @param channel_number 通道号
     * @return 已绑定返回 true
     */
    // For Channel Bind
    bool hasChannelBind(uint16_t channel_number);

    /**
     * @brief 按 peer 地址反查已绑定的通道号（线性遍历）。
     * @param addr peer 地址
     * @param channel_number [out] 找到时输出通道号
     * @return 找到返回 true
     * @note 不检查绑定是否过期。
     */
    bool hasChannelBind(const sockaddr_storage& addr, uint16_t& channel_number);

    /**
     * @brief 新增或刷新通道绑定，并记录绑定时间。
     * @param channel_number 通道号
     * @param addr 绑定的 peer 地址
     */
    void addChannelBind(uint16_t channel_number, const sockaddr_storage& addr);

    /**
     * @brief 按传输类型创建本地 socket，目前只支持 UDP。
     * @param type 传输类型
     * @param peer_host 对端 IP（socket 软绑定的默认目标）
     * @param peer_port 对端端口
     * @param local_ip 绑定的本地网卡 IP
     * @param local_port 绑定的本地端口，0 表示由系统分配
     * @return 创建的 socket
     * @throw std::invalid_argument type 不是 UDP 时抛出
     */
    toolkit::SocketHelper::Ptr createSocket(CandidateTuple::TransportType type, const std::string &peer_host, uint16_t peer_port, const std::string &local_ip, uint16_t local_port = 0);

    /**
     * @brief 创建 UDP socket：绑定本地 IP/端口，软绑定对端地址（不调用 connect，可接收任意来源的数据），
     *        收到的数据包装为 Pair 后通过 Listener::onIceTransportRecvData() 交给上层。
     * @param target_host 对端 IP（必须是 IP 字面量）
     * @param peer_port 对端端口
     * @param local_ip 绑定的本地网卡 IP
     * @param local_port 绑定的本地端口，0 表示由系统分配
     * @return 创建的 UdpClient
     */
    toolkit::SocketHelper::Ptr createUdpSocket(const std::string &target_host, uint16_t peer_port, const std::string &local_ip, uint16_t local_port);

    /**
     * @brief 由 _retry_timer 每 100ms 调用：扫描未完成事务，超时则重传，超过最大重传次数则放弃。
     * @note 放弃时只删除事务并打印告警，不会通知 handler。
     */
    void checkRequestTimeouts();

    /**
     * @brief 重传一个请求：重传计数加 1，RTO 翻倍，更新下次超时时间，并原样重发请求包（transaction ID 不变）。
     * @param transaction_id 事务 ID（目前仅用于被禁用的调试日志）
     * @param req_info 事务记录，原地更新
     */
    void retransmitRequest(const std::string& transaction_id, RequestInfo& req_info);

protected:
    std::string _identifier;                ///< 随机标识（32 字节随机串），用于日志
    toolkit::EventPoller::Ptr _poller;      ///< 所属事件轮询线程，socket 与定时器都运行在其上
    Listener* _listener = nullptr;          ///< 事件回调接收者（不持有所有权）
    /// 未完成的 STUN 请求事务表：transaction ID(12 字节) -> 事务信息
    std::unordered_map<std::string /*transcation ID*/, RequestInfo> _response_handlers;
    /// STUN 请求/指示分发表：(Class, Method) -> 处理函数；基类注册 Binding 请求，子类在构造函数中追加
    std::unordered_map<std::pair<StunPacket::Class, StunPacket::Method>, MsgHandler, StunPacket::ClassMethodHash> _request_handlers;

    // for local
    std::string _ufrag;     ///< 本端 ICE ufrag，用于校验收到的请求、签名发出的响应；IceServer 中亦为 TURN 用户名
    std::string _password;  ///< 本端 ICE password；IceServer 中亦为 TURN 密码

    /// TURN 权限表：peer 地址 -> 创建/刷新时间(ms)，有效期 5 分钟
    // For permissions
    std::unordered_map<sockaddr_storage /*peer ip:port*/, uint64_t /* create or fresh time*/, 
        toolkit::SockUtil::SockAddrHash, toolkit::SockUtil::SockAddrEqual> _permissions;

    /// TURN 通道绑定表：通道号(0x4000~0x7FFF) -> peer 地址
    // For Channel Bind
    std::unordered_map<uint16_t /*channel number*/, sockaddr_storage /*peer ip:port*/> _channel_bindings;
    /// 通道绑定时间表：通道号 -> 绑定/刷新时间(ms)；IceAgent 据此在 8 分钟时刷新、10 分钟时清除
    std::unordered_map<uint16_t /*channel number*/, uint64_t /*bind or fresh time*/> _channel_binding_times;

    /// STUN 请求超时重传定时器，周期 100ms，在 initialize() 中创建，随对象销毁
    // For STUN request retry
    std::shared_ptr<toolkit::Timer> _retry_timer;
};

/**
 * @brief zl 内置的 STUN/TURN 服务器端实现（对应配置 rtc.icePort / rtc.iceTcpPort 上的服务）。
 *
 * - STUN：对 Binding 请求回复 XOR-MAPPED-ADDRESS，且不做认证（见 checkRequestAuthentication）；
 * - TURN（rtc.enableTurn 开启时才注册）：处理 Allocate / Refresh / CreatePermission / ChannelBind 请求、
 *   Send indication 与 ChannelData；为每个客户端地址从端口池（rtc.port_range）分配一个 relay UDP socket，
 *   在客户端与远端 peer 之间双向转发数据（只支持 UDP 中继）。
 *
 * 生命周期：由 IceSession 在构造时创建并持有（每个 IceSession 一个），随后调用 initialize()；
 * IceSession 出错/空闲超时时调用 releaseSessionResources()，析构时也会自动释放。
 * 认证使用配置 rtc.iceUfrag / rtc.icePwd 作为 TURN 长期凭据的用户名/密码。
 * 线程模型：仅在所属 IceSession 的 poller 线程中使用；relay socket 也创建在同一 poller 上。
 */
class IceServer : public IceTransport {
public:
    using Ptr = std::shared_ptr<IceServer>;     ///< 共享指针类型
    using WeakPtr = std::weak_ptr<IceServer>;   ///< 弱指针类型，用于全局 relayed session 注册表

    /**
     * @brief 构造 STUN/TURN 服务端；若 rtc.enableTurn 开启，注册 TURN 相关请求/指示的处理函数。
     * @param listener 事件回调接收者（IceSession）
     * @param ufrag TURN 用户名（rtc.iceUfrag）
     * @param password TURN 密码（rtc.icePwd）
     * @param poller 所属事件轮询线程
     */
    IceServer(Listener* listener, std::string ufrag, std::string password, toolkit::EventPoller::Ptr poller);

    /**
     * @brief 析构时释放会话与 TURN allocation 资源（relay socket、端口、全局注册表条目）。
     */
    ~IceServer() override { releaseSessionResources(); }

    /**
     * @brief 初始化：调用基类初始化后，若开启 TURN，再创建每 10 秒一次的 allocation 超时检查定时器。
     */
    void initialize() override;

    /**
     * @brief 收包入口：首次收包时记录会话 pair（用于把中继数据回送给 TURN 客户端），再交给基类处理。
     * @param data 数据指针
     * @param len 数据长度（字节）
     * @param pair 数据到达的路径（IceSession 的会话 pair）
     * @return 同 IceTransport::processSocketData()
     */
    bool processSocketData(const uint8_t* data, size_t len, const Pair::Ptr& pair) override;

    /**
     * @brief 释放会话相关资源：清除会话 pair，并释放 TURN allocation。
     * @note 可重复调用。
     */
    void releaseSessionResources();

    /**
     * @brief 是否存在 TURN allocation；IceSession 据此在空闲超时时决定是否保活 UDP 会话。
     * @return 存在 allocation 返回 true
     */
    bool hasAllocation() const;

    /**
     * @brief 异步（切到 poller 线程）通过 peer_addr 对应 allocation 的 relay socket 发送数据。
     *
     * relay socket 软绑定的对端是 TURN 客户端地址，因此数据实际发往该客户端地址。
     * @param buffer 待发送数据
     * @param peer_addr _relayed_pairs 的 key（TURN 客户端地址）
     * @note 当前仓库内没有调用方；找不到 allocation 时只打印告警（转交其他实例的逻辑已被 #if 0 禁用）。
     */
    void relayForwordingData(const toolkit::Buffer::Ptr& buffer, const sockaddr_storage& peer_addr);

    /**
     * @brief 客户端 -> 远端 peer 方向转发：用 pair（TURN 客户端）对应 allocation 的 relay socket 把数据发往 peer_addr。
     *
     * 由 handleSendIndication() 与 handleChannelData() 调用，同时刷新 allocation 存活时间。
     * @param buffer 已解封装的负载数据
     * @param pair TURN 客户端所在的路径，用于定位 allocation
     * @param peer_addr 远端 peer 地址
     */
    void relayBackingData(const toolkit::Buffer::Ptr& buffer, const Pair::Ptr& pair, const sockaddr_storage& peer_addr);

protected:
    /**
     * @brief Allocate 请求的分类结果（RFC 5766 Allocate 请求处理中对重传与 5 元组冲突的区分）。
     */
    enum class AllocateRequestState {
        NewAllocation,      ///< 该客户端地址尚无 allocation，需要新建
        Retransmission,     ///< 已有 allocation 且 transaction ID 与创建时相同，视为重传，重新回复成功响应
        AllocationMismatch, ///< 已有 allocation 但 transaction ID 不同，回复 437 Allocation Mismatch
    };

    /**
     * @brief 远端 peer -> 客户端 方向转发：relay socket 收到 peer 数据后，经会话 socket 发回 TURN 客户端。
     *
     * 需存在到该 peer 的权限；已绑定通道时封装为 ChannelData，否则封装为 Data indication。
     * @param buffer relay socket 收到的原始数据
     * @param pair 数据来源路径：_socket 为 relay socket（其软绑定的对端即 TURN 客户端地址），对端地址为远端 peer
     */
    void processRelayPacket(const toolkit::Buffer::Ptr &buffer, const Pair::Ptr& pair);

    /**
     * @brief 判断 pair 的对端（TURN 客户端地址）是否已有 allocation。
     * @param pair TURN 客户端所在的路径
     * @return 已有 allocation 返回 true
     */
    bool hasRelayedAllocation(const Pair::Ptr &pair) const;

    /**
     * @brief 对 Allocate 请求分类：新建 / 重传 / 冲突。
     * @param packet Allocate 请求
     * @param pair TURN 客户端所在的路径
     * @return 分类结果
     */
    AllocateRequestState classifyAllocateRequest(const StunPacket::Ptr &packet, const Pair::Ptr &pair) const;

    /**
     * @brief 处理 TURN Allocate 请求：分配（或复用）relay socket，回复 XOR-MAPPED-ADDRESS、XOR-RELAYED-ADDRESS、LIFETIME(600s)。
     * @param packet Allocate 请求（已通过长期凭据认证）
     * @param pair TURN 客户端所在的路径
     * @note 冲突时回复 437；端口池耗尽时回复 508 Insufficient Capacity。不校验 REQUESTED-TRANSPORT，忽略请求中的 LIFETIME。
     */
    void handleAllocateRequest(const StunPacket::Ptr& packet, const Pair::Ptr& pair);

    /**
     * @brief 处理 TURN Refresh 请求：LIFETIME 为 0 时立即释放 allocation，否则刷新存活时间。
     * @param packet Refresh 请求
     * @param pair TURN 客户端所在的路径
     * @note 无 allocation 时回复 437；响应中的 LIFETIME 固定为 600s（删除时为 0）。
     */
    void handleRefreshRequest(const StunPacket::Ptr& packet, const Pair::Ptr& pair);

    /**
     * @brief 处理 TURN CreatePermission 请求：为 XOR-PEER-ADDRESS 指定的 peer 安装/刷新权限。
     * @param packet CreatePermission 请求
     * @param pair TURN 客户端所在的路径
     * @note 缺少 XOR-PEER-ADDRESS 时回复 400；只处理第一个 XOR-PEER-ADDRESS；不检查是否已有 allocation。
     */
    void handleCreatePermissionRequest(const StunPacket::Ptr& packet, const Pair::Ptr& pair);

    /**
     * @brief 处理 TURN ChannelBind 请求：校验通道号与权限后，建立/刷新 通道号 -> peer 地址 的绑定。
     * @param packet ChannelBind 请求
     * @param pair TURN 客户端所在的路径
     * @note 缺少属性或通道号不在 0x4000~0x7FFF 时回复 400；没有该 peer 的权限时回复 403
     *       （RFC 规定 ChannelBind 本身会安装权限，这里要求先 CreatePermission）。
     */
    void handleChannelBindRequest(const StunPacket::Ptr& packet, const Pair::Ptr& pair);

    /**
     * @brief 处理 TURN Send indication：取出 DATA 负载，经 relay socket 转发给 XOR-PEER-ADDRESS 指定的 peer。
     * @param packet Send indication
     * @param pair TURN 客户端所在的路径
     * @note 缺少属性或无权限时静默丢弃（indication 没有响应）。
     */
    void handleSendIndication(const StunPacket::Ptr& packet, const Pair::Ptr& pair);

    /**
     * @brief 处理客户端发来的 ChannelData：按通道号找到 peer 地址，经 relay socket 转发。
     * @param channel_number 通道号
     * @param data 负载数据
     * @param len 负载长度（字节）
     * @param pair TURN 客户端所在的路径
     * @note 通道未绑定时丢弃。
     */
    void handleChannelData(uint16_t channel_number, const char* data, size_t len, const Pair::Ptr& pair) override;

    /**
     * @brief 请求认证：Binding 请求（STUN 服务）不校验，其余请求走基类的长期凭据校验。
     * @param packet 收到的请求或指示
     * @param pair 报文到达的路径
     * @return 认证结果
     */
    StunPacket::Authentication checkRequestAuthentication(const StunPacket::Ptr& packet, const Pair::Ptr& pair) override;

    /**
     * @brief 构造并发送 TURN Data indication（XOR-PEER-ADDRESS + DATA），把 peer 数据交付给 TURN 客户端。
     * @param peer_addr 数据来源的远端 peer 地址
     * @param buffer 负载数据
     * @param pair 发往 TURN 客户端的路径
     */
    void sendDataIndication(const sockaddr_storage& peer_addr, const toolkit::Buffer::Ptr &buffer, const Pair::Ptr& pair);

    /**
     * @brief 回复 401：Allocate 请求额外附带随机 NONCE（80 字节）与 REALM("ZLM")，引导客户端使用长期凭据；
     *        其他方法走基类（不带 NONCE/REALM）。
     * @param packet 认证失败的请求
     * @param pair 回复路径
     */
    void sendUnauthorizedResponse(const StunPacket::Ptr& packet, const Pair::Ptr& pair) override;

    /**
     * @brief 为 TURN 客户端分配 relay socket：已有则直接复用；否则从端口池取端口、选本地 IP、创建 UDP socket，
     *        并登记到 _relayed_pairs 与全局 relayed session 注册表。
     * @param pair TURN 客户端所在的路径
     * @return relay socket；端口池耗尽时返回 nullptr
     */
    toolkit::SocketHelper::Ptr allocateRelayed(const Pair::Ptr& pair);

    /**
     * @brief 创建 relay UDP socket：绑定 local_ip:local_port，软绑定 TURN 客户端地址，
     *        收到的远端 peer 数据交给 processRelayPacket()。
     * @param peer_host TURN 客户端 IP
     * @param peer_port TURN 客户端端口
     * @param local_ip relay 地址使用的本地 IP
     * @param local_port 从端口池分配的端口
     * @return relay socket
     */
    toolkit::SocketHelper::Ptr createRelayedUdpSocket(const std::string &peer_host, uint16_t peer_port, const std::string &local_ip, uint16_t local_port);

    /**
     * @brief 释放 TURN allocation：注销全局注册表条目，清空 relay pair（端口随之归还端口池）、权限、通道绑定和 allocation 事务 ID。
     * @note 无 allocation 时直接返回。
     */
    void releaseAllocation();

    /**
     * @brief 从全局 relayed session 注册表中移除本实例的条目（仅删除已失效或仍指向本实例的条目）。
     */
    void removeRelayedSessions();

    /**
     * @brief 由 _allocation_timer 每 10 秒调用：allocation 空闲超过 600 秒则释放。
     */
    void checkAllocationTimeout();

    /**
     * @brief 有 allocation 时重置存活计时。
     */
    // 数据面活动保活:刷新 allocation 存活时间，避免活跃转发被超时中断
    void touchAllocation();

protected:
    /// 发出过的 401 NONCE 列表；目前只追加，既不用于校验也不清理
    std::vector<toolkit::BufferLikeString> _nonce_list;

    /// TURN allocation 表：TURN 客户端地址 -> (从端口池分配的端口（析构时自动归还）, relay socket 对应的 Pair)
    std::unordered_map<sockaddr_storage /*peer ip:port*/, std::pair<std::shared_ptr<uint16_t> /* port */, Pair::Ptr /*relayed_pairs*/>,
        toolkit::SockUtil::SockAddrHash, toolkit::SockUtil::SockAddrEqual> _relayed_pairs;
    /// 会话 pair（弱引用，强引用由 IceSession 持有），用于把 peer 数据经会话 socket 回送给 TURN 客户端
    std::weak_ptr<Pair> _session_pair;
    // allocation 存活计时:每次数据面活动或 Refresh 时 resetTime()，超时由 elapsedTime() 判定
    toolkit::Ticker _allocation_ticker;
    std::string _allocation_transaction_id;              ///< 创建当前 allocation 的 Allocate 请求 transaction ID，用于识别重传
    std::shared_ptr<toolkit::Timer> _allocation_timer;   ///< allocation 超时检查定时器（10 秒周期），仅在开启 TURN 时创建
};

/**
 * @brief WebRTC 会话侧的 ICE agent（RFC 8445），支持 Full / Lite 两种实现与 controlling / controlled 两种角色。
 *
 * 主要流程：
 * 1. 收集：gatheringCandidate() 为每块非回环网卡创建 UDP socket 得到 host candidate，
 *    可选地向 STUN 服务器发 Binding 得到 srflx candidate、向 TURN 服务器发 Allocate 得到 relay candidate；
 * 2. 检查：connectivityCheck() 接收远端 candidate，与所有 host socket（以及 relay socket）组成 candidate pair，
 *    加入 check list 并立即发送 Binding 请求（无 Frozen/Waiting 调度，也未实现 triggered check）；
 * 3. 提名：controlling 一方在第一个检查成功的 pair 上发送带 USE-CANDIDATE 的 Binding（不等待更高优先级 pair）；
 *    controlled 一方收到 USE-CANDIDATE 后，在该 pair 已在 valid list 中（Lite 模式不校验）时完成选路；
 * 4. 完成：setSelectedPair() 确定 selected pair，回调 Listener::onIceTransportCompleted()；
 * 5. 作为 TURN 客户端：通过 CreatePermission / ChannelBind 建立到远端的中继，定时刷新权限与通道绑定，
 *    发送数据时自动封装为 ChannelData 或 Send indication。
 *
 * 生命周期：由 WebRtcTransport::onCreate() 创建并持有，随后调用 initialize()；WebRtcTransport::onDestory() 中释放。
 * 线程模型：所有接口都必须在 WebRtcTransport 的 poller 线程中调用。
 * 未实现：consent freshness (RFC 7675)、ICE restart、Failed 状态判定。
 */
class IceAgent : public IceTransport {

public:
    using Ptr = std::shared_ptr<IceAgent>; ///< 共享指针类型

    /**
     * @brief check list / valid list 中的一个 candidate pair（RFC 8445 §6.1.2）。
     *
     * 由 addToChecklist() 创建，以 shared_ptr 同时存放在 _check_list 和（检查成功后）_valid_list 中。
     */
    // 候选者对信息结构
    struct CandidatePair {
        Pair::Ptr _local_pair;                // 本地候选者对
        CandidateInfo _remote_candidate;      // 远程候选者信息
        CandidateInfo _local_candidate;       // 本地候选者信息
        uint64_t _priority;                   // 候选者对优先级（64位，符合RFC 8445）
        CandidateInfo::State _state;          // 连通性检查状态
        bool _nominated = false;              ///< 是否已被提名并选中（onCompleted() 中置位）

        /**
         * @brief 构造 candidate pair，初始状态为 Frozen，并按 本地=G、远端=D 计算 pair 优先级。
         * @param local_pair 本地传输路径
         * @param remote 远端 candidate
         * @param local 本地 candidate
         * @note 计算优先级时读取的是已被 std::move 过的形参 local/remote；
         *       由于 _priority 是整型，移动后值不变，结果仍正确。
         */
        CandidatePair(Pair::Ptr local_pair, CandidateInfo remote, CandidateInfo local)
            : _local_pair(std::move(local_pair))
            , _remote_candidate(std::move(remote))
            , _local_candidate(std::move(local))
            , _state(CandidateInfo::State::Frozen) {
            _priority = calCandidatePairPriority(local._priority, remote._priority);
        }

        /**
         * @brief 输出 "local 类型 ip:port <-> remote 类型 ip:port" 形式的日志字符串。
         * @return 描述字符串
         */
        std::string dumpString() const {
            return "local " + _local_candidate.dumpString() + " <-> remote " + _remote_candidate.dumpString();
        }

        /**
         * @brief 按 pair 优先级降序比较。
         * @param other 另一个 pair
         * @return 本 pair 优先级更高时返回 true
         */
        // 比较操作符，用于优先级排序（高优先级在前）
        bool operator<(const CandidatePair& other) const {
            return _priority > other._priority;
        }
    };

    /**
     * @brief ICE 会话整体状态（同时充当 check list 状态）。
     */
    enum class State {
        //checklist state and ice session state
        Running = 1,        //正在进行候选地址的连通性检测
        Nominated,          //发起提名，等待应答
        Completed,          //所有候选地址完成验证,且至少有一路连接检测成功
        Failed,             //所有候选地址检测失败,连接不可用
    };

    /**
     * @brief 状态转字符串，用于日志与 getChecklistInfo()。
     * @param state ICE 状态
     * @return 状态名；Nominated 没有对应分支，会返回 "Unknown"
     */
    static const char* stateToString(State state) {
        switch (state) {
            case State::Running: return "Running";
            case State::Completed: return "Completed";
            case State::Failed: return "Failed";
            default: return "Unknown";
        }
    }

    /**
     * @brief ICE 角色（RFC 8445），决定由谁提名 pair；冲突时依据 tiebreaker 切换。
     */
    enum class Role {
        Controlling = 1, ///< 控制方：发起提名（USE-CANDIDATE）；WebRtcTransport 角色不是 PEER（如 CLIENT）时取此角色
        Controlled,      ///< 受控方：等待对端提名；WebRtcTransport 角色为 PEER（应答方）时取此角色
    };

    /**
     * @brief ICE 实现类型。
     */
    enum class Implementation {
        Lite = 1, ///< ICE-lite（RFC 8445 §2.5）：不校验提名 pair 是否在 valid list 中，收到 USE-CANDIDATE 即选路；zl 作为 WHIP/WHEP 服务端时使用
        Full,     ///< Full ICE：完整的收集、检查与提名流程
    };

    /**
     * @brief 构造 ICE agent：生成随机 tiebreaker，注册 TURN Data indication 处理函数，
     *        并创建 60 秒周期的 TURN 权限/通道绑定刷新定时器。
     * @param listener 事件回调接收者（WebRtcTransport）
     * @param implementation Full 或 Lite
     * @param role 初始角色
     * @param ufrag 本端 ICE ufrag
     * @param password 本端 ICE password
     * @param poller 所属事件轮询线程
     * @note 刷新定时器回调捕获的是裸 this，依赖定时器随本对象一起销毁。
     */
    IceAgent(Listener* listener, Implementation implementation, Role role, 
             std::string ufrag, std::string password, toolkit::EventPoller::Ptr poller);
    virtual ~IceAgent() {}

    /**
     * @brief 设置 STUN/TURN 服务器信息；收集 srflx/relay candidate 及所有 TURN 客户端请求都依赖它。
     * @param ice_server 服务器信息，在发起 srflx/relay 收集前必须设置
     */
    void setIceServer(IceServerInfo::Ptr ice_server) {
        _ice_server = std::move(ice_server);
    }

    /**
     * @brief 收集本地 candidate：遍历所有非回环、非全零地址的网卡，各创建一个 UDP socket 作为 host candidate。
     * @param candidate_tuple socket 软绑定的目标：通常是 STUN/TURN 服务器；SFU 场景下也可以是远端 candidate
     * @param gathering_rflx 是否通过该 host socket 向 STUN 服务器发 Binding 收集 srflx candidate
     * @param gathering_relay 是否为每块网卡额外创建一个 socket 向 TURN 服务器发 Allocate 收集 relay candidate
     * @note 单块网卡出错（如创建 socket 抛异常）只打印告警并继续处理下一块。
     *       收集结果通过 Listener::onIceTransportGatheringCandidate() 异步通知。
     */
    void gatheringCandidate(const CandidateTuple::Ptr& candidate_tuple, bool gathering_rflx, bool gathering_relay);

    /**
     * @brief 添加一个远端 candidate 并发起连通性检查。
     *
     * 若是新的远端 candidate：与每个传输类型匹配的 host socket 组成 pair 加入 check list 并发 Binding；
     * 若已有本地 relay candidate，再经每个 relay socket 建立 TURN 权限并检查。
     * @param candidate 远端 candidate（含对端 ufrag/pwd）
     * @note 无论是否重复都会把状态置为 Running（包括已 Completed 的情况）。
     */
    void connectivityCheck(CandidateInfo& candidate);

    /**
     * @brief 在指定 pair 上发起提名：发送带 USE-CANDIDATE 的 Binding 请求（controlling 角色使用）。
     * @param pair 要提名的本地路径
     * @param candidate 远端 candidate（提供对端 ufrag/pwd 与 PRIORITY）
     */
    void nominated(const Pair::Ptr& pair, CandidateTuple& candidate);

    /**
     * @brief 发送数据：pair 为空时使用 selected pair；pair 带中继地址时封装为 TURN ChannelData / Send indication。
     * @param buf 待发送数据
     * @param pair 发送路径，可为空
     * @param flush 是否立即 flush（经中继发送时该参数被忽略）
     * @note pair 与 selected pair 都为空时只打印告警并丢弃。
     */
    void sendSocketData(const toolkit::Buffer::Ptr& buf, const Pair::Ptr& pair, bool flush = true) override;

    /**
     * @brief 获取 ICE 实现类型。
     * @return Full 或 Lite
     */
    IceAgent::Implementation getImplementation() const {
        return _implementation;
    }

    /**
     * @brief 设置 ICE 实现类型（函数名中的 "setget" 为原有命名）。
     * @param implementation Full 或 Lite
     */
    void setgetImplementation(IceAgent::Implementation implementation) { 
        InfoL << (uint32_t)implementation;
        _implementation = implementation;
    }

    /**
     * @brief 获取当前 ICE 角色。
     * @return Controlling 或 Controlled
     */
    IceAgent::Role getRole() const {
        return _role;
    }

    /**
     * @brief 设置 ICE 角色（角色冲突处理时也会调用），并打印日志。
     * @param role 新角色
     */
    void setRole(IceAgent::Role role) { 
        InfoL << (uint32_t)role;
        _role = role;
    }

    /**
     * @brief 获取 ICE 会话状态。
     * @return 当前状态
     */
    IceAgent::State getState() const {
        return _state;
    }

    /**
     * @brief 设置 ICE 会话状态，并打印日志。
     * @param state 新状态
     */
    void setState(IceAgent::State state) { 
        InfoL << stateToString(state);
        _state = state;
    }

    /**
     * @brief 获取 selected pair。
     * @param try_last false 返回当前 selected pair；true 返回旧 pair 列表中最近一个仍存活的 pair（顺带清理已失效条目）
     * @return 对应的 pair，可能为空
     */
    Pair::Ptr getSelectedPair(bool try_last = false);

    /**
     * @brief 设置 selected pair：与当前相同则不变；否则把旧的 selected pair 移到旧 pair 列表头部，
     *        并回调 Listener::onIceTransportSelectedTuple()。
     * @param pair 新的 selected pair
     * @return selected pair 发生变化返回 true，与当前相同返回 false
     */
    bool setSelectedPair(const Pair::Ptr& pair);

    /**
     * @brief socket 关闭时移除使用该 socket 的 pair；若移除的是 selected pair，则回退到最近的旧 pair。
     * @param socket 已关闭的 socket（由 WebRtcSession 关闭时传入）
     */
    void removePair(const toolkit::SocketHelper *socket);

    /**
     * @brief 获取所有仍存活的 pair：selected pair 在前，随后是旧 pair（顺带清理已失效条目）。
     * @return pair 列表；WebRtcTransport 关闭时用它逐个 shutdown socket
     */
    std::vector<Pair::Ptr> getPairs();

    /**
     * @brief 导出 ICE 调试信息 JSON：本地/远端 candidate、check list（状态、优先级、是否提名）、
     *        ICE 状态与 selected pair。
     * @return JSON 对象
     */
    // 获取checklist信息，用于API查询
    Json::Value getChecklistInfo() const;

    /**
     * @brief 汇总所有本地 socket（host + relay）的接收速率。
     * @return 接收速率（字节/秒，由 toolkit::Socket 统计）
     */
    size_t getRecvSpeed();

    /**
     * @brief 汇总所有本地 socket 的累计接收字节数。
     * @return 累计接收字节数
     */
    size_t getRecvTotalBytes();

    /**
     * @brief 汇总所有本地 socket 的发送速率。
     * @return 发送速率（字节/秒，由 toolkit::Socket 统计）
     */
    size_t getSendSpeed();

    /**
     * @brief 汇总所有本地 socket 的累计发送字节数。
     * @return 累计发送字节数
     */
    size_t getSendTotalBytes();

protected:
    /**
     * @brief 通过 host socket 向 STUN 服务器发送 Binding 请求，收集 srflx candidate。
     * @param pair host socket 所在路径（对端为 STUN 服务器）
     */
    void gatheringSrflxCandidate(const Pair::Ptr& pair);

    /**
     * @brief 通过 relay socket 向 TURN 服务器发送 Allocate 请求，收集 relay candidate。
     * @param pair relay socket 所在路径（对端为 TURN 服务器）
     */
    void gatheringRelayCandidate(const Pair::Ptr& pair);

    /**
     * @brief 经本地 relay candidate 对一个远端 candidate 做连通性检查：对每个 relay socket，
     *        先向 TURN 服务器为该远端地址发 CreatePermission，再构造带 _relayed_addr 的 pair 加入 check list。
     * @param candidate 远端 candidate
     * @warning 依赖 _ice_server 已设置（读取 TURN 服务器地址）。
     */
    void localRelayedConnectivityCheck(CandidateInfo& candidate);

    /**
     * @brief 在指定 pair 上发送普通连通性检查 Binding 请求（不带 USE-CANDIDATE）。
     * @param pair 本地路径
     * @param candidate 远端 candidate（提供对端 ufrag/pwd 与 PRIORITY）
     */
    void connectivityCheck(const Pair::Ptr& pair, CandidateTuple& candidate);

    /**
     * @brief triggered check（RFC 8445 §7.3.1.4），目前为空实现。
     * @param pair 收到 Binding 请求的路径
     */
    void tryTriggerredCheck(const Pair::Ptr& pair);

    /**
     * @brief 向 STUN 服务器发送不带 MESSAGE-INTEGRITY、FINGERPRINT 的普通 Binding 请求（用于收集 srflx）。
     * @param pair 发送路径
     * @param handler 响应回调
     * @warning 依赖 _ice_server 已设置。
     */
    void sendBindRequest(const Pair::Ptr& pair, MsgHandler handler);

    /**
     * @brief 发送 ICE 连通性检查 Binding 请求（RFC 8445 §7.2.2）：USERNAME 为 "对端ufrag:本端ufrag"，
     *        按当前角色携带 ICE-CONTROLLING / ICE-CONTROLLED（含 tiebreaker），可选 USE-CANDIDATE 与 PRIORITY，
     *        MESSAGE-INTEGRITY 使用对端 password 计算。
     * @param pair 发送路径
     * @param candidate 远端 candidate（_ufrag/_pwd 为对端凭据；_priority 非 0 时作为 PRIORITY 属性值）
     * @param use_candidate 是否携带 USE-CANDIDATE（提名）
     * @param handler 响应回调
     */
    void sendBindRequest(const Pair::Ptr& pair, CandidateTuple& candidate, bool use_candidate, MsgHandler handler);

    /**
     * @brief 向 TURN 服务器发送首个 Allocate 请求（REQUESTED-TRANSPORT=UDP，不带 MESSAGE-INTEGRITY），
     *        期待 401 挑战后由 processUnauthorizedResponse() 带凭据重发。
     * @param pair relay socket 所在路径
     * @warning 依赖 _ice_server 已设置。
     */
    void sendAllocateRequest(const Pair::Ptr& pair);

    /**
     * @brief 向 TURN 服务器发送 CreatePermission 请求，并预先在本地权限表中登记该 peer（不等服务器确认）。
     * @param pair relay socket 所在路径
     * @param peer_addr 需要授权的远端 peer 地址
     * @note 成功响应后会继续为该 peer 发起 ChannelBind。
     */
    void sendCreatePermissionRequest(const Pair::Ptr& pair, const sockaddr_storage& peer_addr);

    /**
     * @brief 向 TURN 服务器发送 ChannelBind 请求，成功后在本地登记通道绑定。
     * @param pair relay socket 所在路径
     * @param channel_number 要绑定的通道号（0x4000~0x7FFF）
     * @param peer_addr 绑定的远端 peer 地址
     */
    void sendChannelBindRequest(const Pair::Ptr& pair, uint16_t channel_number, const sockaddr_storage& peer_addr);

    /**
     * @brief 处理对端的 ICE 连通性检查 Binding 请求：检测并处理角色冲突（RFC 8445 §7.3.1.1），回复 XOR-MAPPED-ADDRESS；
     *        带 USE-CANDIDATE 且本端为 controlled 时，暂存响应并进入 onCompleted() 选路。
     * @param packet Binding 请求（已通过短期凭据认证）
     * @param pair 请求到达的路径
     * @note 带 USE-CANDIDATE 而本端为 controlling 时不回复任何响应；未根据 PRIORITY 学习远端 peer-reflexive candidate。
     */
    void handleBindingRequest(const StunPacket::Ptr& packet, const Pair::Ptr& pair) override;

    /**
     * @brief 487 Role Conflict 的角色切换（RFC 8445 §7.2.5.1）：请求带 ICE-CONTROLLING 则切换为 controlled，
     *        带 ICE-CONTROLLED 则切换为 controlling。若本端角色在请求发出后已经切换过，则不再重复切换。
     * @param request 产生 487 的原始 Binding 请求
     */
    void onRoleConflictResponse(const StunPacket::Ptr& request) override;

    /**
     * @brief 处理 srflx 收集的 Binding 响应：取 XOR-MAPPED-ADDRESS 生成 srflx candidate（base 为本地 socket 地址）。
     * @param packet Binding 响应
     * @param pair 响应到达的路径
     */
    void handleGatheringCandidateResponse(const StunPacket::Ptr& packet, const Pair::Ptr& pair);

    /**
     * @brief 处理连通性检查的 Binding 响应：成功时（非中继路径）生成本地 prflx candidate，并调用 onConnected()；
     *        487 角色冲突时（角色已由 onRoleConflictResponse() 切换）用新角色重新检查。
     * @param packet Binding 响应
     * @param pair 响应到达的路径
     * @param candidate 发起检查时的远端 candidate（std::bind 保存的拷贝）
     */
    void handleConnectivityCheckResponse(const StunPacket::Ptr& packet, const Pair::Ptr& pair, CandidateTuple& candidate);

    /**
     * @brief 处理提名 Binding（USE-CANDIDATE）的响应：成功时调用 onCompleted() 完成选路；
     *        487 角色冲突时（本端已降为 controlled）停止提名并把状态恢复为 Running，等待对端提名。
     * @param packet Binding 响应
     * @param pair 响应到达的路径
     * @param candidate 提名时的远端 candidate
     */
    void handleNominatedResponse(const StunPacket::Ptr& packet, const Pair::Ptr& pair, CandidateTuple& candidate);

    /**
     * @brief 处理 Allocate 成功响应：取 XOR-RELAYED-ADDRESS 生成本地 relay candidate。
     * @param packet Allocate 响应
     * @param pair relay socket 所在路径
     */
    void handleAllocateResponse(const StunPacket::Ptr& packet, const Pair::Ptr& pair);

    /**
     * @brief 处理 CreatePermission 成功响应：分配下一个通道号并发起 ChannelBind。
     * @param packet CreatePermission 响应
     * @param pair relay socket 所在路径
     * @param peer_addr 已授权的远端 peer 地址
     */
    void handleCreatePermissionResponse(const StunPacket::Ptr& packet, const Pair::Ptr& pair, const sockaddr_storage& peer_addr);

    /**
     * @brief 处理 ChannelBind 成功响应：在本地登记 通道号 -> peer 地址。
     * @param packet ChannelBind 响应
     * @param pair relay socket 所在路径
     * @param channel_number 绑定的通道号
     * @param peer_addr 绑定的远端 peer 地址
     */
    void handleChannelBindResponse(const StunPacket::Ptr& packet, const Pair::Ptr& pair, uint16_t channel_number, const sockaddr_storage& peer_addr);

    /**
     * @brief 处理 TURN 服务器发来的 Data indication：校验权限后取出负载，把 XOR-PEER-ADDRESS 写入 pair 的 _relayed_addr，
     *        再通过 Listener::onIceTransportRecvData() 交给上层（上层会再回送给 processSocketData() 解复用）。
     * @param packet Data indication
     * @param pair 来自 TURN 服务器的路径（会被原地修改 _relayed_addr）
     */
    void handleDataIndication(const StunPacket::Ptr& packet, const Pair::Ptr& pair);

    /**
     * @brief 处理 TURN 服务器发来的 ChannelData：按通道号找到 peer 地址，拷贝一个带 _relayed_addr 的 pair，
     *        再通过 Listener::onIceTransportRecvData() 交给上层。
     * @param channel_number 通道号
     * @param data 负载数据
     * @param len 负载长度（字节）
     * @param pair 来自 TURN 服务器的路径
     */
    void handleChannelData(uint16_t channel_number, const char* data, size_t len, const Pair::Ptr& pair) override;

    /**
     * @brief 新本地 candidate 的统一入口：计算优先级、按 5 元组去重、通知上层；
     *        若为 relay candidate，对已知的所有远端 candidate 补做中继连通性检查。
     * @param pair candidate 所在的本地路径
     * @param candidate 本地 candidate，函数内会写入 _priority
     */
    void onGatheringCandidate(const Pair::Ptr& pair, CandidateInfo& candidate);

    /**
     * @brief 连通性检查成功：将 check list 中匹配的 pair 置为 Succeeded 并加入 valid list；
     *        controlling 角色随即提名该 pair；controlled 角色若有先前暂存的提名 pair 则完成选路。
     * @param pair 检查成功的路径
     * @note 仅在状态为 Running 时处理。
     */
    void onConnected(const Pair::Ptr& pair);

    /**
     * @brief 提名完成：Full 模式下要求 pair 在 valid list 中（否则暂存为 _nominated_pair 等待检查成功），
     *        Lite 模式直接通过；随后设置 selected pair、状态置为 Completed、回调 onIceTransportCompleted()，
     *        并发送暂存的 USE-CANDIDATE 响应。
     * @param pair 被提名的路径
     */
    void onCompleted(const Pair::Ptr& pair);

    /**
     * @brief 由 _refresh_timer 每 60 秒调用：删除超过 5 分钟的权限，对超过 4 分钟的权限重新发 CreatePermission。
     * @note 仅在 _ice_server 为 TURN 时生效；只使用第一个 relay socket 发送。
     */
    void refreshPermissions();

    /**
     * @brief 由 _refresh_timer 每 60 秒调用：删除超过 10 分钟的通道绑定，对超过 8 分钟的绑定重新发 ChannelBind。
     * @note 仅在 _ice_server 为 TURN 时生效；只使用第一个 relay socket 发送。
     */
    void refreshChannelBindings();

    /**
     * @brief 构造并发送 TURN Send indication（XOR-PEER-ADDRESS + DATA），经 TURN 服务器把数据转发给远端 peer。
     * @param peer_addr 远端 peer 地址
     * @param buffer 负载数据
     * @param pair 发往 TURN 服务器的路径（不带 _relayed_addr）
     */
    void sendSendIndication(const sockaddr_storage& peer_addr, const toolkit::Buffer::Ptr& buffer, const Pair::Ptr& pair);

    /**
     * @brief 经 TURN 中继发送数据：去掉 pair 的中继地址得到发往 TURN 服务器的路径，
     *        有权限时，已绑定通道则用 ChannelData，否则用 Send indication。
     * @param buffer 负载数据
     * @param pair 带 _relayed_addr 的路径
     * @param flush 未使用
     * @note 没有该 peer 的权限时丢弃并告警。
     */
    void sendRelayPacket(const toolkit::Buffer::Ptr& buffer, const Pair::Ptr& pair, bool flush);

private:

    /**
     * @brief 查找 pair 所用 socket 对应的本地 candidate（取该 socket 的第一个 candidate，通常是 host 或 relay）。
     * @param local_pair 本地路径
     * @return 本地 candidate 拷贝
     * @throw std::invalid_argument 该 socket 没有任何 candidate 时抛出
     */
    CandidateInfo getLocalCandidateInfo(const Pair::Ptr& local_pair);

    /**
     * @brief 组成 candidate pair 加入 check list（状态直接置为 InProgress，按优先级降序重排），并立即发起连通性检查。
     * @param local_pair 本地路径（函数内会拷贝）
     * @param remote_candidate 远端 candidate
     * @note 找不到本地 candidate 等异常会被捕获并打印告警；不做重复 pair 检查。
     */
    void addToChecklist(const Pair::Ptr& local_pair, CandidateInfo& remote_candidate);

protected:
    IceServerInfo::Ptr _ice_server;                  ///< STUN/TURN 服务器信息（含 TURN 凭据），由 setIceServer() 设置，可能为空

    std::shared_ptr<toolkit::Timer> _refresh_timer;  ///< TURN 权限/通道绑定刷新定时器，周期 60 秒，构造时创建

    // for candidate

    Implementation _implementation = Implementation::Full;  ///< ICE 实现类型，默认 Full
    Role  _role  = Role::Controlling;            //ice role
    uint64_t _tiebreaker = 0;                    // 8 bytes unsigned integer.
    State _state = IceAgent::State::Running;     //ice session state

    Pair::Ptr _selected_pair;          ///< 当前 selected pair，发送数据的默认路径；为空表示尚未完成选路
    /// controlled 角色收到提名但该 pair 尚未出现在 valid list 时暂存，待 onConnected() 后补做 onCompleted()
    Pair::Ptr _nominated_pair;
    /// controlled 角色收到 USE-CANDIDATE 请求时暂存的成功响应，在 onCompleted() 选路成功后才发送，发送后清空
    StunPacket::Ptr _nominated_response;
    /// 历史 selected pair（弱引用，最近的在表头）；selected pair 的 socket 被移除时从这里回退。
    /// 仅在其他地方仍持有强引用时条目才有效，失效条目在访问时清理
    std::list<std::weak_ptr<Pair> > _old_pairs;

    /**
     * @brief 本地 candidate 与本地 socket 的双向索引。
     *
     * 一个 socket 可对应多个 candidate（例如 host socket 上同时有 host / srflx / prflx candidate），
     * 一个 candidate 只对应一个 socket。socket 另按 host / relay 分组，便于组 pair 与统计流量。
     * 由 IceAgent 独占，仅在 poller 线程中访问。
     */
    // 双向索引的候选地址管理结构
    struct SocketCandidateManager {
        // socket -> candidates 的一对多映射
        std::unordered_map<toolkit::SocketHelper::Ptr, std::vector<CandidateInfo>> socket_to_candidates;

        // candidate -> socket 的映射（用于快速查找）
        std::unordered_map<CandidateInfo, toolkit::SocketHelper::Ptr, CandidateTuple::ClassHash, CandidateTuple::ClassEqual> candidate_to_socket;

        // 按类型分组的socket列表，方便遍历
        std::vector<toolkit::SocketHelper::Ptr> _host_sockets;    // HOST类型socket
        std::vector<toolkit::SocketHelper::Ptr> _relay_sockets;   // RELAY类型socket

        bool _has_relayed_candidate = false; ///< 是否已收集到至少一个本地 relay candidate；为 true 后新的远端 candidate 也会经中继检查

        /**
         * @brief 登记 socket 与 candidate 的映射，并按 candidate 类型把 socket 归入 host 或 relay 分组。
         *
         * 去重依据为 CandidateTuple::ClassEqual，即 地址 + 端口 + 优先级 + 传输协议 + 安全属性。
         * @param socket candidate 所在的本地 socket
         * @param candidate 本地 candidate
         * @return 新增成功返回 true；已存在相同 candidate 返回 false
         * @note 非 RELAY 类型（host/srflx/prflx）的 socket 都归入 host 分组。
         */
        // 添加映射关系，带5元组重复检查
        bool addMapping(toolkit::SocketHelper::Ptr socket, const CandidateInfo& candidate) {
            // 检查5元组是否已存在
            if (candidate_to_socket.find(candidate) != candidate_to_socket.end()) {
                return false; // 已存在相同的5元组
            }
            
            socket_to_candidates[socket].push_back(candidate);
            candidate_to_socket[candidate] = socket;
            
            // 按类型分组
            if (candidate._type != CandidateInfo::AddressType::RELAY) {
                addHostSocket(std::move(socket));
            } else if (candidate._type == CandidateInfo::AddressType::RELAY) {
                addRelaySocket(std::move(socket));
            }
            
            return true;
        }
        
        /**
         * @param socket 本地 socket
         * @return 该 socket 上的全部 candidate 拷贝；未登记时返回空列表
         */
        // 获取socket对应的所有candidates
        std::vector<CandidateInfo> getCandidates(const toolkit::SocketHelper::Ptr& socket) const {
            auto it = socket_to_candidates.find(socket);
            return (it != socket_to_candidates.end()) ? it->second : std::vector<CandidateInfo>();
        }

        /**
         * @param candidate 本地 candidate
         * @return 对应的 socket；未登记时返回 nullptr
         */
        // 获取candidate对应的socket
        toolkit::SocketHelper::Ptr getSocket(const CandidateInfo& candidate) const {
            auto it = candidate_to_socket.find(candidate);
            return (it != candidate_to_socket.end()) ? it->second : nullptr;
        }

        /**
         * @return 所有 host socket 与 relay socket（host 在前），用于流量统计
         */
        // 获取所有socket（便于遍历）
        std::vector<toolkit::SocketHelper::Ptr> getAllSockets() const {
            std::vector<toolkit::SocketHelper::Ptr> result;
            result.reserve(_host_sockets.size() + _relay_sockets.size());
            result.insert(result.end(), _host_sockets.begin(), _host_sockets.end());
            result.insert(result.end(), _relay_sockets.begin(), _relay_sockets.end());
            return result;
        }
        
        /**
         * @return 所有已登记本地 candidate 的拷贝（顺序不确定）
         */
        // 获取所有candidates（便于遍历）
        std::vector<CandidateInfo> getAllCandidates() const {
            std::vector<CandidateInfo> result;
            for (auto& pair : candidate_to_socket) {
                result.push_back(pair.first);
            }
            return result;
        }

        /**
         * @param socket 要加入 host 分组的 socket，已存在时忽略
         * @note 只登记分组，不建立 candidate 映射。
         */
        // 直接添加host socket
        void addHostSocket(toolkit::SocketHelper::Ptr socket) {
            if (std::find(_host_sockets.begin(), _host_sockets.end(), socket) == _host_sockets.end()) {
                _host_sockets.emplace_back(std::move(socket));
            }
        }

        /**
         * @param socket 要加入 relay 分组的 socket，已存在时忽略
         * @note 只登记分组，不建立 candidate 映射。
         */
        // 直接添加relay socket
        void addRelaySocket(toolkit::SocketHelper::Ptr socket) {
            if (std::find(_relay_sockets.begin(), _relay_sockets.end(), socket) == _relay_sockets.end()) {
                _relay_sockets.emplace_back(std::move(socket));
            }
        }

        /**
         * @return host socket 列表引用
         */
        // 获取host sockets
        const std::vector<toolkit::SocketHelper::Ptr>& getHostSockets() const {
            return _host_sockets;
        }

        /**
         * @return relay socket 列表引用
         */
        // 获取relay sockets
        const std::vector<toolkit::SocketHelper::Ptr>& getRelaySockets() const {
            return _relay_sockets;
        }

        /**
         * @param socket 要从 host 分组移除的 socket，不存在时忽略
         * @note 不会删除 candidate 映射。
         */
        // 移除host socket
        void removeHostSocket(const toolkit::SocketHelper::Ptr& socket) {
            auto it = std::find(_host_sockets.begin(), _host_sockets.end(), socket);
            if (it != _host_sockets.end()) {
                _host_sockets.erase(it);
            }
        }

        /**
         * @param socket 要从 relay 分组移除的 socket，不存在时忽略
         * @note 不会删除 candidate 映射。
         */
        // 移除relay socket
        void removeRelaySocket(const toolkit::SocketHelper::Ptr& socket) {
            auto it = std::find(_relay_sockets.begin(), _relay_sockets.end(), socket);
            if (it != _relay_sockets.end()) {
                _relay_sockets.erase(it);
            }
        }

        /**
         * @note 不会删除 candidate 映射。
         */
        // 清空host sockets
        void clearHostSockets() {
            _host_sockets.clear();
        }

        /**
         * @note 不会删除 candidate 映射。
         */
        // 清空relay sockets
        void clearRelaySockets() {
            _relay_sockets.clear();
        }

        /**
         * @return host socket 个数
         */
        // 获取host socket数量
        size_t getHostSocketCount() const {
            return _host_sockets.size();
        }

        /**
         * @return relay socket 个数
         */
        // 获取relay socket数量
        size_t getRelaySocketCount() const {
            return _relay_sockets.size();
        }
    };

    //for GATHERING_CANDIDATE
    SocketCandidateManager _socket_candidate_manager; //local candidates

    /// 远端 candidate 集合类型（按 CandidateTuple::ClassHash / ClassEqual 去重，不比较类型）
    //for CONNECTIVITY_CHECK
    using CandidateSet = std::unordered_set<CandidateInfo, CandidateTuple::ClassHash, CandidateTuple::ClassEqual>;
    CandidateSet _remote_candidates; ///< 已收到的远端 candidate，用于去重以及 relay candidate 就绪后补做中继检查

    /// check list：所有已组成的 candidate pair，按 pair 优先级降序排列；只增不减
    //TODO:当前仅支持多数据流复用一个checklist
    std::vector<std::shared_ptr<CandidatePair>> _check_list;
    /// valid list：连通性检查成功的 candidate pair，按成功先后追加
    std::vector<std::shared_ptr<CandidatePair>> _valid_list;
    /// 最终被提名选中的 candidate pair，仅用于 getChecklistInfo() 输出
    std::shared_ptr<CandidatePair> _select_candidate_pair;

};

} // namespace RTC
#endif //ZLMEDIAKIT_WEBRTC_ICE_TRANSPORT_HPP
