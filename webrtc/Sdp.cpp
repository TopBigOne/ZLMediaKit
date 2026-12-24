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
 * @file Sdp.cpp
 * @brief Sdp.h 的实现：SDP 条目的解析与生成、RtcSession 的 loadFrom/toString/toRtspSdp，
 *        以及 RtcConfigure 的 offer/answer 协商。类和接口的说明见 Sdp.h。
 *
 * 本文件内部还有：
 * - 配置项 rtc.preferredCodecA / rtc.preferredCodecV（音视频偏好编码列表）；
 * - SDP 条目工厂表 sdpItemCreator 及其注册函数；
 * - 方向属性（a=sendonly 等）的内部实现类；
 * - 协商用的静态辅助函数 matchDirection / mathDtlsRole / getAnswerMediaPort / toCodecArray。
 */

#include "Sdp.h"
#include "Rtsp/Rtsp.h"
#include "Common/config.h"
#include <cinttypes>

using namespace std;
using namespace toolkit;

namespace mediakit {

namespace Rtc {
/// 本文件配置项的公共前缀，对应配置文件中的 [rtc] 段
#define RTC_FIELD "rtc."
/// 音频偏好编码列表，逗号分隔、越靠前优先级越高；编码名需能被 getCodecId() 识别，无法识别的会被忽略
const string kPreferredCodecA = RTC_FIELD "preferredCodecA";
/// 视频偏好编码列表，逗号分隔、越靠前优先级越高；编码名需能被 getCodecId() 识别，无法识别的会被忽略
const string kPreferredCodecV = RTC_FIELD "preferredCodecV";
// 程序启动时（静态初始化阶段）写入两项配置的默认值；配置文件中的值会在之后加载时覆盖
static onceToken token([]() {
    mINI::Instance()[kPreferredCodecA] = "PCMA,PCMU,opus,mpeg4-generic";
    mINI::Instance()[kPreferredCodecV] = "H264,H265,AV1,VP9,VP8";
});
} // namespace Rtc

/**
 * @brief SDP 条目工厂函数类型
 * @param key   条目 key（type 字符或 a= 属性名），目前实现中未使用
 * @param value 待解析的值文本
 * @return 已经调用过 parse(value) 的条目对象；解析失败时抛出异常
 */
using onCreateSdpItem = function<SdpItem::Ptr(const string &key, const string &value)>;
/**
 * SDP 条目工厂表：key（不区分大小写）-> 工厂函数。
 * 行 type（"v"、"o"、"m"、"a" 等单字符）和 a= 属性名（"rtpmap"、"ssrc" 等）登记在同一张表里：
 * RtcSessionSdp::parse() 按行 type 查表，SdpAttr::parse() 按属性名查表；查不到时用 SdpCommon 原样保存。
 * 由 registerAllItem() 在第一次解析 SDP 时一次性填充（函数内 static 变量保证只执行一次且线程安全），之后只读。
 */
static map<string, onCreateSdpItem, StrCaseCompare> sdpItemCreator;

/**
 * @brief 把条目类型 Item 登记到工厂表，key 取自 Item 默认构造对象的 getKey()
 * @tparam Item SdpItem 子类，必须可以默认构造
 * @note key 已存在时 emplace 不会覆盖，先登记的生效
 */
template <typename Item>
void registerSdpItem() {
    onCreateSdpItem func = [](const string &key, const string &value) {
        auto ret = std::make_shared<Item>();
        ret->parse(value);
        return ret;
    };
    Item item;
    sdpItemCreator.emplace(item.getKey(), std::move(func));
}

/**
 * @brief 方向属性的公共接口。RtcSdpBase::getDirection() 通过 dynamic_pointer_cast 到本接口来识别方向属性，
 *        不需要比较属性名。
 */
class DirectionInterface {
public:
    /// @return 该属性表示的方向
    virtual RtpDirection getDirection() const = 0;
};

/// a=sendonly（解析用），key 就是方向名，没有值
class SdpDirectionSendonly : public SdpItem, public DirectionInterface {
public:
    /// @return "sendonly"
    const char *getKey() const override { return getRtpDirectionString(getDirection()); }
    /// @return RtpDirection::sendonly
    RtpDirection getDirection() const override { return RtpDirection::sendonly; }
};

/// a=recvonly（解析用）
class SdpDirectionRecvonly : public SdpItem, public DirectionInterface {
public:
    /// @return "recvonly"
    const char *getKey() const override { return getRtpDirectionString(getDirection()); }
    /// @return RtpDirection::recvonly
    RtpDirection getDirection() const override { return RtpDirection::recvonly; }
};

/// a=sendrecv（解析用）
class SdpDirectionSendrecv : public SdpItem, public DirectionInterface {
public:
    /// @return "sendrecv"
    const char *getKey() const override { return getRtpDirectionString(getDirection()); }
    /// @return RtpDirection::sendrecv
    RtpDirection getDirection() const override { return RtpDirection::sendrecv; }
};

/// a=inactive（解析用）
class SdpDirectionInactive : public SdpItem, public DirectionInterface {
public:
    /// @return "inactive"
    const char *getKey() const override { return getRtpDirectionString(getDirection()); }
    /// @return RtpDirection::inactive
    RtpDirection getDirection() const override { return RtpDirection::inactive; }
};

/**
 * @brief 方向在运行时指定的方向属性，生成 SDP 时使用（RtcSession::toRtcSessionSdp）。
 *        没有登记到工厂表，因为它不能默认构造，解析时用上面四个固定方向的类。
 */
class DirectionInterfaceImp : public SdpItem, public DirectionInterface {
public:
    /**
     * @brief 构造
     * @param direct 方向，不应为 invalid（否则 key 为 "invalid"）
     */
    DirectionInterfaceImp(RtpDirection direct) { direction = direct; }
    /// @return 方向名，如 "recvonly"
    const char *getKey() const override { return getRtpDirectionString(getDirection()); }
    /// @return 构造时指定的方向
    RtpDirection getDirection() const override { return direction; }

private:
    /// 构造时指定的方向
    RtpDirection direction;
};

/**
 * @brief 把所有支持的 SDP 条目类型登记到 sdpItemCreator
 * @return 固定返回 true，只是为了让调用方能用函数内 static 变量保证只执行一次
 */
static bool registerAllItem() {
    // 1. 只保存原始字符串的单字符行（v/s/i/u/e/p/z/k/r）
    registerSdpItem<SdpString<'v'>>();
    registerSdpItem<SdpString<'s'>>();
    registerSdpItem<SdpString<'i'>>();
    registerSdpItem<SdpString<'u'>>();
    registerSdpItem<SdpString<'e'>>();
    registerSdpItem<SdpString<'p'>>();
    registerSdpItem<SdpString<'z'>>();
    registerSdpItem<SdpString<'k'>>();
    registerSdpItem<SdpString<'r'>>();
    // 2. 需要拆分字段的行：t/o/c/b/m，以及 a= 行的外壳 SdpAttr
    registerSdpItem<SdpTime>();
    registerSdpItem<SdpOrigin>();
    registerSdpItem<SdpConnection>();
    registerSdpItem<SdpBandwidth>();
    registerSdpItem<SdpMedia>();
    registerSdpItem<SdpAttr>();
    // 3. 有专门解析类的 a= 属性，按属性名登记
    registerSdpItem<SdpAttrGroup>();
    registerSdpItem<SdpAttrMsidSemantic>();
    registerSdpItem<SdpAttrRtcp>();
    registerSdpItem<SdpAttrIceUfrag>();
    registerSdpItem<SdpAttrIcePwd>();
    registerSdpItem<SdpAttrIceOption>();
    registerSdpItem<SdpAttrFingerprint>();
    registerSdpItem<SdpAttrSetup>();
    registerSdpItem<SdpAttrMid>();
    registerSdpItem<SdpAttrExtmap>();
    registerSdpItem<SdpAttrRtpMap>();
    registerSdpItem<SdpAttrRtcpFb>();
    registerSdpItem<SdpAttrFmtp>();
    registerSdpItem<SdpAttrSSRC>();
    registerSdpItem<SdpAttrSSRCGroup>();
    registerSdpItem<SdpAttrSctpMap>();
    registerSdpItem<SdpAttrCandidate>();
    // 4. 四个方向属性：属性名就是方向名，没有值
    registerSdpItem<SdpDirectionSendonly>();
    registerSdpItem<SdpDirectionRecvonly>();
    registerSdpItem<SdpDirectionSendrecv>();
    registerSdpItem<SdpDirectionInactive>();
    // 5. 其它属性：msid、extmap-allow-mixed 只保存原值；rid、simulcast 用于 RFC 8853 风格的 simulcast
    registerSdpItem<SdpAttrMsid>();
    registerSdpItem<SdpAttrExtmapAllowMixed>();
    registerSdpItem<SdpAttrRid>();
    registerSdpItem<SdpAttrSimulcast>();
    return true;
}

/// a=setup 取值字符串到 DtlsRole 的映射表，不区分大小写；静态初始化后只读
static map<string, DtlsRole, StrCaseCompare> dtls_role_map = {
        {"active",  DtlsRole::active},
        {"passive", DtlsRole::passive},
        {"actpass", DtlsRole::actpass}
};

DtlsRole getDtlsRole(const string &str) {
    auto it = dtls_role_map.find(str);
    return it == dtls_role_map.end() ? DtlsRole::invalid : it->second;
}

const char *getDtlsRoleString(DtlsRole role) {
    switch (role) {
        case DtlsRole::active: return "active";
        case DtlsRole::passive: return "passive";
        case DtlsRole::actpass: return "actpass";
        default: return "invalid";
    }
}

/// 方向属性名到 RtpDirection 的映射表，不区分大小写；静态初始化后只读
static map<string, RtpDirection, StrCaseCompare> direction_map = {
        {"sendonly", RtpDirection::sendonly},
        {"recvonly", RtpDirection::recvonly},
        {"sendrecv", RtpDirection::sendrecv},
        {"inactive", RtpDirection::inactive}
};

RtpDirection getRtpDirection(const string &str) {
    auto it = direction_map.find(str);
    return it == direction_map.end() ? RtpDirection::invalid : it->second;
}

const char *getRtpDirectionString(RtpDirection val) {
    switch (val) {
        case RtpDirection::sendonly: return "sendonly";
        case RtpDirection::recvonly: return "recvonly";
        case RtpDirection::sendrecv: return "sendrecv";
        case RtpDirection::inactive: return "inactive";
        default: return "invalid";
    }
}

//////////////////////////////////////////////////////////////////////////////////////////

string RtcSdpBase::toString() const {
    _StrPrinter printer;
    for (auto &item : items) {
        printer << item->getKey() << "=" << item->toString() << "\r\n";
    }
    return printer;
}

RtpDirection RtcSdpBase::getDirection() const {
    // 方向属性都实现了 DirectionInterface，所以按接口类型识别，不用比较属性名；取第一个出现的
    for (auto &item : items) {
        auto attr = dynamic_pointer_cast<SdpAttr>(item);
        if (attr) {
            auto dir = dynamic_pointer_cast<DirectionInterface>(attr->detail);
            if (dir) {
                return dir->getDirection();
            }
        }
    }
    return RtpDirection::invalid;
}

SdpItem::Ptr RtcSdpBase::getItem(char key_c, const char *attr_key) const {
    std::string key(1, key_c);
    for (auto item : items) {
        if (strcasecmp(item->getKey(), key.data()) == 0) {
            if (!attr_key) {
                return item;
            }
            // 按属性名查找：拆开 SdpAttr 外壳，比较并返回 detail
            auto attr = dynamic_pointer_cast<SdpAttr>(item);
            if (attr && !strcasecmp(attr->detail->getKey(), attr_key)) {
                return attr->detail;
            }
        }
    }
    return SdpItem::Ptr();
}

//////////////////////////////////////////////////////////////////////////
int RtcSessionSdp::getVersion() const {
    return atoi(getStringItem('v').data());
}

SdpOrigin RtcSessionSdp::getOrigin() const {
    return getItemClass<SdpOrigin>('o');
}

string RtcSessionSdp::getSessionName() const {
    return getStringItem('s');
}

string RtcSessionSdp::getSessionInfo() const {
    return getStringItem('i');
}

SdpTime RtcSessionSdp::getSessionTime() const {
    return getItemClass<SdpTime>('t');
}

SdpConnection RtcSessionSdp::getConnection() const {
    return getItemClass<SdpConnection>('c');
}

SdpBandwidth RtcSessionSdp::getBandwidth() const {
    return getItemClass<SdpBandwidth>('b');
}

string RtcSessionSdp::getUri() const {
    return getStringItem('u');
}

string RtcSessionSdp::getEmail() const {
    return getStringItem('e');
}

string RtcSessionSdp::getPhone() const {
    return getStringItem('p');
}

string RtcSessionSdp::getTimeZone() const {
    return getStringItem('z');
}

string RtcSessionSdp::getEncryptKey() const {
    return getStringItem('k');
}

string RtcSessionSdp::getRepeatTimes() const {
    return getStringItem('r');
}

//////////////////////////////////////////////////////////////////////

void RtcSessionSdp::parse(const string &str) {
    // 1. 第一次调用时登记全部条目类型；函数内 static 变量的初始化是线程安全的，且只执行一次
    static auto flag = registerAllItem();
    // 当前所在的媒体段；为 nullptr 表示还在会话级（第一个 m= 之前）
    RtcSdpBase *media = nullptr;
    // 2. 按 '\n' 分行，每行再 trim 去掉 '\r' 和首尾空白，因此 CRLF 和 LF 都能处理
    auto lines = split(str, "\n");
    // 用于在同一段内去掉完全相同的重复行
    std::set<std::string> line_set;
    for (auto &line : lines) {
        trim(line);
        // 3. 跳过不符合 "<单字符>=<值>" 格式的行（空行、过短的行、第二个字符不是 '='）
        if (line.size() < 3 || line[1] != '=') {
            continue;
        }

        // 4. 同一段内完全相同的行只保留第一次出现的，后面的重复行直接丢弃
        if (!line_set.emplace(line).second) {
            continue;
        }

        auto key = line.substr(0, 1);
        auto value = line.substr(2);
        // 5. 遇到 m= 行就开始一个新的媒体段；去重集合按段重置，不同 m-line 中相同的属性行都会保留
        if (!strcasecmp(key.data(), "m")) {
            // medias 扩容会使之前的元素地址失效，但 media 只指向刚加入的最后一个元素，所以是安全的
            medias.emplace_back(RtcSdpBase());
            media = &medias.back();
            line_set.clear();
        }

        // 6. 按行 type 查工厂表创建条目（a= 行会在 SdpAttr::parse 中再按属性名查表）；
        //    没登记的 type 用 SdpCommon 原样保存。解析失败的异常直接向上抛出
        SdpItem::Ptr item;
        auto it = sdpItemCreator.find(key);
        if (it != sdpItemCreator.end()) {
            item = it->second(key, value);
        } else {
            item = std::make_shared<SdpCommon>(key);
            item->parse(value);
        }
        // 7. 加入当前所在的段
        if (media) {
            media->addItem(std::move(item));
        } else {
            addItem(std::move(item));
        }
    }
}

string RtcSessionSdp::toString() const {
    _StrPrinter printer;
    printer << RtcSdpBase::toString();
    for (auto &media : medias) {
        printer << media.toString();
    }

    return printer;
}

//////////////////////////////////////////////////////////////////////////////////////////

/**
 * CHECK_SDP(exp)：SdpItem 子类 parse() 中使用的断言宏。exp 为假时抛出 toolkit::AssertFailedException，
 * 异常信息包含条目 key 和原始文本。只能在 SdpItem 成员函数中使用，并要求当前作用域中有名为 str 的变量。
 */
#define CHECK_SDP(exp) CHECK(exp, "解析sdp ", getKey(), " 字段失败:", str)

void SdpTime::parse(const string &str) {
    CHECK_SDP(sscanf(str.data(), "%" SCNu64 " %" SCNu64, &start, &stop) == 2);
}

string SdpTime::toString() const {
    if (value.empty()) {
        value = to_string(start) + " " + to_string(stop);
    }
    return SdpItem::toString();
}

void SdpOrigin::parse(const string &str) {
    auto vec = split(str, " ");
    CHECK_SDP(vec.size() == 6);
    username = vec[0];
    session_id = vec[1];
    session_version = vec[2];
    nettype = vec[3];
    addrtype = vec[4];
    address = vec[5];
}

string SdpOrigin::toString() const {
    if (value.empty()) {
        value = username + " " + session_id + " " + session_version + " " + nettype + " " + addrtype + " " + address;
    }
    return SdpItem::toString();
}

void SdpConnection::parse(const string &str) {
    auto vec = split(str, " ");
    CHECK_SDP(vec.size() == 3);
    nettype = vec[0];
    addrtype = vec[1];
    address = vec[2];
}

string SdpConnection::toString() const {
    if (value.empty()) {
        value = nettype + " " + addrtype + " " + address;
    }
    return SdpItem::toString();
}

void SdpBandwidth::parse(const string &str) {
    auto vec = split(str, ":");
    CHECK_SDP(vec.size() == 2);
    bwtype = vec[0];
    bandwidth = atoi(vec[1].data());
}

string SdpBandwidth::toString() const {
    if (value.empty()) {
        value = bwtype + ":" + to_string(bandwidth);
    }
    return SdpItem::toString();
}

void SdpMedia::parse(const string &str) {
    auto vec = split(str, " ");
    // 至少需要 media、port、proto 和一个 fmt
    CHECK_SDP(vec.size() >= 4);
    // 只支持 video / audio / application 三种媒体类型
    type = getTrackType(vec[0]);
    CHECK_SDP(type != TrackInvalid);
    // "<port>/<number of ports>" 形式时，atoi 只取 '/' 前面的端口
    port = atoi(vec[1].data());
    proto = vec[2];
    for (size_t i = 3; i < vec.size(); ++i) {
        fmts.emplace_back(vec[i]);
    }
}

string SdpMedia::toString() const {
    if (value.empty()) {
        value = string(getTrackString(type)) + " " + to_string(port) + " " + proto;
        for (auto fmt : fmts) {
            value += ' ';
            value += fmt;
        }
    }
    return SdpItem::toString();
}

void SdpAttr::parse(const string &str) {
    // 按第一个 ':' 拆分属性名和属性值；没有 ':' 时（如 "rtcp-mux"）属性值为空。属性值中的 ':'（如 fingerprint）不受影响
    auto pos = str.find(':');
    auto key = pos == string::npos ? str : str.substr(0, pos);
    auto value = pos == string::npos ? string() : str.substr(pos + 1);
    // 按属性名创建具体的属性对象；没登记的属性用 SdpCommon 原样保存
    auto it = sdpItemCreator.find(key);
    if (it != sdpItemCreator.end()) {
        detail = it->second(key, value);
    } else {
        detail = std::make_shared<SdpCommon>(key);
        detail->parse(value);
    }
}

string SdpAttr::toString() const {
    if (value.empty()) {
        auto detail_value = detail->toString();
        // 值为空的属性（如 rtcp-mux、sendrecv）只输出属性名，不带 ':'
        if (detail_value.empty()) {
            value = detail->getKey();
        } else {
            value = string(detail->getKey()) + ":" + detail_value;
        }
    }
    return SdpItem::toString();
}

void SdpAttrGroup::parse(const string &str) {
    auto vec = split(str, " ");
    CHECK_SDP(vec.size() >= 2);
    type = vec[0];
    vec.erase(vec.begin());
    mids = std::move(vec);
}

string SdpAttrGroup::toString() const {
    if (value.empty()) {
        value = type;
        for (auto mid : mids) {
            value += ' ';
            value += mid;
        }
    }
    return SdpItem::toString();
}

void SdpAttrMsidSemantic::parse(const string &str) {
    // split 会丢弃空字段，所以 ": WMS" 这种冒号后带空格的写法也能正确拆出 "WMS"
    auto vec = split(str, " ");
    CHECK_SDP(vec.size() >= 1);
    msid = vec[0];
    token = vec.size() > 1 ? vec[1] : "";
}

string SdpAttrMsidSemantic::toString() const {
    if (value.empty()) {
        // 前导空格是为了输出与 Chrome 一致的 "a=msid-semantic: WMS" 格式
        if (token.empty()) {
            value = string(" ") + msid;
        } else {
            value = string(" ") + msid + " " + token;
        }
    }
    return SdpItem::toString();
}

void SdpAttrRtcp::parse(const string &str) {
    auto vec = split(str, " ");
    CHECK_SDP(vec.size() == 4);
    port = atoi(vec[0].data());
    nettype = vec[1];
    addrtype = vec[2];
    address = vec[3];
}

string SdpAttrRtcp::toString() const {
    if (value.empty()) {
        value = to_string(port) + " " + nettype + " " + addrtype + " " + address;
    }
    return SdpItem::toString();
}

void SdpAttrIceOption::parse(const string &str) {
    // 选项以空格分隔，只识别 trickle 和 renomination，其它选项（如 ice2）忽略
    auto vec = split(str, " ");
    for (auto &v : vec) {
        if (!strcasecmp(v.data(), "trickle")) {
            trickle = true;
            continue;
        }
        if (!strcasecmp(v.data(), "renomination")) {
            renomination = true;
            continue;
        }
    }
}

string SdpAttrIceOption::toString() const {
    // 两个选项都为 false 时 value 保持为空；生成端只在至少有一个选项时才添加本属性
    if (value.empty()) {
        if (trickle && renomination) {
            value = "trickle renomination";
        } else if (trickle) {
            value = "trickle";
        } else if (renomination) {
            value = "renomination";
        }
    }
    return value;
}

void SdpAttrFingerprint::parse(const string &str) {
    auto vec = split(str, " ");
    CHECK_SDP(vec.size() == 2);
    algorithm = vec[0];
    hash = vec[1];
}

string SdpAttrFingerprint::toString() const {
    if (value.empty()) {
        value = algorithm + " " + hash;
    }
    return SdpItem::toString();
}

void SdpAttrSetup::parse(const string &str) {
    // 只接受 active / passive / actpass，RFC 4145 中的 holdconn 等其它值视为解析失败
    role = getDtlsRole(str);
    CHECK_SDP(role != DtlsRole::invalid);
}

string SdpAttrSetup::toString() const {
    if (value.empty()) {
        value = getDtlsRoleString(role);
    }
    return SdpItem::toString();
}

void SdpAttrExtmap::parse(const string &str) {
    // URI 最长 127 字符，方向字符串最长 31 字符
    char buf[128] = { 0 };
    char direction_buf[32] = { 0 };
    // 1. 先按带方向的 "<id>/<direction> <uri>" 解析
    if (sscanf(str.data(), "%" SCNd8 "/%31[^ ] %127s", &id, direction_buf, buf) != 3) {
        // 2. 失败时按不带方向的 "<id> <uri>" 解析；没写方向时按 RFC 8285 视为 sendrecv
        CHECK_SDP(sscanf(str.data(), "%" SCNd8 " %127s", &id, buf) == 2);
        direction = RtpDirection::sendrecv;
    } else {
        // 方向字符串无法识别时得到 RtpDirection::invalid，不报错
        direction = getRtpDirection(direction_buf);
    }
    // 3. %127s 只读到第一个空白，URI 之后可选的扩展属性会被丢弃
    ext = buf;
}

string SdpAttrExtmap::toString() const {
    if (value.empty()) {
        // sendrecv 是默认方向，和 invalid 一样都不输出 "/<direction>"
        if (direction == RtpDirection::invalid || direction == RtpDirection::sendrecv) {
            value = to_string((int)id) + " " + ext;
        } else {
            value = to_string((int)id) + "/" + getRtpDirectionString(direction) + " " + ext;
        }
    }
    return SdpItem::toString();
}

void SdpAttrRtpMap::parse(const string &str) {
    // 编码名最长 31 字符
    char buf[32] = { 0 };
    // 1. 先按带声道数的 "<pt> <codec>/<clock>/<channels>" 解析（如 "111 opus/48000/2"）
    if (sscanf(str.data(), "%" SCNu8 " %31[^/]/%" SCNd32 "/%" SCNd32, &pt, buf, &sample_rate, &channel) != 4) {
        // 2. 失败时按 "<pt> <codec>/<clock>" 解析（如 "96 VP8/90000"），仍失败则抛出异常
        CHECK_SDP(sscanf(str.data(), "%" SCNu8 " %31[^/]/%" SCNd32, &pt, buf, &sample_rate) == 3);
        if (getTrackType(getCodecId(buf)) == TrackAudio) {
            // 未指定通道数时，且为音频时，那么通道数默认为1  [AUTO-TRANSLATED:bd128fbd]
            // If the number of channels is not specified and it is audio, the number of channels defaults to 1
            channel = 1;
        }
    }
    codec = buf;
}

string SdpAttrRtpMap::toString() const {
    if (value.empty()) {
        value = to_string((int)pt) + " " + codec + "/" + to_string(sample_rate);
        if (channel) {
            value += '/';
            value += to_string(channel);
        }
    }
    return SdpItem::toString();
}

void SdpAttrRtcpFb::parse(const string &str_in) {
    // 末尾补一个 '\n'，让 %31[^\n] 能把 pt 之后到行尾的全部内容（可能含空格，如 "nack pli"）读出来
    auto str = str_in + "\n";
    // 反馈类型最长 31 字符
    char rtcp_type_buf[32] = { 0 };
    CHECK_SDP(sscanf(str.data(), "%" SCNu8 " %31[^\n]", &pt, rtcp_type_buf) == 2);
    rtcp_type = rtcp_type_buf;
}

string SdpAttrRtcpFb::toString() const {
    if (value.empty()) {
        value = to_string((int)pt) + " " + rtcp_type;
    }
    return SdpItem::toString();
}

void SdpAttrFmtp::parse(const string &str) {
    auto pos = str.find(' ');
    // 兼容 a=fmtp:<pt> 不带参数的情况(部分摄像机/NVR 的 SDP 如此)，它等价于没有 fmtp 参数，
    // 不能按解析失败处理，否则整段 SDP 解析失败，WebRTC 播放会直接返回 400
    // Compatible with a=fmtp:<pt> without parameters (as some cameras/NVRs write it): it means no
    // fmtp parameter, and must not fail the whole SDP parsing which breaks WebRTC playback with 400
    if (pos == string::npos) {
        CHECK_SDP(!str.empty());
        pt = atoi(str.data());
        return;
    }
    pt = atoi(str.substr(0, pos).data());
    // 参数部分以 ';' 分隔，每项去掉首尾空白后再按第一个 '=' 拆成 key/value；没有 '=' 的项 value 为空
    // 同名 key（不区分大小写）重复出现时，map::emplace 只保留第一个
    auto vec = split(str.substr(pos + 1), ";");
    for (auto &item : vec) {
        trim(item);
        auto pos = item.find('=');
        if (pos == string::npos) {
            fmtp.emplace(std::make_pair(item, ""));
        } else {
            fmtp.emplace(std::make_pair(item.substr(0, pos), item.substr(pos + 1)));
        }
    }
    // 有参数部分却一个参数都没解析出来（例如 "96 ;"，split 会丢弃空字段）时视为解析失败
    CHECK_SDP(!fmtp.empty());
}

string SdpAttrFmtp::toString() const {
    if (value.empty()) {
        value = to_string((int)pt);
        // 第一个参数前用空格，之后用 ';' 分隔；输出顺序为 map 的 key 顺序（不区分大小写的字典序）
        int i = 0;
        for (auto &pr : fmtp) {
            value += (i++ ? ';' : ' ');
            value += pr.first;
            if (!pr.second.empty()) {
                value += "=" + pr.second;
            }
        }
    }
    return SdpItem::toString();
}

void SdpAttrSSRC::parse(const string &str_in) {
    // 末尾补 '\n'，让 %127[^\n] 能读到行尾
    auto str = str_in + '\n';
    // 属性名最长 31 字符，属性值最长 127 字符（超出部分被截断）
    char attr_buf[32] = { 0 };
    char attr_val_buf[128] = { 0 };
    // 1. 带值的写法 "<ssrc> <attr>:<value>"；value 取冒号后到行尾的全部内容，可以包含空格（如 msid）
    if (3 == sscanf(str.data(), "%" SCNu32 " %31[^:]:%127[^\n]", &ssrc, attr_buf, attr_val_buf)) {
        attribute = attr_buf;
        attribute_value = attr_val_buf;
    // 2. 不带值的写法 "<ssrc> <attr>"（格式串中 %31s 后面的 "[^\n]" 只是普通字符，不参与转换）
    } else if (2 == sscanf(str.data(), "%" SCNu32 " %31s[^\n]", &ssrc, attr_buf)) {
        attribute = attr_buf;
    } else {
        CHECK_SDP(0);
    }
}

string SdpAttrSSRC::toString() const {
    if (value.empty()) {
        value = to_string(ssrc) + ' ';
        value += attribute;
        if (!attribute_value.empty()) {
            value += ':';
            value += attribute_value;
        }
    }
    return SdpItem::toString();
}

void SdpAttrSSRCGroup::parse(const string &str) {
    auto vec = split(str, " ");
    // 语义 + 至少 2 个 SSRC
    CHECK_SDP(vec.size() >= 3);
    type = std::move(vec[0]);
    // 只支持 FID 和 SIM，其它语义（如 FEC-FR）会让整份 SDP 解析失败
    CHECK(isFID() || isSIM());
    vec.erase(vec.begin());
    // 用 atoll 再截断为 uint32_t，避免 atoi 在 SSRC 大于 INT32_MAX 时溢出；非数字字段得到 0，不报错
    for (auto ssrc : vec) {
        ssrcs.emplace_back((uint32_t)atoll(ssrc.data()));
    }
}

string SdpAttrSSRCGroup::toString() const {
    if (value.empty()) {
        value = type;
        // 最少要求2个ssrc  [AUTO-TRANSLATED:968acb83]
        // At least 2 SSRCs are required
        CHECK(ssrcs.size() >= 2);
        for (auto &ssrc : ssrcs) {
            value += ' ';
            value += to_string(ssrc);
        }
    }
    return SdpItem::toString();
}

void SdpAttrSctpMap::parse(const string &str) {
    // 应用协议名最长 63 字符；port、subtypes、streams 三个字段都必须存在
    char subtypes_buf[64] = { 0 };
    CHECK_SDP(3 == sscanf(str.data(), "%" SCNu16 " %63[^ ] %" SCNd32, &port, subtypes_buf, &streams));
    subtypes = subtypes_buf;
}

string SdpAttrSctpMap::toString() const {
    if (value.empty()) {
        value = to_string(port);
        value += ' ';
        value += subtypes;
        value += ' ';
        value += to_string(streams);
    }
    return SdpItem::toString();
}

void SdpAttrCandidate::parse(const string &str) {
    // 各字段的缓冲区上限：foundation 32 字符（RFC 规定最长 32）、transport 15、address 63、type 15
    char foundation_buf[40] = { 0 };
    char transport_buf[16] = { 0 };
    char address_buf[64] = { 0 };
    char type_buf[16] = { 0 };

    // 1. 解析前 7 个必选字段，中间的 "typ" 是字面量；任何一个缺失都抛出异常
    // https://datatracker.ietf.org/doc/html/rfc5245#section-15.1
    CHECK_SDP(sscanf(str.data(), "%32[^ ] %" SCNu32 " %15[^ ] %" SCNu32 " %63[^ ] %" SCNu16 " typ %15[^ ]",
            foundation_buf, &component, transport_buf, &priority, address_buf, &port, type_buf) == 7);
    foundation = foundation_buf;
    transport = transport_buf;
    address = address_buf;
    type = type_buf;
    // 2. 从 cand-type 之后开始解析扩展属性对（如 "raddr 1.2.3.4 rport 5000 generation 0"）
    //    注意：这里用 str.find(type) 找第一次出现的位置，如果前面的字段中恰好含有同样的子串会定位错误
    auto pos = str.find(type);
    if (pos != string::npos) {
        auto remain = str.substr(pos + type.size());
        trim(remain);
        if (!remain.empty()) {
            auto vec = split(remain, " ");
            // 3. 两两配对：key 为空时当前项作为名称，否则作为值并输出一对。
            //    依赖 std::move 之后 key 变为空串（主流标准库如此，但标准只保证"有效但未指定"）；
            //    个数为奇数时最后一个名称被丢弃
            string key;
            for (auto &item : vec) {
                if (key.empty()) {
                    key = item;
                } else {
                    arr.emplace_back(std::make_pair(std::move(key), std::move(item)));
                }
            }
        }
    }
}

string SdpAttrCandidate::toString() const {
    if (value.empty()) {
        value = foundation + " " + to_string(component) + " " + transport + " " + to_string(priority) + " " + address + " " + to_string(port) + " typ " + type;
        for (auto &pr : arr) {
            value += ' ';
            value += pr.first;
            value += ' ';
            value += pr.second;
        }
    }
    return SdpItem::toString();
}

void SdpAttrSimulcast::parse(const string &str) {
    // https://www.meetecho.com/blog/simulcast-janus-ssrc/
    // a=simulcast:send/recv q;h;f
    // a=simulcast:send/recv [rid=]q;h;f
    // a=simulcast: recv h;m;l
    //
    // split 会丢弃空字段，所以冒号后的前导空格不影响；必须正好是 "<方向> <rid列表>" 两段
    auto vec = split(str, " ");
    CHECK_SDP(vec.size() == 2);
    direction = vec[0];
    rids = split(vec[1], ";");
}

string SdpAttrSimulcast::toString() const {
    if (value.empty()) {
        value = direction + " ";
        bool first = true;
        for (auto &rid : rids) {
            if (first) {
                first = false;
            } else {
                value += ';';
            }
            value += rid;
        }
    }
    return SdpItem::toString();
}

void SdpAttrRid::parse(const string &str) {
    // 只取 rid 和方向两个字段，之后的限制参数（如 pt=、max-width=）忽略
    auto vec = split(str, " ");
    CHECK(vec.size() >= 2);
    rid = vec[0];
    direction = vec[1];
}

string SdpAttrRid::toString() const {
    if (value.empty()) {
        value = rid + " " + direction;
    }
    return SdpItem::toString();
}

void RtcSession::loadFrom(const string &str) {
    // 1. 文本层解析：拆成会话级条目和各媒体段，语法错误在这里抛出异常
    RtcSessionSdp sdp;
    sdp.parse(str);

    // 2. 读取会话级字段；不存在的字段得到默认值（见 RtcSessionSdp 各 getXxx 的说明）
    version = sdp.getVersion();
    origin = sdp.getOrigin();
    session_name = sdp.getSessionName();
    session_info = sdp.getSessionInfo();
    connection = sdp.getConnection();
    time = sdp.getSessionTime();
    msid_semantic = sdp.getItemClass<SdpAttrMsidSemantic>('a', "msid-semantic");
    // 3. 逐个媒体段转换为 RtcMedia
    for (auto &media : sdp.medias) {
        // 3.1 m= 行与基本字段（每个媒体段的第一个条目一定是 m= 行）
        auto mline = media.getItemClass<SdpMedia>('m');
        this->media.emplace_back();
        auto &rtc_media = this->media.back();
        rtc_media.mid = media.getStringItem('a', "mid");
        rtc_media.proto = mline.proto;
        rtc_media.type = mline.type;
        rtc_media.port = mline.port;
        rtc_media.addr = media.getItemClass<SdpConnection>('c');
        rtc_media.bandwidth = media.getItemClass<SdpBandwidth>('b');
        // 3.2 ICE / DTLS 参数。注意 ice-ufrag、ice-pwd、ice-options、ice-lite、setup 只读取媒体级属性，
        //     会话级的这些属性会被忽略；只有 fingerprint 在媒体级缺失时回退到会话级
        rtc_media.ice_ufrag = media.getStringItem('a', "ice-ufrag");
        rtc_media.ice_pwd = media.getStringItem('a', "ice-pwd");
        rtc_media.role = media.getItemClass<SdpAttrSetup>('a', "setup").role;
        rtc_media.fingerprint = media.getItemClass<SdpAttrFingerprint>('a', "fingerprint");
        if (rtc_media.fingerprint.empty()) {
            rtc_media.fingerprint = sdp.getItemClass<SdpAttrFingerprint>('a', "fingerprint");
        }
        // 无值属性：只判断是否存在
        rtc_media.ice_lite = media.getItem('a', "ice-lite").operator bool();
        rtc_media.bundle_only = media.getItem('a', "bundle-only").operator bool();
        auto ice_options = media.getItemClass<SdpAttrIceOption>('a', "ice-options");
        rtc_media.ice_trickle = ice_options.trickle;
        rtc_media.ice_renomination = ice_options.renomination;
        rtc_media.candidate = media.getAllItem<SdpAttrCandidate>('a', "candidate");

        // 3.3 datachannel 只需要 sctp 端口信息，RTP 相关字段保持默认值
        if (mline.type == TrackType::TrackApplication) {
            // 新式 a=sctp-port（RFC 8841）；没有时 atoi("") 得到 0
            rtc_media.sctp_port = atoi(media.getStringItem('a', "sctp-port").data());
            // 旧式 a=sctpmap（草案写法）
            rtc_media.sctpmap = media.getItemClass<SdpAttrSctpMap>('a', "sctpmap");
            continue;
        }
        // 3.4 音视频的方向、rtcp、extmap
        rtc_media.rtcp_addr = media.getItemClass<SdpAttrRtcp>('a', "rtcp");
        rtc_media.direction = media.getDirection();
        rtc_media.extmap = media.getAllItem<SdpAttrExtmap>('a', "extmap");
        rtc_media.rtcp_mux = media.getItem('a', "rtcp-mux").operator bool();
        rtc_media.rtcp_rsize = media.getItem('a', "rtcp-rsize").operator bool();

        // 3.5 把同一 SSRC 的多行 a=ssrc 合并成一个 RtcSSRC（按 SSRC 值作 key）；未知的源属性忽略
        map<uint32_t, RtcSSRC> rtc_ssrc_map;
        auto ssrc_attr = media.getAllItem<SdpAttrSSRC>('a', "ssrc");
        for (auto &ssrc : ssrc_attr) {
            auto &rtc_ssrc = rtc_ssrc_map[ssrc.ssrc];
            rtc_ssrc.ssrc = ssrc.ssrc;
            if (!strcasecmp(ssrc.attribute.data(), "cname")) {
                rtc_ssrc.cname = ssrc.attribute_value;
                continue;
            }
            if (!strcasecmp(ssrc.attribute.data(), "msid")) {
                rtc_ssrc.msid = ssrc.attribute_value;
                continue;
            }
            if (!strcasecmp(ssrc.attribute.data(), "mslabel")) {
                rtc_ssrc.mslabel = ssrc.attribute_value;
                continue;
            }
            if (!strcasecmp(ssrc.attribute.data(), "label")) {
                rtc_ssrc.label = ssrc.attribute_value;
                continue;
            }
        }

        // 3.6 处理 a=ssrc-group：FID 组确定"原始流 + rtx 流"的配对，SIM 组记下来留给 3.9 使用
        auto ssrc_groups = media.getAllItem<SdpAttrSSRCGroup>('a', "ssrc-group");
        bool have_rtx_ssrc = false;
        // 指向 ssrc_groups 中的元素，ssrc_groups 在本次循环迭代内一直有效
        SdpAttrSSRCGroup *ssrc_group_sim = nullptr;
        for (auto &group : ssrc_groups) {
            if (group.isFID()) {
                have_rtx_ssrc = true;
                // ssrc-group:FID字段必须包含rtp/rtx的ssrc  [AUTO-TRANSLATED:3da97d7d]
                // The ssrc-group:FID field must contain the SSRCs of rtp/rtx
                CHECK(group.ssrcs.size() == 2);
                // 根据rtp ssrc找到对象  [AUTO-TRANSLATED:c0a56b42]
                // Find the object based on the RTP SSRC
                auto it = rtc_ssrc_map.find(group.ssrcs[0]);
                CHECK(it != rtc_ssrc_map.end());
                // 设置rtx ssrc  [AUTO-TRANSLATED:422e2a55]
                // Set the RTX SSRC
                it->second.rtx_ssrc = group.ssrcs[1];
                rtc_media.rtp_rtx_ssrc.emplace_back(it->second);
            } else if (group.isSIM()) {
                // 一个 m-line 最多只能有一个 SIM 组
                CHECK(!ssrc_group_sim);
                ssrc_group_sim = &group;
            }
        }

        // 3.7 没有 FID 组（没开 rtx，或 Firefox 这种不写 ssrc-group 的情况）时，每个带 cname 的 SSRC 算一路流。
        //     注意这里比较 "cname" 区分大小写，而 3.5 中不区分
        if (!have_rtx_ssrc) {
            // 按照sdp顺序依次添加ssrc  [AUTO-TRANSLATED:0996ba7e]
            // Add SSRCs in the order of SDP
            for (auto &attr : ssrc_attr) {
                if (attr.attribute == "cname") {
                    rtc_media.rtp_rtx_ssrc.emplace_back(rtc_ssrc_map[attr.ssrc]);
                }
            }
        }

        // 3.8 RFC 8853 风格的 simulcast（a=simulcast + a=rid），例如 offer-simulcast.sdp
        auto simulcast = media.getItemClass<SdpAttrSimulcast>('a', "simulcast");
        if (!simulcast.empty()) {
            // a=rid:h send
            // a=rid:m send
            // a=rid:l send
            // a=simulcast:send h;m;l
            // 风格的simulcast  [AUTO-TRANSLATED:94ac2d55]
            // Style of simulcast
            unordered_set<string> rid_map;
            for (auto &rid : simulcast.rids) {
                rid_map.emplace(rid);
            }
            // 每条 a=rid 的方向必须与 a=simulcast 一致，并且 rid 必须出现在 a=simulcast 的列表中；
            // 反过来，a=simulcast 中的 rid 没有对应的 a=rid 时不报错
            for (auto &rid : media.getAllItem<SdpAttrRid>('a', "rid")) {
                CHECK(rid.direction == simulcast.direction);
                CHECK(rid_map.find(rid.rid) != rid_map.end());
            }
            // simulcast最少要求2种方案  [AUTO-TRANSLATED:31732a7a]
            // Simulcast requires at least 2 schemes
            CHECK(simulcast.rids.size() >= 2);
            rtc_media.rtp_rids = simulcast.rids;
        }

        // 3.9 确定 simulcast 各层的 SSRC：优先按 SIM 组的顺序，组内每个 SSRC 都必须有对应的 a=ssrc 行
        if (ssrc_group_sim) {
            // 指定了a=ssrc-group:SIM  [AUTO-TRANSLATED:5732661e]
            // a=ssrc-group:SIM is specified
            for (auto ssrc : ssrc_group_sim->ssrcs) {
                auto it = rtc_ssrc_map.find(ssrc);
                CHECK(it != rtc_ssrc_map.end());
                rtc_media.rtp_ssrc_sim.emplace_back(it->second);
            }
        } else if (!rtc_media.rtp_rids.empty()) {
            // 未指定a=ssrc-group:SIM, 但是指定了a=simulcast, 那么只能根据ssrc顺序来对应rid顺序  [AUTO-TRANSLATED:b198a817]
            // a=ssrc-group:SIM is not specified, but a=simulcast is specified, so the RID order can only be matched according to the SSRC order
            rtc_media.rtp_ssrc_sim = rtc_media.rtp_rtx_ssrc;
        }

        // 3.10 SSRC 数量校验
        if (!rtc_media.supportSimulcast()) {
            // 不支持simulcast的情况下，最多一组ssrc  [AUTO-TRANSLATED:3ea8ed65]
            // In the case of not supporting simulcast, there is at most one group of SSRCs
            CHECK(rtc_media.rtp_rtx_ssrc.size() <= 1);
        } else {
            // simulcast的情况下，要么没有指定ssrc，要么指定的ssrc个数与rid个数一致  [AUTO-TRANSLATED:1d45ce03]
            // In the case of simulcast, either no SSRC is specified or the number of specified SSRCs is consistent with the number of RIDs
            // CHECK(rtc_media.rtp_ssrc_sim.empty() || rtc_media.rtp_ssrc_sim.size() == rtc_media.rtp_rids.size());
        }

        // 3.11 编码方案：先按 pt 建立 rtpmap / rtcp-fb / fmtp 的索引（下面三个 map 保存的是对局部数组元素的引用，
        //      数组在本次循环迭代内不会再变化，所以引用一直有效）
        auto rtpmap_arr = media.getAllItem<SdpAttrRtpMap>('a', "rtpmap");
        auto rtcpfb_arr = media.getAllItem<SdpAttrRtcpFb>('a', "rtcp-fb");
        auto fmtp_aar = media.getAllItem<SdpAttrFmtp>('a', "fmtp");
        // 方便根据pt查找rtpmap,一个pt必有一条  [AUTO-TRANSLATED:c3673faa]
        // Convenient to find rtpmap based on pt, one pt must have one
        map<uint8_t, SdpAttrRtpMap &> rtpmap_map;
        // 方便根据pt查找rtcp-fb,一个pt可能有多条或0条  [AUTO-TRANSLATED:38361f68]
        // Convenient to find rtcp-fb based on pt, one pt may have multiple or 0
        multimap<uint8_t, SdpAttrRtcpFb &> rtcpfb_map;
        // 方便根据pt查找fmtp，一个pt最多一条  [AUTO-TRANSLATED:be5d652d]
        // Convenient to find fmtp based on pt, one pt has at most one
        map<uint8_t, SdpAttrFmtp &> fmtp_map;

        for (auto &rtpmap : rtpmap_arr) {
            // 添加失败，有多条  [AUTO-TRANSLATED:717782c0]
            // Add failed, there are multiple
            CHECK(rtpmap_map.emplace(rtpmap.pt, rtpmap).second, "该pt存在多条a=rtpmap:", (int)rtpmap.pt);
        }
        for (auto &rtpfb : rtcpfb_arr) {
            rtcpfb_map.emplace(rtpfb.pt, rtpfb);
        }
        for (auto &fmtp : fmtp_aar) {
            // 添加失败，有多条  [AUTO-TRANSLATED:717782c0]
            // Add failed, there are multiple
            CHECK(fmtp_map.emplace(fmtp.pt, fmtp).second, "该pt存在多条a=fmtp:", (int)fmtp.pt);
        }
        // 3.12 按 m= 行 fmt 列表的顺序生成 plan，保留对端的编码偏好顺序
        for (auto &item : mline.fmts) {
            // 只检查 pt < 255（RTP 的 pt 只有 7 位，128~254 也能通过）；非数字的 fmt 会被 atoi 解析成 0
            auto pt = atoi(item.c_str());
            CHECK(pt < 0xFF, "invalid payload type: ", item);
            // 遍历所有编码方案的pt  [AUTO-TRANSLATED:40f2db36]
            // Traverse the pt of all encoding schemes
            rtc_media.plan.emplace_back();
            auto &plan = rtc_media.plan.back();
            auto rtpmap_it = rtpmap_map.find(pt);
            if (rtpmap_it == rtpmap_map.end()) {
                // 没有 a=rtpmap：按 RFC 3551 静态 pt 表补全（如 0 为 PCMU/8000，8 为 PCMA/8000）；
                // 不在表中的 pt 得到的编码名为 "unknown payload type"
                plan.pt = pt;
                plan.codec = RtpPayload::getName(pt);
                plan.sample_rate = RtpPayload::getClockRate(pt);
                plan.channel = RtpPayload::getAudioChannel(pt);
            } else {
                plan.pt = rtpmap_it->second.pt;
                plan.codec = rtpmap_it->second.codec;
                plan.sample_rate = rtpmap_it->second.sample_rate;
                plan.channel = rtpmap_it->second.channel;
            }

            auto fmtp_it = fmtp_map.find(pt);
            if (fmtp_it != fmtp_map.end()) {
                plan.fmtp = fmtp_it->second.fmtp;
            }
            // multimap 中同一 pt 的元素相邻排列，从 find() 找到的第一个开始向后遍历到 pt 变化为止
            for (auto rtpfb_it = rtcpfb_map.find(pt); rtpfb_it != rtcpfb_map.end() && rtpfb_it->second.pt == pt; ++rtpfb_it) {
                plan.rtcp_fb.emplace(rtpfb_it->second.rtcp_type);
            }
        }
    }

    // 4. 会话级 BUNDLE 分组；没有时得到默认的 type="BUNDLE"、mids 为空，checkValid() 会因此报错
    group = sdp.getItemClass<SdpAttrGroup>('a', "group");
}

void RtcSdpBase::toRtsp() {
    // 边遍历边删除：保留的条目 ++it，删除的条目用 erase 的返回值继续
    for (auto it = items.begin(); it != items.end();) {
        // 按 key 的第一个字符分类（行 type 都是单字符，a= 行的 key 为 "a"）
        switch ((*it)->getKey()[0]) {
            case 'v':
            case 'o':
            case 's':
            case 'i':
            case 't':
            case 'c':
            case 'b': {
                // v/o/s/i/t/c/b 行原样保留
                ++it;
                break;
            }

            case 'm': {
                // m= 行保留，但传输协议改为 RTSP 使用的 RTP/AVP（去掉 UDP/TLS 和 SAVPF）
                auto m = dynamic_pointer_cast<SdpMedia>(*it);
                CHECK(m);
                m->proto = "RTP/AVP";
                ++it;
                break;
            }
            case 'a': {
                // a= 属性只保留描述编码和头扩展的 rtpmap / fmtp / extmap
                auto attr = dynamic_pointer_cast<SdpAttr>(*it);
                CHECK(attr);
                if (!strcasecmp(attr->detail->getKey(), "rtpmap") || !strcasecmp(attr->detail->getKey(), "fmtp") || !strcasecmp(attr->detail->getKey(), "extmap")) {
                    ++it;
                    break;
                }
                // 其它属性故意不写 break，直接进入 default 被删除
            }
            default: {
                // ICE、DTLS、ssrc、rtcp-fb、group 等 WebRTC 专用条目以及 u/e/p/z/k/r 行都删除
                it = items.erase(it);
                break;
            }
        }
    }
}

string RtcSession::toRtspSdp() const {
    // 1. 复制一份会话，只保留方向不为 inactive 的音视频 m-line；datachannel 等其它类型跳过
    RtcSession copy = *this;
    copy.media.clear();
    for (auto &m : media) {
        switch (m.type) {
            case TrackAudio:
            case TrackVideo: {
                if (m.direction != RtpDirection::inactive) {
                    copy.media.emplace_back(m);
                    // RTSP 每个 track 只需要一种编码：只保留协商选中的 plan[0]，rtx/red/ulpfec 等方案丢弃
                    copy.media.back().plan.resize(1);
                }
                break;
            }
            default: continue;
        }
    }

    // 2. 至少要有一个音视频 m-line，否则抛出异常
    CHECK(!copy.media.empty());
    // 3. RTSP SDP 中 extmap 不需要方向，统一改为 sendrecv（生成时不输出方向）
    for (auto &m : copy.media) {
        for (auto &ext : m.extmap) {
            if (ext.direction == RtpDirection::recvonly || ext.direction == RtpDirection::sendonly) {
                // 去除extmap中recvonly或sendonly属性
                ext.direction = RtpDirection::sendrecv;
            }
        }
    }
    // 4. 先按 WebRTC 规则生成文本层，再分别裁剪会话级和各媒体级的条目
    auto sdp = copy.toRtcSessionSdp();
    sdp->toRtsp();
    // 5. 为每个 m-line 追加 RTSP 的 a=control:trackID=N，N 从 0 开始按顺序编号
    int i = 0;
    for (auto &m : sdp->medias) {
        m.toRtsp();
        m.addAttr(std::make_shared<SdpCommon>("control", string("trackID=") + to_string(i++)));
    }
    return sdp->toString();
}

/**
 * @brief 为一个 SSRC 输出一组 a=ssrc 行：cname 总是输出，msid / mslabel / label 非空时才输出
 *
 * 生成示例：
 * @code
 * a=ssrc:2678501654 cname:7iEkMV0/MMfqSEce
 * a=ssrc:2678501654 msid:- f36bb41d-d05d-4310-b05b-7913d0029b18
 * @endcode
 * @param rtp_ssrc 提供 cname / msid / mslabel / label 的 SSRC 信息
 * @param media    要追加属性的媒体段
 * @param ssrc_num 实际写入的 SSRC 值；同一个 rtp_ssrc 会分别用 ssrc 和 rtx_ssrc 调用两次，所以单独传入
 * @note 非 static 函数，但没有在头文件中声明，只在本文件的 RtcSession::toRtcSessionSdp() 中使用。
 *       ssrc_num 为 0 时 debug 版本会触发 assert
 */
void addSdpAttrSSRC(const RtcSSRC &rtp_ssrc, RtcSdpBase &media, uint32_t ssrc_num) {
    assert(ssrc_num);
    SdpAttrSSRC ssrc;
    ssrc.ssrc = ssrc_num;

    ssrc.attribute = "cname";
    ssrc.attribute_value = rtp_ssrc.cname;
    media.addAttr(std::make_shared<SdpAttrSSRC>(ssrc));

    if (!rtp_ssrc.msid.empty()) {
        ssrc.attribute = "msid";
        ssrc.attribute_value = rtp_ssrc.msid;
        media.addAttr(std::make_shared<SdpAttrSSRC>(ssrc));
    }

    if (!rtp_ssrc.mslabel.empty()) {
        ssrc.attribute = "mslabel";
        ssrc.attribute_value = rtp_ssrc.mslabel;
        media.addAttr(std::make_shared<SdpAttrSSRC>(ssrc));
    }

    if (!rtp_ssrc.label.empty()) {
        ssrc.attribute = "label";
        ssrc.attribute_value = rtp_ssrc.label;
        media.addAttr(std::make_shared<SdpAttrSSRC>(ssrc));
    }
}

RtcSessionSdp::Ptr RtcSession::toRtcSessionSdp() const {
    RtcSessionSdp::Ptr ret = std::make_shared<RtcSessionSdp>();
    auto &sdp = *ret;
    // 1. 会话级：v / o / s / [i] / t 按 RFC 8866 规定的顺序输出（条目以拷贝方式加入，与本对象不共享）
    sdp.addItem(std::make_shared<SdpString<'v'>>(to_string(version)));
    sdp.addItem(std::make_shared<SdpOrigin>(origin));
    sdp.addItem(std::make_shared<SdpString<'s'>>(session_name));
    if (!session_info.empty()) {
        sdp.addItem(std::make_shared<SdpString<'i'>>(session_info));
    }
    sdp.addItem(std::make_shared<SdpTime>(time));
    // 注意：这里是在 connection 地址"为空"时才输出会话级 c= 行。connection 默认地址为 "0.0.0.0"，
    // 所以通常不会输出（各 m-line 都会输出自己的 c= 行）；条件看起来像是写反了，但这里保持原样
    if (connection.empty()) {
        sdp.addItem(std::make_shared<SdpConnection>(connection));
    }
    // 会话级属性：group 总是输出（mids 为空时只有 "a=group:BUNDLE"）、extmap-allow-mixed 总是输出、msid-semantic
    sdp.addAttr(std::make_shared<SdpAttrGroup>(group));
    sdp.addAttr(std::make_shared<SdpAttrExtmapAllowMixed>());
    sdp.addAttr(std::make_shared<SdpAttrMsidSemantic>(msid_semantic));

    // 任一 m-line 为 ice-lite 时，最后在会话级也输出 a=ice-lite（RFC 8839 规定 ice-lite 是会话级属性）
    bool ice_lite = false;

    // 2. 逐个 m-line 生成媒体段
    for (auto &m : media) {
        sdp.medias.emplace_back();
        auto &sdp_media = sdp.medias.back();
        // 2.1 m= 行：fmt 列表按 plan 顺序输出 pt；datachannel 的 plan 为空，fmt 为 "webrtc-datachannel"
        auto mline = std::make_shared<SdpMedia>();
        mline->type = m.type;
        mline->port = m.port;
        mline->proto = m.proto;
        for (auto &p : m.plan) {
            mline->fmts.emplace_back(to_string((int)p.pt));
        }
        if (m.type == TrackApplication) {
            mline->fmts.emplace_back("webrtc-datachannel");
        }
        sdp_media.addItem(std::move(mline));
        // 2.2 c= 总是输出；b= 只对非音频且带宽不为 0 的 m-line 输出；a=rtcp 只在端口和地址都有效时输出
        sdp_media.addItem(std::make_shared<SdpConnection>(m.addr));
        if (!m.bandwidth.empty() && m.type != TrackAudio) {
            sdp_media.addItem(std::make_shared<SdpBandwidth>(m.bandwidth));
        }
        if (!m.rtcp_addr.empty()) {
            sdp_media.addAttr(std::make_shared<SdpAttrRtcp>(m.rtcp_addr));
        }

        // 2.3 ICE / DTLS / mid
        sdp_media.addAttr(std::make_shared<SdpAttrIceUfrag>(m.ice_ufrag));
        sdp_media.addAttr(std::make_shared<SdpAttrIcePwd>(m.ice_pwd));
        // ice-options 只在至少有一个选项时输出
        if (m.ice_trickle || m.ice_renomination) {
            auto attr = std::make_shared<SdpAttrIceOption>();
            attr->trickle = m.ice_trickle;
            attr->renomination = m.ice_renomination;
            sdp_media.addAttr(attr);
        }
        sdp_media.addAttr(std::make_shared<SdpAttrFingerprint>(m.fingerprint));
        sdp_media.addAttr(std::make_shared<SdpAttrSetup>(m.role));
        sdp_media.addAttr(std::make_shared<SdpAttrMid>(m.mid));
        // 媒体级也输出一份 a=ice-lite，同时记下来稍后在会话级输出
        if (m.ice_lite) {
            sdp_media.addAttr(std::make_shared<SdpCommon>("ice-lite"));
            ice_lite = true;
        }
        // 2.4 头扩展、方向（invalid 时不输出，例如 datachannel）、rtcp-mux、rtcp-rsize
        for (auto &ext : m.extmap) {
            sdp_media.addAttr(std::make_shared<SdpAttrExtmap>(ext));
        }
        if (m.direction != RtpDirection::invalid) {
            sdp_media.addAttr(std::make_shared<DirectionInterfaceImp>(m.direction));
        }
        if (m.rtcp_mux) {
            sdp_media.addAttr(std::make_shared<SdpCommon>("rtcp-mux"));
        }
        if (m.rtcp_rsize) {
            sdp_media.addAttr(std::make_shared<SdpCommon>("rtcp-rsize"));
        }

        if (m.type != TrackApplication) {
            // 2.5 音视频：每个 plan 依次输出 a=rtpmap、该 pt 的全部 a=rtcp-fb、非空时输出 a=fmtp
            for (auto &p : m.plan) {
                auto rtp_map = std::make_shared<SdpAttrRtpMap>();
                rtp_map->pt = p.pt;
                rtp_map->codec = p.codec;
                rtp_map->sample_rate = p.sample_rate;
                rtp_map->channel = p.channel;
                // 添加a=rtpmap  [AUTO-TRANSLATED:8bef5d64]
                // Add a=rtpmap
                sdp_media.addAttr(std::move(rtp_map));

                for (auto &fb : p.rtcp_fb) {
                    auto rtcp_fb = std::make_shared<SdpAttrRtcpFb>();
                    rtcp_fb->pt = p.pt;
                    rtcp_fb->rtcp_type = fb;
                    // 添加a=rtcp-fb  [AUTO-TRANSLATED:11754b43]
                    // Add a=rtcp-fb
                    sdp_media.addAttr(std::move(rtcp_fb));
                }

                if (!p.fmtp.empty()) {
                    auto fmtp = std::make_shared<SdpAttrFmtp>();
                    fmtp->pt = p.pt;
                    fmtp->fmtp = p.fmtp;
                    // 添加a=fmtp  [AUTO-TRANSLATED:594a4425]
                    // Add a=fmtp
                    sdp_media.addAttr(std::move(fmtp));
                }
            }

            // 2.6 a=msid：取第一路 RTP 流的 msid（"<stream id> <track id>"），为空时不输出
            {
                // 添加a=msid字段  [AUTO-TRANSLATED:cf2c1471]
                // Add a=msid field
                if (!m.rtp_rtx_ssrc.empty()) {
                    if (!m.rtp_rtx_ssrc[0].msid.empty()) {
                        auto msid = std::make_shared<SdpAttrMsid>();
                        msid->parse(m.rtp_rtx_ssrc[0].msid);
                        sdp_media.addAttr(std::move(msid));
                    }
                }
            }

            // 2.7 每路 RTP 流输出原始 SSRC 的 a=ssrc 行；有 rtx 时再输出 rtx SSRC 的 a=ssrc 行和 a=ssrc-group:FID
            {
                for (auto &ssrc : m.rtp_rtx_ssrc) {
                    // 添加a=ssrc字段  [AUTO-TRANSLATED:75ca5225]
                    // Add a=ssrc field
                    // ssrc 为 0 且 cname 为空的条目视为错误，抛出异常
                    CHECK(!ssrc.empty());
                    addSdpAttrSSRC(ssrc, sdp_media, ssrc.ssrc);
                    if (ssrc.rtx_ssrc) {
                        addSdpAttrSSRC(ssrc, sdp_media, ssrc.rtx_ssrc);

                        // 生成a=ssrc-group:FID字段  [AUTO-TRANSLATED:22b1f966]
                        // Generate a=ssrc-group:FID field
                        // 有rtx ssrc  [AUTO-TRANSLATED:fece8076]
                        // There is rtx ssrc
                        auto group = std::make_shared<SdpAttrSSRCGroup>();
                        group->type = "FID";
                        group->ssrcs.emplace_back(ssrc.ssrc);
                        group->ssrcs.emplace_back(ssrc.rtx_ssrc);
                        sdp_media.addAttr(std::move(group));
                    }
                }
            }

            // 2.8 simulcast：至少 2 层时输出 a=ssrc-group:SIM（SSRC 来自 rtp_ssrc_sim，answer 中是从 offer 复制的），
            //     以及 a=simulcast 和各层 a=rid。方向固定写 "recv"，因为 ZLM 只作为 simulcast 的接收方
            {
                if (m.rtp_ssrc_sim.size() >= 2) {
                    // simulcast 要求 2~3路  [AUTO-TRANSLATED:3237ffca]
                    // Simulcast requires 2~3 channels
                    auto group = std::make_shared<SdpAttrSSRCGroup>();
                    for (auto &ssrc : m.rtp_ssrc_sim) {
                        group->ssrcs.emplace_back(ssrc.ssrc);
                    }
                    // 添加a=ssrc-group:SIM字段  [AUTO-TRANSLATED:46b04aae]
                    // Add a=ssrc-group:SIM field
                    group->type = "SIM";
                    sdp_media.addAttr(std::move(group));
                }

                if (m.rtp_rids.size() >= 2) {
                    auto simulcast = std::make_shared<SdpAttrSimulcast>();
                    simulcast->direction = "recv";
                    simulcast->rids = m.rtp_rids;
                    sdp_media.addAttr(std::move(simulcast));

                    for (auto &rid : m.rtp_rids) {
                        auto attr_rid = std::make_shared<SdpAttrRid>();
                        attr_rid->rid = rid;
                        attr_rid->direction = "recv";
                        sdp_media.addAttr(std::move(attr_rid));
                    }
                }
            }

        } else {
            // 2.9 datachannel：旧式 a=sctpmap 有内容时输出；a=sctp-port 总是输出（值可能为 0）
            if (!m.sctpmap.empty()) {
                sdp_media.addAttr(std::make_shared<SdpAttrSctpMap>(m.sctpmap));
            }
            sdp_media.addAttr(std::make_shared<SdpCommon>("sctp-port", to_string(m.sctp_port)));
        }

        // 2.10 candidate 放在媒体段最后；端口为 0 的视为无效，跳过
        for (auto &cand : m.candidate) {
            if (cand.port) {
                sdp_media.addAttr(std::make_shared<SdpAttrCandidate>(cand));
            }
        }
    }
    // 3. 会话级 a=ice-lite 追加在会话级条目末尾，输出时仍在所有 m= 行之前
    if (ice_lite) {
        sdp.addAttr(std::make_shared<SdpCommon>("ice-lite"));
    }
    return ret;
}

string RtcSession::toString() const {
    return toRtcSessionSdp()->toString();
}

string RtcCodecPlan::getFmtp(const char *key) const {
    for (auto &item : fmtp) {
        if (strcasecmp(item.first.data(), key) == 0) {
            return item.second;
        }
    }
    return "";
}

const RtcCodecPlan *RtcMedia::getPlan(uint8_t pt) const {
    for (auto &item : plan) {
        if (item.pt == pt) {
            return &item;
        }
    }
    return nullptr;
}

const RtcCodecPlan *RtcMedia::getPlan(const char *codec) const {
    for (auto &item : plan) {
        if (strcasecmp(item.codec.data(), codec) == 0) {
            return &item;
        }
    }
    return nullptr;
}

const RtcCodecPlan *RtcMedia::getRelatedRtxPlan(uint8_t pt) const {
    for (auto &item : plan) {
        if (strcasecmp(item.codec.data(), "rtx") == 0) {
            auto apt = atoi(item.getFmtp("apt").data());
            if (pt == apt) {
                return &item;
            }
        }
    }
    return nullptr;
}

uint32_t RtcMedia::getRtpSSRC() const {
    if (rtp_rtx_ssrc.size()) {
        return rtp_rtx_ssrc[0].ssrc;
    }
    return 0;
}

uint32_t RtcMedia::getRtxSSRC() const {
    if (rtp_rtx_ssrc.size()) {
        return rtp_rtx_ssrc[0].rtx_ssrc;
    }
    return 0;
}

bool RtcMedia::supportSimulcast() const {
    if (!rtp_rids.empty()) {
        return true;
    }
    if (!rtp_ssrc_sim.empty()) {
        return true;
    }
    return false;
}

void RtcMedia::checkValid() const {
    // 1. 基本字段：所有 m-line 都必须有类型、mid、传输协议
    CHECK(type != TrackInvalid);
    CHECK(!mid.empty());
    CHECK(!proto.empty());
    // 2. 音视频 m-line 还必须有方向、至少一个编码方案，并且开启 rtcp-mux（ZLM 不支持 RTCP 单独端口）
    CHECK(direction != RtpDirection::invalid || type == TrackApplication);
    CHECK(!plan.empty() || type == TrackApplication);
    CHECK(type == TrackApplication || rtcp_mux, "只支持rtcp-mux模式");

    // 3. 写这份 SDP 的一端要发送 RTP 时，非 simulcast 场景必须声明 SSRC，接收方才能按 SSRC 分流
    bool send_rtp = (direction == RtpDirection::sendonly || direction == RtpDirection::sendrecv);
    if (!supportSimulcast()) {
        // 非simulcast时，检查有没有指定rtp ssrc  [AUTO-TRANSLATED:e2d53f8a]
        // When not simulcast, check if the RTP SSRC is specified
        CHECK(!rtp_rtx_ssrc.empty() || !send_rtp);

        // 打印各路流的 cname 和 msid，便于排查
        for (auto ssrc : rtp_rtx_ssrc) {
            InfoL << "ssrc:" << ssrc.cname << "," << ssrc.msid;
        }
    }

#if 0
    // todo 发现Firefox(88.0)在mac平台下，开启rtx后没有指定ssrc  [AUTO-TRANSLATED:9112d91a]
    // todo Found that Firefox (88.0) on the mac platform does not specify ssrc when rtx is enabled
    auto rtx_plan = getPlan("rtx");
    if (rtx_plan) {
        // 开启rtx后必须指定rtx_ssrc  [AUTO-TRANSLATED:c527f68d]
        // RTX must be specified after rtx_ssrc is enabled
        CHECK(rtp_rtx_ssrc.size() >= 2 || !send_rtp);
    }
#endif
}

void RtcSession::checkValid() const {
    // 1. 会话级必选字段：v=0（RFC 8866 唯一定义的版本）、o=、s=、a=msid-semantic，以及至少一个 m-line
    CHECK(version == 0);
    CHECK(!origin.empty());
    CHECK(!session_name.empty());
    CHECK(!msid_semantic.empty());
    CHECK(!media.empty());
    // 2. 必须使用 a=group 分组（ZLM 只支持 BUNDLE，所有 m-line 共用一个传输）；这里只检查 mid 数量，
    //    不检查分组语义是否为 BUNDLE，也不检查 mid 是否真的存在
    CHECK(!group.mids.empty() && group.mids.size() <= media.size(), "只支持group BUNDLE模式");

    // 3. 逐个校验 m-line，并要求至少有一个活跃的 m-line：datachannel 总是算活跃，音视频方向不是 inactive 才算
    bool have_active_media = false;
    for (auto &item : media) {
        item.checkValid();

        if (TrackApplication == item.type) {
            have_active_media = true;
        }
        switch (item.direction) {
            case RtpDirection::sendrecv:
            case RtpDirection::sendonly:
            case RtpDirection::recvonly: have_active_media = true; break;
            default: break;
        }
    }
    CHECK(have_active_media, "必须确保最少有一个活跃的track");
}

const RtcMedia *RtcSession::getMedia(TrackType type) const {
    for (auto &m : media) {
        if (m.type == type) {
            return &m;
        }
    }
    return nullptr;
}

const RtcMedia *RtcSession::getMediaByMid(const string &mid) const {
    for (auto &m : media) {
        if (m.mid == mid) {
            return &m;
        }
    }
    return nullptr;
}

bool RtcSession::supportRtcpFb(const string &name, TrackType type) const {
    auto media = getMedia(type);
    if (!media) {
        return false;
    }
    // 只看主编码 plan[0]（answer 中即协商选中的编码）；plan 为空时这里越界
    auto &ref = media->plan[0].rtcp_fb;
    return ref.find(name) != ref.end();
}

bool RtcSession::supportSimulcast() const {
    for (auto &m : media) {
        if (m.supportSimulcast()) {
            return true;
        }
    }
    return false;
}

bool RtcSession::isOnlyDatachannel() const {
    return 1 == media.size() && TrackApplication == media[0].type;
}

/// transport-wide congestion control 的 rtcp-fb 名称（draft-holmer-rmcat-transport-wide-cc-extensions）
string const SdpConst::kTWCCRtcpFb = "transport-cc";
/// Receiver Estimated Maximum Bitrate 的 rtcp-fb 名称（draft-alvestrand-rmcat-remb）
string const SdpConst::kRembRtcpFb = "goog-remb";

void RtcConfigure::RtcTrackConfigure::enableTWCC(bool enable) {
    // TWCC 需要 rtcp-fb transport-cc 和 transport-cc 头扩展同时存在；开启时若已存在则保留原有的方向
    if (!enable) {
        rtcp_fb.erase(SdpConst::kTWCCRtcpFb);
        extmap.erase(RtpExtType::transport_cc);
    } else {
        rtcp_fb.emplace(SdpConst::kTWCCRtcpFb);
        extmap.emplace(RtpExtType::transport_cc, RtpDirection::sendrecv);
    }
}

void RtcConfigure::RtcTrackConfigure::enableREMB(bool enable) {
    // REMB 依赖 abs-send-time 头扩展估计带宽，所以和 rtcp-fb goog-remb 一起增删
    if (!enable) {
        rtcp_fb.erase(SdpConst::kRembRtcpFb);
        extmap.erase(RtpExtType::abs_send_time);
    } else {
        rtcp_fb.emplace(SdpConst::kRembRtcpFb);
        extmap.emplace(RtpExtType::abs_send_time, RtpDirection::sendrecv);
    }
}

/**
 * @brief 把逗号分隔的编码名列表转换为 CodecId 数组（用于解析 rtc.preferredCodecA / rtc.preferredCodecV）
 * @param str 例如 "H264,H265,AV1,VP9,VP8"；每项会去掉首尾空白，编码名不区分大小写
 * @return 按原顺序排列的 CodecId；无法识别的编码名被跳过，因此可能返回空数组
 */
static vector<CodecId> toCodecArray(const string &str) {
    vector<CodecId> ret;
    auto vec = split(str, ",");
    for (auto &s : vec) {
        auto codec = getCodecId(trim(s));
        if (codec != CodecInvalid) {
            ret.emplace_back(codec);
        }
    }
    return ret;
}

void RtcConfigure::RtcTrackConfigure::setDefaultSetting(TrackType type) {
    // 1. 所有媒体类型共用的开关：必须 rtcp-mux、参与 BUNDLE、支持 rtx、ICE lite + trickle；red 只对音频开启
    rtcp_mux = true;
    rtcp_rsize = false;
    group_bundle = true;
    support_rtx = true;
    support_red = (type == TrackAudio);
    support_ulpfec = false;
    ice_lite = true;
    ice_trickle = true;
    ice_renomination = false;
    // 2. 按类型设置偏好编码、rtcp-fb 和头扩展
    switch (type) {
        case TrackAudio: {
            // 此处调整偏好的编码格式优先级  [AUTO-TRANSLATED:b8719e66]
            // Adjust the priority of preferred encoding formats here
            // GET_CONFIG_FUNC 在首次执行时解析配置并缓存，配置热加载时自动重新解析
            GET_CONFIG_FUNC(vector<CodecId>, s_preferred_codec, Rtc::kPreferredCodecA, toCodecArray);
            CHECK(!s_preferred_codec.empty(), "rtc音频偏好codec不能为空");
            preferred_codec = s_preferred_codec;

            // 音频只声明拥塞控制相关的 rtcp-fb（不需要 nack/pli）
            rtcp_fb = { SdpConst::kTWCCRtcpFb, SdpConst::kRembRtcpFb };
            // 音频支持的头扩展；offer 中直接用 RtpExtType 的枚举值作为 extmap id
            extmap = { { RtpExtType::ssrc_audio_level, RtpDirection::sendrecv },
                       { RtpExtType::csrc_audio_level, RtpDirection::sendrecv },
                       { RtpExtType::abs_send_time, RtpDirection::sendrecv },
                       { RtpExtType::transport_cc, RtpDirection::sendrecv },
                       // rtx重传rtp时，忽略sdes_mid类型的rtp ext,实测发现Firefox在接收rtx时，如果存在sdes_mid的ext,将导致无法播放  [AUTO-TRANSLATED:221df025]
                       // When rtx retransmits rtp, ignore the rtp ext of sdes_mid type. It is found that Firefox cannot play when receiving rtx if there is an ext of sdes_mid
                       { RtpExtType::sdes_mid,RtpDirection::sendrecv},
                       { RtpExtType::sdes_rtp_stream_id, RtpDirection::sendrecv },
                       { RtpExtType::sdes_repaired_rtp_stream_id, RtpDirection::sendrecv } };
            break;
        }
        case TrackVideo: {
            // 此处调整偏好的编码格式优先级  [AUTO-TRANSLATED:b8719e66]
            // Adjust the priority of preferred encoding formats here
            GET_CONFIG_FUNC(vector<CodecId>, s_preferred_codec, Rtc::kPreferredCodecV, toCodecArray);
            CHECK(!s_preferred_codec.empty(), "rtc视频偏好codec不能为空");
            preferred_codec = s_preferred_codec;

            // 视频额外支持 nack 重传（RFC 4585）、PLI（RFC 4585）和 FIR（RFC 5104）关键帧请求
            rtcp_fb = { SdpConst::kTWCCRtcpFb, SdpConst::kRembRtcpFb, "nack", "ccm fir", "nack pli" };
            // 视频支持的头扩展；video_orientation 被故意注释掉，原因见下方已有注释
            extmap = { { RtpExtType::abs_send_time, RtpDirection::sendrecv },
                       { RtpExtType::transport_cc, RtpDirection::sendrecv },
                       // rtx重传rtp时，忽略sdes_mid类型的rtp ext,实测发现Firefox在接收rtx时，如果存在sdes_mid的ext,将导致无法播放  [AUTO-TRANSLATED:221df025]
                       // When rtx retransmits rtp, ignore the rtp ext of sdes_mid type. It is found that Firefox cannot play when receiving rtx if there is an ext of sdes_mid
                       { RtpExtType::sdes_mid,RtpDirection::sendrecv},
                       { RtpExtType::sdes_rtp_stream_id, RtpDirection::sendrecv },
                       { RtpExtType::sdes_repaired_rtp_stream_id, RtpDirection::sendrecv },
                       { RtpExtType::video_timing, RtpDirection::sendrecv },
                       { RtpExtType::color_space, RtpDirection::sendrecv },
                       { RtpExtType::video_content_type, RtpDirection::sendrecv },
                       { RtpExtType::playout_delay, RtpDirection::sendrecv },
                       // 手机端推webrtc 会带有旋转角度，rtc协议能正常播放 其他协议拉流画面旋转  [AUTO-TRANSLATED:3f2f9e0e]
                       // Mobile push webrtc will have a rotation angle, rtc protocol can play normally, other protocols pull stream picture rotation
                       //{RtpExtType::video_orientation,           RtpDirection::sendrecv},
                       { RtpExtType::toffset, RtpDirection::sendrecv },
                       { RtpExtType::framemarking, RtpDirection::sendrecv } };
            break;
        }
        case TrackApplication: {
            break;
        }
        default: break;
    }
}

void RtcConfigure::setDefaultSetting(string ice_ufrag, string ice_pwd, RtpDirection direction, const SdpAttrFingerprint &fingerprint) {
    // 1. 三类媒体各自填写默认能力
    video.setDefaultSetting(TrackVideo);
    audio.setDefaultSetting(TrackAudio);
    application.setDefaultSetting(TrackApplication);

    // 2. BUNDLE 下所有 m-line 共用同一个 ICE/DTLS 传输，所以三类媒体使用相同的凭证、指纹和方向
    video.ice_ufrag = audio.ice_ufrag = application.ice_ufrag = std::move(ice_ufrag);
    video.ice_pwd = audio.ice_pwd = application.ice_pwd = std::move(ice_pwd);
    video.direction = audio.direction = application.direction = direction;
    video.fingerprint = audio.fingerprint = application.fingerprint = fingerprint;
}

void RtcConfigure::addCandidate(const SdpAttrCandidate &candidate, TrackType type) {
    switch (type) {
        case TrackAudio: {
            audio.candidate.emplace_back(candidate);
            break;
        }
        case TrackVideo: {
            video.candidate.emplace_back(candidate);
            break;
        }
        case TrackApplication: {
            application.candidate.emplace_back(candidate);
            break;
        }
        default: {
            // 未指定类型：BUNDLE 下所有 m-line 共用同一组 candidate，加到所有参与 BUNDLE 的类型
            if (audio.group_bundle) {
                audio.candidate.emplace_back(candidate);
            }
            if (video.group_bundle) {
                video.candidate.emplace_back(candidate);
            }
            if (application.group_bundle) {
                application.candidate.emplace_back(candidate);
            }
            break;
        }
    }
}

void RtcConfigure::enableTWCC(bool enable, TrackType type) {
    switch (type) {
        case TrackAudio: {
            audio.enableTWCC(enable);
            break;
        }
        case TrackVideo: {
            video.enableTWCC(enable);
            break;
        }
        default: {
            audio.enableTWCC(enable);
            video.enableTWCC(enable);
            break;
        }
    }
}

void RtcConfigure::enableREMB(bool enable, TrackType type) {
    switch (type) {
        case TrackAudio: {
            audio.enableREMB(enable);
            break;
        }
        case TrackVideo: {
            video.enableREMB(enable);
            break;
        }
        default: {
            audio.enableREMB(enable);
            video.enableREMB(enable);
            break;
        }
    }
}

shared_ptr<RtcSession> RtcConfigure::createOffer() const {
    // 1. 会话级字段：sess-id 取随机数，版本号为 1；其它字段（o= 的地址、t=、msid-semantic）使用默认值
    shared_ptr<RtcSession> ret = std::make_shared<RtcSession>();
    ret->version = 0;
    ret->origin.session_id = std::to_string(makeRandNum());
    ret->origin.session_version = std::to_string(1);
    ret->session_name = "-";

    // 2. 生成各 m-line
    createMediaOffer(ret);
    // 3. 端口不为 0 的 m-line 全部加入 BUNDLE 组
    // 设置音视频端口复用  [AUTO-TRANSLATED:ffe27d17]
    // Set audio and video port multiplexing
    for (auto &m : ret->media) {
        // The remote end has rejected (port 0) the m-section, so it should not be putting its mid in the group attribute.
        if (m.port) {
            ret->group.mids.emplace_back(m.mid);
        }
    }

    return ret;
}

shared_ptr<RtcSession> RtcConfigure::createAnswer(const RtcSession &offer) const {
    // 1. 会话级字段直接复制 offer（o= 的地址之后由 WebRtcTransportImp::onCheckAnswer 改成本端地址）；
    //    t=、会话级 c= 使用默认值
    shared_ptr<RtcSession> ret = std::make_shared<RtcSession>();
    ret->version = offer.version;
    ret->origin = offer.origin;
    ret->session_name = offer.session_name;
    ret->msid_semantic = offer.msid_semantic;

    // 2. 按 offer 的顺序逐个 m-line 协商（RFC 3264 §6 要求 answer 与 offer 的 m-line 一一对应）
    for (auto &m : offer.media) {
        matchMedia(ret, m);
    }

    // 3. offer 有 BUNDLE 分组时，answer 中端口不为 0 的 m-line 都加入 BUNDLE 组（RFC 8843）
    // 设置音视频端口复用  [AUTO-TRANSLATED:ffe27d17]
    // Set audio and video port multiplexing
    if (!offer.group.mids.empty()) {
        for (auto &m : ret->media) {
            // The remote end has rejected (port 0) the m-section, so it should not be putting its mid in the group attribute.
            if (m.port) {
                ret->group.mids.emplace_back(m.mid);
            }
        }
    }
    return ret;
}

/**
 * @brief 按 RFC 3264 §6.1 由 offer 的方向和本端支持的方向推导 answer 的方向
 *
 * - offer sendonly：本端能接收（recvonly/sendrecv）时 answer 为 recvonly，否则 inactive；
 * - offer recvonly：本端能发送（sendonly/sendrecv）时 answer 为 sendonly，否则 inactive；
 * - offer sendrecv：answer 直接取本端支持的方向，本端为 invalid 时为 inactive；
 * - offer inactive：answer 为 inactive。
 * 同一函数也用于协商 extmap 的方向。
 * @param offer_direction offer 中的方向
 * @param supported       本端支持的方向
 * @return answer 的方向；offer 方向为 invalid 时返回 invalid（调用方据此跳过该 m-line 或 extmap）
 */
static RtpDirection matchDirection(RtpDirection offer_direction, RtpDirection supported) {
    switch (offer_direction) {
        case RtpDirection::sendonly: {
            if (supported != RtpDirection::recvonly && supported != RtpDirection::sendrecv) {
                // 我们不支持接收  [AUTO-TRANSLATED:e4ef4034]
                // We do not support receiving
                return RtpDirection::inactive;
            }
            return RtpDirection::recvonly;
        }

        case RtpDirection::recvonly: {
            if (supported != RtpDirection::sendonly && supported != RtpDirection::sendrecv) {
                // 我们不支持发送  [AUTO-TRANSLATED:6505a226]
                // We do not support sending
                return RtpDirection::inactive;
            }
            return RtpDirection::sendonly;
        }

        // 对方支持发送接收，那么最终能力根据配置来决定  [AUTO-TRANSLATED:d234d603]
        // The other party supports sending and receiving, so the final capability is determined by the configuration
        case RtpDirection::sendrecv: return (supported == RtpDirection::invalid ? RtpDirection::inactive : supported);
        case RtpDirection::inactive: return RtpDirection::inactive;
        default: return RtpDirection::invalid;
    }
}

/**
 * @brief 由 offer 的 a=setup 推导 answer 的 DTLS 角色（RFC 4145 §4 / RFC 5763 §5）
 *
 * offer 为 actpass 或 active 时 answer 为 passive（本端做 DTLS server）；offer 为 passive 时 answer 为 active。
 * 函数名中的 "math" 应为 "match" 的笔误。
 * @param role offer 中的 DTLS 角色
 * @return answer 的 DTLS 角色
 * @note role 为 invalid 时抛出异常（后面的 return 不会执行）
 */
static DtlsRole mathDtlsRole(DtlsRole role) {
    switch (role) {
        case DtlsRole::actpass:
        case DtlsRole::active: return DtlsRole::passive;
        case DtlsRole::passive: return DtlsRole::active;
        default: CHECK(0, "invalid role:", getDtlsRoleString(role)); return DtlsRole::passive;
    }
}

/**
 * @brief 计算 answer 中某个 m-line 的端口
 * @param offer_media offer 中的 m-line
 * @return offer 端口为 0 且带 a=bundle-only 时返回占位端口 9（表示接受该 m-line）；否则原样返回 offer 的端口
 *         （端口为 0 的普通 m-line 在 answer 中仍为 0，即拒绝）
 */
static uint16_t getAnswerMediaPort(const RtcMedia &offer_media) {
    // RFC 8843: bundle-only m-lines may use port=0 in the offer but still need a
    // real port placeholder in the accepted answer.
    if (!offer_media.port && offer_media.bundle_only) {
        return 9;
    }
    return offer_media.port;
}

void RtcConfigure::createMediaOffer(const std::shared_ptr<RtcSession> &ret) const {
    // index 作为 mid，从 0 开始在所有 m-line 间连续编号
    int index = 0;
    // 本端只发送却没有源编码（不是 RTSP 播放场景）时，生成该类型的 m-line 没有意义，跳过
    if (video.direction != RtpDirection::sendonly || _rtsp_video_plan)  {
        // 支持单PeerConnection多条同类型mline(如视频会议预留接收mline)
        for (int i = 0; i < (std::max)(1, video_mline_count); ++i) {
            createMediaOfferEach(ret, TrackVideo, index++);
        }
    }

    if (audio.direction != RtpDirection::sendonly || _rtsp_audio_plan)  {
        for (int i = 0; i < (std::max)(1, audio_mline_count); ++i) {
            createMediaOfferEach(ret, TrackAudio, index++);
        }
    }
    // datachannel m-line 目前不在 offer 中生成
    // createMediaOfferEach(ret, TrackApplication, index++);
}

void RtcConfigure::createMediaOfferEach(const std::shared_ptr<RtcSession> &ret, TrackType type, int index) const {
    // 1. 本端编码模板表（见 RtpMap.h），函数内 static，onceToken 保证只初始化一次，之后只读。
    //    同一 CodecId 可以有多个模板（如 H264 的 Baseline/Main/High），按登记顺序输出
    // rtpmap
    static std::multimap<CodecId, RtpMap::Ptr> audio_list_ref, video_list_ref;
    static toolkit::onceToken token([]() {
        audio_list_ref.emplace(CodecG711U, make_shared<AudioRtpMap>("PCMU", 0, 8000));
        audio_list_ref.emplace(CodecG711A, make_shared<AudioRtpMap>("PCMA", 8, 8000));
        audio_list_ref.emplace(CodecOpus, make_shared<AudioRtpMap>("opus", 111, 48000));
        audio_list_ref.emplace(CodecAAC, make_shared<AudioRtpMap>("mpeg4-generic", 112, 48000));

        video_list_ref.emplace(CodecH264, make_shared<H264RtpMap>(102, 90000, PROFILE_H264_BASELINE));
        video_list_ref.emplace(CodecH264, make_shared<H264RtpMap>(104, 90000, PROFILE_H264_MAIN));
        video_list_ref.emplace(CodecH264, make_shared<H264RtpMap>(106, 90000, PROFILE_H264_HIGH));
        video_list_ref.emplace(CodecH265, make_shared<H265RtpMap>(120, 90000, PROFILE_H265_MAIN));
        video_list_ref.emplace(CodecH265, make_shared<H265RtpMap>(124, 90000, PROFILE_H265_MAIN10));
        video_list_ref.emplace(CodecH265, make_shared<H265RtpMap>(126, 90000, PROFILE_H265_SCREEN));
        video_list_ref.emplace(CodecAV1, make_shared<AV1RtpMap>(35, 90000, 0));
        video_list_ref.emplace(CodecVP8, make_shared<VideoRtpMap>("VP8", 96, 90000));
        video_list_ref.emplace(CodecVP9, make_shared<VP9RtpMap>(98, 90000, 0));
        video_list_ref.emplace(CodecVP9, make_shared<VP9RtpMap>(100, 90000, 2));
    });

    // 2. 选择该媒体类型的配置和模板表（check_profile / check_codec 在本函数中没有使用）
    bool check_profile = true;
    bool check_codec = true;
    const RtcTrackConfigure *cfg_ptr = nullptr;
    std::multimap<CodecId, RtpMap::Ptr>* rtpMap = nullptr; 
    switch (type) {
        case TrackAudio: cfg_ptr = &audio; rtpMap = &audio_list_ref; break;
        case TrackVideo: cfg_ptr = &video; rtpMap = &video_list_ref; break;
        case TrackApplication: cfg_ptr = &application; break;
        default: return;
    }
    auto &configure = *cfg_ptr;

    // 3. datachannel 分支（目前 createMediaOffer 不会走到这里）：注意没有设置 type、mid、proto，
    //    未开启 ENABLE_SCTP 时告警信息沿用了 answer 的文案
    if (type == TrackApplication) {
        RtcMedia media;
        media.role = DtlsRole::active;
        media.ice_ufrag = configure.ice_ufrag;
        media.ice_pwd = configure.ice_pwd;
        media.fingerprint = configure.fingerprint;
        // media.ice_lite = configure.ice_lite;
        media.ice_lite = false;
#ifdef ENABLE_SCTP
        media.candidate = configure.candidate;
#else
        media.port = 9; //占位符，表示后续协商分配
        WarnL << "answer sdp忽略application mline, 请安装usrsctp后再测试datachannel功能";
#endif
        ret->media.emplace_back(media);
        return;
    }

    // 4. 音视频 m-line 的基本字段：端口占位 9、强制 rtcp-mux/rtcp-rsize/trickle，
    //    本端不声明 ice-lite（作为 offer 方需要完整 ICE），offer 中也不带 candidate
    RtcMedia media;
    media.type = type;
    media.mid = to_string(index);
    media.proto = "UDP/TLS/RTP/SAVPF";
    media.port = 9;//占位符，表示后续协商分配
    // media.addr = ;
    // media.bandwidth = ;
    // media.rtcp_addr = ;
    media.rtcp_mux = true;
    media.rtcp_rsize = true;
    media.ice_trickle = true;
    media.ice_renomination = configure.ice_renomination;
    media.ice_ufrag = configure.ice_ufrag;
    media.ice_pwd = configure.ice_pwd;
    media.fingerprint = configure.fingerprint;
    // media.ice_lite = configure.ice_lite;
    media.ice_lite = false;
    // candidate offer不生成candidate，反正也是错的
    // media.candidate = configure.candidate;
    // copy simulicast setting
    // media.rtp_rids =;
    // media.rtp_ssrc_sim = ;

    // offer 中声明 setup:active（本端做 DTLS client）；RFC 5763 §5 规定 offer 应使用 actpass，这里与之不同
    media.role = DtlsRole::active;

    // 如果codec匹配失败，那么禁用该track  [AUTO-TRANSLATED:037de9a8]
    // If the codec matching fails, then disable the track
    // 生成 offer 时方向直接取本端配置（上面这条注释是从 matchMedia 复制来的，此处并没有 codec 匹配）
    media.direction = configure.direction;

    // 5. 头扩展：extmap id 直接使用 RtpExtType 的枚举值；one-byte 头只允许 1~14，
    //    默认配置中用到的最大值是 toffset(14)，没有超出范围
    //extmap
    for (auto extmap : cfg_ptr->extmap) {
#if 0
        if (extmap.second != media.direction) {
            continue;
        }
#endif
        SdpAttrExtmap attrExtmap;
        attrExtmap.direction = extmap.second;
        attrExtmap.id = (uint8_t)extmap.first;
        attrExtmap.ext = RtpExt::getExtUrl(extmap.first);

        media.extmap.push_back(attrExtmap);
    }

    // 6. 编码方案：按偏好编码顺序，把每个编码的全部模板转换成 RtcCodecPlan；
    //    偏好编码在模板表中不存在时（如 L16）不生成任何 plan
    //rtpmap
    for (auto codec : cfg_ptr->preferred_codec) {
        if (!rtpMap) continue;
        auto range = rtpMap->equal_range(codec);
        for (auto it = range.first; it != range.second; ++it) {
            auto rtpmap = it->second;
            RtcCodecPlan plan;
            plan.codec = rtpmap->getCodeName();
            plan.pt = rtpmap->getPayload();
            plan.sample_rate = rtpmap->getClockRate();
            plan.rtcp_fb = cfg_ptr->rtcp_fb;
            auto fmtp = rtpmap->getFmtp();
            for (const auto& pair : fmtp) {
                plan.fmtp.emplace(pair);
            }
            // RtpMap 不记录声道数，音频 plan 的 channel 默认为 0（a=rtpmap 不带声道数）；
            // RTSP 播放场景下用源流的采样率、声道数和 fmtp 覆盖模板值
            if (type == TrackAudio && _rtsp_audio_plan && codec == getCodecId(_rtsp_audio_plan->codec)) {
                plan.sample_rate = _rtsp_audio_plan->sample_rate;
                plan.channel = _rtsp_audio_plan->channel;
                plan.fmtp = _rtsp_audio_plan->fmtp;
            }
            media.plan.push_back(plan);
            // add video rtx plan
            if (rtpmap->getType() == TrackVideo) {
                // a=rtpmap:108 rtx/90000
                // a=fmtp:108 apt=107
                // 视频编码固定追加一个 pt+1 的 rtx 方案（RFC 4588），apt 指向原始 pt；
                // 模板表中各视频 pt 之间都留有间隔，pt+1 不会与其它模板冲突
                RtcCodecPlan rtx;
                rtx.codec = "rtx";
                rtx.pt = rtpmap->getPayload() + 1;
                rtx.sample_rate = rtpmap->getClockRate();
                rtx.fmtp["apt"] = std::to_string(rtpmap->getPayload());
                media.plan.push_back(rtx);
            }
        }
    }

    // 7. 本端需要发送时生成随机的 SSRC、rtx SSRC、cname 和 msid（只接收时不需要声明 SSRC）
    //msid
    if (media.direction != RtpDirection::recvonly) {
        RtcSSRC ssrc;
        ssrc.ssrc = (uint32_t)makeRandNum();
        ssrc.rtx_ssrc = (uint32_t)makeRandNum();
        ssrc.cname = makeRandStr(16);
        ssrc.msid = makeRandStr(36) + " " + makeUuidStr();
        media.rtp_rtx_ssrc.push_back(ssrc);
    }

    ret->media.emplace_back(media);
}

void RtcConfigure::matchMedia(const std::shared_ptr<RtcSession> &ret, const RtcMedia &offer_media) const {
    // 1. 匹配条件逐级放宽：先要求编码和规格都匹配；失败后不检查规格重试；再失败则不检查编码，
    //    此时选中 offer 的第一个编码方案，方向设为 inactive，相当于拒绝该 m-line 但仍保留它
    bool check_profile = true;
    bool check_codec = true;
    const RtcTrackConfigure *cfg_ptr = nullptr;

    // 2. 选择该媒体类型的本端配置；未知类型不生成 answer m-line
    switch (offer_media.type) {
        case TrackAudio: cfg_ptr = &audio; break;
        case TrackVideo: cfg_ptr = &video; break;
        case TrackApplication: cfg_ptr = &application; break;
        default: return;
    }
    auto &configure = *cfg_ptr;

RETRY:

    // 3. datachannel：复制 offer 的 m-line，替换为本端的 ICE/DTLS 参数；
    //    未编译 SCTP 支持时端口置 0，拒绝该 m-line
    if (offer_media.type == TrackApplication) {
        RtcMedia answer_media = offer_media;
        answer_media.port = getAnswerMediaPort(offer_media);
        answer_media.role = mathDtlsRole(offer_media.role);
        answer_media.ice_ufrag = configure.ice_ufrag;
        answer_media.ice_pwd = configure.ice_pwd;
        answer_media.fingerprint = configure.fingerprint;
        answer_media.ice_lite = configure.ice_lite;
#ifdef ENABLE_SCTP
        answer_media.candidate = configure.candidate;
#else
        answer_media.port = 0;
        WarnL << "answer sdp忽略application mline, 请安装usrsctp后再测试datachannel功能";
#endif
        ret->media.emplace_back(answer_media);
        return;
    }
    // 4. 按本端偏好顺序逐个尝试编码，命中第一个后生成 answer m-line 并返回
    for (auto &codec : configure.preferred_codec) {
        // 双方都是 ICE lite 时无法完成连通性检查（RFC 8445 要求至少一方为 full）。
        // 注意：这里每次都 continue，三轮重试后也不会生成该 m-line，answer 会少一条 m-line
        if (offer_media.ice_lite && configure.ice_lite) {
            WarnL << "answer sdp配置为ice_lite模式，与offer sdp中的ice_lite模式冲突";
            continue;
        }
        // 4.1 在 offer 的编码方案中按 offer 的顺序查找第一个符合条件的
        const RtcCodecPlan *selected_plan = nullptr;
        for (auto &plan : offer_media.plan) {
            // 先检查编码格式是否为偏好  [AUTO-TRANSLATED:b7fb32a0]
            // First check if the encoding format is preferred
            if (check_codec && getCodecId(plan.codec) != codec) {
                continue;
            }
            // 命中偏好的编码格式,然后检查规格  [AUTO-TRANSLATED:a859c839]
            // Hit the preferred encoding format, then check the specifications
            if (check_profile && !onCheckCodecProfile(plan, codec)) {
                continue;
            }
            // 找到中意的codec  [AUTO-TRANSLATED:4b5eebfd]
            // Find the desired codec
            selected_plan = &plan;
            break;
        }
        if (!selected_plan) {
            // offer中该媒体的所有的codec都不支持  [AUTO-TRANSLATED:3b57b86f]
            // All codecs for this media in the offer are not supported
            continue;
        }
        // 4.2 基本字段：类型/mid/proto/地址沿用 offer；rtcp-mux、rtcp-rsize、trickle、renomination 取双方的"与"；
        //     ICE 凭证、指纹、ice-lite、candidate 使用本端配置；simulcast 信息照抄 offer
        RtcMedia answer_media;
        answer_media.type = offer_media.type;
        answer_media.mid = offer_media.mid;
        answer_media.proto = offer_media.proto;
        answer_media.port = getAnswerMediaPort(offer_media);
        answer_media.addr = offer_media.addr;
        answer_media.bandwidth = offer_media.bandwidth;
        answer_media.rtcp_addr = offer_media.rtcp_addr;
        answer_media.rtcp_mux = offer_media.rtcp_mux && configure.rtcp_mux;
        answer_media.rtcp_rsize = offer_media.rtcp_rsize && configure.rtcp_rsize;
        answer_media.ice_trickle = offer_media.ice_trickle && configure.ice_trickle;
        answer_media.ice_renomination = offer_media.ice_renomination && configure.ice_renomination;
        answer_media.ice_ufrag = configure.ice_ufrag;
        answer_media.ice_pwd = configure.ice_pwd;
        answer_media.fingerprint = configure.fingerprint;
        answer_media.ice_lite = configure.ice_lite;
        answer_media.candidate = configure.candidate;
        // copy simulicast setting
        answer_media.rtp_rids = offer_media.rtp_rids;
        answer_media.rtp_ssrc_sim = offer_media.rtp_ssrc_sim;

        // 4.3 DTLS 角色与 offer 互补（offer 没有 a=setup 时按 actpass 处理，answer 为 passive）
        answer_media.role = mathDtlsRole(offer_media.role);

        // 4.4 方向协商；第三轮（不检查 codec）时直接设为 inactive
        // 如果codec匹配失败，那么禁用该track  [AUTO-TRANSLATED:037de9a8]
        // If the codec matching fails, then disable the track
        answer_media.direction = check_codec ? matchDirection(offer_media.direction, configure.direction) : RtpDirection::inactive;
        // offer 方向为 invalid（没有方向属性）时跳过；对所有偏好编码结果都一样，最终会走到 4 轮结束不生成 m-line
        if (answer_media.direction == RtpDirection::invalid) {
            continue;
        }
        if (answer_media.direction == RtpDirection::sendrecv) {
            // 如果是收发双向，那么我们拷贝offer sdp的ssrc，确保ssrc一致  [AUTO-TRANSLATED:d4a621f2]
            // If it is bidirectional, then we copy the offer sdp ssrc to ensure ssrc consistency
            answer_media.rtp_rtx_ssrc = offer_media.rtp_rtx_ssrc;
        }

        // 4.5 选中的编码作为 plan[0]，再按 RTSP 源流修正 fmtp
        // 添加媒体plan  [AUTO-TRANSLATED:3f730050]
        // Add media plan
        answer_media.plan.emplace_back(*selected_plan);
        onSelectPlan(answer_media.plan.back(), codec);

        // 已加入 answer 的 pt，只在下面 #if 0 的代码中使用
        set<uint8_t> pt_selected = { selected_plan->pt };

        // 4.6 附加方案：只接受 apt 指向选中编码的 rtx；red / ulpfec 只要本端开启就全部接受
        // 添加rtx,red,ulpfec plan  [AUTO-TRANSLATED:1abff0c1]
        // Add rtx, red, ulpfec plan
        if (configure.support_red || configure.support_rtx || configure.support_ulpfec) {
            for (auto &plan : offer_media.plan) {
                if (!strcasecmp(plan.codec.data(), "rtx")) {
                    if (configure.support_rtx && atoi(plan.getFmtp("apt").data()) == selected_plan->pt) {
                        answer_media.plan.emplace_back(plan);
                        pt_selected.emplace(plan.pt);
                    }
                    continue;
                }
                if (!strcasecmp(plan.codec.data(), "red")) {
                    if (configure.support_red) {
                        answer_media.plan.emplace_back(plan);
                        pt_selected.emplace(plan.pt);
                    }
                    continue;
                }
                if (!strcasecmp(plan.codec.data(), "ulpfec")) {
                    if (configure.support_ulpfec) {
                        answer_media.plan.emplace_back(plan);
                        pt_selected.emplace(plan.pt);
                    }
                    continue;
                }
            }
        }

        // 对方和我方都支持的扩展，那么我们才支持  [AUTO-TRANSLATED:a6cd98b2]
        // We only support extensions that are supported by both the other party and us
        // 4.7 头扩展：沿用 offer 的 id 和 URI，方向重新协商；协商结果为 inactive/invalid 的扩展丢弃
        for (auto &ext : offer_media.extmap) {
            auto it = configure.extmap.find(RtpExt::getExtType(ext.ext));
            if (it != configure.extmap.end()) {
                auto new_dir = matchDirection(ext.direction, it->second);
                switch (new_dir) {
                    case RtpDirection::invalid:
                    case RtpDirection::inactive: continue;
                    default: break;
                }
                answer_media.extmap.emplace_back(ext);
                answer_media.extmap.back().direction = new_dir;
            }
        }

        // 4.8 rtcp-fb：主编码只保留 offer 与本端配置的交集（附加方案的 rtcp-fb 保持 offer 原样）
        auto &rtcp_fb_ref = answer_media.plan[0].rtcp_fb;
        rtcp_fb_ref.clear();
        // 对方和我方都支持的rtcpfb，那么我们才支持  [AUTO-TRANSLATED:f10450bb]
        // We only support rtcpfb that is supported by both the other party and us
        for (auto &fp : selected_plan->rtcp_fb) {
            if (configure.rtcp_fb.find(fp) != configure.rtcp_fb.end()) {
                // 对方该rtcp被我们支持  [AUTO-TRANSLATED:3b16e666]
                // The other party's rtcp is supported by us
                rtcp_fb_ref.emplace(fp);
            }
        }

#if 0
        // todo 此处为添加无效的plan，webrtc sdp通过调节plan pt顺序选择匹配的codec，意味着后面的codec其实放在sdp中是无意义的  [AUTO-TRANSLATED:502d0cb2]
        // todo This is to add an invalid plan. WebRTC sdp selects the matching codec by adjusting the plan pt order, which means that the subsequent codecs are actually meaningless in the sdp
        for (auto &plan : offer_media.plan) {
            if (pt_selected.find(plan.pt) == pt_selected.end()) {
                answer_media.plan.emplace_back(plan);
            }
        }
#endif
        ret->media.emplace_back(answer_media);
        return;
    }

    // 5. 所有偏好编码都没匹配上：依次放宽条件重试（最多共三轮）；三轮都失败则不生成 m-line
    if (check_profile) {
        // 如果是由于检查profile导致匹配失败，那么重试一次，且不检查profile  [AUTO-TRANSLATED:897fa4ae]
        // If the matching fails due to profile check, retry once and do not check profile
        check_profile = false;
        goto RETRY;
    }

    if (check_codec) {
        // 如果是由于检查codec导致匹配失败，那么重试一次，且不检查codec  [AUTO-TRANSLATED:fbd85968]
        // If the matching fails due to codec check, retry once and do not check codec
        check_codec = false;
        goto RETRY;
    }
}

void RtcConfigure::setPlayRtspInfo(const string &sdp) {
    // 先把音视频方向都设为 inactive，源流中没有的类型在 answer 中就是 inactive
    RtcSession session;
    video.direction = RtpDirection::inactive;
    audio.direction = RtpDirection::inactive;

    // 解析源流的 RTSP SDP；每种类型若有多个 m-line，以最后一个为准。只取每个 m-line 的第一个编码方案
    session.loadFrom(sdp);
    for (auto &m : session.media) {
        switch (m.type) {
            case TrackVideo: {
                // 有视频源：本端只发送，偏好编码限定为源流编码
                video.direction = RtpDirection::sendonly;
                _rtsp_video_plan = std::make_shared<RtcCodecPlan>(m.plan[0]);
                video.preferred_codec.clear();
                video.preferred_codec.emplace_back(getCodecId(_rtsp_video_plan->codec));
                break;
            }
            case TrackAudio: {
                audio.direction = RtpDirection::sendonly;
                _rtsp_audio_plan = std::make_shared<RtcCodecPlan>(m.plan[0]);
                audio.preferred_codec.clear();
                audio.preferred_codec.emplace_back(getCodecId(_rtsp_audio_plan->codec));
                break;
            }
            default: break;
        }
    }
}

/// H264 fmtp 参数名 profile-level-id（RFC 6184）
static const string kH264Profile { "profile-level-id" };
/// H265 fmtp 参数名 profile-id（RFC 7798）
static const string kH265Profile { "profile-id" };
/// H264 fmtp 参数名 packetization-mode（RFC 6184）
static const string kMode { "packetization-mode" };

bool RtcConfigure::onCheckCodecProfile(const RtcCodecPlan &plan, CodecId codec) const {
    // 1. 音频：与源流编码相同时，采样率和声道数也必须一致（服务端不做重采样）
    if (_rtsp_audio_plan && codec == getCodecId(_rtsp_audio_plan->codec)) {
        if (plan.sample_rate != _rtsp_audio_plan->sample_rate || plan.channel != _rtsp_audio_plan->channel) {
            // 音频采样率和通道数必须相同  [AUTO-TRANSLATED:6e591932]
            // Audio sampling rate and number of channels must be the same
            return false;
        }
        return true;
    }
    // 2. H264：profile-level-id 字符串必须完全相同（不区分大小写）。
    //    注意 fmtp 的 operator[] 在 key 不存在时会插入空值：const_cast 会因此修改调用方传入的 offer plan，
    //    _rtsp_video_plan 也可能被插入空的 profile-level-id
    if (_rtsp_video_plan && codec == CodecH264 && getCodecId(_rtsp_video_plan->codec) == CodecH264) {
        // h264时，profile-level-id  [AUTO-TRANSLATED:94a5f360]
        // When h264, profile-level-id
        if (strcasecmp(_rtsp_video_plan->fmtp[kH264Profile].data(), const_cast<RtcCodecPlan &>(plan).fmtp[kH264Profile].data())) {
            // profile-level-id 不匹配  [AUTO-TRANSLATED:814ec4c4]
            // profile-level-id does not match
            return false;
        }
        return true;
    }

    // 3. H265：profile-id 必须相同（同样存在上面 operator[] 插入空值的副作用）
    if (_rtsp_video_plan && codec == CodecH265 && getCodecId(_rtsp_video_plan->codec) == CodecH265) {
        // h265时，profile-id
        if (strcasecmp(_rtsp_video_plan->fmtp[kH265Profile].data(), const_cast<RtcCodecPlan &>(plan).fmtp[kH265Profile].data())) {
            // profile-id 不匹配
            return false;
        }
        return true;
    }

    // 4. 其它情况（非 RTSP 播放场景或其它编码）不检查规格
    return true;
}

/**
 Single NAI Unit Mode = 0. // Single NAI mode (Only nals from 1-23 are allowed)
 Non Interleaved Mode = 1，// Non-interleaved Mode: 1-23，24 (STAP-A)，28 (FU-A) are allowed
 Interleaved Mode = 2,  // 25 (STAP-B)，26 (MTAP16)，27 (MTAP24)，28 (EU-A)，and 29 (EU-B) are allowed.
 Single NAI Unit Mode = 0. // Single NAI mode (Only nals from 1-23 are allowed)
 Non Interleaved Mode = 1，// Non-interleaved Mode: 1-23，24 (STAP-A)，28 (FU-A) are allowed
 Interleaved Mode = 2,  // 25 (STAP-B)，26 (MTAP16)，27 (MTAP24)，28 (EU-A)，and 29 (EU-B) are allowed.
 *
 * [AUTO-TRANSLATED:b1526114]
 **/
void RtcConfigure::onSelectPlan(RtcCodecPlan &plan, CodecId codec) const {
    // 1. H264：packetization-mode 与源流一致；源流没写时按配置项 rtp.h264_stap_a 取 1 或 0
    //    （上方块注释列出了各模式允许的 NAL 类型）
    if (_rtsp_video_plan && codec == CodecH264 && getCodecId(_rtsp_video_plan->codec) == CodecH264) {
        // h264时，设置packetization-mod为一致  [AUTO-TRANSLATED:59a00889]
        // When h264, set packetization-mod to be consistent
        auto mode = _rtsp_video_plan->fmtp[kMode];
        GET_CONFIG(bool, h264_stap_a, Rtp::kH264StapA);
        plan.fmtp[kMode] = mode.empty() ? std::to_string(h264_stap_a) : mode;
    }
    // 2. AAC：直接使用源流的 fmtp（包含 config 等解码必需的参数）
    if (_rtsp_audio_plan && codec == CodecAAC && getCodecId(_rtsp_audio_plan->codec) == CodecAAC) {
        // aac时，设置fmtp
        plan.fmtp = _rtsp_audio_plan->fmtp;
    }
#if 0 // answer sdp是否开启fec由answer决定
    if (codec == CodecOpus) {
        // 开启Opus内带FEC（in-band FEC），提升音频抗丢包能力
        plan.fmtp["useinbandfec"] = "1";
        // 开启DTX（不连续传输），静音时降低带宽消耗
        plan.fmtp["usedtx"] = "1";
    }
#endif
}

} // namespace mediakit
