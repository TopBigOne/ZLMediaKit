#ifdef ENABLE_SCTP

#define MS_CLASS "RTC::SctpAssociation"
// #define MS_LOG_DEV_LEVEL 3

/**
 * @file SctpAssociation.cpp
 * @brief SctpAssociation / SctpAssociationImp 的实现（移植自 mediasoup），类与接口说明见 SctpAssociation.hpp。
 *
 * 本文件还包含：usrsctp 的 C 回调（onRecvSctpData、onSendSctpData、sctpDebug），
 * 以及负责 usrsctp_init/usrsctp_finish 的全局单例 SctpEnv。
 * MS_* 日志/断言宏由同目录的 logger.h 映射到 zl 的日志系统。
 */

#include "SctpAssociation.hpp"
#include "logger.h"
#include <stdarg.h>
#include <cstdlib> // std::malloc(), std::free()
#include <cstring> // std::memset(), std::memcpy()
#include <string>
#include <memory>
#include <Util/util.h>

using namespace std;
using namespace toolkit;

/* Static. */
/// SCTP 路径 MTU 基准值（字节）；取 1200 是为了给 DTLS/UDP/IP 头留余量，避免 IP 分片。实际设置见 TransportConnected()
static constexpr size_t SctpMtu{ 1200 };
/// SCTP 允许的最大流数量（stream id 为 16 bit）
static constexpr uint16_t MaxSctpStreams{ 65535 };

/* SCTP events to which we are subscribing. */
/// 构造时通过 SCTP_EVENT 订阅的事件，事件内容由 OnUsrSctpReceiveSctpNotification() 处理
/* clang-format off */
static constexpr uint16_t EventTypes[] =
{
    SCTP_ADAPTATION_INDICATION, ///< 对端的 adaptation layer indication（仅打日志）
    SCTP_ASSOC_CHANGE,          ///< association 状态变化：COMM_UP、COMM_LOST、RESTART、SHUTDOWN_COMP、CANT_STR_ASSOC
    SCTP_ASSOC_RESET_EVENT,     ///< association 重置（RFC 6525，仅打日志）
    SCTP_REMOTE_ERROR,          ///< 对端发来的 Operation Error
    SCTP_SHUTDOWN_EVENT,        ///< 对端发起 SHUTDOWN
    SCTP_SEND_FAILED_EVENT,     ///< 消息发送失败
    SCTP_STREAM_RESET_EVENT,    ///< stream 被重置（DataChannel 关闭）
    SCTP_STREAM_CHANGE_EVENT    ///< 流数量变化（SCTP_ADD_STREAMS 的结果）
};

/* clang-format on */
/* Static methods for usrsctp callbacks. */
/**
 * @brief usrsctp 套接字的接收回调（usrsctp_socket() 中注册），收到用户数据或事件通知时调用。
 *
 * 调用线程：通常是调用 usrsctp_conninput() 的线程（poller 线程），也可能是 usrsctp 内部线程。
 * @param sock     usrsctp 套接字（未使用）
 * @param addr     对端地址（未使用）
 * @param data     usrsctp 用 malloc 分配的数据，回调负责 free
 * @param len      数据长度（字节）
 * @param rcv      接收信息：stream id、SSN、TSN、PPID（网络字节序）等
 * @param flags    MSG_NOTIFICATION 表示事件通知，MSG_EOR 表示消息结束
 * @param ulpInfo  usrsctp_set_ulpinfo() 设置的 SctpAssociation 指针；析构时会被置为 nullptr
 * @return 正常处理后返回 1；ulpInfo 为空（关联对象已析构）时返回 0
 */
inline static int onRecvSctpData(
  struct socket* /*sock*/,
  union sctp_sockstore /*addr*/,
  void* data,
  size_t len,
  struct sctp_rcvinfo rcv,
  int flags,
  void* ulpInfo)
{
    auto* sctpAssociation = static_cast<RTC::SctpAssociation*>(ulpInfo);

    // 1. 关联对象已析构（ulpinfo 已清空）：只释放数据
    if (sctpAssociation == nullptr)
    {
        std::free(data);

        return 0;
    }

    // 2. 事件通知与用户数据分开处理
    if (flags & MSG_NOTIFICATION)
    {
        sctpAssociation->OnUsrSctpReceiveSctpNotification(
          static_cast<union sctp_notification*>(data), len);
    }
    else
    {
        // PPID 在 rcvinfo 中是网络字节序，这里转为主机字节序
        uint16_t streamId = rcv.rcv_sid;
        uint32_t ppid     = ntohl(rcv.rcv_ppid);
        uint16_t ssn      = rcv.rcv_ssn;

        MS_DEBUG_TAG(
          sctp,
          "data chunk received [length:%zu, streamId:%" PRIu16 ", SSN:%" PRIu16 ", TSN:%" PRIu32
          ", PPID:%" PRIu32 ", context:%" PRIu32 ", flags:%d]",
          len,
          rcv.rcv_sid,
          rcv.rcv_ssn,
          rcv.rcv_tsn,
          ntohl(rcv.rcv_ppid),
          rcv.rcv_context,
          flags);

        sctpAssociation->OnUsrSctpReceiveSctpData(
          streamId, ssn, ppid, flags, static_cast<uint8_t*>(data), len);
    }

    // 3. 数据由 usrsctp 分配、由接收方释放；回调里若需异步处理必须先拷贝（SctpAssociationImp 会拷贝）
    std::free(data);

    return 1;
}

/* Static methods for usrsctp global callbacks. */
/**
 * @brief usrsctp 全局输出回调（usrsctp_init() 中注册）：usrsctp 生成了一个要发往对端的 SCTP 报文。
 *
 * 调用线程：可能是调用 usrsctp_conninput()/usrsctp_sendv() 的线程，也可能是 usrsctp 内部的定时器线程（如重传）。
 * @param addr  AF_CONN 地址，即 sconn_addr，也就是构造时注册的 SctpAssociation 指针
 * @param data  SCTP 报文，由 usrsctp 管理内存，不能在这里释放
 * @param len   报文长度（字节）
 * @param tos   IP TOS（未使用）
 * @param setDf 是否设置 DF 位（未使用）
 * @return 0 表示成功；addr 为空时返回 -1
 */
inline static int onSendSctpData(void *addr, void *data, size_t len, uint8_t /*tos*/, uint8_t /*setDf*/) {
    auto* sctpAssociation = static_cast<RTC::SctpAssociation*>(addr);

    if (sctpAssociation == nullptr)
        return -1;

    sctpAssociation->OnUsrSctpSendSctpData(data, len);

    // NOTE: Must not free data, usrsctp lib does it.

    return 0;
}

// Static method for printing usrsctp debug.
/**
 * @brief usrsctp 的调试输出回调（usrsctp_init() 中注册），以 Trace 级别写入 zl 日志。
 * @param format printf 风格的格式串
 * @param ...    格式参数
 * @note 只有开启 SCTP_DEBUG 并设置 usrsctp 调试开关后，usrsctp 才会调用它。
 */
inline static void sctpDebug(const char *format, ...) {
    va_list ap;
    va_start(ap, format);
    LoggerWrapper::printLogV(getLogger(), LTrace, __FILE__, __FUNCTION__, __LINE__, format, ap);
    va_end(ap);
}

namespace RTC
{
    /**
     * @brief usrsctp 全局环境：构造时 usrsctp_init()，析构时 usrsctp_finish()。
     *
     * 进程内单例（INSTANCE_IMP 实现，首次调用 Instance() 时构造，内部以 static shared_ptr 持有）。
     * 每个 SctpAssociation 通过 _env 再持有一份 shared_ptr，保证 usrsctp_finish() 发生在
     * 所有 association 销毁之后（包括静态对象析构阶段）。
     */
    class SctpEnv : public enable_shared_from_this<SctpEnv> {
    public:
        /// 调用 usrsctp_finish() 释放 usrsctp 全局资源
        ~SctpEnv();

        /**
         * @brief 获取单例。
         * @return 单例引用；首次调用时完成 usrsctp 初始化（函数内静态变量，线程安全）
         */
        static SctpEnv &Instance();

    private:
        /// 初始化 usrsctp：不使用 UDP 封装、注册全局输出回调和调试回调、关闭 ECN
        SctpEnv();
    };

    INSTANCE_IMP(SctpEnv)

    SctpEnv::SctpEnv() {
        // 第 1 个参数为 0：不启用 SCTP over UDP 封装端口，报文完全通过 onSendSctpData 交给上层（DTLS）
        usrsctp_init(0, onSendSctpData, sctpDebug);
        // Disable explicit congestion notifications (ecn).
        usrsctp_sysctl_set_sctp_ecn_enable(0);

    #ifdef SCTP_DEBUG
        usrsctp_sysctl_set_sctp_debug_on(SCTP_DEBUG_ALL);
    #endif
    }

    SctpEnv::~SctpEnv() {
        usrsctp_finish();
    }

    ////////////////////////////////////////////////////////////////////////////////////

    /* Instance methods. */

    SctpAssociation::SctpAssociation(
      Listener* listener, uint16_t os, uint16_t mis, size_t maxSctpMessageSize, bool isDataChannel)
      : listener(listener), os(os), mis(mis), maxSctpMessageSize(maxSctpMessageSize),
        isDataChannel(isDataChannel)
    {
        MS_TRACE();
        // 1. 确保 usrsctp 已初始化，并持有全局环境的引用
        _env = SctpEnv::Instance().shared_from_this();

        // 2. 以 this 作为 AF_CONN 地址注册到 usrsctp：之后 onSendSctpData 的 addr 参数就是 this
        // Register ourselves in usrsctp.
        usrsctp_register_address(static_cast<void*>(this));

        int ret;

        // 3. 创建一对一（SOCK_STREAM）的 AF_CONN 套接字，接收回调为 onRecvSctpData（无发送回调、无阈值）
        //    注意：以下任一步骤抛异常时析构函数不会执行，已注册的地址和已创建的套接字不会被清理
        this->socket = usrsctp_socket(
          AF_CONN, SOCK_STREAM, IPPROTO_SCTP, onRecvSctpData, nullptr, 0, static_cast<void*>(this));

        if (this->socket == nullptr)
            MS_THROW_ERROR("usrsctp_socket() failed: %s", std::strerror(errno));

        // 4. 设置 ulpinfo，onRecvSctpData 通过它找到本对象
        usrsctp_set_ulpinfo(this->socket, static_cast<void*>(this));

        // 5. 逐项设置套接字选项
        // Make the socket non-blocking.
        ret = usrsctp_set_non_blocking(this->socket, 1);

        if (ret < 0)
            MS_THROW_ERROR("usrsctp_set_non_blocking() failed: %s", std::strerror(errno));

        // Set SO_LINGER.
        // This ensures that the usrsctp close call deletes the association. This
        // prevents usrsctp from calling the global send callback with references to
        // this class as the address.
        struct linger lingerOpt; // NOLINT(cppcoreguidelines-pro-type-member-init)

        lingerOpt.l_onoff  = 1;
        lingerOpt.l_linger = 0;

        ret = usrsctp_setsockopt(this->socket, SOL_SOCKET, SO_LINGER, &lingerOpt, sizeof(lingerOpt));

        if (ret < 0)
            MS_THROW_ERROR("usrsctp_setsockopt(SO_LINGER) failed: %s", std::strerror(errno));

        // 允许 stream reset 相关的重配置请求（RFC 6525）：重置单个流、重置整个 association、增加流数量；
        // DataChannel 的关闭依赖 stream reset
        // Set SCTP_ENABLE_STREAM_RESET.
        struct sctp_assoc_value av; // NOLINT(cppcoreguidelines-pro-type-member-init)

        av.assoc_value =
          SCTP_ENABLE_RESET_STREAM_REQ | SCTP_ENABLE_RESET_ASSOC_REQ | SCTP_ENABLE_CHANGE_ASSOC_REQ;

        ret = usrsctp_setsockopt(this->socket, IPPROTO_SCTP, SCTP_ENABLE_STREAM_RESET, &av, sizeof(av));

        if (ret < 0)
        {
            MS_THROW_ERROR("usrsctp_setsockopt(SCTP_ENABLE_STREAM_RESET) failed: %s", std::strerror(errno));
        }

        // 关闭类似 Nagle 的合并发送，降低小消息延迟
        // Set SCTP_NODELAY.
        uint32_t noDelay = 1;

        ret = usrsctp_setsockopt(this->socket, IPPROTO_SCTP, SCTP_NODELAY, &noDelay, sizeof(noDelay));

        if (ret < 0)
            MS_THROW_ERROR("usrsctp_setsockopt(SCTP_NODELAY) failed: %s", std::strerror(errno));

        // Enable events.
        struct sctp_event event; // NOLINT(cppcoreguidelines-pro-type-member-init)

        std::memset(&event, 0, sizeof(event));
        event.se_on = 1;

        for (size_t i{ 0 }; i < sizeof(EventTypes) / sizeof(uint16_t); ++i)
        {
            event.se_type = EventTypes[i];

            ret = usrsctp_setsockopt(this->socket, IPPROTO_SCTP, SCTP_EVENT, &event, sizeof(event));

            if (ret < 0)
                MS_THROW_ERROR("usrsctp_setsockopt(SCTP_EVENT) failed: %s", std::strerror(errno));
        }

        // INIT 中通告的出向流数量（OS）与可接受的最大入向流数量（MIS）；
        // 实际可用的出向流数为本端 OS 与对端 MIS 的较小值，在 SCTP_COMM_UP 通知中得到
        // Init message.
        struct sctp_initmsg initmsg; // NOLINT(cppcoreguidelines-pro-type-member-init)

        std::memset(&initmsg, 0, sizeof(initmsg));
        initmsg.sinit_num_ostreams  = this->os;
        initmsg.sinit_max_instreams = this->mis;

        ret = usrsctp_setsockopt(this->socket, IPPROTO_SCTP, SCTP_INITMSG, &initmsg, sizeof(initmsg));

        if (ret < 0)
            MS_THROW_ERROR("usrsctp_setsockopt(SCTP_INITMSG) failed: %s", std::strerror(errno));

        // 6. 绑定本端地址：AF_CONN 地址就是 this，SCTP 端口固定 5000（未使用 SDP 中协商的 sctp-port）
        // Server side.
        struct sockaddr_conn sconn; // NOLINT(cppcoreguidelines-pro-type-member-init)

        std::memset(&sconn, 0, sizeof(sconn));
        sconn.sconn_family = AF_CONN;
        sconn.sconn_port   = htons(5000);
        sconn.sconn_addr   = static_cast<void*>(this);
#ifdef HAVE_SCONN_LEN
        sconn.sconn_len = sizeof(sconn);
#endif

        ret = usrsctp_bind(this->socket, reinterpret_cast<struct sockaddr*>(&sconn), sizeof(sconn));

        if (ret < 0)
            MS_THROW_ERROR("usrsctp_bind() failed: %s", std::strerror(errno));
    }

    SctpAssociation::~SctpAssociation()
    {
        MS_TRACE();

        // 先清空 ulpinfo，使关闭过程中触发的接收回调不再访问本对象；
        // 由于 SO_LINGER=0，close 会发送 ABORT 并立即删除 association（此时仍可能同步触发 onSendSctpData）
        usrsctp_set_ulpinfo(this->socket, nullptr);
        usrsctp_close(this->socket);

        // Deregister ourselves from usrsctp.
        usrsctp_deregister_address(static_cast<void*>(this));

        delete[] this->messageBuffer;
    }

    void SctpAssociation::TransportConnected()
    {
        MS_TRACE();

        // Just run the SCTP stack if our state is 'new'.
        if (this->state != SctpState::NEW)
            return;

        try
        {
            // 1. 构造对端地址：AF_CONN 地址同样是 this（对端只是一个逻辑概念，报文最终都经 onSendSctpData 交给 DTLS），
            //    端口固定 5000；非阻塞 connect 返回 EINPROGRESS 属于正常情况
            int ret;
            struct sockaddr_conn rconn; // NOLINT(cppcoreguidelines-pro-type-member-init)

            std::memset(&rconn, 0, sizeof(rconn));
            rconn.sconn_family = AF_CONN;
            rconn.sconn_port   = htons(5000);
            rconn.sconn_addr   = static_cast<void*>(this);
#ifdef HAVE_SCONN_LEN
            rconn.sconn_len = sizeof(rconn);
#endif

            ret = usrsctp_connect(this->socket, reinterpret_cast<struct sockaddr*>(&rconn), sizeof(rconn));

            if (ret < 0 && errno != EINPROGRESS)
                MS_THROW_ERROR("usrsctp_connect() failed: %s", std::strerror(errno));

            // 2. 关闭路径 MTU 探测，使用固定的路径 MTU
            //    注意：下面减去的是 sizeof(sctp_paddrparams)（远大于 12 字节的 SCTP 公共头），
            //    因此实际设置的 MTU 明显小于 SctpMtu，与原注释所说的“减去 SCTP 头”不一致
            // Disable MTU discovery.
            sctp_paddrparams peerAddrParams; // NOLINT(cppcoreguidelines-pro-type-member-init)

            std::memset(&peerAddrParams, 0, sizeof(peerAddrParams));
            std::memcpy(&peerAddrParams.spp_address, &rconn, sizeof(rconn));
            peerAddrParams.spp_flags = SPP_PMTUD_DISABLE;

            // The MTU value provided specifies the space available for chunks in the
            // packet, so let's subtract the SCTP header size.
            peerAddrParams.spp_pathmtu = SctpMtu - sizeof(peerAddrParams);

            ret = usrsctp_setsockopt(
              this->socket, IPPROTO_SCTP, SCTP_PEER_ADDR_PARAMS, &peerAddrParams, sizeof(peerAddrParams));

            if (ret < 0)
                MS_THROW_ERROR("usrsctp_setsockopt(SCTP_PEER_ADDR_PARAMS) failed: %s", std::strerror(errno));

            // 3. 进入 CONNECTING，等待 SCTP_COMM_UP 通知
            // Announce connecting state.
            this->state = SctpState::CONNECTING;
            this->listener->OnSctpAssociationConnecting(this);
        }
        catch (... /*error*/)
        {
            // 失败：切到 FAILED、通知 Listener 后继续向上抛出
            this->state = SctpState::FAILED;
            this->listener->OnSctpAssociationFailed(this);
            throw;
        }
    }

    void SctpAssociation::ProcessSctpData(const uint8_t* data, size_t len)
    {
        MS_TRACE();

#if MS_LOG_DEV_LEVEL == 3
        MS_DUMP_DATA(data, len);
#endif

        // 以 this 作为 AF_CONN 地址把报文注入 usrsctp；最后一个参数是 ECN 位，固定为 0
        usrsctp_conninput(static_cast<void*>(this), data, len, 0);
    }

    void SctpAssociation::SendSctpMessage(
        const RTC::SctpStreamParameters &parameters, uint32_t ppid, const uint8_t* msg, size_t len)
    {
        MS_TRACE();

        // 1. 长度检查：超过 maxSctpMessageSize 时 MS_ASSERT（webrtc/logger.h）抛出异常，不会发送
        // This must be controlled by the DataConsumer.
        MS_ASSERT(
          len <= this->maxSctpMessageSize,
          "given message exceeds max allowed message size [message size:%zu, max message size:%zu]",
          len,
          this->maxSctpMessageSize);

        // 2. 填写发送信息：stream id、PPID（需转为网络字节序）、SCTP_EOR 表示这是一条完整消息
        // Fill stcp_sendv_spa.
        struct sctp_sendv_spa spa; // NOLINT(cppcoreguidelines-pro-type-member-init)

        std::memset(&spa, 0, sizeof(spa));
        spa.sendv_flags             = SCTP_SEND_SNDINFO_VALID;
        spa.sendv_sndinfo.snd_sid   = parameters.streamId;
        spa.sendv_sndinfo.snd_ppid  = htonl(ppid);
        spa.sendv_sndinfo.snd_flags = SCTP_EOR;

        // 3. 可靠性配置：有序 => 完全可靠；无序 => 设置 SCTP_UNORDERED，并按 TTL（ms）或最大重传次数
        //    启用 PR-SCTP；两者都为 0 时 pr_policy 保持 memset 后的 0，即无序但可靠
        // If ordered it must be reliable.
        if (parameters.ordered)
        {
            spa.sendv_prinfo.pr_policy = SCTP_PR_SCTP_NONE;
            spa.sendv_prinfo.pr_value  = 0;
        }
        // Configure reliability: https://tools.ietf.org/html/rfc3758
        else
        {
            spa.sendv_flags |= SCTP_SEND_PRINFO_VALID;
            spa.sendv_sndinfo.snd_flags |= SCTP_UNORDERED;

            if (parameters.maxPacketLifeTime != 0)
            {
                spa.sendv_prinfo.pr_policy = SCTP_PR_SCTP_TTL;
                spa.sendv_prinfo.pr_value  = parameters.maxPacketLifeTime;
            }
            else if (parameters.maxRetransmits != 0)
            {
                spa.sendv_prinfo.pr_policy = SCTP_PR_SCTP_RTX;
                spa.sendv_prinfo.pr_value  = parameters.maxRetransmits;
            }
        }

        // 4. 交给 usrsctp（非阻塞，可能同步触发 onSendSctpData）；失败只打警告，消息被丢弃
        int ret = usrsctp_sendv(
          this->socket, msg, len, nullptr, 0, &spa, static_cast<socklen_t>(sizeof(spa)), SCTP_SENDV_SPA, 0);

        if (ret < 0)
        {
            MS_WARN_TAG(
              sctp,
              "error sending SCTP message [sid:%" PRIu16 ", ppid:%" PRIu32 ", message size:%zu]: %s",
              parameters.streamId,
              ppid,
              len,
              std::strerror(errno));
        }
    }

    void SctpAssociation::HandleDataConsumer(const RTC::SctpStreamParameters &params)
    {
        MS_TRACE();

        auto streamId = params.streamId;

        // 可用的出向 stream id 为 0 ~ os-1，超出时需要先增加出向流
        // We need more OS.
        if (streamId > this->os - 1)
            AddOutgoingStreams(/*force*/ false);
    }

    void SctpAssociation::DataProducerClosed(const RTC::SctpStreamParameters &params)
    {
        MS_TRACE();

        auto streamId = params.streamId;

        // Send SCTP_RESET_STREAMS to the remote.
        // https://tools.ietf.org/html/draft-ietf-rtcweb-data-channel-13#section-6.7
        if (this->isDataChannel)
            ResetSctpStream(streamId, StreamDirection::OUTGOING);
        else
            ResetSctpStream(streamId, StreamDirection::INCOMING);
    }

    void SctpAssociation::DataConsumerClosed(const RTC::SctpStreamParameters &params)
    {
        MS_TRACE();

        auto streamId = params.streamId;

        // Send SCTP_RESET_STREAMS to the remote.
        ResetSctpStream(streamId, StreamDirection::OUTGOING);
    }

    void SctpAssociation::ResetSctpStream(uint16_t streamId, StreamDirection direction)
    {
        MS_TRACE();

        // 1. 本端从未分配过的出向流无需重置
        // Do nothing if an outgoing stream that could not be allocated by us.
        if (direction == StreamDirection::OUTGOING && streamId > this->os - 1)
            return;

        // 2. 确认双方在 INIT/INIT-ACK 中协商了 stream reconfiguration（RFC 6525），否则无法重置
        //    （部分 usrsctp 头文件没有定义 SCTP_RECONFIG_SUPPORTED，这里按其取值 0x29 补上）
        int ret;
        struct sctp_assoc_value av; // NOLINT(cppcoreguidelines-pro-type-member-init)
        socklen_t len = sizeof(av);

#ifndef SCTP_RECONFIG_SUPPORTED
#define SCTP_RECONFIG_SUPPORTED         0x00000029
#endif
        ret = usrsctp_getsockopt(this->socket, IPPROTO_SCTP, SCTP_RECONFIG_SUPPORTED, &av, &len);

        if (ret == 0)
        {
            if (av.assoc_value != 1)
            {
                MS_DEBUG_TAG(sctp, "stream reconfiguration not negotiated");

                return;
            }
        }
        else
        {
            MS_WARN_TAG(
              sctp,
              "could not retrieve whether stream reconfiguration has been negotiated: %s\n",
              std::strerror(errno));

            return;
        }

        // 3. 构造 sctp_reset_streams：assoc_id + flags(uint16) + number_streams(uint16) + 1 个 stream id(uint16)
        //    （注意：srs_assoc_id 没有赋值，保持 malloc 后的未初始化内容；malloc 的返回值也没有判空）
        // As per spec: https://tools.ietf.org/html/rfc6525#section-4.1
        len = sizeof(sctp_assoc_t) + (2 + 1) * sizeof(uint16_t);

        auto* srs = static_cast<struct sctp_reset_streams*>(std::malloc(len));

        switch (direction)
        {
            case StreamDirection::INCOMING:
                srs->srs_flags = SCTP_STREAM_RESET_INCOMING;
                break;

            case StreamDirection::OUTGOING:
                srs->srs_flags = SCTP_STREAM_RESET_OUTGOING;
                break;
        }

        srs->srs_number_streams = 1;
        srs->srs_stream_list[0] = streamId; // No need for htonl().

        // 4. 发出重置请求；结果只打日志，对端确认后会收到 SCTP_STREAM_RESET_EVENT
        ret = usrsctp_setsockopt(this->socket, IPPROTO_SCTP, SCTP_RESET_STREAMS, srs, len);

        if (ret == 0)
        {
            MS_DEBUG_TAG(sctp, "SCTP_RESET_STREAMS sent [streamId:%" PRIu16 "]", streamId);
        }
        else
        {
            MS_WARN_TAG(sctp, "usrsctp_setsockopt(SCTP_RESET_STREAMS) failed: %s", std::strerror(errno));
        }

        std::free(srs);
    }

    void SctpAssociation::AddOutgoingStreams(bool force)
    {
        MS_TRACE();

        uint16_t additionalOs{ 0 };

        // 1. 计算本次增加的数量：每次最多 32 个，且总数不超过 MaxSctpStreams（65535）
        if (MaxSctpStreams - this->os >= 32)
            additionalOs = 32;
        else
            additionalOs = MaxSctpStreams - this->os;

        if (additionalOs == 0)
        {
            MS_WARN_TAG(sctp, "cannot add more outgoing streams [OS:%" PRIu16 "]", this->os);

            return;
        }

        // 2. 去重：同一目标值的请求已经发出（或已记录待发）时不重复发起，除非 force
        auto nextDesiredOs = this->os + additionalOs;

        // Already in progress, ignore (unless forced).
        if (!force && nextDesiredOs == this->desiredOs)
            return;

        // Update desired value.
        this->desiredOs = nextDesiredOs;

        // 3. 未连接时只记录目标值，SCTP_COMM_UP/SCTP_RESTART 时会以 force=true 重新调用
        // If not connected, defer it.
        if (this->state != SctpState::CONNECTED)
        {
            MS_DEBUG_TAG(sctp, "SCTP not connected, deferring OS increase");

            return;
        }

        // 4. 通过 SCTP_ADD_STREAMS 只增加出向流；完成后对端确认，会收到 SCTP_STREAM_CHANGE_EVENT 并更新 os
        struct sctp_add_streams sas; // NOLINT(cppcoreguidelines-pro-type-member-init)

        std::memset(&sas, 0, sizeof(sas));
        sas.sas_instrms  = 0;
        sas.sas_outstrms = additionalOs;

        MS_DEBUG_TAG(sctp, "adding %" PRIu16 " outgoing streams", additionalOs);

        int ret = usrsctp_setsockopt(
          this->socket, IPPROTO_SCTP, SCTP_ADD_STREAMS, &sas, static_cast<socklen_t>(sizeof(sas)));

        if (ret < 0)
            MS_WARN_TAG(sctp, "usrsctp_setsockopt(SCTP_ADD_STREAMS) failed: %s", std::strerror(errno));
    }

    void SctpAssociation::OnUsrSctpSendSctpData(void* buffer, size_t len)
    {
        MS_TRACE();

        const uint8_t* data = static_cast<uint8_t*>(buffer);

#if MS_LOG_DEV_LEVEL == 3
        MS_DUMP_DATA(data, len);
#endif

        // 直接转交 Listener（WebRtcTransport 会再经 DTLS 加密发出）
        this->listener->OnSctpAssociationSendData(this, data, len);
    }

    void SctpAssociation::OnUsrSctpReceiveSctpData(
      uint16_t streamId, uint16_t ssn, uint32_t ppid, int flags, const uint8_t* data, size_t len)
    {
        // 1. PPID 50 是 DCEP（RFC 8832）控制消息，如 DATA_CHANNEL_OPEN / DATA_CHANNEL_ACK；
        //    这里直接丢弃，因此本端不会回 DATA_CHANNEL_ACK，也不维护 DataChannel 的 label/协议等信息
        // Ignore WebRTC DataChannel Control DATA chunks.
        if (ppid == 50)
        {
            MS_WARN_TAG(sctp, "ignoring SCTP data with ppid:50 (WebRTC DataChannel Control)");

            return;
        }

        // 2. 分片重组的前提：同一条消息的各分片 SSN 相同。缓冲区非空却收到不同 SSN，
        //    说明上一条消息没收完就被打断，丢弃已缓存的数据
        //    （只比较 SSN，不比较 streamId，不同 stream 恰好 SSN 相同时无法区分）
        if (this->messageBufferLen != 0 && ssn != this->lastSsnReceived)
        {
            MS_WARN_TAG(
              sctp,
              "message chunk received with different SSN while buffer not empty, buffer discarded [ssn:%" PRIu16
              ", last ssn received:%" PRIu16 "]",
              ssn,
              this->lastSsnReceived);

            this->messageBufferLen = 0;
        }

        // Update last SSN received.
        this->lastSsnReceived = ssn;

        // MSG_EOR：本段是消息的最后一段（没有该标志说明 usrsctp 做了部分投递，后面还有数据）
        auto eor = static_cast<bool>(flags & MSG_EOR);

        // 3. 超长检查：累计长度超过 maxSctpMessageSize 时丢弃本段
        //    注意：这里只把 lastSsnReceived 置 0，没有清空 messageBufferLen，已缓存的数据会保留到下一次 SSN 不匹配时才被丢弃
        if (this->messageBufferLen + len > this->maxSctpMessageSize)
        {
            MS_WARN_TAG(
              sctp,
              "ongoing received message exceeds max allowed message size [message size:%zu, max message size:%zu, eor:%u]",
              this->messageBufferLen + len,
              this->maxSctpMessageSize,
              eor ? 1 : 0);

            this->lastSsnReceived = 0;

            return;
        }

        // If end of message and there is no buffered data, notify it directly.
        if (eor && this->messageBufferLen == 0)
        {
            MS_DEBUG_DEV("directly notifying listener [eor:1, buffer len:0]");

            this->listener->OnSctpAssociationMessageReceived(this, streamId, ppid, data, len);
        }
        // If end of message and there is buffered data, append data and notify buffer.
        else if (eor && this->messageBufferLen != 0)
        {
            std::memcpy(this->messageBuffer + this->messageBufferLen, data, len);
            this->messageBufferLen += len;

            MS_DEBUG_DEV("notifying listener [eor:1, buffer len:%zu]", this->messageBufferLen);

            this->listener->OnSctpAssociationMessageReceived(
              this, streamId, ppid, this->messageBuffer, this->messageBufferLen);

            this->messageBufferLen = 0;
        }
        // If non end of message, append data to the buffer.
        else if (!eor)
        {
            // Allocate the buffer if not already done.
            if (!this->messageBuffer)
                this->messageBuffer = new uint8_t[this->maxSctpMessageSize];

            std::memcpy(this->messageBuffer + this->messageBufferLen, data, len);
            this->messageBufferLen += len;

            MS_DEBUG_DEV("data buffered [eor:0, buffer len:%zu]", this->messageBufferLen);
        }
    }

    void SctpAssociation::OnUsrSctpReceiveSctpNotification(union sctp_notification* notification, size_t len)
    {
        // 1. 通知头中的长度必须与实际长度一致，否则视为不完整，直接忽略
        if (notification->sn_header.sn_length != (uint32_t)len)
            return;

        // 2. 按通知类型分发：ASSOC_CHANGE / SHUTDOWN 驱动状态机，STREAM_RESET / STREAM_CHANGE 维护流，其余只打日志
        //    （下面几处把 sac_info/sre_data/ssfe_data 格式化进 buffer 的循环，每轮 snprintf 都从 buffer 开头覆盖写，
        //    最终只保留最后一个字节）
        switch (notification->sn_header.sn_type)
        {
            case SCTP_ADAPTATION_INDICATION:
            {
                MS_DEBUG_TAG(
                  sctp,
                  "SCTP adaptation indication [%x]",
                  notification->sn_adaptation_event.sai_adaptation_ind);

                break;
            }

            case SCTP_ASSOC_CHANGE:
            {
                switch (notification->sn_assoc_change.sac_state)
                {
                    // 2.1 association 建立：以协商后的出向流数更新 os，补做连接前请求的流扩充，切到 CONNECTED
                    case SCTP_COMM_UP:
                    {
                        MS_DEBUG_TAG(
                          sctp,
                          "SCTP association connected, streams [out:%" PRIu16 ", in:%" PRIu16 "]",
                          notification->sn_assoc_change.sac_outbound_streams,
                          notification->sn_assoc_change.sac_inbound_streams);

                        // Update our OS.
                        this->os = notification->sn_assoc_change.sac_outbound_streams;

                        // Increase if requested before connected.
                        if (this->desiredOs > this->os)
                            AddOutgoingStreams(/*force*/ true);

                        if (this->state != SctpState::CONNECTED)
                        {
                            this->state = SctpState::CONNECTED;
                            this->listener->OnSctpAssociationConnected(this);
                        }

                        break;
                    }

                    // 2.2 association 异常断开（如收到 ABORT）：切到 CLOSED
                    case SCTP_COMM_LOST:
                    {
                        if (notification->sn_header.sn_length > 0)
                        {
                            static const size_t BufferSize{ 1024 };
                            thread_local static char buffer[BufferSize];

                            uint32_t len = notification->sn_assoc_change.sac_length - sizeof(struct sctp_assoc_change);

                            for (uint32_t i{ 0 }; i < len; ++i)
                            {
                                std::snprintf(
                                  buffer, BufferSize, " 0x%02x", notification->sn_assoc_change.sac_info[i]);
                            }

                            MS_DEBUG_TAG(sctp, "SCTP communication lost [info:%s]", buffer);
                        }
                        else
                        {
                            MS_DEBUG_TAG(sctp, "SCTP communication lost");
                        }

                        if (this->state != SctpState::CLOSED)
                        {
                            this->state = SctpState::CLOSED;
                            this->listener->OnSctpAssociationClosed(this);
                        }

                        break;
                    }

                    // 2.3 对端重启了 association：处理方式与 COMM_UP 相同
                    case SCTP_RESTART:
                    {
                        MS_DEBUG_TAG(
                          sctp,
                          "SCTP remote association restarted, streams [out:%" PRIu16 ", int:%" PRIu16 "]",
                          notification->sn_assoc_change.sac_outbound_streams,
                          notification->sn_assoc_change.sac_inbound_streams);

                        // Update our OS.
                        this->os = notification->sn_assoc_change.sac_outbound_streams;

                        // Increase if requested before connected.
                        if (this->desiredOs > this->os)
                            AddOutgoingStreams(/*force*/ true);

                        if (this->state != SctpState::CONNECTED)
                        {
                            this->state = SctpState::CONNECTED;
                            this->listener->OnSctpAssociationConnected(this);
                        }

                        break;
                    }

                    // 2.4 正常关闭完成：切到 CLOSED
                    case SCTP_SHUTDOWN_COMP:
                    {
                        MS_DEBUG_TAG(sctp, "SCTP association gracefully closed");

                        if (this->state != SctpState::CLOSED)
                        {
                            this->state = SctpState::CLOSED;
                            this->listener->OnSctpAssociationClosed(this);
                        }

                        break;
                    }

                    // 2.5 association 建立失败（如 INIT 重传超时）：切到 FAILED
                    case SCTP_CANT_STR_ASSOC:
                    {
                        if (notification->sn_header.sn_length > 0)
                        {
                            static const size_t BufferSize{ 1024 };
                            thread_local static char buffer[BufferSize];

                            uint32_t len = notification->sn_assoc_change.sac_length - sizeof(struct sctp_assoc_change);

                            for (uint32_t i{ 0 }; i < len; ++i)
                            {
                                std::snprintf(
                                  buffer, BufferSize, " 0x%02x", notification->sn_assoc_change.sac_info[i]);
                            }

                            MS_WARN_TAG(sctp, "SCTP setup failed: %s", buffer);
                        }

                        if (this->state != SctpState::FAILED)
                        {
                            this->state = SctpState::FAILED;
                            this->listener->OnSctpAssociationFailed(this);
                        }

                        break;
                    }

                    default:;
                }

                break;
            }

            // https://tools.ietf.org/html/rfc6525#section-6.1.2.
            case SCTP_ASSOC_RESET_EVENT:
            {
                MS_DEBUG_TAG(sctp, "SCTP association reset event received");

                break;
            }

            // An Operation Error is not considered fatal in and of itself, but may be
            // used with an ABORT chunk to report a fatal condition.
            case SCTP_REMOTE_ERROR:
            {
                static const size_t BufferSize{ 1024 };
                thread_local static char buffer[BufferSize];

                uint32_t len = notification->sn_remote_error.sre_length - sizeof(struct sctp_remote_error);

                for (uint32_t i{ 0 }; i < len; i++)
                {
                    std::snprintf(buffer, BufferSize, "0x%02x", notification->sn_remote_error.sre_data[i]);
                }

                MS_WARN_TAG(
                  sctp,
                  "remote SCTP association error [type:0x%04x, data:%s]",
                  notification->sn_remote_error.sre_error,
                  buffer);

                break;
            }

            // When a peer sends a SHUTDOWN, SCTP delivers this notification to
            // inform the application that it should cease sending data.
            case SCTP_SHUTDOWN_EVENT:
            {
                MS_DEBUG_TAG(sctp, "remote SCTP association shutdown");

                if (this->state != SctpState::CLOSED)
                {
                    this->state = SctpState::CLOSED;
                    this->listener->OnSctpAssociationClosed(this);
                }

                break;
            }

            // 消息发送失败（如 PR-SCTP 超过 TTL/重传次数被放弃）：只打日志，不通知上层
            case SCTP_SEND_FAILED_EVENT:
            {
                static const size_t BufferSize{ 1024 };
                thread_local static char buffer[BufferSize];

                uint32_t len =
                  notification->sn_send_failed_event.ssfe_length - sizeof(struct sctp_send_failed_event);

                for (uint32_t i{ 0 }; i < len; ++i)
                {
                    std::snprintf(buffer, BufferSize, "0x%02x", notification->sn_send_failed_event.ssfe_data[i]);
                }

                MS_WARN_TAG(
                  sctp,
                  "SCTP message sent failure [streamId:%" PRIu16 ", ppid:%" PRIu32
                  ", sent:%s, error:0x%08x, info:%s]",
                  notification->sn_send_failed_event.ssfe_info.snd_sid,
                  ntohl(notification->sn_send_failed_event.ssfe_info.snd_ppid),
                  (notification->sn_send_failed_event.ssfe_flags & SCTP_DATA_SENT) ? "yes" : "no",
                  notification->sn_send_failed_event.ssfe_error,
                  buffer);

                break;
            }

            // stream 被重置：通知尾部是被重置的 stream id 列表（uint16），个数 = (总长 - 结构体长度) / 2
            case SCTP_STREAM_RESET_EVENT:
            {
                bool incoming{ false };
                bool outgoing{ false };
                uint16_t numStreams =
                  (notification->sn_strreset_event.strreset_length - sizeof(struct sctp_stream_reset_event)) /
                  sizeof(uint16_t);

                if (notification->sn_strreset_event.strreset_flags & SCTP_STREAM_RESET_INCOMING_SSN)
                    incoming = true;

                if (notification->sn_strreset_event.strreset_flags & SCTP_STREAM_RESET_OUTGOING_SSN)
                    outgoing = true;

                // 调试日志分支被写死为 false，目前不会执行
                //todo 打印sctp调试信息
                if (false /*MS_HAS_DEBUG_TAG(sctp)*/)
                {
                    std::string streamIds;

                    for (uint16_t i{ 0 }; i < numStreams; ++i)
                    {
                        auto streamId = notification->sn_strreset_event.strreset_stream_list[i];

                        // Don't log more than 5 stream ids.
                        if (i > 4)
                        {
                            streamIds.append("...");

                            break;
                        }

                        if (i > 0)
                            streamIds.append(",");

                        streamIds.append(std::to_string(streamId));
                    }

                    MS_DEBUG_TAG(
                      sctp,
                      "SCTP stream reset event [flags:%x, i|o:%s|%s, num streams:%" PRIu16 ", stream ids:%s]",
                      notification->sn_strreset_event.strreset_flags,
                      incoming ? "true" : "false",
                      outgoing ? "true" : "false",
                      numStreams,
                      streamIds.c_str());
                }

                // 对端重置了它的出向流（即我们的入向流）= 对端关闭了 DataChannel；
                // 按 RFC 8831 的关闭流程，本端也要重置同一 stream id 的出向流，完成双向关闭
                // Special case for WebRTC DataChannels in which we must also reset our
                // outgoing SCTP stream.
                if (incoming && !outgoing && this->isDataChannel)
                {
                    for (uint16_t i{ 0 }; i < numStreams; ++i)
                    {
                        auto streamId = notification->sn_strreset_event.strreset_stream_list[i];

                        ResetSctpStream(streamId, StreamDirection::OUTGOING);
                    }
                }

                break;
            }

            // 流数量变化（SCTP_ADD_STREAMS 的结果）：被拒绝或失败时保持 os 不变，否则更新 os
            case SCTP_STREAM_CHANGE_EVENT:
            {
                if (notification->sn_strchange_event.strchange_flags == 0)
                {
                    MS_DEBUG_TAG(
                      sctp,
                      "SCTP stream changed, streams [out:%" PRIu16 ", in:%" PRIu16 ", flags:%x]",
                      notification->sn_strchange_event.strchange_outstrms,
                      notification->sn_strchange_event.strchange_instrms,
                      notification->sn_strchange_event.strchange_flags);
                }
                else if (notification->sn_strchange_event.strchange_flags & SCTP_STREAM_RESET_DENIED)
                {
                    MS_WARN_TAG(
                      sctp,
                      "SCTP stream change denied, streams [out:%" PRIu16 ", in:%" PRIu16 ", flags:%x]",
                      notification->sn_strchange_event.strchange_outstrms,
                      notification->sn_strchange_event.strchange_instrms,
                      notification->sn_strchange_event.strchange_flags);

                    break;
                }
                else if (notification->sn_strchange_event.strchange_flags & SCTP_STREAM_RESET_FAILED)
                {
                    MS_WARN_TAG(
                      sctp,
                      "SCTP stream change failed, streams [out:%" PRIu16 ", in:%" PRIu16 ", flags:%x]",
                      notification->sn_strchange_event.strchange_outstrms,
                      notification->sn_strchange_event.strchange_instrms,
                      notification->sn_strchange_event.strchange_flags);

                    break;
                }

                // Update OS.
                this->os = notification->sn_strchange_event.strchange_outstrms;

                break;
            }

            default:
            {
                MS_WARN_TAG(
                  sctp, "unhandled SCTP event received [type:%" PRIu16 "]", notification->sn_header.sn_type);
            }
        }
    }

    ////////////////////////////////////////////////////////////////////////////////////////

    // 以下三个函数结构相同：已在 poller 线程则同步调用基类；否则拷贝数据（usrsctp 的缓冲区在回调返回后失效），
    // 捕获 weak_ptr 投递到 poller 线程，执行时对象已销毁则放弃。
    // 注意：跨线程分支调用 shared_from_this()，若此时对象引用计数已归零（正在析构），会抛 std::bad_weak_ptr。
    void SctpAssociationImp::OnUsrSctpSendSctpData(void* buffer, size_t len) {
        if (_poller->isCurrentThread()) {
            SctpAssociation::OnUsrSctpSendSctpData(buffer, len);
        } else {
            weak_ptr<SctpAssociationImp> weak_self = shared_from_this();
            string copy((const char *)buffer, len);
            _poller->async([weak_self, copy]() {
                auto strong_self = weak_self.lock();
                if (strong_self) {
                    strong_self->SctpAssociation::OnUsrSctpSendSctpData((void *)copy.data(), copy.size());
                }
            });
        }
    }

    void SctpAssociationImp::OnUsrSctpReceiveSctpData(uint16_t streamId, uint16_t ssn, uint32_t ppid, int flags, const uint8_t* data, size_t len) {
        if (_poller->isCurrentThread()) {
            SctpAssociation::OnUsrSctpReceiveSctpData(streamId, ssn, ppid, flags, data, len);
        } else {
            weak_ptr<SctpAssociationImp> weak_self = shared_from_this();
            string copy((const char *)data, len);
            _poller->async([weak_self, copy, streamId, ssn, ppid, flags]() {
                auto strong_self = weak_self.lock();
                if (strong_self) {
                    strong_self->SctpAssociation::OnUsrSctpReceiveSctpData(streamId, ssn, ppid, flags, (const uint8_t* )copy.data(), copy.size());
                }
            });
        }
    }

    void SctpAssociationImp::OnUsrSctpReceiveSctpNotification(union sctp_notification* notification, size_t len) {
        if (_poller->isCurrentThread()) {
            SctpAssociation::OnUsrSctpReceiveSctpNotification(notification, len);
        } else {
            weak_ptr<SctpAssociationImp> weak_self = shared_from_this();
            string copy((const char *)notification, len);
            _poller->async([weak_self, copy]() {
                auto strong_self = weak_self.lock();
                if (strong_self) {
                    strong_self->SctpAssociation::OnUsrSctpReceiveSctpNotification((union sctp_notification *)copy.data(), copy.size());
                }
            });
        }
    }

} // namespace RTC

#endif //ENABLE_SCTP
