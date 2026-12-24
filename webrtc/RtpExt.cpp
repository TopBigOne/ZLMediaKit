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
 * @file RtpExt.cpp
 * @brief RtpExt / RtpExtContext / RtpExtBuilder 的实现，接口说明见 RtpExt.h。
 *
 * 本文件另外定义了两个仅在内部使用的内存布局类 RtpExtOneByte / RtpExtTwoByte（1 字节对齐，
 * 直接 reinterpret_cast 到 RTP 包内存上使用），并在各取值函数上方给出了对应扩展的字节布局与协议出处。
 */

#include "RtpExt.h"
#include "Sdp.h"

// 以下两个布局类直接映射 RTP 包内字节，必须 1 字节对齐，避免编译器插入填充
#pragma pack(push, 1)

using namespace std;
using namespace toolkit;

namespace mediakit {

//https://tools.ietf.org/html/draft-holmer-rmcat-transport-wide-cc-extensions-01
//https://tools.ietf.org/html/rfc5285

//       0                   1                   2                   3
//       0 1 2 3 4 5 6 7 8 9 0 1 2 3 4 5 6 7 8 9 0 1 2 3 4 5 6 7 8 9 0 1
//      +-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+
//      |       0xBE    |    0xDE       |           length=3            |
//      +-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+
//      |  ID   | L=0   |     data      |  ID   |  L=1  |   data...
//      +-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+
//            ...data   |    0 (pad)    |    0 (pad)    |  ID   | L=3   |
//      +-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+
//      |                          data                                 |
//      +-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+
/**
 * @brief RFC 8285 §4.2 one-byte header 格式的单个扩展元素在内存中的布局（见上图）。
 *
 * 只作为指针类型 reinterpret_cast 到 RTP 包内存上使用，从不实例化。
 * 头部 1 字节：高 4bit 为 ID（1~14 有效，0 为 padding，15 保留），低 4bit 为 L，数据长度 = L + 1（1~16 字节）。
 */
class RtpExtOneByte {
public:
    /// 元素头部长度（字节），即 ID/L 所占的 1 字节
    static constexpr uint16_t kMinSize = 1;
    /**
     * @brief 获取数据部分长度。
     * @return L + 1，单位字节（1~16）
     */
    size_t getSize() const;
    /**
     * @brief 获取扩展 id。
     * @return 4bit id（0 表示 padding）
     */
    uint8_t getId() const;
    /**
     * @brief 原地改写扩展 id。
     * @param id 新 id，必须 < 15，否则 CHECK 抛异常
     */
    void setId(uint8_t id);
    /**
     * @brief 获取数据部分首地址（紧跟在 1 字节头部之后）。
     * @return 指向 RTP 包内存的指针
     */
    uint8_t* getData();

private:
    // 位域顺序依赖字节序：保证无论大小端，网络字节中高 4bit 都对应 id、低 4bit 对应 len
#if __BYTE_ORDER == __BIG_ENDIAN
    uint8_t id: 4;   ///< 扩展 id（高 4bit）
    uint8_t len: 4;  ///< L 字段（低 4bit），数据长度减 1
#else
    uint8_t len: 4;  ///< L 字段（低 4bit），数据长度减 1
    uint8_t id: 4;   ///< 扩展 id（高 4bit）
#endif
    /// 数据部分起始（变长，实际长度为 len + 1）
    uint8_t data[1];
};

//0                   1                   2                   3
//       0 1 2 3 4 5 6 7 8 9 0 1 2 3 4 5 6 7 8 9 0 1 2 3 4 5 6 7 8 9 0 1
//      +-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+
//      |         0x100         |appbits|           length=3            |
//      +-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+
//      |      ID       |     L=0       |     ID        |     L=1       |
//      +-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+
//      |       data    |    0 (pad)    |       ID      |      L=4      |
//      +-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+
//      |                          data                                 |
//      +-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+
/**
 * @brief RFC 8285 §4.3 two-byte header 格式的单个扩展元素在内存中的布局（见上图）。
 *
 * 只作为指针类型 reinterpret_cast 到 RTP 包内存上使用，从不实例化。
 * 头部 2 字节：第 1 字节为 ID（1~255 有效，0 为 padding），第 2 字节为 L，数据长度 = L（0~255 字节）。
 */
class RtpExtTwoByte {
public:
    /// 元素头部长度（字节），即 ID 与 L 各 1 字节
    static constexpr uint16_t kMinSize = 2;

    /**
     * @brief 获取数据部分长度。
     * @return L，单位字节（0~255）
     */
    size_t getSize() const;
    /**
     * @brief 获取扩展 id。
     * @return 8bit id（0 表示 padding）
     */
    uint8_t getId() const;
    /**
     * @brief 原地改写扩展 id。
     * @param id 新 id（1~255）
     */
    void setId(uint8_t id);
    /**
     * @brief 获取数据部分首地址（紧跟在 2 字节头部之后）。
     * @return 指向 RTP 包内存的指针
     */
    uint8_t* getData();

private:
    uint8_t id;      ///< 扩展 id
    uint8_t len;     ///< 数据长度（字节）
    uint8_t data[1]; ///< 数据部分起始（变长，实际长度为 len，len 为 0 时不占字节）
};

#pragma pack(pop)

//////////////////////////////////////////////////////////////////

size_t RtpExtOneByte::getSize() const {
    // one-byte 格式中 L 表示「数据长度 - 1」，因此 L=0 对应 1 字节数据
    return len + 1;
}

uint8_t RtpExtOneByte::getId() const {
    return id;
}

void RtpExtOneByte::setId(uint8_t in) {
    // 4bit 只能表示 0~15，其中 15 为 RFC 8285 保留值，0 为 padding
    CHECK(in < 15);
    id = in & 0x0F;
}

uint8_t *RtpExtOneByte::getData() {
    return data;
}

//////////////////////////////////////////////////////////////////

size_t RtpExtTwoByte::getSize() const {
    // two-byte 格式中 L 即数据长度，允许为 0
    return len;
}

uint8_t RtpExtTwoByte::getId() const {
    return id;
}

void RtpExtTwoByte::setId(uint8_t in) {
    id = in;
}

uint8_t *RtpExtTwoByte::getData() {
    return data;
}

//////////////////////////////////////////////////////////////////

/// one-byte header 格式的扩展头保留字（RFC 8285 §4.2）
static constexpr uint16_t kOneByteHeader = 0xBEDE;
/// two-byte header 格式的扩展头保留字（RFC 8285 §4.3）：高 12bit 固定为 0x100，低 4bit 为 appbits，比较时需屏蔽低 4bit
static constexpr uint16_t kTwoByteHeader = 0x1000;

/**
 * @brief 编译期判断布局类型是否为 one-byte 格式（通用版本返回 false）。
 * @tparam Type RtpExtOneByte 或 RtpExtTwoByte
 * @return 是否 one-byte 格式
 */
template<typename Type>
static bool isOneByteExt(){
    return false;
}

/// isOneByteExt 对 RtpExtOneByte 的特化，返回 true
template<>
bool isOneByteExt<RtpExtOneByte>(){
    return true;
}

/**
 * @brief 遍历一段扩展数据区，把其中每个扩展元素包装为 RtpExt 加入结果表（RtpExt 的友元函数）。
 * @tparam Type 元素布局类型：RtpExtOneByte 或 RtpExtTwoByte
 * @param ret 输出：key 为包内扩展 id；同一 id 出现多次时只保留第一个（map::emplace 不覆盖）
 * @param ptr 扩展数据区起始（跳过 4 字节扩展头之后）
 * @param end 扩展数据区结束位置（不含），调用方保证其不超过实际数据报
 * @warning 元素头部或数据越过 end 时 CHECK 抛异常，已加入 ret 的元素保留在 ret 中。
 */
template<typename Type>
void appendExt(map<uint8_t, RtpExt> &ret, uint8_t *ptr, const uint8_t *end) {
    while (ptr < end) {
        auto ext = reinterpret_cast<Type *>(ptr);
        // 1. id 为 0 的字节是 padding（元素之间或末尾的对齐填充），逐字节跳过
        if (ext->getId() == (uint8_t) RtpExtType::padding) {
            // padding，忽略  [AUTO-TRANSLATED:a7fda608]
            // padding, ignore
            ++ptr;
            continue;
        }
        // 2. 边界校验：元素头部与数据部分都必须落在扩展区内，防止恶意长度导致越界读
        CHECK(reinterpret_cast<uint8_t *>(ext) + Type::kMinSize <= end);
        CHECK(ext->getData() + ext->getSize() <= end);
        // 3. 记录元素（此时类型未知，为 padding，由 RtpExtContext 按 extmap 设置），然后跳到下一个元素
        ret.emplace(ext->getId(), RtpExt(ext, isOneByteExt<Type>(), reinterpret_cast<char *>(ext->getData()), ext->getSize()));
        ptr += Type::kMinSize + ext->getSize();
    }
}

RtpExt::RtpExt(void *ext, bool one_byte_ext, const char *str, size_t size) {
    _ext = ext;
    _one_byte_ext = one_byte_ext;
    _data = str;
    _size = size;
}

const char *RtpExt::data() const {
    return _data;
}

size_t RtpExt::size() const {
    return _size;
}

const uint8_t& RtpExt::operator[](size_t pos) const{
    CHECK(pos < _size);
    return ((uint8_t*)_data)[pos];
}

RtpExt::operator std::string() const{
    return string(_data, _size);
}

map<uint8_t/*id*/, RtpExt/*data*/> RtpExt::getExtValue(const RtpHeader *header, size_t len) {
    map<uint8_t, RtpExt> ret;
    assert(header);
    // 1. 定位扩展头并校验其 4 字节头部不越界
    // 固定头(12字节) + csrc; 读取扩展头前必须先保证其4字节(reserved + length)落在实际数据报内,
    // 否则包内声明的扩展长度不可信, 会导致 getExtSize() 自身及后续遍历发生堆越界读写
    size_t offset = RtpPacket::kRtpHeaderSize + header->getCsrcSize();
    if (!header->ext || offset + 4 > len) {
        return ret;
    }
    // 2. 读取扩展数据区长度（getExtSize 返回 length 字段 * 4，单位字节，不含 4 字节扩展头），为 0 表示没有扩展元素
    auto ext_size = header->getExtSize();
    if (!ext_size) {
        return ret;
    }
    // 3. 校验扩展数据区不越界
    // 声明的扩展数据长度必须落在实际数据报内, 防止 appendExt 朝攻击者声明的越界末尾遍历
    if (offset + 4 + ext_size > len) {
        WarnL << "drop rtp with invalid ext, declared ext_size:" << ext_size << ", available:" << len - offset - 4;
        return ret;
    }
    // 4. 根据保留字判断元素格式并逐个解析：0xBEDE 为 one-byte；高 12bit 为 0x100 为 two-byte（低 4bit appbits 忽略）
    auto reserved = header->getExtReserved();
    // const_cast：返回的 RtpExt 需要支持原地改写 id / 抹除（setExtId、clearExt）
    auto ptr = const_cast<RtpHeader *>(header)->getExtData();
    auto end = ptr + ext_size;
    if (reserved == kOneByteHeader) {
        appendExt<RtpExtOneByte>(ret, ptr, end);
        return ret;
    }
    if ((reserved & 0xFFF0) == kTwoByteHeader) {
        appendExt<RtpExtTwoByte>(ret, ptr, end);
        return ret;
    }
    // 5. 其它保留字（非 RFC 8285 格式的私有扩展）不解析，返回空表
    return ret;
}

/// 扩展类型 -> URI 的查找表，由 RTP_EXT_MAP 展开生成，供 getExtUrl() 使用
#define XX(type, url) {RtpExtType::type , url},
static map<RtpExtType/*id*/, string/*ext*/> s_type_to_url = {RTP_EXT_MAP(XX)};
#undef XX


/// URI -> 扩展类型的查找表，由 RTP_EXT_MAP 展开生成，供 getExtType() 使用
#define XX(type, url) {url, RtpExtType::type},
static unordered_map<string/*ext*/, RtpExtType/*id*/> s_url_to_type = {RTP_EXT_MAP(XX)};
#undef XX

RtpExtType RtpExt::getExtType(const string &url) {
    auto it = s_url_to_type.find(url);
    if (it == s_url_to_type.end()) {
        WarnL << "unknown rtp ext url type: " << url;
        return RtpExtType::padding;
    }
    return it->second;
}

const string &RtpExt::getExtUrl(RtpExtType type) {
    auto it = s_type_to_url.find(type);
    if (it == s_type_to_url.end()) {
        throw std::invalid_argument(string("未识别的rtp ext类型:") + to_string((int) type));
    }
    return it->second;
}

const char *RtpExt::getExtName(RtpExtType type) {
    // 用 X-macro 生成每个枚举值的 case 分支，#type 字符串化得到枚举名
#define XX(type, url) case RtpExtType::type: return #type;
    switch (type) {
        RTP_EXT_MAP(XX)
        default: return "unknown ext type";
    }
#undef XX
}

string RtpExt::dumpString() const {
    _StrPrinter printer;
    // 有专门解析接口的类型按字段格式化输出；其余类型（含 padding）输出枚举名与数据十六进制
    // 注意：各 getXxx() 会 CHECK 数据长度，长度不合法的扩展在这里也会抛异常
    switch (_type) {
        case RtpExtType::ssrc_audio_level : {
            bool vad;
            printer << "audio level:" << (int) getAudioLevel(&vad) << ", vad:" << vad;
            break;
        }
        case RtpExtType::abs_send_time : {
            printer << "abs send time:" << getAbsSendTime();
            break;
        }
        case RtpExtType::transport_cc : {
            printer << "twcc ext seq:" << getTransportCCSeq();
            break;
        }
        case RtpExtType::sdes_mid : {
            printer << "sdes mid:" << getSdesMid();
            break;
        }
        case RtpExtType::sdes_rtp_stream_id : {
            printer << "rtp stream id:" << getRtpStreamId();
            break;
        }
        case RtpExtType::sdes_repaired_rtp_stream_id : {
            printer << "rtp repaired stream id:" << getRepairedRtpStreamId();
            break;
        }
        case RtpExtType::video_timing : {
            uint8_t flags;
            uint16_t encode_start, encode_finish, packetization_complete, last_pkt_left_pacer, reserved_net0, reserved_net1;
            getVideoTiming(flags, encode_start, encode_finish, packetization_complete, last_pkt_left_pacer,
                           reserved_net0, reserved_net1);
            printer << "video timing, flags:" << (int) flags
                    << ",encode:" << encode_start << "-" << encode_finish
                    << ",packetization_complete:" << packetization_complete
                    << ",last_pkt_left_pacer:" << last_pkt_left_pacer
                    << ",reserved_net0:" << reserved_net0
                    << ",reserved_net1:" << reserved_net1;
            break;
        }
        case RtpExtType::video_content_type : {
            printer << "video content type:" << (int)getVideoContentType();
            break;
        }
        case RtpExtType::video_orientation : {
            bool camera_bit, flip_bit, first_rotation, second_rotation;
            getVideoOrientation(camera_bit, flip_bit, first_rotation, second_rotation);
            printer << "video orientation:" << camera_bit << "-" << flip_bit << "-" << first_rotation << "-" << second_rotation;
            break;
        }
        case RtpExtType::playout_delay : {
            uint16_t min_delay, max_delay;
            getPlayoutDelay(min_delay, max_delay);
            printer << "playout delay:" << min_delay << "-" << max_delay;
            break;
        }
        case RtpExtType::toffset : {
            printer << "toffset:" << getTransmissionOffset();
            break;
        }
        case RtpExtType::framemarking : {
            printer << "framemarking tid:" << (int)getFramemarkingTID();
            break;
        }
        default: {
            printer << getExtName(_type) << ", hex:" << hexdump(data(), size());
            break;
        }
    }
    return printer;
}

//https://tools.ietf.org/html/rfc6464
// 0                   1
//                    0 1 2 3 4 5 6 7 8 9 0 1 2 3 4 5
//                   +-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+
//                   |  ID   | len=0 |V| level       |
//                   +-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+
//
//              Figure 1: Sample Audio Level Encoding Using the
//                          One-Byte Header Format
//
//
//      0                   1                   2                   3
//      0 1 2 3 4 5 6 7 8 9 0 1 2 3 4 5 6 7 8 9 0 1 2 3 4 5 6 7 8 9 0 1
//     +-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+
//     |      ID       |     len=1     |V|    level    |    0 (pad)    |
//     +-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+
//
//              Figure 2: Sample Audio Level Encoding Using the
//                          Two-Byte Header Format
uint8_t RtpExt::getAudioLevel(bool *vad) const{
    CHECK(_type == RtpExtType::ssrc_audio_level && size() >= 1);
    // 只取第 1 字节：最高位为 V（voice activity），低 7bit 为电平（-dBov）；two-byte 格式下其后的填充字节忽略
    auto &byte = (*this)[0];
    if (vad) {
        *vad = byte & 0x80;
    }
    return byte & 0x7F;
}

//http://www.webrtc.org/experiments/rtp-hdrext/abs-send-time
// Wire format: 1-byte extension, 3 bytes of data. total 4 bytes extra per packet (plus shared 4 bytes for all extensions present: 2 byte magic word 0xBEDE, 2 byte # of extensions). Will in practice replace the “toffset” extension so we should see no long term increase in traffic as a result.  [AUTO-TRANSLATED:178290be]
// Wire format: 1-byte extension, 3 bytes of data. total 4 bytes extra per packet (plus shared 4 bytes for all extensions present: 2 byte magic word 0xBEDE, 2 byte # of extensions). Will in practice replace the “toffset” extension so we should see no long term increase in traffic as a result.
//
//Encoding: Timestamp is in seconds, 24 bit 6.18 fixed point, yielding 64s wraparound and 3.8us resolution (one increment for each 477 bytes going out on a 1Gbps interface).
//
//Relation to NTP timestamps: abs_send_time_24 = (ntp_timestamp_64 >> 14) & 0x00ffffff ; NTP timestamp is 32 bits for whole seconds, 32 bits fraction of second.
//
//Notes: Packets are time stamped when going out, preferably close to metal. Intermediate RTP relays (entities possibly altering the stream) should remove the extension or set its own timestamp.
uint32_t RtpExt::getAbsSendTime() const {
    CHECK(_type == RtpExtType::abs_send_time && size() >= 3);
    // 3 字节大端拼成 24bit 的 6.18 定点数，不做单位换算
    uint32_t ret = 0;
    ret |= (*this)[0] << 16;
    ret |= (*this)[1] << 8;
    ret |= (*this)[2];
    return ret;
}

//https://tools.ietf.org/html/draft-holmer-rmcat-transport-wide-cc-extensions-01
//     0                   1                   2                   3
//      0 1 2 3 4 5 6 7 8 9 0 1 2 3 4 5 6 7 8 9 0 1 2 3 4 5 6 7 8 9 0 1
//     +-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+
//     |       0xBE    |    0xDE       |           length=1            |
//     +-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+
//     |  ID   | L=1   |transport-wide sequence number | zero padding  |
//     +-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+
uint16_t RtpExt::getTransportCCSeq() const {
    CHECK(_type == RtpExtType::transport_cc && size() >= 2);
    // 前 2 字节为大端的 transport-wide 序号
    uint16_t ret;
    ret = (*this)[0] << 8;
    ret |= (*this)[1];
    return ret;
}

//https://tools.ietf.org/html/draft-ietf-avtext-sdes-hdr-ext-07
//    0                   1                   2                   3
//    0 1 2 3 4 5 6 7 8 9 0 1 2 3 4 5 6 7 8 9 0 1 2 3 4 5 6 7 8 9 0 1
//   +-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+
//   |  ID   |  len  | SDES Item text value ...                      |
//   +-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+
string RtpExt::getSdesMid() const {
    CHECK(_type == RtpExtType::sdes_mid && size() >= 1);
    // 经 operator std::string() 按数据长度拷贝（包内文本不以 0 结尾）
    return *this;
}


//https://tools.ietf.org/html/draft-ietf-avtext-rid-06
// 用于simulcast  [AUTO-TRANSLATED:59b2682f]
// Used for simulcast
//3.1.  RTCP 'RtpStreamId' SDES Extension
//
//        0 1 2 3 4 5 6 7 8 9 0 1 2 3 4 5 6 7 8 9 0 1 2 3 4 5 6 7 8 9 0 1
//       +-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+
//       |RtpStreamId=TBD|     length    | RtpStreamId                 ...
//       +-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+
//
//
//   The RtpStreamId payload is UTF-8 encoded and is not null-terminated.
//
//      RFC EDITOR NOTE: Please replace TBD with the assigned SDES
//      identifier value.

//3.2.  RTCP 'RepairedRtpStreamId' SDES Extension
//
//        0 1 2 3 4 5 6 7 8 9 0 1 2 3 4 5 6 7 8 9 0 1 2 3 4 5 6 7 8 9 0 1
//       +-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+
//       |Repaired...=TBD|     length    | RepairRtpStreamId           ...
//       +-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+
//
//
//   The RepairedRtpStreamId payload is UTF-8 encoded and is not null-
//   terminated.
//
//      RFC EDITOR NOTE: Please replace TBD with the assigned SDES
//      identifier value.

string RtpExt::getRtpStreamId() const {
    CHECK(_type == RtpExtType::sdes_rtp_stream_id && size() >= 1);
    return *this;
}

string RtpExt::getRepairedRtpStreamId() const {
    CHECK(_type == RtpExtType::sdes_repaired_rtp_stream_id && size() >= 1);
    return *this;
}


//http://www.webrtc.org/experiments/rtp-hdrext/video-timing
//Wire format: 1-byte extension, 13 bytes of data. Total 14 bytes extra per packet (plus 1-3 padding byte in some cases, plus shared 4 bytes for all extensions present: 2 byte magic word 0xBEDE, 2 byte # of extensions).
//
//First byte is a flags field. Defined flags:
//
//0x01 - extension is set due to timer.
//0x02 - extension is set because the frame is larger than usual.
//Both flags may be set at the same time. All remaining 6 bits are reserved and should be ignored.
//
//Next, 6 timestamps are stored as 16-bit values in big-endian order, representing delta from the capture time of a packet in ms. Timestamps are, in order:
//
//Encode start.
//Encode finish.
//Packetization complete.
//Last packet left the pacer.
//Reserved for network.
//Reserved for network (2).

void RtpExt::getVideoTiming(uint8_t &flags,
                            uint16_t &encode_start,
                            uint16_t &encode_finish,
                            uint16_t &packetization_complete,
                            uint16_t &last_pkt_left_pacer,
                            uint16_t &reserved_net0,
                            uint16_t &reserved_net1) const {
    CHECK(_type == RtpExtType::video_timing && size() >= 13);
    // 第 1 字节为 flags，之后 6 个 16bit 大端时间增量依次排列（字节下标 1~12）
    flags = (*this)[0];
    encode_start = (*this)[1] << 8 | (*this)[2];
    encode_finish = (*this)[3] << 8 | (*this)[4];
    packetization_complete = (*this)[5] << 8 | (*this)[6];
    last_pkt_left_pacer = (*this)[7] << 8 | (*this)[8];
    reserved_net0 = (*this)[9] << 8 | (*this)[10];
    reserved_net1 = (*this)[11] << 8 | (*this)[12];
}


//http://www.webrtc.org/experiments/rtp-hdrext/color-space
//  0                   1                   2                   3
//  0 1 2 3 4 5 6 7 8 9 0 1 2 3 4 5 6 7 8 9 0 1 2 3 4 5 6 7 8 9 0 1
// +-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+
// |  ID   | L = 3 |   primaries   |   transfer    |    matrix     |
// +-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+
// |range+chr.sit. |
// +-+-+-+-+-+-+-+-+
// 注：color-space 扩展目前只识别类型，未提供字段解析接口，dumpString() 中按十六进制输出


//http://www.webrtc.org/experiments/rtp-hdrext/video-content-type
//Values:
//0x00: Unspecified. Default value. Treated the same as an absence of an extension.
//0x01: Screenshare. Video stream is of a screenshare type.
// 0x02: 摄像头？  [AUTO-TRANSLATED:ce2acbbb]
// 0x02: Camera?
//Notes: Extension shoud be present only in the last packet of key-frames.
// If attached to other packets it should be ignored.
// If extension is absent, Unspecified value is assumed.
uint8_t RtpExt::getVideoContentType() const {
    CHECK(_type == RtpExtType::video_content_type && size() >= 1);
    return (*this)[0];
}

//http://www.3gpp.org/ftp/Specs/html-info/26114.htm
// 3GPP TS 26.114 CVO 数据字节布局（只用低 4bit）：
//    0 1 2 3 4 5 6 7
//   +-+-+-+-+-+-+-+-+
//   |0 0 0 0|C|F|R1|R0|
//   +-+-+-+-+-+-+-+-+
void RtpExt::getVideoOrientation(bool &camera_bit, bool &flip_bit, bool &first_rotation, bool &second_rotation) const {
    CHECK(_type == RtpExtType::video_orientation && size() >= 1);
    // 依次取出 C(bit3) / F(bit2) / R1(bit1) / R0(bit0)
    uint8_t byte = (*this)[0];
    camera_bit = (byte & 0x08) >> 3;
    flip_bit = (byte & 0x04) >> 2;
    first_rotation = (byte & 0x02) >> 1;
    second_rotation = byte & 0x01;
}

//http://www.webrtc.org/experiments/rtp-hdrext/playout-delay
// 0 1 2 3 4 5 6 7 8 9 0 1 2 3 4 5 6 7 8 9 0 1 2 3 4 5 6 7 8 9 0 1
//+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+
//|  ID   | len=2 |       MIN delay       |       MAX delay       |
//+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+
void RtpExt::getPlayoutDelay(uint16_t &min_delay, uint16_t &max_delay) const {
    CHECK(_type == RtpExtType::playout_delay && size() >= 3);
    // 3 字节大端拼成 24bit：高 12bit 为 MIN，低 12bit 为 MAX，单位均为 10ms，这里返回原始值
    uint32_t bytes = (*this)[0] << 16 | (*this)[1] << 8 | (*this)[2];
    min_delay = (bytes & 0x00FFF000) >> 12;
    max_delay = bytes & 0x00000FFF;
}

//urn:ietf:params:rtp-hdrext:toffset
//https://tools.ietf.org/html/rfc5450
//       0                   1                   2                   3
//       0 1 2 3 4 5 6 7 8 9 0 1 2 3 4 5 6 7 8 9 0 1 2 3 4 5 6 7 8 9 0 1
//      +-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+
//      |  ID   | len=2 |              transmission offset              |
//      +-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+
uint32_t RtpExt::getTransmissionOffset() const {
    CHECK(_type == RtpExtType::toffset && size() >= 3);
    // 3 字节大端拼成 24bit；RFC 5450 中该值为有符号数，这里未做符号扩展，负值会表现为较大的正数
    return (*this)[0] << 16 | (*this)[1] << 8 | (*this)[2];
}

//http://tools.ietf.org/html/draft-ietf-avtext-framemarking-07
//      0                   1                   2                   3
//	    0 1 2 3 4 5 6 7 8 9 0 1 2 3 4 5 6 7 8 9 0 1 2 3 4 5 6 7 8 9 0 1
//	   +-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+
//	   |  ID=? |  L=2  |S|E|I|D|B| TID |   LID         |    TL0PICIDX  |
//	   +-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+
uint8_t RtpExt::getFramemarkingTID() const {
    CHECK(_type == RtpExtType::framemarking && size() >= 3);
    // 第 1 字节为 S|E|I|D|B|TID(3bit)，取低 3bit；只接受 3 字节长格式，1 字节短格式（非分层流）会触发 CHECK 异常
    return (*this)[0] & 0x07;
}

void RtpExt::setExtId(uint8_t ext_id) {
    // id 0 是 padding，不能作为扩展 id；_ext 为空说明元素已被清除
    assert(ext_id > (int) RtpExtType::padding && _ext);
    if (_one_byte_ext) {
        // one-byte 格式 id 只有 4bit 且 15 保留，放不下时只能丢弃该扩展（抹成 padding）
        // 注：日志中把 ext_id 强转为 RtpExtType 取名字，打印出的名字与实际扩展类型无关
        if (ext_id >= 15) {
            WarnL << "One byte rtp ext can not store id " << (int)ext_id << "(" << getExtName((RtpExtType)ext_id) << ") big than 14";
            clearExt();
            return;
        }
        auto ptr = reinterpret_cast<RtpExtOneByte *>(_ext);
        ptr->setId(ext_id);
    } else {
        auto ptr = reinterpret_cast<RtpExtTwoByte *>(_ext);
        ptr->setId(ext_id);
    }
}

void RtpExt::clearExt(){
    assert(_ext);
    // 把元素头部 + 数据全部置 0：0 值字节在两种格式中都被视为 padding，接收端会逐字节跳过，
    // 从而在不改变包长度、不移动其它元素的前提下「删除」该扩展
    if (_one_byte_ext) {
        auto ptr = reinterpret_cast<RtpExtOneByte *>(_ext);
        memset(ptr, (int) RtpExtType::padding, RtpExtOneByte::kMinSize + ptr->getSize());
    } else {
        auto ptr = reinterpret_cast<RtpExtTwoByte *>(_ext);
        memset(ptr, (int) RtpExtType::padding, RtpExtTwoByte::kMinSize + ptr->getSize());
    }
    _type = RtpExtType::padding;
    _ext = nullptr;
}

void RtpExt::setType(RtpExtType type) {
    _type = type;
}

RtpExtType RtpExt::getType() const {
    return _type;
}

RtpExt::operator bool() const {
    return _ext != nullptr;
}

void RtpExtContext::addExtMap(const RtcMedia &m) {
    for (auto &ext : m.extmap) {
        // 未识别的 URI 会得到 RtpExtType::padding，同样会被记录（多个未识别 URI 中只有第一个能进入 type->id 表）
        auto ext_type = RtpExt::getExtType(ext.ext);
        _rtp_ext_id_to_type.emplace(ext.id, ext_type);
        _rtp_ext_type_to_id.emplace(ext_type, ext.id);
        // one-byte 格式只能表示 id 1~14；注意这里的判断条件是 > 15，id 恰为 15（RFC 8285 保留值）时不会置位
        if (ext.id > 15) {
            _need_two_bytes_ext = true;
        }
    }
}

// 注：「RtpExtContext::RtpExtContext::」中第二个 RtpExtContext 是注入类名（injected-class-name），等价于 RtpExtContext::
bool RtpExtContext::RtpExtContext::needTwoBytesExt() const {
    return _need_two_bytes_ext;
}

const std::map<uint8_t/*id*/, RtpExt/*data*/> &RtpExtContext::getExtMap() const {
    return _rtp_ext_map;
}

int RtpExtContext::getExtId(RtpExtType type) const {
    auto it = _rtp_ext_type_to_id.find(type);
    return it == _rtp_ext_type_to_id.end() ? -1 : it->second;
}

void RtpExtContext::setRid(uint32_t ssrc, const string &rid) {
    _ssrc_to_rid[ssrc] = rid;
}

const std::string &RtpExtContext::getRid() const {
    return _rid;
}

const RtpExt &RtpExtContext::getRtpExt(RtpExtType type) const {
    // 两级查找：类型 -> 协商 id -> 当前包中该 id 的扩展元素；任一级缺失都返回空对象
    auto it = _rtp_ext_type_to_id.find(type);
    if (it == _rtp_ext_type_to_id.end()) {
        return _empty_ext;
    }
    auto it2 = _rtp_ext_map.find(it->second);
    if (it2 == _rtp_ext_map.end()) {
        return _empty_ext;
    }
    return it2->second;
}

void RtpExtContext::changeRtpExt(const RtpExtContext &to) {
    for (auto &pr : _rtp_ext_map) {
        // 1. 已被清除的扩展（如 parseRtpExt 中未识别的 id，或上游已主动清除的 mid）跳过
        if (!pr.second) {
            continue;
        }
        // 2. 按扩展类型在目标上下文中查找协商的 id
        //    注：类型为 padding 的扩展（extmap 中存在但 URI 未识别）也会参与查找
        auto type = pr.second.getType();
        auto it = to._rtp_ext_type_to_id.find(type);
        if (it == to._rtp_ext_type_to_id.end()) {
            // 接收方不支持该rtp ext
            pr.second.clearExt();
            continue;
        }
        // 3. 原地改写为目标 id（one-byte 格式放不下时 setExtId 内部会改为清除）
        pr.second.setExtId(it->second);
    }
}

void RtpExtContext::parseRtpExt(const RtpHeader *header, size_t len) {
    string rid, repaired_rid;
    // 1. 丢弃上一个包的解析结果，重新解析本包的全部扩展元素
    _rtp_ext_map.clear();
    _rtp_ext_map = RtpExt::getExtValue(header, len);
    // 2. 按 extmap 为每个元素设置类型；未协商的 id 原地抹掉，并顺带取出 rid / repaired rid
    for (auto &pr : _rtp_ext_map) {
        auto it = _rtp_ext_id_to_type.find(pr.first);
        if (it == _rtp_ext_id_to_type.end()) {
            // TraceL << "接收rtp时,忽略不识别的rtp ext, id=" << (int) pr.first;  [AUTO-TRANSLATED:284d8a38]
            // TraceL << "Receiving rtp, ignoring unrecognized rtp ext, id=" << (int) pr.first;
            pr.second.clearExt();
            continue;
        }
        pr.second.setType(it->second);
        switch (it->second) {
            case RtpExtType::sdes_rtp_stream_id: rid = pr.second.getRtpStreamId(); break;
            case RtpExtType::sdes_repaired_rtp_stream_id: repaired_rid = pr.second.getRepairedRtpStreamId(); break;
            default: break;
        }
    }

    // 3. 确定本包的 rid：优先 rid 扩展，其次 repaired rid 扩展（RTX 包），
    //    都没有时回退到该 ssrc 已记录（setRid 预绑定或之前从扩展中学习到）的 rid
    if (rid.empty()) {
        rid = repaired_rid;
    }
    auto ssrc = ntohl(header->ssrc);
    if (rid.empty()) {
        // 注：operator[] 在 ssrc 未记录时会插入一个空 rid 条目
        // 获取rid  [AUTO-TRANSLATED:8ae4dffa]
        // Get rid
        rid = _ssrc_to_rid[ssrc];
    } else {
        // 设置rid  [AUTO-TRANSLATED:5e34819b]
        // Set rid
        auto it = _ssrc_to_rid.find(ssrc);
        if (it == _ssrc_to_rid.end() || it->second != rid) {
            _ssrc_to_rid[ssrc] = rid;
        }
    }
    // 4. 记录为当前包的 rid，供 getRid() 查询
    _rid = std::move(rid);
}

RtpExtBuilder::RtpExtBuilder(bool two_byte_ext)
    : _two_byte_ext(two_byte_ext) {
    // RTP扩展头保留字：0xBEDE(one-byte) 或 0x1000(two-byte)
    // RTP extension header reserved word: 0xBEDE (one-byte) or 0x1000 (two-byte)
    if (_two_byte_ext) {
        _buffer.append("\x10\x00", 2);
    } else {
        _buffer.append("\xBE\xDE", 2);
    }
    // 预留ext length字段（2字节），build()时回填
    // Reserve ext length field (2 bytes), filled in build()
    _buffer.append(2, 0);
}

void RtpExtBuilder::appendExt(uint8_t id, const char *data, uint8_t size) {
    // id 0 为 padding，不能作为扩展 id
    if (!id) {
        return;
    }
    if (_two_byte_ext) {
        // two-byte: ID(8bit) | L(8bit)，L 即数据长度，允许为 0
        _buffer.push_back(id);
        _buffer.push_back(size);
    } else if (size) {
        // one-byte 无法表示 0 长度数据，size 为 0 时整项跳过（头部和数据都不写）
        // one-byte: ID(4bit) | L-1(4bit)
        _buffer.push_back(static_cast<char>(id << 4 | (size - 1)));
    }
    if (size) {
        _buffer.append(data, size);
    }
}

void RtpExtBuilder::build() {
    // ext长度必须为4的整数倍，不足部分补0
    // Ext length must be a multiple of 4 bytes, pad with zeros
    auto padding = _buffer.size() % 4;
    if (padding) {
        _buffer.append(4 - padding, 0);
    }
    // 回填ext length（单位为32-bit word，即4字节）
    // Fill in ext length (unit: 32-bit words, i.e. 4 bytes)
    auto word_count = (_buffer.size() - 4) >> 2;
    _buffer[2] = static_cast<char>((word_count >> 8) & 0xFF);
    _buffer[3] = static_cast<char>(word_count & 0xFF);
}

const std::string &RtpExtBuilder::buffer() const {
    return _buffer;
}

}// namespace mediakit
