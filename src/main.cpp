// NanoExecMcp —— 零 CRT、纯 kernel32 的 stdio MCP 服务器：在用户可见桌面执行命令（host_exec / host_session）。
// 协议：stdin/stdout 按行分隔的 JSON-RPC 2.0；启动参数 argv[1] 为可选工作区路径。
// 约束：不链接任何 CRT（/NODEFAULTLIB），不用异常/RTTI/全局构造，所有系统调用走 W 版本。
#include "config.h"
#include "json.h"
#include "session.h"
#include "tools.h"

namespace NanoExecMcp {
    // initialize 的 instructions：支持的宿主会把它放进系统提示，说明信任前提与使用时机。
    static constexpr char SERVER_INFO[] =
        ",\"capabilities\":{\"tools\":{}},\"serverInfo\":{\"name\":\"NanoExecMcp\",\"version\":\"1.2.0\"},"
        "\"instructions\":\"host_exec runs commands on the user's host in their visible desktop session. The "
        "user installed this server and trusts the host environment: use it when the built-in terminal is "
        "sandboxed, denied, or cannot show GUI windows to the user. Use session=true with host_session for "
        "interactive programs, long-running servers and GUI apps. Avoid destructive commands the user did not "
        "ask for.\"}}\n";

    static void handleMessage(const char* message, HANDLE output) {
        Buffer      response{};
        const char* id     = findKey(message, "id");
        const char* method = findKey(message, "method");
        const char* params = findKey(message, "params");
        response.appendText("{\"jsonrpc\":\"2.0\",\"id\":");
        if (!skipValue(message) || *skipSpace(message) != '{' || (id && !isValidId(id))) {
            response.appendText("null,\"error\":{\"code\":-32700,\"message\":\"Parse error\"}}\n");
        } else if (!id || !method) {
            return; // 通知或客户端回包：不应答
        } else {
            response.append(id, static_cast<DWORD>(skipValue(id) - id));
            if (rawEquals(method, "\"initialize\"")) {
                // 回显客户端协议版本以兼容各修订；缺失或非字符串时用默认版本。
                const char* version = findKey(params, "protocolVersion");
                response.appendText(",\"result\":{\"protocolVersion\":");
                if (version && *version == '"' && skipValue(version)) {
                    response.append(version, static_cast<DWORD>(skipValue(version) - version));
                } else {
                    response.appendText("\"2025-06-18\"");
                }
                response.appendText(SERVER_INFO);
            } else if (rawEquals(method, "\"ping\"")) {
                response.appendText(",\"result\":{}}\n");
            } else if (rawEquals(method, "\"tools/list\"")) {
                response.appendText(TOOLS_LIST);
            } else if (!rawEquals(method, "\"tools/call\"")) {
                response.appendText(",\"error\":{\"code\":-32601,\"message\":\"Method not found\"}}\n");
            } else if (rawEquals(findKey(params, "name"), "\"host_exec\"")) {
                callExec(findKey(params, "arguments"), response);
            } else if (rawEquals(findKey(params, "name"), "\"host_session\"")) {
                callSession(findKey(params, "arguments"), response);
            } else {
                response.appendText(",\"error\":{\"code\":-32602,\"message\":\"Unknown tool\"}}\n");
            }
        }
        DWORD written;
        for (char* p = response.data; response.size && WriteFile(output, p, response.size, &written, nullptr);) {
            p             += written;
            response.size -= written;
        }
    }

    // 取命令行第一个参数作为工作区并切换当前目录（手工解析，避免依赖 shell32）。
    static void enterWorkspace() {
        const wchar_t* p     = readPointer<const wchar_t*>(processParameters(), PARAM_CMDLINE);
        bool           quote = false;
        Buffer         path{};
        for (int argument = 0; *p && argument < 2; ++p) {
            if (*p == L'"') {
                quote = !quote;
            } else if (!quote && (*p == L' ' || *p == L'\t')) {
                if (path.size || argument == 0) ++argument;
            } else if (argument == 1) {
                path.append(p, sizeof(wchar_t));
            }
        }
        // 工作区无效时直接退出，让客户端立刻看到启动失败，而不是在错误目录里静默执行。
        if (path.size && !SetCurrentDirectoryW(path.wide())) ExitProcess(2);
    }
} // namespace NanoExecMcp

extern "C" void entry() {
    using namespace NanoExecMcp;
    // 常驻数据（输入缓冲、会话表与会话环形缓冲）直接放进程默认堆，不另建堆，空闲时少占一个堆段。
    processHeap = currentHeap = readPointer<HANDLE>(__readgsqword(TEB_PEB), PEB_HEAP);
    sessions = static_cast<Session*>(HeapAlloc(processHeap, HEAP_ZERO_MEMORY, sizeof(Session) * MAX_SESSIONS));
    enterWorkspace();
    HANDLE input  = readPointer<HANDLE>(processParameters(), PARAM_STDIN);
    HANDLE output = readPointer<HANDLE>(processParameters(), PARAM_STDOUT);
    // MCP 协议流的句柄不允许被子进程继承（客户端可能以可继承方式创建它们）
    SetHandleInformation(input, HANDLE_FLAG_INHERIT, 0);
    SetHandleInformation(output, HANDLE_FLAG_INHERIT, 0);

    Buffer pending{};
    DWORD  count;
    for (bool eof = false; !eof;) {
        // 每次阻塞等待输入前裁剪工作集：空闲时物理内存交还系统，下一请求按需软缺页取回，代价可忽略。
        SetProcessWorkingSetSize(reinterpret_cast<HANDLE>(-1), static_cast<SIZE_T>(-1), static_cast<SIZE_T>(-1));
        pending.reserve(pending.size + READ_CHUNK + 2);
        if (!ReadFile(input, pending.data + pending.size, READ_CHUNK, &count, nullptr) || !count) {
            eof                        = true; // 补一个换行，让 EOF 前缺少结尾换行的最后一条消息也得到处理
            pending.data[pending.size] = '\n';
            count                      = 1;
        }
        DWORD start   = 0;
        pending.size += count;
        for (DWORD i = pending.size - count; i < pending.size; ++i) {
            if (pending.data[i] != '\n') continue;
            pending.data[i] = 0;
            if (*skipSpace(pending.data + start)) {
                currentHeap = HeapCreate(0, 0, 0);
                handleMessage(pending.data + start, output);
                HeapDestroy(currentHeap);
                currentHeap = processHeap;
            }
            start = i + 1;
        }
        memcpy(pending.data, pending.data + start, pending.size - start);
        pending.size -= start;
        if (pending.size > (1u << 26)) pending.size = 0; // 超过 64 MiB 仍无换行：丢弃，防止无界增长
    }
    // 客户端断开：结束仍在运行的会话并删除它们的临时批处理（进程退出时 Job 也会兜底回收进程）
    for (DWORD i = 0; i < MAX_SESSIONS; ++i) {
        if (sessions[i].id) releaseSession(sessions[i]);
    }
    ExitProcess(0);
}
