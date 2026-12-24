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
 * @file SrtpSession.cpp
 * @brief SrtpSession 的实现，以及 libsrtp 全局环境单例 DepLibSRTP。
 *
 * 接口说明见 SrtpSession.hpp。本文件额外包含：
 * - libsrtp 错误码到可读字符串的映射表；
 * - DepLibSRTP：负责 srtp_init()/srtp_shutdown() 和全局事件回调的安装。
 */

/// mediasoup 日志宏使用的类名标识；zl 的 logger.h 适配层不会用到它，仅为保持与 mediasoup 源码一致。
#define MS_CLASS "RTC::SrtpSession"
// #define MS_LOG_DEV_LEVEL 3

#include "SrtpSession.hpp"

#include "Util/logger.h"
#include "Util/util.h"
#include "logger.h"

#include <srtp2/srtp.h>

#include <cstring> // std::memset(), std::memcpy()
#include <vector>

using namespace toolkit;

namespace RTC {

/* Static. */

/**
 * @brief libsrtp 错误码（srtp_err_status_t）到可读描述的映射表，下标即错误码数值。
 *
 * 只覆盖 0（srtp_err_status_ok）到 24（srtp_err_status_pfkey_err）共 25 项，
 * 通过 DepLibSRTP::GetErrorString() 访问。
 * @warning libsrtp 2.x 还定义了 25（bad_mki）、26（pkt_idx_old）、27（pkt_idx_adv）等错误码，
 *          这些值不在表内，GetErrorString() 遇到时会抛出 std::out_of_range。
 */
static std::vector<const char *> errors = {
    // From 0 (srtp_err_status_ok) to 24 (srtp_err_status_pfkey_err).
    "success (srtp_err_status_ok)",
    "unspecified failure (srtp_err_status_fail)",
    "unsupported parameter (srtp_err_status_bad_param)",
    "couldn't allocate memory (srtp_err_status_alloc_fail)",
    "couldn't deallocate memory (srtp_err_status_dealloc_fail)",
    "couldn't initialize (srtp_err_status_init_fail)",
    "can’t process as much data as requested (srtp_err_status_terminus)",
    "authentication failure (srtp_err_status_auth_fail)",
    "cipher failure (srtp_err_status_cipher_fail)",
    "replay check failed (bad index) (srtp_err_status_replay_fail)",
    "replay check failed (index too old) (srtp_err_status_replay_old)",
    "algorithm failed test routine (srtp_err_status_algo_fail)",
    "unsupported operation (srtp_err_status_no_such_op)",
    "no appropriate context found (srtp_err_status_no_ctx)",
    "unable to perform desired validation (srtp_err_status_cant_check)",
    "can’t use key any more (srtp_err_status_key_expired)",
    "error in use of socket (srtp_err_status_socket_err)",
    "error in use POSIX signals (srtp_err_status_signal_err)",
    "nonce check failed (srtp_err_status_nonce_bad)",
    "couldn’t read data (srtp_err_status_read_fail)",
    "couldn’t write data (srtp_err_status_write_fail)",
    "error parsing data (srtp_err_status_parse_err)",
    "error encoding data (srtp_err_status_encode_err)",
    "error while using semaphores (srtp_err_status_semaphore_err)",
    "error while using pfkey (srtp_err_status_pfkey_err)"
};

/* Static methods. */

/**
 * @brief libsrtp 全局环境单例：进程内只初始化一次 libsrtp。
 *
 * - 职责：构造时调用 srtp_init() 并安装全局事件回调；析构时调用 srtp_shutdown()。
 *   同时提供错误码判断和错误描述的静态工具函数。
 * - 生命周期：由 INSTANCE_IMP 宏以 std::shared_ptr 形式创建的函数内静态单例，首次调用 Instance() 时构造。
 *   每个 SrtpSession 通过 shared_from_this() 持有一份 shared_ptr（SrtpSession::_env），
 *   因此只有当静态单例和所有 SrtpSession 都释放后才会执行 srtp_shutdown()，
 *   避免进程退出时静态对象析构顺序导致会话还没释放就先关闭了 libsrtp。
 * - 线程模型：首次构造依赖 C++11 函数内静态变量的线程安全初始化；构造完成后不再修改任何状态。
 */
class DepLibSRTP : public std::enable_shared_from_this<DepLibSRTP> {
public:
    /// 智能指针别名。
    using Ptr = std::shared_ptr<DepLibSRTP>;
    /// 调用 srtp_shutdown() 反初始化 libsrtp。
    ~DepLibSRTP();

    /**
     * @brief 判断 libsrtp 返回码是否表示失败。
     * @param code libsrtp 返回码。
     * @return code 不等于 srtp_err_status_ok 时返回 true。
     */
    static bool IsError(srtp_err_status_t code);
    /**
     * @brief 获取 libsrtp 错误码的可读描述。
     * @param code libsrtp 返回码。
     * @return 指向静态字符串的指针，无需释放。
     * @warning code 超出 errors 表范围（大于 24）时抛出 std::out_of_range。
     */
    static const char *GetErrorString(srtp_err_status_t code);
    /**
     * @brief 获取单例（由 INSTANCE_IMP 宏实现）。
     * @return 单例引用。
     * @warning 首次调用时若 srtp_init() 或事件回调安装失败，会抛出 std::runtime_error。
     */
    static DepLibSRTP &Instance();

private:
    /// 私有构造：只能通过 Instance() 创建。初始化 libsrtp 并安装事件回调，失败时抛出 std::runtime_error。
    DepLibSRTP();
};

const char *DepLibSRTP::GetErrorString(srtp_err_status_t code) {
    // This throws out_of_range if the given index is not in the vector.
    return errors.at(code);
}

bool DepLibSRTP::IsError(srtp_err_status_t code) {
    return (code != srtp_err_status_ok);
}

/// 生成 DepLibSRTP::Instance() 的实现：用 shared_ptr 管理的函数内静态单例（见 ZLToolKit Util/util.h）。
INSTANCE_IMP(DepLibSRTP);

DepLibSRTP::DepLibSRTP() {
    MS_TRACE();

    MS_DEBUG_TAG(info, "libsrtp version: \"%s\"", srtp_get_version_string());

    // 1. 初始化 libsrtp 全局状态（加密内核、内置算法自检等），整个进程只需调用一次。
    srtp_err_status_t err = srtp_init();

    // 以下为 libsrtp 内部调试日志开关，默认被 #if 0 关闭，排查加解密问题时可临时打开。
#if 0
        srtp_install_log_handler([](srtp_log_level_t level,
                                    const char *msg,
                                    void *data) {
            printf("%s\n", msg);
        }, nullptr);
        srtp_set_debug_module("srtp", 1);
        srtp_set_debug_module("hmac sha-1", 1);
        srtp_set_debug_module("aes icm", 1);
        srtp_set_debug_module("alloc", 1);
        srtp_set_debug_module("stat test", 1);
        srtp_set_debug_module("cipher", 1);
        srtp_set_debug_module("auth func", 1);
        srtp_set_debug_module("crypto kernel", 1);
        srtp_list_debug_modules();
#endif

    // 2. srtp_init() 失败说明 libsrtp 不可用，直接抛异常，后续任何 SRTP 会话都无法创建。
    if (DepLibSRTP::IsError(err)) {
        MS_THROW_ERROR("srtp_init() failed: %s", DepLibSRTP::GetErrorString(err));
    }

    // 3. 安装进程级的 libsrtp 事件回调。回调可能在任意调用 srtp_protect/srtp_unprotect 的线程中触发，
    //    这里只打印 warning 日志，不做密钥更新等处理：
    //    - event_ssrc_collision：SSRC 冲突；
    //    - event_key_soft_limit / event_key_hard_limit：master key 使用次数接近或达到 RFC 3711 规定的密钥寿命上限；
    //    - event_packet_index_limit：stream 的包序号（48 bit index）耗尽。
    // Set libsrtp event handler.
    err = srtp_install_event_handler([](srtp_event_data_t *data) {
        MS_TRACE();
        switch (data->event) {
            case event_ssrc_collision: MS_WARN_TAG(srtp, "SSRC collision occurred"); break;
            case event_key_soft_limit: MS_WARN_TAG(srtp, "stream reached the soft key usage limit and will expire soon"); break;
            case event_key_hard_limit: MS_WARN_TAG(srtp, "stream reached the hard key usage limit and has expired"); break;
            case event_packet_index_limit: MS_WARN_TAG(srtp, "stream reached the hard packet limit (2^48 packets)"); break;
        }
    });

    // 4. 回调安装失败同样视为初始化失败，抛出异常。
    if (DepLibSRTP::IsError(err)) {
        MS_THROW_ERROR("srtp_install_event_handler() failed: %s", DepLibSRTP::GetErrorString(err));
    }
}

DepLibSRTP::~DepLibSRTP() {
    MS_TRACE();
    srtp_shutdown();
}

/////////////////////////////////////////////////////////////////////////////////////

/* Instance methods. */

SrtpSession::SrtpSession(Type type, CryptoSuite cryptoSuite, uint8_t *key, size_t keyLen) {
    // 1. 首次使用时初始化 libsrtp，并持有全局环境的引用，保证本会话释放前不会执行 srtp_shutdown()。
    _env = DepLibSRTP::Instance().shared_from_this();
    MS_TRACE();

    srtp_policy_t policy; // NOLINT(cppcoreguidelines-pro-type-member-init)

    // Set all policy fields to 0.
    std::memset(&policy, 0, sizeof(srtp_policy_t));

    // 2. 按协商出的套件设置 RTP 与 RTCP 的加密、认证策略（cipher 类型、密钥长度、认证标签长度）。
    switch (cryptoSuite) {
    case CryptoSuite::AES_CM_128_HMAC_SHA1_80: {
        srtp_crypto_policy_set_aes_cm_128_hmac_sha1_80(&policy.rtp);
        srtp_crypto_policy_set_aes_cm_128_hmac_sha1_80(&policy.rtcp);

        break;
    }

    case CryptoSuite::AES_CM_128_HMAC_SHA1_32: {
        srtp_crypto_policy_set_aes_cm_128_hmac_sha1_32(&policy.rtp);
        // NOTE: Must be 80 for RTCP.
        srtp_crypto_policy_set_aes_cm_128_hmac_sha1_80(&policy.rtcp);

        break;
    }

    case CryptoSuite::AEAD_AES_256_GCM: {
        srtp_crypto_policy_set_aes_gcm_256_16_auth(&policy.rtp);
        srtp_crypto_policy_set_aes_gcm_256_16_auth(&policy.rtcp);

        break;
    }

    case CryptoSuite::AEAD_AES_128_GCM: {
        srtp_crypto_policy_set_aes_gcm_128_16_auth(&policy.rtp);
        srtp_crypto_policy_set_aes_gcm_128_16_auth(&policy.rtcp);

        break;
    }

    default: {
        // CryptoSuite::NONE 或未知值：调用方逻辑错误，直接终止进程。
        MS_ABORT("unknown SRTP crypto suite");
    }
    }

    // 3. 校验密钥长度：libsrtp 中 cipher_key_len 指 master key + master salt 的总长度
    //    （AES-CM 为 30 字节，AES-128-GCM 为 28 字节，AES-256-GCM 为 44 字节）。
    //    注意 MS_ASSERT 失败只打日志不中断（见 logger.h），长度不符时仍会继续创建会话。
    MS_ASSERT((int)keyLen == policy.rtp.cipher_key_len, "given keyLen does not match policy.rtp.cipher_keyLen");

    // 4. 设置通配 SSRC：同一会话内任意 SSRC 首次出现时，libsrtp 按本策略模板自动创建 stream，
    //    因此同一个会话可以处理多路音视频、RTX 等不同 SSRC 的包。
    switch (type) {
    case Type::INBOUND:
        policy.ssrc.type = ssrc_any_inbound;
        break;

    case Type::OUTBOUND:
        policy.ssrc.type = ssrc_any_outbound;
        break;
    }

    // 5. 其它策略字段：
    //    - ssrc.value：通配 SSRC 模式下不使用，置 0；
    //    - key：master key + salt，srtp_create() 内部完成会话密钥派生，不会在返回后继续引用该缓冲区；
    //    - allow_repeat_tx：允许以相同序号重复发送 RTP（重传时不经过 RTX 封装的场景需要），
    //      libsrtp 要求重复发送的包负载必须相同，否则会削弱安全性。
    policy.ssrc.value = 0;
    policy.key = key;
    // Required for sending RTP retransmission without RTX.
    policy.allow_repeat_tx = 1;
    // 6. 重放保护窗口大小（单位：包）。libsrtp 允许的范围是 [64, 0x8000)，0 表示使用默认值 128。
    //    这里取最大值 0x7FFF：并没有真正关闭重放检查，而是把窗口放到最大，
    //    减少乱序、重传包被误判为重放（srtp_err_status_replay_old / replay_fail）而丢弃的情况。
    //    #if 0 分支是原先按方向区分窗口大小的写法，已停用。
#if 0
    if (type == Type::OUTBOUND) {
        policy.window_size = 0x8000 - 1;
    } else {
        policy.window_size = 1024;
    }
#else
    // TODO 关闭防重放攻击
    policy.window_size = 0x8000 - 1;
#endif
    // 只有一个策略，不使用策略链表。
    policy.next = nullptr;

    // 7. 创建 libsrtp 会话。失败时抛出 std::runtime_error，异常会从 WebRtcTransport::OnDtlsTransportConnected() 向上抛出。
    // Set the SRTP session.
    srtp_err_status_t err = srtp_create(&this->session, &policy);

    if (DepLibSRTP::IsError(err))
        MS_THROW_ERROR("srtp_create() failed: %s", DepLibSRTP::GetErrorString(err));
}

SrtpSession::~SrtpSession() {
    MS_TRACE();

    // 防御性判空：构造失败会抛异常、析构函数不会执行，正常构造出的对象 session 不为空。
    if (this->session != nullptr) {
        srtp_err_status_t err = srtp_dealloc(this->session);

        if (DepLibSRTP::IsError(err))
            MS_ABORT("srtp_dealloc() failed: %s", DepLibSRTP::GetErrorString(err));
    }
}

bool SrtpSession::EncryptRtp(uint8_t *data, int *len) {
    MS_TRACE();
    // 原地加密并在包尾追加认证标签，*len 被更新为 SRTP 包长度（缓冲区尾部空间由调用方预留）。
    srtp_err_status_t err = srtp_protect(this->session, static_cast<void *>(data), reinterpret_cast<int *>(len));

    // 失败时逐包打 warning 日志，调用方据返回值丢弃该包，不会重试。
    if (DepLibSRTP::IsError(err)) {
        WarnL << "srtp_protect() failed:" << DepLibSRTP::GetErrorString(err);
        return false;
    }

    return true;
}

bool SrtpSession::DecryptSrtp(uint8_t *data, int *len) {
    MS_TRACE();

    // 先校验认证标签和重放窗口，再原地解密；成功后 *len 被更新为去掉标签后的 RTP 包长度。
    srtp_err_status_t err = srtp_unprotect(this->session, static_cast<void *>(data), reinterpret_cast<int *>(len));

    // 常见失败：auth_fail（密钥不匹配或包被篡改）、replay_fail/replay_old（重复或过旧的包）。
    if (DepLibSRTP::IsError(err)) {
        WarnL << "srtp_unprotect() failed:" << DepLibSRTP::GetErrorString(err);
        return false;
    }

    return true;
}

bool SrtpSession::EncryptRtcp(uint8_t *data, int *len) {
    MS_TRACE();
    // 原地加密 RTCP，并在包尾追加 SRTCP index（含 E 标志位）和认证标签，*len 随之变长。
    srtp_err_status_t err = srtp_protect_rtcp(this->session, static_cast<void *>(data), reinterpret_cast<int *>(len));

    if (DepLibSRTP::IsError(err)) {
        WarnL << "srtp_protect_rtcp() failed:" << DepLibSRTP::GetErrorString(err);
        return false;
    }

    return true;
}

bool SrtpSession::DecryptSrtcp(uint8_t *data, int *len) {
    MS_TRACE();

    // 校验 SRTCP 认证标签与 SRTCP index 重放窗口后原地解密，*len 更新为明文 RTCP 长度。
    srtp_err_status_t err = srtp_unprotect_rtcp(this->session, static_cast<void *>(data), reinterpret_cast<int *>(len));

    if (DepLibSRTP::IsError(err)) {
        WarnL << "srtp_unprotect_rtcp() failed:" << DepLibSRTP::GetErrorString(err);
        return false;
    }

    return true;
}

void SrtpSession::RemoveStream(uint32_t ssrc) {
    // libsrtp 要求传入网络字节序的 SSRC，因此先 htonl()；返回值未检查。
    srtp_remove_stream(this->session, uint32_t { htonl(ssrc) });
}

} // namespace RTC
