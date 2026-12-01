#pragma once
// 子进程：启动（管道 + KILL_ON_JOB_CLOSE Job）与一次性执行（头尾截断、完整输出落盘）。
#include "buffer.h"

namespace NanoExecMcp {
    struct Child {
        HANDLE process;
        HANDLE job;
        HANDLE output; // 合并 stdout/stderr 的管道读端
        HANDLE input;  // 会话模式下 stdin 的管道写端；一次性执行时为 nullptr（子进程 stdin 指向 NUL）
        DWORD  error;  // 非 0 表示进程未能启动
    };

    // 关闭子进程的全部句柄；关闭 Job 即回收残留的子孙进程。
    void closeChild(Child& child);

    // 启动子进程：stdout/stderr 合并进一条管道，整棵进程树挂在 KILL_ON_JOB_CLOSE 的 Job 上，本进程退出时一并回收。
    // 子进程 stdin：一次性执行指向 NUL（绝不能读走 MCP 协议流，等待输入的命令立即读到 EOF）；会话模式为可写入的管道。
    // 管道中本进程持有的一端设为不可继承，否则会被之后启动的其他命令继承，拖住这条管道的生命周期。
    Child startProcess(const wchar_t* application, wchar_t* commandLine, const wchar_t* cwd, bool interactive);

    // 多行 cmd 的临时批处理：%TEMP%\NanoExecMcp-<pid>[-<会话号>].cmd。会话的批处理要活到会话结束，所以按会话号区分。
    Buffer batchPath(DWORD sessionId);

    // 一次性执行：等待进程结束或超时，随后回收整棵进程树，输出按头尾截断（必要时完整落盘）。
    bool runOnce(Child& child, DWORD timeoutMs, Buffer& text);
} // namespace NanoExecMcp
