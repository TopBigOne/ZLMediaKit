/*
 * Copyright (c) 2016-present The ZLMediaKit project authors. All Rights Reserved.
 *
 * This file is part of ZLMediaKit(https://github.com/ZLMediaKit/ZLMediaKit).
 *
 * Use of this source code is governed by MIT-like license that can be found in the
 * LICENSE file in the root of the source tree. All contributing project authors
 * may be found in the AUTHORS file in the root of the source tree.
 */

#ifndef ZLMEDIAKIT_SOAPUTIL_H
#define ZLMEDIAKIT_SOAPUTIL_H

#include <map>
#include <tuple>
#include <vector>
#include <memory>
#include <cstdio>
#include <functional>
#include <initializer_list>
#include "Common/Parser.h"
#include "Network/Socket.h"
#include "pugixml.hpp"

// pugixml 序列化输出适配器：把 xml 节点打印到 std::string
struct xml_string_writer : pugi::xml_writer {
    std::string result;
    virtual void write(const void *data, size_t size) {
        result.append(static_cast<const char *>(data), size);
    }
};

/**
 * 用 printf 风格格式化出 std::string（用于往 SOAP xml 模板里填参数）
 * 先用 snprintf(nullptr, 0, ...) 计算出精确长度再格式化，
 * 避免参数较长（长 profile token、长用户名等）时结果被截断
 */
template<size_t sz, typename ...ARGS>
std::string print_to_string(const char (&str_fmt)[sz], const ARGS &...args) {
    // 参数要被 snprintf 使用两次，所以按 const 引用传递，不做完美转发
    auto size = snprintf(nullptr, 0, str_fmt, args...);
    if (size <= 0) {
        return "";
    }
    std::string ret;
    // 多留 1 字节给 snprintf 写入结尾的 '\0'，之后再裁掉
    ret.resize(size + 1);
    snprintf(&ret[0], ret.size(), str_fmt, args...);
    ret.resize(size);
    return ret;
}

class SoapObject;

/**
 * 一次 ONVIF SOAP 请求的错误描述，按优先级分三类：
 *   1. 网络错误（连接失败、超时等）
 *   2. http 状态码非 200（例如 401 鉴权失败、400/500 SOAP Fault）
 *   3. 其它错误（xml 解析失败、SOAP Fault、业务数据缺失等）
 * operator bool() 为 true 表示出错
 */
class SoapErr {
public:
    SoapErr(std::string url,
            std::string action,
            toolkit::SockException ex,
            const mediakit::Parser &parser,
            std::string err = "");

    // 转为可读的错误描述，无错误时为空串
    operator std::string() const;
    // 是否有错误
    operator bool() const;
    bool empty() const;
    // http 状态码；网络错误时为 0，未收到 http 回复的自定义错误为 200
    int httpCode() const;

private:
    std::string _url;
    std::string _action;
    toolkit::SockException _net_err;
    int _http_code = 200;
    std::string _http_msg;
    std::string _other_err;
};

std::ostream& operator<<(std::ostream& sout, const SoapErr &err);

/**
 * ONVIF SOAP 工具类（纯静态）
 *
 * 获取播放地址的完整流程（asyncGetStreamUri）：
 *   GetDeviceInformation  探测设备是否可访问、是否需要鉴权
 *        ↓
 *   GetServices           拿到 media(ver10) / media2(ver20) 服务的 XAddr，优先 media2
 *        ↓
 *   GetProfiles           拿到所有码流配置，按分辨率从高到低排序
 *        ↓
 *   GetStreamUri          用分辨率最高的 profile 获取 rtsp 地址，并把用户名密码拼到 url 里
 *
 * 鉴权方式：WS-Security UsernameToken（PasswordDigest）
 *   Digest = Base64(SHA1(nonce + created + password))，放在 SOAP Header 里
 */
class SoapUtil {
public:
    // 生成 WS-Discovery Probe 报文，uuid 为空时自动生成
    static std::string createDiscoveryString(const std::string &uuid = "");
    // 生成 "uuid:XXXXXXXX-XXXX-XXXX-XXXX-XXXXXXXXXXXX" 格式的随机 uuid
    static std::string createUuidString();
    // 把 body 包装成完整的 SOAP 1.2 Envelope；提供用户名时在 Header 中加入 WS-Security 鉴权信息
    static std::string createSoapRequest(const std::string &body, const std::string &user_name = "", const std::string &passwd = "");

    /**
     * SOAP 请求回调
     * @param node 成功时为响应的 Envelope/Body 节点，失败时为空对象
     * @param err 错误信息
     */
    using SoapRequestCB = std::function<void(const SoapObject &node, const SoapErr &err)>;

    /**
     * 发送 SOAP 请求（http POST）
     * @param url 服务地址
     * @param action SOAPAction
     * @param body 完整的 SOAP Envelope（通常由 createSoapRequest 生成）
     * @param func 回调，在 http 客户端所在 poller 线程触发
     * @param timeout_sec 超时时间（秒）
     */
    static void sendSoapRequest(const std::string &url, const std::string &action, const std::string &body,
                                const SoapRequestCB &func = nullptr, float timeout_sec = 10);


    using onGetProfilesResponseTuple = std::tuple<std::string/*profile_token*/, std::string /*codec*/, int /*width*/, int /*height*/>;
    using onGetProfilesResponse = std::function<void(const SoapErr &err,
                                                     const std::vector<onGetProfilesResponseTuple> &profile)>;

    /**
     * 获取profile
     * @param is_media2 是否为media2访问方式
     * @param media_url media服务访问地址
     * @param user_name 用户名
     * @param pwd 密码
     * @param cb 回调, 高分辨率的profile在前；tuple 第一个元素是 profile token（没有 token 属性时退化为 Name）
     */
    static void sendGetProfiles(bool is_media2, const std::string &media_url, const std::string &user_name,
                                const std::string &pwd, const onGetProfilesResponse &cb);

    /**
     * 获取设备信息
     * @param device_service device_service服务访问地址
     * @param user_name 用户名
     * @param pwd 密码
     * @param cb 回调
     */
    static void sendGetDeviceInformation(const std::string &device_service, const std::string &user_name,
                                         const std::string &pwd, SoapRequestCB cb);


    using onGetServicesResponseMap = std::map<std::string/*ns*/, std::string/*xaddr*/, mediakit::StrCaseCompare>;
    using onGetServicesResponse = std::function<void(const SoapErr &err, onGetServicesResponseMap &val)>;

    /**
     * 获取服务url地址
     * @param device_service device_service服务访问地址
     * @param ns_filter 刷选的服务的命名空间
     * @param user_name 用户名
     * @param pwd 密码
     * @param cb 回调
     */
    static void sendGetServices(const std::string &device_service, const std::initializer_list<std::string> &ns_filter,
                                const std::string &user_name, const std::string &pwd, const onGetServicesResponse &cb);


    using onGetStreamUriResponse = std::function<void(const SoapErr &err, const std::string &uri)>;

    /**
     * 获取rtsp播放url
     * @param is_media2 是否为media2方式
     * @param media_url media或media2服务访问地址
     * @param profile sendGetProfiles接口获取的分辨率方案
     * @param user_name 用户名
     * @param pwd 密码
     * @param cb 回调
     */
    static void sendGetStreamUri(bool is_media2, const std::string &media_url, const std::string &profile,
                                 const std::string &user_name, const std::string &pwd,
                                 const onGetStreamUriResponse &cb);

    // 用新的用户名密码重新走一遍完整流程（retry_count 会 +1）
    using GetStreamUriRetryInvoker = std::function<void(const std::string &user_name, const std::string &pwd)>;
    /**
     * asyncGetStreamUri 的结果回调
     * @param err 错误信息
     * @param invoker 重试器，典型用法：首次无鉴权失败后，调用方用它带上用户名密码重试
     * @param retry_count 已重试次数，首次为 0
     * @param url 成功时为带鉴权信息的 rtsp 播放地址
     */
    using AsyncGetStreamUriCB = std::function<void(const SoapErr &err, const GetStreamUriRetryInvoker &invoker,
                                                   int retry_count, const std::string &url)>;

    /**
     * 异步获取播放url（首次不带鉴权信息）
     * @param onvif_url 设备搜索时返回的url
     * @param cb 回调
     */
    static void asyncGetStreamUri(const std::string &onvif_url, const AsyncGetStreamUriCB &cb);

private:
    SoapUtil() = delete;
    ~SoapUtil() = delete;
};

/**
 * pugixml 节点的轻量封装，方便按路径查找 SOAP 响应里的节点
 *
 * - 查找时忽略命名空间前缀且不区分大小写：root["Envelope/Body"] 能匹配 <s:Envelope><SOAP-ENV:Body>
 * - 生命周期：pugi::xml_node 只是指向 xml_document 内部内存的句柄，document 析构后节点即失效。
 *   因此子 SoapObject 的 shared_ptr 删除器里会捕获根 document 的 shared_ptr，
 *   只要任意子节点对象还活着，整棵 xml 树就不会被释放
 */
class SoapObject {
public:
    using Ptr = std::shared_ptr<SoapObject>;

    // 用 node 构造，并让新对象持有 ref 的 xml 树引用（node 必须属于 ref 所在的 xml 树）
    SoapObject(const pugi::xml_node &node, const SoapObject &ref);
    // 空对象
    SoapObject();
    // 是否为非空节点
    operator bool () const;
    // 解析 xml 文本，失败抛 std::invalid_argument
    void load(const char *data, size_t len);
    // 按 "a/b/c" 路径逐级查找子节点（每级取第一个匹配），找不到返回空对象
    SoapObject operator[](const std::string &path) const;

    template<size_t sz>
    SoapObject operator[](const char (&path)[sz]) const{
        return (*this)[std::string(path, sz - 1)];
    }

    // 取第 index 个子节点，越界返回空对象
    SoapObject operator[](size_t index) const;
    // 序列化成 xml 字符串
    std::string as_string() const;
    // 取原始 pugixml 节点（用于读 text/attribute 或遍历子节点）
    pugi::xml_node as_xml() const;

private:
    SoapObject(std::shared_ptr<pugi::xml_node> node);

private:
    // 当前节点；若为根，则实际类型是 pugi::xml_document
    std::shared_ptr<pugi::xml_node> _root;
};



#endif //ZLMEDIAKIT_SOAPUTIL_H
