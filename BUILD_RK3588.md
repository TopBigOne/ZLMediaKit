# ZLMediaKit 交叉编译与部署（RK3588 / 正点原子 ATK-DLRK3588）

> 验证日期：2026-12-07 · 验证版本：`master@44c2b033`
> 结果：aarch64 版本编译通过；部署到板子后，MPP 硬件编码推流，RTSP / RTMP / HTTP-FLV / HLS 四种协议都能从 Mac 正常拉流

## 0. 环境

| 角色 | 说明 |
|---|---|
| 编译机 | Mac 上的 OrbStack 虚拟机 `rk-dev`（Ubuntu 22.04 amd64），用 `orb -m rk-dev` 进入 |
| 工具链 | `/opt/atk-dlrk3588-toolchain`（Buildroot SDK，GCC 10.4，sysroot 中 glibc 2.38 / OpenSSL 1.1.1l） |
| 目标板 | ATK-DLRK3588 · Buildroot · 内核 5.10.160 · **glibc 2.37** · 通过 adb 访问（root） · IP `192.168.1.63` |

虚拟机里可以直接访问 Mac 的 `/Users/...` 路径，所以源码只保留 Mac 上这一份；build 目录放在虚拟机的 `~/rk3588/` 下。

## 1. 交叉编译 libsrtp（WebRTC 依赖，只需编一次）

版本选 v2.6.0，和本地 WebRTC 源码 `src/third_party/libsrtp` 用的是同一个提交（`fd08747`）。编成静态库并加上 `-fPIC`，这样部署时不需要额外拷 `.so`。

```bash
orb -m rk-dev
TC=/opt/atk-dlrk3588-toolchain/share/buildroot/toolchainfile.cmake
mkdir -p ~/rk3588/src ~/rk3588/deps && cd ~/rk3588/src
git clone --depth 1 -b v2.6.0 https://github.com/cisco/libsrtp.git
cmake -S libsrtp -B libsrtp/build-aarch64 -DCMAKE_TOOLCHAIN_FILE=$TC \
  -DCMAKE_BUILD_TYPE=Release -DENABLE_OPENSSL=ON -DCMAKE_POSITION_INDEPENDENT_CODE=ON \
  -DLIBSRTP_TEST_APPS=OFF -DCMAKE_INSTALL_PREFIX=$HOME/rk3588/deps
cmake --build libsrtp/build-aarch64 -j9 && cmake --install libsrtp/build-aarch64
```

## 2. glibc 兼容头（只需创建一次）

SDK 里的 glibc（2.38）比板子上的（2.37）新，直接编出来的程序在板子上会报 `GLIBC_2.38 not found`。所以要强制包含下面这个头文件，让程序不依赖 2.38 才有的符号。它会把 `__isoc23_strtol`、`__isoc23_sscanf` 等重定向关掉，并把 `fmod` 绑定到旧版本符号：

`~/rk3588/glibc237_compat.h`：

```c
#ifndef GLIBC237_COMPAT_H
#define GLIBC237_COMPAT_H
#include <features.h>
#undef  __GLIBC_USE_C2X_STRTOL
#define __GLIBC_USE_C2X_STRTOL 0
__asm__(".symver fmod,fmod@GLIBC_2.17");
#endif
```

> 如果以后把板子刷成和 SDK 配套的固件（glibc 2.38），这一步就可以去掉。

## 3. 交叉编译 ZLMediaKit

```bash
orb -m rk-dev
TC=/opt/atk-dlrk3588-toolchain/share/buildroot/toolchainfile.cmake
D=$HOME/rk3588/deps
F="-D_LARGEFILE_SOURCE -D_LARGEFILE64_SOURCE -D_FILE_OFFSET_BITS=64 -O3 -g0 -include $HOME/rk3588/glibc237_compat.h"
cmake -S /Users/dev/Documents/AV/third_lib/ZLMediaKit -B ~/rk3588/build-zlm \
  -DCMAKE_TOOLCHAIN_FILE=$TC -DCMAKE_BUILD_TYPE=Release \
  -DCMAKE_C_FLAGS="$F" -DCMAKE_CXX_FLAGS="$F" \
  -DCCACHE_FOUND=OFF -DENABLE_OBJCOPY=OFF -DENABLE_TESTS=OFF \
  -DSRTP_INCLUDE_DIRS=$D/include -DSRTP_LIBRARIES=$D/lib/libsrtp2.a
cmake --build ~/rk3588/build-zlm -j9        # 约 2~3 分钟

# 自检：产物依赖的最高 glibc 版本必须 ≤ 2.37
/opt/atk-dlrk3588-toolchain/bin/aarch64-buildroot-linux-gnu-objdump -T \
  /Users/dev/Documents/AV/third_lib/ZLMediaKit/release/linux/Release/MediaServer \
  | grep -oE "GLIBC_2\.[0-9]+" | sort -V | tail -1      # 期望：GLIBC_2.34
```

产物输出在 Mac 仓库的 `release/linux/Release/` 目录（已在 gitignore 中），包括 `MediaServer`、`libmk_api.so`、`config.ini`、`www/` 等。

### 踩坑记录
| 现象                             | 原因                                                                                                                                              | 处理                           |
|----------------------------------|---------------------------------------------------------------------------------------------------------------------------------------------------|--------------------------------|
| `ccache: not found`（Error 127） | ZLM 找到了工具链 `bin/` 下的 ccache，但调用时只写了名字，而该目录不在 PATH 中                                                                     | `-DCCACHE_FOUND=OFF`           |
| 板子上报 `GLIBC_2.38 not found`  | SDK 的 glibc 比板子固件新                                                                                                                         | 第 2 步的兼容头                |
| 产物有 40MB 以上，且没有优化     | Buildroot 工具链文件把 Release 参数只设成了 `-DNDEBUG`，优化选项原本在 `CMAKE_C_FLAGS` 的默认值（`-Os -g0`）里，自定义 `CMAKE_C_FLAGS` 时会被覆盖 | 在 flags 里显式加上 `-O3 -g0`  |
| 没有 WebRTC DataChannel          | sysroot 中没有 usrsctp                                                                                                                            | 需要的话再单独交叉编译 usrsctp |

## 4. 部署到板子（在 Mac 上执行）

```bash
cd /Users/dev/Documents/AV/third_lib/ZLMediaKit/release/linux/Release
adb shell mkdir -p /userdata/zlm
adb push MediaServer libmk_api.so default.pem www /userdata/zlm/
adb push config.ini /userdata/zlm/          # 只在第一次推，避免覆盖板子上改过的配置
```

**板子上的 80 端口被 nginx 占用了**，需要把 ZLM 的 HTTP 端口改成 8080：

```bash
adb shell 'sed -i "/^\[http\]/,/^\[/ s/^port=80$/port=8080/" /userdata/zlm/config.ini'
```

启动和停止：

```bash
adb shell 'cd /userdata/zlm && nohup ./MediaServer -d > /dev/null 2>&1 & sleep 1'
adb shell 'pkill -f "MediaServer -d"'
adb shell 'grep -m1 ^secret= /userdata/zlm/config.ini'   # 查看 API secret
```

> 末尾的 `sleep 1` 不能省：adb 会话结束得太快，进程还没完全脱离会话就会被一起带走。2026-12-07 实测：原来的 `(./MediaServer -d ... &)`、`nohup ... &`、`setsid nohup ... &` 都启动不起来，加上 `sleep 1` 后 3/3 成功。启动成功后 `pgrep -a MediaServer` 能看到两个 `./MediaServer -d` 进程（守护进程 + 工作进程）。

板子上的端口：RTSP 554 · RTMP 1935 · HTTP 8080 · HTTPS 443 · RTP 10000 · WebRTC 8000 · SRT 9000

## 5. 推流与播放验证

在板子上用 MPP 硬件编码推一路测试流：

```bash
adb shell 'nohup gst-launch-1.0 -q videotestsrc is-live=true pattern=ball \
  ! video/x-raw,width=1280,height=720,framerate=30/1 ! mpph264enc ! h264parse \
  ! rtspclientsink location=rtsp://127.0.0.1:554/live/test > /tmp/gst_push.log 2>&1 &'
```

换成摄像头时，把 `videotestsrc ...` 换成 `v4l2src device=/dev/video-camera0`（MIPI 摄像头经 ISP）或 `v4l2src device=/dev/video40`（HDMI-IN），具体分辨率和像素格式按 `v4l2-ctl -d <dev> --list-formats-ext` 的输出调整。

在 Mac 上播放：

```bash
ffplay rtsp://192.168.1.63/live/test
ffplay rtmp://192.168.1.63/live/test
ffplay http://192.168.1.63:8080/live/test.live.flv
ffplay http://192.168.1.63:8080/live/test/hls.m3u8
```

WebRTC 播放可以用浏览器打开 `http://192.168.1.63:8080/webrtc/`。注意：浏览器只允许在 HTTPS 或 localhost 下调用摄像头和麦克风，但纯拉流播放不受这个限制。

## 6. 增量更新

改完代码后只需要重新执行第 3 步的 `cmake --build`（build 目录会复用），然后 `pkill` 停掉旧进程、`adb push MediaServer`、重新启动即可。

## 7. 在 Mac 上用 CLion 直接交叉编译（可选）

不想每次都进虚拟机的话，也可以直接在 Mac 上用 CLion 交叉编译，编出来的产物和第 3 步一样。配置方法见 [CLION_RK3588.md](CLION_RK3588.md)。
