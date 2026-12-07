#!/bin/sh
# 在 Mac 上一键完成：交叉编译 ZLMediaKit → 通过 USB（adb）推到 RK3588 板子 → 在板子上前台运行 MediaServer。
# 日志直接输出在当前终端（也可以在 CLion 里建一个 Shell Script 运行配置来调用），Ctrl+C 停止。
#
# 编译在 OrbStack 虚拟机 rk-dev 里进行，用的是正点原子 SDK 自带的工具链文件
#   /opt/atk-dlrk3588-toolchain/share/buildroot/toolchainfile.cmake
# 参数和 BUILD_RK3588.md 第 3 步一致；build 目录在虚拟机的 ~/rk3588/ 下，产物输出到本仓库的 release/linux/<类型>/。
#
# 用法：./run_on_board_with_mac.sh [MediaServer 参数...]
#   例：./run_on_board_with_mac.sh            # 编译、推送，并在前台运行
#       ./run_on_board_with_mac.sh -h         # 只看帮助（可用来快速检查整个流程是否走得通）
# 可选环境变量：
#   BUILD_TYPE=Debug    编 Debug 版（-O0 -g），默认 Release（-O3 -g0）
#   SKIP_BUILD=1        跳过编译，直接推送已有产物
#   PUSH_CONFIG=1       强制重新推送 config.ini / www / default.pem（会覆盖板子上改过的配置）
#   ADB=/path/to/adb    不用 PATH 里的 adb 时指定
#   ADB_SERIAL=xxxx     同时连了多台 adb 设备时，指定板子的序列号（adb devices 第一列）

BIN_NAME=MediaServer
VM=rk-dev
REMOTE_DIR=/userdata/zlm
HTTP_PORT=8080            # 板子的 80 端口被 nginx 占用了
BUILD_TYPE=${BUILD_TYPE:-Release}

case "$BUILD_TYPE" in
    Release) OPT_FLAGS="-O3 -g0"; VM_BUILD_DIR=build-zlm ;;
    Debug)   OPT_FLAGS="-O0 -g";  VM_BUILD_DIR=build-zlm-debug ;;
    *) echo "BUILD_TYPE 只能是 Release 或 Debug" >&2; exit 1 ;;
esac

cd "$(dirname "$0")" || exit 1
SRC_DIR=$(pwd)
OUT_DIR="$SRC_DIR/release/linux/$BUILD_TYPE"

ORB=orb
command -v "$ORB" >/dev/null 2>&1 || ORB=/Applications/OrbStack.app/Contents/MacOS/bin/orb
ADB=${ADB:-adb}
if ! command -v "$ADB" >/dev/null 2>&1; then
    echo "找不到 adb：请把 adb 加到 PATH 里，或者设置 ADB=adb的路径" >&2
    exit 1
fi
if [ -n "${ADB_SERIAL:-}" ]; then
    ADB="$ADB -s $ADB_SERIAL"
fi

# ---------- 1. 在 rk-dev 里交叉编译 ----------
# 虚拟机能用同样的 /Users/dev/... 路径访问 Mac 上的源码，所以直接把 SRC_DIR 传进去。
# 第一次（build 目录里没有 CMakeCache.txt）时先 configure，之后只做增量编译。
if [ "${SKIP_BUILD:-0}" != 1 ]; then
    echo "=== 在 $VM 里编译 $BIN_NAME（$BUILD_TYPE）==="
    "$ORB" -m "$VM" bash -s -- "$SRC_DIR" "$BUILD_TYPE" "$OPT_FLAGS" "$VM_BUILD_DIR" "$BIN_NAME" <<'EOF' || exit 1
set -e
SRC=$1; TYPE=$2; OPT=$3; BDIR=$HOME/rk3588/$4; TARGET=$5
TC=/opt/atk-dlrk3588-toolchain/share/buildroot/toolchainfile.cmake
D=$HOME/rk3588/deps
F="-D_LARGEFILE_SOURCE -D_LARGEFILE64_SOURCE -D_FILE_OFFSET_BITS=64 $OPT -include $HOME/rk3588/glibc237_compat.h"
if [ ! -f "$BDIR/CMakeCache.txt" ]; then
    cmake -S "$SRC" -B "$BDIR" \
      -DCMAKE_TOOLCHAIN_FILE=$TC -DCMAKE_BUILD_TYPE=$TYPE \
      -DCMAKE_C_FLAGS="$F" -DCMAKE_CXX_FLAGS="$F" \
      -DCCACHE_FOUND=OFF -DENABLE_OBJCOPY=OFF -DENABLE_TESTS=OFF \
      -DSRTP_INCLUDE_DIRS=$D/include -DSRTP_LIBRARIES=$D/lib/libsrtp2.a
fi
cmake --build "$BDIR" --target "$TARGET" -j"$(nproc)"

# 自检：板子是 glibc 2.37，产物依赖的最高版本不能超过它
MAXV=$(/opt/atk-dlrk3588-toolchain/bin/aarch64-buildroot-linux-gnu-objdump -T "$SRC/release/linux/$TYPE/$TARGET" \
       | grep -oE "GLIBC_2\.[0-9]+" | sort -V | tail -1)
echo "依赖的最高 glibc 版本：$MAXV"
if [ "${MAXV#GLIBC_2.}" -gt 37 ]; then
    echo "超过了板子的 glibc 2.37，检查 glibc237_compat.h 是否生效（BUILD_RK3588.md 第 2 步）" >&2
    exit 1
fi
EOF
fi

if [ ! -f "$OUT_DIR/$BIN_NAME" ]; then
    echo "找不到 $OUT_DIR/$BIN_NAME，请先编译（去掉 SKIP_BUILD）" >&2
    exit 1
fi

# ---------- 2. 确认板子连上了 ----------
$ADB start-server >/dev/null 2>&1
if ! $ADB get-state >/dev/null 2>&1; then
    echo "adb 没找到板子。检查：板子开机了吗？OTG 线（TypeC0 口）插好了吗？执行 adb devices 看看" >&2
    exit 1
fi

# ---------- 3. 推送 ----------
# 所有 adb shell 都加 < /dev/null：不让 adb 读终端输入，避免一次粘贴多行命令时后面几行被转发到板子上吃掉。
# 先停掉旧进程（包括 BUILD_RK3588.md 里用 -d 启动的后台进程），否则端口被占、文件也替换不了。
$ADB shell "pkill -x $BIN_NAME; mkdir -p $REMOTE_DIR" < /dev/null
sleep 1

# config.ini / www / default.pem 只在板子上没有时推送，避免覆盖板子上改过的配置
HAS_CONFIG=$($ADB shell "[ -f $REMOTE_DIR/config.ini ] && echo yes" < /dev/null | tr -d '\r')
if [ "$HAS_CONFIG" != yes ] || [ "${PUSH_CONFIG:-0}" = 1 ]; then
    echo "=== 推送 config.ini / www / default.pem，并把 HTTP 端口改成 $HTTP_PORT ==="
    $ADB push "$OUT_DIR/config.ini" "$OUT_DIR/default.pem" "$OUT_DIR/www" "$REMOTE_DIR/" >/dev/null || exit 1
    $ADB shell "sed -i '/^\[http\]/,/^\[/ s/^port=80\$/port=$HTTP_PORT/' $REMOTE_DIR/config.ini" < /dev/null
fi

# 不直接 push 到 MediaServer：adb push 返回时板子上的 adbd 偶尔还没关掉写入句柄，马上执行会报 "Text file busy"
# （2026-12-07 实测约一半概率）。所以先推到临时文件，在板子上 cp 一份（cp 退出时句柄一定已关闭）再 mv 替换。
$ADB push "$OUT_DIR/$BIN_NAME" "$REMOTE_DIR/.$BIN_NAME.push" >/dev/null || exit 1
$ADB shell "cd $REMOTE_DIR && cp .$BIN_NAME.push .$BIN_NAME.tmp && chmod +x .$BIN_NAME.tmp && mv -f .$BIN_NAME.tmp $BIN_NAME && rm -f .$BIN_NAME.push" < /dev/null || exit 1

# ---------- 4. 前台运行 ----------
# 停掉 Mac 这边的 adb 时，板子上的进程不会跟着退出（加 adb shell -tt 分配 pty 也一样，2026-12-07 实测），
# 所以不用 exec，而是捕获 Ctrl+C / CLion 停止按钮发出的信号，退出前主动去板子上 pkill。
# adb 放到后台再 wait：sh 要等前台命令结束才执行 trap，而 wait 能被信号立即打断，
# 这样即使信号只发给了本脚本（不是整个进程组），也能及时停掉板子上的进程。
stop_on_board() {
    $ADB shell "pkill -x $BIN_NAME" < /dev/null >/dev/null 2>&1
}
trap 'echo; echo "=== 停止板子上的 $BIN_NAME ==="; kill $ADB_PID 2>/dev/null; stop_on_board; exit 130' INT TERM HUP

echo "=== 通过 USB 在板子上运行 $REMOTE_DIR/$BIN_NAME $*（$BUILD_TYPE），Ctrl+C 停止 ==="
$ADB shell "cd $REMOTE_DIR && ./$BIN_NAME $*" < /dev/null &
ADB_PID=$!
wait $ADB_PID
RET=$?
stop_on_board
exit $RET
