/*
 * Copyright (c) 2016-present The ZLMediaKit project authors. All Rights Reserved.
 *
 * This file is part of ZLMediaKit(https://github.com/ZLMediaKit/ZLMediaKit).
 *
 * Use of this source code is governed by MIT-like license that can be found in the
 * LICENSE file in the root of the source tree. All contributing project authors
 * may be found in the AUTHORS file in the root of the source tree.
 */

#ifndef ZLMEDIAKIT_WEBRTCECHOTEST_H
#define ZLMEDIAKIT_WEBRTCECHOTEST_H

/**
 * @file WebRtcEchoTest.h
 * @brief WebRTC 回环测试(echo)：把浏览器发来的 RTP/RTCP 原样发回，用于验证 ICE/DTLS/SRTP 链路。
 * @note 对应 WebRtcPluginManager 的 "echo" 插件，仅在 debug 编译时注册。
 */

#include "WebRtcTransport.h"

namespace mediakit {

/**
 * @brief 回环测试 transport：解密后的 RTP/RTCP 不经过 track 解析，直接重新加密发回给同一个对端。
 *
 * - 生命周期：由 create() 创建，删除器先调 onDestory() 再 delete；由 WebRtcTransportManager 按 identifier 管理，
 *   超时或对端断开后释放。
 * - 线程模型：所有回调都在构造时传入的 poller 线程执行。
 * - 与基类关系：重写 onRtp/onRtcp，绕过了 WebRtcTransportImp 的 RTP 解析、NACK、TWCC 等处理；
 *   发送时 ctx 传 nullptr，所以把基类依赖 ctx 改写 pt/ssrc 的 onBeforeEncryptRtp/Rtcp 重写为空实现。
 */
class WebRtcEchoTest : public WebRtcTransportImp {
public:
    /// 智能指针类型
    using Ptr = std::shared_ptr<WebRtcEchoTest>;

    /**
     * @brief 创建回环测试对象并调用 onCreate() 完成初始化
     * @param poller 本对象绑定的事件循环线程
     * @return 新建对象(带自定义删除器，析构前回调 onDestory)
     */
    static Ptr create(const toolkit::EventPoller::Ptr &poller);

protected:
    ///////WebRtcTransportImp override///////
    /**
     * @brief 生成本端 SDP 能力：音视频都设为 sendrecv，并为音视频启用 sdes:mid 扩展
     * @param configure 待填充的 RTC 能力配置
     */
    void onRtcConfigure(RtcConfigure &configure) const override;

    /**
     * @brief SDP 检查回调：对 answer 中带 msid 的 ssrc 统一改写为 "zlmediakit-mslabel zlmediakit-label-<mid>"
     * @param type SDP 类型(offer/answer)
     * @param sdp 解析后的 SDP，可就地修改
     * @note 不调用基类 onCheckSdp，基类中的检查逻辑不会执行。
     */
    void onCheckSdp(SdpType type, RtcSession &sdp) override;

    /**
     * @brief 收到解密后的 RTP：刷新超时计时器后原样发回(立即 flush)
     * @param buf RTP 包数据
     * @param len 数据长度(字节)
     * @param stamp_ms 收包时间戳(毫秒)，本实现未使用
     */
    void onRtp(const char *buf, size_t len, uint64_t stamp_ms) override;

    /**
     * @brief 收到解密后的 RTCP：原样发回(立即 flush)
     * @param buf RTCP 包数据
     * @param len 数据长度(字节)
     */
    void onRtcp(const char *buf, size_t len) override;

    /**
     * @brief RTP 加密前回调，空实现：回送包保持原 pt/ssrc 不变
     * @param buf RTP 包数据
     * @param len 数据长度(字节)，可被修改
     * @param ctx 发送上下文，本类发送时恒为 nullptr
     */
    void onBeforeEncryptRtp(const char *buf, int &len, void *ctx) override {};

    /**
     * @brief RTCP 加密前回调，空实现：回送包不做改写
     * @param buf RTCP 包数据
     * @param len 数据长度(字节)，可被修改
     * @param ctx 发送上下文，本类发送时恒为 nullptr
     */
    void onBeforeEncryptRtcp(const char *buf, int &len, void *ctx) override {};

private:
    /**
     * @brief 构造函数，私有，只能通过 create() 创建
     * @param poller 本对象绑定的事件循环线程
     */
    WebRtcEchoTest(const toolkit::EventPoller::Ptr &poller);
};

}// namespace mediakit
#endif //ZLMEDIAKIT_WEBRTCECHOTEST_H
