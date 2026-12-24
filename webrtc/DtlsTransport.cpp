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

/**
 * @file DtlsTransport.cpp
 * @brief DtlsTransport 及其全局环境 DtlsEnvironment 的实现，接口与协议说明见 DtlsTransport.hpp。
 *
 * 本文件额外包含：OpenSSL 错误日志宏、证书校验与 DTLS 重传超时的 OpenSSL 回调、
 * SRTP 主密钥长度常量，以及角色、fingerprint 算法、SRTP profile 的静态映射表。
 */

/// mediasoup 日志宏使用的类名标识；zl 的 logger.h 适配层不会用到它，仅为保持与 mediasoup 源码一致。
#define MS_CLASS "RTC::DtlsTransport"
// #define MS_LOG_DEV_LEVEL 3

#include "DtlsTransport.hpp"
#include "logger.h"
#include <openssl/asn1.h>
#include <openssl/bn.h>
#include <openssl/err.h>
#include <openssl/evp.h>
#include <openssl/rsa.h>
#include <cstdio>  // std::sprintf(), std::fopen()
#include <cstring> // std::memcpy(), std::strcmp()
#include "Util/util.h"
#include "Util/SSLBox.h"
#include "Util/SSLUtil.h"

using namespace std;
using namespace toolkit;

/**
 * @brief 打印 OpenSSL 错误日志。
 *
 * 若 OpenSSL 线程本地错误队列为空，只打印 desc；否则逐条取出（ERR_get_error）并打印队列中的所有错误，
 * 最后清空错误队列，避免残留错误影响同一线程后续的 SSL_get_error() 判断。
 * @param desc 出错位置的描述字符串（C 字符串）。
 */
#define LOG_OPENSSL_ERROR(desc)                                                                    \
    do                                                                                               \
    {                                                                                                \
        if (ERR_peek_error() == 0)                                                                     \
            MS_ERROR("OpenSSL error [desc:'%s']", desc);                                                 \
        else                                                                                           \
        {                                                                                              \
            int64_t err;                                                                                 \
            while ((err = ERR_get_error()) != 0)                                                         \
            {                                                                                            \
                MS_ERROR("OpenSSL error [desc:'%s', error:'%s']", desc, ERR_error_string(err, nullptr));   \
            }                                                                                            \
            ERR_clear_error();                                                                           \
        }                                                                                              \
    } while (false)

/* Static methods for OpenSSL callbacks. */

/**
 * @brief 对端证书校验回调（通过 SSL_CTX_set_verify 注册）。
 *
 * WebRTC 中双方使用自签名证书，无法也无需通过 CA 证书链校验，因此这里无条件放行；
 * 真正的身份校验在握手完成后由 DtlsTransport::CheckRemoteFingerprint() 比对 SDP 中的 a=fingerprint 完成。
 * @param preverifyOk OpenSSL 内置校验结果（未使用）。
 * @param ctx 证书校验上下文（未使用）。
 * @return 始终返回 1，表示校验通过。
 */
inline static int onSslCertificateVerify(int /*preverifyOk*/, X509_STORE_CTX* /*ctx*/)
{
    MS_TRACE();

    // Always valid since DTLS certificates are self-signed.
    return 1;
}

/**
 * @brief DTLS 重传超时计算回调（通过 DTLS_set_timer_cb 注册），替代 OpenSSL 默认的"初始 1 秒、逐次翻倍"策略。
 *
 * - 首次启动定时器时 OpenSSL 传入 0，返回 100 ms，以加快丢包时的握手重传；
 * - 之后每次超时重传时传入当前超时值：小于 4 秒则翻倍，大于等于 4 秒则固定为 4 秒。
 *   因此实际序列为 0.1、0.2、0.4、0.8、1.6、3.2、6.4 秒，之后一直是 4 秒
 *   （3.2 秒翻倍后的 6.4 秒会超过 4 秒上限一次）。
 * @param ssl 对应的 SSL 对象（未使用）。
 * @param timerUs 当前超时时长，单位微秒；0 表示首次设置。
 * @return 新的超时时长，单位微秒。
 */
inline static unsigned int onSslDtlsTimer(SSL* /*ssl*/, unsigned int timerUs)
{
    if (timerUs == 0)
        return 100000;
    else if (timerUs >= 4000000)
        return 4000000;
    else
        return 2 * timerUs;
}

namespace RTC
{
    /* Static. */

    // clang-format off
    /// DTLS 记录的 MTU（字节）：通过 SSL_set_mtu/DTLS_set_link_mtu 设置，使 OpenSSL 生成的单条 DTLS 记录不超过该值，
    /// 握手消息超长时由 DTLS 自身分片，避免 IP 层分片。1350 相对以太网常见的 1500 字节 MTU 留出了 IP/UDP 头及隧道封装等余量。
    static constexpr int DtlsMtu{ 1350 };
    // AES-HMAC: http://tools.ietf.org/html/rfc3711
    static constexpr size_t SrtpMasterKeyLength{ 16 };  ///< AES_CM_128_HMAC_SHA1_80/32 的 master key 长度（字节）
    static constexpr size_t SrtpMasterSaltLength{ 14 }; ///< AES_CM_128_HMAC_SHA1_80/32 的 master salt 长度（字节）
    static constexpr size_t SrtpMasterLength{ SrtpMasterKeyLength + SrtpMasterSaltLength }; ///< AES-CM 套件 key + salt 总长度：30 字节
    // AES-GCM: http://tools.ietf.org/html/rfc7714
    static constexpr size_t SrtpAesGcm256MasterKeyLength{ 32 };  ///< AEAD_AES_256_GCM 的 master key 长度（字节）
    static constexpr size_t SrtpAesGcm256MasterSaltLength{ 12 }; ///< AEAD_AES_256_GCM 的 master salt 长度（字节）
    static constexpr size_t SrtpAesGcm256MasterLength{ SrtpAesGcm256MasterKeyLength + SrtpAesGcm256MasterSaltLength }; ///< AES-256-GCM 套件 key + salt 总长度：44 字节
    static constexpr size_t SrtpAesGcm128MasterKeyLength{ 16 };  ///< AEAD_AES_128_GCM 的 master key 长度（字节）
    static constexpr size_t SrtpAesGcm128MasterSaltLength{ 12 }; ///< AEAD_AES_128_GCM 的 master salt 长度（字节）
    static constexpr size_t SrtpAesGcm128MasterLength{ SrtpAesGcm128MasterKeyLength + SrtpAesGcm128MasterSaltLength }; ///< AES-128-GCM 套件 key + salt 总长度：28 字节
    // clang-format on

    /* Class variables. */
    // clang-format off
    /// SDP a=fingerprint 算法名到哈希算法的映射。std::map 按 key 字典序遍历，GenerateFingerprints() 依此顺序生成本端 fingerprint。
    std::map<std::string, DtlsTransport::FingerprintAlgorithm> DtlsTransport::string2FingerprintAlgorithm =
    {
        { "sha-1",   DtlsTransport::FingerprintAlgorithm::SHA1   },
        { "sha-224", DtlsTransport::FingerprintAlgorithm::SHA224 },
        { "sha-256", DtlsTransport::FingerprintAlgorithm::SHA256 },
        { "sha-384", DtlsTransport::FingerprintAlgorithm::SHA384 },
        { "sha-512", DtlsTransport::FingerprintAlgorithm::SHA512 }
    };
    /// 哈希算法到 SDP 算法名的反向映射，供 GetFingerprintAlgorithmString() 使用。
    std::map<DtlsTransport::FingerprintAlgorithm, std::string> DtlsTransport::fingerprintAlgorithm2String =
    {
        { DtlsTransport::FingerprintAlgorithm::SHA1,   "sha-1"   },
        { DtlsTransport::FingerprintAlgorithm::SHA224, "sha-224" },
        { DtlsTransport::FingerprintAlgorithm::SHA256, "sha-256" },
        { DtlsTransport::FingerprintAlgorithm::SHA384, "sha-384" },
        { DtlsTransport::FingerprintAlgorithm::SHA512, "sha-512" }
    };
    /// 角色字符串到 Role 的映射，供 StringToRole() 使用。
    std::map<std::string, DtlsTransport::Role> DtlsTransport::string2Role =
    {
        { "auto",   DtlsTransport::Role::AUTO   },
        { "client", DtlsTransport::Role::CLIENT },
        { "server", DtlsTransport::Role::SERVER }
    };
    /**
     * 本端支持的 SRTP protection profile 列表（RFC 5764 use_srtp 扩展）。
     * CreateSslCtx() 按此顺序用冒号拼接后传给 SSL_CTX_set_tlsext_use_srtp()，顺序即本端优先级：
     * AES-GCM 优先，其次 AES-CM + HMAC-SHA1。GetNegotiatedSrtpCryptoSuite() 也用它把 OpenSSL 选中的 profile 名称映射回 CryptoSuite。
     */
    std::vector<DtlsTransport::SrtpCryptoSuiteMapEntry> DtlsTransport::srtpCryptoSuites =
    {
        { RTC::SrtpSession::CryptoSuite::AEAD_AES_256_GCM, "SRTP_AEAD_AES_256_GCM" },
        { RTC::SrtpSession::CryptoSuite::AEAD_AES_128_GCM, "SRTP_AEAD_AES_128_GCM" },
        { RTC::SrtpSession::CryptoSuite::AES_CM_128_HMAC_SHA1_80, "SRTP_AES128_CM_SHA1_80" },
        { RTC::SrtpSession::CryptoSuite::AES_CM_128_HMAC_SHA1_32, "SRTP_AES128_CM_SHA1_32" }
    };
    // clang-format on

    /// 生成 DtlsEnvironment::Instance() 的实现：用 shared_ptr 管理的函数内静态单例（见 ZLToolKit Util/util.h）。
    INSTANCE_IMP(DtlsTransport::DtlsEnvironment);

    /* Class methods. */

    DtlsTransport::DtlsEnvironment::DtlsEnvironment()
    {
        MS_TRACE();

        // 1. 准备证书和私钥：优先从 SSL_Initor 取默认服务器 vhost 的 SSL_CTX（vhost 传空串表示取默认 vhost，
        //    没有默认 vhost 时返回不含证书的空 SSL_CTX），复用其中已加载的证书；取不到时生成 ECDSA 自签名证书。
        // Generate a X509 certificate and private key (unless PEM files are provided).
        auto ssl = toolkit::SSL_Initor::Instance().getSSLCtx("", true);
        if (!ssl || !ReadCertificateAndPrivateKeyFromContext(ssl.get())) {
            GenerateCertificateAndPrivateKey();
        }

        // 2. 创建所有 DtlsTransport 共享的 SSL_CTX。
        // Create a global SSL_CTX.
        CreateSslCtx();

        // 3. 计算本端证书的各算法 fingerprint，供 SDP a=fingerprint 使用。
        // Generate certificate fingerprints.
        GenerateFingerprints();
    }

    DtlsTransport::DtlsEnvironment::~DtlsEnvironment()
    {
        MS_TRACE();

        // 三者都是引用计数对象：证书/私钥被 SSL_CTX 额外引用过，这里只释放本对象持有的那一份引用。

        if (privateKey)
            EVP_PKEY_free(privateKey);
        if (certificate)
            X509_free(certificate);
        if (sslCtx)
            SSL_CTX_free(sslCtx);
    }

    void DtlsTransport::DtlsEnvironment::GenerateCertificateAndPrivateKey()
    {
        MS_TRACE();

        int ret{ 0 };
        EC_KEY* ecKey{ nullptr };
        X509_NAME* certName{ nullptr };
        // 证书的 O 和 CN 字段：固定前缀 "mediasoup" 加一个随机数（rand() 未显式播种，仅用于区分，不涉及安全性）。
        std::string subject =
          std::string("mediasoup") + to_string(rand() % 999999 + 100000);

        // 1. 生成 ECDSA 密钥对：曲线 prime256v1（即 NIST P-256），浏览器普遍支持且握手开销比 RSA 小。
        //    EC_KEY_* 系列接口在 OpenSSL 3.0 中已标记为 deprecated，但仍可使用。
        // Create key with curve.
        ecKey = EC_KEY_new_by_curve_name(NID_X9_62_prime256v1);

        if (!ecKey)
        {
            LOG_OPENSSL_ERROR("EC_KEY_new_by_curve_name() failed");

            goto error;
        }

        // 以"命名曲线"方式编码曲线参数（只写曲线 OID，而不是展开全部参数），保证对端能识别。
        EC_KEY_set_asn1_flag(ecKey, OPENSSL_EC_NAMED_CURVE);

        // NOTE: This can take some time.
        ret = EC_KEY_generate_key(ecKey);

        if (ret == 0)
        {
            LOG_OPENSSL_ERROR("EC_KEY_generate_key() failed");

            goto error;
        }

        // 2. 把 EC 密钥包装成通用的 EVP_PKEY，后续证书签名和 SSL_CTX 都使用 EVP_PKEY。
        // Create a private key object.
        privateKey = EVP_PKEY_new();

        if (!privateKey)
        {
            LOG_OPENSSL_ERROR("EVP_PKEY_new() failed");

            goto error;
        }

        // NOLINTNEXTLINE(cppcoreguidelines-pro-type-cstyle-cast)
        ret = EVP_PKEY_assign_EC_KEY(privateKey, ecKey);

        if (ret == 0)
        {
            LOG_OPENSSL_ERROR("EVP_PKEY_assign_EC_KEY() failed");

            goto error;
        }

        // The EC key now belongs to the private key, so don't clean it up separately.
        ecKey = nullptr;

        // 3. 创建 X509 证书并填写版本、序列号、有效期和公钥。
        // Create the X509 certificate.
        certificate = X509_new();

        if (!certificate)
        {
            LOG_OPENSSL_ERROR("X509_new() failed");

            goto error;
        }

        // Set version 3 (note that 0 means version 1).
        X509_set_version(certificate, 2);

        // Set serial number (avoid default 0).
        ASN1_INTEGER_set(
          X509_get_serialNumber(certificate),
          static_cast<uint64_t>(rand() % 999999 + 100000));

        // 有效期从当前时间前 315360000 秒（365 天 x 10，约 10 年）到之后约 10 年，
        // 起始时间前移，即使对端系统时钟偏慢，证书也不会被视为"尚未生效"。
        // Set valid period.
        X509_gmtime_adj(X509_get_notBefore(certificate), -315360000); // -10 years.
        X509_gmtime_adj(X509_get_notAfter(certificate), 315360000);   // 10 years.

        // Set the public key for the certificate using the key.
        ret = X509_set_pubkey(certificate, privateKey);

        if (ret == 0)
        {
            LOG_OPENSSL_ERROR("X509_set_pubkey() failed");

            goto error;
        }

        // 4. 填写 subject（O、CN 为随机生成的 subject 字符串），并把 issuer 设为相同值（自签名）。
        // Set certificate fields.
        // OpenSSL 3.6+ 声明为 `const X509_NAME *X509_get_subject_name(const X509 *)`，
        // 旧版本返回 `X509_NAME *`；用 const_cast 兼容两种签名（certificate 非 const，去 const 是安全的）。
        certName = const_cast<X509_NAME*>(X509_get_subject_name(certificate));

        if (!certName)
        {
            LOG_OPENSSL_ERROR("X509_get_subject_name() failed");

            goto error;
        }

        X509_NAME_add_entry_by_txt(
          certName, "O", MBSTRING_ASC, reinterpret_cast<const uint8_t*>(subject.c_str()), -1, -1, 0);
        X509_NAME_add_entry_by_txt(
          certName, "CN", MBSTRING_ASC, reinterpret_cast<const uint8_t*>(subject.c_str()), -1, -1, 0);

        // It is self-signed so set the issuer name to be the same as the subject.
        ret = X509_set_issuer_name(certificate, certName);

        if (ret == 0)
        {
            LOG_OPENSSL_ERROR("X509_set_issuer_name() failed");

            goto error;
        }

        // 5. 用自己的私钥签名（摘要算法 SHA-1）。证书只用于计算 fingerprint，对端不做 CA 链校验，
        //    身份认证依赖信令中交换的 a=fingerprint。
        // Sign the certificate with its own private key.
        ret = X509_sign(certificate, privateKey, EVP_sha1());

        if (ret == 0)
        {
            LOG_OPENSSL_ERROR("X509_sign() failed");

            goto error;
        }

        return;

        // 失败路径：释放已分配的资源后抛异常（异常从 DtlsEnvironment 构造函数抛出，析构函数不会执行，
        // 因此这里虽未把成员指针置空，也不会被二次释放）。
    error:

        if (ecKey)
            EC_KEY_free(ecKey);

        if (privateKey)
            EVP_PKEY_free(privateKey); // NOTE: This also frees the EC key.

        if (certificate)
            X509_free(certificate);

        MS_THROW_ERROR("DTLS certificate and private key generation failed");
    }

    bool DtlsTransport::DtlsEnvironment::ReadCertificateAndPrivateKeyFromContext(SSL_CTX *ctx)
    {
        MS_TRACE();
        // 1. 取出 SSL_CTX 当前使用的证书（get0 不增加引用计数），没有证书时返回 false，改用自签名证书。
        certificate = SSL_CTX_get0_certificate(ctx);
        if (!certificate) {
            return false;
        }
        // 增加引用计数，使本对象与 SSL_Initor 的 SSL_CTX 各自独立持有该证书，由 ~DtlsEnvironment() 释放。
        X509_up_ref(certificate);

        // 2. 取出对应的私钥并增加引用计数。
        //    注意：若此处失败返回 false，上面已 up_ref 的 certificate 不会被释放，
        //    随后 GenerateCertificateAndPrivateKey() 会直接覆盖该指针。
        privateKey = SSL_CTX_get0_privatekey(ctx);
        if (!privateKey) {
            return false;
        }
        EVP_PKEY_up_ref(privateKey);
        // 3. 打印证书中的服务器名，便于确认 DTLS 使用的是哪张证书。
        InfoL << "Load webrtc dtls certificate: " << toolkit::SSLUtil::getServerName(certificate);
        return true;
    }

    void DtlsTransport::DtlsEnvironment::CreateSslCtx()
    {
        MS_TRACE();

        std::string dtlsSrtpCryptoSuites; // 冒号分隔的 SRTP profile 列表，传给 use_srtp 扩展
        int ret;

        /* Set the global DTLS context. */

        // 1. 创建 SSL_CTX。DTLS_method() 是版本协商式方法，同一个 SSL_CTX 既可作 client 也可作 server，
        //    角色在每个 SSL 对象上通过 SSL_set_connect_state()/SSL_set_accept_state() 决定（见 Run()）。
        // Both DTLS 1.0 and 1.2 (requires OpenSSL >= 1.1.0).
        sslCtx = SSL_CTX_new(DTLS_method());

        if (!sslCtx)
        {
            LOG_OPENSSL_ERROR("SSL_CTX_new() failed");

            goto error;
        }

        // 2. 加载本端证书和私钥，并检查两者是否匹配。
        ret = SSL_CTX_use_certificate(sslCtx, certificate);

        if (ret == 0)
        {
            LOG_OPENSSL_ERROR("SSL_CTX_use_certificate() failed");

            goto error;
        }

        ret = SSL_CTX_use_PrivateKey(sslCtx, privateKey);

        if (ret == 0)
        {
            LOG_OPENSSL_ERROR("SSL_CTX_use_PrivateKey() failed");

            goto error;
        }

        ret = SSL_CTX_check_private_key(sslCtx);

        if (ret == 0)
        {
            LOG_OPENSSL_ERROR("SSL_CTX_check_private_key() failed");

            goto error;
        }

        // 3. 设置连接选项：
        //    - SSL_OP_CIPHER_SERVER_PREFERENCE：作为 server 时按本端顺序选择加密套件；
        //    - SSL_OP_NO_TICKET：不发放 session ticket（WebRTC 每次都完整握手，不做会话恢复）；
        //    - SSL_OP_SINGLE_ECDH_USE：每次握手都生成新的 ECDH 临时密钥；
        //    - SSL_OP_NO_QUERY_MTU：不向底层 BIO 查询 MTU（内存 BIO 无法提供），改用 SSL_set_mtu() 设置的 DtlsMtu。
        // Set options.
        SSL_CTX_set_options(
          sslCtx,
          SSL_OP_CIPHER_SERVER_PREFERENCE | SSL_OP_NO_TICKET | SSL_OP_SINGLE_ECDH_USE |
            SSL_OP_NO_QUERY_MTU);

        // Don't use sessions cache.
        SSL_CTX_set_session_cache_mode(sslCtx, SSL_SESS_CACHE_OFF);

        // Read always as much into the buffer as possible.
        // NOTE: This is the default for DTLS, but a bug in non latest OpenSSL
        // versions makes this call required.
        SSL_CTX_set_read_ahead(sslCtx, 1);

        // 证书链最大校验深度为 4。
        SSL_CTX_set_verify_depth(sslCtx, 4);

        // 4. 要求对端必须提供证书（作为 server 时也会向 client 发送 CertificateRequest），对端不提供则握手失败。
        //    证书内容在 onSslCertificateVerify() 中无条件放行，真正的校验是握手后的 fingerprint 比对。
        // Require certificate from peer.
        SSL_CTX_set_verify(
          sslCtx, SSL_VERIFY_PEER | SSL_VERIFY_FAIL_IF_NO_PEER_CERT, onSslCertificateVerify);

        // 5. 注册状态信息回调。SSL_CTX 是全局共享的，所以通过 SSL_get_ex_data(ssl, 0) 取回构造函数中
        //    SSL_set_ex_data() 存入的 DtlsTransport 指针，再转发给对应实例的 OnSslInfo()。
        //    该 lambda 无捕获，可隐式转换为 OpenSSL 要求的 C 函数指针。
        // Set SSL info callback.
        SSL_CTX_set_info_callback(sslCtx, [](const SSL* ssl, int where, int ret){
            static_cast<RTC::DtlsTransport*>(SSL_get_ex_data(ssl, 0))->OnSslInfo(where, ret);
        });
        // 6. 设置 DTLS 加密套件列表：在 OpenSSL 默认列表基础上排除无加密（NULL）、匿名认证（aNULL）、
        //    PSK、RC4 等套件，并排除部分 SHA256/SHA384 和 AES256-GCM 套件（沿用 mediasoup 的配置）。
        // Set ciphers.
        ret = SSL_CTX_set_cipher_list(
          sslCtx, "DEFAULT:!NULL:!aNULL:!SHA256:!SHA384:!aECDH:!AESGCM+AES256:!aPSK:!RC4");

        if (ret == 0)
        {
            LOG_OPENSSL_ERROR("SSL_CTX_set_cipher_list() failed");

            goto error;
        }

        // Enable ECDH ciphers.
        // DOC: http://en.wikibooks.org/wiki/OpenSSL/Diffie-Hellman_parameters
        // NOTE: https://code.google.com/p/chromium/issues/detail?id=406458
        // NOTE: https://bugs.ruby-lang.org/issues/12324

        // 7. 自动选择 ECDH 曲线。OpenSSL 1.0.2 需要显式开启；1.1.0 起这是默认行为，该宏不再有实际作用。
        // For OpenSSL >= 1.0.2.
        SSL_CTX_set_ecdh_auto(sslCtx, 1);

        // 8. 配置 use_srtp 扩展（RFC 5764 第 4.1 节）：把 srtpCryptoSuites 中的 profile 名称按优先级用冒号拼接，
        //    例如 "SRTP_AEAD_AES_256_GCM:SRTP_AEAD_AES_128_GCM:SRTP_AES128_CM_SHA1_80:SRTP_AES128_CM_SHA1_32"。
        // Set the "use_srtp" DTLS extension.
        for (auto it = DtlsTransport::srtpCryptoSuites.begin();
             it != DtlsTransport::srtpCryptoSuites.end();
             ++it)
        {
            if (it != DtlsTransport::srtpCryptoSuites.begin())
                dtlsSrtpCryptoSuites += ":";

            SrtpCryptoSuiteMapEntry* cryptoSuiteEntry = std::addressof(*it);
            dtlsSrtpCryptoSuites += cryptoSuiteEntry->name;
        }

        MS_DEBUG_2TAGS(dtls, srtp, "setting SRTP cryptoSuites for DTLS: %s", dtlsSrtpCryptoSuites.c_str());

        // NOTE: This function returns 0 on success.
        ret = SSL_CTX_set_tlsext_use_srtp(sslCtx, dtlsSrtpCryptoSuites.c_str());

        if (ret != 0)
        {
            MS_ERROR(
              "SSL_CTX_set_tlsext_use_srtp() failed when entering '%s'", dtlsSrtpCryptoSuites.c_str());
            LOG_OPENSSL_ERROR("SSL_CTX_set_tlsext_use_srtp() failed");

            goto error;
        }

        return;

        // 失败路径：释放半成品 SSL_CTX 并抛异常，异常从 DtlsEnvironment 构造函数（即首次 Instance()）传出。
    error:

        if (sslCtx)
        {
            SSL_CTX_free(sslCtx);
            sslCtx = nullptr;
        }

        MS_THROW_ERROR("SSL context creation failed");
    }

    void DtlsTransport::DtlsEnvironment::GenerateFingerprints()
    {
        MS_TRACE();

        // 对映射表中的每种算法（sha-1、sha-224、sha-256、sha-384、sha-512）各计算一次本端证书摘要。
        for (auto& kv : DtlsTransport::string2FingerprintAlgorithm)
        {
            const std::string& algorithmString = kv.first;
            FingerprintAlgorithm algorithm     = kv.second;
            uint8_t binaryFingerprint[EVP_MAX_MD_SIZE]; // 二进制摘要，EVP_MAX_MD_SIZE（64）足以容纳 SHA-512
            unsigned int size{ 0 };                     // 实际摘要长度（字节）
            char hexFingerprint[(EVP_MAX_MD_SIZE * 3) + 1]; // 每字节 "XX:" 占 3 个字符，再加结尾 '\0'
            const EVP_MD* hashFunction;
            int ret;

            // 1. 选择哈希函数。
            switch (algorithm)
            {
                case FingerprintAlgorithm::SHA1:
                    hashFunction = EVP_sha1();
                    break;

                case FingerprintAlgorithm::SHA224:
                    hashFunction = EVP_sha224();
                    break;

                case FingerprintAlgorithm::SHA256:
                    hashFunction = EVP_sha256();
                    break;

                case FingerprintAlgorithm::SHA384:
                    hashFunction = EVP_sha384();
                    break;

                case FingerprintAlgorithm::SHA512:
                    hashFunction = EVP_sha512();
                    break;

                default:
                    MS_THROW_ERROR("unknown algorithm");
            }

            // 2. 计算证书 DER 编码的摘要（RFC 8122 规定 fingerprint 是对 DER 形式证书的哈希）。
            ret = X509_digest(certificate, hashFunction, binaryFingerprint, &size);

            if (ret == 0)
            {
                MS_ERROR("X509_digest() failed");
                MS_THROW_ERROR("Fingerprints generation failed");
            }

            // 3. 转成 SDP 使用的格式：大写十六进制、字节间用冒号分隔。
            //    每次 sprintf 写 "XX:" 和 '\0'，最后把末尾多余的冒号替换为 '\0'。
            // Convert to hexadecimal format in uppercase with colons.
            for (unsigned int i{ 0 }; i < size; ++i)
            {
                std::sprintf(hexFingerprint + (i * 3), "%.2X:", binaryFingerprint[i]);
            }
            hexFingerprint[(size * 3) - 1] = '\0';

            MS_DEBUG_TAG(dtls, "%-7s fingerprint: %s", algorithmString.c_str(), hexFingerprint);

            // 4. 保存到 localFingerprints，供 GetLocalFingerprints() 返回。
            // Store it in the vector.
            DtlsTransport::Fingerprint fingerprint;

            fingerprint.algorithm = DtlsTransport::GetFingerprintAlgorithm(algorithmString);
            fingerprint.value     = hexFingerprint;

            localFingerprints.push_back(fingerprint);
        }
    }

    /* Instance methods. */

    DtlsTransport::DtlsTransport(EventPoller::Ptr poller,Listener* listener) : poller(std::move(poller)), listener(listener)
    {
        MS_TRACE();
        // 1. 获取（首次调用时创建）全局 DTLS 环境并持有其 shared_ptr，保证本对象存活期间 SSL_CTX 有效。
        env = DtlsEnvironment::Instance().shared_from_this();

        /* Set SSL. */

        // 2. 基于共享的 SSL_CTX 创建本连接独立的 SSL 对象（握手状态、密钥都保存在其中）。
        this->ssl = SSL_new(env->sslCtx);

        if (!this->ssl)
        {
            LOG_OPENSSL_ERROR("SSL_new() failed");

            goto error;
        }

        // 3. 把 this 存入 SSL 的 ex_data 下标 0，供全局 info 回调（见 CreateSslCtx()）找回对应的 DtlsTransport 实例。
        // Set this as custom data.
        SSL_set_ex_data(this->ssl, 0, static_cast<void*>(this));

        // 4. 创建一对内存 BIO：网络 -> SSL（读）和 SSL -> 网络（写），DTLS 数据收发完全由上层通过回调完成。
        this->sslBioFromNetwork = BIO_new(BIO_s_mem());

        if (!this->sslBioFromNetwork)
        {
            LOG_OPENSSL_ERROR("BIO_new() failed");

            // 注意：这里释放 ssl 后没有置空，跳到 error 标签后会再次 SSL_free(this->ssl)，存在重复释放。
            SSL_free(this->ssl);

            goto error;
        }

        this->sslBioToNetwork = BIO_new(BIO_s_mem());

        if (!this->sslBioToNetwork)
        {
            LOG_OPENSSL_ERROR("BIO_new() failed");

            // 注意：同上，sslBioFromNetwork 和 ssl 在 error 标签处还会被再次释放。
            BIO_free(this->sslBioFromNetwork);
            SSL_free(this->ssl);

            goto error;
        }

        // 5. 绑定 BIO，此后两个 BIO 的所有权转移给 ssl，SSL_free() 时一并释放。
        SSL_set_bio(this->ssl, this->sslBioFromNetwork, this->sslBioToNetwork);

        // 6. 设置 DTLS MTU：SSL_CTX 设置了 SSL_OP_NO_QUERY_MTU（不向 BIO 查询 MTU），因此在这里显式指定为 DtlsMtu，
        //    OpenSSL 会按该值对较大的握手消息（如 Certificate）做 DTLS 层分片。
        // Set the MTU so that we don't send packets that are too large with no fragmentation.
        SSL_set_mtu(this->ssl, DtlsMtu);
        DTLS_set_link_mtu(this->ssl, DtlsMtu);

        // 7. 注册自定义重传超时回调（初始 100 ms，见 onSslDtlsTimer()）。
        // Set callback handler for setting DTLS timer interval.
        DTLS_set_timer_cb(this->ssl, onSslDtlsTimer);

        return;

        // 失败路径：释放已创建的资源后抛出 std::runtime_error（WebRtcTransport::onCreate() 未捕获，异常会继续向上传播）。
    error:

        // NOTE: At this point SSL_set_bio() was not called so we must free BIOs as
        // well.
        if (this->sslBioFromNetwork)
            BIO_free(this->sslBioFromNetwork);

        if (this->sslBioToNetwork)
            BIO_free(this->sslBioToNetwork);

        if (this->ssl)
            SSL_free(this->ssl);

        // NOTE: If this is not catched by the caller the program will abort, but
        // this should never happen.
        MS_THROW_ERROR("DtlsTransport instance creation failed");
    }

    DtlsTransport::~DtlsTransport()
    {
        MS_TRACE();

        // 1. 连接仍在进行或已建立时，生成 close_notify alert 并立即通过 Listener 发给对端，
        //    让对端尽快感知关闭而不必等待超时。
        if (IsRunning())
        {
            // Send close alert to the peer.
            SSL_shutdown(this->ssl);
            SendPendingOutgoingDtlsData();
        }

        // 2. 释放 SSL 对象（连带释放 SSL_set_bio() 绑定的两个 BIO），并清空指针。
        if (this->ssl)
        {
            SSL_free(this->ssl);

            this->ssl               = nullptr;
            this->sslBioFromNetwork = nullptr;
            this->sslBioToNetwork   = nullptr;
        }

        // 3. 释放定时器对象，Timer 析构时取消尚未执行的重传任务。
        // Close the DTLS timer.
        this->timer = nullptr;
    }

    void DtlsTransport::Dump() const
    {
        MS_TRACE();

        // 局部变量 state 遮蔽了同名成员，下面 switch 中的 this->state 才是成员。默认值对应 NEW 和 NONE。
        std::string state{ "new" };
        std::string role{ "none " };

        // 1. 状态与角色转成可读字符串。
        switch (this->state)
        {
            case DtlsState::CONNECTING:
                state = "connecting";
                break;
            case DtlsState::CONNECTED:
                state = "connected";
                break;
            case DtlsState::FAILED:
                state = "failed";
                break;
            case DtlsState::CLOSED:
                state = "closed";
                break;
            default:;
        }

        switch (this->localRole)
        {
            case Role::AUTO:
                role = "auto";
                break;
            case Role::SERVER:
                role = "server";
                break;
            case Role::CLIENT:
                role = "client";
                break;
            default:;
        }

        // 2. 以 trace 级日志输出。
        MS_DUMP("<DtlsTransport>");
        MS_DUMP("  state           : %s", state.c_str());
        MS_DUMP("  role            : %s", role.c_str());
        MS_DUMP("  handshake done: : %s", this->handshakeDone ? "yes" : "no");
        MS_DUMP("</DtlsTransport>");
    }

    void DtlsTransport::Run(Role localRole)
    {
        DebugL << ((localRole == RTC::DtlsTransport::Role::SERVER)? "Server" : "Client");

        MS_TRACE();

        // 1. 角色只能是 CLIENT 或 SERVER（AUTO 必须由上层先解析）。MS_ASSERT 失败只打日志，
        //    非法角色会继续执行，最终在下面的 switch 中走到 MS_ABORT。
        MS_ASSERT(
          localRole == Role::CLIENT || localRole == Role::SERVER,
          "local DTLS role must be 'client' or 'server'");

        Role previousLocalRole = this->localRole;

        // 2. 角色未变化时不重复启动握手。
        if (localRole == previousLocalRole)
        {
            MS_ERROR("same local DTLS role provided, doing nothing");

            return;
        }

        // 3. 角色发生变化（例如重新协商 SDP 导致 a=setup 改变）时，先重置 SSL 状态再重新握手。
        // If the previous local DTLS role was 'client' or 'server' do reset.
        if (previousLocalRole == Role::CLIENT || previousLocalRole == Role::SERVER)
        {
            MS_DEBUG_TAG(dtls, "resetting DTLS due to local role change");

            Reset();
        }

        // Update local role.
        this->localRole = localRole;

        // 4. 进入 CONNECTING 并通知上层。
        // Set state and notify the listener.
        this->state = DtlsState::CONNECTING;
        this->listener->OnDtlsTransportConnecting(this);

        // 5. 按角色启动握手：
        //    - CLIENT：SSL_do_handshake() 生成 ClientHello 写入输出 BIO，立即发送并启动重传定时器；
        //    - SERVER：只切换到 accept 状态，SSL_do_handshake() 因没有输入数据而返回 WANT_READ，
        //      等待 ProcessDtlsData() 收到对端 ClientHello 后再继续，此时不启动定时器。
        switch (this->localRole)
        {
            case Role::CLIENT:
            {
                MS_DEBUG_TAG(dtls, "running [role:client]");

                SSL_set_connect_state(this->ssl);
                SSL_do_handshake(this->ssl);
                SendPendingOutgoingDtlsData();
                SetTimeout();

                break;
            }

            case Role::SERVER:
            {
                MS_DEBUG_TAG(dtls, "running [role:server]");

                SSL_set_accept_state(this->ssl);
                SSL_do_handshake(this->ssl);

                break;
            }

            default:
            {
                MS_ABORT("invalid local DTLS role");
            }
        }
    }

    bool DtlsTransport::SetRemoteFingerprint(Fingerprint fingerprint)
    {
        MS_TRACE();

        // 1. 保存对端 fingerprint。algorithm 为 NONE 时 MS_ASSERT 只打日志，值仍会被保存：
        //    若握手尚未完成，之后 CheckStatus() 会因 algorithm 为 NONE 跳过 ProcessHandshake()，连接停在 CONNECTING；
        //    若握手已完成，下面会进入 ProcessHandshake()，最终在 CheckRemoteFingerprint() 的 switch 中触发 MS_ABORT。
        MS_ASSERT(
          fingerprint.algorithm != FingerprintAlgorithm::NONE, "no fingerprint algorithm provided");

        this->remoteFingerprint = fingerprint;

        // 2. 若握手先于信令完成（CheckStatus() 当时因没有 fingerprint 未能处理），在这里补做握手后处理。
        // The remote fingerpring may have been set after DTLS handshake was done,
        // so we may need to process it now.
        if (this->handshakeDone && this->state != DtlsState::CONNECTED)
        {
            MS_DEBUG_TAG(dtls, "handshake already done, processing it right now");

            return ProcessHandshake();
        }

        return true;
    }

    void DtlsTransport::ProcessDtlsData(const uint8_t* data, size_t len)
    {
        MS_TRACE();

        int written;
        int read;

        // 1. 未运行（NEW/FAILED/CLOSED）时丢弃：例如 Run() 之前就收到对端的 ClientHello，或连接已失败。
        if (!IsRunning())
        {
            MS_WARN_TAG(nullptr,"cannot process data while not running");
            return;
        }

        // 2. 把收到的整个 DTLS 包写入输入内存 BIO。内存 BIO 按需扩容，正常情况下会全部写入。
        // Write the received DTLS data into the sslBioFromNetwork.
        written =
          BIO_write(this->sslBioFromNetwork, static_cast<const void*>(data), static_cast<int>(len));

        if (written != static_cast<int>(len))
        {
            MS_WARN_TAG(
              dtls,
              "OpenSSL BIO_write() wrote less (%zu bytes) than given data (%zu bytes)",
              static_cast<size_t>(written),
              len);
        }

        // 3. 调用 SSL_read() 驱动 OpenSSL 处理输入：握手阶段它会推进握手状态机（必要时生成下一个 flight），
        //    握手完成后则解密应用数据。返回值 > 0 表示读到的应用数据字节数，<= 0 时需要 SSL_get_error() 判断原因。
        // Must call SSL_read() to process received DTLS data.
        read = SSL_read(this->ssl, static_cast<void*>(DtlsTransport::sslReadBuffer), SslReadBufferSize);

        // 4. 把 OpenSSL 生成的响应（握手消息、alert 等）立即发给对端。
        // Send data if it's ready.
        SendPendingOutgoingDtlsData();

        // 5. 检查 SSL 状态：处理握手刚完成（fingerprint 校验 + 导出 SRTP 密钥），或连接关闭/失败（已通知上层）。
        // Check SSL status and return if it is bad/closed.
        if (!CheckStatus(read))
            return;

        // 6. 根据 OpenSSL 当前的重传超时重设定时器；超时值异常时判定失败。
        // Set/update the DTLS timeout.
        if (!SetTimeout())
            return;

        // 7. 读到应用数据（DataChannel 的 SCTP 包）时交给上层；握手未完成时收到的应用数据直接丢弃。
        // Application data received. Notify to the listener.
        if (read > 0)
        {
            // It is allowed to receive DTLS data even before validating remote fingerprint.
            if (!this->handshakeDone)
            {
                MS_WARN_TAG(dtls, "ignoring application data received while DTLS handshake not done");

                return;
            }

            // Notify the listener.
            this->listener->OnDtlsTransportApplicationDataReceived(
              this, (uint8_t*)DtlsTransport::sslReadBuffer, static_cast<size_t>(read));
        }
    }

    void DtlsTransport::SendApplicationData(const uint8_t* data, size_t len)
    {
        MS_TRACE();

        // 1. 必须是 CONNECTED（握手完成且对端 fingerprint 已校验），否则丢弃数据。
        // We cannot send data to the peer if its remote fingerprint is not validated.
        if (this->state != DtlsState::CONNECTED)
        {
            MS_WARN_TAG(dtls, "cannot send application data while DTLS is not fully connected");

            return;
        }

        // 2. 空数据直接忽略（SSL_write 写 0 字节的行为未定义）。
        if (len == 0)
        {
            MS_WARN_TAG(dtls, "ignoring 0 length data");

            return;
        }

        int written;

        // 3. 加密成 DTLS application_data 记录，结果写入输出内存 BIO。
        written = SSL_write(this->ssl, static_cast<const void*>(data), static_cast<int>(len));

        // 4. 失败时打印 OpenSSL 错误并检查连接状态；若连接因此关闭或失败（已通知上层）则直接返回。
        //    注意 LOG_OPENSSL_ERROR 会先清空错误队列，之后 CheckStatus() 中的 SSL_get_error() 无法再依据错误队列返回 SSL_ERROR_SSL。
        if (written < 0)
        {
            LOG_OPENSSL_ERROR("SSL_write() failed");

            if (!CheckStatus(written))
                return;
        }
        else if (written != static_cast<int>(len))
        {
            MS_WARN_TAG(
              dtls, "OpenSSL SSL_write() wrote less (%d bytes) than given data (%zu bytes)", written, len);
        }

        // 5. 把生成的 DTLS 记录发给对端。
        // Send data.
        SendPendingOutgoingDtlsData();
    }

    void DtlsTransport::Reset()
    {
        MS_TRACE();

        int ret;

        // 1. 只有运行中（CONNECTING/CONNECTED）才需要重置。
        if (!IsRunning())
            return;

        MS_WARN_TAG(dtls, "resetting DTLS transport");

        // 2. 停止重传定时器。
        // Stop the DTLS timer.
        this->timer = nullptr;

        // 3. SSL_shutdown() 是 SSL_clear() 正常工作的前提。它生成的 close_notify 记录留在输出 BIO 中不发送；
        //    该 BIO 在这里不会被清空，若之后再次 Run()，这段残留数据会随下一次 SendPendingOutgoingDtlsData() 一起发出。
        // We need to reset the SSL instance so we need to "shutdown" it, but we
        // don't want to send a Close Alert to the peer, so just don't call
        // SendPendingOutgoingDTLSData().
        SSL_shutdown(this->ssl);

        // 4. 恢复初始状态。remoteFingerprint 和 remoteCert 保留不变。
        this->localRole        = Role::NONE;
        this->state            = DtlsState::NEW;
        this->handshakeDone    = false;
        this->handshakeDoneNow = false;

        // 5. SSL_clear() 把 SSL 对象恢复到可以重新握手的状态（保留 SSL_CTX 配置和绑定的 BIO）。
        // Reset SSL status.
        // NOTE: For this to properly work, SSL_shutdown() must be called before.
        // NOTE: This may fail if not enough DTLS handshake data has been received,
        // but we don't care so just clear the error queue.
        ret = SSL_clear(this->ssl);

        if (ret == 0)
            ERR_clear_error();
    }

    inline bool DtlsTransport::CheckStatus(int returnCode)
    {
        MS_TRACE();

        int err;
        // 记录进入前的握手状态，用于区分"首次握手完成"和"重协商完成"。
        bool wasHandshakeDone = this->handshakeDone;

        // 1. 取 SSL 错误码并按类型打日志。这里只记录日志，真正的处理在后面统一进行：
        //    - WANT_READ：握手需要更多对端数据，属正常情况；
        //    - ZERO_RETURN：对端发送了 close_notify，后面通过 SSL_get_shutdown() 识别；
        //    - SSL / SYSCALL：致命错误（如收到 fatal alert、协议错误），后面判定连接失败或关闭。
        err = SSL_get_error(this->ssl, returnCode);

        switch (err)
        {
            case SSL_ERROR_NONE:
                break;

            case SSL_ERROR_SSL:
                LOG_OPENSSL_ERROR("SSL status: SSL_ERROR_SSL");
                break;

            case SSL_ERROR_WANT_READ:
                break;

            case SSL_ERROR_WANT_WRITE:
                MS_WARN_TAG(dtls, "SSL status: SSL_ERROR_WANT_WRITE");
                break;

            case SSL_ERROR_WANT_X509_LOOKUP:
                MS_DEBUG_TAG(dtls, "SSL status: SSL_ERROR_WANT_X509_LOOKUP");
                break;

            case SSL_ERROR_SYSCALL:
                LOG_OPENSSL_ERROR("SSL status: SSL_ERROR_SYSCALL");
                break;

            case SSL_ERROR_ZERO_RETURN:
                break;

            case SSL_ERROR_WANT_CONNECT:
                MS_WARN_TAG(dtls, "SSL status: SSL_ERROR_WANT_CONNECT");
                break;

            case SSL_ERROR_WANT_ACCEPT:
                MS_WARN_TAG(dtls, "SSL status: SSL_ERROR_WANT_ACCEPT");
                break;

            default:
                MS_WARN_TAG(dtls, "SSL status: unknown error");
        }

        // 2. 本次调用中握手刚刚完成（OnSslInfo() 收到 SSL_CB_HANDSHAKE_DONE 时置位 handshakeDoneNow）：
        //    清除一次性标志、标记握手完成、停止重传定时器。
        // Check if the handshake (or re-handshake) has been done right now.
        if (this->handshakeDoneNow)
        {
            this->handshakeDoneNow = false;
            this->handshakeDone    = true;

            // Stop the timer.
            this->timer = nullptr;

            // 首次握手完成且已拿到对端 fingerprint 时立即做握手后处理；还没有 fingerprint 时返回 true，
            // 等 SetRemoteFingerprint() 再补做。重协商完成时不再重复导出密钥。
            // Process the handshake just once (ignore if DTLS renegotiation).
            if (!wasHandshakeDone && this->remoteFingerprint.algorithm != FingerprintAlgorithm::NONE)
                return ProcessHandshake();

            return true;
        }
        // 3. 收到对端 close_notify（SSL_RECEIVED_SHUTDOWN）或发生致命错误：
        //    已 CONNECTED 的视为正常关闭（CLOSED），否则视为连接失败（FAILED）；两种情况都先 Reset() 再通知上层。
        // Check if the peer sent close alert or a fatal error happened.
        else if (((SSL_get_shutdown(this->ssl) & SSL_RECEIVED_SHUTDOWN) != 0) || err == SSL_ERROR_SSL || err == SSL_ERROR_SYSCALL)
        {
            if (this->state == DtlsState::CONNECTED)
            {
                MS_DEBUG_TAG(dtls, "disconnected");

                Reset();

                // Set state and notify the listener.
                this->state = DtlsState::CLOSED;
                this->listener->OnDtlsTransportClosed(this);
            }
            else
            {
                MS_WARN_TAG(dtls, "connection failed");

                Reset();

                // Set state and notify the listener.
                this->state = DtlsState::FAILED;
                this->listener->OnDtlsTransportFailed(this);
            }

            return false;
        }
        // 4. 其余情况（握手进行中、正常读写）连接仍可用。
        else
        {
            return true;
        }
    }

    inline void DtlsTransport::SendPendingOutgoingDtlsData()
    {
        MS_TRACE();

        // 1. 输出 BIO 为空时无需发送。
        if (BIO_eof(this->sslBioToNetwork))
            return;

        int64_t read;
        char* data{ nullptr };

        // 2. 直接取内存 BIO 内部缓冲区的指针和长度（不拷贝）。
        read = BIO_get_mem_data(this->sslBioToNetwork, &data); // NOLINT

        if (read <= 0)
            return;

        MS_DEBUG_DEV("%" PRIu64 " bytes of DTLS data ready to sent to the peer", read);

        // 3. 交给上层同步发送（可能包含多条 DTLS 记录），回调返回后缓冲区即失效。
        // Notify the listener.
        this->listener->OnDtlsTransportSendData(
          this, reinterpret_cast<uint8_t*>(data), static_cast<size_t>(read));

        // 4. 清空输出 BIO，避免下次重复发送。
        // Clear the BIO buffer.
        // NOTE: the (void) avoids the -Wunused-value warning.
        (void)BIO_reset(this->sslBioToNetwork);
    }

    inline bool DtlsTransport::SetTimeout()
    {
        MS_TRACE();

        MS_ASSERT(
          this->state == DtlsState::CONNECTING || this->state == DtlsState::CONNECTED,
          "invalid DTLS state");

        int64_t ret;
        struct timeval dtlsTimeout{ 0, 0 }; // OpenSSL 返回的距下次重传的剩余时间
        uint64_t timeoutMs;                 // 换算后的剩余时间，单位 ms

        // 1. 查询 OpenSSL 内部 DTLS 重传定时器的剩余时间。返回 0 表示 OpenSSL 当前没有挂起的定时器
        //    （例如握手已结束），此时不改动现有的 this->timer，直接返回。
        // NOTE: If ret == 0 then ignore the value in dtlsTimeout.
        // NOTE: No DTLSv_1_2_get_timeout() or DTLS_get_timeout() in OpenSSL 1.1.0-dev.
        ret = DTLSv1_get_timeout(this->ssl, static_cast<void*>(&dtlsTimeout)); // NOLINT

        if (ret == 0)
            return true;

        timeoutMs = (dtlsTimeout.tv_sec * static_cast<uint64_t>(1000)) + (dtlsTimeout.tv_usec / 1000);

        // 2. 剩余时间为 0（不足 1 ms 或已到期）时不创建定时器，直接返回。
        if (timeoutMs == 0)
        {
            return true;
        }
        // 3. 正常范围（小于 30 秒）：用剩余时间重建定时器。给 this->timer 赋新值会析构旧 Timer，从而取消旧任务。
        //    Timer 投递到本对象所属的 poller 线程执行；lambda 只捕获 weak_ptr，DtlsTransport 已销毁时不做任何事。
        //    lambda 返回 true 表示定时器按同一间隔重复触发，通常 OnTimer() 会通过再次调用 SetTimeout() 替换它。
        //    注意：shared_from_this() 要求本对象由 shared_ptr 管理。
        else if (timeoutMs < 30000)
        {
            MS_DEBUG_DEV("DTLS timer set in %" PRIu64 "ms", timeoutMs);

            weak_ptr<DtlsTransport> weak_self = shared_from_this();
            this->timer = std::make_shared<Timer>(timeoutMs / 1000.0f, [weak_self](){
                auto strong_self = weak_self.lock();
                if(strong_self){
                    strong_self->OnTimer();
                }
                return true;
            }, this->poller);

            return true;
        }
        // 4. 超时值达到 30 秒及以上，视为握手无法完成：Reset、置 FAILED 并通知上层。
        //    按 onSslDtlsTimer() 的退避策略（最大约 6.4 秒），正常情况下不会进入该分支。
        // NOTE: Don't start the timer again if the timeout is greater than 30 seconds.
        else
        {
            MS_WARN_TAG(dtls, "DTLS timeout too high (%" PRIu64 "ms), resetting DLTS", timeoutMs);

            Reset();

            // Set state and notify the listener.
            this->state = DtlsState::FAILED;
            this->listener->OnDtlsTransportFailed(this);

            return false;
        }
    }

    inline bool DtlsTransport::ProcessHandshake()
    {
        MS_TRACE();

        // 前置条件检查（MS_ASSERT 失败只打日志，不会中断）。
        MS_ASSERT(this->handshakeDone, "handshake not done yet");
        MS_ASSERT(
          this->remoteFingerprint.algorithm != FingerprintAlgorithm::NONE, "remote fingerprint not set");

        // 1. 校验对端证书 fingerprint 与信令中声明的是否一致，不一致说明可能存在中间人，判定失败。
        // Validate the remote fingerprint.
        if (!CheckRemoteFingerprint())
        {
            Reset();

            // Set state and notify the listener.
            this->state = DtlsState::FAILED;
            this->listener->OnDtlsTransportFailed(this);

            return false;
        }

        // 2. 获取 use_srtp 协商结果；协商成功则导出密钥，ExtractSrtpKeys() 内部会置 CONNECTED 并通知上层。
        // Get the negotiated SRTP crypto suite.
        RTC::SrtpSession::CryptoSuite srtpCryptoSuite = GetNegotiatedSrtpCryptoSuite();

        if (srtpCryptoSuite != RTC::SrtpSession::CryptoSuite::NONE)
        {
            // Extract the SRTP keys (will notify the listener with them).
            ExtractSrtpKeys(srtpCryptoSuite);

            return true;
        }

        // 3. 未协商出 SRTP profile（对端不支持 use_srtp 或没有共同的 profile）：即使只用 DataChannel 也判定失败。
        // NOTE: We assume that "use_srtp" DTLS extension is required even if
        // there is no audio/video.
        MS_WARN_2TAGS(dtls, srtp, "SRTP crypto suite not negotiated");

        Reset();

        // Set state and notify the listener.
        this->state = DtlsState::FAILED;
        this->listener->OnDtlsTransportFailed(this);

        return false;
    }

    inline bool DtlsTransport::CheckRemoteFingerprint()
    {
        MS_TRACE();

        MS_ASSERT(
          this->remoteFingerprint.algorithm != FingerprintAlgorithm::NONE, "remote fingerprint not set");

        X509* certificate;                              // 对端证书，持有一个引用，所有返回路径都必须 X509_free()
        uint8_t binaryFingerprint[EVP_MAX_MD_SIZE];     // 二进制摘要
        unsigned int size{ 0 };                         // 摘要长度（字节）
        char hexFingerprint[(EVP_MAX_MD_SIZE * 3) + 1]; // "XX:XX:..." 格式的摘要字符串
        const EVP_MD* hashFunction;
        int ret;

        // 1. 取对端证书。SSL_get_peer_certificate() 会增加引用计数（OpenSSL 3.0 中已标记 deprecated，
        //    等价于 SSL_get1_peer_certificate()）。
        certificate = SSL_get_peer_certificate(this->ssl);

        if (!certificate)
        {
            MS_WARN_TAG(dtls, "no certificate was provided by the peer");

            return false;
        }

        // 2. 按信令中声明的算法选择哈希函数。algorithm 为 NONE 时走 default 分支直接 abort 进程。
        switch (this->remoteFingerprint.algorithm)
        {
            case FingerprintAlgorithm::SHA1:
                hashFunction = EVP_sha1();
                break;

            case FingerprintAlgorithm::SHA224:
                hashFunction = EVP_sha224();
                break;

            case FingerprintAlgorithm::SHA256:
                hashFunction = EVP_sha256();
                break;

            case FingerprintAlgorithm::SHA384:
                hashFunction = EVP_sha384();
                break;

            case FingerprintAlgorithm::SHA512:
                hashFunction = EVP_sha512();
                break;

            default:
                MS_ABORT("unknown algorithm");
        }

        // 3. 计算对端证书（DER 编码）的摘要。
        // Compare the remote fingerprint with the value given via signaling.
        ret = X509_digest(certificate, hashFunction, binaryFingerprint, &size);

        if (ret == 0)
        {
            MS_ERROR("X509_digest() failed");

            X509_free(certificate);

            return false;
        }

        // 4. 转成大写十六进制加冒号的格式，与本端生成 a=fingerprint 时的格式一致（RFC 8122 语法要求大写十六进制）。
        // Convert to hexadecimal format in uppercase with colons.
        for (unsigned int i{ 0 }; i < size; ++i)
        {
            std::sprintf(hexFingerprint + (i * 3), "%.2X:", binaryFingerprint[i]);
        }
        hexFingerprint[(size * 3) - 1] = '\0';

        // 5. 与信令中的值做逐字符比较（区分大小写）：对端若在 SDP 中写小写十六进制，这里也会判为不匹配。
        if (this->remoteFingerprint.value != hexFingerprint)
        {
            MS_WARN_TAG(
              dtls,
              "fingerprint in the remote certificate (%s) does not match the announced one (%s)",
              hexFingerprint,
              this->remoteFingerprint.value.c_str());
            X509_free(certificate);
            return false;
        }

        MS_DEBUG_TAG(dtls, "valid remote fingerprint");

        // 6. 校验通过后，把对端证书序列化为 PEM 文本保存到 remoteCert（通过临时内存 BIO 中转），
        //    随 OnDtlsTransportConnected() 交给上层。注意这里没有检查 BIO_new() 的返回值。
        // Get the remote certificate in PEM format.

        BIO* bio = BIO_new(BIO_s_mem());

        // Ensure the underlying BUF_MEM structure is also freed.
        // NOTE: Avoid stupid "warning: value computed is not used [-Wunused-value]" since
        // BIO_set_close() always returns 1.
        (void)BIO_set_close(bio, BIO_CLOSE);

        ret = PEM_write_bio_X509(bio, certificate);

        if (ret != 1)
        {
            LOG_OPENSSL_ERROR("PEM_write_bio_X509() failed");

            X509_free(certificate);
            BIO_free(bio);

            return false;
        }

        BUF_MEM* mem;

        BIO_get_mem_ptr(bio, &mem); // NOLINT[cppcoreguidelines-pro-type-cstyle-cast]

        if (!mem || !mem->data || mem->length == 0u)
        {
            LOG_OPENSSL_ERROR("BIO_get_mem_ptr() failed");

            X509_free(certificate);
            BIO_free(bio);

            return false;
        }

        this->remoteCert = std::string(mem->data, mem->length);

        // 7. 释放证书引用和临时 BIO（BIO_CLOSE 保证其 BUF_MEM 一并释放）。
        X509_free(certificate);
        BIO_free(bio);

        return true;
    }

    inline void DtlsTransport::ExtractSrtpKeys(RTC::SrtpSession::CryptoSuite srtpCryptoSuite)
    {
        MS_TRACE();

        size_t srtpKeyLength{ 0 };    // 单方向 master key 长度（字节）
        size_t srtpSaltLength{ 0 };   // 单方向 master salt 长度（字节）
        size_t srtpMasterLength{ 0 }; // 单方向 key + salt 总长度（字节）

        // 1. 按套件确定 key/salt 长度：AES-CM 为 16 + 14，AES-256-GCM 为 32 + 12，AES-128-GCM 为 16 + 12。
        switch (srtpCryptoSuite)
        {
            case RTC::SrtpSession::CryptoSuite::AES_CM_128_HMAC_SHA1_80:
            case RTC::SrtpSession::CryptoSuite::AES_CM_128_HMAC_SHA1_32:
            {
                srtpKeyLength    = SrtpMasterKeyLength;
                srtpSaltLength   = SrtpMasterSaltLength;
                srtpMasterLength = SrtpMasterLength;

                break;
            }

            case RTC::SrtpSession::CryptoSuite::AEAD_AES_256_GCM:
            {
                srtpKeyLength    = SrtpAesGcm256MasterKeyLength;
                srtpSaltLength   = SrtpAesGcm256MasterSaltLength;
                srtpMasterLength = SrtpAesGcm256MasterLength;

                break;
            }

            case RTC::SrtpSession::CryptoSuite::AEAD_AES_128_GCM:
            {
                srtpKeyLength    = SrtpAesGcm128MasterKeyLength;
                srtpSaltLength   = SrtpAesGcm128MasterSaltLength;
                srtpMasterLength = SrtpAesGcm128MasterLength;

                break;
            }

            default:
            {
                MS_ABORT("unknown SRTP crypto suite");
            }
        }

        // 2. 分配缓冲区：srtpMaterial 存放导出的原始密钥材料（双方各一份，共 2 * srtpMasterLength 字节）；
        //    srtpLocalKey 等 4 个指针只是指向 srtpMaterial 内部的视图；
        //    srtpLocalMasterKey/srtpRemoteMasterKey 存放重新拼接后的 key + salt。三个 new[] 在函数末尾 delete[]。
        auto* srtpMaterial = new uint8_t[srtpMasterLength * 2];
        uint8_t* srtpLocalKey{ nullptr };
        uint8_t* srtpLocalSalt{ nullptr };
        uint8_t* srtpRemoteKey{ nullptr };
        uint8_t* srtpRemoteSalt{ nullptr };
        auto* srtpLocalMasterKey  = new uint8_t[srtpMasterLength];
        auto* srtpRemoteMasterKey = new uint8_t[srtpMasterLength];
        int ret;

        // 3. 按 RFC 5764 第 4.2 节，用 TLS exporter 以标签 "EXTRACTOR-dtls_srtp"（19 个字符）、
        //    不带 context 导出 2 * (key + salt) 字节的密钥材料。
        //    MS_ASSERT 失败只打日志：导出失败时仍会用未初始化的缓冲区继续往下执行。
        ret = SSL_export_keying_material(
          this->ssl, srtpMaterial, srtpMasterLength * 2, "EXTRACTOR-dtls_srtp", 19, nullptr, 0, 0);

        MS_ASSERT(ret != 0, "SSL_export_keying_material() failed");

        // 4. 拆分密钥材料。RFC 5764 第 4.2 节规定的布局为：
        //      client_write_SRTP_master_key | server_write_SRTP_master_key |
        //      client_write_SRTP_master_salt | server_write_SRTP_master_salt
        //    本端是 server 时，client 那份是对端（remote）的；本端是 client 时则相反。
        switch (this->localRole)
        {
            case Role::SERVER:
            {
                srtpRemoteKey  = srtpMaterial;
                srtpLocalKey   = srtpRemoteKey + srtpKeyLength;
                srtpRemoteSalt = srtpLocalKey + srtpKeyLength;
                srtpLocalSalt  = srtpRemoteSalt + srtpSaltLength;

                break;
            }

            case Role::CLIENT:
            {
                srtpLocalKey   = srtpMaterial;
                srtpRemoteKey  = srtpLocalKey + srtpKeyLength;
                srtpLocalSalt  = srtpRemoteKey + srtpKeyLength;
                srtpRemoteSalt = srtpLocalSalt + srtpSaltLength;

                break;
            }

            default:
            {
                MS_ABORT("no DTLS role set");
            }
        }

        // 5. 把各方向的 key 和 salt 拼成 libsrtp 需要的连续格式：key 在前、salt 在后。
        // Create the SRTP local master key.
        std::memcpy(srtpLocalMasterKey, srtpLocalKey, srtpKeyLength);
        std::memcpy(srtpLocalMasterKey + srtpKeyLength, srtpLocalSalt, srtpSaltLength);
        // Create the SRTP remote master key.
        std::memcpy(srtpRemoteMasterKey, srtpRemoteKey, srtpKeyLength);
        std::memcpy(srtpRemoteMasterKey + srtpKeyLength, srtpRemoteSalt, srtpSaltLength);

        // 6. 进入 CONNECTED 并把密钥交给上层（WebRtcTransport 在回调里创建收发两个 SrtpSession）。
        // Set state and notify the listener.
        this->state = DtlsState::CONNECTED;
        this->listener->OnDtlsTransportConnected(
          this,
          srtpCryptoSuite,
          srtpLocalMasterKey,
          srtpMasterLength,
          srtpRemoteMasterKey,
          srtpMasterLength,
          this->remoteCert);

        // 7. 释放密钥缓冲区（libsrtp 已在 srtp_create() 中完成派生，不再引用它们）。
        //    注意：若回调抛出异常（如 SrtpSession 构造失败），这三块内存会泄漏，且没有清零密钥。
        delete[] srtpMaterial;
        delete[] srtpLocalMasterKey;
        delete[] srtpRemoteMasterKey;
    }

    inline RTC::SrtpSession::CryptoSuite DtlsTransport::GetNegotiatedSrtpCryptoSuite()
    {
        MS_TRACE();

        RTC::SrtpSession::CryptoSuite negotiatedSrtpCryptoSuite = RTC::SrtpSession::CryptoSuite::NONE;

        // 1. 取 use_srtp 扩展最终选定的 profile；对端没有回应 use_srtp 或没有共同的 profile 时为空，返回 NONE。
        // Ensure that the SRTP crypto suite has been negotiated.
        // NOTE: This is a OpenSSL type.
        SRTP_PROTECTION_PROFILE* sslSrtpCryptoSuite = SSL_get_selected_srtp_profile(this->ssl);

        if (!sslSrtpCryptoSuite)
            return negotiatedSrtpCryptoSuite;

        // 2. 按 profile 名称在本端支持列表中查找对应的 CryptoSuite。
        //    OpenSSL 只会选出本端通过 SSL_CTX_set_tlsext_use_srtp() 提供过的 profile，正常情况下一定能找到。
        // Get the negotiated SRTP crypto suite.
        for (auto& srtpCryptoSuite : DtlsTransport::srtpCryptoSuites)
        {
            SrtpCryptoSuiteMapEntry* cryptoSuiteEntry = std::addressof(srtpCryptoSuite);

            if (std::strcmp(sslSrtpCryptoSuite->name, cryptoSuiteEntry->name) == 0)
            {
                MS_DEBUG_2TAGS(dtls, srtp, "chosen SRTP crypto suite: %s", cryptoSuiteEntry->name);

                negotiatedSrtpCryptoSuite = cryptoSuiteEntry->cryptoSuite;
            }
        }

        MS_ASSERT(
          negotiatedSrtpCryptoSuite != RTC::SrtpSession::CryptoSuite::NONE,
          "chosen SRTP crypto suite is not an available one");

        return negotiatedSrtpCryptoSuite;
    }

    inline void DtlsTransport::OnSslInfo(int where, int ret)
    {
        MS_TRACE();

        // 1. 从 where 中取出角色位（SSL_ST_CONNECT 表示 client，SSL_ST_ACCEPT 表示 server），仅用于日志。
        //    注意这里写的是取负 -SSL_ST_MASK 而不是按位取反 ~SSL_ST_MASK，二者只差最低位，
        //    不影响对 SSL_ST_CONNECT/SSL_ST_ACCEPT 的判断。
        int w = where & -SSL_ST_MASK;
        const char* role;

        if ((w & SSL_ST_CONNECT) != 0)
            role = "client";
        else if ((w & SSL_ST_ACCEPT) != 0)
            role = "server";
        else
            role = "undefined";

        // 2. 按事件类型处理：
        //    - SSL_CB_LOOP：握手状态机推进，打印当前状态；
        //    - SSL_CB_ALERT：收到或发送 alert，ret 编码了 alert 级别和描述；
        //    - SSL_CB_EXIT：握手函数返回，ret == 0 表示失败，ret < 0 表示在等待更多数据；
        //    - SSL_CB_HANDSHAKE_START / SSL_CB_HANDSHAKE_DONE：握手开始 / 完成。
        if ((where & SSL_CB_LOOP) != 0)
        {
            MS_DEBUG_TAG(dtls, "[role:%s, action:'%s']", role, SSL_state_string_long(this->ssl));
        }
        else if ((where & SSL_CB_ALERT) != 0)
        {
            const char* alertType;

            // SSL_alert_type_string() 返回 "W"（warning）、"F"（fatal）或 "U"（未知）。
            switch (*SSL_alert_type_string(ret))
            {
                case 'W':
                    alertType = "warning";
                    break;

                case 'F':
                    alertType = "fatal";
                    break;

                default:
                    alertType = "undefined";
            }

            if ((where & SSL_CB_READ) != 0)
            {
                MS_WARN_TAG(dtls, "received DTLS %s alert: %s", alertType, SSL_alert_desc_string_long(ret));
            }
            else if ((where & SSL_CB_WRITE) != 0)
            {
                MS_DEBUG_TAG(dtls, "sending DTLS %s alert: %s", alertType, SSL_alert_desc_string_long(ret));
            }
            else
            {
                MS_DEBUG_TAG(dtls, "DTLS %s alert: %s", alertType, SSL_alert_desc_string_long(ret));
            }
        }
        else if ((where & SSL_CB_EXIT) != 0)
        {
            if (ret == 0)
                MS_DEBUG_TAG(dtls, "[role:%s, failed:'%s']", role, SSL_state_string_long(this->ssl));
            else if (ret < 0)
                MS_DEBUG_TAG(dtls, "role: %s, waiting:'%s']", role, SSL_state_string_long(this->ssl));
        }
        else if ((where & SSL_CB_HANDSHAKE_START) != 0)
        {
            MS_DEBUG_TAG(dtls, "DTLS handshake start");
        }
        else if ((where & SSL_CB_HANDSHAKE_DONE) != 0)
        {
            MS_DEBUG_TAG(dtls, "DTLS handshake done");

            // 3. 回调发生在 OpenSSL 内部（SSL_read/SSL_do_handshake 的调用栈中），这里只置位标志，
            //    由 SSL 调用返回后的 CheckStatus() 完成 fingerprint 校验和密钥导出。
            this->handshakeDoneNow = true;
        }

        // NOTE: checking SSL_get_shutdown(this->ssl) & SSL_RECEIVED_SHUTDOWN here upon
        // receipt of a close alert does not work (the flag is set after this callback).
    }

    inline void DtlsTransport::OnTimer()
    {
        MS_TRACE();

        // 1. 握手完成后不再处理重传超时（规避 OpenSSL issue 7998）。注意此时 lambda 仍返回 true，
        //    若该定时器未被清除，会继续按原间隔空转，直到被替换或本对象析构。
        // Workaround for https://github.com/openssl/openssl/issues/7998.
        if (this->handshakeDone)
        {
            // MS_DEBUG_DEV("handshake is done so return");
            return;
        }

        // 2. 通知 OpenSSL 超时已到：它会重传上一个 flight 并按 onSslDtlsTimer() 延长下一次超时。
        //    返回值未检查：重传次数超限等错误不会在这里被识别为连接失败。
        DTLSv1_handle_timeout(this->ssl);

        // 3. 发送重传的数据。
        // If required, send DTLS data.
        SendPendingOutgoingDtlsData();

        // 4. 按新的超时值重建定时器（替换当前正在执行的这个定时器）。
        // Set the DTLS timer again.
        SetTimeout();
    }
} // namespace RTC
