# 在 Mac 的 CLion 上为 RK3588 交叉编译 ZLMediaKit

> 适用：Apple Silicon Mac + CLion + OrbStack 虚拟机 `rk-dev` · 目标板 ATK-DLRK3588（Buildroot，glibc 2.37）
> 验证版本：`master@44c2b033`（2026-12-07）：CLion 中 CMake 配置成功；兼容头已验证能把 `fmod`/`strtol`/`sscanf` 绑定到 GLIBC_2.17；`run_on_board_with_mac.sh` 已在板子上实测通过（编译、推送、前台运行、停止）

[BUILD_macOS.md](BUILD_macOS.md) 编出来的是 macOS 程序。要给 RK3588 开发板（ATK-DLRK3588）编译，需要在 CLion 里另建一个交叉编译 Profile：CLion 在 Mac 上运行 CMake，编译器调用通过 `/Users/dev/rk-toolchain/mac-bin/` 下的转发脚本交给 OrbStack 虚拟机 `rk-dev` 里的 gcc 10.4 执行。

> 板子环境、libsrtp 的编译方法、glibc 兼容头的原理、部署和推拉流验证，见 [BUILD_RK3588.md](BUILD_RK3588.md)。本文只讲 CLion 怎么配，以及怎么用脚本一键上板运行。

## 1. 前提（只需准备一次）

| 路径                                              | 作用                                                                                    |
|---------------------------------------------------|-----------------------------------------------------------------------------------------|
| `/Users/dev/rk-toolchain/rk3588-toolchain.cmake`  | 工具链文件：指定交叉编译器和 sysroot                                                    |
| `/Users/dev/rk-toolchain/mac-bin/`                | `aarch64-buildroot-linux-gnu-gcc` 等转发脚本（通过 `orb -m rk-dev` 执行）               |
| `/Users/dev/rk-toolchain/atk-dlrk3588-toolchain/` | 工具链和 sysroot（CLion 代码补全读的就是这里的头文件）                                  |
| `/Users/dev/rk-toolchain/glibc237_compat.h`       | glibc 兼容头：板子是 2.37，SDK 是 2.38，不加它的话板子上运行会报 `GLIBC_2.38 not found` |
| `/Users/dev/rk-toolchain/srtp-rk3588/`            | aarch64 版 libsrtp（WebRTC 依赖）                                                       |

编译器实际在虚拟机里运行，所以**所有路径都必须在 Mac 和 rk-dev 里完全相同**，只能放在 `/Users/dev/...` 下面。libsrtp 原本编在虚拟机的 `~/rk3588/deps`，要先拷出来：

```bash
cp -R /Users/dev/OrbStack/rk-dev/home/dev/rk3588/deps /Users/dev/rk-toolchain/srtp-rk3588
ls /Users/dev/rk-toolchain/srtp-rk3588/lib/libsrtp2.a     # 确认拷贝成功
```

另外，OrbStack 和 `rk-dev` 虚拟机要处于运行状态，否则 CMake 探测编译器时会失败。

## 2. 新建 CLion Profile

`Settings → Build, Execution, Deployment → CMake`，点 `+`：

| 项              | RK3588-Debug                                          | RK3588-Release               |
|-----------------|-------------------------------------------------------|------------------------------|
| Build type      | Debug                                                 | Release                      |
| Toolchain       | Use default（编译器由工具链文件指定，这里选什么都行） | 同左                         |
| Generator       | Use default                                           | 同左                         |
| Build directory | `cmake-build-rk3588-debug`                            | `cmake-build-rk3588-release` |
| Build options   | `-j 9`                                                | `-j 9`                       |
| Environment     | 留空                                                  | 留空                         |

**CMake options**（点输入框右边的 ↗ 展开后整段粘贴）：

RK3588-Debug：

```
-DCMAKE_TOOLCHAIN_FILE=/Users/dev/rk-toolchain/rk3588-toolchain.cmake
-DCMAKE_C_FLAGS="-D_LARGEFILE_SOURCE -D_LARGEFILE64_SOURCE -D_FILE_OFFSET_BITS=64 -O0 -g -include /Users/dev/rk-toolchain/glibc237_compat.h"
-DCMAKE_CXX_FLAGS="-D_LARGEFILE_SOURCE -D_LARGEFILE64_SOURCE -D_FILE_OFFSET_BITS=64 -O0 -g -include /Users/dev/rk-toolchain/glibc237_compat.h"
-DCCACHE_FOUND=OFF
-DENABLE_OBJCOPY=OFF
-DENABLE_TESTS=OFF
-DSRTP_INCLUDE_DIRS=/Users/dev/rk-toolchain/srtp-rk3588/include
-DSRTP_LIBRARIES=/Users/dev/rk-toolchain/srtp-rk3588/lib/libsrtp2.a
```

RK3588-Release：和上面一样，只是把两处 `-O0 -g` 换成 `-O3 -g0`。

各参数的作用：

| 参数                                   | 作用 / 不加会怎样                                                                       |
|----------------------------------------|-----------------------------------------------------------------------------------------|
| `CMAKE_TOOLCHAIN_FILE`                 | 不加的话，CLion 会用 Mac 的 clang 编出 macOS 程序                                       |
| `_LARGEFILE*` / `_FILE_OFFSET_BITS=64` | 支持大文件（录像、MP4）                                                                 |
| `-O0 -g` / `-O3 -g0`                   | 自定义 `CMAKE_C_FLAGS` 后要显式写上优化级别，Debug 版方便调试，Release 版体积小、速度快 |
| `-include glibc237_compat.h`           | 让产物不依赖 GLIBC_2.38 才有的符号                                                      |
| `CCACHE_FOUND=OFF`                     | 避免 ccache 混进交叉编译流程                                                            |
| `ENABLE_OBJCOPY=OFF`                   | 避免 CMake 拿 Mac 上的 objcopy 去处理 aarch64 ELF 文件                                  |
| `ENABLE_TESTS=OFF`                     | 测试程序在 Mac 上跑不了，不编译能省时间                                                 |
| `SRTP_*`                               | 指定 aarch64 版 libsrtp，否则 WebRTC 会被自动关闭                                       |

点 OK 后 CLion 会自动 Reload CMake。第一次会比较慢（每次编译器探测都要转发到虚拟机），看到 `Build files have been written to: .../cmake-build-rk3588-debug` 就说明配置成功。

## 3. 编译、部署、自检

1. 右上角的 Profile 下拉框选 `MediaServer | RK3588-Debug`，按 ⌘F9 Build。
2. 产物在 `release/linux/Debug/`（Release 版在 `release/linux/Release/`，会和虚拟机里编出来的互相覆盖）。
3. 检查 glibc 依赖，最高版本必须 ≤ 2.37（正常应该是 `GLIBC_2.34`）：
   ```bash
   /Users/dev/rk-toolchain/mac-bin/aarch64-buildroot-linux-gnu-objdump -T release/linux/Debug/MediaServer \
     | grep -oE "GLIBC_2\.[0-9]+" | sort -V | tail -1
   ```
4. 推到板子上运行：用第 4 节的 `run_on_board_with_mac.sh`，一条命令完成推送和运行。

## 4. 一键编译、推送、运行：run_on_board_with_mac.sh

仓库根目录的 [run_on_board_with_mac.sh](run_on_board_with_mac.sh) 把"编译 → glibc 自检 → adb 推送 → 在板子上前台运行"串成一条命令，日志直接输出在 Mac 终端（或 CLion 的 Run 窗口）。板子通过 OTG 线（TypeC0 口）用 adb 连接，不需要知道 IP。

### 4.1 用法

```bash
./run_on_board_with_mac.sh                    # 编译 Release → 推送 → 前台运行，Ctrl+C 停止
BUILD_TYPE=Debug ./run_on_board_with_mac.sh   # 编 Debug 版（-O0 -g）
SKIP_BUILD=1 ./run_on_board_with_mac.sh       # 不编译，直接推送已有产物并运行
./run_on_board_with_mac.sh -h                 # 后面的参数原样传给 MediaServer（-h 可用来快速检查整个流程）
```

| 环境变量 | 默认 | 作用 |
|---|---|---|
| `BUILD_TYPE` | `Release` | `Release`（`-O3 -g0`）或 `Debug`（`-O0 -g`） |
| `SKIP_BUILD` | `0` | 设为 `1` 时跳过编译 |
| `PUSH_CONFIG` | `0` | 设为 `1` 时强制重新推送 `config.ini` / `www` / `default.pem`（会覆盖板子上改过的配置） |
| `ADB` | PATH 里的 `adb` | 指定 adb 路径 |
| `ADB_SERIAL` | — | 同时连了多台 adb 设备时，指定板子的序列号（`adb devices` 第一列） |

### 4.2 脚本做了什么

1. **编译**：通过 `orb -m rk-dev` 在虚拟机里用 SDK 自带的工具链文件 `/opt/atk-dlrk3588-toolchain/share/buildroot/toolchainfile.cmake` 编译 `MediaServer`，参数和 BUILD_RK3588.md 第 3 步相同（libsrtp 用虚拟机里的 `~/rk3588/deps`，兼容头用 `~/rk3588/glibc237_compat.h`）。build 目录在虚拟机里：Release 是 `~/rk3588/build-zlm`，Debug 是 `~/rk3588/build-zlm-debug`；第一次运行时自动 configure，之后增量编译。
2. **glibc 自检**：产物依赖的最高 glibc 版本超过 2.37 就停止，不推送。
3. **推送**：先 `pkill` 板子上已有的 MediaServer（包括用 `-d` 后台启动的），再推送到 `/userdata/zlm/`。`config.ini` / `www` / `default.pem` 只在板子上没有 `config.ini` 时推送，推完自动把 HTTP 端口改成 8080（板子的 80 端口被 nginx 占用了）。
4. **运行**：在板子上前台运行 `./MediaServer`。Ctrl+C、CLion 的停止按钮、程序自己退出，这三种情况都会让脚本去板子上 `pkill`，不会留下残留进程。

这个脚本和第 2 节的 CLion Profile 是两条独立的编译路径：CLion Profile 用 Mac 侧的 `rk3588-toolchain.cmake`，主要用来做代码补全和在 IDE 里编译；脚本用虚拟机里的 SDK 工具链文件，和 BUILD_RK3588.md 完全一致。两者的产物都输出到 `release/linux/<Build type>/`，后编的会覆盖先编的，不影响使用。

### 4.3 在 CLion 里点 ▶ 运行

`Run → Edit Configurations… → + → Shell Script`：

| 项 | 值 |
|---|---|
| Name | `Run on RK3588` |
| Execute | Script file |
| Script path | `<仓库根目录>/run_on_board_with_mac.sh` |
| Script options | 传给 MediaServer 的参数，一般留空 |
| Working directory | 仓库根目录 |
| Environment variables | 需要时填，例如 `BUILD_TYPE=Debug` |

之后右上角选 `Run on RK3588`，点 ▶ 就会编译、推送并运行，日志显示在 Run 窗口，点 ■ 停止。

### 4.4 实现上的两个坑（脚本里已处理）

| 现象 | 原因 | 处理 |
|---|---|---|
| 运行时偶尔报 `./MediaServer: Text file busy`（实测约一半概率） | `adb push` 返回时，板子上的 adbd 有时还没关闭文件的写入句柄 | 先推到临时文件，在板子上 `cp` 一份再 `mv` 替换 |
| Mac 这边停掉 adb 后，板子上的 MediaServer 还在跑 | adb 断开时不会把信号传给板子上的进程，`adb shell -tt` 也不行 | 脚本捕获 INT/TERM/HUP，退出前主动 `pkill -x MediaServer` |

## 5. 注意事项

- **CLion Profile 编出来的程序不能直接 Run**：产物是 aarch64 Linux 程序，Mac 上跑不了，要在板子上运行就用第 4 节的脚本。要断点调试的话，在板子上运行 `gdbserver :2345 ./MediaServer`，再用 CLion 的 `Remote Debug` 配置连过去（调试器选能调试 aarch64 的 gdb，比如 Toolchains 里的 RK3588-GDB）。
- **两个环境来回切**：本地 macOS 调试用 BUILD_macOS.md 第 1 节的配置（可以另建一个普通 Debug Profile），板子用 RK3588 Profile，在右上角下拉框里切换即可。两者的 build 目录和产物目录（`release/darwin/` 与 `release/linux/`）互不干扰。
- `cmake-build-*` 已经在 `.gitignore` 里了。
- 编辑器打开 `glibc237_compat.h` 时提示 `'features.h' file not found` 可以忽略，那是 Mac 本地的 clang 代码检查，不影响交叉编译。
