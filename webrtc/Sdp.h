/*
 * Copyright (c) 2016-present The ZLMediaKit project authors. All Rights Reserved.
 *
 * This file is part of ZLMediaKit(https://github.com/ZLMediaKit/ZLMediaKit).
 *
 * Use of this source code is governed by MIT-like license that can be found in the
 * LICENSE file in the root of the source tree. All contributing project authors
 * may be found in the AUTHORS file in the root of the source tree.
 */

#ifndef ZLMEDIAKIT_SDP_H
#define ZLMEDIAKIT_SDP_H

/**
 * @file Sdp.h
 * @brief WebRTC 模块的 SDP 解析、生成和 offer/answer 协商。
 *
 * 本文件分三层：
 * 1. 文本层（SdpItem 及其子类、RtcSdpBase、RtcSessionSdp）：把 SDP 文本逐行拆成 "<type>=<value>" 条目，
 *    每种 type 或 a= 属性对应一个 SdpItem 子类，负责 parse()/toString() 互转。语法参考 RFC 4566 / RFC 8866。
 * 2. 语义层（RtcSSRC、RtcCodecPlan、RtcMedia、RtcSession）：把文本层的条目整理成 WebRTC 关心的结构，
 *    例如每条 m-line 的编码方案（rtpmap/fmtp/rtcp-fb）、SSRC 与 rtx（ssrc-group:FID）、simulcast（rid/simulcast
 *    或 ssrc-group:SIM）、ICE（ice-ufrag/ice-pwd/ice-options/candidate）、DTLS（fingerprint/setup）、
 *    rtcp-mux、BUNDLE、extmap、datachannel（sctp-port/sctpmap）。
 *    RtcSession::loadFrom() 完成"文本 -> 语义"，RtcSession::toString() 完成"语义 -> 文本"。
 * 3. 协商层（RtcConfigure）：保存本端能力（偏好编码、rtcp-fb、extmap、ICE/DTLS 参数、candidate），
 *    用 createOffer() 生成本端 offer，或用 createAnswer() 按 RFC 3264 / JSEP（RFC 8829）对远端 offer 逐个
 *    m-line 生成 answer。
 *
 * 涉及的主要协议：RFC 8866/4566（SDP）、RFC 3264（offer/answer）、RFC 8829（JSEP）、RFC 8843（BUNDLE）、
 * RFC 5761（rtcp-mux）、RFC 5576（ssrc / ssrc-group）、RFC 8853（simulcast）、RFC 8851（rid）、
 * RFC 4585 / RFC 5104（rtcp-fb）、RFC 8285（extmap）、RFC 8839（ICE SDP 属性）、
 * RFC 8122 / RFC 4145（fingerprint / setup）、RFC 8841（sctp-port）。
 *
 * 配合关系：
 * - RtpMap.h：createOffer 时的本端编码模板（pt、编码名、时钟频率、默认 fmtp）。
 * - RtpExt.h：RtpExtType 与 extmap URI 的互相转换。
 * - WebRtcTransport.cpp：调用 RtcSession::loadFrom / checkValid 解析远端 SDP，用 RtcConfigure 生成本端 SDP，
 *   再按 answer 中的 RtcMedia 建立 SSRC/pt 到 track 的映射。
 * - WebRtcPlayer / WebRtcPusher / WebRtcTalk：用 RtcConfigure::setPlayRtspInfo / RtcSession::toRtspSdp
 *   在 WebRTC SDP 与 RTSP SDP 之间转换。
 *
 * 线程模型：本文件中的类都是普通数据对象，内部没有加锁；只有全局的 SDP 条目工厂表（Sdp.cpp 中的
 * sdpItemCreator）在第一次解析时通过函数内 static 变量初始化一次，之后只读。
 * 错误处理：解析或校验失败时通过 CHECK 宏抛出 toolkit::AssertFailedException（std::runtime_error 子类），
 * 调用方（如 WebRtcTransport::getAnswerSdp）负责捕获。
 */

#include <set>
#include <map>
#include <string>
#include <vector>
#include "RtpExt.h"
#include "RtpMap.h"
#include "Extension/Frame.h"
#include "Common/Parser.h"

namespace mediakit {

// https://datatracker.ietf.org/doc/rfc4566/?include_text=1
// https://blog.csdn.net/aggresss/article/details/109850434
// https://aggresss.blog.csdn.net/article/details/106436703
// Session description
//          v=  (protocol version)
//          o=  (originator and session identifier)
//          s=  (session name)
//          i=* (session information)
//          u=* (URI of description)
//          e=* (email address)
//          p=* (phone number)
//          c=* (connection information -- not required if included in
//               all media)
//          b=* (zero or more bandwidth information lines)
//          One or more time descriptions ("t=" and "r=" lines; see below)
//          z=* (time zone adjustments)
//          k=* (encryption key)
//          a=* (zero or more session attribute lines)
//          Zero or more media descriptions
//
//       Time description
//          t=  (time the session is active)
//          r=* (zero or more repeat times)
//
//       Media description, if present
//          m=  (media name and transport address)
//          i=* (media title)
//          c=* (connection information -- optional if included at
//               session level)
//          b=* (zero or more bandwidth information lines)
//          k=* (encryption key)
//          a=* (zero or more media attribute lines)

/**
 * @brief 媒体流方向，对应 SDP 的 a=sendonly / a=recvonly / a=sendrecv / a=inactive（RFC 8866 §6.7）。
 *
 * 用位掩码表示：bit0 表示"发送"，bit1 表示"接收"，sendrecv = sendonly | recvonly，inactive = 0。
 * 方向总是从"写这份 SDP 的一端"来看的。在 offer/answer 中，answer 的方向要和 offer 对应
 * （offer sendonly -> answer recvonly，见 Sdp.cpp 的 matchDirection()）。
 * 同一个枚举也用于 a=extmap:<id>/<direction> 中的可选方向（RFC 8285 §5）。
 */
enum class RtpDirection : int8_t {
    /// 未知或未指定：SDP 中没有方向属性，或者字符串无法识别
    invalid = -1,
    // 只发送  [AUTO-TRANSLATED:d7e7fdb7]
    // Send only
    sendonly = 1 << 0,
    // 只接收  [AUTO-TRANSLATED:f75ca789]
    // Receive only
    recvonly = 1 << 1,
    // 同时发送接收  [AUTO-TRANSLATED:7f900ba1]
    // Send and receive simultaneously
    sendrecv = sendonly | recvonly,
    // 禁止发送数据  [AUTO-TRANSLATED:6045b47e]
    // Prohibit sending data
    inactive = 0
};

/**
 * @brief DTLS 角色，对应 SDP 的 a=setup 属性（RFC 4145 §4，在 DTLS-SRTP 中的用法见 RFC 5763 / RFC 8842）。
 *
 * - active：本端主动发起 DTLS 握手（DTLS client）。
 * - passive：本端等待对端发起握手（DTLS server）。
 * - actpass：两种都可以，由 answer 决定；按 RFC 5763 §5，offer 应使用 actpass。
 * answer 端由 Sdp.cpp 的 mathDtlsRole() 根据 offer 的角色推导：offer 为 actpass/active 时 answer 为 passive，
 * offer 为 passive 时 answer 为 active。
 */
enum class DtlsRole : int8_t {
    /// 未知或未指定（SDP 中没有 a=setup，或取值无法识别）
    invalid = -1,
    // 客户端  [AUTO-TRANSLATED:915417a2]
    // Client
    active = 1 << 0,
    // 服务端  [AUTO-TRANSLATED:03a80b18]
    // Server
    passive = 1 << 1,
    // 既可作做客户端也可以做服务端  [AUTO-TRANSLATED:5ab1162e]
    // Can be used as both client and server
    actpass = active | passive,
};

/**
 * @brief SDP 在 offer/answer 模型（RFC 3264）中的角色。
 *
 * WebRtcTransport::onCheckSdp() 用它区分当前校验的是 offer 还是 answer。
 * 枚举值：invalid(-1) 未知；offer(0) offer SDP；answer(1) answer SDP。
 */
enum class SdpType : int8_t { invalid = -1, offer, answer };

/**
 * @brief 把 a=setup 的取值字符串转换为 DtlsRole
 * @param str "active" / "passive" / "actpass"，不区分大小写
 * @return 对应的 DtlsRole；无法识别时返回 DtlsRole::invalid
 */
DtlsRole getDtlsRole(const std::string &str);
/**
 * @brief 把 DtlsRole 转换为 a=setup 的取值字符串
 * @param role DTLS 角色
 * @return "active" / "passive" / "actpass"；其它值返回 "invalid"（静态字符串，无需释放）
 */
const char *getDtlsRoleString(DtlsRole role);
/**
 * @brief 把方向属性名转换为 RtpDirection
 * @param str "sendonly" / "recvonly" / "sendrecv" / "inactive"，不区分大小写
 * @return 对应的 RtpDirection；无法识别时返回 RtpDirection::invalid
 */
RtpDirection getRtpDirection(const std::string &str);
/**
 * @brief 把 RtpDirection 转换为 SDP 方向属性名
 * @param val 方向
 * @return "sendonly" / "recvonly" / "sendrecv" / "inactive"；其它值返回 "invalid"（静态字符串）
 */
const char *getRtpDirectionString(RtpDirection val);

/**
 * @brief SDP 中一行（"<type>=<value>"）或一个 a= 属性值的抽象基类。
 *
 * - getKey()：行的 type 字符（如 "v"、"o"、"m"、"a"），或者 a= 属性的属性名（如 "rtpmap"、"ssrc"）。
 * - parse()：解析 "=" 之后（或 a=属性名: 之后）的文本；默认实现原样保存到 value。
 * - toString()：生成 "=" 之后的文本；默认实现返回 value。
 *
 * 结构化子类（SdpOrigin、SdpAttrRtpMap 等）的约定：parse() 只填各字段，不写 value；toString()
 * 在 value 为空时用字段拼出文本并缓存到 value（所以 value 声明为 mutable），之后再调用直接返回缓存。
 *
 * 生命周期：解析时由 Sdp.cpp 中的工厂表 sdpItemCreator 按 key 创建，以 shared_ptr 形式保存在
 * RtcSdpBase::items 中；生成时由 RtcSession::toRtcSessionSdp() 创建。
 *
 * @warning toString() 调用过一次以后再修改字段，输出不会变化（仍然是旧缓存）。修改字段前请先调用 reset()
 *          清除缓存，例如 WebRtcTransportImp::onCheckAnswer() 修改地址前会先调用 m.addr.reset()。
 */
class SdpItem {
public:
    /// 智能指针类型
    using Ptr = std::shared_ptr<SdpItem>;
    virtual ~SdpItem() = default;
    /**
     * @brief 解析本条目的值部分
     * @param str "=" 之后的文本（对 a= 属性是 "属性名:" 之后的文本）；整行的首尾空白已去掉，
     *            但 a= 属性冒号后的空格会保留（如 msid-semantic 的 " WMS"）
     * @note 子类解析失败时通过 CHECK 抛出 toolkit::AssertFailedException
     */
    virtual void parse(const std::string &str) { value = str; }
    /**
     * @brief 生成本条目的值部分
     * @return "=" 之后的文本（不包含 key 和换行）；可以为空串，例如 a=rtcp-mux 这种只有属性名的条目
     */
    virtual std::string toString() const { return value; }
    /**
     * @brief 获取本条目的 key
     * @return SDP 行的 type 字符或 a= 属性名，指向静态或成员字符串，生命周期不短于对象本身
     */
    virtual const char *getKey() const = 0;

    /// 清空 value 缓存，使下一次 toString() 按当前字段重新生成文本
    void reset() { value.clear(); }

protected:
    /// 原始文本，或 toString() 生成后缓存的文本；mutable 是为了让 const 的 toString() 能写缓存
    mutable std::string value;
};

/**
 * @brief 只保存原始字符串的单字符 type 行，例如 v=、s=、i=、u=、e=、p=、z=、k=、r=。
 * @tparam KEY SDP 行的 type 字符，同时作为 getKey() 的返回值
 */
template <char KEY>
class SdpString : public SdpItem {
public:
    SdpString() = default;
    /**
     * @brief 用给定的值直接构造
     * @param val "=" 之后的文本，例如 v= 行传 "0"
     */
    SdpString(std::string val) { value = std::move(val); }
    // *=*
    /// @return 由模板参数 KEY 组成的单字符字符串（函数内 static，每种 KEY 一份）
    const char* getKey() const override { static std::string key(1, KEY); return key.data();}
};

/**
 * @brief 通用条目，key 在运行时指定，值原样保存。
 *
 * 两种用途：
 * - 解析时：工厂表中没有登记的 type 或 a= 属性（如 a=rtcp-mux、a=ice-lite、a=sctp-port、a=bundle-only）
 *   都会创建为 SdpCommon，值原样保存，生成时原样输出。
 * - 生成时：输出没有专门类的属性，例如 SdpCommon("rtcp-mux")、SdpCommon("control", "trackID=0")。
 */
class SdpCommon : public SdpItem {
public:
    /// 条目的 key（type 字符或 a= 属性名）
    std::string key;
    /**
     * @brief 构造只有 key、值为空的条目（如 a=rtcp-mux）
     * @param key 属性名
     */
    SdpCommon(std::string key) { this->key = std::move(key); }
    /**
     * @brief 构造带值的条目（如 a=sctp-port:5000）
     * @param key 属性名
     * @param val 属性值
     */
    SdpCommon(std::string key, std::string val) {
        this->key = std::move(key);
        this->value = std::move(val);
    }

    /// @return 构造时传入的 key
    const char *getKey() const override { return key.data(); }
};

/**
 * @brief t= 行（RFC 8866 §5.9），会话的起止时间。WebRTC 中固定为 "t=0 0"，表示会话永久有效。
 */
class SdpTime : public SdpItem {
public:
    // 5.9.  Timing ("t=")
    //  t=<start-time> <stop-time>
    /// 开始时间，NTP 时间戳，单位秒；0 表示不限制
    uint64_t start { 0 };
    /// 结束时间，NTP 时间戳，单位秒；0 表示不限制
    uint64_t stop { 0 };
    /**
     * @brief 解析 "<start-time> <stop-time>"
     * @param str 例如 "0 0"
     * @note 不是两个整数时抛出异常
     */
    void parse(const std::string &str) override;
    /// @return "<start> <stop>"，例如 "0 0"
    std::string toString() const override;
    /// @return "t"
    const char *getKey() const override { return "t"; }
};

/**
 * @brief o= 行（RFC 8866 §5.2），会话的发起者和会话标识。
 *
 * 示例：`o=- 1520777637155103417 2 IN IP4 127.0.0.1`（offer-simulcast.sdp）。
 * createOffer() 用随机数作为 sess-id、版本号固定为 1；createAnswer() 直接复制 offer 的 o= 行，
 * 之后 WebRtcTransportImp::onCheckAnswer() 会把 address 改成本端地址。
 */
class SdpOrigin : public SdpItem {
public:
    // 5.2.  Origin ("o=")
    // o=jdoe 2890844526 2890842807 IN IP4 10.47.16.5
    // o=<username> <sess-id> <sess-version> <nettype> <addrtype> <unicast-address>
    /// 用户名，没有时为 "-"
    std::string username { "-" };
    /// 会话 ID，全局唯一的数字串
    std::string session_id;
    /// 会话版本号，每次修改 SDP 时递增
    std::string session_version;
    /// 网络类型，固定为 "IN"（Internet）
    std::string nettype { "IN" };
    /// 地址类型，"IP4" 或 "IP6"
    std::string addrtype { "IP4" };
    /// 发起者的单播地址
    std::string address { "0.0.0.0" };
    /**
     * @brief 解析 o= 行的值
     * @param str 以空格分隔的 6 个字段
     * @note 字段数不是 6 时抛出异常
     */
    void parse(const std::string &str) override;
    /// @return 6 个字段以空格拼接的字符串
    std::string toString() const override;
    /// @return "o"
    const char *getKey() const override { return "o"; }
    /**
     * @brief 判断 o= 行是否不完整
     * @return 任意一个字段为空时返回 true；RtcSession::checkValid() 要求它为 false
     */
    bool empty() const {
        return username.empty() || session_id.empty() || session_version.empty()
               || nettype.empty() || addrtype.empty() || address.empty();
    }
};

/**
 * @brief c= 行（RFC 8866 §5.7），连接地址。可以出现在会话级或媒体级。
 *
 * WebRTC 中通常为 "c=IN IP4 0.0.0.0"，实际传输地址由 ICE candidate 决定。
 * ZLM 生成 answer 时，onCheckAnswer() 会把 address 改成本机或 externIP 配置的地址。
 */
class SdpConnection : public SdpItem {
public:
    // 5.7.  Connection Data ("c=")
    // c=IN IP4 224.2.17.12/127
    // c=<nettype> <addrtype> <connection-address>
    /// 网络类型，固定为 "IN"
    std::string nettype { "IN" };
    /// 地址类型，"IP4" 或 "IP6"
    std::string addrtype { "IP4" };
    /// 连接地址；组播时可能带 "/TTL"，这里不拆分，原样保存
    std::string address { "0.0.0.0" };
    /**
     * @brief 解析 c= 行的值
     * @param str 以空格分隔的 3 个字段
     * @note 字段数不是 3 时抛出异常
     */
    void parse(const std::string &str) override;
    /// @return "<nettype> <addrtype> <address>"
    std::string toString() const override;
    /// @return "c"
    const char *getKey() const override { return "c"; }
    /// @return address 为空时返回 true
    bool empty() const { return address.empty(); }
};

/**
 * @brief b= 行（RFC 8866 §5.8），带宽信息。
 */
class SdpBandwidth : public SdpItem {
public:
    // 5.8.  Bandwidth ("b=")
    // b=<bwtype>:<bandwidth>

    // AS、CT  [AUTO-TRANSLATED:65298206]
    // AS, CT
    /// 带宽类型：AS（Application Specific）或 CT（Conference Total），也可能是 TIAS 等扩展类型
    std::string bwtype { "AS" };
    /// 带宽值；AS/CT 的单位是 kbps；0 表示未设置
    uint32_t bandwidth { 0 };

    /**
     * @brief 解析 "<bwtype>:<bandwidth>"
     * @param str 例如 "AS:2000"
     * @note 按 ':' 切分后不是 2 段时抛出异常
     */
    void parse(const std::string &str) override;
    /// @return "<bwtype>:<bandwidth>"
    std::string toString() const override;
    /// @return "b"
    const char *getKey() const override { return "b"; }
    /// @return bandwidth 为 0 时返回 true
    bool empty() const { return bandwidth == 0; }
};

/**
 * @brief m= 行（RFC 8866 §5.14），一个媒体段（m-section）的开头。
 *
 * 示例：`m=video 9 UDP/TLS/RTP/SAVPF 96 97 98 ...`（offer.sdp）。
 * WebRTC 中端口通常是占位值 9（discard 端口），实际地址由 ICE 协商；端口为 0 表示该 m-line 被拒绝
 * （RFC 3264 §6），或者是 bundle-only（RFC 8843 §6）。
 */
class SdpMedia : public SdpItem {
public:
    // 5.14.  Media Descriptions ("m=")
    // m=<media> <port> <proto> <fmt> ...
    /// 媒体类型：TrackVideo / TrackAudio / TrackApplication（"video"/"audio"/"application"）；其它值解析时抛出异常
    TrackType type;
    /// 端口；9 为占位值，0 表示拒绝或 bundle-only
    uint16_t port;
    // RTP/AVP：应用场景为视频/音频的 RTP 协议。参考 RFC 3551  [AUTO-TRANSLATED:7a9d7e86]
    // RTP/AVP: The application scenario is the RTP protocol for video/audio. Refer to RFC 3551
    // RTP/SAVP：应用场景为视频/音频的 SRTP 协议。参考 RFC 3711  [AUTO-TRANSLATED:7989a619]
    // RTP/SAVP: The application scenario is the SRTP protocol for video/audio. Refer to RFC 3711
    // RTP/AVPF: 应用场景为视频/音频的 RTP 协议，支持 RTCP-based Feedback。参考 RFC 4585  [AUTO-TRANSLATED:71241e80]
    // RTP/AVPF: The application scenario is the RTP protocol for video/audio, supporting RTCP-based Feedback. Refer to RFC 4585
    // RTP/SAVPF: 应用场景为视频/音频的 SRTP 协议，支持 RTCP-based Feedback。参考 RFC 5124  [AUTO-TRANSLATED:69015267]
    // RTP/SAVPF: The application scenario is the SRTP protocol for video/audio, supporting RTCP-based Feedback. Refer to RFC 5124
    /// 传输协议。WebRTC 音视频为 "UDP/TLS/RTP/SAVPF"，datachannel 为 "UDP/DTLS/SCTP" 或旧式的 "DTLS/SCTP"
    std::string proto;
    /// 格式列表：音视频为 RTP payload type 的十进制字符串，datachannel 为 "webrtc-datachannel" 或 sctp 端口
    std::vector<std::string> fmts;

    /**
     * @brief 解析 "<media> <port> <proto> <fmt> ..."
     * @param str m= 之后的文本
     * @note 字段少于 4 个或者 media 类型无法识别时抛出异常；port 中的 "/<端口数>" 部分会被 atoi 忽略
     */
    void parse(const std::string &str) override;
    /// @return "<media> <port> <proto> <fmt1> <fmt2> ..."
    std::string toString() const override;
    /// @return "m"
    const char *getKey() const override { return "m"; }
};

/**
 * @brief a= 行（RFC 8866 §5.13）的外壳，真正的属性内容在 detail 中。
 *
 * 解析时把 "a=" 之后的文本按第一个 ':' 拆成属性名和属性值，再到工厂表里按属性名创建对应的 SdpAttrXxx
 * 子类（没登记的属性名创建 SdpCommon）保存到 detail。生成时输出 "属性名" 或 "属性名:属性值"。
 * RtcSdpBase::getItem('a', "xxx") / getAllItem<T>('a', "xxx") 就是按 detail 的 key 查找属性。
 */
class SdpAttr : public SdpItem {
public:
    /// 智能指针类型
    using Ptr = std::shared_ptr<SdpAttr>;
    // 5.13.  Attributes ("a=")
    // a=<attribute>
    // a=<attribute>:<value>
    /// 具体的属性对象，例如 SdpAttrRtpMap、SdpAttrSSRC；不会为空（parse 或 RtcSdpBase::addAttr 时赋值）
    SdpItem::Ptr detail;
    /**
     * @brief 解析 "<attribute>" 或 "<attribute>:<value>"，并创建对应的 detail 对象
     * @param str a= 之后的文本
     * @note 如果 detail 子类解析失败，异常会直接向上抛出
     */
    void parse(const std::string &str) override;
    /// @return "属性名"（detail 的值为空时）或 "属性名:属性值"
    std::string toString() const override;
    /// @return "a"
    const char *getKey() const override { return "a"; }
};

/**
 * @brief a=group 属性（RFC 5888），会话级属性，把多个 m-line（按 mid）编成一组。
 *
 * WebRTC 中主要用 BUNDLE 语义（RFC 8843）：组内所有 m-line 共用同一个 ICE/DTLS 传输，
 * 例如 offer-simulcast.sdp 中的 `a=group:BUNDLE 0 1`。ZLM 只支持 BUNDLE 模式（见 RtcSession::checkValid）。
 */
class SdpAttrGroup : public SdpItem {
public:
    // a=group:BUNDLE line with all the 'mid' identifiers part of the
    //   BUNDLE group is included at the session-level.
    // a=group:LS session level attribute MUST be included wth the 'mid'
    //   identifiers that are part of the same lip sync group.
    /// 分组语义，如 "BUNDLE"、"LS"（lip sync）
    std::string type { "BUNDLE" };
    /// 组内各 m-line 的 mid（对应 a=mid），顺序与 SDP 中一致
    std::vector<std::string> mids;
    /**
     * @brief 解析 "<semantics> <mid1> <mid2> ..."
     * @param str 例如 "BUNDLE 0 1"
     * @note 至少要有语义加一个 mid，否则抛出异常
     */
    void parse(const std::string &str) override;
    /// @return "<type> <mid1> <mid2> ..."；mids 为空时只有 type
    std::string toString() const override;
    /// @return "group"
    const char *getKey() const override { return "group"; }
};

/**
 * @brief a=msid-semantic 会话级属性（来自 msid 草案，Chrome 的 Plan B / Unified Plan SDP 中都会出现）。
 *
 * 常见写法：`a=msid-semantic: WMS`（offer-simulcast.sdp）或 `a=msid-semantic: WMS janus`（janus_offer.sdp）。
 * WMS 即 WebRTC Media Stream。RtcSession::checkValid() 要求它存在（msid 不为空）。
 */
class SdpAttrMsidSemantic : public SdpItem {
public:
    // https://tools.ietf.org/html/draft-alvestrand-rtcweb-msid-02#section-3
    // 3.  The Msid-Semantic Attribute
    //
    //    In order to fully reproduce the semantics of the SDP and SSRC
    //    grouping frameworks, a session-level attribute is defined for
    //    signalling the semantics associated with an msid grouping.
    //
    //    This OPTIONAL attribute gives the message ID and its group semantic.
    //      a=msid-semantic: examplefoo LS
    //
    //
    //    The ABNF of msid-semantic is:
    //
    //      msid-semantic-attr = "msid-semantic:" " " msid token
    //      token = <as defined in RFC 4566>
    //
    //    The semantic field may hold values from the IANA registries
    //    "Semantics for the "ssrc-group" SDP Attribute" and "Semantics for the
    //    "group" SDP Attribute".
    // a=msid-semantic: WMS 616cfbb1-33a3-4d8c-8275-a199d6005549
    /// 语义标识，通常为 "WMS"
    std::string msid { "WMS" };
    /// 可选的 token（如 MediaStream id 或 "*"），没有时为空
    std::string token;
    /**
     * @brief 解析 "<msid> [token]"，冒号后的前导空格会被忽略
     * @param str 例如 " WMS janus"
     * @note 只读取前两个字段，更多字段会被忽略
     */
    void parse(const std::string &str) override;
    /// @return " <msid>" 或 " <msid> <token>"，带前导空格，与 Chrome 输出的 "a=msid-semantic: WMS" 格式一致
    std::string toString() const override;
    /// @return "msid-semantic"
    const char *getKey() const override { return "msid-semantic"; }
    /// @return msid 为空时返回 true
    bool empty() const { return msid.empty(); }
};

/**
 * @brief a=rtcp 属性（RFC 3605），指定 RTCP 使用的端口和地址。
 *
 * WebRTC 使用 rtcp-mux 后它只是占位，例如 `a=rtcp:9 IN IP4 0.0.0.0`。
 * ZLM 生成 answer 时，onCheckAnswer() 会把它改成与 m= 行一致的端口和地址。
 */
class SdpAttrRtcp : public SdpItem {
public:
    // a=rtcp:9 IN IP4 0.0.0.0
    /// RTCP 端口；0 表示未设置
    uint16_t port { 0 };
    /// 网络类型，固定 "IN"
    std::string nettype { "IN" };
    /// 地址类型，"IP4" 或 "IP6"
    std::string addrtype { "IP4" };
    /// RTCP 地址
    std::string address { "0.0.0.0" };
    /**
     * @brief 解析 "<port> <nettype> <addrtype> <address>"
     * @param str 例如 "9 IN IP4 0.0.0.0"
     * @note 必须正好 4 个字段，否则抛出异常（RFC 3605 允许只写端口，这种写法这里不支持）
     */
    void parse(const std::string &str) override;
    ;
    /// @return "<port> <nettype> <addrtype> <address>"
    std::string toString() const override;
    /// @return "rtcp"
    const char *getKey() const override { return "rtcp"; }
    /// @return address 为空或 port 为 0 时返回 true，此时生成 SDP 不输出 a=rtcp
    bool empty() const { return address.empty() || !port; }
};

/**
 * @brief a=ice-ufrag 属性（RFC 8839 §5.4），ICE 用户名片段。
 *
 * 用于 STUN 短期凭证：Binding 请求的 USERNAME 为 "对端ufrag:本端ufrag"。值原样保存在 value 中。
 */
class SdpAttrIceUfrag : public SdpItem {
public:
    SdpAttrIceUfrag() = default;
    /**
     * @brief 用 ufrag 字符串直接构造
     * @param str ICE ufrag，RFC 8839 要求至少 4 个字符
     */
    SdpAttrIceUfrag(std::string str) { value = std::move(str); }
    // a=ice-ufrag:sXJ3
    /// @return "ice-ufrag"
    const char *getKey() const override { return "ice-ufrag"; }
};

/**
 * @brief a=ice-pwd 属性（RFC 8839 §5.4），ICE 密码，用作 STUN MESSAGE-INTEGRITY 的 HMAC 密钥。值原样保存在 value 中。
 */
class SdpAttrIcePwd : public SdpItem {
public:
    SdpAttrIcePwd() = default;
    /**
     * @brief 用密码字符串直接构造
     * @param str ICE 密码，RFC 8839 要求至少 22 个字符
     */
    SdpAttrIcePwd(std::string str) { value = std::move(str); }
    // a=ice-pwd:yEclOTrLg1gEubBFefOqtmyV
    /// @return "ice-pwd"
    const char *getKey() const override { return "ice-pwd"; }
};

/**
 * @brief a=ice-options 属性（RFC 8839 §5.6），ICE 扩展选项列表，以空格分隔。
 *
 * 这里只识别两个选项：trickle（RFC 8838，candidate 可以在 SDP 之后陆续发送）和
 * renomination（Google 扩展，controlling 端可以重新提名 candidate pair）；其它选项会被忽略。
 */
class SdpAttrIceOption : public SdpItem {
public:
    // a=ice-options:trickle
    /// 是否支持 trickle ICE
    bool trickle { false };
    /// 是否支持 ICE renomination
    bool renomination { false };
    /**
     * @brief 解析空格分隔的选项列表，不区分大小写
     * @param str 例如 "trickle" 或 "trickle renomination"
     */
    void parse(const std::string &str) override;
    /// @return "trickle"、"renomination"、"trickle renomination"；两者都为 false 时返回空串
    std::string toString() const override;
    /// @return "ice-options"
    const char *getKey() const override { return "ice-options"; }
};

/**
 * @brief a=fingerprint 属性（RFC 8122 §5），DTLS 证书指纹。
 *
 * DTLS 握手完成后，用它校验对端证书（见 WebRtcTransport::setRemoteDtlsFingerprint）。
 * 可以出现在会话级或媒体级；RtcSession::loadFrom() 优先读取媒体级的，没有时再读会话级的。
 */
class SdpAttrFingerprint : public SdpItem {
public:
    // a=fingerprint:sha-256 22:14:B5:AF:66:12:C7:C7:8D:EF:4B:DE:40:25:ED:5D:8F:17:54:DD:88:33:C0:13:2E:FD:1A:FA:7E:7A:1B:79
    /// 哈希算法名，如 "sha-256"
    std::string algorithm;
    /// 证书哈希值，冒号分隔的大写十六进制字节
    std::string hash;
    /**
     * @brief 解析 "<hash-func> <fingerprint>"
     * @param str 例如 "sha-256 22:14:B5:..."
     * @note 必须正好 2 个字段，否则抛出异常
     */
    void parse(const std::string &str) override;
    /// @return "<algorithm> <hash>"
    std::string toString() const override;
    /// @return "fingerprint"
    const char *getKey() const override { return "fingerprint"; }
    /// @return algorithm 或 hash 为空时返回 true
    bool empty() const { return algorithm.empty() || hash.empty(); }
};

/**
 * @brief a=setup 属性（RFC 4145 §4），声明本端的 DTLS 角色，详见 DtlsRole。
 */
class SdpAttrSetup : public SdpItem {
public:
    // a=setup:actpass
    SdpAttrSetup() = default;
    /**
     * @brief 用指定角色构造（生成 SDP 时使用）
     * @param r DTLS 角色
     */
    SdpAttrSetup(DtlsRole r) { role = r; }
    /// DTLS 角色；默认构造时为 actpass。注意 getItemClass 找不到 a=setup 时返回默认构造对象，所以缺省也是 actpass
    DtlsRole role { DtlsRole::actpass };
    /**
     * @brief 解析 "active" / "passive" / "actpass"
     * @param str 角色字符串
     * @note 取值无法识别时抛出异常（RFC 4145 中的 "holdconn" 也不支持）
     */
    void parse(const std::string &str) override;
    /// @return 角色字符串
    std::string toString() const override;
    /// @return "setup"
    const char *getKey() const override { return "setup"; }
};

/**
 * @brief a=mid 属性（RFC 5888 §4），m-line 的媒体标识。
 *
 * BUNDLE 分组（a=group:BUNDLE）和 RTP 头扩展 sdes:mid 都用它定位 m-line。值原样保存在 value 中。
 * Chrome 通常用 "0"、"1"，Janus/Firefox 也可能用 "audio"、"video"、"data"。
 */
class SdpAttrMid : public SdpItem {
public:
    SdpAttrMid() = default;
    /**
     * @brief 用 mid 字符串直接构造
     * @param val mid 值
     */
    SdpAttrMid(std::string val) { value = std::move(val); }
    // a=mid:audio
    /// @return "mid"
    const char *getKey() const override { return "mid"; }
};

/**
 * @brief a=extmap 属性（RFC 8285 §5），声明 RTP 头扩展的 id 和 URI 的对应关系。
 *
 * 示例：`a=extmap:3 http://www.ietf.org/id/draft-holmer-rmcat-transport-wide-cc-extensions-01`，
 * 带方向的写法：`a=extmap:6/recvonly http://www.webrtc.org/experiments/rtp-hdrext/playout-delay`（janus_offer.sdp）。
 * id 取值：one-byte 头为 1~14，two-byte 头为 1~255。
 * URI 与 RtpExtType 的转换见 RtpExt.h 的 RtpExt::getExtType / getExtUrl。
 */
class SdpAttrExtmap : public SdpItem {
public:
    // https://aggresss.blog.csdn.net/article/details/106436703
    // a=extmap:1[/sendonly] urn:ietf:params:rtp-hdrext:ssrc-audio-level
    /// 扩展 id；本端生成 offer 时直接用 RtpExtType 的枚举值作为 id
    uint8_t id;
    /// 可选方向；没写方向时解析为 sendrecv，生成时 sendrecv 或 invalid 都不输出方向
    RtpDirection direction { RtpDirection::invalid };
    /// 扩展 URI
    std::string ext;
    /**
     * @brief 解析 "<id>[/<direction>] <uri>"
     * @param str 例如 "1 urn:ietf:params:rtp-hdrext:ssrc-audio-level"
     * @note URI 最多读取 127 个字符；格式不对时抛出异常；RFC 8285 中 URI 之后可选的扩展属性会被忽略
     */
    void parse(const std::string &str) override;
    /// @return "<id> <uri>" 或 "<id>/<direction> <uri>"
    std::string toString() const override;
    /// @return "extmap"
    const char *getKey() const override { return "extmap"; }
};

/**
 * @brief a=rtpmap 属性（RFC 8866 §6.6），payload type 与编码名、时钟频率、声道数的对应关系。
 *
 * 格式：`a=rtpmap:<payload type> <encoding name>/<clock rate>[/<encoding parameters>]`，
 * 例如 `a=rtpmap:111 opus/48000/2`、`a=rtpmap:97 rtx/90000`。
 */
class SdpAttrRtpMap : public SdpItem {
public:
    // a=rtpmap:111 opus/48000/2
    /// RTP payload type，0~127
    uint8_t pt;
    /// 编码名，如 "opus"、"H264"、"rtx"、"red"、"ulpfec"；最多读取 31 个字符
    std::string codec;
    /// 时钟频率，单位 Hz（视频 90000，opus 48000）
    uint32_t sample_rate;
    /// 声道数（只对音频有意义）；0 表示未指定，生成 SDP 时不输出 "/<channels>"
    uint32_t channel { 0 };
    /**
     * @brief 解析 "<pt> <codec>/<clock>[/<channels>]"
     * @param str 例如 "111 opus/48000/2"
     * @note 音频编码未写声道数时 channel 默认为 1；格式不对时抛出异常
     */
    void parse(const std::string &str) override;
    /// @return "<pt> <codec>/<clock>" 或 "<pt> <codec>/<clock>/<channel>"
    std::string toString() const override;
    /// @return "rtpmap"
    const char *getKey() const override { return "rtpmap"; }
};

/**
 * @brief a=rtcp-fb 属性（RFC 4585 §4.2），声明某个 payload type 支持的 RTCP 反馈类型。
 *
 * 常见取值：nack（RFC 4585 Generic NACK）、nack pli（RFC 4585 Picture Loss Indication）、
 * ccm fir（RFC 5104 Full Intra Request）、goog-remb（REMB 草案）、transport-cc（transport-wide CC 草案）。
 * 一个 pt 可以有多条 a=rtcp-fb。
 */
class SdpAttrRtcpFb : public SdpItem {
public:
    // a=rtcp-fb:98 nack pli
    // a=rtcp-fb:120 nack 支持 nack 重传，nack (Negative-Acknowledgment) 。  [AUTO-TRANSLATED:08d5c4e2]
    // a=rtcp-fb:120 nack supports nack retransmission, nack (Negative-Acknowledgment).
    // a=rtcp-fb:120 nack pli 支持 nack 关键帧重传，PLI (Picture Loss Indication) 。  [AUTO-TRANSLATED:c331c1dd]
    // a=rtcp-fb:120 nack pli supports nack keyframe retransmission, PLI (Picture Loss Indication).
    // a=rtcp-fb:120 ccm fir 支持编码层关键帧请求，CCM (Codec Control Message)，FIR (Full Intra Request )，通常与 nack pli 有同样的效果，但是 nack pli  [AUTO-TRANSLATED:7090fdc9]
    // a=rtcp-fb:120 ccm fir supports keyframe requests for the coding layer, CCM (Codec Control Message), FIR (Full Intra Request), which usually has the same effect as nack pli, but nack pli
    // 是用于重传时的关键帧请求。 a=rtcp-fb:120 goog-remb 支持 REMB (Receiver Estimated Maximum Bitrate) 。 a=rtcp-fb:120 transport-cc 支持 TCC (Transport  [AUTO-TRANSLATED:ffac8e91]
    // is used for keyframe requests during retransmission. a=rtcp-fb:120 goog-remb supports REMB (Receiver Estimated Maximum Bitrate). a=rtcp-fb:120 transport-cc supports TCC (Transport
    // Congest Control) 。  [AUTO-TRANSLATED:dcf53e31]
    // Congest Control).
    /// 适用的 payload type（RFC 4585 中 "*" 表示所有 pt，这里按 SCNu8 读取，不支持 "*"）
    uint8_t pt;
    /// 反馈类型及参数，即 pt 之后的全部文本，如 "nack"、"nack pli"、"ccm fir"；最多读取 31 个字符
    std::string rtcp_type;
    /**
     * @brief 解析 "<pt> <type>[ <param>]"
     * @param str 例如 "96 nack pli"
     * @note 格式不对时抛出异常
     */
    void parse(const std::string &str) override;
    /// @return "<pt> <rtcp_type>"
    std::string toString() const override;
    /// @return "rtcp-fb"
    const char *getKey() const override { return "rtcp-fb"; }
};

/**
 * @brief a=fmtp 属性（RFC 8866 §6.15），某个 payload type 的编码专用参数。
 *
 * 示例：`a=fmtp:111 minptime=10;useinbandfec=1`、`a=fmtp:97 apt=96`（rtx 关联的原始 pt，RFC 4588）。
 * 参数以 ';' 分隔；每个参数是 "key=value"，没有 '=' 时 value 为空。
 */
class SdpAttrFmtp : public SdpItem {
public:
    // fmtp:96 level-asymmetry-allowed=1;packetization-mode=0;profile-level-id=42e01f
    /// 适用的 payload type
    uint8_t pt;
    /// 参数表，key 不区分大小写；生成时按 key 字典序输出，不保留原顺序；同名 key 只保留第一个
    std::map<std::string /*key*/, std::string /*value*/, StrCaseCompare> fmtp;
    /**
     * @brief 解析 "<pt> <k1=v1;k2=v2;...>"
     * @param str 例如 "111 minptime=10;useinbandfec=1"；也允许只有 "<pt>"（部分摄像机/NVR 的写法）
     * @note str 为空，或者有参数部分但一个参数都解析不出来时抛出异常
     */
    void parse(const std::string &str) override;
    /// @return "<pt> k1=v1;k2;k3=v3"（value 为空的参数只输出 key）；fmtp 为空时只有 "<pt>"
    std::string toString() const override;
    /// @return "fmtp"
    const char *getKey() const override { return "fmtp"; }
};

/**
 * @brief a=ssrc 属性（RFC 5576 §4.1），描述某个 SSRC 的一个源属性。
 *
 * 同一个 SSRC 通常有多行，分别描述 cname / msid / mslabel / label，RtcSession::loadFrom() 会把它们
 * 按 SSRC 合并成一个 RtcSSRC。下方已有注释说明了各属性的来历。
 */
class SdpAttrSSRC : public SdpItem {
public:
    // a=ssrc:3245185839 cname:Cx4i/VTR51etgjT7
    // a=ssrc:3245185839 msid:cb373bff-0fea-4edb-bc39-e49bb8e8e3b9 0cf7e597-36a2-4480-9796-69bf0955eef5
    // a=ssrc:3245185839 mslabel:cb373bff-0fea-4edb-bc39-e49bb8e8e3b9
    // a=ssrc:3245185839 label:0cf7e597-36a2-4480-9796-69bf0955eef5
    // a=ssrc:<ssrc-id> <attribute>
    // a=ssrc:<ssrc-id> <attribute>:<value>
    // cname 是必须的，msid/mslabel/label 这三个属性都是 WebRTC 自创的，或者说 Google 自创的，可以参考 https://tools.ietf.org/html/draft-ietf-mmusic-msid-17，  [AUTO-TRANSLATED:d8cb1baf]
    // cname is required, msid/mslabel/label these three attributes are all created by WebRTC, or Google created, you can refer to https://tools.ietf.org/html/draft-ietf-mmusic-msid-17,
    //  理解它们三者的关系需要先了解三个概念：RTP stream / MediaStreamTrack / MediaStream ：  [AUTO-TRANSLATED:7d385cf5]
    // understanding the relationship between the three requires understanding three concepts: RTP stream / MediaStreamTrack / MediaStream:
    // 一个 a=ssrc 代表一个 RTP stream ；  [AUTO-TRANSLATED:ee1ecc6f]
    // One a=ssrc represents one RTP stream;
    // 一个 MediaStreamTrack 通常包含一个或多个 RTP stream，例如一个视频 MediaStreamTrack 中通常包含两个 RTP stream，一个用于常规传输，一个用于 nack 重传；  [AUTO-TRANSLATED:e8ddf0fd]
    // A MediaStreamTrack usually contains one or more RTP streams, for example, a video MediaStreamTrack usually contains two RTP streams, one for regular transmission and one for nack retransmission;
    // 一个 MediaStream 通常包含一个或多个 MediaStreamTrack ，例如 simulcast 场景下，一个 MediaStream 通常会包含三个不同编码质量的 MediaStreamTrack ；  [AUTO-TRANSLATED:31318d43]
    // A MediaStream usually contains one or more MediaStreamTrack, for example, in a simulcast scenario, a MediaStream usually contains three MediaStreamTrack of different encoding quality;
    // 这种标记方式并不被 Firefox 认可，在 Firefox 生成的 SDP 中一个 a=ssrc 通常只有一行，例如：  [AUTO-TRANSLATED:8c2c424c]
    // This marking method is not recognized by Firefox, in the SDP generated by Firefox, one a=ssrc usually has only one line, for example:
    // a=ssrc:3245185839 cname:Cx4i/VTR51etgjT7

    /// SSRC 值，32 位无符号整数
    uint32_t ssrc;
    /// 源属性名，如 "cname"、"msid"、"mslabel"、"label"；最多读取 31 个字符
    std::string attribute;
    /// 源属性值，冒号之后到行尾的全部内容（可以包含空格，例如 msid 的两段）；最多读取 127 个字符；没有值时为空
    std::string attribute_value;
    /**
     * @brief 解析 "<ssrc> <attribute>[:<value>]"
     * @param str 例如 "3245185839 cname:Cx4i/VTR51etgjT7"
     * @note 格式不对时抛出异常
     */
    void parse(const std::string &str) override;
    /// @return "<ssrc> <attribute>" 或 "<ssrc> <attribute>:<value>"
    std::string toString() const override;
    /// @return "ssrc"
    const char *getKey() const override { return "ssrc"; }
};

/**
 * @brief a=ssrc-group 属性（RFC 5576 §4.2），把多个 SSRC 按某种语义编成一组。
 *
 * 只支持 FID（原始流与 rtx 重传流，RFC 4588）和 SIM（Chrome 私有的 simulcast 写法）两种语义，
 * 其它语义（例如 FEC-FR）解析时会抛出异常。
 */
class SdpAttrSSRCGroup : public SdpItem {
public:
    // a=ssrc-group 定义参考 RFC 5576(https://tools.ietf.org/html/rfc5576) ，用于描述多个 ssrc 之间的关联，常见的有两种：  [AUTO-TRANSLATED:a87cbcc6]
    // a=ssrc-group definition refers to RFC 5576(https://tools.ietf.org/html/rfc5576), used to describe the association between multiple ssrcs, there are two common types:
    // a=ssrc-group:FID 2430709021 3715850271
    //  FID (Flow Identification) 最初用在 FEC 的关联中，WebRTC 中通常用于关联一组常规 RTP stream 和 重传 RTP stream 。  [AUTO-TRANSLATED:f2c0fcbb]
    // FID (Flow Identification) was originally used in FEC association, and in WebRTC it is usually used to associate a group of regular RTP streams and retransmission RTP streams.
    // a=ssrc-group:SIM 360918977 360918978 360918980
    //  在 Chrome 独有的 SDP munging 风格的 simulcast 中使用，将三组编码质量由低到高的 MediaStreamTrack 关联在一起。  [AUTO-TRANSLATED:61bf7596]
    // Used in Chrome's unique SDP munging style simulcast, associating three groups of MediaStreamTrack from low to high encoding quality.
    /// 分组语义，只支持 "FID" 或 "SIM"（区分大小写）
    std::string type { "FID" };
    /// 组内 SSRC 列表；FID 时依次为原始流 SSRC、rtx SSRC；SIM 时按编码质量从低到高排列
    std::vector<uint32_t> ssrcs;

    /// @return 分组语义是否为 FID（原始流 + rtx 流）
    bool isFID() const { return type == "FID"; }
    /// @return 分组语义是否为 SIM（simulcast 各层）
    bool isSIM() const { return type == "SIM"; }
    /**
     * @brief 解析 "<semantics> <ssrc1> <ssrc2> ..."
     * @param str 例如 "FID 2678501654 361960375"（offer.sdp）
     * @note 少于 3 个字段（语义 + 至少 2 个 SSRC），或者语义不是 FID/SIM 时抛出异常
     */
    void parse(const std::string &str) override;
    /**
     * @brief 生成 "<type> <ssrc1> <ssrc2> ..."
     * @return 属性值文本
     * @note ssrcs 少于 2 个时抛出异常
     */
    std::string toString() const override;
    /// @return "ssrc-group"
    const char *getKey() const override { return "ssrc-group"; }
};

/**
 * @brief a=sctpmap 属性（旧版 SCTP SDP 草案 draft-ietf-mmusic-sctp-sdp-05 的写法），用于 datachannel。
 *
 * 新版写法（RFC 8841）改为 m=application ... UDP/DTLS/SCTP webrtc-datachannel 加 a=sctp-port:<port>，
 * sctp-port 没有专门的类，解析和生成都用 SdpCommon，结果保存在 RtcMedia::sctp_port。
 */
class SdpAttrSctpMap : public SdpItem {
public:
    // https://tools.ietf.org/html/draft-ietf-mmusic-sctp-sdp-05
    // a=sctpmap:5000 webrtc-datachannel 1024
    // a=sctpmap: sctpmap-number media-subtypes [streams]
    /// SCTP 端口（sctpmap-number），0 表示未设置
    uint16_t port = 0;
    /// 应用协议名，通常为 "webrtc-datachannel"；最多读取 63 个字符
    std::string subtypes;
    /// 最大 SCTP 流数量（个），0 表示未设置
    uint32_t streams = 0;
    /**
     * @brief 解析 "<port> <subtypes> <streams>"
     * @param str 例如 "5000 webrtc-datachannel 1024"
     * @note 三个字段必须都存在，否则抛出异常（草案中 streams 是可选的，这里要求必须有）
     */
    void parse(const std::string &str) override;
    /// @return "<port> <subtypes> <streams>"
    std::string toString() const override;
    /// @return "sctpmap"
    const char *getKey() const override { return "sctpmap"; }
    /// @return 三个字段都为默认值时返回 true，此时生成 SDP 不输出 a=sctpmap
    bool empty() const { return port == 0 && subtypes.empty() && streams == 0; }
};

/**
 * @brief a=candidate 属性（RFC 5245 §15.1，现行定义见 RFC 8839 §5.1），一个 ICE 候选地址。
 *
 * 示例：`a=candidate:4 1 udp 2 192.168.1.7 58107 typ host`，
 * 之后还可能跟扩展属性对，例如 "raddr <ip> rport <port>"、"tcptype passive"、"generation 0"，保存在 arr 中。
 * 本端 candidate 由 WebRtcTransportImp::onRtcConfigure() 通过 RtcConfigure::addCandidate() 加入，
 * 生成 SDP 时 port 为 0 的 candidate 不输出。
 */
class SdpAttrCandidate : public SdpItem {
public:
    /// 智能指针类型
    using Ptr = std::shared_ptr<SdpAttrCandidate>;
    // https://tools.ietf.org/html/rfc5245
    // 15.1.  "candidate" Attribute
    // a=candidate:4 1 udp 2 192.168.1.7 58107 typ host
    // a=candidate:<foundation> <component-id> <transport> <priority> <address> <port> typ <cand-type>
    /// foundation，1~32 个字符，用于判断候选是否"同源"（ICE 冻结算法使用）
    std::string foundation;
    // 传输媒体的类型,1代表RTP;2代表 RTCP。  [AUTO-TRANSLATED:9ec924a6]
    // The type of media to be transmitted, 1 represents RTP; 2 represents RTCP.
    uint32_t component;
    /// 传输协议，"udp" 或 "tcp"（大小写按原文保存）；最多读取 15 个字符
    std::string transport { "udp" };
    /// 候选优先级，32 位无符号整数，值越大越优先
    uint32_t priority;
    /// 候选的 IP 地址或 mDNS 主机名；最多读取 63 个字符
    std::string address;
    /// 候选端口；为 0 的 candidate 在生成 SDP 时会被跳过
    uint16_t port;
    /// 候选类型：host / srflx / prflx / relay
    std::string type;
    /// typ 之后的扩展属性，按 (名称, 值) 成对保存，顺序与原文一致
    std::vector<std::pair<std::string, std::string>> arr;

    /**
     * @brief 解析 "<foundation> <component> <transport> <priority> <address> <port> typ <type> [<k> <v> ...]"
     * @param str a=candidate: 之后的文本
     * @note 前 7 个字段缺失或格式不对时抛出异常；扩展属性个数为奇数时，最后一个名称会被丢弃
     */
    void parse(const std::string &str) override;
    /// @return 按 RFC 格式拼接的候选字符串，包含扩展属性
    std::string toString() const override;
    /// @return "candidate"
    const char *getKey() const override { return "candidate"; }
};

/**
 * @brief a=msid 属性（RFC 8830），格式为 "<MediaStream id> <MediaStreamTrack id>"。
 *
 * 解析和生成都只是原样保存或输出 value，没有拆分字段。生成 SDP 时取 RtcMedia 第一个 RtcSSRC 的 msid。
 */
class SdpAttrMsid : public SdpItem {
public:
    /// @return "msid"
    const char *getKey() const override { return "msid"; }
};

/**
 * @brief a=extmap-allow-mixed 会话级属性（RFC 8285 §6），表示同一个 RTP 流里可以混用 one-byte 和 two-byte
 *        头扩展。没有值；ZLM 生成 SDP 时总是在会话级输出这一行。
 */
class SdpAttrExtmapAllowMixed : public SdpItem {
public:
    /// @return "extmap-allow-mixed"
    const char *getKey() const override { return "extmap-allow-mixed"; }
};

/**
 * @brief a=simulcast 属性（RFC 8853），声明 simulcast 方向以及各层的 rid。
 *
 * 示例：`a=simulcast:send q;h;f`（offer-simulcast.sdp），各层的 rid 由 a=rid 定义。
 * 只支持"单一方向 + 以 ';' 分隔的 rid 列表"这种简单形式；RFC 8853 中的 ',' 备选和 '~' 暂停前缀
 * 不做特殊处理，会作为 rid 字符串的一部分保存。
 */
class SdpAttrSimulcast : public SdpItem {
public:
    // https://www.meetecho.com/blog/simulcast-janus-ssrc/
    // https://tools.ietf.org/html/draft-ietf-mmusic-sdp-simulcast-14
    /// @return "simulcast"
    const char *getKey() const override { return "simulcast"; }
    /**
     * @brief 解析 "<direction> <rid1>;<rid2>;..."
     * @param str 例如 "send q;h;f"；冒号后的前导空格会被忽略
     * @note 以空格分隔后必须正好 2 段，否则抛出异常（所以不支持同时声明 send 和 recv 两个方向）
     */
    void parse(const std::string &str) override;
    /// @return "<direction> <rid1>;<rid2>;..."
    std::string toString() const override;
    /// @return rid 列表为空时返回 true，表示没有 simulcast
    bool empty() const { return rids.empty(); }
    /// 方向，"send" 或 "recv"（从写这份 SDP 的一端看）
    std::string direction;
    /// 各层 rid，顺序与 SDP 中一致
    std::vector<std::string> rids;
};

/**
 * @brief a=rid 属性（RFC 8851），定义一个 RTP stream id 及其方向。
 *
 * 示例：`a=rid:h send`。rid 的值会出现在 RTP 头扩展 sdes:rtp-stream-id 中，接收端据此区分 simulcast 的各层。
 * RFC 8851 中方向之后的 pt=/max-width= 等限制参数这里会被忽略。
 */
class SdpAttrRid : public SdpItem {
public:
    /**
     * @brief 解析 "<rid> <direction> [restrictions]"
     * @param str 例如 "h send"
     * @note 少于 2 个字段时抛出异常
     */
    void parse(const std::string &str) override;
    /// @return "<rid> <direction>"
    std::string toString() const override;
    /// @return "rid"
    const char *getKey() const override { return "rid"; }
    /// 方向，"send" 或 "recv"；RtcSession::loadFrom() 要求它与 a=simulcast 的方向一致
    std::string direction;
    /// rid 标识，例如 "h"、"m"、"l"
    std::string rid;
};

/**
 * @brief SDP 中"一段"的文本层容器：会话级（m= 之前）或一个媒体级（从某个 m= 到下一个 m= 之前）。
 *
 * 按 SDP 原始顺序保存 SdpItem 列表，提供按 key / 属性名查找的接口。所有查找都是线性遍历，
 * key 和属性名都不区分大小写；对 'a' 加属性名的查找，返回的是 SdpAttr::detail 而不是 SdpAttr 外壳。
 * 由 RtcSessionSdp::parse() 解析时创建，或由 RtcSession::toRtcSessionSdp() 生成时创建，按值保存。
 * 拷贝时只复制 shared_ptr，条目对象本身是共享的。
 */
class RtcSdpBase {
public:
    /**
     * @brief 在末尾追加一个条目（v=、o=、m=、c= 等非 a= 行）
     * @param item 条目对象
     */
    void addItem(SdpItem::Ptr item) { items.push_back(std::move(item)); }
    /**
     * @brief 在末尾追加一个 a= 属性：自动套上 SdpAttr 外壳
     * @param attr 具体的属性对象（如 SdpAttrRtpMap），成为 SdpAttr::detail
     */
    void addAttr(SdpItem::Ptr attr) {
        auto item = std::make_shared<SdpAttr>();
        item->detail = std::move(attr);
        items.push_back(std::move(item));
    }

    virtual ~RtcSdpBase() = default;
    /**
     * @brief 按顺序输出全部条目
     * @return 多行 "<key>=<value>\r\n" 文本（SDP 规定行尾为 CRLF）
     */
    virtual std::string toString() const;
    /**
     * @brief 原地裁剪成 RTSP 能接受的 SDP（供 RtcSession::toRtspSdp() 使用）
     *
     * 只保留 v/o/s/i/t/c/b 行、m 行（proto 改为 "RTP/AVP"）以及 a=rtpmap / a=fmtp / a=extmap，
     * 其它条目（ICE、DTLS、ssrc、rtcp-fb、group 等）全部删除。
     */
    void toRtsp();

    /**
     * @brief 查找本段中的方向属性（a=sendonly/recvonly/sendrecv/inactive）
     * @return 第一个方向属性对应的值；没有时返回 RtpDirection::invalid
     */
    RtpDirection getDirection() const;

    /**
     * @brief 查找第一个匹配的条目，并按值拷贝成指定类型
     * @tparam cls  期望的条目类型，如 SdpOrigin、SdpAttrFingerprint
     * @param key      行 type 字符，如 'o'、'a'
     * @param attr_key key 为 'a' 时的属性名，如 "fingerprint"；为 nullptr 时直接匹配 key
     * @return 找到且类型匹配时返回其拷贝；找不到或类型不匹配时返回默认构造的 cls()
     * @note 调用方无法区分"没找到"和"找到了默认值"，需要时请用各类型的 empty() 判断
     */
    template <typename cls>
    cls getItemClass(char key, const char *attr_key = nullptr) const {
        auto item = std::dynamic_pointer_cast<cls>(getItem(key, attr_key));
        if (!item) {
            return cls();
        }
        return *item;
    }

    /**
     * @brief 查找第一个匹配的条目，返回它的值文本
     * @param key      行 type 字符
     * @param attr_key key 为 'a' 时的属性名；为 nullptr 时直接匹配 key
     * @return 条目的 toString() 结果；找不到时返回空串
     */
    std::string getStringItem(char key, const char *attr_key = nullptr) const {
        auto item = getItem(key, attr_key);
        if (!item) {
            return "";
        }
        return item->toString();
    }

    /**
     * @brief 查找第一个匹配的条目
     * @param key      行 type 字符
     * @param attr_key key 为 'a' 时的属性名；为 nullptr 时返回第一个 key 匹配的条目本身
     * @return 找到时：attr_key 为空返回条目本身，否则返回 SdpAttr::detail；找不到返回空指针。
     *         常用 `getItem('a', "rtcp-mux").operator bool()` 判断某个无值属性是否存在
     */
    SdpItem::Ptr getItem(char key, const char *attr_key = nullptr) const;

    /**
     * @brief 查找全部匹配的条目，并按值拷贝成指定类型
     * @tparam cls  期望的条目类型，如 SdpAttrSSRC、SdpAttrCandidate
     * @param key_c    行 type 字符
     * @param attr_key key 为 'a' 时的属性名；为 nullptr 时直接匹配 key_c
     * @return 按 SDP 原始顺序排列的拷贝列表；类型不匹配的条目会被跳过；没有时返回空列表
     */
    template <typename cls>
    std::vector<cls> getAllItem(char key_c, const char *attr_key = nullptr) const {
        std::vector<cls> ret;
        std::string key(1, key_c);
        for (auto item : items) {
            if (strcasecmp(item->getKey(), key.data()) == 0) {
                if (!attr_key) {
                    // 不按属性名过滤：条目本身就是要找的类型
                    auto c = std::dynamic_pointer_cast<cls>(item);
                    if (c) {
                        ret.emplace_back(*c);
                    }
                } else {
                    // 按属性名过滤：先拆开 SdpAttr 外壳，再比较 detail 的属性名
                    auto attr = std::dynamic_pointer_cast<SdpAttr>(item);
                    if (attr && !strcasecmp(attr->detail->getKey(), attr_key)) {
                        auto c = std::dynamic_pointer_cast<cls>(attr->detail);
                        if (c) {
                            ret.emplace_back(*c);
                        }
                    }
                }
            }
        }
        return ret;
    }

private:
    /// 本段的全部条目，保持 SDP 原始顺序；a= 属性以 SdpAttr 外壳保存
    std::vector<SdpItem::Ptr> items;
};

/**
 * @brief 整份 SDP 的文本层表示：自身（继承的 RtcSdpBase）保存会话级条目，medias 保存各媒体段。
 *
 * 作为 RtcSession 的中间格式：
 * - RtcSession::loadFrom() 先用 parse() 解析文本，再读出语义字段；
 * - RtcSession::toRtcSessionSdp() 先构建本对象，再用 toString() 输出文本。
 * 下面的 getXxx() 都是对会话级条目的便捷查询。
 */
class RtcSessionSdp : public RtcSdpBase {
public:
    /// 智能指针类型
    using Ptr = std::shared_ptr<RtcSessionSdp>;
    /// @return v= 的值（SDP 版本，固定应为 0）；不存在时 atoi("") 得到 0
    int getVersion() const;
    /// @return o= 行；不存在时返回默认构造的 SdpOrigin（session_id 为空）
    SdpOrigin getOrigin() const;
    /// @return s= 的值；不存在时为空串
    std::string getSessionName() const;
    /// @return 会话级 i= 的值；不存在时为空串
    std::string getSessionInfo() const;
    /// @return t= 行；不存在时为 "0 0"
    SdpTime getSessionTime() const;
    /// @return 会话级 c= 行；不存在时为默认的 "IN IP4 0.0.0.0"
    SdpConnection getConnection() const;
    /// @return 会话级 b= 行；不存在时 bandwidth 为 0
    SdpBandwidth getBandwidth() const;

    /// @return u= 的值（URI）；不存在时为空串
    std::string getUri() const;
    /// @return e= 的值（邮箱）；不存在时为空串
    std::string getEmail() const;
    /// @return p= 的值（电话）；不存在时为空串
    std::string getPhone() const;
    /// @return z= 的值（时区调整）；不存在时为空串
    std::string getTimeZone() const;
    /// @return k= 的值（加密密钥，RFC 8866 已废弃）；不存在时为空串
    std::string getEncryptKey() const;
    /// @return r= 的值（重复时间）；不存在时为空串
    std::string getRepeatTimes() const;

    /// 各媒体段，顺序与 SDP 中 m= 行的顺序一致；每段的第一个条目就是它的 m= 行
    std::vector<RtcSdpBase> medias;
    /**
     * @brief 解析完整的 SDP 文本，追加到本对象（不会先清空已有内容）
     * @param str SDP 文本，行尾可以是 CRLF 或 LF
     * @note 第一个 m= 之前的行作为会话级条目，之后的行归入最近一个 m= 所在的媒体段；
     *       同一段内完全相同的重复行只保留第一次出现的；任意一行解析失败都会抛出异常
     */
    void parse(const std::string &str);
    /// @return 先输出会话级条目，再依次输出各媒体段，行尾为 CRLF
    std::string toString() const override;
};

//////////////////////////////////////////////////////////////////

// ssrc相关信息  [AUTO-TRANSLATED:954c641d]
// ssrc related information
/**
 * @brief 一路 RTP 流（及其 rtx 重传流）的 SSRC 信息，由多条 a=ssrc 和 a=ssrc-group:FID 合并而来。
 *
 * 解析远端 SDP 时由 RtcSession::loadFrom() 生成；本端 answer 中的 RtcSSRC 由
 * WebRtcTransportImp::onCheckAnswer() 填写（发送方向），或者在双向时直接复制 offer 中的值。
 */
class RtcSSRC {
public:
    /// 原始 RTP 流的 SSRC；0 表示未指定
    uint32_t ssrc { 0 };
    /// 对应 rtx 重传流的 SSRC（来自 a=ssrc-group:FID 的第 2 个 SSRC）；0 表示没有 rtx
    uint32_t rtx_ssrc { 0 };
    /// RTCP CNAME（a=ssrc:<ssrc> cname:xxx），RFC 5576 要求每个 SSRC 都要有
    std::string cname;
    /// a=ssrc:<ssrc> msid:<stream id> <track id>
    std::string msid;
    /// a=ssrc:<ssrc> mslabel:<stream id>（旧版 Chrome 的私有属性）
    std::string mslabel;
    /// a=ssrc:<ssrc> label:<track id>（旧版 Chrome 的私有属性）
    std::string label;

    /// @return ssrc 为 0 且 cname 为空时返回 true，表示没有有效信息
    bool empty() const { return ssrc == 0 && cname.empty(); }
};

// rtc传输编码方案  [AUTO-TRANSLATED:8b911508]
// rtc transmission encoding scheme
/**
 * @brief 一个 payload type 的完整编码方案，由同一 pt 的 a=rtpmap、a=fmtp、a=rtcp-fb 合并而来。
 *
 * RtcMedia::plan 中的顺序就是 m= 行 fmt 列表的顺序，也就是编码偏好顺序。在 ZLM 生成的 answer 中，
 * plan[0] 是最终选中的主编码，后面跟随与之关联的 rtx / red / ulpfec 方案。
 */
class RtcCodecPlan {
public:
    /// 智能指针类型（RtcConfigure 保存 RTSP 源的编码方案时使用）
    using Ptr = std::shared_ptr<RtcCodecPlan>;
    /// RTP payload type，0~127
    uint8_t pt;
    /// 编码名，如 "H264"、"opus"、"rtx"；可以用 getCodecId() 转换为 CodecId
    std::string codec;
    /// 时钟频率，单位 Hz
    uint32_t sample_rate;
    // 音频时有效  [AUTO-TRANSLATED:5b230fc8]
    // Valid for audio
    uint32_t channel = 0;
    // rtcp反馈  [AUTO-TRANSLATED:580378bd]
    // RTCP feedback
    std::set<std::string> rtcp_fb;
    /// fmtp 参数表，key 不区分大小写，例如 rtx 的 "apt"（关联的原始 pt）、H264 的 "profile-level-id"
    std::map<std::string /*key*/, std::string /*value*/, StrCaseCompare> fmtp;

    /**
     * @brief 按 key 查询 fmtp 参数（不区分大小写）
     * @param key 参数名，如 "apt"
     * @return 参数值；不存在时返回空串
     */
    std::string getFmtp(const char *key) const;
};

// rtc 媒体描述  [AUTO-TRANSLATED:b1711a11]
// RTC media description
/**
 * @brief 一个 m-line（m-section）的语义层表示。
 *
 * 由 RtcSession::loadFrom() 从远端 SDP 解析得到，或者由 RtcConfigure 在生成 offer/answer 时构造。
 * 字段按功能分组，分组标题见下方的分隔注释。WebRtcTransportImp::onStartWebRTC() 根据 answer 中的 RtcMedia
 * 建立 SSRC/pt 到 MediaTrack 的映射。
 * 对于 type 为 TrackApplication（datachannel）的 m-line，loadFrom() 只读取 ICE/DTLS/sctp 相关字段，
 * 方向、rtcp、extmap、ssrc、plan 等 RTP 字段保持默认值。
 */
class RtcMedia {
public:
    /// 媒体类型：TrackVideo / TrackAudio / TrackApplication
    TrackType type { TrackType::TrackInvalid };
    /// a=mid 的值；BUNDLE 分组和 offer/answer 对应 m-line 都靠它
    std::string mid;
    /// m= 行的端口；9 为占位值，0 表示拒绝该 m-line 或 bundle-only
    uint16_t port { 0 };
    /// 媒体级 c= 行
    SdpConnection addr;
    /// 媒体级 b= 行；生成 SDP 时只对非音频 m-line 输出
    SdpBandwidth bandwidth;
    /// m= 行的传输协议，如 "UDP/TLS/RTP/SAVPF"
    std::string proto;
    /// 媒体方向；datachannel 为 invalid
    RtpDirection direction { RtpDirection::invalid };
    /// 编码方案列表，顺序与 m= 行的 fmt 列表一致
    std::vector<RtcCodecPlan> plan;

    //////// rtp ////////
    /// 非 simulcast 时的 RTP 流（含 rtx）。有 a=ssrc-group:FID 时只包含 FID 组的原始流；
    /// 否则按 SDP 顺序包含每个带 cname 的 SSRC。非 simulcast 场景最多 1 个
    std::vector<RtcSSRC> rtp_rtx_ssrc;

    //////// simulcast ////////
    /// simulcast 各层的 SSRC。有 a=ssrc-group:SIM 时按 SIM 组顺序取；只有 a=simulcast 时直接复制 rtp_rtx_ssrc
    std::vector<RtcSSRC> rtp_ssrc_sim;
    /// simulcast 各层的 rid（来自 a=simulcast），至少 2 个才算有效
    std::vector<std::string> rtp_rids;

    ////////  rtcp  ////////
    /// 是否有 a=rtcp-mux（RFC 5761，RTP 与 RTCP 共用端口）；ZLM 要求音视频 m-line 必须开启
    bool rtcp_mux { false };
    /// 是否有 a=rtcp-rsize（RFC 5506，允许 Reduced-Size RTCP）
    bool rtcp_rsize { false };
    /// a=rtcp 指定的 RTCP 地址；port 为 0 时生成 SDP 不输出
    SdpAttrRtcp rtcp_addr;

    //////// bundle ////////
    /// 是否有 a=bundle-only（RFC 8843 §6）：该 m-line 只能在 BUNDLE 中使用，offer 中端口可能为 0
    bool bundle_only { false };

    //////// ice ////////
    /// a=ice-options 中是否有 trickle
    bool ice_trickle { false };
    /// 是否有 a=ice-lite（RFC 8445 §2.5，lite 实现只回应连通性检查、不主动发起）。只读取媒体级属性
    bool ice_lite { false };
    /// a=ice-options 中是否有 renomination
    bool ice_renomination { false };
    /// a=ice-ufrag 的值。只读取媒体级属性
    std::string ice_ufrag;
    /// a=ice-pwd 的值。只读取媒体级属性
    std::string ice_pwd;
    /// 该 m-line 的 ICE candidate 列表
    std::vector<SdpAttrCandidate> candidate;

    //////// dtls ////////
    /// a=setup 对应的 DTLS 角色；SDP 中没有 a=setup 时解析结果为 actpass（见 SdpAttrSetup）
    DtlsRole role { DtlsRole::invalid };
    /// DTLS 证书指纹；媒体级没有时取会话级的
    SdpAttrFingerprint fingerprint;

    //////// extmap ////////
    /// RTP 头扩展映射（a=extmap），顺序与 SDP 一致
    std::vector<SdpAttrExtmap> extmap;

    //////// sctp ////////////
    /// 旧式 a=sctpmap（只用于 datachannel）
    SdpAttrSctpMap sctpmap;
    /// 新式 a=sctp-port 的值（RFC 8841，只用于 datachannel）；0 表示没有
    uint32_t sctp_port { 0 };

    /**
     * @brief 校验本 m-line 是否满足 ZLM 的要求，不满足时抛出异常
     *
     * 要求：type、mid、proto 不为空；音视频 m-line 必须有方向、至少一个 plan、开启 rtcp-mux；
     * 非 simulcast 且方向为 sendonly/sendrecv（写这份 SDP 的一端要发送 RTP）时，必须带有 SSRC。
     */
    void checkValid() const;
    /**
     * @brief 按 payload type 查找编码方案
     * @param pt payload type
     * @return 找到返回指向 plan 元素的指针（生命周期跟随本对象），否则返回 nullptr
     */
    const RtcCodecPlan *getPlan(uint8_t pt) const;
    /**
     * @brief 按编码名查找第一个编码方案（不区分大小写）
     * @param codec 编码名，如 "rtx"、"H264"
     * @return 找到返回指针，否则返回 nullptr
     */
    const RtcCodecPlan *getPlan(const char *codec) const;
    /**
     * @brief 查找与指定原始 pt 关联的 rtx 方案（编码名为 rtx，且 fmtp 中 apt == pt，RFC 4588 §8.6）
     * @param pt 原始编码的 payload type
     * @return 找到返回 rtx 方案的指针，否则返回 nullptr（表示该编码不支持 rtx 重传）
     */
    const RtcCodecPlan *getRelatedRtxPlan(uint8_t pt) const;
    /// @return 第一个 RTP 流的 SSRC；rtp_rtx_ssrc 为空时返回 0
    uint32_t getRtpSSRC() const;
    /// @return 第一个 RTP 流对应的 rtx SSRC；没有时返回 0
    uint32_t getRtxSSRC() const;
    /// @return rtp_rids 或 rtp_ssrc_sim 任一非空时返回 true
    bool supportSimulcast() const;
};

/**
 * @brief 整份 SDP 的语义层表示，WebRTC 模块对外使用的主要 SDP 类型。
 *
 * - 解析：loadFrom() 把 SDP 文本解析成本对象，checkValid() 校验 ZLM 的约束。
 * - 生成：由 RtcConfigure::createOffer() / createAnswer() 构造，toString() 输出 SDP 文本。
 * - 生命周期：WebRtcTransport 用 shared_ptr 持有 _offer_sdp 和 _answer_sdp，生存期与 transport 相同。
 * - 线程模型：没有内部锁，由持有它的 WebRtcTransport 保证访问不冲突。
 */
class RtcSession {
public:
    /// 智能指针类型
    using Ptr = std::shared_ptr<RtcSession>;

    /// v= 的值，checkValid() 要求为 0
    uint32_t version;
    /// o= 行
    SdpOrigin origin;
    /// s= 的值，通常为 "-"
    std::string session_name;
    /// 会话级 i= 的值，可以为空
    std::string session_info;
    /// t= 行，通常为 "0 0"
    SdpTime time;
    /// 会话级 c= 行
    SdpConnection connection;
    /// a=msid-semantic
    SdpAttrMsidSemantic msid_semantic;
    /// 各 m-line，顺序与 SDP 一致；answer 的 m-line 顺序和数量应当与 offer 一致（RFC 3264 §6）
    std::vector<RtcMedia> media;
    /// a=group（通常为 BUNDLE）
    SdpAttrGroup group;

    /**
     * @brief 解析 SDP 文本，追加 m-line 并覆盖会话级字段
     * @param sdp SDP 文本
     * @note 语法错误或违反 ZLM 约束（例如同一 pt 有多条 a=rtpmap、FID 组的 SSRC 没有对应的 a=ssrc、
     *       非 simulcast 却有多组 SSRC）时抛出异常；调用方应使用新构造的对象
     */
    void loadFrom(const std::string &sdp);
    /**
     * @brief 校验整份 SDP 是否满足 ZLM 的要求，不满足时抛出异常
     *
     * 要求：version 为 0；o=、s=、a=msid-semantic 存在；至少一个 m-line；使用 BUNDLE 分组且组内 mid 数
     * 不超过 m-line 数；每个 m-line 都通过 RtcMedia::checkValid()；至少有一个活跃的 m-line
     * （datachannel，或方向不是 inactive）。
     */
    void checkValid() const;
    /**
     * @brief 生成 WebRTC SDP 文本
     * @return SDP 文本，行尾为 CRLF
     */
    std::string toString() const;
    /**
     * @brief 把 WebRTC SDP（通常是推流 answer）转换为 RTSP SDP，供 RtspMediaSource 使用
     *
     * 只保留方向不为 inactive 的音视频 m-line，每个 m-line 只保留第一个编码方案（plan[0]），
     * extmap 方向统一改为 sendrecv，proto 改为 RTP/AVP，并追加 a=control:trackID=N（N 从 0 开始）。
     * @return RTSP SDP 文本
     * @note 没有可用的音视频 m-line 时抛出异常
     */
    std::string toRtspSdp() const;
    /**
     * @brief 按媒体类型查找第一个 m-line
     * @param type 媒体类型
     * @return 找到返回指针（生命周期跟随本对象），否则返回 nullptr
     */
    const RtcMedia *getMedia(TrackType type) const;
    // 根据mid查找mline，支持单PeerConnection多条同类型mline
    /**
     * @param mid a=mid 的值
     * @return mid 完全相等的 m-line 指针；找不到返回 nullptr（不会退回到按类型查找）
     */
    const RtcMedia *getMediaByMid(const std::string &mid) const;
    /**
     * @brief 判断指定类型的第一个 m-line 的主编码（plan[0]）是否支持某种 rtcp-fb
     * @param name rtcp-fb 类型字符串，如 SdpConst::kRembRtcpFb
     * @param type 媒体类型，默认视频
     * @return 支持返回 true；没有该类型的 m-line 时返回 false
     * @warning 没有检查 plan 是否为空，plan 为空时访问 plan[0] 是未定义行为；
     *          经过 checkValid() 的音视频 m-line 的 plan 不会为空
     */
    bool supportRtcpFb(const std::string &name, TrackType type = TrackType::TrackVideo) const;
    /// @return 任一 m-line 支持 simulcast 时返回 true
    bool supportSimulcast() const;
    /// @return 只有一个 m-line 且为 datachannel（TrackApplication）时返回 true
    bool isOnlyDatachannel() const;

private:
    /**
     * @brief 把语义层转换回文本层，供 toString() / toRtspSdp() 使用
     * @return 新建的 RtcSessionSdp，与本对象不共享条目
     */
    RtcSessionSdp::Ptr toRtcSessionSdp() const;
};

/**
 * @brief 本端 SDP 能力配置和 offer/answer 协商器。
 *
 * 典型用法（见 WebRtcTransport::getAnswerSdp / createOfferSdp）：
 * 1. 在栈上构造一个 RtcConfigure；
 * 2. onRtcConfigure() 中调用 setDefaultSetting() 设置 ICE ufrag/pwd、DTLS 指纹和默认能力，
 *    再按需调用 enableTWCC() / enableREMB() / addCandidate()；
 *    播放 RTSP 源时由 WebRtcPlayer / WebRtcTalk 调用 setPlayRtspInfo() 把编码限定为源流的编码；
 * 3. 调用 createAnswer(offer) 或 createOffer() 得到 RtcSession。
 * 对象只在一次协商中使用，协商完即销毁；没有内部锁。
 */
class RtcConfigure {
public:
    /// 智能指针类型
    using Ptr = std::shared_ptr<RtcConfigure>;
    /**
     * @brief 某一类媒体（音频、视频或 datachannel）的本端能力配置。
     *
     * 默认值由 setDefaultSetting(TrackType) 填写；成员在调用它之前没有初始化。
     */
    class RtcTrackConfigure {
    public:
        /// 是否支持 rtcp-mux；默认 true。answer 中取 offer 与本值的"与"
        bool rtcp_mux;
        /// 是否支持 rtcp-rsize；默认 false。answer 中取 offer 与本值的"与"
        bool rtcp_rsize;
        /// 是否参与 BUNDLE；默认 true。addCandidate() 不指定类型时只把 candidate 加到 group_bundle 为 true 的类型
        bool group_bundle;
        /// 是否接受 offer 中与主编码关联的 rtx 方案；默认 true
        bool support_rtx;
        /// 是否接受 offer 中的 red 方案；默认只对音频为 true
        bool support_red;
        /// 是否接受 offer 中的 ulpfec 方案；默认 false
        bool support_ulpfec;
        /// 本端是否为 ICE lite 实现；默认 true（ZLM 作为服务端只做 lite ICE）
        bool ice_lite;
        /// 是否支持 trickle ICE；默认 true。answer 中取 offer 与本值的"与"
        bool ice_trickle;
        /// 是否支持 ICE renomination；默认 false。answer 中取 offer 与本值的"与"
        bool ice_renomination;
        /// 本端 ICE ufrag，由 setDefaultSetting(ufrag, pwd, ...) 设置
        std::string ice_ufrag;
        /// 本端 ICE pwd，由 setDefaultSetting(ufrag, pwd, ...) 设置
        std::string ice_pwd;

        /// 本端期望的媒体方向，用于和 offer 的方向协商（见 Sdp.cpp 的 matchDirection）
        RtpDirection direction { RtpDirection::invalid };
        /// 本端 DTLS 证书指纹
        SdpAttrFingerprint fingerprint;

        /// 本端支持的 rtcp-fb 类型；answer 中只保留 offer 主编码与本集合的交集
        std::set<std::string> rtcp_fb;
        /// 本端支持的 RTP 头扩展及方向；answer 中只保留双方都支持的扩展；offer 中直接用枚举值作为 extmap id
        std::map<RtpExtType, RtpDirection> extmap;
        /// 偏好编码列表，越靠前优先级越高；默认来自配置项 rtc.preferredCodecA / rtc.preferredCodecV
        std::vector<CodecId> preferred_codec;
        /// 本端 ICE candidate 列表
        std::vector<SdpAttrCandidate> candidate;

        /**
         * @brief 按媒体类型填写默认能力
         *
         * 所有类型都会重置 rtcp_mux 到 ice_renomination 这些 bool 开关；音频和视频还会覆盖
         * preferred_codec、rtcp_fb、extmap；TrackApplication 不修改这三项。
         * @param type TrackAudio / TrackVideo / TrackApplication
         * @note 音视频的偏好编码配置项解析后为空时抛出异常
         */
        void setDefaultSetting(TrackType type);
        /**
         * @brief 开启或关闭 transport-cc（TWCC）：同时增删 rtcp-fb "transport-cc" 和 transport_cc 头扩展
         * @param enable true 开启，false 关闭
         */
        void enableTWCC(bool enable = true);
        /**
         * @brief 开启或关闭 REMB：同时增删 rtcp-fb "goog-remb" 和 abs-send-time 头扩展
         * @param enable true 开启，false 关闭
         */
        void enableREMB(bool enable = true);
    };

    /// 视频能力配置
    RtcTrackConfigure video;
    /// 音频能力配置
    RtcTrackConfigure audio;
    /// datachannel 能力配置
    RtcTrackConfigure application;

    // 生成offer时各类型mline数量，用于单PeerConnection多mline场景(如视频会议预留mline)
    /// 生成 offer 时视频 m-line 的数量（个），小于 1 时按 1 处理
    int video_mline_count = 1;
    /// 生成 offer 时音频 m-line 的数量（个），小于 1 时按 1 处理
    int audio_mline_count = 1;

    /**
     * @brief 为音频、视频、datachannel 三类媒体填写默认能力，并统一设置 ICE/DTLS 参数和方向
     * @param ice_ufrag   本端 ICE ufrag
     * @param ice_pwd     本端 ICE pwd
     * @param direction   本端期望的方向（WebRtcTransport 默认传 sendrecv，由协商决定最终方向）
     * @param fingerprint 本端 DTLS 证书指纹
     */
    void setDefaultSetting(std::string ice_ufrag, std::string ice_pwd, RtpDirection direction, const SdpAttrFingerprint &fingerprint);
    /**
     * @brief 添加本端 ICE candidate
     * @param candidate candidate 信息
     * @param type      加到哪类媒体；默认 TrackInvalid 表示加到所有 group_bundle 为 true 的媒体类型
     */
    void addCandidate(const SdpAttrCandidate &candidate, TrackType type = TrackInvalid);

    /**
     * @brief 生成本端 offer（ZLM 作为 WebRTC 客户端拉流/推流时使用，见 WebRtcClient）
     *
     * 先视频后音频，各生成 video_mline_count / audio_mline_count 条 m-line（方向为 sendonly 且没有 RTSP
     * 源编码时跳过该类型）；mid 从 "0" 开始依次编号；所有端口不为 0 的 m-line 加入 BUNDLE 组。
     * @return 新建的 offer
     */
    std::shared_ptr<RtcSession> createOffer() const;
    /**
     * @brief 按 RFC 3264 对远端 offer 生成 answer
     *
     * 对 offer 的每个 m-line 调用 matchMedia()：按偏好编码和规格挑选一个编码，协商方向、rtcp-mux、
     * ICE 选项、extmap 和 rtcp-fb；挑不到合适的编码时仍生成该 m-line，但方向为 inactive。
     * offer 带 BUNDLE 分组时，answer 中端口不为 0 的 m-line 加入 BUNDLE 组。
     * @param offer 已解析并校验过的远端 offer
     * @return 新建的 answer；o=、s=、msid-semantic 直接复制自 offer
     */
    std::shared_ptr<RtcSession> createAnswer(const RtcSession &offer) const;

    /**
     * @brief 用 RTSP 源流的 SDP 限定协商结果（WebRTC 播放 RTSP/RTMP 等源流时使用）
     *
     * 音视频方向先都设为 inactive；源流中有视频/音频时，对应方向改为 sendonly，偏好编码只保留源流的编码，
     * 并记下源流的编码方案（第一个 plan），供 onCheckCodecProfile() / onSelectPlan() 匹配规格和 fmtp。
     * @param sdp 源流的 RTSP SDP 文本
     * @note 应在 setDefaultSetting() 之后调用，否则会被它覆盖；SDP 解析失败时抛出异常
     */
    void setPlayRtspInfo(const std::string &sdp);

    /**
     * @brief 开启或关闭 TWCC
     * @param enable true 开启，false 关闭
     * @param type   TrackAudio / TrackVideo 只改对应类型；其它值（默认）同时改音频和视频
     */
    void enableTWCC(bool enable = true, TrackType type = TrackInvalid);
    /**
     * @brief 开启或关闭 REMB
     * @param enable true 开启，false 关闭
     * @param type   TrackAudio / TrackVideo 只改对应类型；其它值（默认）同时改音频和视频
     */
    void enableREMB(bool enable = true, TrackType type = TrackInvalid);

private:
    /**
     * @brief 生成 offer 的全部 m-line（先视频后音频，datachannel 目前不生成）
     * @param ret 正在构造的 offer
     */
    void createMediaOffer(const std::shared_ptr<RtcSession> &ret) const;
    /**
     * @brief 生成 offer 中的一条 m-line 并追加到 ret->media
     * @param ret   正在构造的 offer
     * @param type  媒体类型
     * @param index m-line 序号，用作 mid
     */
    void createMediaOfferEach(const std::shared_ptr<RtcSession> &ret, TrackType type, int index) const;
    /**
     * @brief 为 offer 中的一条 m-line 生成对应的 answer m-line 并追加到 ret->media
     * @param ret   正在构造的 answer
     * @param media offer 中的 m-line
     * @note 媒体类型无法识别时直接返回，不生成 m-line
     */
    void matchMedia(const std::shared_ptr<RtcSession> &ret, const RtcMedia &media) const;
    /**
     * @brief 检查 offer 中某个编码方案的规格是否与 RTSP 源流一致
     * @param plan  offer 中的编码方案
     * @param codec 当前尝试的偏好编码
     * @return 一致或无需检查时返回 true；音频采样率/声道数不同、H264 profile-level-id 或
     *         H265 profile-id 不同时返回 false
     */
    bool onCheckCodecProfile(const RtcCodecPlan &plan, CodecId codec) const;
    /**
     * @brief 编码选定后按 RTSP 源流修正 answer 中该编码的 fmtp
     * @param plan  answer 中刚加入的编码方案（会被修改）
     * @param codec 选中的编码
     */
    void onSelectPlan(RtcCodecPlan &plan, CodecId codec) const;

private:
    /// RTSP 源流的视频编码方案（setPlayRtspInfo() 设置）；为空表示不是播放 RTSP 源的场景
    RtcCodecPlan::Ptr _rtsp_video_plan;
    /// RTSP 源流的音频编码方案（setPlayRtspInfo() 设置）；为空表示不是播放 RTSP 源的场景
    RtcCodecPlan::Ptr _rtsp_audio_plan;
};

/**
 * @brief SDP 中使用的常量字符串集合，只有静态成员，不能实例化。
 */
class SdpConst {
public:
    /// transport-cc 的 rtcp-fb 类型名："transport-cc"
    static std::string const kTWCCRtcpFb;
    /// REMB 的 rtcp-fb 类型名："goog-remb"
    static std::string const kRembRtcpFb;

private:
    SdpConst() = delete;
    ~SdpConst() = delete;
};

} // namespace mediakit

#endif // ZLMEDIAKIT_SDP_H
