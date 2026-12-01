#pragma once
// 可调参数：超时、上下文截断、日志落盘与交互会话的各项上限。
#include "platform.h"

namespace NanoExecMcp {
    constexpr DWORD DEFAULT_TIMEOUT_MS = 60000;

    // 上下文保护：输出只保留头尾，中段丢弃并标注字节数。约 24 KB ≈ 6-8K token，
    // 不依赖 Agent 的盲截断（多数只保留开头，而报错与汇总通常在结尾）。
    constexpr DWORD HEAD_BYTES = 8 * 1024;  // 开头：命令回显与早期报错
    constexpr DWORD TAIL_BYTES = 16 * 1024; // 结尾：最终报错与汇总；环形缓冲用掩码取模
    static_assert((TAIL_BYTES & (TAIL_BYTES - 1)) == 0, "TAIL_BYTES must be a power of two");
    constexpr DWORD READ_CHUNK = 4096; // 与默认管道缓冲一致：单次读取不会更多，预留更大只会白占内存

    // 被截断时完整输出落盘到 %TEMP%\NanoExecMcp-<a..p>.log，供 AI 事后检索。全系统（跨进程、跨会话）共用
    // 16 个槽位，每次覆盖最久未写的那个；单个上限 16 MiB。磁盘占用因此有固定上限（256 MiB），不会随会话累积。
    constexpr DWORD            LOG_SLOTS = 16;
    constexpr unsigned __int64 LOG_LIMIT = 16ull << 20;

    // 交互会话：最多同时 8 个；每个会话保留最近约 28 KB 未读输出（32 KB 环形缓冲减去读线程正在写入的一块）；
    // 等待输出"安定"的默认上限与判定静默时长。
    constexpr DWORD MAX_SESSIONS    = 8;
    constexpr DWORD SESSION_BYTES   = 32 * 1024;
    constexpr DWORD DEFAULT_WAIT_MS = 10000;
    constexpr DWORD SETTLE_MS       = 300;
    static_assert((SESSION_BYTES & (SESSION_BYTES - 1)) == 0, "SESSION_BYTES must be a power of two");
} // namespace NanoExecMcp
