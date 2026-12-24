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

#ifndef MS_RTC_SRTP_SESSION_HPP
#define MS_RTC_SRTP_SESSION_HPP

/**
 * @file SrtpSession.hpp
 * @brief SRTP/SRTCP 会话封装：基于 libsrtp2 对 RTP/RTCP 包做原地加解密。
 *
 * 移植自 mediasoup（见 webrtc/readme.md），zl 做过裁剪。主要协议依据：
 * - RFC 3711：SRTP/SRTCP（AES-CM + HMAC-SHA1 认证、重放保护）；
 * - RFC 7714：SRTP 的 AES-GCM（AEAD）模式；
 * - RFC 5764：DTLS-SRTP，SRTP 主密钥由 DTLS 握手导出。
 *
 * 与其它文件的配合：
 * - DtlsTransport 握手成功后，通过 Listener::OnDtlsTransportConnected() 回调交出协商出的
 *   CryptoSuite 以及本端、对端的 master key + salt；
 * - WebRtcTransport::OnDtlsTransportConnected() 据此创建两个 SrtpSession：
 *   OUTBOUND（本端密钥，用于加密发出的 RTP/RTCP）和 INBOUND（对端密钥，用于解密收到的 SRTP/SRTCP）；
 * - libsrtp 的全局初始化与反初始化由 SrtpSession.cpp 中的 DepLibSRTP 单例负责。
 */

#include "Util/Byte.hpp"

#include <memory>

/// libsrtp 会话句柄的前置声明（与 srtp2/srtp.h 中的定义一致），避免在头文件里引入 libsrtp 头文件。
typedef struct srtp_ctx_t_ *srtp_t;

namespace RTC {

/// libsrtp 全局初始化单例（定义在 SrtpSession.cpp），SrtpSession 持有其 shared_ptr 以保证生命周期。
class DepLibSRTP;

/**
 * @brief 单方向的 SRTP 会话，封装一个 libsrtp 的 srtp_t 上下文。
 *
 * - 职责：用 DTLS-SRTP 导出的 master key/salt 创建 libsrtp 会话，对 RTP/RTCP 做原地加密（protect）
 *   或对 SRTP/SRTCP 做原地解密与认证（unprotect）。
 * - 方向：一个实例只处理一个方向。Type::OUTBOUND 只用于 EncryptRtp/EncryptRtcp，
 *   Type::INBOUND 只用于 DecryptSrtp/DecryptSrtcp。会话策略使用通配 SSRC（ssrc_any_outbound/ssrc_any_inbound），
 *   遇到新的 SSRC 时由 libsrtp 按模板自动创建对应的 stream，无需提前登记 SSRC。
 * - 生命周期：由 WebRtcTransport 在 DTLS 连接成功回调里创建（_srtp_session_send/_srtp_session_recv），
 *   通过 shared_ptr 持有，随 WebRtcTransport 一起释放；析构时调用 srtp_dealloc() 释放 libsrtp 会话。
 * - 线程模型：内部无锁，不是线程安全的；只应在所属 WebRtcTransport 的 EventPoller 线程中使用。
 */
class SrtpSession {
public:
    /// 智能指针别名，WebRtcTransport 通过它持有收、发两个会话。
    using Ptr = std::shared_ptr<SrtpSession>;
    /**
     * @brief SRTP 加密套件（SRTP protection profile），由 DTLS use_srtp 扩展协商得出。
     *
     * 与 OpenSSL 中 profile 名称的对应关系见 DtlsTransport.cpp 中的 srtpCryptoSuites 表。
     * 构造函数要求传入的 keyLen 等于该套件的 master key + master salt 总长度。
     */
    enum class CryptoSuite {
        NONE = 0,                    ///< 未协商出套件（无效值），DtlsTransport 用它表示协商失败
        AES_CM_128_HMAC_SHA1_80 = 1, ///< SRTP_AES128_CM_SHA1_80（RFC 5764）：AES-128 计数器模式 + 80 bit HMAC-SHA1 认证标签；master key 16 字节 + salt 14 字节
        AES_CM_128_HMAC_SHA1_32,     ///< SRTP_AES128_CM_SHA1_32（RFC 5764）：同上但 RTP 认证标签截短为 32 bit；SRTCP 仍使用 80 bit 标签
        AEAD_AES_256_GCM,            ///< SRTP_AEAD_AES_256_GCM（RFC 7714）：AES-256-GCM，16 字节认证标签；master key 32 字节 + salt 12 字节
        AEAD_AES_128_GCM             ///< SRTP_AEAD_AES_128_GCM（RFC 7714）：AES-128-GCM，16 字节认证标签；master key 16 字节 + salt 12 字节
    };

public:
    /// 会话方向，决定 libsrtp 策略中通配 SSRC 的类型。
    enum class Type { INBOUND = 1, OUTBOUND }; ///< INBOUND：接收方向，解密对端发来的 SRTP/SRTCP（ssrc_any_inbound）；OUTBOUND：发送方向，加密本端发出的 RTP/RTCP（ssrc_any_outbound）

public:
    /**
     * @brief 创建 libsrtp 会话。
     * @param type 会话方向，INBOUND 用对端密钥，OUTBOUND 用本端密钥。
     * @param cryptoSuite DTLS 协商出的 SRTP 加密套件，不能是 CryptoSuite::NONE。
     * @param key master key 与 master salt 拼接后的密钥材料（key 在前、salt 在后）。
     *            libsrtp 在 srtp_create() 内部完成密钥派生，构造返回后调用方即可释放该缓冲区。
     * @param keyLen key 的字节数，必须等于套件要求的 key+salt 长度
     *               （AES_CM_* 为 30，AEAD_AES_128_GCM 为 28，AEAD_AES_256_GCM 为 44）。
     * @warning cryptoSuite 非法时调用 MS_ABORT 直接终止进程；srtp_create() 失败时抛出 std::runtime_error。
     *          keyLen 不匹配时 MS_ASSERT 也会抛出 std::runtime_error（见 logger.h）。
     */
    SrtpSession(Type type, CryptoSuite cryptoSuite, uint8_t *key, size_t keyLen);
    /**
     * @brief 释放 libsrtp 会话（srtp_dealloc）。
     * @warning srtp_dealloc() 失败时调用 MS_ABORT 终止进程。
     */
    ~SrtpSession();

public:
    /**
     * @brief 将明文 RTP 包原地加密为 SRTP 包（srtp_protect，RFC 3711 第 3 节）。
     * @param data RTP 包起始地址。加密在原缓冲区内完成，认证标签追加在包尾。
     * @param len 输入为 RTP 包长度（字节）；成功时更新为 SRTP 包长度（会变长）。
     * @return 成功返回 true；失败打印 warning 日志并返回 false，此时 *len 的值未定义。
     * @warning 调用方必须保证 data 之后至少还有 SRTP_MAX_TRAILER_LEN 字节可写空间，
     *          否则会越界写（WebRtcTransport::sendRtpPacket 按 len + SRTP_MAX_TRAILER_LEN 分配缓冲区）。
     * @note 仅用于 OUTBOUND 会话。
     */
    bool EncryptRtp(uint8_t *data, int *len);
    /**
     * @brief 将 SRTP 包原地解密并校验认证标签（srtp_unprotect），得到明文 RTP 包。
     * @param data SRTP 包起始地址，解密结果写回原缓冲区。
     * @param len 输入为 SRTP 包长度；成功时更新为去掉认证标签后的 RTP 包长度（会变短）。
     * @return 成功返回 true；认证失败、重放检测失败等情况打印 warning 日志并返回 false，调用方应丢弃该包。
     * @note 仅用于 INBOUND 会话。
     */
    bool DecryptSrtp(uint8_t *data, int *len);
    /**
     * @brief 将明文 RTCP 包（或复合包）原地加密为 SRTCP 包（srtp_protect_rtcp）。
     * @param data RTCP 包起始地址。
     * @param len 输入为 RTCP 包长度；成功时更新为 SRTCP 包长度（追加 SRTCP index 和认证标签，会变长）。
     * @return 成功返回 true；失败打印 warning 日志并返回 false。
     * @warning 与 EncryptRtp 一样，调用方必须预留 SRTP_MAX_TRAILER_LEN 字节的尾部空间。
     * @note 仅用于 OUTBOUND 会话。
     */
    bool EncryptRtcp(uint8_t *data, int *len);
    /**
     * @brief 将 SRTCP 包原地解密并校验认证标签（srtp_unprotect_rtcp），得到明文 RTCP 包。
     * @param data SRTCP 包起始地址。
     * @param len 输入为 SRTCP 包长度；成功时更新为明文 RTCP 包长度（会变短）。
     * @return 成功返回 true；失败打印 warning 日志并返回 false，调用方应丢弃该包。
     * @note 仅用于 INBOUND 会话。
     */
    bool DecryptSrtcp(uint8_t *data, int *len);
    /**
     * @brief 从会话中移除某个 SSRC 对应的 stream（srtp_remove_stream），释放它的密钥流状态和重放窗口。
     * @param ssrc 主机字节序的 SSRC，函数内部转换为 libsrtp 要求的网络字节序。
     * @note 返回值被忽略，SSRC 不存在时静默失败。目前 zl 中没有调用方。
     */
    void RemoveStream(uint32_t ssrc);

private:
    // Allocated by this.
    srtp_t session { nullptr };        ///< libsrtp 会话句柄，构造时由 srtp_create() 分配，析构时由 srtp_dealloc() 释放
    std::shared_ptr<DepLibSRTP> _env;  ///< 持有 libsrtp 全局环境单例的引用，确保所有会话释放前不会执行 srtp_shutdown()
};

} // namespace RTC

#endif
