/*
 * Copyright (c) 2016-present The ZLMediaKit project authors. All Rights Reserved.
 *
 * This file is part of ZLMediaKit(https://github.com/ZLMediaKit/ZLMediaKit).
 *
 * Use of this source code is governed by MIT-like license that can be found in the
 * LICENSE file in the root of the source tree. All contributing project authors
 * may be found in the AUTHORS file in the root of the source tree.
 */

#include <cstring>
#include "Onvif.h"
#include "Util/util.h"
#include "Util/onceToken.h"
#include "pugixml.hpp"
#include "SoapUtil.h"
#include "Common/config.h"
#include "Common/strCoding.h"
#include "Common/MediaSource.h"

using namespace std;
using namespace toolkit;
using namespace mediakit;

//////////// Onvif 相关配置 ///////////
namespace Onvif {
#define ONVIF_FIELD "onvif."
// 本地 UDP socket 绑定的端口（默认 3702）。
// 设备的 ProbeMatches 是单播回到 Probe 的源端口的，所以本地端口并不一定要是 3702；
// 若该端口已被占用（例如本机跑了别的 ONVIF 工具），会自动回退为随机端口。
const string kPort = ONVIF_FIELD"port";
static onceToken token([]() {
    mINI::Instance()[kPort] = 3702;
});

} //namespace Onvif

// WS-Discovery 标准组播地址与端口
static constexpr char kDiscoveryMulticastIp[] = "239.255.255.250";
static constexpr uint16_t kDiscoveryPort = 3702;

// 按任意空白字符（空格、制表、换行）切分字符串，并丢弃空串。
// XAddrs / Scopes 在 xml 里是空白分隔的列表，设备可能用换行或多个空格分隔，
// 用 split(" ") 会得到带 '\n' 的脏数据，所以这里单独实现。
static vector<string> splitBySpace(const string &str) {
    vector<string> ret;
    string item;
    for (auto ch : str) {
        if (ch == ' ' || ch == '\t' || ch == '\r' || ch == '\n') {
            if (!item.empty()) {
                ret.emplace_back(std::move(item));
                item.clear();
            }
            continue;
        }
        item.push_back(ch);
    }
    if (!item.empty()) {
        ret.emplace_back(std::move(item));
    }
    return ret;
}

bool OnvifSearcher::onDeviceCB::operator()(std::map<string, string> &device_info, const std::string &onvif_url) {
    if (expired()) {
        // 超时，返回 false 让上层把本次搜索从 _cb_map 移除
        cb = nullptr;
        return false;
    }
    if (!cb) {
        return false;
    }
    if (!reported.emplace(onvif_url).second) {
        // 同一次搜索里该设备已经回调过了（组播+单播重复回复、多网卡重复收到），忽略但继续监听
        return true;
    }
    return cb(device_info, onvif_url);
}

bool OnvifSearcher::onDeviceCB::expired() const {
    return ticker.elapsedTime() > timeout_ms;
}

/////////////////////////////////////////////////////////////////////////////////////

INSTANCE_IMP(OnvifSearcher)

OnvifSearcher::OnvifSearcher() {
    // 固定使用一个 poller 线程，保证 socket/定时器/_cb_map 都在同一线程访问
    _poller = EventPollerPool::Instance().getPoller();
}

void OnvifSearcher::sendSearchBroadcast(std::string subnet_prefix, onDevice cb, uint64_t timeout_ms) {
    // 切换到 _poller 线程执行，避免多线程访问内部成员
    weak_ptr<OnvifSearcher> weak_self = shared_from_this();
    _poller->async([weak_self, cb, timeout_ms, subnet_prefix]() mutable {
        auto strong_self = weak_self.lock();
        if (strong_self) {
            strong_self->sendSearchBroadcast_l(std::move(subnet_prefix), std::move(cb), timeout_ms);
        }
    });
}

void OnvifSearcher::sendSearchBroadcast_l(const std::string &subnet_prefix, onDevice cb, uint64_t timeout_ms) {
    // WS-Discovery 组播目标地址 239.255.255.250:3702
    static struct sockaddr_in s_search_address;
    static onceToken s_token([]() {
        memset(&s_search_address, 0, sizeof(s_search_address));
        s_search_address.sin_family = AF_INET;
        s_search_address.sin_port = htons(kDiscoveryPort);
        s_search_address.sin_addr.s_addr = inet_addr(kDiscoveryMulticastIp);
    });

    // 1. 懒创建：为每个本机 IPv4 网卡创建一个 UDP socket，之后复用
    GET_CONFIG(uint16_t, onvif_port, Onvif::kPort);
    if (_sock_list.empty()) {
        for (auto &network : SockUtil::getInterfaceList()) {
            auto &local_ip = network["ip"];
            if (!SockUtil::is_ipv4(local_ip.data())) {
                // Probe 报文只走 IPv4 组播，跳过 IPv6 地址
                continue;
            }
            auto sock = Socket::createSocket(_poller, false);
            // 优先绑定配置端口；失败（端口被占用等）则回退随机端口，
            // 否则 socket 的 fd 无效，后续 send 全部失败，搜索静默无结果
            if (!sock->bindUdpSock(onvif_port, local_ip) && !sock->bindUdpSock(0, local_ip)) {
                WarnL << "bind udp socket failed on " << local_ip << ", skip this interface";
                continue;
            }
            SockUtil::setBroadcast(sock->rawFD());
            // 指定组播出口网卡：仅 bind 本地 ip 并不能决定组播从哪个网卡发出（由路由表决定），
            // 不设置的话多网卡机器上所有 socket 的组播都会从默认路由网卡发出，其它网段的设备搜不到
            SockUtil::setMultiIF(sock->rawFD(), local_ip.data());
            weak_ptr<OnvifSearcher> weak_self = shared_from_this();
            sock->setOnRead([weak_self](const Buffer::Ptr &buf, struct sockaddr *addr, int addr_len) {
                auto strong_self = weak_self.lock();
                if (strong_self) {
                    strong_self->onDeviceResponse(buf, addr, addr_len);
                }
            });
            _sock_list.emplace_back(std::move(sock));
            _sock_ip_list.emplace_back(local_ip);
        }
    }

    // 2. 懒创建清理定时器：每秒清理一次超时的搜索请求。
    //    回调对象被 erase 时析构，调用方可借此感知搜索结束（WebApi 就是这样返回 http 响应的）
    if (!_timer) {
        weak_ptr<OnvifSearcher> weak_self = shared_from_this();
        _timer = std::make_shared<Timer>(1, [weak_self]() {
            auto strong_self = weak_self.lock();
            if (!strong_self) {
                return false;
            }
            for (auto it = strong_self->_cb_map.begin(); it != strong_self->_cb_map.end();) {
                if (it->second.expired()) {
                    it = strong_self->_cb_map.erase(it);
                    continue;
                }
                ++it;
            }
            return true;
        }, _poller);
    }

    // 3. 生成本次搜索的 MessageID，并登记回调；设备回复的 RelatesTo 会等于该 uuid
    auto uuid = SoapUtil::createUuidString();
    auto xml = SoapUtil::createDiscoveryString(uuid);
    auto &ref = _cb_map[uuid];
    ref.cb = std::move(cb);
    ref.timeout_ms = timeout_ms;
    ref.ticker.resetTime();

    // 4. 每个网卡都发一次组播 Probe
    for (auto &sock : _sock_list) {
        sock->send(xml, (struct sockaddr *)&s_search_address, sizeof(s_search_address));
    }

    if (subnet_prefix.empty()) {
        return;
    }

    // 5. 指定了网段：逐个单播 Probe 到 subnet_prefix.1 ~ subnet_prefix.254
    //    只从属于该网段的网卡发送：从其它网卡发送时源 ip 不在目标网段，设备回包可能不可达，
    //    且每个网卡都发会让设备重复回复。找不到匹配网卡时（例如跨路由网段）退化为全部网卡都发。
    vector<Socket::Ptr> unicast_socks;
    auto net_prefix = subnet_prefix + ".";
    for (size_t i = 0; i < _sock_list.size(); ++i) {
        if (start_with(_sock_ip_list[i], net_prefix)) {
            unicast_socks.emplace_back(_sock_list[i]);
        }
    }
    if (unicast_socks.empty()) {
        unicast_socks = _sock_list;
    }

    struct sockaddr_in target {};
    target.sin_family = AF_INET;
    target.sin_port = htons(kDiscoveryPort);
    for (int i = 1; i <= 254; ++i) {
        auto ip = net_prefix + std::to_string(i);
        if (inet_pton(AF_INET, ip.c_str(), &target.sin_addr) != 1) {
            // 网段前缀非法（例如传了 "192.168" 或带了多余字符），直接放弃单播
            WarnL << "invalid onvif subnet_prefix: " << subnet_prefix;
            return;
        }
        for (auto &sock : unicast_socks) {
            sock->send(xml, (struct sockaddr *)&target, sizeof(target));
        }
    }
}

/**
 * 解析 ProbeMatch 里的 Scopes 字段，提取设备名称、位置、硬件型号
 * Scopes 形如:
 *   onvif://www.onvif.org/type/video_encoder onvif://www.onvif.org/name/IPC%20Camera
 *   onvif://www.onvif.org/location/country/china onvif://www.onvif.org/hardware/DS-2CD3T46
 * 取每个匹配 scope 的最后一段，并做 url 解码（名称里的空格等会被编码成 %20）
 */
static std::map<string, string> getDeviceInfo(const string &scopes) {
    static const std::map<string, string> keys = {{"onvif://www.onvif.org/location", "location"},
                                                  {"onvif://www.onvif.org/name",     "name"},
                                                  {"onvif://www.onvif.org/hardware", "hardware"}};
    std::map<string, string> ret;
    for (auto &item : splitBySpace(scopes)) {
        string key;
        for (auto &pr : keys) {
            if (start_with(item, pr.first)) {
                key = pr.second;
                break;
            }
        }
        if (!key.empty()) {
            auto pos = item.rfind('/');
            ret.emplace(key, strCoding::UrlDecodeComponent(item.substr(pos + 1)));
        }
    }
    return ret;
}

void OnvifSearcher::onDeviceResponse(const Buffer::Ptr &buf, struct sockaddr *addr, int addr_len) {
    try {
        // 解析 ProbeMatches 报文:
        // <Envelope>
        //   <Header><RelatesTo>uuid:xxx</RelatesTo></Header>
        //   <Body><ProbeMatches><ProbeMatch>
        //     <XAddrs>http://192.168.1.64/onvif/device_service</XAddrs>
        //     <Scopes>onvif://www.onvif.org/name/xxx ...</Scopes>
        //   </ProbeMatch></ProbeMatches></Body>
        // </Envelope>
        // (SoapObject 查找时忽略命名空间前缀)
        SoapObject root;
        root.load(buf->data(), buf->size());
        auto uuid = root["Envelope/Header/RelatesTo"];
        auto device_service = root["Envelope/Body/ProbeMatches/ProbeMatch/XAddrs"];
        auto scopes = root["Envelope/Body/ProbeMatches/ProbeMatch/Scopes"];
        auto map = getDeviceInfo(scopes.as_xml().text().as_string());
        onGotDevice(trim(uuid.as_xml().text().as_string()), map, device_service.as_xml().text().as_string());
    } catch (std::exception &ex) {
        // 收到的不是合法 xml（可能是自己发出的组播被回环收到、或其它 3702 端口的杂包）
        WarnL << ex.what();
    }
}

/**
 * 设备可能同时返回多个 XAddrs（IPv4、IPv6、域名等，空白分隔），
 * 优先挑选 host 为 IPv4 地址的那个，找不到则返回第一个
 */
static string getIpv4Url(const std::string &onvif_url) {
    auto urls = splitBySpace(onvif_url);
    if (urls.empty()) {
        return "";
    }
    for (auto &url : urls) {
        MediaInfo info(url);
        if (SockUtil::is_ipv4(info.host.data())) {
            return url;
        }
    }
    return urls[0];
}

void OnvifSearcher::onGotDevice(const std::string &uuid, std::map<string, string> &device_info,
                                const std::string &onvif_url) {
    auto it = _cb_map.find(uuid);
    if (it == _cb_map.end()) {
        // 找不到对应的搜索请求：已超时被清理，或者是其它客户端的 Probe 引起的回复
        WarnL << uuid << " " << onvif_url << " " << device_info["location"] << " " << device_info["name"] << " "
              << device_info["hardware"];
        return;
    }
    auto url = getIpv4Url(onvif_url);
    if (url.empty()) {
        // 没有 XAddrs 的回复无法后续访问，丢弃
        return;
    }
    auto flag = it->second(device_info, url);
    if (!flag) {
        // 回调返回 false 或已超时：移除本次搜索
        _cb_map.erase(it);
    }
}
