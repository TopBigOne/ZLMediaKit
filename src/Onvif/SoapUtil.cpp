/*
 * Copyright (c) 2016-present The ZLMediaKit project authors. All Rights Reserved.
 *
 * This file is part of ZLMediaKit(https://github.com/ZLMediaKit/ZLMediaKit).
 *
 * Use of this source code is governed by MIT-like license that can be found in the
 * LICENSE file in the root of the source tree. All contributing project authors
 * may be found in the AUTHORS file in the root of the source tree.
 */

#include <ctime>
#include <iomanip>
#include <random>
#include "SoapUtil.h"
#include "Util/util.h"
#include "Util/SHA1.h"
#include "Util/logger.h"
#include "Util/base64.h"
#include "Util/onceToken.h"
#include "Http/HttpRequester.h"
#include "Rtsp/Rtsp.h"

using namespace std;
using namespace toolkit;
using namespace mediakit;

/**
 * 在 parent 的直接子节点中查找名称匹配 end_str 的第一个节点，忽略命名空间前缀且不区分大小写。
 * 例如 end_str 为 "Body" 时，可匹配 <Body>、<s:Body>、<SOAP-ENV:body>。
 * 不同厂商设备返回的命名空间前缀五花八门，所以不能按全名匹配。
 */
static pugi::xml_node find_node(const pugi::xml_node &parent, const std::string &end_str) {
    auto ret = parent.find_child([&](const pugi::xml_node &node) {
        auto name = node.name();
        auto len = strlen(name);
        if (len < end_str.size()) {
            return false;
        }
        if (len == end_str.size()) {
            // 无前缀：整名比较
            return strcasecmp(name, end_str.data()) == 0;
        }
        // 有前缀：要求形如 "prefix:end_str"
        // (len > end_str.size() 保证了下面的 -1 下标不会越界；原实现在长度相等但大小写不同时会读 name[-1])
        if (name[len - end_str.size() - 1] != ':') {
            return false;
        }
        return strcasecmp(name + len - end_str.size(), end_str.data()) == 0;
    });
    return ret;
}

/////////////////////////////////////////////////////////////////////////////////////////////////////////

SoapObject::SoapObject() {
    _root = std::make_shared<pugi::xml_node>();
}

SoapObject::SoapObject(std::shared_ptr<pugi::xml_node> node) {
    _root = std::move(node);
}

void SoapObject::load(const char *data, size_t len) {
    // 用 xml_document 作为根，赋值给 shared_ptr<xml_node>（xml_document 继承自 xml_node）
    auto doc = std::make_shared<pugi::xml_document>();
    // 注意必须用 load_buffer：原实现调用 load_string(data, len)，而 load_string 的第二个参数是解析选项(options)
    // 而不是长度，len 被当成了位标志，且 load_string 要求 '\0' 结尾，UDP/HTTP 数据不保证这一点
    auto result = doc->load_buffer(data, len);
    if (!result) {
        throw std::invalid_argument(string("解析xml失败:") + result.description());
    }
    _root = std::move(doc);
}

SoapObject::operator bool() const {
    return !_root->empty();
}

SoapObject SoapObject::operator[](const string &path) const{
    // 按路径逐级向下查找；hit 只是节点句柄（拷贝很廉价）
    pugi::xml_node hit = *_root;
    auto node_name = split(path, "/");
    for (auto &node : node_name) {
        hit = find_node(hit, node);
        if (hit.empty()) {
            return SoapObject();
        }
    }
    // 删除器捕获 _root，确保根 document 在子节点对象存活期间不被释放
    auto ref = _root;
    shared_ptr<pugi::xml_node> node(new pugi::xml_node(std::move(hit)), [ref](pugi::xml_node *ptr) {
        delete ptr;
    });
    return SoapObject(std::move(node));
}

SoapObject SoapObject::operator[](size_t index) const {
    for (auto &hit : *_root) {
        if (index-- == 0) {
            auto ref = _root;
            shared_ptr<pugi::xml_node> node(new pugi::xml_node(hit), [ref](pugi::xml_node *ptr) {
                delete ptr;
            });
            return SoapObject(node);
        }
    }
    return SoapObject();
}

std::string SoapObject::as_string() const {
    if (!(bool) (*this)) {
        return "";
    }
    xml_string_writer writer;
    _root->print(writer);
    return writer.result;
}

pugi::xml_node SoapObject::as_xml() const {
    return *_root;
}

SoapObject::SoapObject(const pugi::xml_node &node, const SoapObject &ref) {
    auto root = ref._root;
    _root.reset(new pugi::xml_node(node.internal_object()), [root](pugi::xml_node *ptr) {
        delete ptr;
    });
}

/**
 * WS-Discovery Probe 报文
 * Types 指定为 NetworkVideoTransmitter（网络视频发送端，即 IPC/NVR），只让视频设备回复
 */
std::string SoapUtil::createDiscoveryString(const string &uuid_in) {
    auto uuid = uuid_in;
    if (uuid.empty()) {
        uuid = createUuidString();
    }
    // 注意：Action 的 mustUnderstand 属性前缀必须是已声明的 e（soap-envelope），
    // 原实现写成了未声明的 "a:"，xml 命名空间不合法，严格校验的设备会直接丢弃该 Probe
    static constexpr char str_fmt[] = "<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n"
                                      "<e:Envelope xmlns:e=\"http://www.w3.org/2003/05/soap-envelope\"\n"
                                      "            xmlns:w=\"http://schemas.xmlsoap.org/ws/2004/08/addressing\"\n"
                                      "            xmlns:d=\"http://schemas.xmlsoap.org/ws/2005/04/discovery\"\n"
                                      "            xmlns:dn=\"http://www.onvif.org/ver10/network/wsdl\">\n"
                                      "    <e:Header>\n"
                                      "        <w:MessageID>%s</w:MessageID>\n"
                                      "        <w:To e:mustUnderstand=\"true\">urn:schemas-xmlsoap-org:ws:2005:04:discovery</w:To>\n"
                                      "        <w:Action e:mustUnderstand=\"true\">http://schemas.xmlsoap.org/ws/2005/04/discovery/Probe</w:Action>\n"
                                      "    </e:Header>\n"
                                      "    <e:Body>\n"
                                      "        <d:Probe>\n"
                                      "            <d:Types>dn:NetworkVideoTransmitter</d:Types>\n"
                                      "        </d:Probe>\n"
                                      "    </e:Body>\n"
                                      "</e:Envelope>";
    return print_to_string(str_fmt, uuid.data());
}

// 生成 4 位大写十六进制随机串
static std::string creatString4() {
    // 随机引擎只初始化一次：原实现每次调用都用 random_device 重新播种，开销大且在部分平台熵不足
    static thread_local std::mt19937 rng(std::random_device{}());
    string ret = StrPrinter << std::hex << std::uppercase << std::setw(4) << std::setfill('0') << (rng() & 0xFFFF);
    return ret;
}

std::string SoapUtil::createUuidString() {
    // 8-4-4-4-12 格式；原实现缺少 setw(4)，高位为 0 时位数不足，uuid 长度不固定
    auto ret = std::string("uuid:") +
               creatString4() + creatString4() + '-' +
               creatString4() + '-' +
               creatString4() + '-' +
               creatString4() + '-' +
               creatString4() + creatString4() + creatString4();
    TraceL << ret;
    return ret;
}

// 获取当前 UTC 时间，格式为 xsd:dateTime，例如 2026-12-24T08:00:00Z
static string getUtcTimeStr() {
    auto now = ::time(nullptr);
    struct tm tm_utc {};
#ifdef _WIN32
    gmtime_s(&tm_utc, &now);
#else
    gmtime_r(&now, &tm_utc);
#endif
    char buf[32] = {0};
    strftime(buf, sizeof(buf), "%Y-%m-%dT%H:%M:%SZ", &tm_utc);
    return buf;
}

/**
 * 生成 WS-Security UsernameToken 的 PasswordDigest
 * Digest = Base64( SHA1( nonce(原始字节) + created + password ) )
 * 其中 created 必须是 UTC 时间且为合法的 xsd:dateTime。
 * 原实现用本地时间 + "%z"（输出 +0800，缺少冒号，不是合法 xsd:dateTime），
 * 很多设备会因时间格式非法或与设备 UTC 时间偏差过大而判定鉴权失败
 */
static tuple<string/*passdigest*/, string/*nonce*/, string/*timestamp*/>
makePasswordDigest(const string &user_name, const string &passwd) {
    static thread_local std::mt19937 rng(std::random_device{}());
    string nonce;
    nonce.resize(16);
    for (auto &ch : nonce) {
        ch = rng() & 0xFF;
    }
    auto timestamp = getUtcTimeStr();
    auto passdigest = SHA1::encode_bin(nonce + timestamp + passwd);
    return std::make_tuple(encodeBase64(passdigest), encodeBase64(nonce), timestamp);
}

// xml 文本转义，防止用户名中含 & < > 等字符时生成非法 xml
static string xmlEscape(const string &str) {
    string ret;
    ret.reserve(str.size());
    for (auto ch : str) {
        switch (ch) {
            case '&': ret += "&amp;"; break;
            case '<': ret += "&lt;"; break;
            case '>': ret += "&gt;"; break;
            case '"': ret += "&quot;"; break;
            case '\'': ret += "&apos;"; break;
            default: ret.push_back(ch); break;
        }
    }
    return ret;
}

// 生成 SOAP Header 里的 <Security> 节点（s: 前缀在外层 Envelope 中声明）
static std::string
createSoapSecurity(const string &user_name, const string &passdigest, const string &nonce, const string &timestamp) {
    static constexpr char str_fmt[] =
            R"(<Security s:mustUnderstand="1" xmlns="http://docs.oasis-open.org/wss/2004/01/oasis-200401-wss-wssecurity-secext-1.0.xsd">
            <UsernameToken>
            <Username>%s</Username>
            <Password Type="http://docs.oasis-open.org/wss/2004/01/oasis-200401-wss-username-token-profile-1.0#PasswordDigest">%s</Password>
            <Nonce EncodingType="http://docs.oasis-open.org/wss/2004/01/oasis-200401-wss-soap-message-security-1.0#Base64Binary">%s</Nonce>
            <Created xmlns="http://docs.oasis-open.org/wss/2004/01/oasis-200401-wss-wssecurity-utility-1.0.xsd">%s</Created>
            </UsernameToken></Security>)";
    auto escaped_user = xmlEscape(user_name);
    return print_to_string(str_fmt, escaped_user.data(), passdigest.data(), nonce.data(), timestamp.data());
}

std::string SoapUtil::createSoapRequest(const string &body, const string &user_name, const string &passwd) {
    // SOAP 1.2 Envelope：s = soap-envelope，a = ws-addressing
    string header = R"(<s:Envelope xmlns:s="http://www.w3.org/2003/05/soap-envelope" xmlns:a="http://www.w3.org/2005/08/addressing"><s:Header>)";
    if (!user_name.empty() && !passwd.empty()) {
        // 有账号密码才带鉴权头；无鉴权头的请求用于探测设备是否需要鉴权
        auto req = makePasswordDigest(user_name, passwd);
        header += createSoapSecurity(user_name, std::get<0>(req), std::get<1>(req), std::get<2>(req));
    }
    header += R"(</s:Header><s:Body xmlns:xsi="http://www.w3.org/2001/XMLSchema-instance" xmlns:xsd="http://www.w3.org/2001/XMLSchema">)";
    header += body;
    header += R"(</s:Body></s:Envelope>)";
    return header;
}

SoapErr::SoapErr(std::string url,
                 std::string action,
                 SockException ex,
                 const mediakit::Parser &parser,
                 std::string err) {
    _url = std::move(url);
    _action = std::move(action);
    _net_err = std::move(ex);
    if (!parser.status().empty()) {
        _http_code = atoi(parser.status().data());
        _http_msg = parser.statusStr();
    } else if (_net_err) {
        // 网络错误，没有收到 http 回复
        _http_code = 0;
    } else {
        // 没有 http 回复的自定义错误（如 "get media service failed"）：
        // 原实现 atoi("") 得到 0，导致 operator string 走到 "http bad status:0" 分支，真正的错误原因被吞掉
        _http_code = 200;
    }
    _other_err = std::move(err);
}

SoapErr::operator std::string() const {
    _StrPrinter printer;
    printer << "request onvif service failed, url:" << _url << ", action:" << _action << ", ";
    if (_net_err) {
        return printer << "network err:" << _net_err.what() << endl;
    }
    if (_http_code != 200) {
        printer << "http bad status:" << _http_code << " " << _http_msg;
        if (!_other_err.empty()) {
            // 非 200 时若能解析出 SOAP Fault 原因，一并输出，便于区分鉴权失败等具体原因
            printer << ", " << _other_err;
        }
        return printer << endl;
    }
    if (!_other_err.empty()) {
        return printer << _other_err << endl;
    }
    return "";
}

SoapErr::operator bool() const {
    return _net_err || _http_code != 200 || !_other_err.empty();
}

bool SoapErr::empty() const {
    return !*this;
}

int SoapErr::httpCode() const {
    return _http_code;
}

std::ostream& operator<<(std::ostream& sout, const SoapErr &err) {
    sout << (string)err;
    return sout;
}

// 从 SOAP 回复中提取 Fault 原因（SOAP 1.2: Fault/Reason/Text，SOAP 1.1: Fault/faultstring）
static string getSoapFaultReason(const SoapObject &body) {
    auto fault = body["Fault"];
    if (!fault) {
        return "";
    }
    string reason = fault["Reason/Text"].as_xml().text().as_string();
    if (reason.empty()) {
        reason = fault["faultstring"].as_xml().text().as_string();
    }
    return reason.empty() ? "unknown reason" : reason;
}

void SoapUtil::sendSoapRequest(const string &url, const string &SOAPAction, const string &body, const SoapRequestCB &func,
                               float timeout_sec) {
    HttpRequester::Ptr requester(new HttpRequester);
    requester->setMethod("POST");
    requester->setBody(body);
    // SOAP 1.2 的 action 放在 Content-Type 参数里；同时带上 SOAP 1.1 的 SOAPAction 头以兼容老设备
    requester->addHeader("Content-Type", "text/xml; charset=utf-8; action=" + SOAPAction);
    requester->addHeader("Accept", "text/xml; charset=utf-8");
    requester->addHeader("SOAPAction", SOAPAction);
    // lambda 里持有 requester 自身，形成循环引用以保证请求期间对象存活；回调结束时通过 onceToken 释放
    requester->startRequester(url, [url, SOAPAction, func, requester](const SockException &ex,
                                                                      const Parser &parser) mutable {

        onceToken token(nullptr, [&]() mutable {
            requester.reset();
        });
        auto invoker = [&](const SoapObject &node, const SoapErr &err) {
            if (err) {
                WarnL << err;
            }
            if (func) {
                func(node, err);
            }
        };

        // 1. 网络错误
        if (ex) {
            invoker(SoapObject(), SoapErr(url, SOAPAction, ex, parser));
            return;
        }

        // 2. 解析 xml；非 200 时设备通常也会带 SOAP Fault（如 "Sender not Authorized"），尽量解析出原因
        SoapObject root;
        string parse_err;
        try {
            root.load(parser.content().data(), parser.content().size());
        } catch (std::exception &e) {
            parse_err = string("[parse xml failed]:") + e.what();
        }
        auto soap_body = root["Envelope/Body"];

        if (parser.status() != "200") {
            string fault_reason;
            if (soap_body) {
                fault_reason = getSoapFaultReason(soap_body);
                if (!fault_reason.empty()) {
                    fault_reason = "[onvif soap fault]:" + fault_reason;
                }
            }
            invoker(SoapObject(), SoapErr(url, SOAPAction, ex, parser, fault_reason));
            return;
        }
        if (!parse_err.empty()) {
            invoker(SoapObject(), SoapErr(url, SOAPAction, ex, parser, parse_err));
            return;
        }
        // 3. 结构校验：必须有 Envelope/Body
        if (!soap_body) {
            invoker(SoapObject(), SoapErr(url, SOAPAction, ex, parser, "[invalid onvif soap response]: no Envelope/Body"));
            return;
        }
        // 4. 200 但带 SOAP Fault
        auto fault_reason = getSoapFaultReason(soap_body);
        if (!fault_reason.empty()) {
            invoker(SoapObject(), SoapErr(url, SOAPAction, ex, parser, "[onvif soap fault]:" + fault_reason));
            return;
        }
        // 成功：把 Body 节点交给业务层
        invoker(soap_body, SoapErr(url, SOAPAction, ex, parser));
    }, timeout_sec);
}

void SoapUtil::sendGetDeviceInformation(const std::string &device_service, const std::string &user_name,
                                        const std::string &pwd, SoapRequestCB cb) {
    static constexpr char action_url[] = R"("http://www.onvif.org/ver10/device/wsdl/GetDeviceInformation")";
    static constexpr char str_fmt[] = R"(<GetDeviceInformation xmlns="http://www.onvif.org/ver10/device/wsdl"/>)";
    auto body = SoapUtil::createSoapRequest(str_fmt, user_name, pwd);
    SoapUtil::sendSoapRequest(device_service, action_url, body, std::move(cb));
}

void SoapUtil::sendGetProfiles(bool is_media2, const string &media_url, const string &user_name, const string &pwd,
                               const onGetProfilesResponse &cb) {
    auto invoker = [is_media2, cb](const SoapObject &res, const SoapErr &err) {
        if (err) {
            cb(err, vector<onGetProfilesResponseTuple>());
            return;
        }
        // 按分辨率(像素数)排序；media1 和 media2 的 xml 结构不同:
        //   media1: Profiles/VideoEncoderConfiguration/{Encoding, Resolution/Width, Resolution/Height}
        //   media2: Profiles/Configurations/VideoEncoder/{Encoding, Resolution/Width, Resolution/Height}
        multimap<int, onGetProfilesResponseTuple> sorted;
        for (auto &xml_node : res["GetProfilesResponse"].as_xml()) {
            SoapObject obj(xml_node, res);
            // GetStreamUri 需要的是 profile 的 token 属性，Name 只是展示名，仅在无 token 时兜底
            auto profile_name = obj["Name"].as_xml().text().as_string();
            auto token = xml_node.attribute("token");
            if (token) {
                profile_name = token.value();
            }
            auto codec = obj[string(is_media2 ? "Configurations/VideoEncoder/Encoding"
                                              : "VideoEncoderConfiguration/Encoding")].as_xml().text().as_string();
            auto width = obj[string(is_media2 ? "Configurations/VideoEncoder/Resolution/Width"
                                              : "VideoEncoderConfiguration/Resolution/Width")].as_xml().text().as_int();
            auto height = obj[string(is_media2 ? "Configurations/VideoEncoder/Resolution/Height"
                                               : "VideoEncoderConfiguration/Resolution/Height")].as_xml().text().as_int();
            sorted.emplace(width * height, std::make_tuple(profile_name, codec, width, height));
        }
        // multimap 升序，倒序取出得到高分辨率在前
        vector<onGetProfilesResponseTuple> result;
        result.reserve(sorted.size());
        for (auto it = sorted.rbegin(); it != sorted.rend(); ++it) {
            result.emplace_back(it->second);
        }
        cb(err, result);
    };
    static constexpr char action_url[] = R"("http://www.onvif.org/ver10/media/wsdl/GetProfiles")";
    static constexpr char str_fmt[] = R"(<GetProfiles xmlns="http://www.onvif.org/ver10/media/wsdl"/>)";
    static constexpr char action_url2[] = R"("http://www.onvif.org/ver20/media/wsdl/GetProfiles")";
    static constexpr char str_fmt2[] = R"(<GetProfiles xmlns="http://www.onvif.org/ver20/media/wsdl"><Type>All</Type></GetProfiles>)";

    auto body = SoapUtil::createSoapRequest(is_media2 ? str_fmt2 : str_fmt, user_name, pwd);
    SoapUtil::sendSoapRequest(media_url, is_media2 ? action_url2 : action_url, body, invoker);
}

void SoapUtil::sendGetServices(const std::string &device_service, const std::initializer_list<std::string> &ns_filter,
                               const std::string &user_name, const std::string &pwd, const onGetServicesResponse &cb) {
    static constexpr char action_url[] = R"("http://www.onvif.org/ver10/device/wsdl/GetServices")";
    static constexpr char str_fmt[] = R"(<GetServices xmlns="http://www.onvif.org/ver10/device/wsdl">
                                            <IncludeCapability>true</IncludeCapability>
                                        </GetServices>)";
    set<string, StrCaseCompare> filter = ns_filter;
    auto body = SoapUtil::createSoapRequest(str_fmt, user_name, pwd);
    SoapUtil::sendSoapRequest(device_service, action_url, body,[filter, cb](const SoapObject &node, const SoapErr &err) {
        onGetServicesResponseMap mp;
        if (err) {
            cb(err, mp);
            return;
        }
        // 回复结构：GetServicesResponse/Service*/{Namespace, XAddr, Version, Capabilities}
        auto res = node["GetServicesResponse"];
        for (auto &xml_node : res.as_xml()) {
            SoapObject obj(xml_node, node);
            string ns = trim(string(obj["Namespace"].as_xml().text().as_string()));
            string xaddr = trim(string(obj["XAddr"].as_xml().text().as_string()));
            if (filter.find(ns) != filter.end()) {
                mp.emplace(ns, xaddr);
            }
        }
        cb(err, mp);
    });
}

// 把用户名密码拼进 rtsp url（设备返回的 url 一般不带鉴权信息），url 已带则保持不变
static string getRtspUrlWithAuth(const std::string &user_name, const std::string &pwd, const string &url) {
    RtspUrl parser;
    try {
        parser.parse(url);
    } catch (std::exception &ex) {
        // 设备返回了非法的 rtsp url，原样返回，避免异常从回调里抛出
        WarnL << "parse rtsp url failed: " << url << ", " << ex.what();
        return url;
    }
    if (user_name.empty() || pwd.empty() || !parser._user.empty() || !parser._passwd.empty()) {
        return url;
    }
    auto ret = url;
    auto pos = ret.find("://");
    if (pos == string::npos) {
        return ret;
    }
    ret.insert(pos + 3, (user_name + ":" + pwd + "@").data());
    return ret;
}

void SoapUtil::sendGetStreamUri(bool is_media2, const string &media_url, const string &profile,
                                const std::string &user_name, const std::string &pwd,
                                const onGetStreamUriResponse &cb) {
    // profile token 来自设备返回，填入 xml 前需转义
    auto profile_token = xmlEscape(profile);
    if (!is_media2) {
        // media1：需指定 StreamSetup（RTP-Unicast over RTSP），回复路径为 GetStreamUriResponse/MediaUri/Uri
        static constexpr char action_url[] = R"("http://www.onvif.org/ver10/media/wsdl/GetStreamUri")";
        static constexpr char str_fmt[] = R"(<GetStreamUri xmlns="http://www.onvif.org/ver10/media/wsdl">
                                              <StreamSetup>
                                                <Stream xmlns="http://www.onvif.org/ver10/schema">%s</Stream>
                                                <Transport xmlns="http://www.onvif.org/ver10/schema">
                                                  <Protocol>%s</Protocol>
                                                </Transport>
                                              </StreamSetup>
                                              <ProfileToken>%s</ProfileToken>
                                            </GetStreamUri>)";

        auto body = SoapUtil::createSoapRequest(print_to_string(str_fmt, "RTP-Unicast", "RTSP", profile_token.data()),
                                                user_name, pwd);
        SoapUtil::sendSoapRequest(media_url, action_url, body, [cb](const SoapObject &node, const SoapErr &err) {
            if (err) {
                cb(err, "");
                return;
            }
            auto res = node["GetStreamUriResponse/MediaUri/Uri"];
            cb(err, trim(string(res.as_xml().text().as_string())));
        });
    } else {
        // media2：只需 Protocol + ProfileToken，回复路径为 GetStreamUriResponse/Uri
        static constexpr char action_url[] = R"("http://www.onvif.org/ver20/media/wsdl/GetStreamUri")";
        static constexpr char str_fmt[] = R"(<GetStreamUri xmlns="http://www.onvif.org/ver20/media/wsdl">
                                                <Protocol>%s</Protocol>
                                                <ProfileToken>%s</ProfileToken>
                                            </GetStreamUri>)";
        auto body = SoapUtil::createSoapRequest(print_to_string(str_fmt, "RTSP", profile_token.data()), user_name, pwd);
        SoapUtil::sendSoapRequest(media_url, action_url, body, [cb](const SoapObject &node, const SoapErr &err) {
            if (err) {
                cb(err, "");
                return;
            }
            auto res = node["GetStreamUriResponse/Uri"];
            cb(err, trim(string(res.as_xml().text().as_string())));
        });
    }
}

/**
 * 获取播放地址的完整异步流程（见 SoapUtil 类注释）
 * 任何一步失败都会回调 cb，并附带一个 invoker：调用方可用新的用户名密码重新走一遍整个流程
 */
static void asyncGetStreamUri_l(const std::string &onvif_url, const std::string &user_name,
                                const std::string &pwd, const SoapUtil::AsyncGetStreamUriCB &cb,
                                std::shared_ptr<int> retry_count) {

    static constexpr char media_ns[] = "http://www.onvif.org/ver10/media/wsdl";
    static constexpr char media2_ns[] = "http://www.onvif.org/ver20/media/wsdl";

    auto invoker = [=](const std::string &user_name, const std::string &pwd) {
        ++*retry_count;
        asyncGetStreamUri_l(onvif_url, user_name, pwd, cb, retry_count);
    };
    // 第 1 步：GetDeviceInformation，探测设备可达性与鉴权
    SoapUtil::sendGetDeviceInformation(onvif_url, user_name, pwd, [=](const SoapObject &body, const SoapErr &err) {
        if (err) {
            cb(err, invoker, *retry_count, "");
            return;
        }

        // 第 2 步：GetServices，拿 media / media2 服务地址，优先 media2
        SoapUtil::sendGetServices(onvif_url, {media_ns, media2_ns}, user_name, pwd,
        [=](const SoapErr &err, SoapUtil::onGetServicesResponseMap &mp) {
            if (err) {
                cb(err, invoker, *retry_count, "");
                return;
            }
            auto media1_url = mp[media_ns];
            auto media2_url = mp[media2_ns];
            bool is_media2 = !media2_url.empty();
            auto media_url = is_media2 ? media2_url : media1_url;
            if (media_url.empty()) {
                static constexpr char action_url[] = R"("http://www.onvif.org/ver10/device/wsdl/GetServices")";
                SoapErr err(onvif_url, action_url, SockException(), mediakit::Parser(),
                            "get media service failed");
                cb(err, invoker, *retry_count, "");
                return;
            }
            // 第 3 步：GetProfiles，取所有码流配置（高分辨率在前）
            SoapUtil::sendGetProfiles(is_media2, media_url, user_name, pwd,
            [=] (const SoapErr &err, const vector<SoapUtil::onGetProfilesResponseTuple> &profile) {
                if (err) {
                    cb(err, invoker, *retry_count, "");
                    return;
                }
                if (profile.empty()) {
                    static constexpr char action_url[] = R"("http://www.onvif.org/ver10/media/wsdl/GetProfiles")";
                    static constexpr char action_url2[] = R"("http://www.onvif.org/ver20/media/wsdl/GetProfiles")";
                    SoapErr err(media_url, is_media2 ? action_url2 : action_url, SockException(), mediakit::Parser(),
                                "get media profile failed");
                    cb(err, invoker, *retry_count, "");
                    return;
                }
                // 第 4 步：用分辨率最高的 profile 获取 rtsp 地址
                auto profile_name = get<0>(profile[0]);
                SoapUtil::sendGetStreamUri(is_media2, media_url, profile_name, user_name, pwd,
                [=](const SoapErr &err, const string &uri) {
                    if (err) {
                        cb(err, invoker, *retry_count, "");
                        return;
                    }
                    if (uri.empty()) {
                        // 回复里没有 Uri 节点时，原实现会当作成功返回空 url
                        static constexpr char action_url[] = R"("http://www.onvif.org/ver10/media/wsdl/GetStreamUri")";
                        static constexpr char action_url2[] = R"("http://www.onvif.org/ver20/media/wsdl/GetStreamUri")";
                        SoapErr err(media_url, is_media2 ? action_url2 : action_url, SockException(), mediakit::Parser(),
                                    "get stream uri failed: empty uri");
                        cb(err, invoker, *retry_count, "");
                        return;
                    }
                    cb(err, invoker, *retry_count, getRtspUrlWithAuth(user_name, pwd, uri));
                });
            });
        });
    });
}

void SoapUtil::asyncGetStreamUri(const std::string &onvif_url, const SoapUtil::AsyncGetStreamUriCB &cb) {
    // 首次不带鉴权，失败后由调用方决定是否带账号密码重试（见 WebApi /index/api/getStreamUrl）
    asyncGetStreamUri_l(onvif_url, "", "", cb, std::make_shared<int>(0));
}
