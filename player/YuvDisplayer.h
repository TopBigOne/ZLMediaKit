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
 * @file YuvDisplayer.h
 * @brief 基于 SDL2 的 YUV 视频渲染，以及「主线程任务队列」辅助类。
 *
 * SDL 要求窗口/渲染相关的 API 在主线程(调用 SDL_Init 的线程)中调用，
 * 而解码回调运行在解码线程。因此：
 *  - SDLDisplayerHelper：主线程事件循环 + 任务队列，其它线程通过 doTask() 把渲染任务投递到主线程执行；
 *  - YuvDisplayer      ：负责创建窗口/渲染器/纹理，并把 AVFrame(YUV420P / NV12) 绘制到窗口上。
 *
 * 典型用法：
 * @code
 *   // 主线程
 *   auto displayer = std::make_shared<YuvDisplayer>(nullptr, "title");
 *   // 解码线程
 *   SDLDisplayerHelper::Instance().doTask([frame, displayer]() {
 *       displayer->displayYUV(frame->get());
 *       return true;               // 返回 false 会退出事件循环
 *   });
 *   // 主线程阻塞运行事件循环，直到窗口关闭或 shutdown()
 *   SDLDisplayerHelper::Instance().runLoop();
 * @endcode
 */

#ifndef YUVDISPLAYER_H_
#define YUVDISPLAYER_H_
#include <stdexcept>
#include "Util/onceToken.h"
#ifdef __cplusplus
extern "C" {
#endif
#include "SDL2/SDL.h"
#include "libavcodec/avcodec.h"
#ifdef __cplusplus
}
#endif

#if defined(_WIN32)
#pragma comment(lib,"SDL2.lib")
#endif //defined(_WIN32)

/// 自定义 SDL 事件类型：通知主线程事件循环「任务队列中有新任务」。
/// SDL_USEREVENT 之后的值保留给应用自定义使用
#define REFRESH_EVENT   (SDL_USEREVENT + 1)

/**
 * @brief SDL 主线程任务调度器(单例)。
 *
 * 原理：任意线程调用 doTask() 把任务放入队列，并向 SDL 事件队列推送一个 REFRESH_EVENT；
 * 主线程在 runLoop() 中阻塞等待 SDL 事件，每收到一个 REFRESH_EVENT 就取出一个任务执行。
 * 任务返回 false 时退出事件循环。
 *
 * @note runLoop() 必须在主线程(调用 SDL_Init 的线程)中调用。
 * @note 每次 doTask() 对应一个 REFRESH_EVENT，事件与任务一一对应。
 */
class SDLDisplayerHelper
{
public:
    /**
     * @brief 获取单例。
     *
     * 使用 new 出来的裸指针而非 static 对象，以便在 SDL_Quit() 之前
     * 通过 Destory() 主动控制其销毁时机。
     */
    static SDLDisplayerHelper &Instance(){
        static SDLDisplayerHelper *instance(new SDLDisplayerHelper);
        return *instance;
    }

    /**
     * @brief 销毁单例(由 YuvDisplayer 中 onceToken 的析构回调在 SDL_Quit() 前调用)。
     * @warning 销毁后不能再调用 Instance()，否则访问的是已释放的对象。
     */
    static void Destory(){
        delete &Instance();
    }

    /**
     * @brief 投递一个任务到主线程执行(线程安全，可在任意线程调用)。
     * @tparam FUN 可调用对象，签名需兼容 bool()。
     * @param f 任务；返回 true 表示继续运行事件循环，返回 false 表示退出 runLoop()。
     * @note SDL_PushEvent 本身是线程安全的。
     */
    template<typename FUN>
    void doTask(FUN &&f){
        {
            std::lock_guard<std::mutex> lck(_mtxTask);
            _taskList.emplace_back(f);
        }
        // 推送一个自定义事件唤醒主线程的 SDL_WaitEvent
        SDL_Event event;
        event.type = REFRESH_EVENT;
        SDL_PushEvent(&event);
    }

    /**
     * @brief 运行主线程事件循环(阻塞)。
     *
     * 退出条件：
     *  - 某个任务返回 false(例如 shutdown() 投递的任务)；
     *  - 收到 SDL_QUIT 事件(例如用户关闭了窗口)。
     */
    void runLoop(){
        bool flag = true;
        std::function<bool ()> task;
        SDL_Event event;
        while(flag){
            // 阻塞等待下一个 SDL 事件(窗口事件、键盘鼠标事件、自定义事件等)
            SDL_WaitEvent(&event);
            switch (event.type){
                case REFRESH_EVENT: {
                    // 取出一个任务；只在锁内出队，执行任务时不持锁，
                    // 避免任务执行耗时阻塞其它线程的 doTask()
                    {
                        std::lock_guard<std::mutex> lck(_mtxTask);
                        if (_taskList.empty()) {
                            // not reachable
                            continue;
                        }
                        task = _taskList.front();
                        _taskList.pop_front();
                    }
                    // 在主线程执行任务，返回值决定是否继续循环
                    flag = task();
                    break;
                }
                case SDL_QUIT:{
                    // 用户关闭窗口(或收到系统退出信号)，直接退出事件循环
                    InfoL << event.type;
                    return;
                }
                default:
                    // 其它事件(窗口缩放、鼠标移动等)忽略
                    break;
            }
        }
    }

    /**
     * @brief 请求退出事件循环(线程安全)。
     *
     * 实现方式是投递一个返回 false 的任务，因此会在队列中已有任务执行完之后才退出。
     * 可在信号处理函数(如 SIGINT)中调用。
     */
    void shutdown(){
        doTask([](){return false;});
    }
private:
    SDLDisplayerHelper(){
    };
    /// 析构时再投递一次退出任务，确保事件循环(如仍在运行)能够退出
    ~SDLDisplayerHelper(){
        shutdown();
    };
private:
    /// 待在主线程执行的任务队列(FIFO)；任务返回 false 表示退出事件循环
    std::deque<std::function<bool ()> > _taskList;
    /// 保护 _taskList
    std::mutex _mtxTask;

};


/**
 * @brief SDL YUV 渲染器：把解码后的 AVFrame 显示到窗口上。
 *
 * 窗口、渲染器、纹理都在第一次 displayYUV() 时按需创建(懒加载)：
 *  - 窗口：宽固定 720 像素，高按视频宽高比等比缩放，可调整大小；
 *  - 纹理：尺寸等于视频原始分辨率，格式为 NV12 或 IYUV(即 YUV420P)。
 *
 * @note displayYUV() 必须在主线程调用(通过 SDLDisplayerHelper::doTask() 投递)。
 * @note 纹理只创建一次，播放过程中视频分辨率发生变化时不会重建纹理。
 * @note 只支持 NV12 与 YUV420P 两种像素格式，其它格式会按 YUV420P 解释，画面会异常。
 */
class YuvDisplayer {
public:
    using Ptr = std::shared_ptr<YuvDisplayer>;

    /**
     * @brief 构造函数，首次构造时会全局初始化 SDL。
     *
     * SDL 的初始化/反初始化通过函数级 static onceToken 完成：
     *  - 构造回调：进程内第一次构造 YuvDisplayer 时执行 SDL_Init(视频 + 音频)；
     *  - 析构回调：进程退出、静态对象析构时，先销毁 SDLDisplayerHelper 再 SDL_Quit()。
     *
     * @param hwnd  外部窗口句柄(如 Windows 的 HWND)；非空时把画面渲染到该窗口，
     *              为空时自行创建一个新窗口。
     * @param title 自建窗口的标题(只在 hwnd 为空时生效)。
     * @throw std::runtime_error SDL_Init 失败时抛出。
     * @warning 必须在主线程构造，SDL 要求 SDL_Init 与后续窗口操作在同一线程。
     */
    YuvDisplayer(void *hwnd = nullptr,const char *title = "untitled"){
        static toolkit::onceToken token([]() {
            // 同时初始化视频与音频子系统，音频子系统供 SDLAudioDevice 使用
            if (SDL_Init(SDL_INIT_VIDEO|SDL_INIT_AUDIO) == -1) {
                std::string err = "初始化SDL失败:";
                err+= SDL_GetError();
                ErrorL << err;
                throw std::runtime_error(err);
            }
            // 只输出 CRITICAL 级别的 SDL 内部日志，并重定向到 zl 的日志系统
            SDL_LogSetAllPriority(SDL_LOG_PRIORITY_CRITICAL);
            SDL_LogSetOutputFunction([](void *userdata, int category, SDL_LogPriority priority, const char *message) {
                DebugL << category << " " <<  priority << message;
            }, nullptr);
            InfoL << "SDL_Init";
        }, []() {
            // 进程退出时执行：先销毁任务调度器，再反初始化 SDL
            SDLDisplayerHelper::Destory();
            SDL_Quit();
        });

        _title = title;
        _hwnd = hwnd;
    }

    /**
     * @brief 析构函数：按「纹理 → 渲染器 → 窗口」的依赖倒序释放 SDL 资源。
     * @note 应在主线程析构。
     */
    virtual ~YuvDisplayer(){
        if (_texture) {
            SDL_DestroyTexture(_texture);
            _texture = nullptr;
        }
        if (_render) {
            SDL_DestroyRenderer(_render);
            _render = nullptr;
        }
        if (_win) {
            SDL_DestroyWindow(_win);
            _win = nullptr;
        }
    }
    /**
     * @brief 渲染一帧 YUV 图像(必须在主线程调用)。
     *
     * 首次调用时依次创建窗口、渲染器、纹理；之后每次调用只更新纹理并呈现。
     *
     * @param pFrame 解码输出的视频帧，像素格式应为 AV_PIX_FMT_NV12 或 AV_PIX_FMT_YUV420P。
     * @return true：渲染成功；false：窗口/渲染器/纹理创建失败，本帧未渲染。
     */
    bool displayYUV(AVFrame *pFrame){
        // ---------- 1. 创建窗口(仅首次) ----------
        // 窗口宽固定为 720，高按视频宽高比等比计算，避免高分辨率视频窗口超出屏幕
        if (!_win) {
			int w, h;
            double hw = 0.0f;
			w = pFrame->width;
			h = pFrame->height;
            hw = (double)h / (double)w;     // 高宽比
            w = 720;
            h = w * hw;
            if (_hwnd) {
                // 使用外部传入的原生窗口(嵌入到其它 GUI 程序中时使用)
                _win = SDL_CreateWindowFrom(_hwnd);
            }else {
                // 自建窗口：位置由系统决定，支持 OpenGL、可调整大小、创建后立即显示
                _win = SDL_CreateWindow(_title.data(),
                                        SDL_WINDOWPOS_UNDEFINED,
                                        SDL_WINDOWPOS_UNDEFINED,
                                        w,
                                        h,
                                        SDL_WINDOW_OPENGL |SDL_WINDOW_RESIZABLE | SDL_WINDOW_SHOWN); // 允许最大化
            }
            // 让窗口获得输入焦点并置于最前，避免被其它窗口遮挡
            SDL_SetWindowInputFocus(_win);
            SDL_RaiseWindow(_win);
          //  SDL_GL_SetSwapInterval(1); // 1 ,“开启垂直同步”就是让程序“等显示器”，以牺牲一点延迟换取画面完整无撕裂。

        }
        // ---------- 2. 创建渲染器(仅首次) ----------
        // index = -1 表示自动选择第一个支持所需 flags 的渲染驱动；
        // 下方 #if 0 中列出了可选的 flags 供参考
        if (_win && ! _render){
#if 0
            SDL_RENDERER_SOFTWARE = 0x00000001,         /**< The renderer is a software fallback */
                    SDL_RENDERER_ACCELERATED = 0x00000002,      /**< The renderer uses hardware
                                                                     acceleration */
                    SDL_RENDERER_PRESENTVSYNC = 0x00000004,     /**< Present is synchronized
                                                                     with the refresh rate */
                    SDL_RENDERER_TARGETTEXTURE = 0x00000008     /**< The renderer supports
                                                                     rendering to texture */
#endif

            // 使用硬件加速渲染(GPU)，未开启垂直同步，以降低显示延迟
            _render = SDL_CreateRenderer(_win, -1, SDL_RENDERER_ACCELERATED);
        }
        // ---------- 3. 创建纹理(仅首次) ----------
        // 纹理尺寸为视频原始分辨率，显示时由 GPU 缩放到窗口大小；
        // STREAMING 表示纹理内容会被频繁更新
        if (_render && !_texture) {
            // NV12：Y 平面 + UV 交错平面(硬解码常见输出格式)
            // IYUV：Y、U、V 三个独立平面，即 YUV420P(软解码常见输出格式)
            if (pFrame->format == AV_PIX_FMT_NV12) {
                _texture = SDL_CreateTexture(
                    _render, SDL_PIXELFORMAT_NV12, SDL_TEXTUREACCESS_STREAMING, pFrame->width, pFrame->height);
            } else {
                _texture = SDL_CreateTexture(
                    _render, SDL_PIXELFORMAT_IYUV, SDL_TEXTUREACCESS_STREAMING, pFrame->width, pFrame->height);
            }
        }
        // ---------- 4. 上传图像数据并呈现 ----------
        if (_texture) {
            // 第二个参数 rect = nullptr 表示更新整个纹理；
            // linesize 是每行的字节跨度(可能大于宽度，含内存对齐填充)
#if SDL_VERSION_ATLEAST(2,0,16)
            //需要更新sdl到最新（>=2.0.16）
            if (pFrame->format == AV_PIX_FMT_NV12) {
                SDL_UpdateNVTexture(
                    _texture, nullptr, pFrame->data[0], pFrame->linesize[0], pFrame->data[1], pFrame->linesize[1]);
            } else
#endif
            {
                // YUV420P：分别上传 Y、U、V 三个平面
                // 注意：SDL < 2.0.16 时 NV12 帧也会走到这里，画面颜色会异常
                SDL_UpdateYUVTexture(
                        _texture, nullptr, pFrame->data[0], pFrame->linesize[0], pFrame->data[1], pFrame->linesize[1],
                        pFrame->data[2], pFrame->linesize[2]);
            }

            //SDL_UpdateTexture(_texture, nullptr, pFrame->data[0], pFrame->linesize[0]);
            // 清空后缓冲 → 把纹理拉伸绘制到整个窗口(srcrect/dstrect 均为 nullptr) → 交换缓冲显示
            // 注意：画面会拉伸铺满窗口，用户调整窗口比例后不会保持视频原始宽高比
            SDL_RenderClear(_render);
            SDL_RenderCopy(_render, _texture, nullptr, nullptr);
            SDL_RenderPresent(_render);
            return true;
        }
        return false;
    }
private:
    /// 自建窗口的标题
    std::string _title;
    /// SDL 窗口(自建或由 _hwnd 包装而来)
    SDL_Window *_win = nullptr;
    /// SDL 渲染器，绑定到 _win
    SDL_Renderer *_render = nullptr;
    /// 视频纹理，尺寸等于首帧的视频分辨率
    SDL_Texture *_texture = nullptr;
    /// 外部窗口句柄；为空时自建窗口
    void *_hwnd = nullptr;
};

#endif /* YUVDISPLAYER_H_ */
