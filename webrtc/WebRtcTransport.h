/*
 * Copyright (c) 2016-present The ZLMediaKit project authors. All Rights Reserved.
 *
 * This file is part of ZLMediaKit(https://github.com/ZLMediaKit/ZLMediaKit).
 *
 * Use of this source code is governed by MIT-like license that can be found in the
 * LICENSE file in the root of the source tree. All contributing project authors
 * may be found in the AUTHORS file in the root of the source tree.
 */

#ifndef ZLMEDIAKIT_WEBRTC_TRANSPORT_H
#define ZLMEDIAKIT_WEBRTC_TRANSPORT_H

/**
 * @file WebRtcTransport.h
 * @brief zl WebRTC 模块的核心传输层：一条 WebRTC 连接（PeerConnection）在 zl 内部的完整收发栈。
 *
 * 本文件声明的主要类型：
 *  - WebRtcInterface / WebRtcException：信令层（HTTP API、WHIP/WHEP、WebSocket 信令、C API）看到的统一接口，
 *    负责 SDP offer/answer 协商、candidate 设置与 transport 标识符查询；WebRtcException 是协商失败时的占位实现。
 *  - WebRtcTransport：分层收发骨架。接收方向按首字节多路分用（RFC 7983）：
 *    STUN/TURN ChannelData 交给 IceAgent，DTLS 交给 DtlsTransport，RTP/RTCP（RFC 5761 复用判定）经 SRTP 解密后
 *    回调子类；发送方向 RTP/RTCP 先经 SRTP 加密再经 ICE 选中的 pair 发出。DTLS 握手完成后导出 SRTP 密钥
 *    （RFC 5764），并在启用 ENABLE_SCTP 时建立 SCTP association 承载 datachannel。
 *  - WebRtcTransportImp：在骨架之上实现 RTP/RTCP 业务：按 MID（BUNDLE 头扩展）/SSRC/PT 路由收包，
 *    jitter buffer 排序、NACK（RFC 4585）与 RTX（RFC 4588）重传、RED（RFC 2198）解包、TWCC/REMB、PLI、
 *    SR/RR/XR(RRTR/DLRR，RFC 3611) 处理、simulcast（rid / ssrc-group SIM）映射，以及发送侧 seq/ts 源切换校正。
 *  - RtpSwitchCorrector / MediaTrack / WrappedMediaTrack 及其派生类：按 m-line 组织的收发轨道状态。
 *  - WebRtcTransportManager：以 transport 标识符（即本端 ICE ufrag）为 key 的全局弱引用表，
 *    供 WebRtcSession 按 STUN USERNAME 路由数据包、HTTP 删除接口和信令服务查找 transport。
 *  - WebRtcArgs / WebRtcPluginManager：按信令 type（push/play/talk/echo）创建具体 transport 子类的插件机制。
 *  - Rtc 命名空间：配置文件 [rtc] 段的配置项键名。
 *
 * 配合文件：IceTransport.hpp（ICE agent，STUN/TURN）、DtlsTransport.hpp（DTLS 握手与密钥导出）、
 * SrtpSession.hpp（SRTP/SRTCP 加解密）、SctpAssociation.hpp（datachannel）、Sdp.h（SDP 模型与 RtcConfigure）、
 * Nack.h（NACK 生成与重传缓存）、TwccContext.h（TWCC 反馈）、RtpExt.h（RTP 头扩展）、
 * WebRtcPlayer / WebRtcPusher / WebRtcTalk / WebRtcEchoTest（业务子类）、WebRtcSession（UDP/TCP 网络入口）。
 */

#include <memory>
#include <string>
#include <functional>
#include "DtlsTransport.hpp"
#include "IceTransport.hpp"
#include "SrtpSession.hpp"
#include "StunPacket.hpp"
#include "Sdp.h"
#include "Util/mini.h"
#include "Poller/EventPoller.h"
#include "Network/Socket.h"
#include "Network/Session.h"
#include "Nack.h"
#include "TwccContext.h"
#include "SctpAssociation.hpp"
#include "Rtcp/RtcpContext.h"
#include "Rtsp/RtspMediaSource.h"

using namespace RTC;
namespace mediakit {

/**
 * @brief ICE 传输策略，对应配置项 rtc.iceTransportPolicy（取值 0/1/2）。
 *
 * 由 IceTransport.cpp 在连通性检查选择 candidate pair 时读取配置并按此过滤：
 * 仅允许 relay（TURN 中继）路径，或仅允许非 relay 的直连路径，或不限制。
 */
// ICE transport policy enum
enum class IceTransportPolicy {
    kAll = 0,        // 不限制，支持所有连接类型（默认）
    kRelayOnly = 1,  // 仅支持Relay转发
    kP2POnly = 2     // 仅支持P2P直连
};

/**
 * @brief 配置文件 [rtc] 段的配置项键名（值为 "rtc.xxx" 字符串），定义与默认值见 WebRtcTransport.cpp。
 *
 * 读取方式统一为 GET_CONFIG / GET_CONFIG_FUNC，支持热加载。
 * 此处只导出了其他模块需要使用的键，仅本模块内部使用的键（码率、datachannel 回显等）只在 .cpp 中定义。
 */
// RTC配置项目  [AUTO-TRANSLATED:65784416]
// RTC configuration project
namespace Rtc {
extern const std::string kPort;                 ///< rtc.port：WebRTC 单端口 UDP 服务器端口，所有客户端的 STUN/DTLS/SRTP/SRTCP 复用此端口；默认 8000，0 表示不生成 UDP candidate
extern const std::string kTcpPort;              ///< rtc.tcpPort：WebRTC over TCP（ICE-TCP passive）端口；默认 8000，0 表示不生成 TCP candidate
extern const std::string kTimeOutSec;           ///< rtc.timeoutSec：收不到 rtp/rtcp/datachannel 数据的超时时间，单位秒，默认 15；为 0 时 getTimeOutSec() 回退为 5 秒
extern const std::string kSignalingPort;        ///< rtc.signalingPort：WebSocket 信令服务器（P2P 模式）端口，默认 0 表示不启用
extern const std::string kSignalingSslPort;     ///< rtc.signalingSslPort：WebSocket over SSL 信令服务器端口，默认 0 表示不启用
extern const std::string kIcePort;              ///< rtc.icePort：内置 STUN/TURN 服务 UDP 端口，默认 0 表示不启用
extern const std::string kIceTcpPort;           ///< rtc.iceTcpPort：内置 STUN/TURN 服务 TCP 端口，默认 0 表示不启用
extern const std::string kEnableTurn;           ///< rtc.enableTurn：内置 ICE 服务是否提供 TURN 中继（否则仅 STUN），默认 1
extern const std::string kIceTransportPolicy;   ///< rtc.iceTransportPolicy：ICE 传输策略，取值见 IceTransportPolicy（0 不限制/1 仅 relay/2 仅 P2P），默认 0
extern const std::string kIceSessionTimeoutSec; ///< rtc.iceSessionTimeoutSec：内置 ICE 服务的 UDP 会话空闲超时，单位秒，默认 60，0 表示关闭
extern const std::string kIceUfrag;             ///< rtc.iceUfrag：内置 STUN/TURN 服务使用的 ICE ufrag（长期凭据用户名），默认 "ZLMediaKit"
extern const std::string kIcePwd;               ///< rtc.icePwd：内置 STUN/TURN 服务使用的 ICE 密码，默认 "ZLMediaKit"
extern const std::string kExternIP;             ///< rtc.externIP：对客户端可见的 IP 列表（一般为公网 IP），逗号分隔，支持 "$ENV" 形式的环境变量；为空时自动使用本机网卡 IP
extern const std::string kInterfaces;           ///< rtc.interfaces：ICE 绑定 socket 时使用的网卡 IP（解决弹性公网 IP 无法直接 bind 的问题），支持 "$ENV" 环境变量
}//namespace RTC

/**
 * @brief 信令层使用的 WebRTC 协商接口。
 *
 * WebRtcPluginManager::negotiateSdp 通过 onCreateWebRtc 回调把具体对象（WebRtcTransport 子类，或失败时的
 * WebRtcException）以 const 引用交给信令层；信令层（WebApi 的 /index/api/webrtc、WHIP/WHEP、WebSocket 信令
 * WebRtcSignalingPeer、C API mk_webrtc）再 const_cast 后调用 getAnswerSdp 等方法完成 SDP 交换。
 * 回调期间对象的生命周期由创建它的插件 / transport 自身（WebRtcTransportImp::_self 自持有）保证。
 */
class WebRtcInterface {
public:
    virtual ~WebRtcInterface() = default;

    /**
     * @brief 作为应答方：解析远端 offer SDP，生成本端 answer SDP。
     * @param offer 远端 offer SDP 文本
     * @return 本端 answer SDP 文本
     * @warning 失败时抛出异常（WebRtcException 直接抛出构造时的 SockException）。
     */
    virtual std::string getAnswerSdp(const std::string &offer) = 0;

    /**
     * @brief 作为发起方：生成本端 offer SDP。
     * @return 本端 offer SDP 文本
     * @warning 失败时抛出异常。
     */
    virtual std::string createOfferSdp() = 0;

    /**
     * @brief 作为发起方：设置远端返回的 answer SDP。
     * @param answer 远端 answer SDP 文本
     * @warning 失败时抛出异常。
     */
    virtual void setAnswerSdp(const std::string &answer) = 0;

    /**
     * @brief 获取 transport 唯一标识符。
     * @return 标识符；对 WebRtcTransport 而言即本端 ICE ufrag，也是 WebRtcTransportManager 的查找 key
     */
    virtual const std::string& getIdentifier() const = 0;

    /**
     * @brief 获取 WHIP/WHEP 删除资源时校验用的随机 token（见 /index/api/delete_webrtc）。
     * @return token 字符串；默认实现返回空串
     */
    virtual const std::string& deleteRandStr() const { static std::string s_null; return s_null; }

    /**
     * @brief 指定 answer SDP 中携带的本端 candidate 列表，设置后不再自动按端口/IP 生成 candidate。
     * @param cands candidate 列表（一般来自 HTTP 参数 cand_udp / cand_tcp）；默认实现忽略
     */
    virtual void setIceCandidate(std::vector<SdpAttrCandidate> cands) {}

    /**
     * @brief 设置客户端访问本服务所用的本机 IP（来自 HTTP Host 头），用于生成 candidate 与 c= 地址。
     * @param localIp 本机 IP，空串表示自动获取；默认实现忽略
     */
    virtual void setLocalIp(std::string localIp) {}

    /**
     * @brief 设置是否优先使用 TCP candidate（提高 TCP candidate 的 priority）。
     * @param flag true 表示优先 TCP；默认实现忽略
     */
    virtual void setPreferredTcp(bool flag) {}

    /**
     * @brief 设置 REMB 码率，非 0 时关闭 TWCC 并周期性发送 REMB 限制对端发送码率。
     * @param remb_bitrate 码率，单位 bps；默认实现忽略
     */
    virtual void setRembBitrate(size_t remb_bitrate) {}

    /**
     * @brief 收集到一个本端 candidate 时的回调（P2P / WebSocket 信令模式用于 trickle ICE）。
     * 参数依次为：transport 标识符、candidate 属性值文本（SdpAttrCandidate::toString() 的结果，
     * 形如 "foundation component transport priority address port typ type [raddr x rport y]"）、
     * 该 candidate 对应的 ICE ufrag、ICE pwd。
     */
    using onGatheringCandidateCB = std::function<void(const std::string& transport_identifier, const std::string& candidate, const std::string& ufrag, const std::string& pwd)>;

    /**
     * @brief 通过 STUN/TURN 服务器收集本端 candidate（host、srflx，TURN 服务器时还收集 relay）。
     * @param ice_server STUN/TURN 服务器信息
     * @param cb 每收集到一个 candidate 回调一次，可为空
     */
    virtual void gatheringCandidate(IceServerInfo::Ptr ice_server, onGatheringCandidateCB cb = nullptr) = 0;
};

/**
 * @brief 协商失败时的 WebRtcInterface 占位实现。
 *
 * 插件在鉴权失败、流不存在、重复推流、type 不支持等情况下，构造一个临时 WebRtcException 传给 onCreateWebRtc
 * 回调；信令层随后调用任意协商方法都会抛出构造时保存的 SockException，从而走统一的错误返回路径。
 * 对象通常为栈上临时量，只在回调期间有效；getIdentifier 返回空串。
 */
class WebRtcException : public WebRtcInterface {
public:
    /**
     * @brief 构造。
     * @param ex 协商失败原因，后续协商方法调用时原样抛出
     */
    WebRtcException(const toolkit::SockException &ex) : _ex(ex) {};

    std::string createOfferSdp() override {
        throw _ex;
    }

    std::string getAnswerSdp(const std::string &offer) override {
        throw _ex;
    }

    void setAnswerSdp(const std::string &answer) override {
        throw _ex;
    }

    void gatheringCandidate(IceServerInfo::Ptr ice_server, onGatheringCandidateCB cb = nullptr) override {
        throw _ex;
    }

    const std::string &getIdentifier() const override {
        static std::string s_null;
        return s_null;
    }

private:
    toolkit::SockException _ex; ///< 协商失败原因，由所有协商方法抛出
};

/**
 * @brief WebRTC 传输层基类：ICE → DTLS → SRTP 的分层收发骨架。
 *
 * 职责：
 *  - 持有 IceAgent（STUN 连通性检查、TURN 中继、candidate 收集与 pair 选择）、DtlsTransport（DTLS 握手、
 *    指纹校验、SRTP 密钥导出）、两个 SrtpSession（发送/接收方向），以及可选的 SctpAssociation（datachannel）。
 *  - 接收：inputSockData 按 RFC 7983 首字节规则分用——先交给 IceAgent 尝试按 STUN/TURN ChannelData 处理，
 *    其次首字节在 [20, 63] 视为 DTLS，再按 RFC 5761 用第二字节（PT）区分 RTP 与 RTCP，SRTP 解密后回调
 *    onRtp / onRtcp。
 *  - 发送：sendRtpPacket / sendRtcpPacket 拷贝到对象池缓冲，调用 onBeforeEncryptRtp/onBeforeEncryptRtcp 给子类
 *    修改包头（PT、SSRC、RTX 封装、头扩展 id），SRTP 加密后经 onSendSockData 交给 IceAgent 发送。
 *  - SDP：getAnswerSdp / createOfferSdp / setAnswerSdp 完成 offer/answer，并设置远端 DTLS 指纹。
 *
 * 生命周期：由子类的静态 create 方法（如 WebRtcPlayer::create）new 出并包装为 shared_ptr，自定义删除器中先调用
 * onDestory() 再 delete；create 中依次 setRole / setSignalingProtocols / onCreate()。WebRtcTransportImp 还会在
 * onCreate 中通过 _self 自持有并注册到 WebRtcTransportManager，onShutdown 时释放自持有。
 *
 * 线程模型：ICE/DTLS/SRTP/RTP/RTCP 收发、定时器等都在构造时绑定的 _poller 线程中执行，内部无锁；
 * SDP 协商方法由信令侧调用（如 HTTP API 回调线程）。getTransportInfo 会切到 _poller 线程异步取数据。
 *
 * 子类必须实现：onStartWebRTC、onCheckSdp、onSendSockData、onRtp、onRtcp、onBeforeEncryptRtp、
 * onBeforeEncryptRtcp、onRtcpBye。
 */
class WebRtcTransport : public WebRtcInterface, public RTC::DtlsTransport::Listener, public IceTransport::Listener, public std::enable_shared_from_this<WebRtcTransport>
#ifdef ENABLE_SCTP
    , public RTC::SctpAssociation::Listener
#endif
{
public:
    /**
     * @brief 本端在 SDP 协商中的角色，决定 ICE 角色/实现方式以及 DTLS 客户端/服务端的判定方式。
     */
    enum class Role {
        NONE = 0, ///< 未指定（仅用于 RoleStr 输出 "none"）
        CLIENT,   ///< 本端为 offer 发起方（如 WebRtcProxyPlayer / WebRtcProxyPusher 主动拉/推流）：ICE controlling + Full
        PEER,     ///< 本端为应答方（HTTP API、WHIP/WHEP、WebSocket 信令被叫）：ICE controlled；WHEP_WHIP 信令下使用 ICE-Lite
    };

    /**
     * @brief Role 转字符串。
     * @param role 角色
     * @return "client" / "peer" / "none"
     */
    static const char* RoleStr(Role role);

    /**
     * @brief 信令方式，影响 ICE 实现方式（Lite/Full）以及 answer 中是否直接携带本端 candidate。
     */
    enum class SignalingProtocols {
        Invalid   = -1, ///< 无效值
        WHEP_WHIP = 0,  ///< HTTP 一次性 offer/answer（含 /index/api/webrtc、WHIP、WHEP）：answer 中直接携带服务端 candidate
        /// WebSocket 信令（P2P 模式）：Full ICE，candidate 通过 trickle 交换，answer 中不直接返回服务端 candidate
        WEBSOCKET = 1,  //FOR P2P
    };

    /**
     * @brief SignalingProtocols 转字符串。
     * @param protocol 信令方式
     * @return "whep_whip" / "websocket" / "invalid"
     */
    static const char* SignalingProtocolsStr(SignalingProtocols protocol);

    using WeakPtr = std::weak_ptr<WebRtcTransport>; ///< 弱引用类型，供异步回调避免循环引用
    using Ptr = std::shared_ptr<WebRtcTransport>;   ///< 强引用类型

    /**
     * @brief 构造：生成 transport 标识符（同时作为本端 ICE ufrag）并初始化发送缓冲对象池。
     * @param poller 所属事件循环，后续所有收发与定时器都在该线程执行
     * @note 构造后还需 setRole / setSignalingProtocols，再调用 onCreate() 才能工作。
     */
    WebRtcTransport(const toolkit::EventPoller::Ptr &poller);

    /**
     * @brief 二段式初始化：创建 DtlsTransport 与 IceAgent。
     * @note 必须在 setRole / setSignalingProtocols 之后、对象已被 shared_ptr 托管后调用（子类实现会用到 shared_from_this）。
     */
    virtual void onCreate();

    /**
     * @brief 销毁前清理：释放 SCTP、DTLS、ICE 对象，打断它们持有的 Listener 裸指针回调。
     * @note 由子类 create 方法注册的 shared_ptr 删除器在 delete 前调用（函数名拼写沿用原代码）。
     */
    virtual void onDestory();

    /**
     * @brief 应答方协商：解析 offer、生成 answer，并设置远端 DTLS 指纹。
     * @param offer 远端 offer SDP
     * @return 本端 answer SDP
     * @warning 任一环节失败会先 onShutdown 再把异常继续抛给调用方。
     */
    std::string getAnswerSdp(const std::string &offer) override;

    /**
     * @brief 发起方协商：设置远端 answer 并设置远端 DTLS 指纹。
     * @param answer 远端 answer SDP
     * @warning 失败会先 onShutdown 再继续抛出异常。
     */
    void setAnswerSdp(const std::string &answer) override;

    /**
     * @brief 获取 answer SDP 对象。
     * @return PEER 角色为本端生成的 answer，CLIENT 角色为远端返回的 answer；协商完成前为空指针
     */
    const RtcSession::Ptr& answerSdp() const {
        return _answer_sdp;
    }

    /**
     * @brief 发起方协商：按 onRtcConfigure 的配置生成 offer。
     * @return 本端 offer SDP
     * @warning 失败会先 onShutdown 再继续抛出异常。
     */
    std::string createOfferSdp() override;

    /**
     * @brief 获取 transport 标识符。
     * @return 形如 base64(ip+udp_port+tcp_port) + "/" + 自增序号 的字符串，同时是本端 ICE ufrag
     */
    const std::string& getIdentifier() const override;

    /**
     * @brief 获取 WHIP/WHEP DELETE 接口的校验 token，首次调用时惰性生成 32 字节随机串，之后保持不变。
     * @return token 字符串
     */
    const std::string& deleteRandStr() const override;

    /**
     * @brief 网络入口：WebRtcSession 收到 UDP/TCP 数据后调用。
     * @param buf 数据（SRTP 解密在原缓冲区上进行，内容会被修改）
     * @param len 数据长度，单位字节
     * @param socket 收到数据的 socket
     * @param addr UDP 时为对端地址；为 nullptr（如 TCP）时使用 socket 自身的对端地址
     * @param addr_len addr 的长度（当前实现未使用）
     * @warning transport 已 shutdown 时直接抛出 shutdown 原因（SockException）。
     */
    void inputSockData(const char *buf, int len, const toolkit::SocketHelper::Ptr& socket, struct sockaddr *addr = nullptr, int addr_len = 0);

    /**
     * @brief 按 RFC 7983 多路分用处理一个数据包：STUN/TURN → DTLS → RTP → RTCP。
     * @param buf 数据（会被原地解密）
     * @param len 数据长度，单位字节
     * @param pair 数据来源的 ICE pair（socket + 对端地址），用于 ICE 处理与日志
     */
    void inputSockData(const char *buf, int len, const IceTransport::Pair::Ptr& pair = nullptr);

    /**
     * @brief 发送一个 RTP 包：拷贝 → onBeforeEncryptRtp 改写包头 → SRTP 加密 → onSendSockData。
     * @param buf 明文 RTP 包（不含 RTP over TCP 的 4 字节前缀）
     * @param len 包长，单位字节
     * @param flush 是否立即 flush socket 发送缓冲
     * @param ctx 透传给 onBeforeEncryptRtp 的上下文（WebRtcTransportImp 中为 pair<bool 是否 rtx, MediaTrack *>*）
     * @note DTLS 未完成（SRTP 发送会话未建立）时静默丢弃。
     */
    void sendRtpPacket(const char *buf, int len, bool flush, void *ctx = nullptr);

    /**
     * @brief 发送一个 RTCP 包：拷贝 → onBeforeEncryptRtcp → SRTCP 加密 → onSendSockData。
     * @param buf 明文 RTCP 包（可为复合包）
     * @param len 包长，单位字节
     * @param flush 是否立即 flush socket 发送缓冲
     * @param ctx 透传给 onBeforeEncryptRtcp 的上下文
     * @note DTLS 未完成时静默丢弃。
     */
    void sendRtcpPacket(const char *buf, int len, bool flush, void *ctx = nullptr);

    /**
     * @brief 通过 datachannel（SCTP over DTLS）发送一条消息。
     * @param streamId SCTP stream id（即 datachannel id）
     * @param ppid SCTP payload protocol identifier（RFC 8831 中 51 为 UTF-8 文本、53 为二进制等）
     * @param msg 消息内容
     * @param len 消息长度，单位字节
     * @note 未启用 ENABLE_SCTP 时只打印警告；SCTP association 尚未建立时直接丢弃。
     */
    void sendDatachannel(uint16_t streamId, uint32_t ppid, const char *msg, size_t len);

    /**
     * @brief 获取所属事件循环。
     * @return poller 引用
     */
    const toolkit::EventPoller::Ptr &getPoller() const { return _poller; }

    /**
     * @brief 替换所属事件循环。
     * @param poller 新的 poller
     * @note 只替换本对象保存的指针，已创建的 IceAgent、DtlsTransport、定时器不会随之迁移。
     */
    void setPoller(toolkit::EventPoller::Ptr poller) { _poller = std::move(poller); }

    /**
     * @brief 获取 ICE 当前选中 pair 所用的网络会话。
     * @return 选中 pair 的 socket 转换得到的 Session；尚未选出 pair 时返回 nullptr
     * @warning 需在 onCreate 之后、onDestory 之前调用（依赖 _ice_agent 非空）。
     */
    toolkit::Session::Ptr getSession() const;

    /**
     * @brief socket 断开时由 WebRtcSession 调用，从 ICE agent 中移除使用该 socket 的 pair。
     * @param socket 已断开的 socket
     */
    void removePair(const toolkit::SocketHelper *socket);

    /**
     * @brief 获取协商角色。
     * @return 当前角色，默认 PEER
     */
    Role getRole() const { return _role; }

    /**
     * @brief 设置协商角色。
     * @param role 角色
     * @note 须在 onCreate 之前设置，否则 ICE 角色已按旧值创建。
     */
    void setRole(Role role) { _role = role; }

    /**
     * @brief 获取信令方式。
     * @return 当前信令方式，默认 WHEP_WHIP
     */
    SignalingProtocols getSignalingProtocols() const { return _signaling_protocols; }

    /**
     * @brief 设置信令方式。
     * @param signaling_protocols 信令方式
     * @note 须在 onCreate 之前设置。
     */
    void setSignalingProtocols(SignalingProtocols signaling_protocols) { _signaling_protocols = signaling_protocols; }

    /**
     * @brief 获取数据接收超时时间（配置项 rtc.timeoutSec）。
     * @return 超时时间，单位秒；配置为 0 时打印警告并返回 5
     */
    float getTimeOutSec();

    /**
     * @brief 异步获取 transport 诊断信息（切换到 poller 线程采集）。
     * @param callback 结果回调，在 poller 线程执行；JSON 字段包括 transport_id、role、signaling_protocol、
     *        has_offer_sdp、has_answer_sdp、dtls_state、srtp_send_ready、srtp_recv_ready、ice_checklists；
     *        对象已销毁时只含 error 字段。callback 为空时直接返回。
     */
    void getTransportInfo(const std::function<void(Json::Value)> &callback) const;

    /**
     * @brief 获取接收速率（ICE agent 下所有 socket 之和）。
     * @return 速率，单位字节/秒；ICE agent 不存在时为 0
     */
    size_t getRecvSpeed() const { return _ice_agent ? _ice_agent->getRecvSpeed() : 0; }

    /**
     * @brief 获取累计接收字节数（ICE agent 下所有 socket 之和）。
     * @return 字节数；ICE agent 不存在时为 0
     */
    size_t getRecvTotalBytes() const { return _ice_agent ? _ice_agent->getRecvTotalBytes() : 0; }

    /**
     * @brief 获取发送速率（ICE agent 下所有 socket 之和）。
     * @return 速率，单位字节/秒；ICE agent 不存在时为 0
     */
    size_t getSendSpeed() const { return _ice_agent ? _ice_agent->getSendSpeed() : 0; }

    /**
     * @brief 获取累计发送字节数（ICE agent 下所有 socket 之和）。
     * @return 字节数；ICE agent 不存在时为 0
     */
    size_t getSendTotalBytes() const { return _ice_agent ? _ice_agent->getSendTotalBytes() : 0; }

    /**
     * @brief 设置 shutdown 回调，onShutdown 时以 shutdown 原因调用。
     * @param cb 回调；传空时替换为空操作的 lambda
     */
    void setOnShutdown(std::function<void(const toolkit::SockException &ex)> cb);

    /**
     * @brief 通过 STUN/TURN 服务器收集本端 candidate：对每个非回环网卡生成 host candidate，
     *        并收集 srflx；服务器为 TURN 时同时申请 relay candidate。
     * @param ice_server STUN/TURN 服务器信息
     * @param cb 每收集到一个 candidate 时回调（经 onIceTransportGatheringCandidate 转换为 SDP 文本）
     */
    void gatheringCandidate(IceServerInfo::Ptr ice_server, onGatheringCandidateCB cb = nullptr) override;

    /**
     * @brief 对远端通过信令 trickle 过来的一个 candidate 发起 ICE 连通性检查（WebRtcSignalingPeer 调用）。
     * @param candidate_attr 远端 candidate
     * @param ufrag 远端 ICE ufrag
     * @param pwd 远端 ICE pwd
     */
    void connectivityCheck(SdpAttrCandidate candidate_attr, const std::string &ufrag, const std::string &pwd);

    /**
     * @brief CLIENT 角色下，基于远端 answer 中各 m-line 携带的 candidate 发起连通性检查（WebRtcClient 调用）。
     *
     * 对每个远端 candidate：先以其地址为目标在本机每个非回环网卡上创建 socket 生成 host candidate
     * （不收集 srflx/relay），再对其发起连通性检查。
     * @warning 依赖 answerSdp() 非空，须在 setAnswerSdp 成功后调用。
     */
    void connectivityCheckForSFU();

    /**
     * @brief 设置 WebRTC 媒体通道就绪回调：DTLS 握手完成、SRTP 会话建立且 onStartWebRTC() 执行后调用。
     * @param on_start 回调，在 poller 线程执行
     */
    void setOnStartWebRTC(std::function<void()> on_start);

    /**
     * @brief 设置 REMB 码率。
     * @param remb_bitrate 码率，单位 bps；0 表示不发送 REMB 并启用 TWCC
     * @note 只影响之后的 onRtcConfigure（SDP 中是否启用 TWCC）和 onSortedRtp 中的 REMB 发送。
     */
    void setRembBitrate(size_t remb_bitrate) override;

protected:
    // DtlsTransport::Listener; dtls相关的回调

    /**
     * @brief DTLS 开始握手（仅打印日志）。
     * @param dtlsTransport 触发回调的 DTLS 对象
     */
    void OnDtlsTransportConnecting(const RTC::DtlsTransport *dtlsTransport) override;

    /**
     * @brief DTLS 握手完成且远端指纹校验通过：用导出的密钥材料（RFC 5764 DTLS-SRTP）创建收发两个 SRTP 会话，
     *        启用 SCTP 时建立 datachannel association，然后调用 onStartWebRTC() 和 setOnStartWebRTC 设置的回调。
     * @param dtlsTransport 触发回调的 DTLS 对象
     * @param srtpCryptoSuite 协商出的 SRTP 加密套件
     * @param srtpLocalKey 本端发送方向的 SRTP 主密钥 + salt
     * @param srtpLocalKeyLen srtpLocalKey 长度，单位字节
     * @param srtpRemoteKey 远端发送（本端接收）方向的 SRTP 主密钥 + salt
     * @param srtpRemoteKeyLen srtpRemoteKey 长度，单位字节
     * @param remoteCert 远端证书（当前实现未使用）
     */
    void OnDtlsTransportConnected(const RTC::DtlsTransport *dtlsTransport,
                                  RTC::SrtpSession::CryptoSuite srtpCryptoSuite,
                                  uint8_t *srtpLocalKey,
                                  size_t srtpLocalKeyLen,
                                  uint8_t *srtpRemoteKey,
                                  size_t srtpRemoteKeyLen,
                                  std::string &remoteCert) override;

    /**
     * @brief DTLS 握手失败（含指纹不匹配），以 Err_shutdown 关闭 transport。
     * @param dtlsTransport 触发回调的 DTLS 对象
     */
    void OnDtlsTransportFailed(const RTC::DtlsTransport *dtlsTransport) override;

    /**
     * @brief 收到对端 DTLS close_notify，以 Err_shutdown 关闭 transport。
     * @param dtlsTransport 触发回调的 DTLS 对象
     */
    void OnDtlsTransportClosed(const RTC::DtlsTransport *dtlsTransport) override;

    /**
     * @brief DTLS 需要向网络发送数据：按 DTLS record 头中的 length 逐条拆分，每条 record 单独经 ICE 发出。
     * @param dtlsTransport 触发回调的 DTLS 对象
     * @param data 一个或多个连续的 DTLS record
     * @param len 总长度，单位字节
     */
    void OnDtlsTransportSendData(const RTC::DtlsTransport *dtlsTransport, const uint8_t *data, size_t len) override;

    /**
     * @brief 收到 DTLS 应用数据（即 SCTP 包），启用 SCTP 时交给 SCTP association 处理，否则只打印十六进制日志。
     * @param dtlsTransport 触发回调的 DTLS 对象
     * @param data 解密后的应用数据
     * @param len 数据长度，单位字节
     */
    void OnDtlsTransportApplicationDataReceived(const RTC::DtlsTransport *dtlsTransport, const uint8_t *data, size_t len) override;

protected:
    // ice相关的回调; IceTransport::Listener.

    /**
     * @brief ICE 层解出的非 STUN 数据（如 TURN ChannelData / Data indication 中承载的数据），重新走 inputSockData 分用。
     * @param buffer 数据
     * @param pair 数据对应的 pair（relay 时含中继地址）
     */
    void onIceTransportRecvData(const toolkit::Buffer::Ptr& buffer, const IceTransport::Pair::Ptr& pair) override;

    /**
     * @brief ICE 收集到一个本端 candidate：转换为 SDP candidate 文本后通过 gatheringCandidate 设置的回调上报。
     * @param pair 该 candidate 使用的 pair
     * @param candidate 本端 candidate 信息
     */
    void onIceTransportGatheringCandidate(const IceTransport::Pair::Ptr& pair, const CandidateInfo& candidate) override;

    /**
     * @brief ICE 连通性检查完成：启动数据接收超时检测定时器，并按 SDP a=setup 角色启动 DTLS 握手。
     * @warning answer SDP 尚未就绪时直接 onShutdown。
     */
    void onIceTransportCompleted() override;

    /**
     * @brief ICE 断开（仅打印日志，关闭由超时机制负责）。
     */
    void onIceTransportDisconnected() override;

    /**
     * @brief ICE 选定 pair 后回调：关闭该 socket 的自动 flush 标志，由发送方按 flush 参数自行批量刷新。
     * @param pair 选中的 pair
     */
    void onIceTransportSelectedTuple(const IceTransport::Pair::Ptr& pair) override;

    // SctpAssociation::Listener
#ifdef ENABLE_SCTP
    /**
     * @brief SCTP 开始连接，广播 kBroadcastRtcSctpConnecting 事件。
     * @param sctpAssociation SCTP association
     */
    void OnSctpAssociationConnecting(RTC::SctpAssociation* sctpAssociation) override;

    /**
     * @brief SCTP 连接建立，广播 kBroadcastRtcSctpConnected 事件。
     * @param sctpAssociation SCTP association
     */
    void OnSctpAssociationConnected(RTC::SctpAssociation* sctpAssociation) override;

    /**
     * @brief SCTP 连接失败，广播 kBroadcastRtcSctpFailed 事件。
     * @param sctpAssociation SCTP association
     */
    void OnSctpAssociationFailed(RTC::SctpAssociation* sctpAssociation) override;

    /**
     * @brief SCTP 连接关闭，广播 kBroadcastRtcSctpClosed 事件。
     * @param sctpAssociation SCTP association
     */
    void OnSctpAssociationClosed(RTC::SctpAssociation* sctpAssociation) override;

    /**
     * @brief SCTP 需要发送数据：先广播 kBroadcastRtcSctpSend 事件，再作为 DTLS 应用数据加密发出。
     * @param sctpAssociation SCTP association
     * @param data SCTP 包
     * @param len 长度，单位字节
     */
    void OnSctpAssociationSendData(RTC::SctpAssociation* sctpAssociation, const uint8_t* data, size_t len) override;

    /**
     * @brief 收到一条 datachannel 消息：配置 rtc.datachannel_echo 开启时原样回显，并广播 kBroadcastRtcSctpReceived 事件。
     * @param sctpAssociation SCTP association
     * @param streamId SCTP stream id
     * @param ppid SCTP payload protocol identifier
     * @param msg 消息内容
     * @param len 消息长度，单位字节
     */
    void OnSctpAssociationMessageReceived(RTC::SctpAssociation *sctpAssociation, uint16_t streamId, uint32_t ppid,
                                          const uint8_t *msg, size_t len) override;
#endif

protected:
    /**
     * @brief 子类钩子：DTLS 完成、SRTP 会话就绪后调用，子类在此建立轨道映射、开始收发媒体。
     */
    virtual void onStartWebRTC() = 0;

    /**
     * @brief 子类钩子：生成 offer/answer 前配置 RtcConfigure。
     *        基类设置 ICE ufrag/pwd、方向 sendrecv、本端 DTLS 指纹（算法跟随 offer，否则 sha-256），
     *        并在 REMB 码率为 0 时启用 TWCC。
     * @param configure 待配置的 SDP 生成器
     * @warning 本端不支持 offer 指定的指纹算法时抛出 std::invalid_argument。
     */
    virtual void onRtcConfigure(RtcConfigure &configure) const;

    /**
     * @brief 子类钩子：SDP 加载后、checkValid 之前校验或改写 SDP。
     * @param type SDP 类型（offer / answer）
     * @param sdp 待校验的 SDP，可修改
     */
    virtual void onCheckSdp(SdpType type, RtcSession &sdp) = 0;

    /**
     * @brief 子类钩子：把已加密（或 DTLS）数据发送到网络。
     * @param buf 待发送数据
     * @param flush 是否立即 flush
     * @param pair 指定发送 pair；为空时使用 ICE 选中的 pair
     */
    virtual void onSendSockData(toolkit::Buffer::Ptr buf, bool flush = true, const IceTransport::Pair::Ptr& pair = nullptr) = 0;

    /**
     * @brief 子类钩子：收到一个已解密的 RTP 包。
     * @param buf RTP 包（可被原地修改）
     * @param len 包长，单位字节
     * @param stamp_ms 接收时间戳，单位毫秒（相对 transport 创建时刻，用于 TWCC 到达时间）
     */
    virtual void onRtp(const char *buf, size_t len, uint64_t stamp_ms) = 0;

    /**
     * @brief 子类钩子：收到一个已解密的 RTCP（复合）包。
     * @param buf RTCP 数据
     * @param len 长度，单位字节
     */
    virtual void onRtcp(const char *buf, size_t len) = 0;

    /**
     * @brief 关闭 transport：记录关闭原因（之后 inputSockData 会抛出它）、调用 shutdown 回调、关闭所有 ICE pair 的 socket。
     * @param ex 关闭原因
     * @note 可能被多次调用（超时定时器、DTLS 失败、API 删除等），实现需可重入。
     */
    virtual void onShutdown(const toolkit::SockException &ex);

    /**
     * @brief 子类钩子：RTP 加密前改写包头（PT、SSRC、RTX 封装、头扩展 id 等）。
     * @param buf RTP 包缓冲（已预留 SRTP trailer 与 RTX 的 2 字节空间）
     * @param len [in,out] 包长，RTX 封装时会增加 2 字节
     * @param ctx sendRtpPacket 透传的上下文
     */
    virtual void onBeforeEncryptRtp(const char *buf, int &len, void *ctx) = 0;

    /**
     * @brief 子类钩子：RTCP 加密前改写。
     * @param buf RTCP 包缓冲
     * @param len [in,out] 包长
     * @param ctx sendRtcpPacket 透传的上下文
     */
    virtual void onBeforeEncryptRtcp(const char *buf, int &len, void *ctx) = 0;

    /**
     * @brief 子类钩子：收到 RTCP BYE（对端停止发送某些 SSRC）。
     * @note BYE 在对端音频 track mute 时也会出现，不应作为关闭连接的依据。
     */
    virtual void onRtcpBye() = 0;

protected:
    /**
     * @brief 发送 REMB（draft-alvestrand-rmcat-remb，PSFB FMT=15），告知对端该 SSRC 的最大发送码率。
     * @param ssrc 被限制码率的媒体源 SSRC
     * @param bit_rate 码率，单位 bps
     */
    void sendRtcpRemb(uint32_t ssrc, size_t bit_rate);

    /**
     * @brief 发送 PLI（RFC 4585 §6.3.1，PSFB FMT=1），请求对端发送关键帧。
     * @param ssrc 需要关键帧的媒体源 SSRC
     */
    void sendRtcpPli(uint32_t ssrc);

private:
    /**
     * @brief 发送非 SRTP 的原始数据（目前用于 DTLS record）：拷贝到对象池缓冲后交给 onSendSockData。
     * @param buf 数据
     * @param len 长度，单位字节
     * @param pair 指定发送 pair，为空时用 ICE 选中的 pair
     */
    void sendSockData(const char *buf, size_t len, const IceTransport::Pair::Ptr& pair = nullptr);

    /**
     * @brief 把远端 SDP 中的 DTLS 指纹（a=fingerprint）设置给 DtlsTransport，握手时据此校验远端证书。
     * @param type 远端 SDP 的类型：offer 取 _offer_sdp，answer 取 _answer_sdp（只取第一个 m-line 的指纹）
     * @param remote 远端 SDP（当前实现未直接使用，而是按 type 取成员变量）
     */
    void setRemoteDtlsFingerprint(SdpType type, const RtcSession &remote);

protected:
    SignalingProtocols  _signaling_protocols = SignalingProtocols::WHEP_WHIP; ///< 信令方式，默认 WHEP_WHIP，须在 onCreate 前设置
    Role _role = Role::PEER;      ///< 协商角色，默认 PEER（应答方），须在 onCreate 前设置
    RtcSession::Ptr _offer_sdp;   ///< offer SDP：PEER 时为远端 offer，CLIENT 时为本端生成的 offer
    RtcSession::Ptr _answer_sdp;  ///< answer SDP：PEER 时为本端生成的 answer，CLIENT 时为远端 answer

    IceAgent::Ptr _ice_agent;     ///< ICE agent，onCreate 创建、onDestory 释放；ufrag 为 _identifier，pwd 为 24 字节随机串
    onGatheringCandidateCB _on_gathering_candidate = nullptr; ///< 本端 candidate 收集回调，由 gatheringCandidate 设置
    mutable int _remb_bitrate {-1}; ///< REMB 码率，单位 bps；-1 表示尚未初始化（首次使用时从 rtc.rembBitRate 读取），0 表示不发 REMB 并启用 TWCC

private:
    mutable std::string _delete_rand_str; ///< WHIP/WHEP DELETE 校验 token，deleteRandStr() 首次调用时惰性生成（32 字节）
    std::string _identifier;              ///< transport 唯一标识，同时为本端 ICE ufrag 和 WebRtcTransportManager 的 key
    toolkit::EventPoller::Ptr _poller;    ///< 所属事件循环，所有收发和定时器在此线程执行
    DtlsTransport::Ptr  _dtls_transport;  ///< DTLS 传输，onCreate 创建；ICE 完成后按角色 Run
    SrtpSession::Ptr _srtp_session_send;  ///< SRTP 发送会话（OUTBOUND），DTLS 完成后创建；为空时丢弃待发 RTP/RTCP
    SrtpSession::Ptr _srtp_session_recv;  ///< SRTP 接收会话（INBOUND），DTLS 完成后创建；为空时丢弃收到的 RTP/RTCP
    toolkit::Ticker _ticker;              ///< 自构造起计时，createdTime() 作为 RTP 接收时间戳（毫秒）
    // 循环池  [AUTO-TRANSLATED:b7059f37]
    // Cycle pool
    toolkit::ResourcePool<toolkit::BufferRaw> _packet_pool; ///< 发送缓冲对象池（容量 64），减少每包内存分配

    //超时功能实现
    toolkit::Ticker _recv_ticker;                    ///< 最近一次收到任意网络数据（含 STUN）的计时器
    std::shared_ptr<toolkit::Timer> _check_timer;    ///< ICE 完成后启动的接收超时检测定时器，周期为超时时间的一半
    std::function<void()> _on_start;                 ///< WebRTC 就绪回调，见 setOnStartWebRTC
    std::function<void(const toolkit::SockException &ex)> _on_shutdown; ///< shutdown 回调，见 setOnShutdown
    toolkit::SockException _ex;                      ///< shutdown 原因；非空（已关闭）时 inputSockData 直接抛出

#ifdef ENABLE_SCTP
    RTC::SctpAssociationImp::Ptr _sctp; ///< datachannel 的 SCTP association（OS/MIS 均为 128，最大消息 256KB），DTLS 完成后创建
#endif
};

/// 接收方向的单路 RTP 流处理器（jitter buffer 排序 + NACK 生成 + RR 统计），定义在 WebRtcTransport.cpp 中
class RtpChannel;

/**
 * @brief RTP 发送侧 seq/timestamp 源切换校正器（详细设计见紧随其后的说明）。
 *
 * 生命周期：作为 MediaTrack::switch_corrector 成员随发送轨道创建和销毁。
 * 线程模型：只在 WebRtcTransportImp::onSendRtp（非 RTX 包）与 clearSendRtpMap 中使用，均在 transport 的 poller 线程，无锁。
 * @note 切源续接的 timestamp 增量固定按 90kHz/30fps 计算（kDefaultFrameTicks = 3000），音频轨同样使用该值。
 */
/**
 * RTP 源流切换校正器（seq 与 timestamp 统一映射）
 *
 * 背景：在 SFU 转发场景中，同一输出 track（同一 MID）可能先后复用多个上游源流
 * （如 video_room 切换发言人、优先级 failover、推流端重连）。不同源流的 RTP
 * seq / timestamp 各自独立编号，直接转发会让接收端看到 seq/ts 大幅跳变，导致：
 *   - seq 跳变：jitter buffer / NACK 误判为大量丢包
 *   - timestamp 远大于上次：被当作“未来帧”，解码器阻塞，画面卡住
 *   - timestamp 远小于上次：被当作“过期帧”丢弃，画面丢失
 *
 * 与旧的“按 seq/ts 跳变幅度隐式推断切换”的实现相比，本对象改为：
 *   1. 源流切换由外部显式信号触发（onSourceSwitch，见 clearSendRtpMap），
 *      不再依赖跳变幅度猜测——避免“大丢包被误判为切源”“小跳变切源被漏判”。
 *   2. 每个源流内部维护一对“固定偏移量”（_seq_offset / _stamp_offset），
 *      输出 = 输入 + 偏移，从而完整保留源流内部 seq/ts 的相对变化（丢包/乱序/帧间隔）。
 *   3. 仅在源流切换时，依据“上一次输出值”重新计算偏移，使新流从上次输出位置平滑续接；
 *      未切换时偏移恒定不变，映射关系稳定。
 *
 * 注意：偏移的重算发生在“切换信号后的第一个包”到达时，因为只有此刻才同时具备
 * 两个操作数——上次输出值（_last_out_seq/_last_out_stamp）与新源流首包的原始值。
 */
class RtpSwitchCorrector {
public:
    // 默认时钟频率（RTP 标准：视频 90kHz、音频 48kHz）
    static constexpr uint32_t kDefaultClockRate = 90000;
    // 切源后新流首帧相对上次输出的 timestamp 增量（按 30fps 计算，90000 / 30 = 3000）
    static constexpr uint32_t kDefaultFrameTicks = kDefaultClockRate / 30;

    /**
     * 外部信号：源流已切换（如 clearSendRtpMap 解除 track 与旧源流的绑定）。
     * 标记后，下一个到达的包会用于重新计算固定偏移，使新流从上次输出值平滑续接。
     */
    void onSourceSwitch() { _switch_pending = true; }

    /**
     * 输入原始 seq / timestamp，按当前固定偏移映射为输出值。
     * 首次接入、或收到切换信号后的首包会重算偏移；其余包沿用同一固定偏移。
     * @param seq     原始 seq（主机字节序）
     * @param ts      原始 timestamp（主机字节序）
     * @param out_seq 映射后的 seq（主机字节序）
     * @param out_ts  映射后的 timestamp（主机字节序）
     */
    void input(uint16_t seq, uint32_t ts, uint16_t &out_seq, uint32_t &out_ts) {
        if (!_initialized) {
            // 首个源流：偏移为 0，输出完全跟随输入
            _initialized = true;
            _switch_pending = false;
            _seq_offset = 0;
            _stamp_offset = 0;
        } else if (_switch_pending) {
            // 切换后的首包：以“上次输出 + 1（seq）/ + 一帧间隔（ts）”为基准重算固定偏移，
            // 使新源流从上次输出位置平滑续接，接收端 jitter buffer 看到连续单调的 seq/ts。
            // 均用无符号模运算：seq 显式提升到 uint32 后相减再截回 uint16（即 mod 2^16），
            // 不依赖 int 宽度、不会发生有符号溢出；ts 全为 uint32（天然 mod 2^32）。
            _switch_pending = false;
            _seq_offset = (uint16_t)((uint32_t)_last_out_seq + 1 - (uint32_t)seq);
            _stamp_offset = _last_out_stamp + kDefaultFrameTicks - ts;
        }
        // 应用固定偏移：seq 在 uint16 模空间、ts 在 uint32 模空间做加法。
        // 同一源流内偏移恒定，故 out 的相对增量恒等于输入的相对增量，
        // 源流 seq 从 65535->0 的自然回环会被 1:1 保留，无需特判溢出/回绕。
        out_seq = (uint16_t)((uint32_t)seq + (uint32_t)_seq_offset);
        out_ts = ts + _stamp_offset;
        _last_out_seq = out_seq;
        _last_out_stamp = out_ts;
    }

    /// @return true：已调用过 input()；false：尚无任何包（下一个包偏移为 0）
    /**
     * 是否已经接收过至少一个包（即偏移基准是否已建立）
     */
    bool isInitialized() const { return _initialized; }

    /// @return true：onSourceSwitch() 之后尚未有包到达（且已初始化时，下一包会重算偏移）
    /**
     * 是否存在待处理的源切换信号（下一个包将据此重算偏移）
     */
    bool isSwitchPending() const { return _switch_pending; }

private:
    bool _initialized = false;    ///< 是否已处理过首包（偏移基准已建立）
    bool _switch_pending = false; ///< 是否收到源切换信号且尚未被下一个包消费
    // 当前源流的固定映射偏移：输出 = 输入 + 偏移
    uint16_t _seq_offset = 0;
    uint32_t _stamp_offset = 0;
    // 最近一次输出值，作为下次切源时重算偏移的基准
    uint16_t _last_out_seq = 0;
    uint32_t _last_out_stamp = 0;
};

/**
 * @brief 一条 m-line（非 application）对应的收发轨道状态。
 *
 * 生命周期：由 WebRtcTransportImp::onStartWebRTC 为 answer SDP 中每个音视频 m-line 创建一个，
 * 以 shared_ptr 同时登记在 _ssrc_to_track_send / _ssrc_to_track_recv / _send_rtp_map 以及
 * _mid_to_track_recv 的 Wrapped*Track 中，transport 销毁时随之释放。
 * plan_rtp / plan_rtx / media 均指向 _answer_sdp 内部对象，_answer_sdp 不再变化后才有效。
 * 线程模型：只在 transport 的 poller 线程访问，无锁。
 */
class MediaTrack {
public:
    using Ptr = std::shared_ptr<MediaTrack>; ///< 共享指针类型
    const RtcCodecPlan *plan_rtp;   ///< 该 m-line 的首选编码（answer 中 plan[0]），决定发送/接收的 PT 与采样率
    const RtcCodecPlan *plan_rtx;   ///< 与 plan_rtp 关联（apt）的 rtx 编码，不支持 RTX 时为 nullptr
    uint32_t offer_ssrc_rtp = 0;    ///< offer m-line 中声明的媒体 SSRC，用于接收方向的 SSRC→track 映射；0 表示未声明
    uint32_t offer_ssrc_rtx = 0;    ///< offer m-line 中声明的 rtx SSRC；0 表示未声明
    uint32_t answer_ssrc_rtp = 0;   ///< answer m-line 中的媒体 SSRC，用作本端发送 RTP 的 SSRC（PEER 角色由 onCheckAnswer 生成）
    uint32_t answer_ssrc_rtx = 0;   ///< answer m-line 中的 rtx SSRC；为 0 时 RTX 包沿用 answer_ssrc_rtp
    const RtcMedia *media;          ///< 对应的 answer m-line（含 mid、type、direction）
    //for send rtp
    uint16_t rtx_seq = 0;           ///< RTX 流独立的 seq 计数（RFC 4588 中 RTX 流有自己的 seq 空间），每发一个 RTX 包自增
    // seq/timestamp 源切换校正器：源流切换由外部信号触发，维护固定的输入->输出映射偏移
    RtpSwitchCorrector switch_corrector;
    NackList nack_list;             ///< 已发送 RTP 的缓存（存放校正后的包），收到 NACK 时从中取包做 RTX 重传
    RtcpContext::Ptr rtcp_context_send; ///< 发送统计（生成 SR、按 RR 计算 RTT、回复 XR DLRR）；仅当该 m-line 本端可发送时非空

    toolkit::Ticker pli_ticker;          ///< 上次发送 PLI 的计时，超过 2000ms 时再次发送 PLI（及 REMB）
    toolkit::Ticker rtcp_sr_send_ticker; ///< 上次发送 SR 的计时，超过 5000ms 时随发包补发 SR
    toolkit::Ticker rtcp_rr_send_ticker; ///< 上次发送 RR 的计时，超过 5000ms 时随收包补发 RR

    // 绑定的rtp流id，一般为ssrc
    std::string rtp_id;  ///< 为空表示尚未绑定源流；clearSendRtpMap 时清空并触发源切换信号
    // 发送rtp流的ext映射关系
    std::shared_ptr<RtpExtContext> origin_rtp_ext_ctx; ///< 源流 SDP 的扩展 id 映射，发送前据此把头扩展 id 改写为本 answer 的 id；为空时不改写

    //for recv rtp
    std::unordered_map<std::string/*rid*/, std::shared_ptr<RtpChannel> > rtp_channel;  ///< rid → 接收流处理器；非 simulcast 时 rid 为空串，首个包到达时惰性创建
    std::unordered_map<uint32_t/*ssrc*/, std::shared_ptr<RtpChannel> > rtp_channel_ssrc; ///< 创建 RtpChannel 时首包的 SSRC → 接收流处理器，用于 SR 查找与 RR 生成

    /**
     * @brief 按 SSRC 查找接收流处理器。
     * @param ssrc 媒体 SSRC
     * @return 对应的 RtpChannel，不存在时返回 nullptr
     */
    std::shared_ptr<RtpChannel> getRtpChannel(uint32_t ssrc) const;
};

class WebRtcTransportImp;

/**
 * @brief 接收方向按 (mid, pt) 分发的包处理器基类。
 *
 * WebRtcTransportImp::onStartWebRTC 为每个可接收的 m-line 按 PT 创建：媒体 PT → WrappedRtpTrack，
 * rtx PT → WrappedRtxTrack，音频 red PT → WrappedRedTrack；以 unique_ptr 保存在 _mid_to_track_recv 中，
 * 生命周期与 transport 相同。只在 poller 线程使用。
 */
struct WrappedMediaTrack {
    MediaTrack::Ptr track; ///< 所属轨道

    /**
     * @brief 构造。
     * @param ptr 所属轨道
     */
    explicit WrappedMediaTrack(MediaTrack::Ptr ptr): track(std::move(ptr)) {}
    virtual ~WrappedMediaTrack() {}

    /**
     * @brief 输入一个已解密、已完成 mid/pt 路由的 RTP 包。
     * @param buf RTP 包缓冲（实现可能原地改写）
     * @param len 包长，单位字节
     * @param stamp_ms 接收时间戳，单位毫秒（当前各实现未使用）
     * @param rtp 指向 buf 的 RTP 头
     * @param rid 该包所属的 rid（来自 rid 头扩展或预先建立的 ssrc→rid 映射，非 simulcast 时一般为空串）
     */
    virtual void inputRtp(const char *buf, size_t len, uint64_t stamp_ms, RtpHeader *rtp, const std::string &rid) = 0;
};

class WebRtcTransportImp;

/**
 * @brief RTX 重传包处理器（RFC 4588 §4）：剥离 payload 前 2 字节 OSN，还原出原始 RTP 后交给对应 rid 的 RtpChannel。
 * @note 对应 rid 的 RtpChannel 尚未由媒体包创建时，RTX 包直接丢弃。
 */
struct WrappedRtxTrack : public WrappedMediaTrack {
    /**
     * @brief 构造。
     * @param ptr 所属轨道
     * @param t 所属 transport（引用，生命周期不短于本对象）
     */
    explicit WrappedRtxTrack(MediaTrack::Ptr ptr, WebRtcTransportImp &t)
        : WrappedMediaTrack(std::move(ptr))
        , _transport(t) { }
    WebRtcTransportImp &_transport; ///< 所属 transport
    bool waring = true;             ///< 是否还未打印过"未知 rtx"警告（只打印一次，变量名拼写沿用原代码）
    void inputRtp(const char *buf, size_t len, uint64_t stamp_ms, RtpHeader *rtp, const std::string &rid) override;
};

/**
 * @brief RED 冗余音频包处理器（RFC 2198）：解析块头，把冗余块与主块分别重新封装成独立 RTP 包送入 RtpChannel。
 * @note 只为带有 red 编码的音频 m-line 创建；RtpChannel 不存在时会以本包 SSRC 创建。
 */
// RFC 2198 RED (Redundant Audio Data) 包处理
struct WrappedRedTrack: public WrappedMediaTrack {
    /**
     * @brief 构造。
     * @param ptr 所属轨道
     * @param t 所属 transport（引用，生命周期不短于本对象）
     */
    explicit WrappedRedTrack(MediaTrack::Ptr ptr, WebRtcTransportImp &t)
        : WrappedMediaTrack(std::move(ptr))
        , _transport(t) {}
    WebRtcTransportImp &_transport; ///< 所属 transport，用于创建 RtpChannel
    void inputRtp(const char *buf, size_t len, uint64_t stamp_ms, RtpHeader *rtp, const std::string &rid) override;
};

/**
 * @brief 普通媒体 RTP 包处理器：按 rid 惰性创建 RtpChannel，然后送入其 jitter buffer 排序。
 */
struct WrappedRtpTrack : public WrappedMediaTrack {
    /**
     * @brief 构造。
     * @param ptr 所属轨道
     * @param t 所属 transport（引用，生命周期不短于本对象）
     */
    explicit WrappedRtpTrack(MediaTrack::Ptr ptr, WebRtcTransportImp& t)
        : WrappedMediaTrack(std::move(ptr))
        , _transport(t) {}
    WebRtcTransportImp& _transport; ///< 所属 transport，用于创建 RtpChannel
    void inputRtp(const char *buf, size_t len, uint64_t stamp_ms, RtpHeader *rtp, const std::string &rid) override;
};

/**
 * @brief WebRtcTransport 的 RTP/RTCP 业务实现，WebRtcPlayer / WebRtcPusher / WebRtcTalk / WebRtcEchoTest 等的直接基类。
 *
 * 主要职责：
 *  - SDP：answer 中改写 c=/端口为对外 IP 与 rtc.port/tcpPort，为可发送的 m-line 生成本端 SSRC，
 *    在 WHEP_WHIP 信令下按 externIP / Host IP 生成 host candidate（UDP / TCP passive）。
 *  - 接收：解析 RTP 头扩展（mid、rid、transport-cc），按 MID → SSRC → PT 的优先级定位轨道，
 *    分发给 WrappedRtpTrack / WrappedRtxTrack / WrappedRedTrack，经 RtpChannel 排序与 NACK 后回调 onRecvRtp；
 *    周期发送 RR、PLI、REMB，按需发送 TWCC 反馈。
 *  - RTCP：处理 SR（NTP 同步）、RR（RTT）、BYE、RTPFB NACK（从 nack_list 重传）、XR RRTR（回复 DLRR）。
 *  - 发送：onSendRtp 把上游 RTP 绑定到输出轨道、做 seq/ts 源切换校正、缓存用于重传，并在加密前改写 PT/SSRC/头扩展，
 *    重传时按 RFC 4588 封装为 RTX。
 *
 * 生命周期：构造函数为 protected，只能通过子类 create 创建；onCreate 中以 _self 自持有并注册到
 * WebRtcTransportManager，onShutdown 中释放自持有，onDestory 中注销。超时检测定时器在 _alive_ticker 超过
 * rtc.timeoutSec 时触发 onShutdown。
 * 线程模型：除 safeShutdown（可跨线程）外，所有方法都应在 poller 线程调用。
 */
class WebRtcTransportImp : public WebRtcTransport {
public:
    using Ptr = std::shared_ptr<WebRtcTransportImp>; ///< 共享指针类型

    /**
     * @brief 析构（仅打印日志，资源已在 onDestory 中释放）。
     */
    ~WebRtcTransportImp() override;

    /**
     * @brief 获取累计流量：接收的 RTP/RTCP（解密后长度）加上发送的 RTP（不含 SRTP 开销），不含发送的 RTCP。
     * @return 字节数
     */
    uint64_t getBytesUsage() const;

    /**
     * @brief 获取连接存活时长。
     * @return 自对象创建以来的时长，单位秒
     */
    uint64_t getDuration() const;

    /**
     * @brief answer SDP 中是否存在本端可发送的 m-line。
     * @return true 表示至少一个 m-line 可发送
     * @warning 依赖 _answer_sdp 非空，须在协商完成后调用。
     */
    bool canSendRtp() const;

    /**
     * @brief answer SDP 中是否存在本端可接收的 m-line。
     * @return true 表示至少一个 m-line 可接收
     * @warning 依赖 _answer_sdp 非空，须在协商完成后调用。
     */
    bool canRecvRtp() const;

    /**
     * @brief 判断某个 answer m-line 本端是否可发送：PEER 角色下 answer 为 sendonly，CLIENT 角色下 answer 为 recvonly，或 sendrecv。
     * @param media answer 中的 m-line
     * @return true 表示可发送
     */
    bool canSendRtp(const RtcMedia& media) const;

    /**
     * @brief 判断某个 answer m-line 本端是否可接收：PEER 角色下 answer 为 recvonly，CLIENT 角色下 answer 为 sendonly，或 sendrecv。
     * @param media answer 中的 m-line
     * @return true 表示可接收
     */
    bool canRecvRtp(const RtcMedia& media) const;

    /**
     * @brief 发送一个 RTP 包（含首次绑定输出轨道、源切换校正、SR 统计、NACK 缓存、定期 SR）。
     * @param rtp 待发送的 RTP 包（RtpPacket 内部带 4 字节 RTP over TCP 前缀）；需要校正 seq/ts 时会克隆，不修改原包
     * @param flush 是否立即 flush socket
     * @param rtx 是否为 NACK 触发的重传包：重传包不做校正、不计入统计和缓存，加密前封装为 RTX
     * @param track 指定输出轨道；为空时按源流 id 在 _send_rtp_map 中查找，找不到则绑定第一个同媒体类型且未绑定的发送轨道
     * @param ext_ctx 源流的头扩展映射，首次绑定时拷贝到 track->origin_rtp_ext_ctx，可为空
     * @param rtp_id 源流 id（_send_rtp_map 的 key 与 track->rtp_id）；为空时 key 取 SSRC 的 4 字节原始内存，rtp_id 取十进制 SSRC
     * @param bind_mid 非空时只允许绑定到 mid 相同的发送轨道
     * @note 找不到可用轨道（对端不支持该媒体类型）或轨道不可发送时直接丢弃。
     */
    void onSendRtp(const RtpPacket::Ptr &rtp, bool flush, bool rtx = false, MediaTrack *track = nullptr, const RtpExtContext *ext_ctx = nullptr, const std::string *rtp_id = nullptr, const std::string *bind_mid = nullptr);

    /**
     * @brief 解除所有发送轨道与上游源流的绑定：清空 _send_rtp_map 与各轨道 rtp_id、origin_rtp_ext_ctx，
     *        并对已绑定过的轨道发出源切换信号，使下一个源流的 seq/ts 从上次输出值续接。
     */
    void clearSendRtpMap();

    /**
     * @brief 为轨道的某个 rid 创建接收流处理器 RtpChannel，并登记到 rtp_channel[rid] 与 rtp_channel_ssrc[ssrc]。
     * @param rid rid（非 simulcast 时为空串）
     * @param ssrc 触发创建的首个媒体包的 SSRC
     * @param track 所属轨道
     * @note 排序完成回调 onSortedRtp，NACK 回调 onSendNack；回调中以 weak_ptr 引用 track 和本对象，避免循环引用。
     */
    void createRtpChannel(const std::string &rid, uint32_t ssrc, const MediaTrack::Ptr &track);

    /**
     * @brief 线程安全地关闭 transport：投递到 poller 线程异步执行 onShutdown（对象已销毁则忽略）。
     * @param ex 关闭原因
     */
    void safeShutdown(const toolkit::SockException &ex);

    /**
     * @brief 设置是否优先 TCP candidate（影响 onRtcConfigure 生成的 candidate priority）。
     * @param flag true 表示 TCP 优先
     */
    void setPreferredTcp(bool flag) override;

    /**
     * @brief 设置 HTTP 访问时的本机 IP，未配置 externIP 时用作 candidate 与 c= 地址。
     * @param local_ip 本机 IP，空串表示自动获取
     */
    void setLocalIp(std::string local_ip) override;

    /**
     * @brief 指定 answer 中的 candidate 列表，非空时 onRtcConfigure 只使用这些 candidate。
     * @param cands candidate 列表
     */
    void setIceCandidate(std::vector<SdpAttrCandidate> cands) override;

    /**
     * @brief 设置上游源流的 SDP，解析其 extmap 作为所有发送轨道的 origin_rtp_ext_ctx，用于发送前改写头扩展 id。
     * @param origin_sdp 源流 SDP（如 WebRtcPlayer 中 RTSP 源的 SDP）
     * @note 只作用于调用时已登记的发送轨道，须在 onStartWebRTC 之后调用；SDP 解析失败会抛出异常。
     */
    void setOriginRtpSdp(const std::string &origin_sdp);

    /**
     * @brief 获取本连接（answer SDP）的 RTP 头扩展上下文。
     * @return 头扩展上下文引用
     */
    const RtpExtContext &getExtContext() const;

    /// @note 实际只遍历 _send_rtp_map，即已绑定上游源流的发送轨道；未绑定的发送轨道不会出现在结果中。
    /**
     * 获取所有发送轨道的信息，包括 mid、rtp_id 以及 rtcp 发送统计
     * Get info of all send tracks, including mid, rtp_id and rtcp send statistics
     * @return Json::Value JSON数组
     */
    Json::Value getSendTrackInfoList() const;

protected:

    // // ice相关的回调 ///  [AUTO-TRANSLATED:30abf693]
    // // ice related callbacks ///

    /**
     * @brief 构造（protected，只能由子类的 create 方法调用）。
     * @param poller 所属事件循环
     */
    WebRtcTransportImp(const toolkit::EventPoller::Ptr &poller);

    /**
     * @brief 收到 DTLS 应用数据：先交给基类（SCTP），若本连接只有 datachannel 则同时刷新存活计时，避免纯 datachannel 连接超时。
     * @param dtlsTransport 触发回调的 DTLS 对象
     * @param data 应用数据
     * @param len 长度，单位字节
     */
    void OnDtlsTransportApplicationDataReceived(const RTC::DtlsTransport *dtlsTransport, const uint8_t *data, size_t len) override;

    /**
     * @brief DTLS 完成后建立收发路由表：发送侧 answer SSRC → 轨道；接收侧 mid+pt → Wrapped*Track、
     *        offer SSRC（含 rtx 与 simulcast SSRC）→ 轨道，并登记 simulcast 的 ssrc→rid 映射与 extmap。
     * @warning answer 中某个 m-line 在 offer 中按 mid 找不到时抛出异常（CHECK）。
     */
    void onStartWebRTC() override;

    /**
     * @brief 通过 IceAgent 发送数据（pair 为空时使用当前选中 pair）。
     * @param buf 待发送数据
     * @param flush 是否立即 flush
     * @param pair 指定 pair，可为空
     */
    void onSendSockData(toolkit::Buffer::Ptr buf, bool flush = true, const IceTransport::Pair::Ptr& pair = nullptr) override;

    /**
     * @brief SDP 校验钩子：answer 交给 onCheckAnswer 改写地址与 SSRC，offer 不处理。
     * @param type SDP 类型
     * @param sdp 待校验 SDP
     */
    void onCheckSdp(SdpType type, RtcSession &sdp) override;

    /**
     * @brief 在基类配置之上添加本端 candidate：优先使用 setIceCandidate 指定的列表；否则仅在 WHEP_WHIP 信令下
     *        按 externIP（为空时用 Host IP / 本机 IP）和 rtc.port / rtc.tcpPort 生成 UDP 与 TCP passive host candidate。
     * @param configure 待配置的 SDP 生成器
     */
    void onRtcConfigure(RtcConfigure &configure) const override;

    /**
     * @brief 收到解密后的 RTP：统计、TWCC 记录、定位 mid/轨道、交给 Wrapped*Track 处理，并每 5 秒发送一次 RR。
     * @param buf RTP 包（可能被原地改写：清除 mid 扩展、RTX 还原）
     * @param len 包长，单位字节
     * @param stamp_ms 接收时间戳，单位毫秒
     */
    void onRtp(const char *buf, size_t len, uint64_t stamp_ms) override;

    /**
     * @brief 收到解密后的 RTCP 复合包：逐个处理 SR / RR / BYE / RTPFB NACK / XR RRTR，其余类型（含 PSFB）忽略。
     * @param buf RTCP 数据
     * @param len 长度，单位字节
     */
    void onRtcp(const char *buf, size_t len) override;

    /**
     * @brief RTP 加密前改写：按源流→本端映射改写头扩展 id，普通包改为本端 PT/SSRC，重传包封装为 RTX
     *        （RTX PT/SSRC、独立 seq，payload 前插入 2 字节 OSN）。
     * @param buf RTP 包缓冲（已预留 2 字节）
     * @param len [in,out] 包长，RTX 封装后加 2
     * @param ctx 实际类型为 pair<bool 是否 rtx, MediaTrack *>*
     */
    void onBeforeEncryptRtp(const char *buf, int &len, void *ctx) override;

    /**
     * @brief RTCP 加密前改写钩子，本类不做处理。
     * @param buf RTCP 包缓冲
     * @param len [in,out] 包长
     * @param ctx 上下文
     */
    void onBeforeEncryptRtcp(const char *buf, int &len, void *ctx) override {};

    /**
     * @brief 二段式初始化：创建 ICE/DTLS，自持有并注册到 WebRtcTransportManager，启动超时检测定时器，设置 TWCC 发送回调。
     */
    void onCreate() override;

    /**
     * @brief 销毁前清理：释放 ICE/DTLS/SCTP，并从 WebRtcTransportManager 注销。
     */
    void onDestory() override;

    /**
     * @brief 关闭：执行基类关闭逻辑后释放自持有引用，使对象可被析构。
     * @param ex 关闭原因
     */
    void onShutdown(const toolkit::SockException &ex) override;

    /**
     * @brief 子类钩子：收到一个经 jitter buffer 排序后的 RTP 包（推流时交给媒体源，回声测试时回发等）。
     * @param track 所属轨道
     * @param rid simulcast rid，非 simulcast 时一般为空串
     * @param rtp 排序后的 RTP 包
     */
    virtual void onRecvRtp(MediaTrack &track, const std::string &rid, RtpPacket::Ptr rtp) {}

    /**
     * @brief 刷新存活计时器，供子类在其他数据活动（如回声测试收到 RTCP）时防止超时。
     */
    void updateTicker();

    /**
     * @brief 获取某媒体类型的接收丢包率：取第一个匹配类型的 RtpChannel，计算自上次调用以来的区间丢包率。
     * @param type 媒体类型
     * @return 丢包百分比（0~100，整数除法后转为 float）；无对应接收流或区间内无期望包时返回 -1
     */
    float getLossRate(TrackType type);

    /**
     * @brief 收到 RTCP BYE 的钩子，本类不做处理（BYE 不作为关闭依据）。
     */
    void onRtcpBye() override;

private:
    /**
     * @brief RtpChannel 排序后的回调：视频轨每 2 秒向各接收 SSRC 发送 PLI（REMB 码率非 0 且对端支持 goog-remb 时同时发 REMB），
     *        然后交给 onRecvRtp。
     * @param track 所属轨道
     * @param rid rid
     * @param rtp 排序后的 RTP 包
     */
    void onSortedRtp(MediaTrack &track, const std::string &rid, RtpPacket::Ptr rtp);

    /**
     * @brief 发送 Generic NACK（RFC 4585 §6.2.1，RTPFB FMT=1）。
     * @param track 所属轨道（sender SSRC 取 answer_ssrc_rtp）
     * @param nack NACK FCI（PID + BLP）
     * @param ssrc 丢包的媒体源 SSRC
     */
    void onSendNack(MediaTrack &track, const FCI_NACK &nack, uint32_t ssrc);

    /**
     * @brief 发送 transport-wide CC 反馈（RTPFB FMT=15），由 TwccContext 回调触发。
     * @param ssrc 媒体源 SSRC
     * @param twcc_fci 已编码的 TWCC FCI
     */
    void onSendTwcc(uint32_t ssrc, const std::string &twcc_fci);

    /**
     * @brief 自持有（_self）并以标识符注册到 WebRtcTransportManager。
     */
    void registerSelf();

    /**
     * @brief 释放自持有并从 WebRtcTransportManager 注销。
     */
    void unregisterSelf();

    /**
     * @brief 仅释放自持有引用（_self 置空）。
     */
    void unrefSelf();

    /**
     * @brief 改写 answer SDP：c=/rtcp 地址改为对外 IP、端口改为 rtc.port（为 0 时用 rtc.tcpPort），
     *        并为本端可发送且尚无 SSRC 的 m-line 生成发送 SSRC（及 rtx SSRC）、cname、msid。
     * @param sdp answer SDP
     */
    void onCheckAnswer(RtcSession &sdp);

private:
    bool _preferred_tcp = false; ///< 是否优先 TCP candidate（TCP priority 高于 UDP）
    // 用掉的总流量  [AUTO-TRANSLATED:713b61c9]
    // Total traffic used
    uint64_t _bytes_usage = 0;   ///< 单位字节，统计口径见 getBytesUsage
    // 保持自我强引用  [AUTO-TRANSLATED:c2dc228f]
    // Keep self strong reference
    Ptr _self;                   ///< onCreate 时设置，onShutdown / onDestory 时置空；保证信令回调返回后对象仍存活
    // 检测超时的定时器  [AUTO-TRANSLATED:a58e1388]
    // Timeout detection timer
    toolkit::Timer::Ptr _timer;  ///< 周期为 rtc.timeoutSec 的一半，_alive_ticker 超时后调用 onShutdown
    // 刷新计时器  [AUTO-TRANSLATED:61eb11e5]
    // Refresh timer
    toolkit::Ticker _alive_ticker; ///< 收到 RTP、SR、RR、纯 datachannel 数据或 updateTicker 时重置；其创建时间也用于 getDuration
    // twcc rtcp发送上下文对象  [AUTO-TRANSLATED:aef6476a]
    // twcc rtcp send context object
    TwccContext _twcc_ctx;
    // 根据rtcp的ssrc获取相关信息，收发rtp和rtx的ssrc都会记录  [AUTO-TRANSLATED:6c57cd48]
    // Get relevant information based on the ssrc of the rtcp, the ssrc of sending and receiving rtp and rtx will be recorded
    std::unordered_map<uint32_t/*ssrc*/, MediaTrack::Ptr> _ssrc_to_track_recv; ///< 对端发送的 SSRC（媒体/rtx/simulcast，及运行时新发现的 SSRC）→ 轨道
    std::unordered_map<uint32_t/*ssrc*/, MediaTrack::Ptr> _ssrc_to_track_send; ///< 本端发送的 SSRC（answer 中的媒体/rtx SSRC）→ 轨道
    // 根据接收rtp的rid和pt获取相关信息
    std::unordered_map<std::string/*mid*/, std::unordered_map<uint8_t/*pt*/, std::unique_ptr<WrappedMediaTrack>>> _mid_to_track_recv; ///< 接收路由表：mid → (pt → 包处理器)
    // 发送rtp时，如果未指定Track信息，那么随机分配一个未使用的track
    std::unordered_map<std::string/*ssrc*/, MediaTrack::Ptr > _send_rtp_map; ///< 源流 id（rtp_id，或 SSRC 的 4 字节原始内存）→ 已绑定的发送轨道

    std::vector<SdpAttrCandidate> _cands; ///< setIceCandidate 指定的 candidate，非空时 answer 只携带这些 candidate
    // http访问时的host ip  [AUTO-TRANSLATED:e8fe6957]
    // Host ip for http access
    std::string _local_ip;

    RtpExtContext _rtp_ext_ctx; ///< 本连接（answer SDP）的头扩展映射：解析接收包的扩展、维护 ssrc→rid、作为发送改写的目标 id
};

/**
 * @brief 全局 transport 注册表（单例）：transport 标识符（本端 ICE ufrag）→ WebRtcTransportImp 弱引用。
 *
 * 用途：WebRtcSession 收到首个 STUN Binding Request 时按 USERNAME 中本端 ufrag 部分查找 transport 并切换到其 poller；
 * /index/api/delete_webrtc 与 WebSocket 信令按 id 查找 transport。
 * 只有 WebRtcTransportImp（友元）能增删条目：onCreate 时注册，onDestory 时注销。
 * 线程模型：所有方法由 _mtx 保护，可跨线程调用；保存弱引用，不影响 transport 生命周期。
 */
class WebRtcTransportManager {
public:
    friend class WebRtcTransportImp;

    /**
     * @brief 获取单例。
     * @return 单例引用
     */
    static WebRtcTransportManager &Instance();

    /**
     * @brief 按标识符查找 transport。
     * @param key transport 标识符（本端 ICE ufrag）
     * @return 找到且仍存活时返回强引用，否则（含 key 为空）返回 nullptr
     */
    WebRtcTransportImp::Ptr getItem(const std::string &key);

private:
    WebRtcTransportManager() = default;

    /**
     * @brief 注册 transport（同 key 覆盖）。
     * @param key transport 标识符
     * @param ptr transport 强引用（内部转存为弱引用）
     */
    void addItem(const std::string &key, const WebRtcTransportImp::Ptr &ptr);

    /**
     * @brief 注销 transport。
     * @param key transport 标识符
     */
    void removeItem(const std::string &key);

private:
    mutable std::mutex _mtx; ///< 保护 _map
    std::unordered_map<std::string, std::weak_ptr<WebRtcTransportImp> > _map; ///< 标识符 → transport 弱引用
};

/**
 * @brief 信令参数的抽象访问接口，由信令层实现（如 WebApi.h 中基于 HTTP 参数的 WebRtcArgsImp）。
 *
 * 插件与 setWebRtcArgs 通过 operator[] 读取参数，常用 key："url"（媒体 URL，含 vhost/app/stream 与参数）、
 * "Host"（HTTP Host 头）、"preferred_tcp"、"remb_bitrate"、"cand_udp"、"cand_tcp"（形如 ip:port）。
 * 继承 enable_shared_from_this：negotiateSdp 在设置了 Listener 时需要延长参数对象生命周期，因此实例必须由 shared_ptr 管理。
 */
class WebRtcArgs : public std::enable_shared_from_this<WebRtcArgs> {
public:
    virtual ~WebRtcArgs() = default;

    /**
     * @brief 读取一个参数。
     * @param key 参数名
     * @return 参数值（variant 可按需转换为数值/布尔），不存在时一般为空串
     */
    virtual toolkit::variant operator[](const std::string &key) const = 0;
};

/**
 * @brief 协商对象创建完成回调：参数为新建的 transport，或失败时的 WebRtcException。
 * 回调内一般 const_cast 后调用 getAnswerSdp 完成应答。
 */
using onCreateWebRtc = std::function<void(const WebRtcInterface &rtc)>;

/**
 * @brief WebRTC 插件管理器（单例）：按信令 type 创建对应的 transport 子类。
 *
 * 内置插件在首次 negotiateSdp 时懒加载注册：push（WebRtcPusher）、play（WebRtcPlayer）、talk（WebRtcTalk），
 * 以及仅 Debug 构建可用的 echo（WebRtcEchoTest）；同时注册一个 Listener，在对象创建后应用 WebRtcArgs 中的
 * Host / preferred_tcp / remb_bitrate / cand_udp / cand_tcp 参数。
 * 线程模型：注册表与 Listener 由 _mtx_creator 保护，可在任意信令线程调用。
 */
class WebRtcPluginManager {
public:
    /**
     * @brief 插件函数：完成鉴权、查找/创建媒体源等工作后，通过 cb 交出新建的 transport（失败时交出 WebRtcException）。
     * 参数依次为：信令会话、type、信令参数、创建完成回调。
     */
    using Plugin = std::function<void(toolkit::SocketHelper& sender, const std::string &type, const WebRtcArgs &args, const onCreateWebRtc &cb)>;

    /**
     * @brief 创建监听函数：任一插件成功或失败交出对象后、调用方回调之前被调用（内置实现用于设置 transport 参数）。
     * 参数依次为：信令会话、type、信令参数、新建对象。
     */
    using Listener = std::function<void(toolkit::SocketHelper& sender, const std::string &type, const WebRtcArgs &args, const WebRtcInterface &rtc)>;

    /**
     * @brief 获取单例。
     * @return 单例引用
     */
    static WebRtcPluginManager &Instance();

    /**
     * @brief 注册（或覆盖）一个插件。
     * @param type 信令 type，如 "push" / "play" / "talk" / "echo"
     * @param cb 插件函数
     */
    void registerPlugin(const std::string &type, Plugin cb);

    /**
     * @brief 设置（覆盖）创建监听函数。
     * @param cb 监听函数
     */
    void setListener(Listener cb);

    /**
     * @brief 按 type 选择插件创建 transport，并在回调中交给调用方完成 SDP 协商。
     * @param sender 信令会话（HTTP / WebSocket session），须由 shared_ptr 管理
     * @param type 信令 type
     * @param args 信令参数，须由 shared_ptr 管理
     * @param cb 创建完成回调；type 不支持时直接以 WebRtcException 调用（此时不经过 Listener）
     * @note 插件可能同步或异步（鉴权 / 查找媒体源之后）调用 cb。
     */
    void negotiateSdp(toolkit::SocketHelper& sender, const std::string &type, const WebRtcArgs &args, const onCreateWebRtc &cb);

private:
    WebRtcPluginManager() = default;

private:
    mutable std::mutex _mtx_creator; ///< 保护 _listener 与 _map_creator
    Listener _listener;              ///< 创建监听函数，可为空
    std::unordered_map<std::string, Plugin> _map_creator; ///< type → 插件函数
};

/**
 * @brief 把列表中以 '$' 开头的项替换为同名环境变量的值（如 "$EXTERN_IP"），环境变量为空的项被移除，其余项保持不变。
 * @param v [in,out] IP 字符串列表（来自 rtc.externIP / rtc.interfaces 等配置）
 */
void translateIPFromEnv(std::vector<std::string> &v);

}// namespace mediakit

#endif // ZLMEDIAKIT_WEBRTC_TRANSPORT_H
