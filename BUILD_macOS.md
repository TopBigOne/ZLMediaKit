# ZLMediaKit 编译文档（macOS / Apple Silicon）

> 验证环境：macOS 15.6（arm64）· Apple clang 17.0.0 · CMake 4.2.1 · Homebrew
> 验证版本：`master@44c2b033`（2026-12-07）
> 结果：全量编译通过，`ctest` 6/6 通过，`MediaServer` 启动正常

---

## 1. 快速开始（TL;DR）

```bash
# 1) 依赖
brew install cmake pkgconf openssl@3 srtp libusrsctp

# 2) 子模块
git submodule update --init --recursive

# 3) 配置 + 编译
cmake -S . -B build \
  -DCMAKE_BUILD_TYPE=Release \
  -DOPENSSL_ROOT_DIR="$(brew --prefix openssl@3)" \
  -DCMAKE_PREFIX_PATH=/opt/homebrew \
  -DENABLE_OBJCOPY=OFF
cmake --build build -j"$(sysctl -n hw.ncpu)"

# 4) 测试
(cd build && ctest --output-on-failure)

# 5) 运行
cd release/darwin/Release && ./MediaServer
```

---

## 2. 依赖说明

| 依赖 | Homebrew 包 | 是否必需 | 作用 |
|---|---|---|---|
| CMake ≥ 3.1 | `cmake` | 必需 | 构建系统 |
| OpenSSL | `openssl@3` | 推荐 | HTTPS / RTSPS / RTMPS，**WebRTC 也依赖它** |
| libsrtp2 | `srtp` | WebRTC 必需 | SRTP 加解密；找不到时 WebRTC 会被**自动关闭**，只打印一条 WARNING |
| usrsctp | `libusrsctp` | 可选 | WebRTC DataChannel；找不到时只关闭 DataChannel |
| FFmpeg | `ffmpeg` | 可选 | 只有开 `ENABLE_FFMPEG` / `ENABLE_VIDEOSTACK` 时才需要 |

> 注意 Homebrew 的包名：是 `srtp`，不是 `libsrtp`；是 `libusrsctp`，不是 `usrsctp`。

### 子模块

| 路径 | 内容 |
|---|---|
| `3rdpart/ZLToolKit` | 网络 / 线程 / 日志基础库（核心依赖） |
| `3rdpart/media-server` | FLV / MP4 / TS / PS 封装和解封装 |
| `3rdpart/jsoncpp` | JSON |
| `3rdpart/pybind11` | Python 插件（`ENABLE_PYTHON`） |
| `www/webassist` | Web 管理后台 |

子模块的远端都在 gitee。如果克隆失败，可以把 `.gitmodules_github` 覆盖到 `.gitmodules`，执行 `git submodule sync` 后再 init。

---

## 3. 踩坑记录（本机实际遇到的问题）

### 3.1 `CMAKE_C_COMPILER not set`：PATH 里的 ninja 是假的
`~/depot_tools/ninja` 是 Chromium depot_tools 里的包装脚本，不是真正的 ninja，用 `-G Ninja` 会直接失败。

- 方案 A：不加 `-G`，使用默认的 Unix Makefiles（本文采用这个方案）
- 方案 B：`brew install ninja`，并把 `/opt/homebrew/bin` 放到 PATH 里 depot_tools 的前面

### 3.2 `objcopy: ... is too large` / `libmk_api.so: No such file`
如果装过 Homebrew 的 `binutils`，PATH 里就会有 GNU `objcopy`。CMake 检测到它之后，会按 Linux 的方式把调试符号拆成 `.debug` 文件，但这一步在 Mach-O 上会失败。即使编译和链接都已成功，最后的产物也会被 make 删掉。

**解决**：加上 `-DENABLE_OBJCOPY=OFF`。

### 3.3 同时加载两份 OpenSSL（可以忽略）
Homebrew 的 `srtp` 链接的是 `openssl@4`，ZLMediaKit 链接的是 `openssl@3`，所以运行时两份 libcrypto 都会被加载。macOS 使用 two-level namespace，两边的符号互不干扰，功能和回归测试都正常。如果想统一成一份，可以从源码编译 libsrtp 并链接 openssl@3。

### 3.4 CMake 4.x 兼容性
CMake 4 不再支持 `cmake_minimum_required < 3.5`。本项目各 CMakeLists 写的是 `3.1.3...3.26` 这种区间形式，目前没有问题。如果以后某个子模块报 “Compatibility with CMake < 3.5 has been removed”，加上 `-DCMAKE_POLICY_VERSION_MINIMUM=3.5` 即可。

---

## 4. 常用编译选项

在 configure 时通过 `-D<选项>=ON/OFF` 指定，完整列表见 `CMakeLists.txt` 第 38–68 行。

| 选项 | 默认 | 说明 |
|---|---|---|
| `CMAKE_BUILD_TYPE` | — | `Release` / `Debug`，产物分别输出到 `release/darwin/Release` 或 `release/darwin/Debug` |
| `ENABLE_WEBRTC` | ON | 需要 srtp + OpenSSL |
| `ENABLE_SRT` | ON | |
| `ENABLE_HLS` / `ENABLE_MP4` | ON | |
| `ENABLE_RTPPROXY` | ON | GB28181 / RTP 推流 |
| `ENABLE_API` | ON | C API SDK（`libmk_api.dylib`） |
| `ENABLE_TESTS` | ON | 编译 `tests/` 下的测试程序 |
| `ENABLE_FFMPEG` | OFF | 需要 `brew install ffmpeg` |
| `ENABLE_VIDEOSTACK` | OFF | 多画面拼接，需要同时开 `ENABLE_FFMPEG` 和 `ENABLE_X264` |
| `ENABLE_ASAN` | OFF | AddressSanitizer，排查内存问题时用，建议配合 Debug |
| `ENABLE_OBJCOPY` | ON | **macOS 上请设为 OFF**（见 3.2） |
| `DISABLE_REPORT` | OFF | 设为 ON 可以关闭向 report.zlmediakit.com 上报 |

调试版示例：

```bash
cmake -S . -B build-debug -DCMAKE_BUILD_TYPE=Debug -DENABLE_ASAN=ON \
  -DOPENSSL_ROOT_DIR="$(brew --prefix openssl@3)" -DCMAKE_PREFIX_PATH=/opt/homebrew \
  -DENABLE_OBJCOPY=OFF
cmake --build build-debug -j10
```

另外，configure 输出里应该能看到下面这几行，说明 WebRTC 已成功开启：

```
-- found library: /opt/homebrew/lib/libsrtp2.dylib, ENABLE_WEBRTC defined
-- WebRTC datachannel 功能已打开
-- WebRTC 功能已开启
```

---

## 5. 产物

所有产物都在 `release/darwin/Release/` 下（`build/` 和 `release/` 都已经在 `.gitignore` 里）：

| 文件 | 说明 |
|---|---|
| `MediaServer` | 流媒体服务器主程序 |
| `config.ini` | 运行配置（从 `conf/config.ini` 拷贝过来） |
| `default.pem` | 默认 SSL 证书 |
| `www/` | 静态页面和 Web 后台 |
| `libmk_api.dylib` | C API 动态库 |
| `libzlmediakit.a`、`libwebrtc.a`、`libsrt.a`、`libext-codec.a` 等 | 静态库 |
| `test_*`、`api_tester_*` | 测试和示例程序 |

---

## 6. 运行与验证

```bash
cd release/darwin/Release
./MediaServer            # 前台运行，Ctrl+C 退出
./MediaServer -d &       # 守护进程方式
./MediaServer -h         # 查看命令行参数
```

默认监听端口：

| 协议 | 端口 |
|---|---|
| HTTP / HTTPS（API、HLS、HTTP-FLV、WebRTC 信令） | 80 / 443 |
| RTSP | 554 |
| RTMP | 1935 |
| RTP（GB28181） | 10000 (TCP/UDP) |
| WebRTC 媒体 | 8000 (TCP/UDP) |
| SRT | 9000 (UDP) |

- **首次启动**时，如果 `config.ini` 里的 `api.secret` 还是默认值，程序会自动生成一个随机 secret 并写回 `config.ini`，日志里会打印出来。调用 HTTP API 时必须带上它：
  ```bash
  SECRET=$(grep '^secret=' release/darwin/Release/config.ini | head -1 | cut -d= -f2)
  curl "http://127.0.0.1/index/api/getServerConfig?secret=$SECRET"
  ```
- 推流 / 拉流快速验证（需要 ffmpeg）：
  ```bash
  ffmpeg -re -stream_loop -1 -i test.mp4 -c copy -f rtsp rtsp://127.0.0.1/live/test
  ffplay rtmp://127.0.0.1/live/test
  ffplay http://127.0.0.1/live/test.live.flv
  ```
- 端口被占用时，修改 `config.ini` 里对应的 `[http] port`、`[rtsp] port`、`[rtmp] port` 等项。

---

## 7. 测试

```bash
cd build && ctest --output-on-failure -j4
```

当前注册到 ctest 的有 6 个用例：`test_amf`、`test_av1_rtmp`、`test_hls_cookie_data`、`test_media_source_tracks`、`test_sortor`、`test_webrtc_regression`。其余 `test_*` 程序是手工运行的示例或压测工具，例如 `test_bench_pull`、`test_pusher`。

---

## 8. 增量编译与清理

```bash
cmake --build build -j10          # 改代码后增量编译
git submodule update --recursive   # 拉取上游代码后同步子模块
rm -rf build release               # 完全清理（会丢掉 release 里改过的 config.ini）
```

---

## 9. Linux 参考（未在本机验证）

```bash
# Ubuntu / Debian
sudo apt install -y build-essential cmake git libssl-dev libsrtp2-dev libusrsctp-dev
git submodule update --init --recursive
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release
cmake --build build -j"$(nproc)"
# 产物：release/linux/Release/
```

在 Linux 上 `ENABLE_OBJCOPY` 可以保持默认的 ON，它会生成 `.debug` 调试符号文件。


---

## 10. 在 Mac 的 CLion 上为 RK3588 交叉编译

单独写成了一篇文档：[CLION_RK3588.md](CLION_RK3588.md)。
