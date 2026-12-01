// NanoExecMcp —— 零 CRT、纯 kernel32 的 stdio MCP 服务器，只提供一个 exec 工具。
// 协议：stdin/stdout 按行分隔的 JSON-RPC 2.0；启动参数 argv[1] 为可选工作区路径。
// 约束：不链接任何 CRT（/NODEFAULTLIB），不用异常/RTTI/全局构造，所有系统调用走 W 版本。
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#include <intrin.h>

// 编译器会为结构体清零/拷贝隐式生成 memset/memcpy 调用，零 CRT 下必须自己提供。
extern "C" {
#pragma function(memset, memcpy)
void* __cdecl memset(void* dst, int value, size_t size) {
    __stosb(static_cast<unsigned char*>(dst), static_cast<unsigned char>(value), size);
    return dst;
}
// rep movsb 按字节正向拷贝，dst < src 的重叠场景（缓冲区前移）同样安全。
void* __cdecl memcpy(void* dst, const void* src, size_t size) {
    __movsb(static_cast<unsigned char*>(dst), static_cast<const unsigned char*>(src), size);
    return dst;
}
}

namespace NanoExecMcp {
    constexpr DWORD DEFAULT_TIMEOUT_MS = 60000;
    constexpr DWORD MAX_OUTPUT_BYTES   = 1u << 20; // 超出部分丢弃并标注截断
    constexpr DWORD READ_CHUNK         = 4096;     // 与默认管道缓冲一致：单次读取不会更多，预留更大只会白占内存
    // 直接读取 x64 上多年未变的系统结构，省掉对应的 kernel32 导入（每个导入约 40 字节）。
    constexpr DWORD TEB_PROCESS_ID = 0x40; // TEB.ClientId.UniqueProcess（等价 GetCurrentProcessId）
    constexpr DWORD TEB_LAST_ERROR = 0x68; // TEB.LastErrorValue（等价 GetLastError）
    constexpr DWORD TEB_PEB        = 0x60; // TEB.ProcessEnvironmentBlock
    constexpr DWORD PEB_PARAMETERS = 0x20; // PEB.ProcessParameters
    constexpr DWORD PEB_HEAP       = 0x30; // PEB.ProcessHeap（等价 GetProcessHeap）
    constexpr DWORD PARAM_STDIN    = 0x20; // RTL_USER_PROCESS_PARAMETERS.StandardInput（等价 GetStdHandle）
    constexpr DWORD PARAM_STDOUT   = 0x28; // RTL_USER_PROCESS_PARAMETERS.StandardOutput
    constexpr DWORD PARAM_CMDLINE  = 0x78; // RTL_USER_PROCESS_PARAMETERS.CommandLine.Buffer（等价 GetCommandLineW）

    template <typename T>
    T readPointer(ULONG_PTR base, DWORD offset) {
        return *reinterpret_cast<T*>(base + offset);
    }
    inline ULONG_PTR processParameters() { return readPointer<ULONG_PTR>(__readgsqword(TEB_PEB), PEB_PARAMETERS); }
    // KUSER_SHARED_DATA.NtSystemRoot：固定映射在 0x7FFE0030 的 Windows 目录（如 C:\Windows）。
    static const wchar_t* const SYSTEM_ROOT = reinterpret_cast<const wchar_t*>(0x7FFE0030);
    // PowerShell 前缀：关进度条（0 即 SilentlyContinue，避免 CLIXML 噪音），控制台输出编码切到无 BOM 的 UTF-8。
    constexpr char PS_PREFIX[] = "$ProgressPreference=0;[Console]::OutputEncoding=[Text.UTF8Encoding]::new();";
    constexpr char TOOLS_LIST[] =
        ",\"result\":{\"tools\":[{\"name\":\"exec\",\"description\":\"Run a shell command, get merged "
        "stdout/stderr and exit code. Leftover background processes are killed.\",\"inputSchema\":{\"type\":"
        "\"object\",\"properties\":{\"command\":{\"type\":\"string\"},\"shell\":{\"enum\":[\"cmd\","
        "\"powershell\"]},\"cwd\":{\"type\":\"string\",\"description\":\"relative to workspace\"},"
        "\"timeout\":{\"type\":\"integer\",\"description\":\"ms, default 60000\"}},\"required\":"
        "[\"command\"]}}]}}\n";

    // 当前分配堆。处理每条消息时切到一次性私有堆，结束后整堆销毁，因此 Buffer 无需析构也无需释放。
    static HANDLE currentHeap;

    // 字节缓冲区，同时承载 UTF-8 与 UTF-16 内容；末尾始终保留两个 0 字节，可直接当窄/宽 C 字符串使用。
    struct Buffer {
        char* data;
        DWORD size;
        DWORD capacity;

        __declspec(noinline) void reserve(DWORD bytes) {
            if (bytes <= capacity) return;
            capacity    = bytes * 2;
            void* block = data ? HeapReAlloc(currentHeap, 0, data, capacity) : HeapAlloc(currentHeap, 0, capacity);
            if (!block) ExitProcess(1);
            data = static_cast<char*>(block);
        }
        __declspec(noinline) void resize(DWORD bytes) {
            reserve(bytes + 2);
            size           = bytes;
            data[size]     = 0;
            data[size + 1] = 0;
        }
        __declspec(noinline) void append(const void* src, DWORD bytes) {
            reserve(size + bytes + 2);
            memcpy(data + size, src, bytes);
            resize(size + bytes);
        }
        void                      push(char value) { append(&value, 1); }
        __declspec(noinline) void appendText(const char* text) {
            DWORD length = 0;
            while (text[length]) ++length;
            append(text, length);
        }
        wchar_t* wide() const { return reinterpret_cast<wchar_t*>(data); }
    };

    // ---------------- 极简 JSON：只做"按需定位 + 原样拷贝"，输入以 0 结尾作为哨兵 ----------------

    static const char* skipSpace(const char* p) {
        while (*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n') ++p;
        return p;
    }

    // 跳过一个完整的 JSON 值，返回其后的位置；结构残缺返回 nullptr。宽松但永不越界。
    static const char* skipValue(const char* p) {
        if (!p) return nullptr;
        p         = skipSpace(p);
        int depth = 0;
        do {
            char c = *p;
            if (!c) return nullptr;
            if (c == '"') {
                for (++p; *p != '"'; ++p) {
                    if (!*p || (*p == '\\' && !*++p)) return nullptr;
                }
                ++p;
            } else if (c == '{' || c == '[') {
                ++depth, ++p;
            } else if (c == '}' || c == ']') {
                if (--depth < 0) return nullptr;
                ++p;
            } else if (depth == 0) {
                while (*p && *p != ',' && *p != '}' && *p != ']' && static_cast<unsigned char>(*p) > ' ') ++p;
                return p;
            } else {
                ++p;
            }
        } while (depth > 0);
        return p;
    }

    // token 是否以给定字面量开头（字面量带引号，如 "\"exec\""，引号保证了整词匹配）。
    static bool rawEquals(const char* p, const char* literal) {
        if (!p) return false;
        while (*literal) {
            if (*p++ != *literal++) return false;
        }
        return true;
    }

    // 在对象的顶层成员中查找 key，返回值的起始位置；找不到返回 nullptr。
    static const char* findKey(const char* p, const char* key) {
        if (!p || *(p = skipSpace(p)) != '{') return nullptr;
        for (p = skipSpace(p + 1); *p == '"'; p = skipSpace(p + 1)) {
            const char* name = p + 1;
            const char* end  = skipValue(p);
            if (!end) return nullptr;
            const char* k = key;
            while (name < end - 1 && *k && *name == *k) ++name, ++k;
            bool match = name == end - 1 && !*k;
            if (*(p = skipSpace(end)) != ':') return nullptr;
            p = skipSpace(p + 1);
            if (match) return p;
            if (!(p = skipValue(p)) || *(p = skipSpace(p)) != ',') return nullptr;
        }
        return nullptr;
    }

    // 合法 id：字符串，或只含数字与负号的整数；残缺值或其他形态会让回包变成非法 JSON，必须拒绝。
    static bool isValidId(const char* id) {
        const char* end = skipValue(id);
        if (!end || end == id) return false;
        if (*id == '"') return true;
        for (; id < end; ++id) {
            if ((*id < '0' || *id > '9') && *id != '-') return false;
        }
        return true;
    }

    static DWORD parseHex4(const char* p) {
        DWORD value = 0;
        for (int i = 0; i < 4; ++i) {
            char c = p[i];
            int  digit =
                c >= '0' && c <= '9' ? c - '0' : ((c | 0x20) >= 'a' && (c | 0x20) <= 'f' ? (c | 0x20) - 'a' + 10 : -1);
            if (digit < 0) return 0x110000; // 非法标记
            value = value << 4 | digit;
        }
        return value;
    }

    static void appendCodePoint(Buffer& out, DWORD cp) {
        if (cp >= 0xD800 && cp <= 0xDFFF) cp = 0xFFFD; // 孤立代理项
        DWORD count = cp < 0x80 ? 1 : cp < 0x800 ? 2 : cp < 0x10000 ? 3 : 4;
        char  bytes[4];
        for (DWORD i = count; --i;) bytes[i] = static_cast<char>(0x80 | (cp & 0x3F)), cp >>= 6;
        bytes[0] = static_cast<char>(cp | (0xF0E0C00000ull >> 8 * count & 0xFF)); // 前导标记 1→00 2→C0 3→E0 4→F0
        out.append(bytes, count);
    }

    // 解码 JSON 字符串（处理全部转义与代理对）为 UTF-8；p 必须指向开引号。
    static bool parseString(const char* p, Buffer& out) {
        out.resize(0);
        if (!p || *p++ != '"') return false;
        for (;;) {
            char c = *p++;
            if (!c) return false;
            if (c == '"') return true;
            if (c == '\\') {
                c = *p++;
                if (c == 'u') {
                    DWORD cp = parseHex4(p);
                    if (cp > 0xFFFF) return false;
                    p += 4;
                    if (cp >= 0xD800 && cp < 0xDC00 && p[0] == '\\' && p[1] == 'u') {
                        DWORD low = parseHex4(p + 2);
                        if (low >= 0xDC00 && low <= 0xDFFF) {
                            cp  = 0x10000 + ((cp - 0xD800) << 10) + (low - 0xDC00);
                            p  += 6;
                        }
                    }
                    appendCodePoint(out, cp);
                    continue;
                }
                if (!c) return false;
                // \" \\ \/ 原样保留，其余按控制字符映射
                c = c == 'n' ? '\n' : c == 'r' ? '\r' : c == 't' ? '\t' : c == 'b' ? '\b' : c == 'f' ? '\f' : c;
            }
            out.push(c);
        }
    }

    static void appendJsonString(Buffer& out, const char* text, DWORD length) {
        out.push('"');
        for (DWORD i = 0; i < length; ++i) {
            unsigned char c = static_cast<unsigned char>(text[i]);
            if (c == '\r' && text[i + 1] == '\n') continue; // CRLF 折叠为 LF，给模型省 token
            if (c == '"' || c == '\\') {
                out.push('\\');
            } else if (c < 0x20) {
                char escape[] = {'\\', 'u', '0', '0', "0123456789abcdef"[c >> 4], "0123456789abcdef"[c & 15]};
                if (c == '\n') escape[1] = 'n';
                out.append(escape, c == '\n' ? 2 : 6);
                continue;
            }
            out.push(static_cast<char>(c));
        }
        out.push('"');
    }

    static void appendInt(Buffer& out, int value) {
        char  digits[12];
        int   count = 0;
        DWORD rest  = value < 0 ? 0u - static_cast<DWORD>(value) : static_cast<DWORD>(value);
        do digits[count++] = static_cast<char>('0' + rest % 10);
        while (rest /= 10);
        if (value < 0) out.push('-');
        while (count) out.push(digits[--count]);
    }

    // ---------------- 编码转换：协议侧一律 UTF-8，系统侧一律 UTF-16 ----------------

    // UTF-8（或指定代码页）→ UTF-16，结果放在新 Buffer 中（随请求堆释放），size 为字节数。
    static Buffer toWide(const Buffer& text, UINT codePage = CP_UTF8) {
        Buffer out{};
        int    count = MultiByteToWideChar(codePage, 0, text.data, static_cast<int>(text.size), nullptr, 0);
        out.resize(static_cast<DWORD>(count) * 2);
        MultiByteToWideChar(codePage, 0, text.data, static_cast<int>(text.size), out.wide(), count);
        return out;
    }

    static void appendWideAsUtf8(Buffer& out, const wchar_t* text, int length) {
        int count = WideCharToMultiByte(CP_UTF8, 0, text, length, nullptr, 0, nullptr, nullptr);
        out.reserve(out.size + count + 2);
        WideCharToMultiByte(CP_UTF8, 0, text, length, out.data + out.size, count, nullptr, nullptr);
        out.resize(out.size + count);
    }

    static void appendBase64(Buffer& out, const unsigned char* bytes, DWORD length) {
        for (DWORD i = 0; i < length; i += 3) {
            DWORD chunk =
                bytes[i] << 16 | (i + 1 < length ? bytes[i + 1] << 8 : 0) | (i + 2 < length ? bytes[i + 2] : 0);
            for (DWORD j = 0; j < 4; ++j) {
                out.push(
                    i + j <= length
                        ? "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/"[chunk >> (18 - 6 * j) & 63]
                        : '='
                );
            }
        }
    }

    // ---------------- 进程执行 ----------------

    struct ReaderContext {
        HANDLE  pipe;
        Buffer* output;
    };

    // 读线程：持续抽干管道防止子进程写满阻塞；超过上限后反复读入同一块尾部空间即丢弃。
    static DWORD WINAPI readPipe(void* param) {
        auto& context = *static_cast<ReaderContext*>(param);
        auto& output  = *context.output;
        DWORD count;
        for (;;) {
            output.reserve(output.size + READ_CHUNK + 2);
            if (!ReadFile(context.pipe, output.data + output.size, READ_CHUNK, &count, nullptr) || !count) break;
            if (output.size <= MAX_OUTPUT_BYTES) output.size += count;
        }
        return 0;
    }

    struct ExecResult {
        DWORD exitCode;
        DWORD error; // 非 0 表示进程未能启动
        bool  timedOut;
    };

    // 运行命令并收集合并后的 stdout/stderr。整棵进程树挂在 KILL_ON_JOB_CLOSE 的 Job 上统一回收。
    static ExecResult
    runProcess(const wchar_t* application, wchar_t* commandLine, const wchar_t* cwd, DWORD timeoutMs, Buffer& output) {
        ExecResult          result{};
        SECURITY_ATTRIBUTES inheritable{.nLength = sizeof(SECURITY_ATTRIBUTES), .bInheritHandle = TRUE};
        HANDLE              readEnd, writeEnd;
        if (!CreatePipe(&readEnd, &writeEnd, &inheritable, 0)) {
            result.error = __readgsdword(TEB_LAST_ERROR);
            return result;
        }
        // 子进程 stdin 指向 NUL：绝不能让它读走 MCP 协议流。
        HANDLE nullInput = CreateFileW(
            L"NUL",
            GENERIC_READ,
            FILE_SHARE_READ | FILE_SHARE_WRITE,
            &inheritable,
            OPEN_EXISTING,
            0,
            nullptr
        );

        HANDLE                               job = CreateJobObjectW(nullptr, nullptr);
        JOBOBJECT_EXTENDED_LIMIT_INFORMATION limit{};
        limit.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE;
        SetInformationJobObject(job, JobObjectExtendedLimitInformation, &limit, sizeof(limit));

        STARTUPINFOW startup{.cb = sizeof(STARTUPINFOW), .dwFlags = STARTF_USESTDHANDLES};
        startup.hStdInput  = nullInput;
        startup.hStdOutput = writeEnd;
        startup.hStdError  = writeEnd;
        PROCESS_INFORMATION process;
        // CREATE_NO_WINDOW 给子进程独立的隐藏控制台，chcp 不会波及本进程；挂起启动保证入 Job 前不会派生孙进程。
        if (CreateProcessW(
                application,
                commandLine,
                nullptr,
                nullptr,
                TRUE,
                CREATE_NO_WINDOW | CREATE_SUSPENDED,
                nullptr,
                cwd,
                &startup,
                &process
            )) {
            AssignProcessToJobObject(job, process.hProcess);
            ResumeThread(process.hThread);
            CloseHandle(writeEnd); // 本进程不再持有写端，子孙全部退出后读线程才能收到 EOF
            writeEnd = nullptr;
            ReaderContext context{readEnd, &output};
            HANDLE        reader = CreateThread(nullptr, 0, readPipe, &context, 0, nullptr);
            result.timedOut      = WaitForSingleObject(process.hProcess, timeoutMs) == WAIT_TIMEOUT;
            TerminateJobObject(job, WAIT_TIMEOUT); // 回收残留子孙进程，使管道写端全部关闭
            WaitForSingleObject(reader, INFINITE);
            GetExitCodeProcess(process.hProcess, &result.exitCode);
            CloseHandle(reader);
            CloseHandle(process.hThread);
            CloseHandle(process.hProcess);
        } else {
            result.error = __readgsdword(TEB_LAST_ERROR);
        }
        CloseHandle(writeEnd);
        CloseHandle(nullInput);
        CloseHandle(readEnd);
        CloseHandle(job);
        return result;
    }

    // ---------------- MCP 方法 ----------------

    static void callExec(const char* arguments, Buffer& response) {
        // 所有 Buffer 都分配在本次请求的私有堆上，随堆整体释放。
        Buffer text{}, command{}, line{}, application{}, cwd{}, batch{}, wideBatch{};
        bool   failed = true;

        // 长度上限同时杜绝后续 UTF-16/Base64 膨胀导致的容量溢出（命令行本身上限 32767 字符）。
        if (!parseString(findKey(arguments, "command"), command) || command.size > 32767) {
            text.appendText("Missing or too long argument: command");
        } else {
            DWORD timeoutMs = DEFAULT_TIMEOUT_MS;
            if (const char* value = findKey(arguments, "timeout")) {
                DWORD parsed = 0;
                while (*value >= '0' && *value <= '9' && parsed < 100000000) parsed = parsed * 10 + (*value++ - '0');
                if (parsed) timeoutMs = parsed;
            }
            // 相对 cwd 由 CreateProcessW 以本进程当前目录（即工作区）为基准展开。
            parseString(findKey(arguments, "cwd"), cwd);

            // 解释器固定取系统目录下的绝对路径，避免工作区里放置同名 exe 被劫持。
            // 路径先以 UTF-8 拼接，最后整体转回 UTF-16，全程只用 W 版 API。
            int rootLength = 0;
            while (SYSTEM_ROOT[rootLength]) ++rootLength;
            appendWideAsUtf8(application, SYSTEM_ROOT, rootLength);
            application.appendText("\\System32\\");
            if (rawEquals(findKey(arguments, "shell"), "\"powershell\"")) {
                application.appendText("WindowsPowerShell\\v1.0\\powershell.exe");
                // -E(ncodedCommand) 传 UTF-16LE 的 Base64，命令原文无需任何引号转义，多行脚本也原样执行。
                text.appendText(PS_PREFIX);
                text.append(command.data, command.size);
                Buffer script = toWide(text);
                text.resize(0);
                line.appendText("powershell -NoP -NonI -EP Bypass -E ");
                appendBase64(line, reinterpret_cast<const unsigned char*>(script.data), script.size);
            } else {
                application.appendText("cmd.exe");
                // /s 让 cmd 只剥掉最外层引号；chcp 65001 让内建命令与多数控制台程序输出 UTF-8。
                line.appendText("cmd /d /s /c \"chcp 65001>nul&");
                // cmd /c 只认第一行。多行命令写成临时 .cmd 按真实批处理语义执行（同 GitHub Actions 的
                // shell: cmd，for 变量需写 %%i），换行统一为 CRLF；chcp 先于批处理读取生效，UTF-8 内容可直接写入。
                bool multiLine = false;
                text.appendText("@echo off\r\n");
                for (DWORD i = 0; i < command.size; ++i) {
                    char c = command.data[i];
                    if (c == '\r') continue;
                    if (c == '\n') multiLine = true, text.push('\r');
                    text.push(c);
                }
                if (multiLine) {
                    wchar_t tempDir[MAX_PATH];
                    appendWideAsUtf8(batch, tempDir, static_cast<int>(GetTempPathW(MAX_PATH, tempDir)));
                    batch.appendText("NanoExecMcp-");
                    appendInt(batch, static_cast<int>(__readgsqword(TEB_PROCESS_ID)));
                    batch.appendText(".cmd");
                    line.push('"');
                    line.append(batch.data, batch.size);
                    line.push('"');
                    wideBatch   = toWide(batch);
                    HANDLE file = CreateFileW(
                        wideBatch.wide(),
                        GENERIC_WRITE,
                        0,
                        nullptr,
                        CREATE_ALWAYS,
                        FILE_ATTRIBUTE_TEMPORARY,
                        nullptr
                    );
                    DWORD written;
                    WriteFile(file, text.data, text.size, &written, nullptr);
                    CloseHandle(file);
                } else {
                    line.append(command.data, command.size);
                }
                text.resize(0);
                line.push('"');
            }

            Buffer     wideCwd = toWide(cwd);
            ExecResult result  = runProcess(
                toWide(application).wide(),
                toWide(line).wide(),
                wideCwd.size ? wideCwd.wide() : nullptr,
                timeoutMs,
                text
            );
            if (wideBatch.size) DeleteFileW(wideBatch.wide());
            if (result.error) {
                text.appendText("Failed to start process, Win32 error ");
                appendInt(text, static_cast<int>(result.error));
            } else {
                bool truncated = text.size > MAX_OUTPUT_BYTES;
                if (truncated) {
                    text.size = MAX_OUTPUT_BYTES;
                    // 退到 UTF-8 字符边界，避免截断出半个字符导致整体被误判为非 UTF-8
                    while (text.size && (text.data[text.size - 1] & 0xC0) == 0x80) --text.size;
                    if (text.size && static_cast<unsigned char>(text.data[text.size - 1]) >= 0xC0) --text.size;
                }
                text.resize(text.size);
                // 输出若不是合法 UTF-8（无视 chcp 的老程序），按 ANSI 代码页重新解码。
                if (!MultiByteToWideChar(
                        CP_UTF8,
                        MB_ERR_INVALID_CHARS,
                        text.data,
                        static_cast<int>(text.size),
                        nullptr,
                        0
                    )) {
                    Buffer wide = toWide(text, CP_ACP);
                    text.resize(0);
                    appendWideAsUtf8(text, wide.wide(), static_cast<int>(wide.size / 2));
                }
                if (text.size && text.data[text.size - 1] != '\n') text.push('\n');
                if (truncated) text.appendText("[output truncated]\n");
                if (result.timedOut) {
                    text.appendText("[timed out, process tree killed]");
                } else {
                    text.appendText("[exit code: ");
                    appendInt(text, static_cast<int>(result.exitCode));
                    text.push(']');
                    failed = result.exitCode != 0;
                }
            }
        }
        response.appendText(",\"result\":{\"content\":[{\"type\":\"text\",\"text\":");
        appendJsonString(response, text.data, text.size);
        response.appendText("}],\"isError\":");
        response.appendText(failed ? "true}}\n" : "false}}\n");
    }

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
                response.appendText(
                    ",\"capabilities\":{\"tools\":{}},\"serverInfo\":{\"name\":\"NanoExecMcp\",\"version\":\"1.0.0\"}}}"
                    "\n"
                );
            } else if (rawEquals(method, "\"ping\"")) {
                response.appendText(",\"result\":{}}\n");
            } else if (rawEquals(method, "\"tools/list\"")) {
                response.appendText(TOOLS_LIST);
            } else if (!rawEquals(method, "\"tools/call\"")) {
                response.appendText(",\"error\":{\"code\":-32601,\"message\":\"Method not found\"}}\n");
            } else if (!rawEquals(findKey(params, "name"), "\"exec\"")) {
                response.appendText(",\"error\":{\"code\":-32602,\"message\":\"Unknown tool\"}}\n");
            } else {
                callExec(findKey(params, "arguments"), response);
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
    // 常驻数据（只有输入缓冲）直接放进程默认堆，不另建堆，空闲时少占一个堆段。
    HANDLE processHeap = currentHeap = readPointer<HANDLE>(__readgsqword(TEB_PEB), PEB_HEAP);
    enterWorkspace();
    HANDLE input  = readPointer<HANDLE>(processParameters(), PARAM_STDIN);
    HANDLE output = readPointer<HANDLE>(processParameters(), PARAM_STDOUT);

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
    ExitProcess(0);
}
