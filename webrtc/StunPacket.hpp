/*
 * Copyright (c) 2016-present The ZLMediaKit project authors. All Rights Reserved.
 *
 * This file is part of ZLMediaKit(https://github.com/ZLMediaKit/ZLMediaKit).
 *
 * Use of this source code is governed by MIT-like license that can be found in the
 * LICENSE file in the root of the source tree. All contributing project authors
 * may be found in the AUTHORS file in the root of the source tree.
*/

#ifndef ZLMEDIAKIT_WEBRTC_STUN_PACKET_HPP
#define ZLMEDIAKIT_WEBRTC_STUN_PACKET_HPP

/**
 * @file StunPacket.hpp
 * @brief STUN/TURN 报文及其属性（attribute）的定义与编解码接口。
 *
 * 本文件是 zl WebRTC 模块中 ICE 子系统的“报文层”，只负责字节流和对象之间的互相转换，
 * 不包含任何 ICE/TURN 状态机逻辑：
 * - StunAttribute 及其派生类：STUN 属性（TLV 结构）的解析（loadFromData）与序列化（storeToData）；
 * - StunPacket：STUN 消息头（message type = class + method、magic cookie、transaction id）的编解码，
 *   MESSAGE-INTEGRITY（HMAC-SHA1）和 FINGERPRINT（CRC32 异或 0x5354554E）的生成与校验；
 * - BindingPacket、SuccessResponsePacket、ErrorResponsePacket 以及 TurnPacket 系列：
 *   常用请求/响应/指示（indication）的便捷构造类，只是预先填好了 class 和 method。
 *
 * 涉及的协议：
 * - RFC 8489（STUN，取代 RFC 5389）：消息头格式、属性格式、短期/长期凭证机制、FINGERPRINT；
 * - RFC 8445（ICE）：PRIORITY、USE-CANDIDATE、ICE-CONTROLLED、ICE-CONTROLLING 属性；
 * - RFC 5766 / RFC 8656（TURN）：ALLOCATE、REFRESH、CREATE-PERMISSION、CHANNEL-BIND 方法，
 *   SEND/DATA indication，以及 LIFETIME、XOR-PEER-ADDRESS、XOR-RELAYED-ADDRESS、
 *   REQUESTED-TRANSPORT、CHANNEL-NUMBER、DATA 等属性。
 *
 * 与其他文件的配合：
 * - IceTransport.hpp/.cpp（IceTransport、IceServer、IceAgent）：收到 UDP/TCP 数据后调用
 *   StunPacket::parse() 解析，构造请求/响应后调用 serialize()，再把 StunPacket 当作
 *   toolkit::Buffer 直接交给 socket 发送；
 * - IceSession.cpp：用 StunPacket::parse() 取出 USERNAME，按 ufrag 找到对应的 ICE 会话。
 *
 * 线程模型：本文件中的类都不加锁，也不保证线程安全；由调用方（IceTransport 等）在其所属
 * poller 线程中创建和使用。
 */

#include <string>
#include "Util/Byte.hpp"
#include "Network/Buffer.h"
#include "Network/sockutil.h"

namespace RTC {
// reference https://rcf-editor.org/rfc/rfc8489
// reference https://rcf-editor.org/rfc/rfc8656
// reference https://rcf-editor.org/rfc/rfc8445

////////////  Attribute //////////////////////////
// reference https://rcf-editor.org/rfc/rfc8489
/*
0                   1                   2                   3
0 1 2 3 4 5 6 7 8 9 0 1 2 3 4 5 6 7 8 9 0 1 2 3 4 5 6 7 8 9 0 1
+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+
|         Type                  |            Length             |
+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+
|                         Value (variable)                ....
+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+
        Figure 4: Format of STUN Attributes
        reference https://www.rfc-editor.org/rfc/rfc8489.html#section-14
*/
/**
 * @brief STUN 属性（attribute）的抽象基类，对应上图的 TLV 结构。
 *
 * 编码规则（RFC 8489 §14）：
 * - Type：16 bit 属性类型，见 StunAttribute::Type；
 * - Length：16 bit，只表示 Value 的实际字节数，不含 4 字节属性头，也不含 padding；
 * - Value：变长，整个属性按 4 字节对齐，不足部分补 0（padding 不计入 Length）。
 *
 * 职责与用法：
 * - 解析：StunPacket::loadAttrMessage() 按 Type 创建对应派生类对象，再调用 loadFromData()
 *   从原始报文中读取 Value；
 * - 序列化：StunPacket::serialize() 对每个属性调用 storeToData()，派生类先设置 _length，
 *   再调用 storeHeader() 分配并填充 _data（包含属性头和 padding），最后由 StunPacket
 *   把各属性的 data()/size() 按顺序拷进报文缓冲区。
 *
 * 生命周期：通过 shared_ptr（Ptr）由 StunPacket::_attribute_map 持有；同一个属性对象可能被
 * 多个 StunPacket 共享（例如 createSuccessResponse() 会把请求中的 REALM/NONCE 直接放进响应）。
 *
 * @note 当前所有派生类的 loadFromData() 都没有用 len 参数做越界检查，并且总是返回 true；
 *       长度检查只有 StunPacket::loadAttrMessage() 中“属性没有超出报文”这一层。
 */
class StunAttribute {
public:
    // Attribute type.
    /**
     * @brief STUN 属性类型码（IANA “STUN Attributes” 注册表）。
     *
     * 0x0000~0x7FFF 为 comprehension-required 区间：接收方不认识时，按 RFC 8489 应当处理失败；
     * 0x8000~0xFFFF 为 comprehension-optional 区间：不认识时可以忽略。
     * 标注 Reserved 的值是 RFC 3489 时代的旧属性，本实现不会生成也不会解析。
     */
    enum class Type : uint16_t {
        MAPPED_ADDRESS           = 0x0001, ///< MAPPED-ADDRESS：明文的反射地址，仅为兼容 RFC 3489 客户端；本实现只解析头部，不读取地址
        RESPONSE_ADDRESS         = 0x0002, // Reserved; was RESPONSE-ADDRESS prior to [RFC5389]
        CHANGE_REQUEST           = 0x0003, // Reserved; was CHANGE-REQUEST prior to [RFC5389]
        CHANGED_ADDRESS          = 0x0005, // Reserved; was CHANGED-ADDRESS prior to [RFC5389]
        USERNAME                 = 0x0006, ///< USERNAME：ICE 中为 “接收方 ufrag:发送方 ufrag”；TURN 长期凭证中为用户名
        /// PASSWORD：RFC 3489 的旧属性，已废弃。
        /// @warning RFC 3489 中 PASSWORD 的值是 0x0007，这里写成 0x0005，与 CHANGED_ADDRESS 重复，疑似笔误；目前没有代码使用它。
        PASSWORD                 = 0x0005, // Reserved; was PASSWORD prior to [RFC5389]
        MESSAGE_INTEGRITY        = 0x0008, ///< MESSAGE-INTEGRITY：20 字节 HMAC-SHA1，覆盖从消息头到本属性之前的全部内容
        ERROR_CODE               = 0x0009, ///< ERROR-CODE：错误响应中的错误码（Class*100 + Number）及原因短语
        UNKNOWN_ATTRIBUTES       = 0x000A, ///< UNKNOWN-ATTRIBUTES：420 错误响应中列出不认识的属性类型；本实现未支持
        REFLECTED_FROM           = 0x000B, // Reserved; was REFLECTED-FROM prior to [RFC5389]
        /// CHANNEL-NUMBER：TURN ChannelBind 使用的通道号（高 16 bit）+ 16 bit RFFU；RFC 5766 中通道号取值 0x4000~0x7FFF
        CHANNEL_NUMBER           = 0x000C, // [RFC5766]
        /// LIFETIME：TURN allocation 的剩余存活时间，单位秒；Refresh 请求中为 0 表示删除 allocation
        LIFETIME                 = 0x000D, // [RFC5766]
        /// BANDWIDTH：已废弃的 TURN 旧属性，本实现未使用
        BANDWIDTH                = 0x0010, // Reserved; [RFC5766]
        /// XOR-PEER-ADDRESS：TURN 中 peer 的传输地址，编码方式与 XOR-MAPPED-ADDRESS 相同
        XOR_PEER_ADDRESS         = 0x0012, // [RFC5766]
        /// DATA：Send/Data indication 中承载的应用层数据（原始字节）
        DATA                     = 0x0013, // [RFC5766]
        REALM                    = 0x0014, ///< REALM：长期凭证机制的域，参与 key = MD5(username:realm:password) 的计算
        NONCE                    = 0x0015, ///< NONCE：服务器下发的随机串，长期凭证机制中客户端需要原样带回
        /// XOR-RELAYED-ADDRESS：TURN 服务器在 Allocate 成功响应中返回的中继（relayed）传输地址
        XOR_RELAYED_ADDRESS      = 0x0016, // [RFC5766]
        /// EVEN-PORT：请求分配偶数端口（可选预留下一个端口）；本实现未支持
        EVEN_PORT                = 0x0018, // [RFC5766]
        /// REQUESTED-TRANSPORT：Allocate 请求中指定中继使用的传输协议，固定为 UDP(17)
        REQUESTED_TRANSPORT      = 0x0019, // [RFC5766]
        /// DONT-FRAGMENT：要求服务器发往 peer 时设置 DF 位；本实现未支持
        DONT_FRAGMENT            = 0x001A, // [RFC5766]
        MESSAGE_INTEGRITY_SHA256 = 0x001C, ///< MESSAGE-INTEGRITY-SHA256（RFC 8489）：HMAC-SHA256 版本的完整性校验；本实现未支持
        USERHASH                 = 0x001E, ///< USERHASH（RFC 8489）：用户名的 SHA-256 哈希，用于隐藏用户名；本实现未支持
        PASSWORD_ALGORITHM       = 0x001D, ///< PASSWORD-ALGORITHM（RFC 8489）：客户端选用的密码算法；本实现未支持
        XOR_MAPPED_ADDRESS       = 0x0020, ///< XOR-MAPPED-ADDRESS：Binding 成功响应中返回的请求方反射地址（XOR 编码）
        /// TIMER-VAL：已废弃，本实现未使用
        TIMER_VAL                = 0x0021, // Reserved; [RFC5766]
        /// RESERVATION-TOKEN：配合 EVEN-PORT 使用的端口预留令牌（8 字节）；本实现未支持
        RESERVATION_TOKEN        = 0x0022, // [RFC5766]
        PRIORITY                 = 0x0024, ///< PRIORITY（RFC 8445）：32 bit，发起连通性检查一方的 peer-reflexive candidate 优先级
        USE_CANDIDATE            = 0x0025, ///< USE-CANDIDATE（RFC 8445）：无 Value，controlling 方用它提名（nominate）候选对

        //Comprehension-optional range (0x8000-0xFFFF)
        PASSWORD_ALGORITHMS      = 0x8002, ///< PASSWORD-ALGORITHMS（RFC 8489）：服务器支持的密码算法列表；本实现未支持
        ALTERNATE_DOMAIN         = 0x8003, ///< ALTERNATE-DOMAIN（RFC 8489）：配合 ALTERNATE-SERVER 用于 TLS 校验的域名；本实现未支持
        SOFTWARE                 = 0x8022, ///< SOFTWARE：发送方软件描述，解析时直接跳过
        ALTERNATE_SERVER         = 0x8023, ///< ALTERNATE-SERVER：300 Try Alternate 中给出的备用服务器地址；本实现未支持
        FINGERPRINT              = 0x8028, ///< FINGERPRINT：CRC32(消息) ^ 0x5354554E，必须是报文的最后一个属性
        ICE_CONTROLLED           = 0x8029, ///< ICE-CONTROLLED（RFC 8445）：发送方为 controlled 角色，Value 为 64 bit tie-breaker
        ICE_CONTROLLING          = 0x802A, ///< ICE-CONTROLLING（RFC 8445）：发送方为 controlling 角色，Value 为 64 bit tie-breaker
        GOOG_NETWORK_INFO        = 0xC057, ///< GOOG-NETWORK-INFO：Chrome 私有扩展属性，解析时直接跳过
    };

    static const size_t ATTR_HEADER_SIZE = 4; ///< 属性头长度：Type(2 字节) + Length(2 字节)

    /**
     * @brief 判断属性是否属于 comprehension-required 区间（接收方必须能理解）。
     * @param data 指向属性头起始（即 Type 字段的第 1 个字节）
     * @param len  可读长度（当前实现未使用）
     * @return true 表示属于 comprehension-required，解析失败时应丢弃整个报文
     * @warning 实现是 (data[0] & 0xC0) == 0，即只把 0x0000~0x3FFF 视为 comprehension-required；
     *          按 RFC 8489 §18.3，0x4000~0x7FFF 也应属于该区间。
     */
    static bool isComprehensionRequired(const uint8_t *data, size_t len);

    using Ptr = std::shared_ptr<StunAttribute>; ///< 属性的共享指针，由 StunPacket::_attribute_map 持有

    /**
     * @brief 构造属性对象，只记录类型，_data 为空，需要在 loadFromData()/storeToData() 后才有内容。
     * @param type 属性类型
     */
    StunAttribute(StunAttribute::Type type) : _type(type) {}
    virtual ~StunAttribute() = default;

    /**
     * @brief 获取序列化/解析后的完整属性字节（含 4 字节属性头和末尾 padding）。
     * @return 指向 _data 的起始地址；尚未调用 storeToData()（或 loadFromData()，后者不会填充 _data）时为 nullptr
     */
    char *data() { return _data ? _data->data() : nullptr; }

    /**
     * @brief 获取属性 Value 部分的起始地址（跳过 4 字节属性头）。
     * @return Value 起始地址；_data 为空时为 nullptr
     */
    char *body() { return _data ? _data->data() + ATTR_HEADER_SIZE : nullptr; }

    /**
     * @brief 获取 storeToData() 生成的属性总字节数。
     * @return 4 + PadTo4Bytes(Length)；_data 为空时为 0
     */
    size_t size() const { return _data ? _data->size() : 0; }

    /**
     * @brief 获取属性类型。
     * @return 属性类型；派生的 XOR-RELAYED/XOR-MAPPED 地址类会在构造函数中改写为自身类型
     */
    Type type() const { return _type; }

    /**
     * @brief 从原始报文中解析本属性。
     * @param buf 指向属性头起始（Type 字段）
     * @param len 属性头 + Value 的字节数（4 + Length，不含 padding）
     * @return 解析成功返回 true；当前所有实现都直接返回 true
     * @note 解析结果保存在派生类成员中，不会填充 _data。
     */
    virtual bool loadFromData(const uint8_t *buf, size_t len) = 0;

    /**
     * @brief 把成员值序列化到 _data（含 4 字节属性头和 4 字节对齐 padding）。
     * @return 成功返回 true；当前所有实现都直接返回 true
     */
    virtual bool storeToData() = 0;
    // virtual std::string dump() = 0;

protected:
    /**
     * @brief 解析 4 字节属性头，写入 _type 和 _length。
     * @param buf 指向属性头起始
     * @return Value 的起始地址（buf + ATTR_HEADER_SIZE）
     */
    const uint8_t * loadHeader(const uint8_t *buf);

    /**
     * @brief 按当前的 _length 分配 _data 并写入属性头。
     *
     * 分配大小为 ATTR_HEADER_SIZE + PadTo4Bytes(_length)，整块清零，因此 padding 自动为 0。
     * @return Value 的起始地址，派生类从这里写入 Value
     * @note 调用前派生类必须先设置好 _length。
     */
    uint8_t * storeHeader();

protected:
    Type _type;                    ///< 属性类型
    uint16_t _length;              ///< Value 的实际长度（字节），不含属性头和 padding；即报文中的 Length 字段
    toolkit::BufferRaw::Ptr _data; ///< storeToData() 生成的完整属性字节（属性头 + Value + padding）
};

/*
0                   1                   2                   3
0 1 2 3 4 5 6 7 8 9 0 1 2 3 4 5 6 7 8 9 0 1 2 3 4 5 6 7 8 9 0 1
+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+
|0 0 0 0 0 0 0 0|    Family     |           Port                |
+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+
|                                                               |
|                 Address (32 bits or 128 bits)                 |
|                                                               |
+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+
        Figure 5: Format of MAPPED-ADDRESS Attribute
        reference https://www.rfc-editor.org/rfc/rfc8489.html#page-37
*/
/**
 * @brief MAPPED-ADDRESS 属性（明文地址，布局见上图），仅为兼容 RFC 3489 的旧客户端而保留。
 *
 * Family：0x01 表示 IPv4（Address 为 32 bit），0x02 表示 IPv6（Address 为 128 bit）。
 * @note 本实现只是占位：loadFromData() 只解析属性头，storeToData() 什么都不做（不会生成 _data）；
 *       因此不要把它加入需要 serialize() 的报文。zl 发送的 Binding 响应使用 XOR-MAPPED-ADDRESS。
 */
class StunAttrMappedAddress : public StunAttribute {
public:
    using Ptr = std::shared_ptr<StunAttrMappedAddress>; ///< 共享指针类型
    static constexpr Type TYPE = StunAttribute::Type::MAPPED_ADDRESS; ///< 本类对应的属性类型，供 StunPacket::getAttribute<T>() 查找
    StunAttrMappedAddress() : StunAttribute(TYPE) {};
    virtual ~StunAttrMappedAddress() = default;

    /// 只解析属性头（Type/Length），不读取地址内容；总是返回 true。
    bool loadFromData(const uint8_t *buf, size_t len) override;
    /// 空实现，不生成 _data；总是返回 true。
    bool storeToData() override;
    // std::string dump() override;
};

/**
 * @brief USERNAME 属性：变长 UTF-8 字符串，按 4 字节对齐补 0。
 *
 * @verbatim
 0                   1                   2                   3
 0 1 2 3 4 5 6 7 8 9 0 1 2 3 4 5 6 7 8 9 0 1 2 3 4 5 6 7 8 9 0 1
+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+
|      Type = 0x0006            |     Length (不含 padding)      |
+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+
|            Username (UTF-8, variable) ... | padding (0~3 字节) |
+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+
 @endverbatim
 *
 * 在 zl 中的含义：
 * - ICE Binding 请求（短期凭证，RFC 8445）：“接收方 ufrag:发送方 ufrag”；服务端校验时要求以
 *   “本端 ufrag:” 开头；IceSession 也用它（按 ufrag）定位所属的 ICE 会话；
 * - TURN 请求（长期凭证）：TURN 用户名，校验时要求与本端 ufrag 完全相等。
 */
class StunAttrUserName : public StunAttribute {
public:
    using Ptr = std::shared_ptr<StunAttrUserName>; ///< 共享指针类型
    static constexpr Type TYPE = StunAttribute::Type::USERNAME; ///< 本类对应的属性类型
    StunAttrUserName() : StunAttribute(TYPE) {};
    virtual ~StunAttrUserName() = default;

    /// 把 Value 中 Length 个字节原样复制到 _username；总是返回 true。
    bool loadFromData(const uint8_t *buf, size_t len) override;
    /// 以 _username 的长度作为 Length 序列化，自动补齐到 4 字节；总是返回 true。
    bool storeToData() override;
    // std::string dump() override;

    /**
     * @brief 设置用户名。
     * @param username 用户名，ICE 中通常为 “对端 ufrag:本端 ufrag”
     */
    void setUsername(std::string username) { _username = std::move(username); }

    /**
     * @brief 获取用户名。
     * @return 解析或设置的用户名（不含 padding）
     */
    const std::string& getUsername() const { return _username; }

private:
    std::string _username; ///< 用户名原始字节，长度即属性的 Length
};

/**
 * @brief MESSAGE-INTEGRITY 属性：20 字节 HMAC-SHA1（RFC 8489 §14.5）。
 *
 * @verbatim
 0                   1                   2                   3
 0 1 2 3 4 5 6 7 8 9 0 1 2 3 4 5 6 7 8 9 0 1 2 3 4 5 6 7 8 9 0 1
+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+
|      Type = 0x0008            |         Length = 20           |
+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+
|                                                               |
|                   HMAC-SHA1 (20 字节 / 160 bit)                |
|                                                               |
+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+
 @endverbatim
 *
 * HMAC 的输入为：从消息头开始，到本属性之前的所有字节；计算时消息头的 Length 字段必须
 * 改成“截止到本属性末尾”的长度（即不计入后面的 FINGERPRINT）。key 的取法：
 * - 短期凭证（ICE）：key = password；
 * - 长期凭证（TURN，报文中同时有 REALM 和 NONCE）：key = MD5(username ":" realm ":" password)。
 * 具体计算在 StunPacket::serialize() 与 StunPacket::checkAuthentication() 中完成。
 */
class StunAttrMessageIntegrity : public StunAttribute {
public:
    using Ptr = std::shared_ptr<StunAttrMessageIntegrity>; ///< 共享指针类型
    static constexpr Type TYPE = StunAttribute::Type::MESSAGE_INTEGRITY; ///< 本类对应的属性类型
    StunAttrMessageIntegrity() : StunAttribute(TYPE) {};
    virtual ~StunAttrMessageIntegrity() = default;

    /// 把 Value 中 Length 个字节（正常为 20）复制到 _hmac；总是返回 true。
    bool loadFromData(const uint8_t *buf, size_t len) override;
    /// 以 _hmac 的长度作为 Length 序列化；总是返回 true。
    bool storeToData() override;
    // std::string dump() override;

    /**
     * @brief 设置 HMAC 值。
     * @param hmac HMAC-SHA1 结果，应为 20 字节二进制串
     */
    void setHmac(std::string hmac) { _hmac = std::move(hmac); }

    /**
     * @brief 获取 HMAC 值。
     * @return 解析出的 HMAC 二进制串，用于和本地计算结果逐字节比较
     */
    const std::string &getHmac() const { return _hmac; }
private:
    std::string _hmac; ///< HMAC-SHA1 二进制值（20 字节）
};

/**
 * @brief ERROR-CODE 属性：错误响应中携带的错误码（RFC 8489 §14.8）。
 *
 * @verbatim
 0                   1                   2                   3
 0 1 2 3 4 5 6 7 8 9 0 1 2 3 4 5 6 7 8 9 0 1 2 3 4 5 6 7 8 9 0 1
+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+
|           Reserved, should be 0         |Class|     Number    |
+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+
|      Reason Phrase (variable)                                ..
+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+
 @endverbatim
 *
 * 错误码 = Class * 100 + Number，Class 取 3~6，Number 取 0~99。
 * @note 本实现序列化时只写 4 字节（Reserved + Class + Number），不写 Reason Phrase；
 *       解析时只读 Value 的第 3、4 字节，忽略 Reason Phrase。
 */
class StunAttrErrorCode : public StunAttribute {
public:
    using Ptr = std::shared_ptr<StunAttrErrorCode>; ///< 共享指针类型
    static constexpr Type TYPE = StunAttribute::Type::ERROR_CODE; ///< 本类对应的属性类型
    StunAttrErrorCode() : StunAttribute(TYPE) {};
    virtual ~StunAttrErrorCode() = default;

    /**
     * @brief STUN/TURN 错误码（RFC 8489 §14.8、RFC 5766/8656、RFC 8445）。
     */
    enum class Code : uint16_t {
        /// 无效值：StunPacket::getErrorCode() 在报文没有 ERROR-CODE 属性时返回它，不会出现在报文中
        Invalid                     = 0,   //
        TryAlternate                = 300, //尝试备用服务器
        BadRequest                  = 400, ///< 400 Bad Request：请求格式错误
        Unauthorized                = 401, ///< 401 Unauthorized：缺少或校验不过 MESSAGE-INTEGRITY；TURN 中会同时下发 REALM/NONCE
        /// 403 Forbidden（TURN：如不允许为该 peer 创建 permission）
        Forbidden                   = 403, //禁止
        /// 408 Request Timed Out：不在 RFC 8489 的错误码列表中；当前代码中没有使用
        RequestTimedOut             = 408, //请求超时(客户端认为此事务已经失败)
        UnknownAttribute            = 420, ///< 420 Unknown Attribute：存在不认识的 comprehension-required 属性
        AllocationMismatch          = 437, ///< 437 Allocation Mismatch（TURN）：五元组上已有/没有 allocation，与请求不符
        /// 438 Stale Nonce
        StaleNonce                  = 438, //NONCE 不再有效,客户端应使用响应中的NONCE重试
        /// 440 Address Family not Supported（TURN）
        AddressFamilyNotSupported   = 440, //不支持的协议簇
        /// 441 Wrong Credentials（TURN）：同一 allocation 上的后续请求使用了不同的凭证
        WrongCredentials            = 441, //凭据错误
        /// 442 Unsupported Transport Protocol（TURN）
        UnsupportedTransportAddress = 442, //不支持的传输地址
        /// 486 Allocation Quota Reached（TURN）
        AllocationQuotaReached      = 486, //alloction 达到上限,客户端应该至少等待一分钟后重新尝试创建
        /// 487 Role Conflict（ICE，RFC 8445）：双方角色冲突，按 tie-breaker 决定谁切换角色
        RoleConflict                = 487, //角色冲突
        /// 500 Server Error
        ServerError                 = 500, //服务器临时错误，客户端应重试
        /// 508 Insufficient Capacity（TURN）
        InsuficientCapacity         = 508, //容量不足,没有更多可用的中继传输地址
    };

    /// 从 Value 的第 3 字节（Class，含高位 Reserved）和第 4 字节（Number）还原 Class*100+Number；总是返回 true。
    bool loadFromData(const uint8_t *buf, size_t len) override;
    /// 固定 Length = 4：2 字节 Reserved(0) + Class(code/100) + Number(code%100)，不写 Reason Phrase；总是返回 true。
    bool storeToData() override;
    // std::string dump() override;

    /**
     * @brief 设置错误码。
     * @param error_code 错误码
     */
    void setErrorCode(Code error_code) { _error_code = error_code; }

    /**
     * @brief 获取错误码。
     * @return 错误码；可能是不在 Code 枚举中的数值（解析时直接强转）
     */
    Code getErrorCode() const { return _error_code; }
private:
    Code _error_code; ///< 错误码数值（Class*100 + Number），未初始化，使用前需 set 或 load
};

/**
 * @brief CHANNEL-NUMBER 属性（TURN，RFC 5766 §14.1）：ChannelBind 请求中要绑定的通道号。
 *
 * @verbatim
 0                   1                   2                   3
 0 1 2 3 4 5 6 7 8 9 0 1 2 3 4 5 6 7 8 9 0 1 2 3 4 5 6 7 8 9 0 1
+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+
|        Channel Number         |         RFFU = 0              |
+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+
 @endverbatim
 *
 * 绑定成功后，客户端与 TURN 服务器之间可用 4 字节头的 ChannelData 消息代替 Send/Data
 * indication 转发数据（ChannelData 的收发在 IceTransport.cpp 中实现）。
 */
class StunAttrChannelNumber : public StunAttribute {
public:
    using Ptr = std::shared_ptr<StunAttrChannelNumber>; ///< 共享指针类型
    static constexpr Type TYPE = StunAttribute::Type::CHANNEL_NUMBER; ///< 本类对应的属性类型
    StunAttrChannelNumber() : StunAttribute(TYPE) {};
    virtual ~StunAttrChannelNumber() = default;

    /// 读取 Value 前 2 字节（大端）作为通道号，忽略 RFFU；总是返回 true。
    bool loadFromData(const uint8_t *buf, size_t len) override;
    /// 固定 Length = 4：通道号(2 字节，大端) + RFFU(2 字节，填 0)；总是返回 true。
    bool storeToData() override;

    /**
     * @brief 设置通道号。
     * @param channel_number 通道号，RFC 5766 要求取值 0x4000~0x7FFF（本类不做校验）
     */
    void setChannelNumber(uint16_t channel_number) { _channel_number = channel_number; }

    /**
     * @brief 获取通道号。
     * @return 通道号（主机字节序）
     */
    uint16_t getChannelNumber() const { return _channel_number; }
private:
    uint16_t _channel_number; ///< 通道号（主机字节序），未初始化
};

/**
 * @brief LIFETIME 属性（TURN，RFC 5766 §14.2）：allocation 的存活时长。
 *
 * @verbatim
 0                   1                   2                   3
 0 1 2 3 4 5 6 7 8 9 0 1 2 3 4 5 6 7 8 9 0 1 2 3 4 5 6 7 8 9 0 1
+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+
|                         Lifetime (秒)                         |
+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+
 @endverbatim
 */
class StunAttrLifeTime : public StunAttribute {
public:
    using Ptr = std::shared_ptr<StunAttrLifeTime>; ///< 共享指针类型
    static constexpr Type TYPE = StunAttribute::Type::LIFETIME; ///< 本类对应的属性类型
    StunAttrLifeTime() : StunAttribute(TYPE) {};
    ~StunAttrLifeTime() = default;

    /// 读取 4 字节大端整数作为 lifetime；总是返回 true。
    bool loadFromData(const uint8_t *buf, size_t len) override;
    /// 固定 Length = 4，写入 4 字节大端 lifetime；总是返回 true。
    bool storeToData() override;
    // std::string dump() override;

    /**
     * @brief 设置存活时长。
     * @param lifetime 存活时长，单位秒；Refresh 请求中为 0 表示释放 allocation
     */
    void setLifetime(uint32_t lifetime) { _lifetime = lifetime; }

    /**
     * @brief 获取存活时长。
     * @return 存活时长，单位秒
     */
    uint32_t getLifetime() const { return _lifetime; }
private:
    uint32_t _lifetime; ///< allocation 存活时长，单位秒，未初始化
};

/*
0                   1                   2                   3
0 1 2 3 4 5 6 7 8 9 0 1 2 3 4 5 6 7 8 9 0 1 2 3 4 5 6 7 8 9 0 1
+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+
|0 0 0 0 0 0 0 0|    Family     |         X-Port                |
+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+
|                X-Address (Variable)
+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+
        Figure 6: Format of XOR-MAPPED-ADDRESS Attribute
        reference https://www.rfc-editor.org/rfc/rfc8489.html#page-38
*/
/**
 * @brief XOR 编码的传输地址属性，本类直接对应 XOR-PEER-ADDRESS（TURN），
 *        同时作为 XOR-RELAYED-ADDRESS、XOR-MAPPED-ADDRESS 的公共基类（布局见上图）。
 *
 * 编码规则（RFC 8489 §14.2）：
 * - 第 1 字节保留为 0；Family：0x01 = IPv4，0x02 = IPv6；
 * - X-Port = Port 异或 magic cookie 的高 16 bit（0x2112）；
 * - IPv4：X-Address = Address 异或 magic cookie（0x2112A442），Value 共 8 字节；
 * - IPv6：X-Address = Address 异或（magic cookie 拼接 12 字节 transaction id），Value 共 20 字节。
 * 之所以要 XOR，是为了防止某些 NAT/ALG 改写报文中出现的明文 IP 地址。
 *
 * 因为 IPv6 编解码依赖 transaction id，所以构造时必须传入所属报文的 transaction id。
 *
 * @warning 构造时保存的是 transaction id 的副本；如果之后所属报文调用了
 *          StunPacket::refreshTransactionId()（例如收到 401 后重发请求），
 *          这里的副本不会随之更新，IPv6 地址会用旧的 transaction id 编码。
 */
class StunAttrXorPeerAddress : public StunAttribute {
public:
    using Ptr = std::shared_ptr<StunAttrXorPeerAddress>; ///< 共享指针类型
    static constexpr Type TYPE = StunAttribute::Type::XOR_PEER_ADDRESS; ///< 本类对应的属性类型

    /**
     * @brief 构造 XOR 地址属性。
     * @param transaction_id 所属 STUN 报文的 12 字节 transaction id（IPv6 XOR 编解码用）
     */
    StunAttrXorPeerAddress(std::string transaction_id)
        : StunAttribute(TYPE)
        , _transaction_id(std::move(transaction_id)) {}
    virtual ~StunAttrXorPeerAddress() = default;

    /**
     * @brief 解析 XOR 地址到 _addr。
     * @note Family 为 0x01 时按 IPv4 解析，其他任何值都按 IPv6 解析；不检查 Length 是否足够 20 字节。
     * @return 总是返回 true
     */
    bool loadFromData(const uint8_t *buf, size_t len) override;

    /**
     * @brief 把 _addr 按 XOR 规则序列化。
     * @note IPv4 时 Length = 8，否则 Length = 20；ss_family 既不是 AF_INET 也不是 AF_INET6 时，
     *       会生成 20 字节全 0（Family 也为 0）的 Value。
     * @return 总是返回 true
     */
    bool storeToData() override;
    // std::string dump() override;

    /**
     * @brief 设置地址。
     * @param addr IPv4 或 IPv6 地址，端口为网络字节序（标准 sockaddr 约定）
     */
    void setAddr(const struct sockaddr_storage &addr) { _addr = addr; }

    /**
     * @brief 获取解析出的地址。
     * @return sockaddr_storage，端口为网络字节序
     */
    const struct sockaddr_storage& getAddr() const { return _addr; }

    /**
     * @brief 获取地址的字符串形式。
     * @return 点分十进制（IPv4）或冒号分隔（IPv6）的 IP 字符串
     */
    std::string getIp() const { return toolkit::SockUtil::inet_ntoa((struct sockaddr *)&_addr); }

    /**
     * @brief 获取端口。
     * @return 端口（主机字节序）
     */
    uint16_t getPort() const { return toolkit::SockUtil::inet_port((struct sockaddr *)&_addr); }

protected:
    struct sockaddr_storage _addr;  ///< 明文（已还原 XOR）地址，端口为网络字节序；setAddr() 或 loadFromData() 前未初始化
    std::string _transaction_id;    ///< 所属报文 transaction id 的副本（12 字节），用于 IPv6 地址的 XOR
};

/**
 * @brief DATA 属性（TURN，RFC 5766 §14.4）：Send/Data indication 中承载的应用数据。
 *
 * Value 为任意二进制数据，按 4 字节对齐补 0，Length 为数据实际长度。
 * @note 本类自己的数据成员叫 _data_content，基类的 _data 是序列化后的整个属性，二者不要混淆。
 */
class StunAttrData : public StunAttribute {
public:
    using Ptr = std::shared_ptr<StunAttrData>; ///< 共享指针类型
    static constexpr Type TYPE = StunAttribute::Type::DATA; ///< 本类对应的属性类型
    StunAttrData() : StunAttribute(TYPE) {};
    virtual ~StunAttrData() = default;

    /// 把 Value 中 Length 个字节复制到 _data_content；总是返回 true。
    bool loadFromData(const uint8_t *buf, size_t len) override;
    /// 以 _data_content 的长度作为 Length 序列化；总是返回 true。
    bool storeToData() override;

    /**
     * @brief 设置要承载的数据（移动语义）。
     * @param data 应用数据
     */
    void setData(std::string data) { _data_content = std::move(data); }

    /**
     * @brief 设置要承载的数据（拷贝）。
     * @param data 数据起始地址
     * @param size 数据长度（字节）
     */
    void setData(const char *data, int size) { _data_content.assign(data, size); }

    /**
     * @brief 获取承载的数据。
     * @return 应用数据（不含 padding）
     */
    const std::string &getData() const { return _data_content; }

private:
    std::string _data_content; ///< 承载的应用数据
};

/**
 * @brief REALM 属性：长期凭证机制中的域（RFC 8489 §14.9），UTF-8 字符串。
 *
 * TURN 服务器在 401 响应中下发 REALM 和 NONCE，客户端重发请求时原样带回，
 * 并用 MD5(username ":" realm ":" password) 作为 MESSAGE-INTEGRITY 的 key。
 */
class StunAttrRealm : public StunAttribute {
public:
    using Ptr = std::shared_ptr<StunAttrRealm>; ///< 共享指针类型
    static constexpr Type TYPE = StunAttribute::Type::REALM; ///< 本类对应的属性类型
    StunAttrRealm() : StunAttribute(TYPE) {};
    virtual ~StunAttrRealm() = default;

    /// 把 Value 中 Length 个字节复制到 _realm；总是返回 true。
    bool loadFromData(const uint8_t *buf, size_t len) override;
    /// 以 _realm 的长度作为 Length 序列化；总是返回 true。
    bool storeToData() override;
    // std::string dump() override;

    /**
     * @brief 设置域。
     * @param realm 域字符串
     */
    void setRealm(std::string realm) { _realm = std::move(realm); }

    /**
     * @brief 获取域。
     * @return 域字符串
     */
    const std::string &getRealm() const { return _realm; }
private:
    // 长度小于128字符
    std::string _realm; ///< 域字符串（RFC 8489：少于 128 个字符），本类不做长度校验
};

/**
 * @brief NONCE 属性：服务器下发的随机串（RFC 8489 §14.10），长期凭证机制中用于防重放。
 *
 * 客户端在后续请求中原样带回；服务器认为 NONCE 过期时返回 438 Stale Nonce。
 */
class StunAttrNonce : public StunAttribute {
public:
    using Ptr = std::shared_ptr<StunAttrNonce>; ///< 共享指针类型
    static constexpr Type TYPE = StunAttribute::Type::NONCE; ///< 本类对应的属性类型
    StunAttrNonce() : StunAttribute(TYPE) {};
    virtual ~StunAttrNonce() = default;

    /// 把 Value 中 Length 个字节复制到 _nonce；总是返回 true。
    bool loadFromData(const uint8_t *buf, size_t len) override;
    /// 以 _nonce 的长度作为 Length 序列化；总是返回 true。
    bool storeToData() override;
    // std::string dump() override;

    /**
     * @brief 设置 nonce。
     * @param nonce nonce 字符串
     */
    void setNonce(std::string nonce) { _nonce = std::move(nonce); }

    /**
     * @brief 获取 nonce。
     * @return nonce 字符串
     */
    const std::string& getNonce() const { return _nonce; }
private:
    // 长度小于128字符
    std::string _nonce; ///< nonce 字符串（RFC 8489：少于 128 个字符），本类不做长度校验
};

/**
 * @brief XOR-RELAYED-ADDRESS 属性（TURN，RFC 5766 §14.5）：Allocate 成功响应中返回的中继地址。
 *
 * 编码与 XOR-PEER-ADDRESS 完全相同，只是在构造函数中把 _type 改写为 XOR_RELAYED_ADDRESS。
 */
class StunAttrXorRelayedAddress : public StunAttrXorPeerAddress {
public:
    using Ptr = std::shared_ptr<StunAttrXorRelayedAddress>; ///< 共享指针类型
    static constexpr Type TYPE = StunAttribute::Type::XOR_RELAYED_ADDRESS; ///< 本类对应的属性类型（隐藏基类的 TYPE）

    /**
     * @brief 构造 XOR-RELAYED-ADDRESS 属性。
     * @param transaction_id 所属报文的 transaction id（IPv6 XOR 编解码用）
     */
    StunAttrXorRelayedAddress(std::string transaction_id) : StunAttrXorPeerAddress(std::move(transaction_id)) {
        _type = TYPE;
    }
    virtual ~StunAttrXorRelayedAddress() = default;
};

/**
 * @brief XOR-MAPPED-ADDRESS 属性（RFC 8489 §14.2）：Binding 成功响应中返回请求方的反射地址。
 *
 * 服务端（IceTransport::handleBindingRequest）把收到请求的源地址（经 TURN 中继时为 peer 地址）
 * 填进来；客户端（IceAgent）据此得到 server-reflexive candidate。
 * 编码与 XOR-PEER-ADDRESS 完全相同，只是在构造函数中把 _type 改写为 XOR_MAPPED_ADDRESS。
 */
class StunAttrXorMappedAddress : public StunAttrXorPeerAddress {
public:
    /// 共享指针类型。
    /// @note 这里定义成了 std::shared_ptr<StunAttrXorPeerAddress>（基类指针），与其他属性类的写法不一致。
    using Ptr = std::shared_ptr<StunAttrXorPeerAddress>;
    static constexpr Type TYPE = StunAttribute::Type::XOR_MAPPED_ADDRESS; ///< 本类对应的属性类型（隐藏基类的 TYPE）

    /**
     * @brief 构造 XOR-MAPPED-ADDRESS 属性。
     * @param transaction_id 所属报文的 transaction id（IPv6 XOR 编解码用）
     */
    StunAttrXorMappedAddress(std::string transaction_id) : StunAttrXorPeerAddress(std::move(transaction_id)) {
        _type = TYPE;
    }
    virtual ~StunAttrXorMappedAddress() = default;
};

/*
0                   1                   2                   3
0 1 2 3 4 5 6 7 8 9 0 1 2 3 4 5 6 7 8 9 0 1 2 3 4 5 6 7 8 9 0 1
+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+
|    Protocol   |                    RFFU                       |
+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+
        reference https://www.rfc-editor.org/rfc/rfc5766.html#section-14.7
*/
/**
 * @brief REQUESTED-TRANSPORT 属性（TURN，布局见上图）：Allocate 请求中指定中继地址使用的传输协议。
 *
 * Protocol 为 IP 协议号，RFC 5766 只允许 17（UDP）；后 3 字节 RFFU 必须为 0。
 * IceAgent::sendAllocateRequest() 发送 Allocate 时总会带上本属性。
 */
class StunAttrRequestedTransport : public StunAttribute {
public:
    using Ptr = std::shared_ptr<StunAttrRequestedTransport>; ///< 共享指针类型
    static constexpr Type TYPE = StunAttribute::Type::REQUESTED_TRANSPORT; ///< 本类对应的属性类型
    StunAttrRequestedTransport() : StunAttribute(TYPE) {};
    virtual ~StunAttrRequestedTransport() = default;

    /// 读取 Value 第 1 字节作为协议号，忽略 RFFU；总是返回 true。
    bool loadFromData(const uint8_t *buf, size_t len) override;
    /// 固定 Length = 4：协议号(1 字节) + RFFU(3 字节，填 0)；总是返回 true。
    bool storeToData() override;
    // std::string dump() override;

    /**
     * @brief 中继传输协议（IP 协议号）。
     */
    enum class Protocol : uint8_t {
        // This specification only allows the use of codepoint 17 (User Datagram Protocol).
        UDP = 0x11, ///< UDP，IP 协议号 17
    };

    /**
     * @brief 设置传输协议。
     * @param protocol 传输协议
     */
    void setProtocol(Protocol protocol) { _protocol = protocol; }

    /**
     * @brief 获取传输协议。
     * @return 传输协议；解析时直接强转，可能不是 UDP
     */
    Protocol getProtocol() const { return _protocol; }
private:
    Protocol _protocol = Protocol::UDP; ///< 传输协议，默认 UDP
};

/**
 * @brief PRIORITY 属性（ICE，RFC 8445）：连通性检查中由发起方携带的 32 bit 优先级。
 *
 * 取值为发起方若作为 peer-reflexive candidate 时应有的优先级；接收方发现新的
 * peer-reflexive candidate 时使用该值。
 * @verbatim
 0                   1                   2                   3
 0 1 2 3 4 5 6 7 8 9 0 1 2 3 4 5 6 7 8 9 0 1 2 3 4 5 6 7 8 9 0 1
+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+
|                       Priority (32 bit)                       |
+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+
 @endverbatim
 */
class StunAttrPriority : public StunAttribute {
public:
    using Ptr = std::shared_ptr<StunAttrPriority>; ///< 共享指针类型
    static constexpr Type TYPE = StunAttribute::Type::PRIORITY; ///< 本类对应的属性类型
    StunAttrPriority() : StunAttribute(TYPE) {};
    virtual ~StunAttrPriority() = default;

    /// 读取 4 字节大端整数作为优先级；总是返回 true。
    bool loadFromData(const uint8_t *buf, size_t len) override;
    /// 固定 Length = 4，写入 4 字节大端优先级；总是返回 true。
    bool storeToData() override;
    // std::string dump() override;

    /**
     * @brief 设置优先级。
     * @param priority 优先级；接口是 uint64_t，但存储为 uint32_t，高 32 bit 会被截断
     */
    void setPriority(uint64_t priority) { _priority = priority; }

    /**
     * @brief 获取优先级。
     * @return 32 bit 优先级（以 uint64_t 返回）
     */
    uint64_t getPriority() const { return _priority; }
private:
    uint32_t _priority; ///< 32 bit candidate 优先级，未初始化
};

/**
 * @brief USE-CANDIDATE 属性（ICE，RFC 8445）：无 Value（Length = 0）的标志属性。
 *
 * controlling 方在 Binding 请求中携带它，表示提名（nominate）该候选对作为最终选中的通路。
 */
class StunAttrUseCandidate : public StunAttribute {
public:
    using Ptr = std::shared_ptr<StunAttrUseCandidate>; ///< 共享指针类型
    static constexpr Type TYPE = StunAttribute::Type::USE_CANDIDATE; ///< 本类对应的属性类型
    StunAttrUseCandidate() : StunAttribute(TYPE) {};
    virtual ~StunAttrUseCandidate() = default;

    /// 只解析属性头；总是返回 true。
    bool loadFromData(const uint8_t *buf, size_t len) override;
    /// 只生成 4 字节属性头（Length = 0）；总是返回 true。
    bool storeToData() override;
    // std::string dump() override;
};

/**
 * @brief FINGERPRINT 属性（RFC 8489 §14.7）：用于把 STUN 报文与同一端口上的其他协议区分开。
 *
 * @verbatim
 0                   1                   2                   3
 0 1 2 3 4 5 6 7 8 9 0 1 2 3 4 5 6 7 8 9 0 1 2 3 4 5 6 7 8 9 0 1
+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+
|      Type = 0x8028            |         Length = 4            |
+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+
|          CRC-32(消息头 ~ FINGERPRINT 之前) ^ 0x5354554E         |
+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+
 @endverbatim
 *
 * 必须是报文中的最后一个属性；计算 CRC 时消息头 Length 字段已包含 FINGERPRINT 本身的 8 字节。
 * 0x5354554E 是 ASCII "STUN"。计算与校验在 StunPacket::serialize()/checkAuthentication() 中完成。
 */
class StunAttrFingerprint : public StunAttribute {
public:
    using Ptr = std::shared_ptr<StunAttrFingerprint>; ///< 共享指针类型
    static constexpr Type TYPE = StunAttribute::Type::FINGERPRINT; ///< 本类对应的属性类型
    StunAttrFingerprint() : StunAttribute(TYPE) {};
    virtual ~StunAttrFingerprint() = default;

    /// 读取 4 字节大端整数作为 fingerprint；总是返回 true。
    bool loadFromData(const uint8_t *buf, size_t len) override;
    /// 固定 Length = 4，写入 4 字节大端 fingerprint；总是返回 true。
    bool storeToData() override;
    // std::string dump() override;

    /**
     * @brief 设置 fingerprint。
     * @param fingerprint 已异或 0x5354554E 的 CRC32 值
     */
    void setFingerprint(uint32_t fingerprint) { _fingerprint = fingerprint; }

    /**
     * @brief 获取 fingerprint。
     * @return 报文中携带的 fingerprint 值（已异或 0x5354554E）
     */
    uint32_t getFingerprint() const { return _fingerprint; }
private:
    uint32_t _fingerprint; ///< CRC32 ^ 0x5354554E，未初始化
};

/**
 * @brief ICE-CONTROLLED 属性（ICE，RFC 8445）：表明发送方当前是 controlled 角色。
 *
 * Value 为 8 字节（64 bit）随机 tie-breaker；双方都认为自己是 controlled 时，
 * 按 tie-breaker 大小决定角色，冲突时以 487 Role Conflict 响应。
 */
class StunAttrIceControlled : public StunAttribute {
public:
    using Ptr = std::shared_ptr<StunAttrIceControlled>; ///< 共享指针类型
    static constexpr Type TYPE = StunAttribute::Type::ICE_CONTROLLED; ///< 本类对应的属性类型
    StunAttrIceControlled() : StunAttribute(TYPE) {};
    virtual ~StunAttrIceControlled() = default;

    /// 读取 8 字节大端整数作为 tie-breaker；总是返回 true。
    bool loadFromData(const uint8_t *buf, size_t len) override;
    /// 固定 Length = 8，写入 8 字节大端 tie-breaker；总是返回 true。
    bool storeToData() override;
    // std::string dump() override;

    /**
     * @brief 设置 tie-breaker。
     * @param tiebreaker 本端生成的 64 bit 随机数
     */
    void setTiebreaker(uint64_t tiebreaker) { _tiebreaker = tiebreaker; }

    /**
     * @brief 获取 tie-breaker。
     * @return 64 bit tie-breaker
     */
    uint64_t getTiebreaker() const { return _tiebreaker; }
private:
    uint64_t _tiebreaker = 0; // 8 bytes unsigned integer.
};

/**
 * @brief ICE-CONTROLLING 属性（ICE，RFC 8445）：表明发送方当前是 controlling 角色。
 *
 * Value 为 8 字节（64 bit）随机 tie-breaker；双方都认为自己是 controlling 时，
 * 按 tie-breaker 大小决定角色，冲突时以 487 Role Conflict 响应。
 */
class StunAttrIceControlling : public StunAttribute {
public:
    using Ptr = std::shared_ptr<StunAttrIceControlling>; ///< 共享指针类型
    static constexpr Type TYPE = StunAttribute::Type::ICE_CONTROLLING; ///< 本类对应的属性类型
    StunAttrIceControlling() : StunAttribute(TYPE) {};
    virtual ~StunAttrIceControlling() = default;

    /// 读取 8 字节大端整数作为 tie-breaker；总是返回 true。
    bool loadFromData(const uint8_t *buf, size_t len) override;
    /// 固定 Length = 8，写入 8 字节大端 tie-breaker；总是返回 true。
    bool storeToData() override;
    // std::string dump() override;

    /**
     * @brief 设置 tie-breaker。
     * @param tiebreaker 本端生成的 64 bit 随机数
     */
    void setTiebreaker(uint64_t tiebreaker) { _tiebreaker = tiebreaker; }

    /**
     * @brief 获取 tie-breaker。
     * @return 64 bit tie-breaker
     */
    uint64_t getTiebreaker() const { return _tiebreaker; }
private:
    uint64_t _tiebreaker = 0; // 8 bytes unsigned integer.
};

////////////  STUN //////////////////////////
/*
0                   1                   2                   3
0 1 2 3 4 5 6 7 8 9 0 1 2 3 4 5 6 7 8 9 0 1 2 3 4 5 6 7 8 9 0 1
+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+
|0 0|     STUN Message Type     |         Message Length        |
+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+
|                         Magic Cookie                          |
+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+
|                                                               |
|                     Transaction ID (96 bits)                  |
|                                                               |
+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+
        Figure 2: Format of STUN Message Header
        reference https://www.rfc-editor.org/rfc/rfc8489.html#section-5 */
/**
 * @brief STUN 消息（含 TURN 扩展方法），负责消息头编解码、属性管理和完整性校验。
 *
 * 一个完整的 STUN 报文 = 20 字节消息头（见上图）+ 若干属性（TLV，4 字节对齐）。消息头中：
 * - 最高 2 bit 必须为 0（用于和 RTP/RTCP/DTLS 等复用同一端口时区分）；
 * - STUN Message Type（14 bit）由 12 bit method 和 2 bit class 交错组成，见 StunPacket.cpp 中
 *   getClass()/getMethod() 前的位图；
 * - Message Length：不含 20 字节消息头的属性总长度，必须是 4 的倍数；
 * - Magic Cookie：固定 0x2112A442；
 * - Transaction ID：96 bit 随机值，用于匹配请求和响应。
 *
 * 序列化（serialize()）时属性的排列顺序：
 * @verbatim
 +-------------+-----------------------------+-----------------------+----------------+
 | 消息头 20 B | _attribute_map 中的属性      | MESSAGE-INTEGRITY 24 B | FINGERPRINT 8 B |
 |             | （按 Type 数值升序）          | （可选）               | （可选）        |
 +-------------+-----------------------------+-----------------------+----------------+
 @endverbatim
 * 发送时 MESSAGE-INTEGRITY 和 FINGERPRINT 不应放进 _attribute_map，而是由 serialize() 在末尾按需计算并追加；
 * 解析收到的报文时，它们会和其他属性一起进入 _attribute_map，供 checkAuthentication() 读取。
 *
 * 两类用法：
 * - 接收：StunPacket::parse() 校验并创建对象，属性解析进 _attribute_map，原始字节保存在 _data；
 *   之后调用 checkAuthentication() 校验 MESSAGE-INTEGRITY 与 FINGERPRINT；
 * - 发送：直接构造（或用 BindingPacket 等派生类、createSuccessResponse() 等），设置凭证、
 *   addAttribute() 添加属性，然后 serialize() 生成 _data。由于本类继承 toolkit::Buffer，
 *   序列化后可以直接作为 Buffer 交给 socket 发送。
 *
 * 生命周期：通过 shared_ptr（Ptr）在 IceTransport 中传递；作为待响应的请求时，被
 * IceTransport::_response_handlers 持有，直到收到响应或超时。
 * 线程模型：非线程安全，只在所属 IceTransport 的 poller 线程中使用。
 */
class StunPacket : public toolkit::Buffer {
public:
    using Ptr = std::shared_ptr<StunPacket>; ///< 共享指针类型

    // STUN message class.
    /**
     * @brief STUN 消息类别（2 bit，C1C0）。
     */
    enum class Class : uint8_t {
        REQUEST          = 0, ///< 0b00 请求：需要对端回响应
        INDICATION       = 1, ///< 0b01 指示：单向通知，不需要响应（如 TURN Send/Data indication）
        SUCCESS_RESPONSE = 2, ///< 0b10 成功响应
        ERROR_RESPONSE   = 3  ///< 0b11 错误响应：携带 ERROR-CODE 属性
    };

    // STUN message method.
    /**
     * @brief STUN 方法（12 bit）。
     */
    enum class Method : uint16_t {
        BINDING = 0x001, ///< Binding（RFC 8489）：获取反射地址；ICE 连通性检查和 consent 保活也用它

        //TURN Extended
        //https://www.rfc-editor.org/rfc/rfc5766.html#section-13
        /// Allocate：在 TURN 服务器上申请一个中继地址（allocation）
        ALLOCATE = 0x003, //  (only request/response semantics defined)
        /// Refresh：刷新 allocation 的 LIFETIME，LIFETIME=0 表示释放
        REFRESH = 0x004, //  (only request/response semantics defined)
        /// Send indication：客户端经 TURN 服务器向 peer 发送数据（XOR-PEER-ADDRESS + DATA）
        SEND = 0x006, //  (only indication semantics defined)
        /// Data indication：TURN 服务器把 peer 发来的数据转交给客户端（XOR-PEER-ADDRESS + DATA）
        DATA = 0x007, //  (only indication semantics defined)
        /// CreatePermission：为指定 peer 的 IP 安装 permission，之后服务器才会转发该 peer 的数据
        CREATEPERMISSION = 0x008, //  (only request/response semantics defined
        /// ChannelBind：把通道号绑定到 peer 地址，之后可以用 ChannelData 消息传输数据
        CHANNELBIND = 0x009, //  (only request/response semantics defined)
    };

    // Authentication result.
    /**
     * @brief checkAuthentication() 的校验结果。
     */
    enum class Authentication {
        OK           = 0, ///< 校验通过（或无需校验，如 indication）
        UNAUTHORIZED = 1, ///< 缺少 MESSAGE-INTEGRITY、USERNAME 不匹配、HMAC 或 FINGERPRINT 不一致
        BAD_REQUEST  = 2  ///< 请求格式错误；当前 checkAuthentication() 不会返回该值
    };

    /**
     * @brief 通用的 enum class 哈希函数对象，把枚举值直接转成 size_t。
     * @note 当前代码中没有使用。
     */
    struct EnumClassHash {
        /**
         * @brief 计算哈希值。
         * @param t 枚举值
         * @return 枚举的整数值
         */
        template <typename T>
        std::size_t operator()(T t) const {
            return static_cast<std::size_t>(t);
        }
    };

    /**
     * @brief (Class, Method) 键的哈希函数对象，用于 IceTransport::_request_handlers 按消息类型分发处理函数。
     *
     * @warning 返回类型写成了 bool，计算出的 h 会被转换成 0 或 1，所有键最多落到 2 个桶里；
     *          不影响 unordered_map 的正确性（相等比较仍用 std::pair 的 ==），但查找退化为线性。
     *          另外 method 被截断为 uint8_t，目前定义的 method 都小于 0x100，暂无影响。
     */
    struct ClassMethodHash {
        /**
         * @brief 计算哈希值。
         * @param key (消息类别, 方法) 对
         * @return 哈希值（实际只会是 0 或 1，见上方 warning）
         */
        bool operator()(std::pair<StunPacket::Class, StunPacket::Method> key) const {
            std::size_t h = 0;
            h ^= std::hash<uint8_t>()((uint8_t)key.first) << 1;
            h ^= std::hash<uint8_t>()((uint8_t)key.second) << 2;
            return h;
        }
    };

    static const size_t HEADER_SIZE = 20; ///< STUN 消息头长度（字节）
    static const uint8_t _magicCookie[];  ///< Magic Cookie 的 4 个字节（网络字节序）：0x21 0x12 0xA4 0x42

    /**
     * @brief 快速判断一段数据是否是 STUN 消息（RFC 8489 §6.3）。
     *
     * 判断条件：长度 >= 20、最高 2 bit 为 0、第 4~7 字节等于 Magic Cookie。
     * 不检查 Message Length 字段，也不检查 FINGERPRINT。
     * @param data 数据起始地址
     * @param len  数据长度（字节）
     * @return 满足上述条件返回 true
     */
    static bool isStun(const uint8_t *data, size_t len);

    /**
     * @brief 从原始报文的 Message Type 字段中取出 class（C1、C0 两个 bit）。
     * @param data 报文起始地址，调用方需保证至少 2 字节
     * @param len  报文长度（当前实现未使用）
     * @return 消息类别
     */
    static Class getClass(const uint8_t *data, size_t len);

    /**
     * @brief 从原始报文的 Message Type 字段中取出 12 bit method（去掉交错的 C0、C1 位）。
     * @param data 报文起始地址，调用方需保证至少 2 字节
     * @param len  报文长度（当前实现未使用）
     * @return 方法；可能是 Method 枚举中没有定义的值
     */
    static Method getMethod(const uint8_t *data, size_t len);

    /**
     * @brief 解析一段数据为 STUN 报文。
     *
     * 依次检查：isStun()；Message Length == len - 20 且是 4 的倍数；然后创建 StunPacket，
     * 复制原始字节并逐个解析属性。
     * @param data 数据起始地址
     * @param len  数据长度（字节），必须正好是一个完整的 STUN 报文
     * @return 解析出的报文；不是 STUN 或长度不匹配时返回 nullptr（IceTransport 会再按 ChannelData 尝试）
     * @warning loadFromData() 的返回值被忽略：属性越界、comprehension-required 属性解析失败时，
     *          仍会返回一个只解析了部分属性的报文对象，而不是 nullptr。
     */
    static StunPacket::Ptr parse(const uint8_t *data, size_t len);

    /**
     * @brief 把消息类别转换为字符串（用于日志）。
     * @param klass 消息类别
     * @return 如 "REQUEST"；未知值返回 "invalid"
     */
    static std::string mappingClassEnum2Str(Class klass);

    /**
     * @brief 把方法转换为字符串（用于日志）。
     * @param method 方法
     * @return 如 "BINDING"；未知值返回 "invalid"
     */
    static std::string mappingMethodEnum2Str(Method method);

    /**
     * @brief 构造报文对象（不生成任何字节，需要 serialize() 后才有数据）。
     * @param klass   消息类别
     * @param method  方法
     * @param transId transaction id，必须至少有 12 字节可读；为 nullptr 时随机生成 12 字节
     */
    StunPacket(Class klass, Method method, const char* transId = nullptr);
    virtual ~StunPacket();

    /**
     * @brief 获取消息类别。
     * @return 消息类别
     */
    Class getClass() const { return _klass; }

    /**
     * @brief 获取方法。
     * @return 方法
     */
    Method getMethod() const { return _method; }

    /**
     * @brief 获取消息类别的可读字符串（用于日志）。
     * @return 形如 "REQUEST(0)"
     */
    std::string getClassStr() const { return StrPrinter << mappingClassEnum2Str(_klass) << "(" << (uint32_t)_klass << ")"; }

    /**
     * @brief 获取方法的可读字符串（用于日志）。
     * @return 形如 "BINDING(1)"
     */
    std::string getMethodStr() const { return StrPrinter << mappingMethodEnum2Str(_method) << "(" << (uint32_t)_method << ")"; }

    /**
     * @brief 生成报文的简要描述（用于日志）。
     * @param transId 是否附带 transaction id 的十六进制 dump
     * @return 形如 "class=REQUEST(0), method=BINDING(1)[, transaction=...]"
     */
    std::string dumpString(bool transId = false) const;

    /**
     * @brief 获取 transaction id。
     * @return 12 字节二进制串（不是可打印字符串）；IceTransport 用它作为 _response_handlers 的 key
     */
    const std::string& getTransactionId() const { return _transaction_id; }

    /**
     * @brief 设置本端 ICE ufrag。
     * @param ufrag 本端 ufrag；响应报文（成功/错误）在 serialize() 中用它作为长期凭证的 username
     */
    void setUfrag(std::string ufrag) { _ufrag = std::move(ufrag); }

    /**
     * @brief 获取本端 ICE ufrag。
     * @return 本端 ufrag
     */
    const std::string& getUfrag() const { return _ufrag; }

    /**
     * @brief 设置本端 ICE 密码。
     * @param password 本端密码；响应报文在 serialize() 中用它计算 MESSAGE-INTEGRITY
     */
    void setPassword(std::string password) { _password = std::move(password); }

    /**
     * @brief 获取本端 ICE 密码。
     * @return 本端密码
     */
    const std::string& getPassword() const { return _password; }

    /**
     * @brief 设置对端 ufrag（对 TURN 服务器来说就是 TURN 用户名）。
     * @param peer_ufrag 对端 ufrag；请求/指示报文在 serialize() 中用它作为长期凭证的 username，
     *        收到响应时 IceTransport 也用它校验响应
     */
    void setPeerUfrag(std::string peer_ufrag) { _peer_ufrag = std::move(peer_ufrag); }

    /**
     * @brief 获取对端 ufrag。
     * @return 对端 ufrag
     */
    const std::string& getPeerUfrag() const { return _peer_ufrag; }

    /**
     * @brief 设置对端密码（对 TURN 服务器来说就是 TURN 密码）。
     * @param peer_password 对端密码；请求报文在 serialize() 中用它计算 MESSAGE-INTEGRITY，
     *        收到响应时 IceTransport 也用它校验响应
     */
    void setPeerPassword(std::string peer_password) { _peer_password = std::move(peer_password); }

    /**
     * @brief 获取对端密码。
     * @return 对端密码
     */
    const std::string& getPeerPassword() const { return _peer_password; }

    /**
     * @brief 设置 serialize() 时是否追加 MESSAGE-INTEGRITY。
     * @param flag true 表示追加
     * @note 对 ERROR_RESPONSE 和 INDICATION，serialize() 会强制改为 false。
     */
    void setNeedMessageIntegrity(bool flag) { _need_message_integrity = flag; }

    /**
     * @brief 是否需要追加 MESSAGE-INTEGRITY。
     * @return true 表示 serialize() 时会追加
     */
    bool getNeedMessageIntegrity() const { return _need_message_integrity; }

    /**
     * @brief 设置 serialize() 时是否追加 FINGERPRINT。
     * @param flag true 表示追加
     * @note 对 ERROR_RESPONSE，serialize() 会强制改为 false。
     */
    void setNeedFingerprint(bool flag) { _need_fingerprint = flag; }

    /**
     * @brief 是否需要追加 FINGERPRINT。
     * @return true 表示 serialize() 时会追加
     */
    bool getNeedFingerprint() const { return _need_fingerprint; }

    /**
     * @brief 重新随机生成 12 字节 transaction id。
     *
     * 用于收到 401 后带上 REALM/NONCE 重发同一个请求（IceTransport::processUnauthorizedResponse），
     * 新的请求必须使用新的 transaction id。
     * @warning 已添加的 XOR 地址类属性保存的是旧 transaction id 的副本，不会随之更新
     *          （只影响 IPv6 地址的编码），见 StunAttrXorPeerAddress。
     */
    void refreshTransactionId() { _transaction_id = toolkit::makeRandStr(12, false); }

    /**
     * @brief 添加属性。
     * @param attr 属性对象
     * @note 内部使用 std::map::emplace：若同类型属性已存在，新属性会被丢弃，不会覆盖旧值；
     *       需要替换时应先 removeAttribute()。
     */
    void addAttribute(StunAttribute::Ptr attr);

    /**
     * @brief 删除指定类型的属性。
     * @param type 属性类型；不存在时什么都不做
     */
    void removeAttribute(StunAttribute::Type type);

    /**
     * @brief 判断是否有指定类型的属性。
     * @param type 属性类型
     * @return 存在返回 true
     */
    bool hasAttribute(StunAttribute::Type type) const;

    /**
     * @brief 按类型获取属性（基类指针）。
     * @param type 属性类型
     * @return 属性对象；不存在返回 nullptr
     */
    StunAttribute::Ptr getAttribute(StunAttribute::Type type) const;

    /**
     * @brief 按派生类获取属性，查找键为 T::TYPE，然后 dynamic_pointer_cast 为 T。
     * @tparam T StunAttribute 的派生类，必须定义静态成员 TYPE
     * @return 属性对象；不存在或类型不匹配返回 nullptr
     */
    template <typename T>
    std::shared_ptr<T> getAttribute() const {
        auto attr = getAttribute(T::TYPE);
        if (attr) {
            return std::dynamic_pointer_cast<T>(attr);
        }
        return nullptr;
    }

    /**
     * @brief 获取 USERNAME 属性的值。
     * @return 用户名；没有 USERNAME 属性时返回空串
     */
    std::string getUsername() const;

    /**
     * @brief 获取 PRIORITY 属性的值。
     * @return 32 bit 优先级；没有 PRIORITY 属性时返回 0
     */
    uint64_t getPriority() const;

    /**
     * @brief 获取 ERROR-CODE 属性的值。
     * @return 错误码；没有 ERROR-CODE 属性时返回 StunAttrErrorCode::Code::Invalid
     */
    StunAttrErrorCode::Code getErrorCode() const;

    /**
     * @brief 校验收到的报文：USERNAME 格式、MESSAGE-INTEGRITY 和 FINGERPRINT。
     *
     * 按消息类别处理：
     * - REQUEST：必须带 MESSAGE-INTEGRITY，否则 UNAUTHORIZED；TURN 方法（ALLOCATE/REFRESH/
     *   CREATEPERMISSION/CHANNELBIND）要求 USERNAME == ufrag；其他方法（ICE Binding）若带 USERNAME，
     *   要求其格式为 "ufrag:对端 ufrag"；
     * - INDICATION：直接返回 OK，不做任何校验；
     * - SUCCESS_RESPONSE / ERROR_RESPONSE：不要求一定有 MESSAGE-INTEGRITY，有则校验。
     * 然后校验 MESSAGE-INTEGRITY（有 REALM+NONCE 时用长期凭证 key = MD5(ufrag:realm:password)，
     * 否则用短期凭证 key = password），最后若有 FINGERPRINT 则校验 CRC32。
     *
     * @param ufrag    校验用的 ufrag：校验请求时为本端 ufrag，校验响应时为发出请求时的对端 ufrag
     * @param password 校验用的密码：同上，分别为本端密码 / 对端密码
     * @return OK 或 UNAUTHORIZED（不会返回 BAD_REQUEST）
     * @note 虽然是 const 函数，但在有 FINGERPRINT 时会临时改写 _data 中消息头的 Length 字段
     *       （计算 HMAC 前改小、计算后恢复），因此不能与其他线程并发读取同一个报文。
     * @warning 若 HMAC 不一致，函数会在恢复 Length 字段之前提前返回，_data 中的 Length 字段将保持被改写后的值。
     */
    Authentication checkAuthentication(const std::string &ufrag, const std::string &password) const;

    /**
     * @brief 把报文序列化到 _data，序列化后可通过 data()/size() 直接发送。
     *
     * 步骤：各属性 storeToData() → 计算总长度 → 写消息头 → 拷贝属性 →
     * 按需追加 MESSAGE-INTEGRITY（请求/指示用对端凭证、响应用本端凭证）→ 按需追加 FINGERPRINT。
     * ERROR_RESPONSE 强制不带 MESSAGE-INTEGRITY 和 FINGERPRINT；INDICATION 强制不带 MESSAGE-INTEGRITY。
     * @note 每次调用都会重新生成 _data，可以对同一对象（如重发的请求）多次调用。
     */
    void serialize();

    /**
     * @brief 根据本请求创建成功响应：沿用 method 和 transaction id，并复制请求中的 REALM、NONCE 属性。
     * @return 成功响应报文（尚未 serialize()），调用方还需 setUfrag()/setPassword() 并添加需要的属性
     * @note 本报文不是 REQUEST 时，CHECK 宏会抛出异常。REALM/NONCE 属性对象与请求共享（同一个 shared_ptr）。
     */
    StunPacket::Ptr createSuccessResponse() const;

    /**
     * @brief 根据本请求创建错误响应：沿用 method 和 transaction id，并添加 ERROR-CODE 属性。
     * @param errorCode 错误码
     * @return 错误响应报文（尚未 serialize()）
     * @note 本报文不是 REQUEST 时，CHECK 宏会抛出异常。
     */
    StunPacket::Ptr createErrorResponse(StunAttrErrorCode::Code errorCode) const;

    ///////Buffer override///////
    /**
     * @brief toolkit::Buffer 接口：报文字节起始地址。
     * @return 解析得到的原始字节或 serialize() 的结果；两者都没有时返回 nullptr
     */
    char *data() const override;

    /**
     * @brief toolkit::Buffer 接口：报文字节数。
     * @return _data 的长度；_data 为空时返回 0
     */
    size_t size() const override;

private:
    /**
     * @brief 保存原始字节、读取 transaction id，并解析所有属性。
     * @param buf 完整报文起始地址
     * @param len 完整报文长度
     * @return len 小于 20 或属性解析失败时返回 false
     */
    bool loadFromData(const uint8_t *buf, size_t len);

    // attribute
    /**
     * @brief 逐个解析属性区，填充 _attribute_map，并记录 MESSAGE-INTEGRITY 的偏移。
     * @param buf 属性区起始地址（消息头之后）
     * @param len 属性区长度（即 Message Length）
     * @return 属性超出报文范围、或 comprehension-required 属性解析失败时返回 false
     */
    bool loadAttrMessage(const uint8_t *buf, size_t len);

    /**
     * @brief 把 _attribute_map 中各属性已序列化的字节按 map 顺序拷贝到 _data 的消息头之后。
     * @return 总是返回 true
     * @note 调用前必须已对每个属性调用 storeToData()，并且 _data 已分配足够空间。
     */
    bool storeAttrMessage();

    /**
     * @brief 计算 _attribute_map 中所有属性序列化后的总字节数（含属性头和 padding）。
     * @return 字节数，不含 MESSAGE-INTEGRITY 和 FINGERPRINT
     */
    size_t getAttrSize() const;

protected:

    Class                         _klass;   ///< 消息类别
    Method                        _method;  ///< 方法
    std::string                   _transaction_id; // 12 bytes/96bits.
    /// 属性表，key 为属性类型：同一类型只保存一个；std::map 有序，serialize() 时按 Type 数值升序输出
    std::map<StunAttribute::Type, StunAttribute::Ptr> _attribute_map;
    toolkit::BufferRaw::Ptr       _data;          ///< 报文字节：接收时为原始数据的拷贝，发送时为 serialize() 的结果
    std::string                   _ufrag;         ///< 本端 ICE ufrag，响应报文计算长期凭证 key 时作为 username
    std::string                   _password;      ///< 本端 ICE 密码，响应报文计算 MESSAGE-INTEGRITY 用
    std::string                   _peer_ufrag;    ///< 对端 ufrag / TURN 用户名，请求报文计算长期凭证 key 时作为 username
    std::string                   _peer_password; ///< 对端密码 / TURN 密码，请求报文计算 MESSAGE-INTEGRITY 用
    /// 仅接收时有效：HMAC 的输入长度（字节），等于从报文开头到 MESSAGE-INTEGRITY 属性头之前的长度；
    /// 没有 MESSAGE-INTEGRITY 时为整个报文长度
    size_t                        _message_integrity_data_len = 0; //MESSAGE_INTEGRITY属性之前的字段

    bool _need_message_integrity = true; ///< serialize() 时是否追加 MESSAGE-INTEGRITY（24 字节），默认追加
    bool _need_fingerprint = true;       ///< serialize() 时是否追加 FINGERPRINT（8 字节），默认追加
};

/**
 * @brief Binding 请求的便捷类：class = REQUEST，method = BINDING，transaction id 随机生成。
 *
 * IceAgent 用它向 STUN 服务器收集 srflx candidate，或向对端发起连通性检查/提名。
 */
class BindingPacket : public StunPacket {
public:
    BindingPacket() : StunPacket(Class::REQUEST, Method::BINDING) {};
    virtual ~BindingPacket() {};
};

/**
 * @brief 成功响应的便捷类：class = SUCCESS_RESPONSE，使用指定的 method 和 transaction id。
 * @note 与 StunPacket::createSuccessResponse() 不同，本类不会复制请求中的 REALM/NONCE。
 */
class SuccessResponsePacket : public StunPacket {
public:
    /**
     * @brief 构造成功响应。
     * @param method         对应请求的方法
     * @param transaction_id 对应请求的 transaction id（12 字节）
     */
    SuccessResponsePacket(Method method, const std::string& transaction_id);
    virtual ~SuccessResponsePacket() {};
};

/**
 * @brief 错误响应的便捷类：class = ERROR_RESPONSE，并自动添加 ERROR-CODE 属性。
 */
class ErrorResponsePacket : public StunPacket {
public:
    /**
     * @brief 构造错误响应。
     * @param method         对应请求的方法
     * @param transaction_id 对应请求的 transaction id（12 字节）
     * @param error_code     错误码
     */
    ErrorResponsePacket(Method method, const std::string& transaction_id, StunAttrErrorCode::Code error_code);
    virtual ~ErrorResponsePacket() {};
};

////////////  TURN //////////////////////////

/**
 * @brief TURN 报文的公共基类（RFC 5766/8656），只是 StunPacket 的薄包装，transaction id 随机生成。
 *
 * 以下派生类分别预置了 class 和 method，由 IceAgent（作为 TURN 客户端）或 IceServer
 * （作为 TURN 服务端，发送 Data indication）构造后添加属性再发送。
 */
class TurnPacket : public StunPacket {
public:
    /**
     * @brief 构造 TURN 报文。
     * @param klass  消息类别
     * @param method TURN 方法
     */
    TurnPacket(Class klass, Method method) : StunPacket(klass, method) {}
    virtual ~TurnPacket() {};
};

/**
 * @brief Allocate 请求：申请中继地址，需携带 REQUESTED-TRANSPORT；首次请求通常不带凭证，
 *        收到 401（带 REALM/NONCE）后再带 MESSAGE-INTEGRITY 重发。
 */
class AllocatePacket : public TurnPacket {
public:
    AllocatePacket() : TurnPacket(Class::REQUEST, Method::ALLOCATE) {};
    virtual ~AllocatePacket() {};
};

/**
 * @brief Refresh 请求：刷新（LIFETIME > 0）或释放（LIFETIME = 0）allocation。
 */
class RefreshPacket : public TurnPacket {
public:
    RefreshPacket() : TurnPacket(Class::REQUEST, Method::REFRESH) {};
    virtual ~RefreshPacket() {};
};

/**
 * @brief CreatePermission 请求：携带 XOR-PEER-ADDRESS，为该 peer IP 安装 permission。
 */
class CreatePermissionPacket : public TurnPacket {
public:
    CreatePermissionPacket() : TurnPacket(Class::REQUEST, Method::CREATEPERMISSION) {};
    virtual ~CreatePermissionPacket() {};
};

/**
 * @brief ChannelBind 请求：携带 CHANNEL-NUMBER 与 XOR-PEER-ADDRESS，把通道号绑定到 peer。
 */
class ChannelBindPacket : public TurnPacket {
public:
    ChannelBindPacket() : TurnPacket(Class::REQUEST, Method::CHANNELBIND) {};
    virtual ~ChannelBindPacket() {};
};

/**
 * @brief Send indication：客户端 → TURN 服务器，携带 XOR-PEER-ADDRESS 与 DATA，由服务器转发给 peer。
 */
class SendIndicationPacket : public TurnPacket {
public:
    SendIndicationPacket() : TurnPacket(Class::INDICATION, Method::SEND) {};
    virtual ~SendIndicationPacket() {};
};

/**
 * @brief Data indication：TURN 服务器 → 客户端，携带 XOR-PEER-ADDRESS 与 DATA，转交 peer 发来的数据。
 */
class DataIndicationPacket : public TurnPacket {
public:
    DataIndicationPacket() : TurnPacket(Class::INDICATION, Method::DATA) {};
    virtual ~DataIndicationPacket() {};
};

/**
 * @brief 与 DataIndicationPacket 完全相同（INDICATION + DATA）的另一个名字。
 * @note 当前代码中没有使用（RefreshPacket、SuccessResponsePacket、ErrorResponsePacket 同样未被使用）。
 */
class DataPacket : public TurnPacket {
public:
    DataPacket() : TurnPacket(Class::INDICATION, Method::DATA) {};
    virtual ~DataPacket() {};
};

} // namespace RTC

#endif
