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
 * @file test_player.cpp
 * @brief zl 自带的简易播放器：拉流 → FFmpeg 解码 → SDL 渲染/播放。
 *
 * 用法：
 * @code
 *   ./test_player url [rtp_type] [play_track]
 *     url        播放地址，支持 rtsp/rtmp/hls/http-flv 等 MediaPlayer 支持的协议
 *     rtp_type   rtsp 的 rtp 传输方式：0 = TCP(默认)，1 = UDP，2 = 组播
 *     play_track rtsp 只播放指定 track：0 = 不指定(默认)，1 = 仅视频，2 = 仅音频
 *   例：./test_player rtsp://admin:123456@127.0.0.1/live/0 0
 * @endcode
 *
 * 数据流与线程模型：
 * @code
 *   [poller 线程]  MediaPlayer 拉流、解封装 → Track::inputFrame → addDelegate 回调
 *                    ├─ 视频帧 → FFmpegDecoder(异步，独立解码线程)
 *                    │            └─ setOnDecode → SDLDisplayerHelper::doTask 投递到主线程
 *                    └─ 音频帧 → FFmpegDecoder(音频不启用解码线程，在 poller 线程同步解码)
 *                                 └─ setOnDecode → FFmpegSwr 转为 S16 → AudioPlayer::playPCM
 *   [主线程]       SDLDisplayerHelper::runLoop() 执行渲染任务 YuvDisplayer::displayYUV
 *   [SDL 音频线程] SDLAudioDevice::onReqPCM() 从 AudioPlayer 拉取 PCM 输出到声卡
 * @endcode
 */

#include <signal.h>
#include "Util/logger.h"
#include "Util/util.h"
#include <iostream>
#include "Common/config.h"
#include "Rtsp/UDPServer.h"
#include "Player/MediaPlayer.h"
#include "Util/onceToken.h"
#include "Codec/Transcode.h"
#include "YuvDisplayer.h"
#include "AudioSRC.h"
using namespace std;
using namespace toolkit;
using namespace mediakit;

#ifdef WIN32
#include <TCHAR.h>

// MSVC CRT 提供的全局变量，保存进程的命令行参数(WinMain 本身不直接提供 argc/argv)
extern int __argc;
extern TCHAR** __targv;

// Windows 下以 /SUBSYSTEM:WINDOWS 链接(见 CMakeLists.txt)，入口为 WinMain，
// 默认没有控制台窗口，因此需要手动创建控制台并重定向标准输入输出，才能看到日志
int WINAPI WinMain(HINSTANCE hInstance, HINSTANCE hPrevInstanc, LPSTR lpCmdLine, int nShowCmd) {
    int argc = __argc;
    char **argv = __targv;

    //1. 首先调用AllocConsole创建一个控制台窗口
    AllocConsole();

    //2. 但此时调用cout或者printf都不能正常输出文字到窗口（包括输入流cin和scanf）, 所以需要如下重定向输入输出流：
    FILE* stream;
    freopen_s(&stream, "CON", "r", stdin);//重定向输入流
    freopen_s(&stream, "CON", "w", stdout);//重定向输入流

    // 清除流缓冲区, 在win11上还是无法输出文字，需要在加入如下代码
    std::cin.clear();
    std::cout.clear();

    //3. 如果我们需要用到控制台窗口句柄，可以调用FindWindow取得：
    HWND _consoleHwnd;
    SetConsoleTitleA("test_player");//设置窗口名
#else
#include <unistd.h>
int main(int argc, char *argv[]) {
#endif
    // 播放地址，同时用作窗口标题。
    // 未传参时 argv[1] 为 NULL(C/C++ 标准保证 argv[argc] == NULL)，下方参数检查会直接退出
    static char *url = argv[1];
    // 用独立作用域包住播放器相关对象，保证它们在 sleep(1) 之前析构
    {
        // 设置退出信号处理函数
        // Ctrl+C 时通知主线程退出 SDL 事件循环(shutdown 只是投递任务，可在信号处理函数中调用)
        signal(SIGINT, [](int) { SDLDisplayerHelper::Instance().shutdown(); });
        // 设置日志
        // 输出到控制台，并使用异步写日志，避免日志 IO 阻塞拉流/解码线程
        Logger::Instance().add(std::make_shared<ConsoleChannel>());
        Logger::Instance().setWriter(std::make_shared<AsyncLogWriter>());

        // 参数检查：至少需要一个播放地址
        if (argc < 2) {
            ErrorL << "\r\n测试方法：./test_player rtxp_url [rtp_type] [play_track]\r\n"
                   << "例如：./test_player rtsp://admin:123456@127.0.0.1/live/0 0\r\n";
            return 0;
        }

        // 通用播放器：根据 url 协议自动选择 RTSP/RTMP/HLS/HTTP-FLV 等具体实现
        auto player = std::make_shared<MediaPlayer>();
        // sdl要求在main线程初始化
        // 构造 YuvDisplayer 会触发 SDL_Init(视频 + 音频子系统)
        auto displayer = std::make_shared<YuvDisplayer>(nullptr, url);
        // 回调中只持有弱引用，避免 player → 回调 → player 的循环引用导致无法释放
        weak_ptr<MediaPlayer> weakPlayer = player;
        // 播放结果回调(在 poller 线程触发)：成功时 ex 为空，失败时 ex 携带错误原因
        player->setOnPlayResult([weakPlayer, displayer](const SockException &ex) {
            InfoL << "OnPlayResult:" << ex.what();
            auto strongPlayer = weakPlayer.lock();
            if (ex || !strongPlayer) {
                // 播放失败，或播放器已被销毁
                return;
            }

            // 获取音视频 Track。第二个参数 trackReady = false 表示即使 Track 尚未 ready
            // (如还没收到 SPS/PPS)也返回，配合 kWaitTrackReady = false 实现秒开
            auto videoTrack = dynamic_pointer_cast<VideoTrack>(strongPlayer->getTrack(TrackVideo, false));
            auto audioTrack = dynamic_pointer_cast<AudioTrack>(strongPlayer->getTrack(TrackAudio, false));

            // ==================== 视频：解码 → 主线程渲染 ====================
            if (videoTrack) {
                // 根据 Track 的编码类型(H264/H265 等)创建 FFmpeg 解码器
                auto decoder = std::make_shared<FFmpegDecoder>(videoTrack);
                // 解码完成回调(运行在解码线程)：把渲染任务投递到主线程执行
                decoder->setOnDecode([displayer](const FFmpegFrame::Ptr &yuv) {
                    SDLDisplayerHelper::Instance().doTask([yuv, displayer]() {
                        // sdl要求在main线程渲染
                        displayer->displayYUV(yuv->get());
                        // 返回 true 表示继续运行事件循环
                        return true;
                    });
                });
                // 监听 Track 输出的每一帧编码数据，送入解码器
                // inputFrame(frame, live, async)：
                //   live  = false：不丢弃延迟过大的解码帧
                //   async = true ：视频使用独立线程异步解码，避免阻塞 poller 线程
                // decoder 被 lambda 持有，其生命周期跟随 Track
                videoTrack->addDelegate([decoder](const Frame::Ptr &frame) { return decoder->inputFrame(frame, false, true); });
            }

            // ==================== 音频：解码 → 转 S16 → 声卡播放 ====================
            if (audioTrack) {
                // 声卡不可用(未就绪/无设备)或格式不支持时会抛异常，此时降级为只播视频
                try {
                    auto decoder = std::make_shared<FFmpegDecoder>(audioTrack);
                    auto audio_player = std::make_shared<AudioPlayer>();
                    // FFmpeg解码时已经统一转换为16位整型pcm
                    // (实际由下方的 FFmpegSwr 转换为 S16 交错格式，采样率/声道数保持与 Track 一致；
                    //  与声卡实际参数之间的差异由 AudioPlayer 内部的 AudioSRC 再做重采样)
                    audio_player->setup(audioTrack->getAudioSampleRate(), audioTrack->getAudioChannel(), AUDIO_S16);
                    // 采样格式转换器，延迟到收到第一帧解码数据时再创建，
                    // 因为需要用解码器实际输出的声道布局和采样率来初始化
                    FFmpegSwr::Ptr swr;

                    // swr 按值捕获并声明 mutable：lambda 内部持有自己的 swr 副本，
                    // 首帧创建后在后续回调中复用
                    decoder->setOnDecode([audio_player, swr](const FFmpegFrame::Ptr &frame) mutable {
                        if (!swr) {
                            // 输出格式固定为 S16，采样率/声道布局沿用解码器输出。
                            // libavcodec >= 61(FF_CODEC_VER_7_1)已移除 channels/channel_layout 字段，
                            // 改用 AVChannelLayout(ch_layout)描述声道信息
#if LIBAVCODEC_VERSION_INT >= FF_CODEC_VER_7_1
                            swr = std::make_shared<FFmpegSwr>(AV_SAMPLE_FMT_S16, &(frame->get()->ch_layout), frame->get()->sample_rate);
#else
                            swr = std::make_shared<FFmpegSwr>(AV_SAMPLE_FMT_S16, frame->get()->channels, frame->get()->channel_layout, frame->get()->sample_rate);
#endif
                        }
                        // 转换为 S16 交错格式(所有声道数据在 data[0] 中交替排列)
                        auto pcm = swr->inputFrame(frame);
                        // 有效 PCM 字节数 = 采样帧数 × 声道数 × 每个采样的字节数(S16 为 2)
                        auto len = pcm->get()->nb_samples * pcm->getChannels() * av_get_bytes_per_sample((enum AVSampleFormat)pcm->get()->format);
                        // 写入播放缓冲区，由 SDL 音频线程异步取走播放
                        // 上限必须取「转换后」pcm 的 linesize[0](交错格式下即整块数据缓冲区大小)；
                        // 不能取转换前 frame 的：输入为 FLTP 等平面格式时它只是单个声道平面的大小，
                        // 声道数 > 2(如 5.1)时会把每帧数据截掉一大半
                        audio_player->playPCM((const char *)(pcm->get()->data[0]), MIN(len, pcm->get()->linesize[0]));
                    });
                    // 监听音频编码帧并送入解码器。
                    // 虽然 async = true，但 FFmpegDecoder 只对视频启用解码线程，音频实际在 poller 线程同步解码
                    audioTrack->addDelegate([decoder](const Frame::Ptr &frame) { return decoder->inputFrame(frame, false, true); });
                } catch (const std::exception &ex) {
                    WarnL << "audio output disabled: " << ex.what();
                }
            }
        });

        // 播放中断回调(如推流端断开、网络异常)，这里只打印日志
        player->setOnShutdown([](const SockException &ex) { WarnL << "play shutdown: " << ex.what(); });
        // ---------- 播放器参数，需在 play() 之前设置 ----------
        // 不等待track ready再回调播放成功事件，这样可以加快秒开速度
        (*player)[Client::kWaitTrackReady] = false;
        // rtsp 播放指定 track：0 = 不指定(音视频都播)，1 = 仅视频，2 = 仅音频
        (*player)[Client::kPlayTrack] = 0;
        if (argc > 2) {
            // rtsp 的 rtp 传输方式：0 = TCP，1 = UDP，2 = 组播
            (*player)[Client::kRtpType] = atoi(argv[2]);
        }
        if (argc > 3) {
            (*player)[Client::kPlayTrack] = atoi(argv[3]);
        }
		
		// 提前触发 SDL 音频设备异步初始化(后台线程)
        // 某些平台在无音频设备时 SDL_OpenAudioDevice 会长时间阻塞
        // (如 Windows WASAPI 约 16 秒)，提前启动确保 play 回调时已就绪
        try {
            SDLAudioDevice::Instance();
        } catch (const std::exception &ex) {
            WarnL << "SDL audio device pre-init failed: " << ex.what();
        }
		
        // 开始异步拉流(立即返回，结果通过 setOnPlayResult 回调通知)
        player->play(argv[1]);
        // 主线程进入 SDL 事件循环并阻塞，直到关闭窗口或 Ctrl+C
        SDLDisplayerHelper::Instance().runLoop();
    }
    // 走到这里时 player、displayer 已析构；
    // 稍等片刻，让异步日志线程把剩余日志输出完、后台线程完成收尾
    sleep(1);
    return 0;
}

