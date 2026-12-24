/*
 * Copyright (c) 2016-present The ZLMediaKit project authors. All Rights Reserved.
 *
 * This file is part of ZLMediaKit(https://github.com/ZLMediaKit/ZLMediaKit).
 *
 * Use of this source code is governed by MIT-like license that can be found in the
 * LICENSE file in the root of the source tree. All contributing project authors
 * may be found in the AUTHORS file in the root of the source tree.
 */

#ifndef ZLMEDIAKIT_WEBRTCPLAYER_H
#define ZLMEDIAKIT_WEBRTCPLAYER_H

/**
 * @file WebRtcPlayer.h
 * @brief WebRTC 播放（拉流）会话：zl 作为 RTP 发送端，把已有的媒体流转发给 WebRTC 对端。
 *
 * - WebRtcPlayer：WebRtcTransportImp 的子类。浏览器通过 WHEP（/index/api/whep）或 /index/api/webrtc?type=play
 *   拉流时，由 WebRtcTransport.cpp 中注册的 "play" 插件（play_plugin<WebRtcPlayer>）在鉴权并找到 RTSP 源后创建；
 *   WebRtcProxyPusher 也以 Role::CLIENT 创建它，用于 zl 主动把本地流推送到其它 WebRTC 服务器。
 *   数据来源统一是 RtspMediaSource 的 RTP 环形缓冲（其它协议推入的流在开启 RTSP 协议转换时也会生成 RTSP 源），
 *   RTP 经 WebRtcTransportImp::onSendRtp() 改写 pt/ssrc/扩展 id、加 SRTP 后发出。
 * - H264BFrameFilter：可选的 H.264 B 帧过滤器（配置项 rtc.bfilter），用于不支持 B 帧解码的 WebRTC 播放端。
 *
 * 配合文件：WebRtcTransport.h/.cpp（传输层基类与插件注册）、Rtsp/RtspMediaSource.h（数据源）、
 * WebRtcProxyPusher.cpp（CLIENT 角色的使用方）。
 */

#include "WebRtcTransport.h"
#include "Rtsp/RtspMediaSource.h"

namespace mediakit {
/**
 * @note 补充说明：
 * - 工作在单个 RTP 包粒度：通过 NAL 头（单 NAL / STAP-A / FU-A 起始分片）解析 slice header 中的 slice_type，
 *   判定为 B slice 的包直接丢弃，FU-A 的非起始分片不做判断（原样放行）；
 * - 除丢包外，还会丢弃 RTP 时间戳回退的包，并在 seq 出现跳跃时原地改写 RTP 头中的 seq；
 * - 由 WebRtcPlayer 持有（_bfilter），只在 WebRtcPlayer 所属 poller 线程的 RTP 读回调中使用，不加锁。
 */
/**
 * @brief H.264 B 帧过滤器
 * 用于从 H.264 RTP 流中移除 B 帧
 */
class H264BFrameFilter {
public:
    /// 补充：slice_type 取值 5~9 与 0~4 含义相同，额外表示同一图像的所有 slice 类型一致
    /**
     * ISO_IEC_14496-10-AVC-2012
     * Table 7-6 – Name association to slice_type
     */
    enum H264SliceType {
        H264SliceTypeP = 0,   ///< P slice
        H264SliceTypeB = 1,   ///< B slice（需要过滤）
        H264SliceTypeI = 2,   ///< I slice
        H264SliceTypeSP = 3,  ///< SP slice（切换用 P slice）
        H264SliceTypeSI = 4,  ///< SI slice（切换用 I slice）
        H264SliceTypeP1 = 5,  ///< P slice（整帧均为 P）
        H264SliceTypeB1 = 6,  ///< B slice（整帧均为 B，需要过滤）
        H264SliceTypeI1 = 7,  ///< I slice（整帧均为 I）
        H264SliceTypeSP1 = 8, ///< SP slice（整帧均为 SP）
        H264SliceTypeSI1 = 9, ///< SI slice（整帧均为 SI）
    };

    /// H.264 NAL 头低 5bit 的 nal_unit_type 中与 slice 相关的取值（只有 1~4 可能是 B slice）
    enum H264NALUType {
        NAL_NIDR = 1,        ///< 非 IDR 图像的编码 slice
        NAL_PARTITION_A = 2, ///< 数据分割 A（含 slice header）
        NAL_PARTITION_B = 3, ///< 数据分割 B
        NAL_PARTITION_C = 4, ///< 数据分割 C
        NAL_IDR = 5,         ///< IDR 图像的编码 slice（不可能是 B slice）
    };

    /// 构造：初始化为「尚未收到第一个包」状态
    H264BFrameFilter();

    ~H264BFrameFilter() = default;

    /**
     * @note 返回非空时可能已原地修改了 packet 的 RTP seq（seq 跳跃超过 4 时）；
     *       RTP 时间戳小于上一个放行包的时间戳时同样返回 nullptr。
     */
    /**
     * @brief 处理单个 RTP 包，移除 B 帧
     * @param packet 输入的 RTP 包
     * @return 如果不是 B 帧则返回原包，否则返回 nullptr
     */
    RtpPacket::Ptr processPacket(const RtpPacket::Ptr &packet);

private:
    /**
     * @brief 判断 RTP 包是否包含 H.264 的 B 帧
     * @param packet RTP 包
     * @return 如果是 B 帧返回 true，否则返回 false
     */
    bool isH264BFrame(const RtpPacket::Ptr &packet) const;

    /**
     * @brief 根据 NAL 类型和数据判断是否是 B 帧
     * @param nal_type NAL 单元类型
     * @param data NAL 单元数据（不含 NAL 头）
     * @param size 数据大小
     * @return 如果是 B 帧返回 true，否则返回 false
     */
    bool isBFrameByNalType(uint8_t nal_type, const uint8_t *data, size_t size) const;

    /**
     * @note 补充：第三个参数实际名为 bitPos（下方原有注释写作 bits_offset），是输入输出参数，
     *       表示从 data 起始处计数的比特位置（MSB 优先），解码后前移到下一个语法元素；
     *       bitPos 已越过 size * 8 时返回 -1；数据中途耗尽时返回按已读比特计算的值（不报错）。
     *       只解码无符号 ue(v)，未处理 emulation prevention 字节（0x000003）。
     */
    /**
     * @brief 解析指数哥伦布编码
     * @param data 数据缓冲区
     * @param size 缓冲区大小
     * @param bits_offset 位偏移量
     * @return 解析出的数值
     */
    int decodeExpGolomb(const uint8_t *data, size_t size, size_t &bitPos) const;

    /**
     * @note 补充：实现中第二个参数为比特位置 pos（从 data 起始处计数，MSB 优先），并非缓冲区大小（下方原有注释有误），
     *       函数内部不做越界检查，调用方需保证 pos < 缓冲区字节数 * 8。
     */
    /**
     * @brief 从比特流中读取位
     * @param data 数据缓冲区
     * @param size 缓冲区大小
     * @return 读取的位值（0 或 1）
     */
    int getBit(const uint8_t *data, size_t size) const;

    /**
     * @note 补充：data 应指向 NAL 头之后的 slice header 起始处；依次解码 first_mb_in_slice、slice_type 两个 ue(v)，
     *       slice_type 不在 0~9 时返回 (uint8_t)-1 即 255。
     */
    /**
     * @brief 提取切片类型值
     * @param data 数据缓冲区
     * @param size 缓冲区大小
     * @return 切片类型值
     */
    uint8_t extractSliceType(const uint8_t *data, size_t size) const;

    /**
     * @brief 处理FU-A分片
     * @param payload 数据缓冲区
     * @param payload_size 缓冲区大小
     * @return 如果是 B 帧返回 true，否则返回 false
     */
    bool handleFua(const uint8_t *payload, size_t payload_size) const;

    /**
   * @brief 处理 STAP-A 组合包
   * @param payload 数据缓冲区
   * @param payload_size 缓冲区大小
   * @return 如果是 B 帧返回 true，否则返回 false
   */
    bool handleStapA(const uint8_t *payload, size_t payload_size) const;


private:
    /// 补充：只在首包时初始化，以及 seq 跳跃超过 4 时自增 1，其余情况下不随放行的包更新
    uint16_t _last_seq; // 维护输出流的序列号
    /// 补充：每个放行包都会更新为其 RTP 时间戳（RTP 时钟单位）
    uint32_t _last_stamp; // 维护输出流的时间戳
    bool _first_packet; // 是否是第一个包的标记
};

/**
 * @brief WebRTC 播放会话：把一个 RtspMediaSource 的 RTP 流以 sendonly 方向发送给 WebRTC 对端。
 *
 * 生命周期：
 * - 只能通过 create() 创建（构造函数私有），返回的 shared_ptr 带自定义删除器，销毁前先调用 onDestory()；
 * - 创建者：WebRtcTransport.cpp 中的 play_plugin（Role::PEER，WHEP / webrtc 播放接口），
 *   以及 WebRtcProxyPusher（Role::CLIENT，主动推流到外部 WebRTC 服务器）；
 * - ICE + DTLS 建连完成后 onStartWebRTC() 挂载 RTSP 源的 RingBuffer 读者开始转发；
 *   源被注销（ring detach）或连接关闭时通过 onShutdown() 结束。
 *
 * 线程模型：所有回调（RTP 读回调、detach / message 回调）都在本 transport 的 poller 线程执行，成员不加锁。
 * 持有关系：对源只持有 weak_ptr（_play_src），不会延长源的生命周期；_reader 持有 RingBuffer 的读者。
 */
class WebRtcPlayer : public WebRtcTransportImp {
public:
    using Ptr = std::shared_ptr<WebRtcPlayer>;
    /**
     * @brief 创建播放会话（工厂函数）。
     * @param poller 该会话绑定的事件循环线程，后续所有回调都在此线程执行
     * @param src 要播放的 RTSP 媒体源，不能为空（构造函数中 CHECK）
     * @param info 播放 url 解析出的媒体信息（schema 通常为 "rtc"），用于日志和流量统计事件
     * @param role 角色：PEER 表示作为被动应答方（浏览器拉流），CLIENT 表示 zl 主动发起（代理推流）
     * @param signaling_protocols 信令协议：WHEP_WHIP 或 WEBSOCKET（P2P）
     * @return 已调用 onCreate() 的会话对象
     */
    static Ptr create(const toolkit::EventPoller::Ptr &poller, const RtspMediaSource::Ptr &src, const MediaInfo &info,
                      WebRtcTransport::Role role, WebRtcTransport::SignalingProtocols signaling_protocols);
    /**
     * @brief 获取播放的媒体信息。
     * @return 创建时传入的 MediaInfo 拷贝
     */
    MediaInfo getMediaInfo() { return _media_info; }

protected:
    ///////WebRtcTransportImp override///////
    /**
     * @brief DTLS 握手完成、可以收发媒体时回调：挂载 RTSP 源的 RingBuffer 读者并开始转发 RTP。
     * @note 源已释放时直接以 Err_shutdown 关闭会话；还会用源 SDP 设置 origin rtp ext 映射（setOriginRtpSdp），
     *       以便发送前把源 RTP 中的头扩展 id 改写为与对端协商的 id。只有协商结果允许发送（canSendRtp）时才挂载读者。
     */
    void onStartWebRTC() override;
    /**
     * @brief 会话销毁前回调：播放时长 / 流量统计日志，流量超过 general.flowThreshold（KB）时广播 kBroadcastFlowReport。
     * @note 只有曾经成功挂载读者（_reader 非空）且存在 Session 时才统计。
     */
    void onDestory() override;
    /**
     * @brief 生成本地 SDP 能力配置：在基类配置基础上把音视频方向设为 sendonly，再按 RTSP 源的 SDP 调整
     *        （源中存在的轨把首选编码限定为源的编码，源中没有的轨改为 inactive）。
     * @param configure 输出：RTC 能力配置
     * @note 源已释放时不做任何配置（保持传入状态）。
     */
    void onRtcConfigure(RtcConfigure &configure) const override;

private:
    /**
     * @brief 构造（私有，只能经由 create() 调用）。
     * @param poller 事件循环线程
     * @param src 播放的 RTSP 源，为空时 CHECK 抛异常
     * @param info 媒体信息
     * @note 读取配置 rtsp.directProxy 决定是否先补发配置帧，读取 rtc.bfilter 决定是否启用 B 帧过滤。
     */
    WebRtcPlayer(const toolkit::EventPoller::Ptr &poller, const RtspMediaSource::Ptr &src, const MediaInfo &info);

    /**
     * @brief 在转发第一个视频 RTP 前，从源 SDP 中取出视频配置帧（如 H.264 的 SPS/PPS）打包成 RTP 先发出。
     * @param packet 即将转发的第一个视频 RTP 包，用于复制 SSRC、pt、采样率、时间戳，并以其 seq 倒推配置帧的 seq
     * @note 同时根据源视频编码设置 _is_h264（B 帧过滤只对 H.264 生效）。
     */
    void sendConfigFrames(const RtpPacket::Ptr &packet);

private:
    // 媒体相关元数据  [AUTO-TRANSLATED:f4cf8045]
    // Media related metadata
    MediaInfo _media_info;
    /// 补充：弱引用，不延长源的生命周期；使用前需 lock()，失败表示源已注销
    // 播放的rtsp源  [AUTO-TRANSLATED:9963eed1]
    // Playing rtsp source
    std::weak_ptr<RtspMediaSource> _play_src;

    /// 补充：初值取配置 rtsp.directProxy；收到第一个视频 RTP 并补发配置帧后置为 false
    // rtp 直接转发情况下通常会缺少 sps/pps, 在转发 rtp 前, 先发送一次相关帧信息, 部分情况下是可以播放的  [AUTO-TRANSLATED:65fdf16a]
    // In the case of direct RTP forwarding, sps/pps is usually missing. Before forwarding RTP, send the relevant frame information once. In some cases, it can be played.
    bool _send_config_frames_once { false };

    /// 补充：在 onStartWebRTC() 中挂载（带 GOP 缓存），对象销毁时随之释放并自动从 RingBuffer 解除
    // 播放rtsp源的reader对象  [AUTO-TRANSLATED:7b305055]
    // Reader object for playing rtsp source
    RtspMediaSource::RingType::RingReader::Ptr _reader;

    /// 源视频是否为 H.264；只在 sendConfigFrames() 中设置，决定 B 帧过滤是否生效
    bool _is_h264 { false };
    /// 是否启用 B 帧过滤，取自配置 rtc.bfilter（默认 0 关闭）
    bool _bfliter_flag { false };
    /// B 帧过滤器实例，构造时总是创建，仅在 _bfliter_flag && _is_h264 时用于视频包
    std::shared_ptr<H264BFrameFilter> _bfilter;
};

}// namespace mediakit
#endif // ZLMEDIAKIT_WEBRTCPLAYER_H
