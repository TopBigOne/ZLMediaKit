/*
 * Copyright (c) 2016-present The ZLMediaKit project authors. All Rights Reserved.
 *
 * This file is part of ZLMediaKit(https://github.com/ZLMediaKit/ZLMediaKit).
 *
 * Use of this source code is governed by MIT-like license that can be found in the
 * LICENSE file in the root of the source tree. All contributing project authors
 * may be found in the AUTHORS file in the root of the source tree.
 */

#ifndef ZLMEDIAKIT_ONVIF_H
#define ZLMEDIAKIT_ONVIF_H

#include <set>
#include <vector>
#include <map>
#include <unordered_map>
#include "Network/Socket.h"
#include "Network/Buffer.h"

/**
 * ONVIF 设备搜索器（WS-Discovery 客户端）
 *
 * 原理：
 *   ONVIF 设备发现基于 WS-Discovery 协议，走 UDP 3702 端口：
 *   1. 客户端向组播地址 239.255.255.250:3702 发送 Probe 报文（SOAP XML），
 *      报文头里带一个随机生成的 MessageID（uuid）。
 *      若调用方指定了网段前缀（如 "192.168.1"），还会向该网段 .1~.254 逐个单播 Probe，
 *      用于组播被交换机/路由器屏蔽的场景。
 *   2. 设备收到后，单播回复 ProbeMatches 报文到 Probe 的源地址:源端口，
 *      报文头 RelatesTo 字段等于请求的 MessageID，Body 里带：
 *        - XAddrs：设备 device_service 服务地址（可能有多个，空白分隔，含 IPv4/IPv6）
 *        - Scopes：设备描述信息（名称、位置、硬件型号等，空白分隔的 URI 列表）
 *   3. 本类根据 RelatesTo 找到对应那次搜索请求的回调，把设备信息抛给调用方。
 *
 * 线程模型：
 *   所有 socket、定时器、_cb_map 的访问都在同一个 _poller 线程里完成，
 *   对外接口 sendSearchBroadcast 会先切到 _poller 线程再执行，因此内部无需加锁。
 *
 * 用法见 server/WebApi.cpp 的 /index/api/searchOnvifDevice 接口。
 */
class OnvifSearcher : public std::enable_shared_from_this<OnvifSearcher> {
public:
    /**
     * 搜到设备时的回调
     * @param device_info 设备信息，key 可能为 name / location / hardware
     * @param onvif_url 设备 device_service 地址（优先 IPv4），后续可传给 SoapUtil::asyncGetStreamUri
     * @return 返回 false 代表不再监听本次搜索的后续事件（回调对象会被立即释放）
     */
    using onDevice = std::function<bool(const std::map<std::string, std::string> &device_info, const std::string &onvif_url)>;
    OnvifSearcher();

    static OnvifSearcher &Instance();

    /**
     * 发起一次设备搜索（线程安全，可在任意线程调用）
     * @param subnet_prefix 可选的网段前缀，形如 "192.168.1"；非空时额外向 .1~.254 逐个单播 Probe
     * @param cb 搜到设备的回调；同一次搜索里同一个设备地址只会回调一次
     * @param timeout_ms 本次搜索的超时时间，超时后回调对象被释放（调用方可借助回调析构感知搜索结束）
     */
    void sendSearchBroadcast(std::string subnet_prefix, onDevice cb = nullptr, uint64_t timeout_ms = 10 * 1000);

private:
    // 收到 UDP 回复（ProbeMatches）时触发，负责解析 xml
    void onDeviceResponse(const toolkit::Buffer::Ptr &buf, struct sockaddr *addr, int addr_len);
    // 解析出设备信息后，按 uuid 找到对应搜索请求的回调并触发
    void onGotDevice(const std::string &uuid, std::map<std::string, std::string> &device_info, const std::string &onvif_url);
    // sendSearchBroadcast 在 _poller 线程中的真正实现
    void sendSearchBroadcast_l(const std::string &subnet_prefix, onDevice cb, uint64_t timeout_ms);

private:
    // 一次搜索请求对应的回调上下文
    struct onDeviceCB{
        onDevice cb;
        // 从搜索开始计时，用于判断是否超时
        toolkit::Ticker ticker;
        uint64_t timeout_ms;
        // 已经回调过的设备地址，用于去重：
        // 同一台设备可能同时回复组播 Probe 和单播 Probe，或从多个网卡收到回复
        std::set<std::string> reported;

        bool expired() const;
        bool operator()(std::map<std::string, std::string> &device_info, const std::string &onvif_url);
    };

private:
    toolkit::EventPoller::Ptr _poller;
    // 每秒扫描一次 _cb_map，清理超时的搜索请求
    toolkit::Timer::Ptr _timer;
    // 每个本机 IPv4 网卡一个 UDP socket，懒创建，之后复用
    std::vector<toolkit::Socket::Ptr> _sock_list;
    // 每个 socket 绑定的本机 ip，与 _sock_list 一一对应
    std::vector<std::string> _sock_ip_list;
    // Probe MessageID(uuid) -> 回调上下文
    std::unordered_map<std::string/*uuid*/, onDeviceCB> _cb_map;
};

#endif //ZLMEDIAKIT_ONVIF_H
