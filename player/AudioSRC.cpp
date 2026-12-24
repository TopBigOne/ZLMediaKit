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

AudioSRC::~AudioSRC() {}

void AudioSRC::setOutputAudioConfig(const SDL_AudioSpec &cfg) {
    // 输入参数：原始 PCM 的格式，由 Delegate 提供
    int freq = _delegate->getPCMSampleRate();
    int format = _delegate->getPCMFormat();
    int channels = _delegate->getPCMChannel();
    // 构建「输入格式 → 声卡输出格式」的转换器
    // 返回值：-1 表示不支持该转换；0 表示无需转换；1 表示需要转换
    if (-1 == SDL_BuildAudioCVT(&_audio_cvt, format, channels, freq, cfg.format, cfg.channels, cfg.freq)) {
        throw std::runtime_error("the format conversion is not supported, " + string(SDL_GetError()));
    }
    // 打印转换参数，便于排查音调异常、杂音等问题：
    //  - needed   ：是否需要转换(0/1)
    //  - rate_incr：采样率变化比例(输出采样率 / 输入采样率)
    //  - len_mult ：转换过程中缓冲区需要放大的倍数(工作缓冲区大小 = 输入长度 × len_mult)
    //  - len_ratio：输出长度与输入长度之比(输出字节数 ≈ 输入字节数 × len_ratio)
    InfoL << "audio cvt origin format, freq:" << freq << ", format:" << hex << format  << dec << ", channels:" << channels;
    InfoL << "audio cvt info, "
          << "needed:" << (int)_audio_cvt.needed
          << ", src_format:" << hex << (SDL_AudioFormat)_audio_cvt.src_format
          << ", dst_format:" << (SDL_AudioFormat)_audio_cvt.dst_format << dec
          << ", rate_incr:" << (double)_audio_cvt.rate_incr
          << ", len_mult:" << (int)_audio_cvt.len_mult
          << ", len_ratio:" << (double)_audio_cvt.len_ratio;
}

void AudioSRC::setEnableMix(bool flag) {
    _enabled = flag;
}

int AudioSRC::getPCMData(char *buf, int size) {
    if (!_enabled) {
        // 通道被禁用，不输出任何数据(声卡侧视为该通道无数据)
        return 0;
    }
    if (!_audio_cvt.needed) {
        //获取原始数据，不需要频率转换
        return _delegate->getPCMData(buf, size);
    }

    // ---------- 需要转换：先根据输出长度反推所需的原始数据长度 ----------

    //对应的未转换前pcm的长度
    auto original_size = (int) (size / _audio_cvt.len_ratio);
    if (original_size % 4 != 0) {
        //必须为4byte的整数(双通道16bit一个采样就4个字节)
        // 向上取整到 4 的倍数，保证不会切断一个完整的采样帧。
        // 注意：这里按 S16 双声道(4 字节/帧)写死，对单声道 S16 同样成立，
        // 但若输入是其它声道数/采样格式(如 S16 6 声道 = 12 字节/帧)，可能出现采样帧错位
        original_size = 4 * (original_size / 4) + 4;
    }

    //需要准备这么长的buf用于重采样
    // SDL_ConvertAudio 是原地转换，转换中间结果可能比输入更长，所以要按 len_mult 放大。
    // 声卡每次回调的 size 固定，因此通常只会在第一次调用时分配
    if ((int) (original_size * _audio_cvt.len_mult) != _buf_size) {
        _buf_size = original_size * _audio_cvt.len_mult;
        _buf.reset(new char[_buf_size], [](char *ptr) {
            delete[] ptr;
        });
        InfoL << "origin pcm buffer size is:" << original_size << ", target pcm buffer size is:" << size;
    }

    // 从 Delegate 拉取原始 PCM 到工作缓冲区(AudioPlayer 的实现是要么给满、要么返回 0)
    auto origin_size = _delegate->getPCMData(_buf.get(), original_size );
    if (!origin_size) {
        //获取数据失败
        // 通常是解码数据还没到(网络抖动/起播阶段)，本次回调输出静音
        TraceL << "get empty pcm data";
        return 0;
    }

    // 执行转换：输入为 buf[0, len)，结果原地写回 buf，转换后长度保存在 len_cvt
    _audio_cvt.buf = (Uint8 *) _buf.get();
    _audio_cvt.len = origin_size;
    if (0 != SDL_ConvertAudio(&_audio_cvt)) {
        WarnL << "SDL_ConvertAudio failed!";
        _audio_cvt.len_cvt = 0;
    }
    // 转换结果先追加到 _target_buf：由于 original_size 做了取整，
    // 每次转换输出的长度不一定恰好等于 size，多余部分留给下一次回调
    if (_audio_cvt.len_cvt) {
        _target_buf.append(_buf.get(), _audio_cvt.len_cvt);
    }
    if (_target_buf.size() < (size_t)size) {
        // 累积数据还不够一次输出，本次返回 0(输出静音)，数据保留到下次
        return 0;
    }
    // 输出 size 字节，并从暂存区头部移除已输出的数据
    memcpy(buf, _target_buf.data(), size);
    _target_buf.erase(0, size);
    return size;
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
