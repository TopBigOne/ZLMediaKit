/**
ISC License

Copyright © 2015, Iñaki Baz Castillo <ibc@aliax.net>

Permission to use, copy, modify, and/or distribute this software for any
purpose with or without fee is hereby granted, provided that the above
copyright notice and this permission notice appear in all copies.

THE SOFTWARE IS PROVIDED "AS IS" AND THE AUTHOR DISCLAIMS ALL WARRANTIES
WITH REGARD TO THIS SOFTWARE INCLUDING ALL IMPLIED WARRANTIES OF
MERCHANTABILITY AND FITNESS. IN NO EVENT SHALL THE AUTHOR BE LIABLE FOR
ANY SPECIAL, DIRECT, INDIRECT, OR CONSEQUENTIAL DAMAGES OR ANY DAMAGES
WHATSOEVER RESULTING FROM LOSS OF USE, DATA OR PROFITS, WHETHER IN AN
ACTION OF CONTRACT, NEGLIGENCE OR OTHER TORTIOUS ACTION, ARISING OUT OF
OR IN CONNECTION WITH THE USE OR PERFORMANCE OF THIS SOFTWARE.
 */

#ifndef MS_RTC_DTLS_TRANSPORT_HPP
#define MS_RTC_DTLS_TRANSPORT_HPP

/**
 * @file DtlsTransport.hpp
 * @brief WebRTC 的 DTLS 传输层：DTLS 握手、对端证书 fingerprint 校验、DTLS-SRTP 密钥导出。
 *
 * 移植自 mediasoup（见 webrtc/readme.md），zl 做过修改和裁剪（例如定时器改用 ZLToolKit 的 Timer、
 * 证书优先复用 SSL_Initor 中加载的服务器证书）。涉及的协议：
 * - RFC 6347：DTLS 1.2（OpenSSL 的 DTLS_method() 同时支持 DTLS 1.0/1.2），含握手重传超时；
 * - RFC 5764：DTLS-SRTP，use_srtp 扩展协商 SRTP profile，并用 "EXTRACTOR-dtls_srtp" 导出 SRTP 主密钥；
 * - RFC 8122：SDP 中的 a=fingerprint 属性，用于校验自签名证书的身份；
 * - RFC 7983：同一端口上 STUN / DTLS / RTP / RTCP 的首字节解复用规则（IsDtls）。
 *
 * 与其它文件的配合：
 * - WebRtcTransport 实现 DtlsTransport::Listener，负责创建本对象、把收到的 DTLS 包交给 ProcessDtlsData()、
 *   发送 OpenSSL 生成的 DTLS 数据，并在握手成功后用导出的密钥创建 SrtpSession；
 * - SrtpSession 使用本文件导出的 CryptoSuite 和 master key/salt 进行 SRTP 加解密；
 * - 开启 ENABLE_SCTP 时，DTLS 应用数据承载 DataChannel 的 SCTP 包（SctpAssociation）。
 */

#include "SrtpSession.hpp"
#include <openssl/bio.h>
#include <openssl/ssl.h>
#include <openssl/x509.h>
#include <map>
#include <string>
#include <vector>
#include "Poller/Timer.h"
#include "Poller/EventPoller.h"

namespace RTC
{
    /**
     * @brief 单个 WebRTC 连接的 DTLS 传输：驱动 DTLS 握手、校验对端 fingerprint、导出 SRTP 密钥、收发 DTLS 应用数据。
     *
     * - 工作方式：使用 OpenSSL 的内存 BIO，不直接操作 socket。收到的 DTLS 记录由 ProcessDtlsData() 写入
     *   sslBioFromNetwork，OpenSSL 写入 sslBioToNetwork 的待发数据通过 Listener::OnDtlsTransportSendData() 交给上层发送。
     * - 状态机：NEW --Run()--> CONNECTING --握手完成且 fingerprint 校验、SRTP 协商都成功--> CONNECTED；
     *   握手出错、fingerprint 不匹配、未协商出 SRTP profile 或重传超时时进入 FAILED；
     *   CONNECTED 状态下收到对端 close_notify 或发生致命错误时进入 CLOSED。
     *   进入 FAILED/CLOSED 前都会先 Reset()，并通过 Listener 通知上层。
     * - 生命周期：由 WebRtcTransport::onCreate() 用 std::make_shared 创建并持有（_dtls_transport），
     *   ICE 连通（WebRtcTransport::onIceTransportCompleted）后按 SDP 协商出的 a=setup 调用 Run() 启动握手，
     *   WebRtcTransport::onDestory() 中释放。必须由 shared_ptr 管理，因为 SetTimeout() 会调用 shared_from_this()。
     * - 线程模型：内部无锁，所有接口都应只在所属 WebRtcTransport 的 EventPoller 线程调用，
     *   DTLS 重传定时器也投递到同一个 poller 上执行。进程内所有实例共享 DtlsEnvironment 单例中的
     *   SSL_CTX、证书和本端 fingerprint，这些数据初始化后只读。
     */
    class DtlsTransport : public std::enable_shared_from_this<DtlsTransport>
    {
    public:
        /// 智能指针别名，WebRtcTransport 通过它持有 DtlsTransport。
        using Ptr = std::shared_ptr<DtlsTransport>;
        /// DTLS 连接状态，含义与 W3C RTCDtlsTransportState 基本对应。
        enum class DtlsState
        {
            NEW = 1,    ///< 初始状态，尚未调用 Run()；Reset() 后也会回到该状态
            CONNECTING, ///< Run() 之后、握手进行中（或握手已完成但还在等待对端 fingerprint）
            CONNECTED,  ///< 握手完成、对端 fingerprint 校验通过且已导出 SRTP 密钥，可以收发媒体和应用数据
            FAILED,     ///< 失败终态：握手错误、fingerprint 不匹配、未协商出 SRTP profile 或重传超时
            CLOSED      ///< 关闭终态：CONNECTED 状态下收到对端 close_notify 或发生致命错误
        };

    public:
        /**
         * @brief 本端 DTLS 角色。
         *
         * 对应 SDP 的 a=setup 属性（RFC 4145 / RFC 5763）：active 一方作为 DTLS client 发起握手，
         * passive 一方作为 DTLS server 等待 ClientHello，actpass 表示两者皆可（对应 AUTO）。
         * Run() 只接受 CLIENT 或 SERVER，AUTO 需要由上层先根据 SDP 协商结果解析成具体角色。
         */
        enum class Role
        {
            NONE = 0, ///< 未设置角色（初始值，或 Reset() 之后；StringToRole() 解析失败时也返回它）
            AUTO = 1, ///< 自动，对应 a=setup:actpass，不能直接传给 Run()
            CLIENT,   ///< DTLS client：主动发送 ClientHello，对应 a=setup:active
            SERVER    ///< DTLS server：等待对端 ClientHello，对应 a=setup:passive
        };

    public:
        /// 证书 fingerprint 使用的哈希算法，对应 SDP a=fingerprint 中的算法名（RFC 8122 中的 hash function 名称）。
        enum class FingerprintAlgorithm
        {
            NONE = 0, ///< 未设置或不支持的算法
            SHA1 = 1, ///< "sha-1"，摘要 20 字节
            SHA224,   ///< "sha-224"，摘要 28 字节
            SHA256,   ///< "sha-256"，摘要 32 字节（浏览器最常用）
            SHA384,   ///< "sha-384"，摘要 48 字节
            SHA512    ///< "sha-512"，摘要 64 字节
        };

    public:
        /// 证书 fingerprint：算法 + 摘要值，对应 SDP 中的 "a=fingerprint:算法名 摘要值"（如 "a=fingerprint:sha-256 AB:CD:..."）。
        struct Fingerprint
        {
            FingerprintAlgorithm algorithm{ FingerprintAlgorithm::NONE }; ///< 哈希算法；NONE 表示未设置
            std::string value; ///< 摘要的十六进制字符串：大写、每字节两位、字节之间用冒号分隔（如 "AB:CD:..."），与对端比较时按字符串精确匹配
        };

    private:
        /// SRTP 加密套件与 OpenSSL 中 SRTP protection profile 名称的对应项，用于 use_srtp 扩展的设置与协商结果解析。
        struct SrtpCryptoSuiteMapEntry
        {
            RTC::SrtpSession::CryptoSuite cryptoSuite; ///< zl/mediasoup 内部的套件枚举值
            const char* name; ///< OpenSSL 的 profile 名称（如 "SRTP_AES128_CM_SHA1_80"），指向静态字符串
        };

        /**
         * @brief 进程级 DTLS 全局环境单例：本端证书、私钥、共享的 SSL_CTX 和本端 fingerprint 列表。
         *
         * - 创建：首次调用 Instance() 时构造（INSTANCE_IMP 宏实现，内部为 shared_ptr 管理的函数内静态变量）。
         *   优先复用 SSL_Initor 中默认服务器 vhost 已加载的证书和私钥；没有可用证书时生成一张 ECDSA P-256 自签名证书。
         * - 持有：每个 DtlsTransport 通过 env 成员持有一份 shared_ptr，保证所有 DtlsTransport 析构前 SSL_CTX 不会被释放。
         * - 线程模型：构造完成后不再修改，多个 poller 线程可同时用同一个 SSL_CTX 调用 SSL_new()。
         */
        class DtlsEnvironment : public std::enable_shared_from_this<DtlsEnvironment>
        {
        public:
            /// 智能指针别名。
            using Ptr = std::shared_ptr<DtlsEnvironment>;
            /// 释放私钥、证书和 SSL_CTX（各自引用计数减一）。
            ~DtlsEnvironment();
            /**
             * @brief 获取单例。
             * @return 单例引用。
             * @warning 首次调用时如果证书生成、SSL_CTX 创建或 fingerprint 计算失败，会抛出 std::runtime_error。
             */
            static DtlsEnvironment& Instance();

        private:
            /// 私有构造：依次准备证书和私钥、创建 SSL_CTX、计算本端 fingerprint。
            DtlsEnvironment();
            /**
             * @brief 生成 ECDSA（prime256v1 曲线）私钥和自签名 X509 证书（版本 v3，有效期前后各约 10 年）。
             * @warning 任一步失败都会释放已分配的资源并抛出 std::runtime_error。
             */
            void GenerateCertificateAndPrivateKey();
            /**
             * @brief 从已有的 SSL_CTX 中读取证书和私钥并增加引用计数，即复用 zl 通过 SSL_Initor 加载的服务器证书作为 DTLS 证书。
             * @param ctx SSL_Initor 中默认服务器 vhost 的 SSL_CTX，可能没有加载任何证书。
             * @return 证书和私钥都读取成功返回 true；任一缺失返回 false，由调用方改为生成自签名证书。
             */
            bool ReadCertificateAndPrivateKeyFromContext(SSL_CTX *ctx);
            /**
             * @brief 创建所有 DtlsTransport 共享的 SSL_CTX：加载证书私钥、要求对端证书、设置加密套件、ECDH 和 use_srtp 扩展。
             * @warning 失败时释放 sslCtx 并抛出 std::runtime_error。
             */
            void CreateSslCtx();
            /**
             * @brief 用 SHA-1/224/256/384/512 分别计算本端证书的 fingerprint，结果存入 localFingerprints，
             *        供生成 SDP 的 a=fingerprint 使用。
             * @warning X509_digest() 失败时抛出 std::runtime_error。
             */
            void GenerateFingerprints();

        public:
            X509* certificate{ nullptr };  ///< 本端证书（复用的服务器证书或自生成的自签名证书），本对象持有一个引用
            EVP_PKEY* privateKey{ nullptr }; ///< 与 certificate 匹配的私钥，本对象持有一个引用
            SSL_CTX* sslCtx{ nullptr };    ///< 所有 DtlsTransport 共享的 DTLS SSL_CTX（DTLS_method()），每个连接用它 SSL_new() 出自己的 SSL
            std::vector<Fingerprint> localFingerprints; ///< 本端证书在各哈希算法下的 fingerprint，顺序与 string2FingerprintAlgorithm 的遍历顺序一致
        };

    public:
        /**
         * @brief DtlsTransport 的事件回调接口，由上层（zl 中为 WebRtcTransport）实现。
         *
         * 所有回调都在 DtlsTransport 的调用线程（即所属 EventPoller 线程）中同步触发，
         * 触发点位于 Run()、ProcessDtlsData()、SendApplicationData()、SetRemoteFingerprint() 及 DTLS 重传定时器内部。
         * DtlsTransport 只保存 Listener 的裸指针，不负责其生命周期。
         */
        class Listener
        {
        public:
            /**
             * @brief Run() 开始握手时触发，状态已切换为 CONNECTING。
             * @param dtlsTransport 触发回调的 DtlsTransport。
             * @note 在 zl 中，SrtpSession 要到 OnDtlsTransportConnected() 才创建，
             *       因此此阶段收到的 SRTP/SRTCP 包会被 WebRtcTransport 丢弃。
             */
            // DTLS is in the process of negotiating a secure connection. Incoming
            // media can flow through.
            // NOTE: The caller MUST NOT call any method during this callback.
            virtual void OnDtlsTransportConnecting(const RTC::DtlsTransport* dtlsTransport) = 0;
            /**
             * @brief DTLS 握手完成、对端 fingerprint 校验通过、SRTP 密钥导出成功时触发，状态已切换为 CONNECTED。
             * @param dtlsTransport 触发回调的 DtlsTransport。
             * @param srtpCryptoSuite 通过 use_srtp 扩展协商出的 SRTP 加密套件。
             * @param srtpLocalKey 本端 SRTP master key + salt（key 在前、salt 在后），用于加密本端发出的包。
             * @param srtpLocalKeyLen srtpLocalKey 的字节数（AES_CM_* 为 30，AES-128-GCM 为 28，AES-256-GCM 为 44）。
             * @param srtpRemoteKey 对端 SRTP master key + salt，用于解密对端发来的包。
             * @param srtpRemoteKeyLen srtpRemoteKey 的字节数，与 srtpLocalKeyLen 相同。
             * @param remoteCert 对端证书的 PEM 文本。
             * @warning srtpLocalKey/srtpRemoteKey 指向的缓冲区在回调返回后立即被 delete[]，实现方不能保存指针，
             *          需要的话必须在回调内拷贝或直接用它们创建 SrtpSession。
             */
            // DTLS has completed negotiation of a secure connection (including DTLS-SRTP
            // and remote fingerprint verification). Outgoing media can now flow through.
            // NOTE: The caller MUST NOT call any method during this callback.
            virtual void OnDtlsTransportConnected(
              const RTC::DtlsTransport* dtlsTransport,
              RTC::SrtpSession::CryptoSuite srtpCryptoSuite,
              uint8_t* srtpLocalKey,
              size_t srtpLocalKeyLen,
              uint8_t* srtpRemoteKey,
              size_t srtpRemoteKeyLen,
              std::string& remoteCert) = 0;
            /**
             * @brief DTLS 连接失败时触发，状态已切换为 FAILED（触发前已调用 Reset()）。
             * @param dtlsTransport 触发回调的 DtlsTransport。
             * @note 失败原因包括：握手中出现 SSL_ERROR_SSL/SSL_ERROR_SYSCALL 或收到 alert、对端 fingerprint 不匹配、
             *       未协商出 SRTP profile、重传超时过大（大于等于 30 秒）。zl 中 WebRtcTransport 收到后会关闭整个连接。
             */
            // The DTLS connection has been closed as the result of an error (such as a
            // DTLS alert or a failure to validate the remote fingerprint).
            virtual void OnDtlsTransportFailed(const RTC::DtlsTransport* dtlsTransport) = 0;
            /**
             * @brief 已连接（CONNECTED）的 DTLS 被关闭时触发，状态已切换为 CLOSED（触发前已调用 Reset()）。
             * @param dtlsTransport 触发回调的 DtlsTransport。
             * @note 除收到对端 close_notify 外，CONNECTED 状态下出现致命 SSL 错误也会走这个回调。
             */
            // The DTLS connection has been closed due to receipt of a close_notify alert.
            virtual void OnDtlsTransportClosed(const RTC::DtlsTransport* dtlsTransport) = 0;
            /**
             * @brief OpenSSL 生成了需要发给对端的 DTLS 数据（握手消息、重传、alert、加密后的应用数据）。
             * @param dtlsTransport 触发回调的 DtlsTransport。
             * @param data 待发送数据，可能包含多个连续的 DTLS 记录（record）。单条记录受 DtlsMtu（1350 字节）约束，
             *             但一次回调的总长度可能超过 MTU，上层需要按记录拆分成多个 UDP 包发送
             *             （zl 的 WebRtcTransport::OnDtlsTransportSendData 按 DTLS 记录头的 length 字段逐条发送）。
             * @param len data 的字节数。
             * @note data 指向 OpenSSL 内存 BIO 的内部缓冲区，回调返回后会被清空，实现方必须在回调内同步发送或拷贝。
             */
            // Need to send DTLS data to the peer.
            virtual void OnDtlsTransportSendData(
              const RTC::DtlsTransport* dtlsTransport, const uint8_t* data, size_t len) = 0;
            /**
             * @brief 收到对端经 DTLS 加密的应用数据（WebRTC 中为 DataChannel 的 SCTP 包）。
             * @param dtlsTransport 触发回调的 DtlsTransport。
             * @param data 解密后的应用数据，指向 DtlsTransport 内部的 sslReadBuffer，回调返回后可能被覆盖。
             * @param len data 的字节数，不超过 SslReadBufferSize（2000）。
             * @note 只在握手完成后才会回调；握手完成前收到的应用数据会被丢弃。
             */
            // DTLS application data received.
            virtual void OnDtlsTransportApplicationDataReceived(
              const RTC::DtlsTransport* dtlsTransport, const uint8_t* data, size_t len) = 0;
        };

    public:
        /**
         * @brief 把 SDP/信令中的角色字符串解析为 Role。
         * @param role "auto"、"client" 或 "server"（区分大小写）。
         * @return 对应的 Role；无法识别时返回 Role::NONE。
         * @note 目前 zl 中没有调用方，DTLS 角色由 WebRtcTransport 根据 a=setup 直接决定。
         */
        static Role StringToRole(const std::string& role)
        {
            auto it = DtlsTransport::string2Role.find(role);

            if (it != DtlsTransport::string2Role.end())
                return it->second;
            else
                return DtlsTransport::Role::NONE;
        }
        /**
         * @brief 把 SDP a=fingerprint 中的算法名解析为 FingerprintAlgorithm。
         * @param fingerprint 算法名，如 "sha-256"（小写、精确匹配，"SHA-256" 无法识别）。
         * @return 对应的算法；无法识别时返回 FingerprintAlgorithm::NONE。
         */
        static FingerprintAlgorithm GetFingerprintAlgorithm(const std::string& fingerprint)
        {
            auto it = DtlsTransport::string2FingerprintAlgorithm.find(fingerprint);

            if (it != DtlsTransport::string2FingerprintAlgorithm.end())
                return it->second;
            else
                return DtlsTransport::FingerprintAlgorithm::NONE;
        }
        /**
         * @brief 获取哈希算法对应的 SDP 算法名（如 SHA256 返回 "sha-256"）。
         * @param fingerprint 哈希算法，必须是 SHA1 到 SHA512 之一。
         * @return 指向静态映射表中字符串的引用。
         * @warning 没有做查找失败检查：传入 FingerprintAlgorithm::NONE 等不在表中的值时会解引用 end()，属于未定义行为。
         */
        static std::string& GetFingerprintAlgorithmString(FingerprintAlgorithm fingerprint)
        {
            auto it = DtlsTransport::fingerprintAlgorithm2String.find(fingerprint);

            return it->second;
        }
        /**
         * @brief 根据首字节粗略判断一个 UDP 包是否为 DTLS 记录。
         * @param data 包起始地址。
         * @param len 包长度（字节）。
         * @return 长度至少 13 字节（DTLS 记录头长度）且首字节在 [20, 63] 区间时返回 true。
         * @note 首字节区间来自 RFC 7983（由注释中的 rfc5764-mux-fixes 草案发布而来）：
         *       0~3 为 STUN，20~63 为 DTLS，128~191 为 RTP/RTCP。
         *       zl 中 WebRtcTransport 使用的是自己的 isDtls()，本函数目前没有调用方。
         */
        static bool IsDtls(const uint8_t* data, size_t len)
        {
            // clang-format off
            return (
                // Minimum DTLS record length is 13 bytes.
                (len >= 13) &&
                // DOC: https://tools.ietf.org/html/draft-ietf-avtcore-rfc5764-mux-fixes
                (data[0] > 19 && data[0] < 64)
            );
            // clang-format on
        }

    private:
        static std::map<std::string, Role> string2Role; ///< 角色字符串到 Role 的映射："auto"、"client"、"server"
        static std::map<std::string, FingerprintAlgorithm> string2FingerprintAlgorithm; ///< SDP 算法名（"sha-1" 到 "sha-512"）到哈希算法的映射，也决定 GenerateFingerprints() 计算哪些算法
        static std::map<FingerprintAlgorithm, std::string> fingerprintAlgorithm2String; ///< 哈希算法到 SDP 算法名的反向映射
        static std::vector<SrtpCryptoSuiteMapEntry> srtpCryptoSuites; ///< 本端支持的 SRTP profile 列表，顺序即 use_srtp 扩展中的优先级（GCM 优先）

    public:
        /**
         * @brief 创建 DTLS 传输：基于全局 SSL_CTX 创建 SSL 对象，并绑定一对内存 BIO、设置 MTU 和重传定时器回调。
         * @param poller 所属的 EventPoller，DTLS 重传定时器在其上运行。
         * @param listener 事件回调接收者（WebRtcTransport），只保存裸指针，调用方需保证其生命周期长于本对象。
         * @warning 首次创建时会初始化 DtlsEnvironment 单例；SSL/BIO 创建失败时抛出 std::runtime_error。
         *          构造完成后状态为 NEW，需调用 Run() 才开始握手。
         */
        DtlsTransport(toolkit::EventPoller::Ptr poller, Listener* listener);
        /**
         * @brief 销毁 DTLS 传输。
         *
         * 若仍处于 CONNECTING/CONNECTED，会先调用 SSL_shutdown() 生成 close_notify alert，
         * 并通过 Listener::OnDtlsTransportSendData() 发给对端；随后释放 SSL（连带释放两个 BIO）并停止重传定时器。
         */
        ~DtlsTransport();

    public:
        /// 以 MS_DUMP（trace 级日志）输出当前状态、角色和握手是否完成，用于调试。
        void Dump() const;
        /**
         * @brief 以指定角色启动 DTLS 握手。
         * @param localRole 本端角色，只能是 Role::CLIENT 或 Role::SERVER。
         *        CLIENT 会立即发送 ClientHello 并启动重传定时器；SERVER 只进入 accept 状态，等待对端的 ClientHello。
         * @note 与当前角色相同时只打错误日志、直接返回；角色变化时先 Reset() 再重新握手。
         *       调用后状态变为 CONNECTING，并同步触发 Listener::OnDtlsTransportConnecting()。
         */
        void Run(Role localRole);
        /**
         * @brief 获取本端证书在所有支持算法下的 fingerprint，用于生成本端 SDP 的 a=fingerprint。
         * @return DtlsEnvironment 单例中 fingerprint 列表的引用（全局共享，调用方不应修改）。
         */
        std::vector<Fingerprint>& GetLocalFingerprints() const
        {
            return env->localFingerprints;
        }
        /**
         * @brief 设置从对端 SDP 中解析出的 fingerprint，握手完成后用它校验对端证书。
         * @param fingerprint 对端 fingerprint，algorithm 不能为 NONE。
         * @return 若握手尚未完成，只保存并返回 true；若握手已完成但还未 CONNECTED（先握手、后拿到 SDP 的情况），
         *         会立即执行 ProcessHandshake()（校验 fingerprint 并导出 SRTP 密钥），返回其结果。
         */
        bool SetRemoteFingerprint(Fingerprint fingerprint);
        /**
         * @brief 处理从网络收到的一个 DTLS 包（握手消息、alert 或加密的应用数据）。
         * @param data 收到的 DTLS 数据。
         * @param len 数据长度（字节）。
         * @note 非运行状态（NEW/FAILED/CLOSED）时直接忽略。处理过程中可能同步触发
         *       OnDtlsTransportSendData、OnDtlsTransportConnected、OnDtlsTransportFailed、
         *       OnDtlsTransportClosed、OnDtlsTransportApplicationDataReceived 等回调。
         */
        void ProcessDtlsData(const uint8_t* data, size_t len);
        /// @brief 获取当前 DTLS 状态。 @return 当前状态。
        DtlsState GetState() const
        {
            return this->state;
        }
        /// @brief 获取本端 DTLS 角色。 @return Run() 设置的角色；未运行或 Reset() 后为 Role::NONE。
        Role GetLocalRole() const
        {
            return this->localRole;
        }
        /**
         * @brief 通过 DTLS 加密发送应用数据（DataChannel 的 SCTP 包）。
         * @param data 明文应用数据。
         * @param len 数据长度（字节），为 0 时忽略。
         * @note 只有 CONNECTED 状态才会发送，否则打印警告并丢弃。加密后的记录经 OnDtlsTransportSendData() 发出。
         */
        void SendApplicationData(const uint8_t* data, size_t len);

    private:
        /**
         * @brief 判断 DTLS 是否处于运行中（CONNECTING 或 CONNECTED）。
         * @return 运行中返回 true；NEW、FAILED、CLOSED 返回 false。
         */
        bool IsRunning() const
        {
            switch (this->state)
            {
                case DtlsState::NEW:
                    return false;
                case DtlsState::CONNECTING:
                case DtlsState::CONNECTED:
                    return true;
                case DtlsState::FAILED:
                case DtlsState::CLOSED:
                    return false;
            }

            // Make GCC 4.9 happy.
            return false;
        }
        /**
         * @brief 重置 SSL 会话，使其可以重新握手（不通知 Listener，也不向对端发送 close_notify）。
         *
         * 停止重传定时器，调用 SSL_shutdown() + SSL_clear()，并把状态、角色、握手标志恢复为初始值。
         * 非运行状态下直接返回。调用方随后通常会把状态改成 FAILED/CLOSED 并通知 Listener。
         */
        void Reset();
        /**
         * @brief 检查 SSL_read/SSL_write 等调用后的 SSL 状态，处理握手完成和连接关闭/失败。
         * @param returnCode 上一次 SSL_* 调用的返回值，用于 SSL_get_error()。
         * @return 连接仍可用返回 true；连接已关闭或失败（已 Reset 并通知 Listener）返回 false，调用方应立即返回。
         */
        bool CheckStatus(int returnCode);
        /**
         * @brief 把 OpenSSL 写入 sslBioToNetwork 的所有待发数据一次性交给 Listener::OnDtlsTransportSendData()，然后清空该 BIO。
         */
        void SendPendingOutgoingDtlsData();
        /**
         * @brief 根据 OpenSSL 计算的 DTLS 重传超时（DTLSv1_get_timeout）重建重传定时器。
         * @return 正常返回 true；超时值大于等于 30 秒时视为失败，Reset 并通知 OnDtlsTransportFailed 后返回 false。
         * @note 只能在 CONNECTING/CONNECTED 状态调用。OpenSSL 没有挂起的超时时不改动现有定时器。
         */
        bool SetTimeout();
        /**
         * @brief 握手完成后的处理：校验对端 fingerprint、获取协商出的 SRTP profile 并导出 SRTP 密钥。
         * @return 全部成功（状态变为 CONNECTED 并已触发 OnDtlsTransportConnected）返回 true；
         *         fingerprint 不匹配或未协商出 SRTP profile 时 Reset、置 FAILED、通知 OnDtlsTransportFailed 后返回 false。
         * @note 调用前提：handshakeDone 为 true 且已设置 remoteFingerprint。
         */
        bool ProcessHandshake();
        /**
         * @brief 用 remoteFingerprint 指定的哈希算法计算对端证书摘要，与信令中给出的 fingerprint 字符串比较（RFC 8122）。
         * @return 一致返回 true，并把对端证书的 PEM 文本保存到 remoteCert；对端未提供证书、计算失败或不一致时返回 false。
         */
        bool CheckRemoteFingerprint();
        /**
         * @brief 按 RFC 5764 第 4.2 节从 DTLS 会话导出 SRTP 密钥材料，拆分出本端/对端的 master key 与 salt，
         *        把状态置为 CONNECTED 并通过 OnDtlsTransportConnected() 交给上层。
         * @param srtpCryptoSuite 协商出的 SRTP 加密套件，决定 key/salt 长度。
         */
        void ExtractSrtpKeys(RTC::SrtpSession::CryptoSuite srtpCryptoSuite);
        /**
         * @brief 读取 use_srtp 扩展最终选定的 SRTP profile（SSL_get_selected_srtp_profile），转换为 CryptoSuite。
         * @return 协商出的套件；对端不支持 use_srtp 或没有共同的 profile 时返回 CryptoSuite::NONE。
         */
        RTC::SrtpSession::CryptoSuite GetNegotiatedSrtpCryptoSuite();

    private:
        /**
         * @brief OpenSSL 状态信息回调（由 SSL_CTX_set_info_callback 注册的 lambda 转发而来）。
         * @param where OpenSSL 事件位掩码（SSL_CB_LOOP、SSL_CB_ALERT、SSL_CB_HANDSHAKE_DONE 等）。
         * @param ret 事件附带值：alert 事件时为 alert 类型和描述，SSL_CB_EXIT 时为返回码。
         * @note 主要用于打印调试日志；收到 SSL_CB_HANDSHAKE_DONE 时设置 handshakeDoneNow，由 CheckStatus() 后续处理。
         */
        void OnSslInfo(int where, int ret);
        /**
         * @brief DTLS 重传定时器到期回调：让 OpenSSL 重传上一个 flight（DTLSv1_handle_timeout），发送数据并重新设置定时器。
         * @note 握手已完成时直接返回（规避 OpenSSL issue 7998）。
         */
        void OnTimer();

    private:
        DtlsEnvironment::Ptr env; ///< 全局 DTLS 环境（证书、SSL_CTX、本端 fingerprint）的引用，保证本对象存活期间 SSL_CTX 不被释放
        toolkit::EventPoller::Ptr poller; ///< 所属 EventPoller，用于创建 DTLS 重传定时器
        /// 事件回调接收者（WebRtcTransport），只保存裸指针，不负责生命周期。
        // Passed by argument.
        Listener* listener{ nullptr };
        /// 本连接的 OpenSSL SSL 对象，由 SSL_new(env->sslCtx) 创建；SSL_free() 时会连带释放下面两个 BIO。
        // Allocated by this.
        SSL* ssl{ nullptr };
        /// 网络输入方向的内存 BIO：ProcessDtlsData() 把收到的 DTLS 数据写进来，SSL 从中读取。
        BIO* sslBioFromNetwork{ nullptr }; // The BIO from which ssl reads.
        /// 网络输出方向的内存 BIO：SSL 把待发的 DTLS 记录写进来，SendPendingOutgoingDtlsData() 取出发送后清空。
        BIO* sslBioToNetwork{ nullptr };   // The BIO in which ssl writes.
        toolkit::Timer::Ptr timer; ///< DTLS 握手重传定时器（运行在 poller 上）；置为 nullptr 即取消。握手完成、Reset 或析构时清除
        // Others.
        DtlsState state{ DtlsState::NEW }; ///< 当前 DTLS 状态
        Role localRole{ Role::NONE }; ///< 本端 DTLS 角色，由 Run() 设置，Reset() 后恢复为 NONE
        Fingerprint remoteFingerprint; ///< 从对端 SDP 获取的 fingerprint，algorithm 为 NONE 表示尚未设置
        bool handshakeDone{ false }; ///< DTLS 握手是否已完成（不代表 fingerprint 已校验通过）
        bool handshakeDoneNow{ false }; ///< 本次 SSL 调用中刚刚完成握手的一次性标志：OnSslInfo() 置位，CheckStatus() 处理后清零
        std::string remoteCert; ///< 对端证书的 PEM 文本，fingerprint 校验通过后填充，随 OnDtlsTransportConnected() 传给上层
        /// SSL_read() 接收缓冲区大小（字节），即单次能读出的应用数据上限；取 2000，大于 DtlsMtu（1350），足以容纳单个 DTLS 记录解密后的数据。
        //最大不超过mtu
        static constexpr int SslReadBufferSize{ 2000 };
        uint8_t sslReadBuffer[SslReadBufferSize]; ///< SSL_read() 解密出的应用数据缓冲区，回调 OnDtlsTransportApplicationDataReceived() 时直接传出其指针
};
} // namespace RTC

#endif
