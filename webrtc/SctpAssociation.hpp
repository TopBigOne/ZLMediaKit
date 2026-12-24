#ifndef MS_RTC_SCTP_ASSOCIATION_HPP
#define MS_RTC_SCTP_ASSOCIATION_HPP

/**
 * @file SctpAssociation.hpp
 * @brief 基于 usrsctp 的 SCTP association 封装，为 zl 的 WebRTC DataChannel 提供 SCTP 传输层。
 *
 * 代码移植自 mediasoup（RTC::SctpAssociation），只在定义了 ENABLE_SCTP 时编译。
 *
 * 协议栈（SCTP over DTLS，RFC 8261）：
 * @verbatim
 +---------------------------------------------+
 |  DataChannel 消息（RFC 8831）/ DCEP（RFC 8832） |
 +---------------------------------------------+
 |  SCTP（usrsctp 用户态协议栈，AF_CONN 套接字）    |
 +---------------------------------------------+
 |  DTLS（DtlsTransport，application data）       |
 +---------------------------------------------+
 |  ICE / UDP 或 TCP（IceTransport）              |
 +---------------------------------------------+
 @endverbatim
 *
 * 数据流向：
 * - 接收：DtlsTransport 解出 application data → WebRtcTransport::OnDtlsTransportApplicationDataReceived()
 *   → SctpAssociation::ProcessSctpData() → usrsctp_conninput() → usrsctp 回调 onRecvSctpData()
 *   → OnUsrSctpReceiveSctpData()/OnUsrSctpReceiveSctpNotification() → Listener（WebRtcTransport）；
 * - 发送：WebRtcTransport::sendDatachannel() → SendSctpMessage() → usrsctp_sendv() → usrsctp 全局输出回调
 *   onSendSctpData() → OnUsrSctpSendSctpData() → Listener::OnSctpAssociationSendData()
 *   → DtlsTransport::SendApplicationData()。
 *
 * 每条 DataChannel 消息对应一条 SCTP 用户消息，SCTP stream id 即 DataChannel id，PPID（Payload Protocol
 * Identifier）表示消息类型（RFC 8831）：50 = DCEP 控制消息，51 = UTF-8 字符串，53 = 二进制，
 * 56 = 空字符串，57 = 空二进制。
 *
 * 与其他文件的配合：WebRtcTransport.h/.cpp 在 DTLS 握手完成后创建 SctpAssociationImp 并实现 Listener；
 * DtlsTransport 负责实际的 DTLS 加解密。
 */

#ifdef ENABLE_SCTP
#include <usrsctp.h>
#include "Util/Byte.hpp"
#include "Poller/EventPoller.h"

namespace RTC
{
    /// usrsctp 全局环境（usrsctp_init/usrsctp_finish 的 RAII 单例），定义在 SctpAssociation.cpp
    class SctpEnv;

    /**
     * @brief 发送一条 SCTP 消息时使用的流参数（对应 DataChannel 的可靠性配置）。
     *
     * 由调用方按需构造、按值/引用传入 SendSctpMessage()，本身不被 SctpAssociation 保存。
     * zl 中（WebRtcTransport）只设置 streamId，其余保持默认，即有序、可靠传输。
     */
    class SctpStreamParameters
    {
    public:
        uint16_t streamId{ 0u };          ///< SCTP stream id，即 DataChannel id（0~65534）
        bool ordered{ true };             ///< 是否有序投递；为 true 时 SendSctpMessage() 一律按可靠传输处理
        uint16_t maxPacketLifeTime{ 0u }; ///< 部分可靠：消息最长存活时间，单位 ms（PR-SCTP TTL，RFC 3758）；0 表示不限制
        uint16_t maxRetransmits{ 0u };    ///< 部分可靠：最大重传次数（PR-SCTP RTX）；0 表示不限制；与上一项同时设置时 TTL 优先
    };

    /**
     * @brief 一个 SCTP association（一端对一端的 SCTP 连接），封装 usrsctp 的 AF_CONN 套接字。
     *
     * 职责：
     * - 创建并配置 usrsctp 套接字（非阻塞、SO_LINGER、stream reset、NODELAY、事件订阅、流数量），
     *   双方固定使用 SCTP 端口 5000；
     * - TransportConnected() 时主动发起连接（usrsctp_connect），处理 association 状态通知；
     * - 收发 SCTP 用户消息：发送时按流参数设置有序/可靠性，接收时把 usrsctp 分片投递的消息重组完整；
     * - 管理出向流数量（OS）与 stream reset（RFC 6525）。
     *
     * 本类不直接接触网络：SCTP 报文的收发都通过 Listener 交给上层（DTLS）。
     *
     * 生命周期：WebRtcTransport 在 DTLS 握手完成（OnDtlsTransportConnected）时创建
     * SctpAssociationImp（os=128，mis=128，maxSctpMessageSize=262144，isDataChannel=true）并调用
     * TransportConnected()；WebRtcTransport::onDestory() 中释放。析构时关闭套接字并从 usrsctp 注销。
     *
     * 线程模型：公有方法应在所属 WebRtcTransport 的 poller 线程中调用；usrsctp 的回调可能来自 usrsctp
     * 内部线程（例如定时器触发的重传），本类自身不做线程切换，线程安全由派生类 SctpAssociationImp 保证。
     */
    class SctpAssociation
    {
    public:
        /**
         * @brief association 状态。
         */
        enum class SctpState
        {
            NEW = 1,    ///< 已创建，尚未调用 TransportConnected()
            CONNECTING, ///< 已调用 usrsctp_connect()，等待 SCTP 四次握手完成
            CONNECTED,  ///< 收到 SCTP_COMM_UP（或 SCTP_RESTART），可以收发消息
            FAILED,     ///< 连接建立失败（TransportConnected() 异常或 SCTP_CANT_STR_ASSOC）
            CLOSED      ///< 已关闭（SCTP_COMM_LOST、SCTP_SHUTDOWN_COMP 或对端 SHUTDOWN）
        };

    private:
        /**
         * @brief stream reset 的方向（RFC 6525）。
         */
        enum class StreamDirection
        {
            INCOMING = 1, ///< 请求重置入向流（SCTP_STREAM_RESET_INCOMING）
            OUTGOING      ///< 重置本端出向流（SCTP_STREAM_RESET_OUTGOING）
        };

    public:
        /**
         * @brief SctpAssociation 的事件接收者，在 zl 中由 WebRtcTransport 实现。
         *
         * 所有回调都在 SctpAssociation 内部触发；经 SctpAssociationImp 包装后保证在 poller 线程中调用。
         */
        class Listener
        {
        public:
            /**
             * @brief 已发起连接（TransportConnected() 成功调用 usrsctp_connect 之后）。
             * @param sctpAssociation 触发事件的 association
             */
            virtual void OnSctpAssociationConnecting(RTC::SctpAssociation* sctpAssociation) = 0;

            /**
             * @brief association 建立成功（SCTP_COMM_UP / SCTP_RESTART）。
             * @param sctpAssociation 触发事件的 association
             */
            virtual void OnSctpAssociationConnected(RTC::SctpAssociation* sctpAssociation)  = 0;

            /**
             * @brief association 建立失败。
             * @param sctpAssociation 触发事件的 association
             */
            virtual void OnSctpAssociationFailed(RTC::SctpAssociation* sctpAssociation)     = 0;

            /**
             * @brief association 已关闭。
             * @param sctpAssociation 触发事件的 association
             */
            virtual void OnSctpAssociationClosed(RTC::SctpAssociation* sctpAssociation)     = 0;

            /**
             * @brief usrsctp 产生了一个待发送的 SCTP 报文，需要由上层经 DTLS 发出。
             * @param sctpAssociation 触发事件的 association
             * @param data            完整的 SCTP 报文（含 12 字节 SCTP 公共头）
             * @param len             报文长度（字节）
             * @note data 只在回调期间有效。
             */
            virtual void OnSctpAssociationSendData(
              RTC::SctpAssociation* sctpAssociation, const uint8_t* data, size_t len) = 0;

            /**
             * @brief 收到一条完整的 DataChannel 消息（已重组，不含 PPID 为 50 的 DCEP 控制消息）。
             * @param sctpAssociation 触发事件的 association
             * @param streamId        SCTP stream id（即 DataChannel id）
             * @param ppid            Payload Protocol Identifier（主机字节序），如 51 字符串、53 二进制
             * @param msg             消息内容
             * @param len             消息长度（字节）
             * @note msg 只在回调期间有效。
             */
            virtual void OnSctpAssociationMessageReceived(
              RTC::SctpAssociation* sctpAssociation,
              uint16_t streamId,
              uint32_t ppid,
              const uint8_t* msg,
              size_t len) = 0;
        };

    public:
        /**
         * @brief 粗略判断一段数据是否为 SCTP 报文：长度至少 12 字节（SCTP 公共头），且源/目的端口都是 5000。
         * @param data 数据起始地址
         * @param len  数据长度（字节）
         * @return 符合上述特征返回 true
         * @note 依赖双方都用 5000 端口的约定（代码注释中称为 hack）；zl 中 SCTP 承载在 DTLS 内，
         *       不需要按此函数分流，当前没有调用方。
         */
        static bool IsSctp(const uint8_t* data, size_t len)
        {
            // clang-format off
            return (
                (len >= 12) &&
                // Must have Source Port Number and Destination Port Number set to 5000 (hack).
                (toolkit::Byte::Get2Bytes(data, 0) == 5000) &&
                (toolkit::Byte::Get2Bytes(data, 2) == 5000)
            );
            // clang-format on
        }

    public:
        /**
         * @brief 创建 usrsctp 套接字并完成配置，绑定本端 SCTP 端口 5000（此时还不会发起连接）。
         * @param listener           事件接收者，不持有所有权，需保证生命周期长于本对象
         * @param os                 期望的出向流数量（Number of Outbound Streams，写入 INIT 的 OS）
         * @param mis                允许的最大入向流数量（Maximum Inbound Streams，写入 INIT 的 MIS）
         * @param maxSctpMessageSize 单条消息允许的最大字节数，收发两个方向都按它检查
         * @param isDataChannel      是否用于 WebRTC DataChannel；影响 stream reset 的处理方式
         * @throw std::runtime_error 任一 usrsctp 调用失败时（MS_THROW_ERROR）
         */
        SctpAssociation(
          Listener* listener, uint16_t os, uint16_t mis, size_t maxSctpMessageSize, bool isDataChannel);

        /**
         * @brief 关闭套接字（SO_LINGER=0，会立即释放 association），从 usrsctp 注销地址，释放重组缓冲区。
         */
        virtual ~SctpAssociation();

    public:
        /**
         * @brief 下层传输（DTLS）已就绪时调用：发起 SCTP 连接并进入 CONNECTING 状态。
         *
         * 只在 NEW 状态下生效，重复调用直接返回。本端总是主动 connect，不区分 DTLS 角色
         * （对端若也同时发起，由 SCTP 的同时打开机制处理）。
         * @throw std::runtime_error usrsctp_connect 或设置路径参数失败时；抛出前会切换到 FAILED 并通知 Listener
         */
        void TransportConnected();

        /**
         * @brief 获取单条消息允许的最大字节数。
         * @return 构造时传入的 maxSctpMessageSize（字节）
         */
        size_t GetMaxSctpMessageSize() const
        {
            return this->maxSctpMessageSize;
        }

        /**
         * @brief 获取 association 当前状态。
         * @return 状态
         */
        SctpState GetState() const
        {
            return this->state;
        }

        /**
         * @brief 把从 DTLS 解出的一个完整 SCTP 报文交给 usrsctp 处理。
         * @param data SCTP 报文
         * @param len  报文长度（字节）
         * @note usrsctp 处理过程中可能同步触发接收回调和发送回调（如回 SACK）。
         */
        void ProcessSctpData(const uint8_t* data, size_t len);

        /**
         * @brief 发送一条 DataChannel 消息（一条完整的 SCTP 用户消息）。
         * @param params 流参数：stream id 及有序/可靠性配置
         * @param ppid   Payload Protocol Identifier（主机字节序），如 51 字符串、53 二进制
         * @param msg    消息内容
         * @param len    消息长度（字节），应不超过 maxSctpMessageSize
         * @note 发送失败（如 usrsctp 发送缓冲区满）只打印警告，消息被丢弃，不会通知调用方。
         * @warning 超长检查使用 MS_ASSERT，但 webrtc/logger.h 中的 MS_ASSERT 只打印错误、不抛异常，
         *          因此超长消息仍会继续交给 usrsctp_sendv()。
         */
        void SendSctpMessage(const RTC::SctpStreamParameters &params, uint32_t ppid, const uint8_t* msg, size_t len);

        /**
         * @brief （mediasoup 接口）有新的 DataConsumer 使用某个 stream 时调用，必要时增加出向流数量。
         * @param params 流参数，只用到 streamId
         * @note zl 中当前没有调用方。
         */
        void HandleDataConsumer(const RTC::SctpStreamParameters &params);

        /**
         * @brief （mediasoup 接口）DataProducer 关闭时调用，重置对应的 stream。
         * @param params 流参数，只用到 streamId
         * @note isDataChannel 为 true 时重置出向流，否则请求重置入向流。zl 中当前没有调用方。
         */
        void DataProducerClosed(const RTC::SctpStreamParameters &params);

        /**
         * @brief （mediasoup 接口）DataConsumer 关闭时调用，重置对应的出向 stream。
         * @param params 流参数，只用到 streamId
         * @note zl 中当前没有调用方。
         */
        void DataConsumerClosed(const RTC::SctpStreamParameters &params);

    private:
        /**
         * @brief 通过 SCTP_RESET_STREAMS 发起单个 stream 的重置（RFC 6525），用于关闭 DataChannel。
         * @param streamId  要重置的 stream id
         * @param direction 重置方向
         * @note 对端未协商 stream reconfiguration、或出向 stream id 超出当前 OS 时直接返回。
         */
        void ResetSctpStream(uint16_t streamId, StreamDirection);

        /**
         * @brief 增加出向流数量（每次最多 32 个，总数不超过 65535），通过 SCTP_ADD_STREAMS 实现。
         * @param force 为 false 时，若相同的目标值已在进行中则忽略；为 true 时总是重新发起
         * @note 未连接时只记录 desiredOs，等到 SCTP_COMM_UP 后再真正增加。
         */
        void AddOutgoingStreams(bool force = false);

    public:
        /* Callbacks fired by usrsctp events. */
        /**
         * @brief usrsctp 要发送一个 SCTP 报文（由全局输出回调 onSendSctpData 调用），转交 Listener。
         * @param buffer SCTP 报文，由 usrsctp 管理内存，只在回调期间有效
         * @param len    报文长度（字节）
         */
        virtual void OnUsrSctpSendSctpData(void* buffer, size_t len);

        /**
         * @brief 收到一段用户数据（由接收回调 onRecvSctpData 调用）：过滤 DCEP、重组分片、超长检查后交给 Listener。
         * @param streamId SCTP stream id
         * @param ssn      Stream Sequence Number，用于判断是否属于同一条消息
         * @param ppid     Payload Protocol Identifier（已转为主机字节序）
         * @param flags    usrsctp 接收标志，MSG_EOR 表示这是一条消息的最后一段
         * @param data     数据
         * @param len      数据长度（字节）
         */
        virtual void OnUsrSctpReceiveSctpData(uint16_t streamId, uint16_t ssn, uint32_t ppid, int flags, const uint8_t* data, size_t len);

        /**
         * @brief 收到 SCTP 事件通知（由接收回调 onRecvSctpData 在 MSG_NOTIFICATION 时调用），驱动状态机。
         * @param notification 通知内容
         * @param len          通知长度（字节），必须与 sn_header.sn_length 一致，否则忽略
         */
        virtual void OnUsrSctpReceiveSctpNotification(union sctp_notification* notification, size_t len);

    private:
        // Passed by argument.
        Listener* listener{ nullptr };        ///< 事件接收者（WebRtcTransport），不持有
        uint16_t os{ 1024u };                 ///< 当前出向流数量；连接建立后以 SCTP_COMM_UP/RESTART/STREAM_CHANGE 通知中的值为准
        uint16_t mis{ 1024u };                ///< 最大入向流数量（构造时写入 INIT）
        size_t maxSctpMessageSize{ 262144u }; ///< 单条消息最大字节数（默认 256 KiB）
        bool isDataChannel{ false };          ///< 是否用于 WebRTC DataChannel
        // Allocated by this.
        uint8_t* messageBuffer{ nullptr };    ///< 分片重组缓冲区，首次收到非 EOR 分片时按 maxSctpMessageSize 分配，析构时释放
        // Others.
        SctpState state{ SctpState::NEW };    ///< association 状态
        struct socket* socket{ nullptr };     ///< usrsctp 套接字（AF_CONN、SOCK_STREAM 一对一模式）
        uint16_t desiredOs{ 0u };             ///< 最近一次 AddOutgoingStreams() 请求的目标出向流数量（初始 0，之后不会清零）；连接建立时若大于 os 则重新发起
        size_t messageBufferLen{ 0u };        ///< messageBuffer 中已缓存的字节数
        /// 上一个收到的分片的 SSN；分片属于同一条消息时 SSN 相同，用于发现消息被打断
        uint16_t lastSsnReceived{ 0u }; // Valid for us since no SCTP I-DATA support.
        std::shared_ptr<SctpEnv> _env;        ///< 持有 usrsctp 全局环境，保证在最后一个 association 析构后才 usrsctp_finish()
    };

    //保证线程安全
    /**
     * @brief SctpAssociation 的线程安全包装：把 usrsctp 回调统一切换到 poller 线程执行。
     *
     * usrsctp 的回调可能在其内部线程中触发；本类重写三个 OnUsrSctp* 回调：若当前已在 _poller 线程则直接调用
     * 基类实现，否则先把数据拷贝一份，再通过 _poller->async() 投递到 poller 线程执行。投递的任务只持有
     * weak_ptr，对象已销毁时任务直接放弃。
     *
     * 生命周期：由 WebRtcTransport 通过 std::make_shared 创建并以 shared_ptr（Ptr）持有，
     * 因此可以安全使用 shared_from_this()。
     */
    class SctpAssociationImp : public SctpAssociation, public std::enable_shared_from_this<SctpAssociationImp>{
    public:
        using Ptr = std::shared_ptr<SctpAssociationImp>; ///< 共享指针类型

        /**
         * @brief 构造。
         * @param poller 所属的 poller（WebRtcTransport 的 poller），回调将被切换到该线程
         * @param args   透传给 SctpAssociation 构造函数的参数（listener、os、mis、maxSctpMessageSize、isDataChannel）
         */
        template<typename ... ARGS>
        SctpAssociationImp(toolkit::EventPoller::Ptr poller, ARGS &&...args) : SctpAssociation(std::forward<ARGS>(args)...) {
            _poller = std::move(poller);
        }

        ~SctpAssociationImp() override = default;

    protected:
        /// 在 poller 线程中执行 SctpAssociation::OnUsrSctpSendSctpData()，跨线程时拷贝报文后异步执行
        void OnUsrSctpSendSctpData(void* buffer, size_t len) override;
        /// 在 poller 线程中执行 SctpAssociation::OnUsrSctpReceiveSctpData()，跨线程时拷贝数据后异步执行
        void OnUsrSctpReceiveSctpData(uint16_t streamId, uint16_t ssn, uint32_t ppid, int flags, const uint8_t* data, size_t len) override;
        /// 在 poller 线程中执行 SctpAssociation::OnUsrSctpReceiveSctpNotification()，跨线程时拷贝通知后异步执行
        void OnUsrSctpReceiveSctpNotification(union sctp_notification* notification, size_t len) override;

    private:
        toolkit::EventPoller::Ptr _poller; ///< 回调需要切换到的 poller 线程
    };
} // namespace RTC

#endif //ENABLE_SCTP
#endif //MS_RTC_SCTP_ASSOCIATION_HPP
