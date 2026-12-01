#pragma once
// MCP 工具：host_exec（一次性执行 / 启动会话）与 host_session（会话交互），以及给模型看的工具描述。
#include "buffer.h"

namespace NanoExecMcp {
    // tools/list 的完整结果片段（工具描述即提示词）。
    extern const char TOOLS_LIST[];

    void callExec(const char* arguments, Buffer& response);

    void callSession(const char* arguments, Buffer& response);
} // namespace NanoExecMcp
