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
 * @file SDLAudioDevice.h
 * @brief 基于 SDL2 的声卡封装：负责打开音频设备、多路混音和 PCM 输出。
 *
 * 整个进程只有一个 SDLAudioDevice 单例，对应一个 SDL 音频设备。
 * 每个 AudioSRC(通常是 AudioPlayer)作为一个「通道」注册进来，
 * SDL 音频回调线程周期性地调用 onReqPCM()，从所有通道拉取 PCM 并混音后写给声卡。
 */

#ifndef SDLAUDIOMIXER_SDLAUDIODEVICE_H_
#define SDLAUDIOMIXER_SDLAUDIODEVICE_H_

#include <mutex>
#include <memory>
#include <atomic>
#include <thread>
#include <stdexcept>
#include <unordered_set>

/// 期望的声卡采样率(Hz)，实际值以 SDL_OpenAudioDevice 返回为准
#define DEFAULT_SAMPLERATE 48000
/// 期望的声卡采样格式：16 位有符号整型，本机字节序
#define DEFAULT_FORMAT AUDIO_S16
/// 期望的声卡声道数：立体声
#define DEFAULT_CHANNEL 2
/// 期望的每次回调采样帧数(必须是 2 的幂)。越大越不容易断音，但延迟越高：
/// 2048 帧 @48kHz ≈ 42.7ms
#define DEFAULT_SAMPLES 2048


class AudioSRC;

/**
 * @brief SDL 声卡单例：实现多路 PCM 混音与播放。
 *
 * 线程模型：
 *  - 构造函数启动一个后台线程(_init_thread)异步打开声卡，避免阻塞调用线程；
 *  - addChannel()/delChannel() 可在任意线程调用(实际在 poller 线程或析构线程)；
 *  - onReqPCM() 运行在 SDL 内部的音频回调线程。
 *  三者通过 _channel_mtx 互斥访问 _channels。
 *
 * 状态：
 *  - _device == 0：声卡尚未就绪或打开失败，此时 addChannel() 会抛异常；
 *  - _device != 0：声卡可用，有通道时播放，无通道时暂停。
 *
 * @note 继承 enable_shared_from_this，使 AudioPlayer 能通过 shared_from_this()
 *       持有单例的强引用，避免进程退出时单例先于 AudioPlayer 析构。
 */
class SDLAudioDevice : public std::enable_shared_from_this<SDLAudioDevice>{
public:
    using Ptr = std::shared_ptr<SDLAudioDevice>;

    /**
     * @brief 析构函数：等待初始化线程结束，然后关闭声卡。
     */
    ~SDLAudioDevice();

    /**
     * @brief 获取单例(由 INSTANCE_IMP 宏实现，首次调用时构造)。
     *
     * 首次调用会触发声卡的异步初始化。建议在程序启动早期调用一次进行预热，
     * 以便真正需要播放时声卡已经就绪。
     */
    static SDLAudioDevice &Instance();

    /**
     * @brief 注册一路音频通道，使其参与混音输出。
     *
     * 会先用声卡的实际参数调用 chn->setOutputAudioConfig() 构建重采样器；
     * 若这是第一个通道，则恢复(unpause)声卡播放。
     *
     * @param chn 音频通道，不持有所有权；调用方必须在其销毁前调用 delChannel()。
     * @throw std::runtime_error 声卡尚未就绪或打开失败；或该通道的格式转换不受支持。
     */
    void addChannel(AudioSRC *chn);

    /**
     * @brief 移除一路音频通道。
     *
     * 若移除后没有任何通道，则暂停声卡，SDL 不再回调 onReqPCM()。
     * 函数返回后，SDL 音频回调不会再访问 chn。
     *
     * @param chn 待移除的通道；不存在时无副作用。
     */
    void delChannel(AudioSRC *chn);

private:
    /**
     * @brief 私有构造函数：启动后台线程异步打开声卡。
     */
    SDLAudioDevice();

    /**
     * @brief SDL 音频回调：从所有通道拉取 PCM，混音后填充到 stream。
     *
     * 运行在 SDL 音频回调线程，必须在 len 对应的时长内返回，否则会断音。
     *
     * @param stream 声卡输出缓冲区，函数返回前必须写满 len 字节。
     * @param len    需要填充的字节数(= samples × channels × 每采样字节数)。
     */
    void onReqPCM(char *stream, int len);

private:
    /// SDL 音频设备 ID；0 表示未就绪/不可用。由初始化线程以 release 语义写入，
    /// 读取方以 acquire 语义读取，保证读到非 0 时 _audio_config/_play_buf 已就绪
    std::atomic<SDL_AudioDeviceID> _device{ 0 };
    /// 混音临时缓冲区，大小为声卡一次回调所需字节数(_audio_config.size)
    std::shared_ptr<char> _play_buf;
    /// 声卡实际参数(SDL_OpenAudioDevice 返回的 obtained spec)
    SDL_AudioSpec _audio_config;
    /// 保护 _channels，在 add/delChannel() 与 SDL 音频回调 onReqPCM() 之间互斥。
    /// 使用递归锁，同一线程重复加锁不会死锁
    std::recursive_mutex _channel_mtx;
    /// 已注册的音频通道集合(不持有所有权)
    std::unordered_set<AudioSRC *> _channels;
    /// 异步打开声卡的后台线程
    std::thread _init_thread;
};

#endif /* SDLAUDIOMIXER_SDLAUDIODEVICE_H_ */
