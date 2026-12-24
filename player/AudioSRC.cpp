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
 * @file AudioSRC.cpp
 * @brief AudioSRC(重采样)与 AudioPlayer(单路 PCM 播放器)的实现。
 */

#include "Util/logger.h"
#include "AudioSRC.h"
#include "SDLAudioDevice.h"

using namespace std;
using namespace toolkit;

AudioSRC::AudioSRC(AudioSRCDelegate *del) {
    _delegate = del;
}

AudioSRC::~AudioSRC() {
    if (_stream) {
        SDL_FreeAudioStream(_stream);
        _stream = nullptr;
    }
}

void AudioSRC::setOutputAudioConfig(const SDL_AudioSpec &cfg) {
    // 输入参数：原始 PCM 的格式，由 Delegate 提供
    int freq = _delegate->getPCMSampleRate();
    SDL_AudioFormat format = _delegate->getPCMFormat();
    int channels = _delegate->getPCMChannel();
    InfoL << "audio src origin format, freq:" << freq << ", format:" << hex << format << dec << ", channels:" << channels
          << " -> device format, freq:" << cfg.freq << ", format:" << hex << cfg.format << dec
          << ", channels:" << (int)cfg.channels;

    // 支持重复调用：先释放旧的转换流
    if (_stream) {
        SDL_FreeAudioStream(_stream);
        _stream = nullptr;
    }

    // 一个输入采样帧的字节数：送入 AudioStream 的数据必须是它的整数倍，
    // 否则 SDL 会报 "Can't add partial sample frames" 并拒收
    _in_frame_bytes = channels * SDL_AUDIO_BITSIZE(format) / 8;
    // 输入/输出每秒字节数之比：估算「要输出 N 字节，大约需要多少原始字节」
    double in_bytes_per_sec = (double)freq * _in_frame_bytes;
    double out_bytes_per_sec = (double)cfg.freq * cfg.channels * SDL_AUDIO_BITSIZE(cfg.format) / 8;
    _in_out_ratio = in_bytes_per_sec / out_bytes_per_sec;

    if (format == cfg.format && channels == cfg.channels && freq == cfg.freq) {
        // 格式完全一致，直通不转换
        InfoL << "audio src passthrough";
        return;
    }

    // 创建格式转换流：可同时处理采样格式、声道数(上混/下混)和采样率的转换
    _stream = SDL_NewAudioStream(format, channels, freq, cfg.format, cfg.channels, cfg.freq);
    if (!_stream) {
        throw std::runtime_error("the format conversion is not supported, " + string(SDL_GetError()));
    }
    InfoL << "audio src convert by SDL_AudioStream, in frame bytes:" << _in_frame_bytes << ", in/out ratio:" << _in_out_ratio;
}

void AudioSRC::setEnableMix(bool flag) {
    _enabled = flag;
}

int AudioSRC::getPCMData(char *buf, int size) {
    if (!_enabled) {
        // 通道被禁用，不输出任何数据(声卡侧视为该通道无数据)
        return 0;
    }
    if (!_stream) {
        //获取原始数据，不需要频率转换
        return _delegate->getPCMData(buf, size);
    }

    // ---------- 需要转换：从 Delegate 拉取原始 PCM 送入转换流，直到可输出 size 字节 ----------
    // 重采样滤波器会暂扣少量尾部数据，所以一次送入不一定立刻得到足量输出，需要循环补数据
    int available;
    while ((available = SDL_AudioStreamAvailable(_stream)) < size) {
        // 估算还缺多少原始数据，并向上取整到整帧
        int need = (int)((size - available) * _in_out_ratio) + _in_frame_bytes;
        need = (need + _in_frame_bytes - 1) / _in_frame_bytes * _in_frame_bytes;
        if ((int)_raw_buf.size() < need) {
            _raw_buf.resize(need);
        }
        // AudioPlayer 的实现是要么给满、要么返回 0；整帧请求、整帧返回，因此送入流的数据总是帧对齐的
        int got = _delegate->getPCMData(_raw_buf.data(), need);
        if (!got) {
            // 原始数据不足(网络抖动/起播阶段)，已送入流的数据保留到下次回调
            break;
        }
        if (0 != SDL_AudioStreamPut(_stream, _raw_buf.data(), got)) {
            WarnL << "SDL_AudioStreamPut failed: " << SDL_GetError();
            break;
        }
    }
    if (available < size) {
        // 累积的转换结果还不够一次输出，本次返回 0(输出静音)
        return 0;
    }
    // 取出 size 字节转换后的 PCM
    return SDL_AudioStreamGet(_stream, buf, size) == size ? size : 0;
}

////////////////////////////////////////////////////////////////////////

// 把自己作为 Delegate 传给基类 AudioSRC：AudioSRC 通过 AudioSRCDelegate 接口
// 回调本类的私有 getPCMFormat()/getPCMData() 等函数获取原始 PCM。
// 注意：此时 AudioPlayer 部分尚未构造完成，基类构造函数里只能保存指针，不能调用虚函数
AudioPlayer::AudioPlayer() : AudioSRC(this) {
    // 获取声卡单例的强引用(单例由 shared_ptr 管理，因此可以 shared_from_this)
    _device = SDLAudioDevice::Instance().shared_from_this();
}

AudioPlayer::~AudioPlayer() {
    // 从声卡移除自己。delChannel 持有通道锁，返回后 SDL 音频回调不会再访问本对象
    _device->delChannel(this);
}

void AudioPlayer::setup(int sample_rate, int channel, SDL_AudioFormat format) {
    // 先保存输入格式：addChannel 内部会调用 setOutputAudioConfig()，
    // 后者通过 Delegate 接口读取这些参数来构建转换器
    _sample_rate = sample_rate;
    _channel = channel;
    _format = format;
    // 注册到声卡开始播放；声卡不可用或格式不支持时抛异常
    _device->addChannel(this);
}

SDL_AudioFormat AudioPlayer::getPCMFormat() {
    return _format;
}

int AudioPlayer::getPCMSampleRate() {
    return _sample_rate;
}

int AudioPlayer::getPCMChannel() {
    return _channel;
}

int AudioPlayer::getPCMData(char *buf, int size) {
    // SDL 音频回调线程调用，与 playPCM() 互斥
    lock_guard<mutex> lck(_mtx);
    if (_buffer.size() < (size_t)size) {
        // 数据不足：不做部分输出，保留现有数据等待更多 PCM 到来
        return 0;
    }
    // 从缓冲区头部取出 size 字节(FIFO)
    memcpy(buf, _buffer.data(), size);
    _buffer.erase(0, size);
    return size;
}

void AudioPlayer::playPCM(const char *data, size_t size) {
    // 解码线程调用，与 getPCMData() 互斥；只追加数据，不做任何格式处理
    lock_guard<mutex> lck(_mtx);
    _buffer.append(data, size);
}
