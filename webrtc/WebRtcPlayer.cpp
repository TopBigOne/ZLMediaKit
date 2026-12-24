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
 * @file WebRtcPlayer.cpp
 * @brief WebRtcPlayer（WebRTC 播放会话）与 H264BFrameFilter（H.264 B 帧过滤）的实现，接口说明见 WebRtcPlayer.h。
 */

#include "WebRtcPlayer.h"
#include <stdexcept>

#include "Common/config.h"
#include "Extension/Factory.h"
#include "Util/base64.h"

using namespace std;
using namespace toolkit;

namespace mediakit {

namespace Rtc {
#define RTC_FIELD "rtc."
/// 配置键 "rtc.bfilter"：WebRTC 播放时是否过滤 H.264 B 帧，0 关闭（默认）/ 非 0 开启
const string kBfilter = RTC_FIELD "bfilter";
/// 静态初始化时注册 rtc.bfilter 的默认值 0
static onceToken token([]() { mINI::Instance()[kBfilter] = 0; });
} // namespace Rtc

H264BFrameFilter::H264BFrameFilter()
    : _last_seq(0)
    , _last_stamp(0)
    , _first_packet(true) {}

RtpPacket::Ptr H264BFrameFilter::processPacket(const RtpPacket::Ptr &packet) {
    if (!packet) {
        return nullptr;
    }

    // 1. 含 B slice 的包直接丢弃
    if (isH264BFrame(packet)) {
        return nullptr;
    }

    auto cur_stamp = packet->getStamp();
    auto cur_seq = packet->getSeq();

    // 2. 第一个放行的包作为 seq / 时间戳的基准
    if (_first_packet) {
        _first_packet = false;
        _last_seq = cur_seq;
        _last_stamp = cur_stamp;
    }

    // 3. 丢弃时间戳回退的包；注意这里是 32bit 无符号直接比较，未考虑 RTP 时间戳回绕
    // 处理时间戳连续性问题
    if (cur_stamp < _last_stamp) {
        return nullptr;
    }
    _last_stamp = cur_stamp;

    // 4. seq 比基准大 4 以上（B 帧被丢弃造成空洞）时，把基准 +1 并原地改写本包的 seq。
    //    注意：改写的是 RingBuffer 中共享的 RtpPacket，其它读者也会看到修改；未考虑 seq 回绕
    // 处理 seq 连续性问题
    if (cur_seq > _last_seq + 4) {
        RtpHeader *header = packet->getHeader();
        _last_seq = (_last_seq + 1) & 0xFFFF;
        header->seq = htons(_last_seq);
    }

    return packet;
}

bool H264BFrameFilter::isH264BFrame(const RtpPacket::Ptr &packet) const {
    // 1. 取 RTP 负载（RFC 6184 H.264 payload），空负载视为非 B 帧
    uint8_t *payload = packet->getPayload();
    size_t payload_size = packet->getPayloadSize();

    if (payload_size < 1) {
        return false;
    }

    // 2. 按负载首字节的 NAL type 分派：24 STAP-A 聚合包、28 FU-A 分片包、1~23 单 NAL 包；
    //    其它类型（STAP-B / MTAP / FU-B 等）不支持，按非 B 帧放行
    uint8_t nal_unit_type = payload[0] & 0x1F;
    switch (nal_unit_type) {
        case 24: // STAP-A
            return handleStapA(payload, payload_size);
        case 28: // FU-A
            return handleFua(payload, payload_size);
        default:
            if (nal_unit_type < 24) {
                return isBFrameByNalType(nal_unit_type, payload + 1, payload_size - 1);
            }
            return false;
    }
}

// STAP-A 负载布局（RFC 6184 §5.7.1）：
// | STAP-A NAL HDR (1B) | NALU 1 size (2B) | NALU 1 HDR + data | NALU 2 size (2B) | NALU 2 HDR + data | ...
// 任一子 NALU 为 B slice 即认为整个包是 B 帧；长度字段越界或为 0 时停止解析并按非 B 帧处理
bool H264BFrameFilter::handleStapA(const uint8_t *payload, size_t payload_size) const {
    // 跳过 1 字节的 STAP-A NAL 头，逐个遍历子 NALU
    size_t offset = 1;
    while (offset + 2 <= payload_size) {
        uint16_t nalu_size = (payload[offset] << 8) | payload[offset + 1];
        offset += 2;
        if (offset + nalu_size > payload_size || nalu_size < 1) {
            return false;
        }
        uint8_t original_nal_type = payload[offset] & 0x1F;
        if (original_nal_type < 24) {
            if (isBFrameByNalType(original_nal_type, payload + offset + 1, nalu_size - 1)) {
                return true;
            }
        }
        offset += nalu_size;
    }
    return false;
}

// FU-A 负载布局（RFC 6184 §5.8）：
// | FU indicator (1B) | FU header: S|E|R|Type(5bit) | 分片数据 ... |
// 只有 S=1 的起始分片包含 slice header，可以判断 slice_type；中间 / 结束分片一律按非 B 帧放行，
// 因此一个 B 帧被过滤时只会丢掉其起始分片，其余分片仍会发出
bool H264BFrameFilter::handleFua(const uint8_t *payload, size_t payload_size) const {
    if (payload_size < 2) {
        return false;
    }
    uint8_t fu_header = payload[1];
    uint8_t original_nal_type = fu_header & 0x1F;
    bool start_bit = fu_header & 0x80;
    if (start_bit) {
        return isBFrameByNalType(original_nal_type, payload + 2, payload_size - 2);
    }
    return false;
}

bool H264BFrameFilter::isBFrameByNalType(uint8_t nal_type, const uint8_t *data, size_t size) const {
    if (size < 1) {
        return false;
    }

    // 只有非 IDR slice（1）与数据分割 A/B/C（2~4）可能是 B slice；IDR、SPS、PPS、SEI 等都不是
    // 注：按 H.264 语法，数据分割 B/C 的 RBSP 以 slice_id 开头而非 slice header，这里按 slice header 解析并不准确
    if (nal_type != NAL_NIDR && nal_type != NAL_PARTITION_A && nal_type != NAL_PARTITION_B && nal_type != NAL_PARTITION_C) {
        return false;
    }

    uint8_t slice_type = extractSliceType(data, size);
    return slice_type == H264SliceTypeB || slice_type == H264SliceTypeB1;
}

int H264BFrameFilter::decodeExpGolomb(const uint8_t *data, size_t size, size_t &bitPos) const {
    // ue(v) 解码（H.264 §9.1）：codeNum = 2^leadingZeroBits - 1 + read_bits(leadingZeroBits)
    if (bitPos >= size * 8)
        return -1;

    // 1. 统计前导 0 的个数，同时消耗掉随后的那个 1
    int leadingZeroBits = 0;
    while (bitPos < size * 8 && !getBit(data, bitPos++)) {
        leadingZeroBits++;
    }

    // 2. 读取 leadingZeroBits 个后缀比特并累加；数据不足时少读的比特按 0 处理
    //    注：leadingZeroBits >= 31 时 1 << leadingZeroBits 会溢出（仅在异常数据下出现）
    int result = (1 << leadingZeroBits) - 1;
    for (int i = 0; i < leadingZeroBits; i++) {
        if (bitPos < size * 8) {
            result += getBit(data, bitPos++) << (leadingZeroBits - i - 1);
        }
    }

    return result;
}

int H264BFrameFilter::getBit(const uint8_t *data, size_t pos) const {
    // 按 MSB 优先取第 pos 个比特，不做越界检查
    size_t byteIndex = pos / 8;
    size_t bitOffset = pos % 8;
    uint8_t byte = data[byteIndex];
    return (byte >> (7 - bitOffset)) & 0x01;
}

uint8_t H264BFrameFilter::extractSliceType(const uint8_t *data, size_t size) const {
    // slice header 前两个语法元素：first_mb_in_slice ue(v)、slice_type ue(v)（H.264 §7.3.3）；
    // first_mb_in_slice 只为推进比特位置，值本身未使用
    size_t bitPos = 0;
    int first_mb_in_slice = decodeExpGolomb(data, size, bitPos);
    int slice_type = decodeExpGolomb(data, size, bitPos);

    if (slice_type >= 0 && slice_type <= 9) {
        return static_cast<uint8_t>(slice_type);
    }
    return -1;
}

WebRtcPlayer::Ptr WebRtcPlayer::create(const EventPoller::Ptr &poller,
                                       const RtspMediaSource::Ptr &src,
                                       const MediaInfo &info,
                                       WebRtcTransport::Role role,
                                       WebRtcTransport::SignalingProtocols signaling_protocols) {
    // 自定义删除器：析构前先调用虚函数 onDestory()（析构函数中无法再多态调用），完成统计与资源清理
    WebRtcPlayer::Ptr ret(new WebRtcPlayer(poller, src, info), [](WebRtcPlayer *ptr) {
        ptr->onDestory();
        delete ptr;
    });
    // 角色与信令协议需在 onCreate() 之前设置，onCreate() 会据此初始化 ICE / DTLS 等
    ret->setRole(role);
    ret->setSignalingProtocols(signaling_protocols);
    ret->onCreate();
    return ret;
}

WebRtcPlayer::WebRtcPlayer(const EventPoller::Ptr &poller,
                           const RtspMediaSource::Ptr &src,
                           const MediaInfo &info) : WebRtcTransportImp(poller) {
    _media_info = info;
    _play_src = src;
    CHECK(src);

    // RTSP 直接代理模式下 RTP 原样转发，流中可能缺少 SPS/PPS，需要在首个视频包前补发
    GET_CONFIG(bool, direct_proxy, Rtsp::kDirectProxy);
    _send_config_frames_once = direct_proxy;

    GET_CONFIG(bool, enable, Rtc::kBfilter);
    _bfliter_flag = enable;
    _is_h264 = false;
    _bfilter = std::make_shared<H264BFrameFilter>();
}

void WebRtcPlayer::onStartWebRTC() {
    // 1. 源已注销则直接关闭会话
    auto playSrc = _play_src.lock();
    if (!playSrc) {
        onShutdown(SockException(Err_shutdown, "rtsp media source was shutdown"));
        return;
    }
    // 2. 基类完成发送 / 接收轨道的初始化；再按源 SDP 记录源 RTP 头扩展的 id 映射，供发送前改写扩展 id
    WebRtcTransportImp::onStartWebRTC();
    setOriginRtpSdp(playSrc->getSdp());

    // 3. 协商结果允许发送时才挂载读者（例如没有任何可发送的音视频轨时不挂载）
    if (canSendRtp()) {
        // 3.1 通知源的监听者取消暂停（MediaSource::pause 会转发给其 MediaSourceEvent，如点播 / 拉流代理）
        playSrc->pause(false);
        // 3.2 在本 poller 线程挂载 RingBuffer 读者，use_cache=true：先收到 GOP 缓存以便尽快出画面
        _reader = playSrc->getRing()->attach(getPoller(), true);
        weak_ptr<WebRtcPlayer> weak_self = static_pointer_cast<WebRtcPlayer>(shared_from_this());
        weak_ptr<Session> weak_session = static_pointer_cast<Session>(getSession());
        // 3.3 读者信息回调：RingBuffer 查询读者信息（如统计播放者列表）时返回本会话关联的 Session，
        //     捕获 weak_ptr 避免循环引用，Session 已释放时返回空指针
        _reader->setGetInfoCB([weak_session]() {
            Any ret;
            ret.set(static_pointer_cast<Session>(weak_session.lock()));
            return ret;
        });
        // 3.4 数据回调：每次收到 RingBuffer 中的一组 RTP（pkt 为 RTP 包列表），逐个转发给对端。
        //     最后一个包 flush=true，其余 false，以便底层合并发送；会话已销毁（weak_ptr 失效）时忽略
        _reader->setReadCB([weak_self](const RtspMediaSource::RingDataType &pkt) {
            auto strong_self = weak_self.lock();
            if (!strong_self) {
                return;
            }

            size_t i = 0;
            pkt->for_each([&](const RtpPacket::Ptr &rtp) {
                // a. 首个视频包之前补发一次配置帧（仅 rtsp.directProxy 开启时）
                if (strong_self->_send_config_frames_once && rtp->type == TrackVideo) {
                    strong_self->sendConfigFrames(rtp);
                    strong_self->_send_config_frames_once = false;
                }
                // b. 开启 B 帧过滤且源为 H.264 时，视频包先经过滤器，被过滤的包不发送；其余包直接发送
                //    注：_is_h264 只在 sendConfigFrames() 中设置，rtsp.directProxy 关闭时过滤实际不会生效
                if (strong_self->_bfliter_flag) {
                    if (TrackVideo == rtp->type && strong_self->_is_h264) {
                        auto rtp_filter = strong_self->_bfilter->processPacket(rtp);
                        if (rtp_filter) {
                            strong_self->onSendRtp(rtp_filter, ++i == pkt->size());
                        }
                    } else {
                        strong_self->onSendRtp(rtp, ++i == pkt->size());
                    }
                } else {
                    strong_self->onSendRtp(rtp, ++i == pkt->size());
                }
            });
        });
        // 3.5 读者被移除回调：源注销或 RingBuffer 销毁时触发，关闭本会话
        _reader->setDetachCB([weak_self]() {
            auto strong_self = weak_self.lock();
            if (!strong_self) {
                return;
            }
            strong_self->onShutdown(SockException(Err_shutdown, "rtsp ring buffer detached"));
        });

        // 3.6 消息回调：源向所有读者广播的自定义消息；Buffer 类型的消息经 DataChannel（stream id 0，
        //     PPID 51 文本）发给对端，其它类型只打印警告
        _reader->setMessageCB([weak_self](const toolkit::Any &data) {
            auto strong_self = weak_self.lock();
            if (!strong_self) {
                return;
            }
            if (data.is<Buffer>()) {
                auto &buffer = data.get<Buffer>();
                // PPID 51: 文本string  [AUTO-TRANSLATED:69a8cf81]
                // PPID 51: Text string
                // PPID 53: 二进制  [AUTO-TRANSLATED:faf00c3e]
                // PPID 53: Binary
                strong_self->sendDatachannel(0, 51, buffer.data(), buffer.size());
            } else {
                WarnL << "Send unknown message type to webrtc player: " << data.type_name();
            }
        });
    }
}
void WebRtcPlayer::onDestory() {
    auto duration = getDuration();
    auto bytes_usage = getBytesUsage();
    // 流量统计事件广播  [AUTO-TRANSLATED:6b0b1234]
    // Traffic statistics event broadcast
    GET_CONFIG(uint32_t, iFlowThreshold, General::kFlowThreshold);
    if (_reader && getSession()) {
        WarnL << "RTC播放器(" << _media_info.shortUrl() << ")结束播放,耗时(s):" << duration;
        if (bytes_usage >= iFlowThreshold * 1024) {
            NOTICE_EMIT(BroadcastFlowReportArgs, Broadcast::kBroadcastFlowReport, _media_info, bytes_usage, duration, true, *getSession());
        }
    }
    WebRtcTransportImp::onDestory();
}

void WebRtcPlayer::onRtcConfigure(RtcConfigure &configure) const {
    auto playSrc = _play_src.lock();
    if (!playSrc) {
        return;
    }
    WebRtcTransportImp::onRtcConfigure(configure);
    // 这是播放  [AUTO-TRANSLATED:d93c019e]
    // This is playing
    configure.audio.direction = configure.video.direction = RtpDirection::sendonly;
    configure.setPlayRtspInfo(playSrc->getSdp());
}

void WebRtcPlayer::sendConfigFrames(const RtpPacket::Ptr &packet) {
    auto play_src = _play_src.lock();
    if (!play_src) {
        return;
    }
    // 1. 从源 SDP 解析视频轨，构造 Track 以获取配置帧（H.264 为 SPS/PPS，H.265 含 VPS 等）；任一步失败直接返回
    SdpParser parser(play_src->getSdp());
    auto video_sdp = parser.getTrack(TrackVideo);
    if (!video_sdp) {
        return;
    }
    auto video_track = dynamic_pointer_cast<VideoTrack>(Factory::getTrackBySdp(video_sdp));
    if (!video_track) {
        return;
    }
    _is_h264 = video_track->getCodecId() == CodecH264;
    auto frames = video_track->getConfigFrames();
    if (frames.empty()) {
        return;
    }
    // 2. 创建同编码的 RTP 打包器，SSRC / 采样率 / pt / interleaved 通道 / track_index 都沿用当前视频包
    //    （packet->data()[1] 是 RTP over TCP 4 字节前缀中的 interleaved 通道号）
    auto encoder = mediakit::Factory::getRtpEncoderByCodecId(video_track->getCodecId(), 0);
    if (!encoder) {
        return;
    }

    GET_CONFIG(uint32_t, video_mtu, Rtp::kVideoMtuSize);
    encoder->setRtpInfo(packet->getSSRC(), video_mtu, packet->sample_rate, packet->getHeader()->pt, packet->data()[1], packet->track_index);

    // 3. 配置帧占用当前包之前的 seq（倒推 frames.size() 个），时间戳与当前包相同，每帧打成一个 RTP 包发送；
    //    超过 MTU 无法单包承载的配置帧（makeRtp 抛 length_error）跳过，但仍占用一个 seq
    auto seq = packet->getSeq() - frames.size();
    for (const auto &frame : frames) {
        RtpPacket::Ptr rtp;
        try {
            rtp = encoder->getRtpInfo().makeRtp(TrackVideo, frame->data() + frame->prefixSize(), frame->size() - frame->prefixSize(), false, 0);
        } catch (const std::length_error &ex) {
            WarnL << "Skipping oversized WebRTC config frame: " << ex.what();
            ++seq;
            continue;
        }
        auto header = rtp->getHeader();
        header->seq = htons(seq++);
        header->stamp = htonl(packet->getStamp());
        rtp->ntp_stamp = packet->getStampMS(true);
        onSendRtp(rtp, false);
    }
}

}// namespace mediakit