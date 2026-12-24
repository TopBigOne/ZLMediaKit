#pragma once
/**
 * @file logger.h
 * @brief mediasoup 日志宏到 ZLToolKit 日志接口的兼容适配层。
 *
 * zl 的 webrtc 模块中 DtlsTransport、SrtpSession、SctpAssociation 等代码移植自 mediasoup，
 * 原代码大量使用 MS_TRACE、MS_ERROR、MS_DEBUG_TAG 等 mediasoup 日志宏。为了尽量少改动移植代码，
 * 本文件把这些宏映射为 ZLToolKit 的 printf 风格日志宏（PrintT、PrintD、PrintW、PrintE，
 * 定义见 3rdpart/ZLToolKit/src/Util/logger.h），日志最终输出到 ZLToolKit 的全局 Logger。
 *
 * 映射规则：
 * - 带 tag 的宏（MS_DEBUG_TAG、MS_WARN_TAG、MS_DEBUG_2TAGS、MS_WARN_2TAGS）直接丢弃 tag 参数，
 *   tag 既不会出现在日志里，也不参与过滤；tag 参数在宏展开时被丢弃，因此可以是任意未声明的标识符；
 * - MS_TRACE() 展开为空，即函数入口跟踪日志全部关闭；
 * - 格式化参数沿用 printf 语法（%s、%zu、PRIu64 等）。
 *
 * 包含本文件的有：DtlsTransport.cpp、SrtpSession.cpp、SctpAssociation.cpp、IceTransport.hpp。
 */
#include "Util/logger.h"

/// 函数入口跟踪宏。mediasoup 用它输出 trace 级别的调用轨迹；这里展开为空，不产生任何代码。
#define MS_TRACE()
/// 错误日志，等价于 PrintE(fmt, ...)（LError 级别，printf 风格格式化）。
#define MS_ERROR PrintE
/**
 * @brief 打印错误日志后抛出 std::runtime_error。
 * @note 异常的 what() 固定为 "MS_THROW_ERROR"，具体错误原因只写进日志，
 *       调用方 catch 到的异常里拿不到原始描述。
 */
#define MS_THROW_ERROR(...) do { PrintE(__VA_ARGS__); throw std::runtime_error("MS_THROW_ERROR"); } while(false)
/// 对象状态转储（例如 DtlsTransport::Dump()），映射为 LTrace 级别的 PrintT。
#define MS_DUMP PrintT
/// 带两个 tag 的调试日志：tag1、tag2 被忽略，等价于 PrintD(fmt, ...)。
#define MS_DEBUG_2TAGS(tag1, tag2, ...) PrintD(__VA_ARGS__)
/// 带两个 tag 的警告日志：tag1、tag2 被忽略，等价于 PrintW(fmt, ...)。
#define MS_WARN_2TAGS(tag1, tag2, ...) PrintW(__VA_ARGS__)
/// 带一个 tag 的调试日志：tag 被忽略，等价于 PrintD(fmt, ...)。
#define MS_DEBUG_TAG(tag, ...) PrintD(__VA_ARGS__)
/**
 * @brief 断言宏：条件 con 为假时打印错误日志。
 * @warning 宏体里只构造了一个 std::runtime_error 临时对象，没有 throw，
 *          所以断言失败时只会打一条 LError 日志，随后照常往下执行，不会中断流程。
 *          阅读移植代码时不能假设 MS_ASSERT 之后的条件一定成立。
 */
#define MS_ASSERT(con, ...) do { if(!(con)) { PrintE(__VA_ARGS__); std::runtime_error("MS_ASSERT"); } } while(false)
/// 打印错误日志后调用 abort() 立即终止整个进程，用于"理论上不可能到达"的分支（如未知的枚举值）。
#define MS_ABORT(...) do { PrintE(__VA_ARGS__); abort(); } while(false)
/// 带一个 tag 的警告日志：tag 被忽略，等价于 PrintW(fmt, ...)。
#define MS_WARN_TAG(tag, ...) PrintW(__VA_ARGS__)
/// 开发调试日志。mediasoup 中只在定义 MS_LOG_DEV_LEVEL 时才输出，这里不做开关判断，直接映射为 PrintD。
#define MS_DEBUG_DEV PrintD