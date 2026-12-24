# MIT License
#
# Copyright (c) 2016-present The ZLMediaKit project authors. All Rights Reserved.
#
# Permission is hereby granted, free of charge, to any person obtaining a copy
# of this software and associated documentation files (the "Software"), to deal
# in the Software without restriction, including without limitation the rights
# to use, copy, modify, merge, publish, distribute, sublicense, and/or sell
# copies of the Software, and to permit persons to whom the Software is
# furnished to do so, subject to the following conditions:
#
# The above copyright notice and this permission notice shall be included in all
# copies or substantial portions of the Software.
#
# THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
# IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
# FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. IN NO EVENT SHALL THE
# AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER
# LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM,
# OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN THE
# SOFTWARE.
#

# ---------------------------------------------------------------------------
# test_player：zl 自带的简易播放器(拉流 + FFmpeg 解码 + SDL2 渲染/播放)
#
# 启用条件：顶层 CMakeLists 中 ENABLE_PLAYER 与 ENABLE_FFMPEG 同时为 ON
#
# 依赖：
#   - zl 本体库(MK_LINK_LIBRARIES，由顶层 CMakeLists 传入)
#   - SDL2：窗口渲染与音频输出
#   - FFmpeg：libavcodec / libavutil / libswresample，由 zl 的 FFmpeg 支持引入
# 找不到 SDL2 时自动跳过本目标，不影响其它模块编译。
# ---------------------------------------------------------------------------

# 在 zl 本体的链接库基础上追加 SDL2
set(LINK_LIBRARIES ${MK_LINK_LIBRARIES})

find_package(PkgConfig QUIET)
# 查找 SDL2 是否安装
# 优先使用 pkg-config 查找(Linux / macOS Homebrew 常见)，IMPORTED_TARGET 会生成
# PkgConfig::SDL2 目标，自动携带头文件路径与链接参数
if(PKG_CONFIG_FOUND)
  pkg_check_modules(SDL2 QUIET IMPORTED_TARGET sdl2)
  if(SDL2_FOUND)
    list(APPEND LINK_LIBRARIES PkgConfig::SDL2)
    message(STATUS "found library: ${SDL2_LIBRARIES}")
  endif()
endif()

# pkg-config 不可用或没找到时，回退到 CMake 的 find_package(依赖 SDL2Config.cmake / FindSDL2.cmake，Windows 常见)
if(NOT SDL2_FOUND)
  find_package(SDL2 QUIET)
  if(SDL2_FOUND)
    include_directories(SYSTEM ${SDL2_INCLUDE_DIR})
    list(APPEND LINK_LIBRARIES ${SDL2_LIBRARY})
    message(STATUS "found library: ${SDL2_LIBRARY}")
  endif()
endif()

set(PLAYER_NAME "test_player")

# 如果 ffmpeg/libavcodec ffmpeg/libavcodec SDL 都安装了则编译播放器
if(NOT SDL2_FOUND)
  message(WARNING "${PLAYER_NAME} disabled, please install sdl2 ffmpeg/libavcodec ffmpeg/libavutil ffmpeg/libswresample")
  return()
endif()

message(STATUS "${PLAYER_NAME} enabled")

# 收集当前目录下所有源文件(.c/.cpp 等，不含头文件)作为 test_player 的源码
aux_source_directory(. SRC_LIST)
add_executable(${PLAYER_NAME} ${SRC_LIST})
# 与 zl 本体保持一致的宏定义(如 ENABLE_FFMPEG)与编译选项
target_compile_definitions(${PLAYER_NAME}
  PRIVATE ${MK_COMPILE_DEFINITIONS})
target_compile_options(${PLAYER_NAME}
  PRIVATE ${COMPILE_OPTIONS_DEFAULT})

# TODO: 统一参数?
# MSVC：/SUBSYSTEM:WINDOWS 表示 GUI 程序(入口为 WinMain，不自动弹出控制台，
# 控制台由 test_player.cpp 中 AllocConsole 手动创建)；/SAFESEH:NO 关闭安全异常处理表检查，
# 兼容未带 SAFESEH 信息的第三方库
if(MSVC)
  set_target_properties(${PLAYER_NAME} PROPERTIES LINK_FLAGS "/SAFESEH:NO /SUBSYSTEM:WINDOWS")
endif()

# Linux 下静态库之间存在相互依赖，用 --start-group/--end-group 让链接器反复解析，
# 避免因库顺序导致的 undefined reference；其它平台的链接器不需要这样处理
if(CMAKE_SYSTEM_NAME MATCHES "Linux")
  target_link_libraries(${PLAYER_NAME} -Wl,--start-group ${LINK_LIBRARIES} -Wl,--end-group)
else()
  target_link_libraries(${PLAYER_NAME} ${LINK_LIBRARIES})
endif()
