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
 * @file SDLAudioDevice.cpp
 * @brief SDLAudioDevice 的实现：异步打开声卡、通道管理与多路混音。
 */

#include "Util/logger.h"
#include "AudioSRC.h"
#include "SDLAudioDevice.h"

using namespace std;
using namespace toolkit;

// 生成 SDLAudioDevice::Instance()：内部用函数级 static shared_ptr 保存单例，
// 首次调用时构造(C++11 起线程安全)，进程退出时随静态对象析构
INSTANCE_IMP(SDLAudioDevice);

SDLAudioDevice::~SDLAudioDevice() {
    // 必须先等初始化线程结束：该线程会写 _device/_audio_config/_play_buf，
    // 不等待的话可能在本对象析构后继续访问 this
    if (_init_thread.joinable()) {
        _init_thread.join();
    }
    // 关闭声卡。SDL_CloseAudioDevice 会等待正在执行的音频回调返回
    auto dev = _device.load();
    if (dev) {
        SDL_CloseAudioDevice(dev);
        _device = 0;
    }
}

SDLAudioDevice::SDLAudioDevice() {
    // 将 SDL_OpenAudioDevice 放到后台线程异步执行, 防止主线程(SDL事件循环)和 event poller 线程阻塞
    // 在Windows下没声卡/设备异常时，SDL_OpenAudioDevice()会阻塞
    // 在 Linux(PulseAudio/ALSA) 和 macOS(CoreAudio) 上通常秒回，几乎无开销
    _init_thread = std::thread([this]() {
        // 1. 填写期望的声卡参数
        SDL_AudioSpec wanted_spec;
        wanted_spec.freq = DEFAULT_SAMPLERATE;      // 采样率
        wanted_spec.format = DEFAULT_FORMAT;        // 采样格式
        wanted_spec.channels = DEFAULT_CHANNEL;     // 声道数
        wanted_spec.silence = 0;                    // 静音值(输出参数，由 SDL 计算填写)
        wanted_spec.samples = DEFAULT_SAMPLES;      // 每次回调的采样帧数
        wanted_spec.userdata = this;                // 透传给回调的用户数据
        // 音频回调：运行在 SDL 内部音频线程，声卡需要数据时被调用。
        // 无捕获的 lambda 可隐式转换为 C 函数指针，通过 userdata 找回 this
        wanted_spec.callback = [](void *userdata, Uint8 *stream, int len) {
            SDLAudioDevice *_this = (SDLAudioDevice *)userdata;
            _this->onReqPCM((char *)stream, len);
        };

        // 2. 打开默认音频设备(device = NULL)，iscapture = 0 表示播放而非录音
        //    第一次：allowed_changes = 0，要求 SDL 严格按 wanted_spec 打开，
        //            硬件不支持时由 SDL 内部做格式转换，回调拿到的仍是 wanted_spec 格式；
        //    失败后：SDL_AUDIO_ALLOW_ANY_CHANGE，允许 SDL 修改任意参数以适配硬件，
        //            实际参数通过 audio_config 返回，后续重采样以它为准
        SDL_AudioSpec audio_config;
        auto dev = SDL_OpenAudioDevice(NULL, 0, &wanted_spec, &audio_config, 0);
        if (dev <= 0)
            dev = SDL_OpenAudioDevice(NULL, 0, &wanted_spec, &audio_config, SDL_AUDIO_ALLOW_ANY_CHANGE);
        if (dev <= 0) {
            // 打开失败(如无声卡)：保持 _device == 0，后续 addChannel() 会抛异常，播放器降级为无声播放
            WarnL << "SDL_OpenAudioDevice failed, audio output disabled: " << SDL_GetError();
            return;
        }

        // 3. 打印声卡实际参数，便于排查重采样相关问题
        //    size = samples × channels × 每采样字节数，即每次回调需要填充的字节数
        InfoL << "actual audioSpec, " << "freq:" << audio_config.freq
              << ", format:" << hex << audio_config.format << dec
              << ", channels:" << (int)audio_config.channels
              << ", samples:" << audio_config.samples
              << ", pcm size:" << audio_config.size;

        // 4. 发布声卡状态
        // 先设置 _audio_config 和 _play_buf，再设置 _device (release)
        // 这样 addChannel 读到 _device != 0 时，_audio_config 和 _play_buf 已就绪
        _audio_config = audio_config;
        _play_buf.reset(new char[audio_config.size], [](char *ptr) {
            delete[] ptr;
        });
        // 注意：SDL_OpenAudioDevice 打开后设备默认处于暂停状态，
        // 要等第一个通道 addChannel() 时才 unpause 开始回调
        _device.store(dev, std::memory_order_release);
    });
}

void SDLAudioDevice::addChannel(AudioSRC *chn) {
    // acquire 与初始化线程中的 release 配对：读到非 0 即可安全使用 _audio_config/_play_buf
    auto dev = _device.load(std::memory_order_acquire);
    if (dev == 0) {
        throw std::runtime_error("SDL audio device not available (not ready or no audio device)");
    }
    lock_guard<recursive_mutex> lck(_channel_mtx);
    if (_channels.empty()) {
        // 第一个通道加入，恢复声卡播放(SDL 开始周期性调用 onReqPCM)
        SDL_PauseAudioDevice(dev, false);
    }
    // 用声卡实际参数构建该通道的重采样器；格式不支持时抛异常，此时通道不会被加入
    chn->setOutputAudioConfig(_audio_config);
    _channels.emplace(chn);
}

void SDLAudioDevice::delChannel(AudioSRC *chn) {
    // 持锁移除：onReqPCM 遍历 _channels 时也持有同一把锁，
    // 因此本函数返回后音频回调不会再访问 chn，调用方可以安全销毁它
    lock_guard<recursive_mutex> lck(_channel_mtx);
    _channels.erase(chn);
    auto dev = _device.load();
    if (_channels.empty() && dev) {
        // 没有任何通道，暂停声卡以停止回调，节省 CPU
        SDL_PauseAudioDevice(dev, true);
    }
}

void SDLAudioDevice::onReqPCM(char *stream, int len) {
    // 运行在 SDL 音频回调线程，持锁期间 add/delChannel 会被阻塞
    lock_guard<recursive_mutex> lck(_channel_mtx);
    int size;
    // 已成功输出数据的通道个数，用于区分「首个有效通道」和「后续通道」
    int channel = 0;
    for (auto &chn : _channels) {
        if (channel == 0) {
            // 第一个有数据的通道：直接拷贝到输出缓冲区，覆盖上一次回调残留的数据
            size = chn->getPCMData(_play_buf.get(), len);
            if (size) {
                memcpy(stream, _play_buf.get(), size);
            }
        } else {
            // 后续通道：按声卡实际采样格式叠加混音到输出缓冲区
            // 注意：不能用 SDL_MixAudio，它只认旧接口 SDL_OpenAudio() 打开的设备(ID 固定为 1)，
            // 而本类用 SDL_OpenAudioDevice() 打开的设备 ID 从 2 开始，
            // SDL_MixAudio 会报 "Invalid audio device ID" 并直接返回，什么都不混
            size = chn->getPCMData(_play_buf.get(), len);
            if (size) {
                SDL_MixAudioFormat((Uint8 *) stream, (Uint8 *) _play_buf.get(), _audio_config.format, size, SDL_MIX_MAXVOLUME);
            }
        }
        // 只有真正拿到数据的通道才计数；没数据的通道(缓冲不足/被禁用)直接跳过
        if (size) {
            channel++;
        }
    }

    if (!channel) {
        // 所有通道都没有数据：输出静音，避免声卡播放上一次的残留数据产生杂音
        memset(stream, 0, len);
    }
}

