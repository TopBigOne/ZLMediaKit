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
 * @file AudioSRC.h
 * @brief 音频重采样(SRC, Sample Rate Conversion)与 PCM 播放通道。
 *
 * 本文件定义了 test_player 音频输出链路中的「单路音频通道」：
 *
 * @code
 *   FFmpegDecoder ──(S16 PCM)──> AudioPlayer::playPCM()      [解码线程, 生产者]
 *                                      │ 写入 _buffer(加锁)
 *                                      ▼
 *   SDL 音频回调线程 ──> SDLAudioDevice::onReqPCM()
 *                          └─> AudioSRC::getPCMData()        [消费者]
 *                                ├─ 格式一致: 直接透传 AudioPlayer::getPCMData()
 *                                └─ 格式不一致: 取原始 PCM → SDL_AudioStream 转换(重采样/声道/位深) → 输出
 * @endcode
 *
 * - AudioSRCDelegate：数据源接口，描述「原始 PCM」的格式并提供原始数据；
 * - AudioSRC        ：把 Delegate 给出的原始 PCM 转换成声卡(SDLAudioDevice)实际使用的格式；
 * - AudioPlayer     ：同时是 AudioSRC 和 AudioSRCDelegate，内部带一个 PCM 缓冲区，
 *                     对外提供 setup()/playPCM() 两个简单接口，是业务层实际使用的类。
 */

#ifndef AUDIOSRC_H_
#define AUDIOSRC_H_

#include <memory>
#include <string>
#include <vector>

#ifdef __cplusplus
extern "C" {
#endif
#include "SDL2/SDL.h"
#ifdef __cplusplus
}
#endif

#if defined(_WIN32)
#pragma comment(lib,"SDL2.lib")
#endif //defined(_WIN32)

#include "Network/Buffer.h"
#include "SDLAudioDevice.h"

/**
 * @brief 原始 PCM 数据源接口。
 *
 * AudioSRC 通过该接口获知「输入 PCM」的格式(采样格式/采样率/声道数)，
 * 并在 SDL 音频回调中按需拉取原始 PCM 数据。
 *
 * @note getPCMData() 会在 SDL 音频回调线程中被调用，实现方需自行保证线程安全。
 */
class AudioSRCDelegate {
public:
    virtual ~AudioSRCDelegate() {};

    /**
     * @brief 获取原始 PCM 的采样格式。
     * @return SDL 采样格式，如 AUDIO_S16(16 位有符号整型，本机字节序)。
     */
    virtual SDL_AudioFormat getPCMFormat() = 0;

    /**
     * @brief 获取原始 PCM 的采样率。
     * @return 采样率，单位 Hz，例如 8000、44100、48000。
     */
    virtual int getPCMSampleRate() = 0;

    /**
     * @brief 获取原始 PCM 的声道数。
     * @return 声道数，例如 1(单声道)、2(立体声)。
     */
    virtual int getPCMChannel() = 0;

    /**
     * @brief 拉取一段原始 PCM 数据。
     * @param buf  输出缓冲区，由调用方分配，长度至少为 size 字节。
     * @param size 期望获取的字节数。
     * @return 实际写入 buf 的字节数；数据不足时返回 0(本模块的实现是「要么给满，要么不给」)。
     */
    virtual int getPCMData(char *buf, int size) = 0;
};

/**
 * @brief PCM 重采样器：把 Delegate 提供的原始 PCM 转换为声卡输出格式。
 *
 * 工作流程：
 *  1. SDLAudioDevice::addChannel() 时调用 setOutputAudioConfig()，
 *     比较「输入格式(来自 Delegate)」与「输出格式(声卡实际参数)」：
 *     一致则直通；不一致则创建 SDL_AudioStream 负责转换；
 *  2. SDL 音频回调中 SDLAudioDevice::onReqPCM() 调用 getPCMData()：
 *     直通时直接从 Delegate 取数；否则不断从 Delegate 拉取「整帧」原始 PCM 送入 AudioStream，
 *     直到流中已转换的数据够 size 字节(或 Delegate 暂时没数据)，再一次性取出 size 字节。
 *
 * 为什么用 SDL_AudioStream 而不是 SDL_AudioCVT：
 *  - AudioStream 内部自带缓冲，只需按整帧送入，不需要手工反推长度、凑整帧、暂存多余输出；
 *  - SDL_AudioCVT 对单次转换的输入长度有隐含要求，而「按声卡回调长度反推的输入长度」很难总是满足：
 *    原生 SDL2 上长度不是整帧会切断采样帧，导致后续声道串位；
 *    在 sdl2-compat(SDL3 上的 SDL2 兼容层，Homebrew 的 sdl2 已默认是它)上做声道下混时，
 *    长度不满足其内部对齐(实测 6 声道 S16 需为 48 字节整数倍)会直接跳过转换，
 *    原始 5.1 数据被原样当作立体声输出(如 5.1 @44.1kHz 播放时 2/3 的帧为静音)；
 *    AudioStream 在原生 SDL2 与 sdl2-compat 上均工作正常。
 *  - 要求 SDL >= 2.0.7。
 *
 * @note 本类不持有 Delegate 的所有权，调用方需保证 Delegate 生命周期长于本对象
 *       (AudioPlayer 把自己作为 Delegate 传入，天然满足)。
 * @note 本类的 getPCMData() 只在 SDL 音频回调线程中被调用，内部成员无需加锁。
 */
class AudioSRC {
public:
    using Ptr = std::shared_ptr<AudioSRC>;

    /**
     * @brief 构造函数。
     * @param delegate 原始 PCM 数据源，不能为空，且生命周期需长于本对象。
     */
    AudioSRC(AudioSRCDelegate *);
    virtual ~AudioSRC();

    /**
     * @brief 设置是否启用本通道(是否参与混音输出)。
     * @param flag true：正常输出；false：getPCMData() 恒返回 0，相当于静音该通道。
     */
    void setEnableMix(bool flag);

    /**
     * @brief 设置声卡实际输出参数，并据此决定直通或创建转换流(SDL_AudioStream)。
     *
     * 由 SDLAudioDevice::addChannel() 调用，调用时机晚于 Delegate 的格式参数就绪。
     * 重复调用会释放旧的转换流并按新参数重建。
     *
     * @param cfg 声卡打开后的实际参数(SDL_OpenAudioDevice 返回的 obtained spec)。
     * @throw std::runtime_error SDL 不支持该格式转换(创建 AudioStream 失败)时抛出。
     */
    void setOutputAudioConfig(const SDL_AudioSpec &cfg);

    /**
     * @brief 获取已转换为声卡输出格式的 PCM 数据(SDL 音频回调线程调用)。
     * @param buf  输出缓冲区，长度至少为 size 字节。
     * @param size 期望获取的字节数，通常等于声卡一次回调所需的字节数。
     * @return 实际写入的字节数：成功时等于 size；通道被禁用或数据不足时返回 0。
     */
    int getPCMData(char *buf, int size);

private:
    /// 是否启用本通道，见 setEnableMix()
    bool _enabled = true;
    /// 原始 PCM 一个采样帧的字节数(声道数 × 每采样字节数)，送入 AudioStream 时必须按它对齐
    int _in_frame_bytes = 0;
    /// 输入/输出每秒字节数之比，用于估算凑够一次输出需要拉取多少原始数据
    double _in_out_ratio = 1.0;
    /// 从 Delegate 拉取原始 PCM 的临时缓冲区
    std::vector<char> _raw_buf;
    /// 原始 PCM 数据源(不持有所有权)
    AudioSRCDelegate *_delegate = nullptr;
    /// 格式转换流；为 nullptr 表示输入输出格式一致，直通不转换
    SDL_AudioStream *_stream = nullptr;
};

/**
 * @brief 单路 PCM 播放器：业务层直接使用的音频输出接口。
 *
 * 同时继承 AudioSRC(负责重采样输出)与 AudioSRCDelegate(提供原始 PCM)，
 * 内部用一个加锁的缓冲区连接「解码线程(生产者)」和「SDL 音频回调线程(消费者)」。
 *
 * 典型用法：
 * @code
 *   auto player = std::make_shared<AudioPlayer>();
 *   player->setup(44100, 2, AUDIO_S16);   // 声明输入 PCM 格式，并注册到声卡
 *   player->playPCM(data, len);           // 在解码回调中不断写入 PCM
 * @endcode
 *
 * @note 构造时会获取 SDLAudioDevice 单例并持有其 shared_ptr，保证本对象析构前声卡不会被释放。
 * @warning 若声卡尚未打开或机器上没有音频设备，setup() 会抛出 std::runtime_error，
 *          调用方需要捕获并降级为「无声播放」。
 */
class AudioPlayer : public AudioSRC, private AudioSRCDelegate{
public:
    /**
     * @brief 构造函数：获取并持有 SDLAudioDevice 单例。
     *
     * 此时尚未注册到声卡，不会输出声音，需要再调用 setup()。
     */
    AudioPlayer();

    /**
     * @brief 析构函数：从声卡的混音通道列表中移除自己。
     *
     * 移除时会持有声卡的通道锁，因此析构返回后 SDL 音频回调不会再访问本对象。
     */
    ~AudioPlayer() override;

    /**
     * @brief 声明输入 PCM 的格式，并把本通道注册到声卡开始播放。
     * @param sample_rate 输入 PCM 采样率(Hz)。
     * @param channel     输入 PCM 声道数。
     * @param format      输入 PCM 采样格式，例如 AUDIO_S16。
     * @throw std::runtime_error 声卡不可用(未就绪/无设备)或格式转换不受支持时抛出。
     * @note 只应调用一次；重复调用会重复设置参数并再次注册。
     */
    void setup(int sample_rate, int channel, SDL_AudioFormat format);

    /**
     * @brief 写入一段待播放的 PCM 数据(线程安全，通常在解码线程调用)。
     *
     * 数据被追加到内部缓冲区，由 SDL 音频回调异步取走播放。
     *
     * @param data PCM 数据，格式必须与 setup() 中声明的一致，且为交错(interleaved)排列。
     * @param size 数据字节数。
     * @note 内部缓冲区没有上限，若写入速度长期快于播放速度，延迟和内存都会持续增长。
     */
    void playPCM(const char *data, size_t size);

private:
    // ---------------- AudioSRCDelegate 接口实现 ----------------
    /// @return setup() 中设置的采样格式
    SDL_AudioFormat getPCMFormat() override;
    /// @return setup() 中设置的采样率
    int getPCMSampleRate() override;
    /// @return setup() 中设置的声道数
    int getPCMChannel() override;
    /**
     * @brief 从内部缓冲区取出 size 字节原始 PCM(SDL 音频回调线程调用，线程安全)。
     * @return 缓冲区数据不少于 size 时返回 size，否则返回 0 且不消耗任何数据。
     */
    int getPCMData(char *buf, int size) override;

private:
    /// 输入 PCM 采样率(Hz)与声道数，由 setup() 设置
    int _sample_rate, _channel;
    /// 输入 PCM 采样格式，由 setup() 设置
    SDL_AudioFormat _format;
    /// 保护 _buffer：playPCM() 在解码线程写，getPCMData() 在 SDL 音频回调线程读
    std::mutex _mtx;
    /// 待播放的原始 PCM 缓冲区(FIFO)
    toolkit::BufferLikeString _buffer;
    /// 持有声卡单例的强引用，保证本对象存活期间声卡不被销毁
    SDLAudioDevice::Ptr _device;
};

#endif /* AUDIOSRC_H_ */
