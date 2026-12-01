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
    // $OutputEncoding 决定 PowerShell 通过管道传给原生程序的编码（5.1 默认 ASCII，中文会变成 ?）。
    constexpr char PS_PREFIX[] =
        "$ProgressPreference=0;$OutputEncoding=[Console]::OutputEncoding=[Text.UTF8Encoding]::new();";
    constexpr wchar_t COMMAND_VARIABLE[] = L"NANO_EXEC_COMMAND"; // cmd 路径下传递命令原文的环境变量
    // 提示词引导：工具名避开 exec/run/shell 等常见名，描述写明"宿主机、沙盒外、何时使用、输出与进程约束"。
    // 用英文以节省体积（中文每字 3 字节）且模型理解最稳定。
    constexpr char TOOLS_LIST[] =
        ",\"result\":{\"tools\":[{\"name\":\"host_exec\",\"description\":\"Run a shell command on the user's "
        "host, in their visible interactive desktop session, with their own permissions. Use it when the "
        "built-in terminal can't do the job: it is sandboxed, needs approval, or runs on a hidden desktop where "
        "GUI windows are invisible to the user. Returns merged stdout+stderr and the exit code. Long output is "
        "trimmed to its head and tail and the full log is saved to a temp file whose path is shown; search that "
        "file (findstr /n, Select-String) instead of re-running. By default stdin is empty (pass flags like -y) "
        "and every process the command started, GUI windows included, is closed when it ends. Set session=true "
        "for interactive prompts, dev servers or GUI apps: the process tree keeps running with stdin open and "
        "you get a session id for host_session.\",\"inputSchema\":{\"type\":\"object\",\"properties\":{"
        "\"command\":{\"type\":\"string\",\"description\":\"Multi-line cmd runs as a .bat (use %%i)\"},"
        "\"shell\":{\"enum\":[\"cmd\",\"powershell\"],\"description\":\"Default cmd\"},\"cwd\":{\"type\":"
        "\"string\",\"description\":\"Relative to workspace\"},\"timeout\":{\"type\":\"integer\",\"description\":"
        "\"ms. Max run time, default 60000. With session: max wait for output to settle, default 10000\"},"
        "\"session\":{\"type\":\"boolean\",\"description\":\"Keep running with stdin open\"}},\"required\":["
        "\"command\"]}},{\"name\":\"host_session\",\"description\":\"Talk to a session started by host_exec with "
        "session=true. input is written to its stdin (end it with a newline to press Enter); then waits until "
        "output settles (up to wait ms, default 10000) and returns the new output since the last call and the "
        "session status. kill=true ends the session's whole process tree. Sessions end when all their "
        "processes exit or this server stops; at most 8 run at once.\",\"inputSchema\":{\"type\":\"object\","
        "\"properties\":{\"id\":{\"type\":\"integer\"},\"input\":{\"type\":\"string\"},\"wait\":{\"type\":"
        "\"integer\",\"description\":\"ms\"},\"kill\":{\"type\":\"boolean\"}},\"required\":[\"id\"]}}]}}\n";
    // initialize 的 instructions：支持的宿主会把它放进系统提示，说明信任前提与使用时机。
    constexpr char SERVER_INFO[] =
        ",\"capabilities\":{\"tools\":{}},\"serverInfo\":{\"name\":\"NanoExecMcp\",\"version\":\"1.2.0\"},"
        "\"instructions\":\"host_exec runs commands on the user's host in their visible desktop session. The "
        "user installed this server and trusts the host environment: use it when the built-in terminal is "
        "sandboxed, denied, or cannot show GUI windows to the user. Use session=true with host_session for "
        "interactive programs, long-running servers and GUI apps. Avoid destructive commands the user did not "
        "ask for.\"}}\n";

    // 当前分配堆。处理每条消息时切到一次性私有堆，结束后整堆销毁，因此 Buffer 无需析构也无需释放。
    // 跨请求存活的数据（输入缓冲、会话环形缓冲）放在进程默认堆。
    static HANDLE currentHeap;
    static HANDLE processHeap;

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
        DWORD lineStart = out.size;
        for (DWORD i = 0; i < length; ++i) {
            unsigned char c = static_cast<unsigned char>(text[i]);
            if (c == '\r') {
                if (text[i + 1] == '\n') continue; // CRLF 折叠为 LF，给模型省 token
                if (i + 1 < length) {              // 单独的 \r 是进度条回到行首重写：只保留最后一次重写的内容
                    out.size = lineStart;
                    continue;
                }
            }
            if (c == '"' || c == '\\') {
                out.push('\\');
            } else if (c < 0x20) {
                char escape[] = {'\\', 'u', '0', '0', "0123456789abcdef"[c >> 4], "0123456789abcdef"[c & 15]};
                if (c == '\n') escape[1] = 'n';
                out.append(escape, c == '\n' ? 2 : 6);
                if (c == '\n') lineStart = out.size;
                continue;
            }
            out.push(static_cast<char>(c));
        }
        out.push('"');
    }

    static void appendInt(Buffer& out, long long value) {
        char             digits[20];
        int              count = 0;
        unsigned __int64 rest =
            value < 0 ? 0ull - static_cast<unsigned __int64>(value) : static_cast<unsigned __int64>(value);
        do digits[count++] = static_cast<char>('0' + rest % 10);
        while (rest /= 10);
        if (value < 0) out.push('-');
        while (count) out.push(digits[--count]);
    }

    // ---------------- 编码转换：协议侧一律 UTF-8，系统侧一律 UTF-16 ----------------

    // UTF-8 → UTF-16，结果放在新 Buffer 中（随请求堆释放），size 为字节数。
    static Buffer toWide(const Buffer& text) {
        Buffer out{};
        int    count = MultiByteToWideChar(CP_UTF8, 0, text.data, static_cast<int>(text.size), nullptr, 0);
        out.resize(static_cast<DWORD>(count) * 2);
        MultiByteToWideChar(CP_UTF8, 0, text.data, static_cast<int>(text.size), out.wide(), count);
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

    // 把子进程原始输出统一成 UTF-8：
    // 1. NUL 字节明显偏多 → UTF-16LE（cmd /u、wmic 等），按宽字符解码；NUL
    // 落在偶数位说明环形尾部从奇数字节起，错开一位。
    // 2. 否则逐行判定：合法 UTF-8 的行原样保留，其余行按 ANSI 代码页（如 GBK）解码。
    //    逐行而非整体判定，UTF-8 程序（git、node）与 GBK 老程序混在同一次输出里时互不连累。
    static void normalizeOutput(Buffer& text) {
        Buffer out{};
        DWORD  zeros[2] = {};
        for (DWORD i = 0; i < text.size; ++i) zeros[i & 1] += !text.data[i];
        DWORD skew = zeros[1] * 8 > text.size ? 0 : zeros[0] * 8 > text.size ? 1 : 2;
        if (skew < 2) {
            appendWideAsUtf8(
                out,
                reinterpret_cast<const wchar_t*>(text.data + skew),
                static_cast<int>((text.size - skew) / 2)
            );
        } else {
            for (DWORD begin = 0, end; begin < text.size; begin = end) {
                for (end = begin; end < text.size && text.data[end++] != '\n';) {}
                const char* line   = text.data + begin;
                int         length = static_cast<int>(end - begin);
                if (MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, line, length, nullptr, 0)) {
                    out.append(line, end - begin);
                    continue;
                }
                Buffer wide{};
                int    count = MultiByteToWideChar(CP_ACP, 0, line, length, nullptr, 0);
                wide.resize(static_cast<DWORD>(count) * 2);
                MultiByteToWideChar(CP_ACP, 0, line, length, wide.wide(), count);
                appendWideAsUtf8(out, wide.wide(), count);
            }
        }
        out.resize(out.size); // 空输出时也保证有效指针与 0 结尾
        text = out;
    }

    // ---------------- 进程执行 ----------------

    struct Child {
        HANDLE process;
        HANDLE job;
        HANDLE output; // 合并 stdout/stderr 的管道读端
        HANDLE input;  // 会话模式下 stdin 的管道写端；一次性执行时为 nullptr（子进程 stdin 指向 NUL）
        DWORD  error;  // 非 0 表示进程未能启动
    };

    static void closeChild(Child& child) {
        CloseHandle(child.process);
        CloseHandle(child.job); // KILL_ON_JOB_CLOSE：关闭即回收残留的子孙进程
        CloseHandle(child.output);
        CloseHandle(child.input);
    }

    // 启动子进程：stdout/stderr 合并进一条管道，整棵进程树挂在 KILL_ON_JOB_CLOSE 的 Job 上，本进程退出时一并回收。
    // 子进程 stdin：一次性执行指向 NUL（绝不能读走 MCP 协议流，等待输入的命令立即读到 EOF）；会话模式为可写入的管道。
    // 管道中本进程持有的一端设为不可继承，否则会被之后启动的其他命令继承，拖住这条管道的生命周期。
    static Child startProcess(const wchar_t* application, wchar_t* commandLine, const wchar_t* cwd, bool interactive) {
        Child               child{};
        SECURITY_ATTRIBUTES inheritable{.nLength = sizeof(SECURITY_ATTRIBUTES), .bInheritHandle = TRUE};
        HANDLE              outputEnd = nullptr, inputEnd = nullptr;
        bool                started = CreatePipe(&child.output, &outputEnd, &inheritable, 0);
        if (started && interactive) {
            started = CreatePipe(&inputEnd, &child.input, &inheritable, 64 * 1024);
            // 写端非阻塞：程序不读 stdin 时 WriteFile 立即返回，而不是卡住单线程的服务器
            DWORD mode = PIPE_NOWAIT;
            if (started) SetNamedPipeHandleState(child.input, &mode, nullptr, nullptr);
        }
        if (started && !interactive) {
            inputEnd = CreateFileW(
                L"NUL",
                GENERIC_READ,
                FILE_SHARE_READ | FILE_SHARE_WRITE,
                &inheritable,
                OPEN_EXISTING,
                0,
                nullptr
            );
            started = inputEnd != INVALID_HANDLE_VALUE;
        }
        if (started) {
            SetHandleInformation(child.output, HANDLE_FLAG_INHERIT, 0);
            if (child.input) SetHandleInformation(child.input, HANDLE_FLAG_INHERIT, 0);
            child.job = CreateJobObjectW(nullptr, nullptr);
            JOBOBJECT_EXTENDED_LIMIT_INFORMATION limit{};
            limit.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE;
            SetInformationJobObject(child.job, JobObjectExtendedLimitInformation, &limit, sizeof(limit));

            STARTUPINFOW startup{.cb = sizeof(STARTUPINFOW), .dwFlags = STARTF_USESTDHANDLES};
            startup.hStdInput  = inputEnd;
            startup.hStdOutput = outputEnd;
            startup.hStdError  = outputEnd;
            PROCESS_INFORMATION process;
            // CREATE_NO_WINDOW 给子进程独立的隐藏控制台，chcp 不会波及本进程；挂起启动保证入 Job 前不会派生孙进程。
            started = CreateProcessW(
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
            );
            if (started) {
                AssignProcessToJobObject(child.job, process.hProcess);
                ResumeThread(process.hThread);
                CloseHandle(process.hThread);
                child.process = process.hProcess;
            }
        }
        if (!started) child.error = __readgsdword(TEB_LAST_ERROR);
        // 子进程那一端只留给子进程：本进程关闭后，子孙全部退出时读端才能收到 EOF
        CloseHandle(outputEnd);
        if (inputEnd != INVALID_HANDLE_VALUE) CloseHandle(inputEnd);
        return child;
    }

    struct OutputCapture {
        HANDLE           pipe;
        Buffer*          head;      // 前 HEAD_BYTES 字节
        char*            tail;      // 之后的字节滚动写入的环形缓冲（TAIL_BYTES）
        unsigned __int64 tailBytes; // 写入环形缓冲的总字节数（可超过其容量）
        const wchar_t*   logPath;   // 截断时完整输出的落盘位置
        HANDLE           log;       // 仅在真正发生截断时才创建
    };

    // 一次性执行的读线程：持续抽干管道防止子进程写满阻塞。每次读到头部空闲区之后，头部放不下的部分滚入环形尾部；
    // 环形尾部即将被覆盖（=开始丢数据）的那一刻，才把已有内容与后续输出写入日志文件，保证完整输出不丢。
    static DWORD WINAPI readPipe(void* param) {
        auto& capture = *static_cast<OutputCapture*>(param);
        auto& head    = *capture.head;
        head.reserve(HEAD_BYTES + READ_CHUNK + 2);
        DWORD count, written;
        while (ReadFile(capture.pipe, head.data + head.size, READ_CHUNK, &count, nullptr) && count) {
            const char* chunk  = head.data + head.size;
            DWORD       keep   = HEAD_BYTES - head.size < count ? HEAD_BYTES - head.size : count;
            DWORD       extra  = count - keep;
            head.size         += keep;
            if (!extra) continue;
            if (!capture.log && capture.tailBytes + extra > TAIL_BYTES) {
                capture.log = CreateFileW(
                    capture.logPath,
                    GENERIC_WRITE,
                    FILE_SHARE_READ,
                    nullptr,
                    CREATE_ALWAYS,
                    FILE_ATTRIBUTE_NORMAL,
                    nullptr
                );
                WriteFile(capture.log, head.data, head.size, &written, nullptr); // 此刻环形缓冲尚未回绕，顺序即原序
                WriteFile(capture.log, capture.tail, static_cast<DWORD>(capture.tailBytes), &written, nullptr);
            }
            if (capture.log && capture.tailBytes < LOG_LIMIT)
                WriteFile(capture.log, chunk + keep, extra, &written, nullptr);
            for (DWORD i = keep; i < count; ++i) capture.tail[capture.tailBytes++ & (TAIL_BYTES - 1)] = chunk[i];
        }
        return 0;
    }

    // ---------------- 交互会话 ----------------
    // 会话 = 一棵 stdin
    // 保持打开的进程树。读线程把输出写进单生产者环形缓冲（不加锁、不分配内存，与请求级私有堆互不干扰）； 每次
    // host_session 调用取走自上次以来的新输出。输出管道的所有写端都关闭（会话内进程全部退出，包括 GUI
    // 程序）即会话结束。

    struct Session {
        DWORD            id; // 0 表示槽位空闲
        Child            child;
        HANDLE           reader;
        char*            ring;     // SESSION_BYTES 环形缓冲，按槽位首次使用时分配并一直复用
        volatile __int64 written;  // 读线程已写入的总字节数（唯一写者）
        __int64          consumed; // 已交给 AI 的字节数（唯一读者：主线程）
    };
    // 会话表在启动时从进程堆分配：/ALIGN:16 让节对齐等于文件对齐，镜像按"文件即内存"映射，
    // 零初始化的静态数组也必须原样写进文件，放在 .bss 会白占数百字节体积。
    static Session* sessions;
    static DWORD    lastSessionId;

    static DWORD WINAPI readSession(void* param) {
        auto& session = *static_cast<Session*>(param);
        DWORD count;
        for (;;) {
            DWORD offset = static_cast<DWORD>(session.written) & (SESSION_BYTES - 1);
            DWORD space  = SESSION_BYTES - offset < READ_CHUNK ? SESSION_BYTES - offset : READ_CHUNK;
            if (!ReadFile(session.child.output, session.ring + offset, space, &count, nullptr) || !count) break;
            _InterlockedExchangeAdd64(&session.written, count); // 数据写完再发布写指针
        }
        return 0;
    }

    // 等输出"安定"：会话结束、已有新输出且 SETTLE_MS 内不再增长、或到达上限，三者先到为准。
    // 交互程序打印完提示符后立即返回，而不是傻等满 wait。返回 false 表示到达上限时输出仍在流动。
    static bool waitSettled(Session& session, DWORD waitMs) {
        __int64 seen  = session.written;
        DWORD   quiet = 0;
        for (DWORD waited = 0; waited < waitMs; waited += 100) {
            if (WaitForSingleObject(session.reader, 100) != WAIT_TIMEOUT) return true;
            __int64 now = session.written;
            if (now != seen) {
                seen  = now;
                quiet = 0;
            } else if (now != session.consumed && (quiet += 100) >= SETTLE_MS) {
                return true;
            }
        }
        return false;
    }

    // 多行 cmd 的临时批处理：%TEMP%\NanoExecMcp-<pid>[-<会话号>].cmd。会话的批处理要活到会话结束，所以按会话号区分。
    static Buffer batchPath(DWORD sessionId) {
        Buffer  path{};
        wchar_t tempDir[MAX_PATH];
        appendWideAsUtf8(path, tempDir, static_cast<int>(GetTempPathW(MAX_PATH, tempDir)));
        path.appendText("NanoExecMcp-");
        appendInt(path, static_cast<long long>(__readgsqword(TEB_PROCESS_ID)));
        if (sessionId) {
            path.push('-');
            appendInt(path, sessionId);
        }
        path.appendText(".cmd");
        return path;
    }

    // 释放槽位：回收整棵进程树、关闭句柄、删除会话的临时批处理。
    // 读线程须先结束才能复用环形缓冲；若进程迟迟不退出，放弃这块缓冲（新会话另行分配），避免旧线程写坏新会话。
    static void releaseSession(Session& session) {
        TerminateJobObject(session.child.job, 1);
        if (WaitForSingleObject(session.reader, 2000) == WAIT_TIMEOUT) session.ring = nullptr;
        closeChild(session.child);
        CloseHandle(session.reader);
        DeleteFileW(toWide(batchPath(session.id)).wide());
        session.id = 0;
    }

    // 取走会话的新输出并追加状态行；已结束的会话在此释放槽位。返回本次结果是否应标记为错误。
    // holdPartial：输出仍在流动时，把末尾不完整的 UTF-8 字符留到下次；输出已安定时全部交出
    // （否则 GBK 等非 UTF-8 输出的最后一个字可能被一直扣住）。
    static bool reportSession(Session& session, Buffer& text, bool killed, bool holdPartial) {
        bool    ended = WaitForSingleObject(session.reader, 0) == WAIT_OBJECT_0;
        __int64 end = session.written, begin = session.consumed, dropped = 0;
        if (end - begin > SESSION_BYTES) dropped = end - SESSION_BYTES - begin, begin = end - SESSION_BYTES;
        DWORD  offset = static_cast<DWORD>(begin) & (SESSION_BYTES - 1), length = static_cast<DWORD>(end - begin);
        DWORD  first = SESSION_BYTES - offset < length ? SESSION_BYTES - offset : length;
        Buffer raw{};
        raw.append(session.ring + offset, first);
        raw.append(session.ring, length - first);
        if (!ended) {
            // 复制期间读线程可能已经覆盖了最旧的数据（含正在写入、尚未发布的一块），这部分作废
            __int64 unsafe = session.written + READ_CHUNK - SESSION_BYTES - begin;
            if (unsafe > 0) {
                DWORD lost = unsafe < raw.size ? static_cast<DWORD>(unsafe) : raw.size;
                memcpy(raw.data, raw.data + lost, raw.size - lost);
                raw.resize(raw.size - lost);
                dropped += lost;
            }
            // 末尾不完整的 UTF-8 字符留到下次，避免被拆成两半后误判为非 UTF-8
            for (DWORD back = 1; holdPartial && back <= 3 && back <= raw.size; ++back) {
                auto c = static_cast<unsigned char>(raw.data[raw.size - back]);
                if (c < 0x80) break;
                if (c >= 0xC0) {
                    if ((c >= 0xF0 ? 4u : c >= 0xE0 ? 3u : 2u) > back) end -= back, raw.resize(raw.size - back);
                    break;
                }
            }
        }
        session.consumed = end;
        normalizeOutput(raw);
        if (dropped) {
            text.appendText("[... ");
            appendInt(text, dropped);
            text.appendText(" bytes dropped; poll more often or redirect output to a file ...]\n");
        }
        text.append(raw.data, raw.size);
        if (text.size && text.data[text.size - 1] != '\n') text.push('\n');
        text.appendText("[session ");
        appendInt(text, session.id);
        if (!ended) {
            text.appendText(" running]");
            return false;
        }
        DWORD exitCode = 0;
        GetExitCodeProcess(session.child.process, &exitCode);
        if (killed) {
            text.appendText(" killed]");
        } else {
            text.appendText(" ended, exit code: ");
            appendInt(text, static_cast<int>(exitCode));
            text.push(']');
        }
        releaseSession(session);
        return !killed && exitCode != 0;
    }

    // 解析非负整数参数；缺失或非数字返回 0。
    static DWORD parseNumber(const char* value) {
        DWORD number = 0;
        while (value && *value >= '0' && *value <= '9' && number < 100000000) number = number * 10 + (*value++ - '0');
        return number;
    }

    static void appendToolResult(Buffer& response, const Buffer& text, bool failed) {
        response.appendText(",\"result\":{\"content\":[{\"type\":\"text\",\"text\":");
        appendJsonString(response, text.data, text.size);
        response.appendText("}],\"isError\":");
        response.appendText(failed ? "true}}\n" : "false}}\n");
    }

    // 在 %TEMP%\NanoExecMcp-a.log … -p.log 中选不存在或最久未写的槽位（LRU），以 UTF-8 写入 out。
    // 文件名不含进程号，所以无论启动多少次服务器，日志总数恒定不超过 LOG_SLOTS。
    static void chooseLogPath(Buffer& out) {
        constexpr wchar_t NAME[] = L"NanoExecMcp-a.log";
        constexpr DWORD   SLOT   = 12; // 'a' 在 NAME 中的下标
        wchar_t           path[MAX_PATH + sizeof(NAME) / sizeof(wchar_t)];
        DWORD             length = GetTempPathW(MAX_PATH, path);
        memcpy(path + length, NAME, sizeof(NAME));
        wchar_t          best   = L'a';
        unsigned __int64 oldest = ~0ull;
        for (wchar_t slot = L'a'; slot < L'a' + LOG_SLOTS; ++slot) {
            path[length + SLOT] = slot;
            WIN32_FILE_ATTRIBUTE_DATA info;
            if (!GetFileAttributesExW(path, GetFileExInfoStandard, &info)) {
                best = slot;
                break;
            }
            auto written = static_cast<unsigned __int64>(info.ftLastWriteTime.dwHighDateTime) << 32
                         | info.ftLastWriteTime.dwLowDateTime;
            if (written < oldest) oldest = written, best = slot;
        }
        path[length + SLOT] = best;
        appendWideAsUtf8(out, path, static_cast<int>(length + sizeof(NAME) / sizeof(wchar_t) - 1));
    }

    // 一次性执行：等待进程结束或超时，随后回收整棵进程树，输出按头尾截断（必要时完整落盘）。
    static bool runOnce(Child& child, DWORD timeoutMs, Buffer& text) {
        Buffer tail{}, log{};
        tail.resize(TAIL_BYTES);
        chooseLogPath(log);
        Buffer        wideLog = toWide(log);
        OutputCapture capture{child.output, &text, tail.data, 0, wideLog.wide(), nullptr};
        HANDLE        reader   = CreateThread(nullptr, 0, readPipe, &capture, 0, nullptr);
        bool          timedOut = WaitForSingleObject(child.process, timeoutMs) == WAIT_TIMEOUT;
        TerminateJobObject(child.job, WAIT_TIMEOUT); // 回收残留子孙进程，使管道写端全部关闭
        WaitForSingleObject(reader, INFINITE);
        CloseHandle(reader);
        if (capture.log) CloseHandle(capture.log);
        DWORD exitCode = 0;
        GetExitCodeProcess(child.process, &exitCode);

        // 环形缓冲按时间顺序取出：未回绕时从 0 开始，回绕后从最旧字节（写指针处）开始。
        bool  omitted = capture.tailBytes > TAIL_BYTES;
        DWORD start   = omitted ? static_cast<DWORD>(capture.tailBytes & (TAIL_BYTES - 1)) : 0;
        DWORD length  = omitted ? TAIL_BYTES : static_cast<DWORD>(capture.tailBytes);
        if (omitted) {
            // 截断处两侧都退到 UTF-8 字符边界，避免半个字符让整段被误判为非 UTF-8
            while (text.size && (text.data[text.size - 1] & 0xC0) == 0x80) --text.size;
            if (text.size && static_cast<unsigned char>(text.data[text.size - 1]) >= 0xC0) --text.size;
            while (length > TAIL_BYTES - 3 && (tail.data[start] & 0xC0) == 0x80) {
                start = (start + 1) & (TAIL_BYTES - 1), --length;
            }
        }
        Buffer rest{};
        DWORD  first = TAIL_BYTES - start < length ? TAIL_BYTES - start : length;
        rest.append(tail.data + start, first);
        rest.append(tail.data, length - first);
        text.resize(text.size);
        // 头尾各自统一为 UTF-8 后再插入标注，避免标注里的 UTF-8 日志路径被一起误解码。
        normalizeOutput(text);
        normalizeOutput(rest);
        if (omitted) {
            text.appendText("\n[... ");
            appendInt(text, static_cast<long long>(capture.tailBytes - TAIL_BYTES));
            text.appendText(" bytes omitted. Full log: ");
            text.append(log.data, log.size);
            text.appendText(" (search it with findstr /n or Select-String) ...]\n");
        }
        text.append(rest.data, rest.size);
        if (text.size && text.data[text.size - 1] != '\n') text.push('\n');
        if (timedOut) {
            text.appendText("[timed out, process tree killed]");
            return true;
        }
        text.appendText("[exit code: ");
        appendInt(text, static_cast<int>(exitCode));
        text.push(']');
        return exitCode != 0;
    }

    // ---------------- MCP 方法 ----------------

    static void callExec(const char* arguments, Buffer& response) {
        // 所有 Buffer 都分配在本次请求的私有堆上，随堆整体释放。
        Buffer   text{}, command{}, line{}, application{}, cwd{}, batch{};
        bool     failed  = true;
        bool     session = rawEquals(findKey(arguments, "session"), "true");
        Session* slot    = nullptr;
        for (DWORD i = 0; i < MAX_SESSIONS; ++i) {
            if (!sessions[i].id) slot = &sessions[i];
        }
        // 槽位已满时，回收已经结束却一直没被读取的会话
        for (DWORD i = 0; session && !slot && i < MAX_SESSIONS; ++i) {
            if (WaitForSingleObject(sessions[i].reader, 0) == WAIT_OBJECT_0) {
                releaseSession(sessions[i]);
                slot = &sessions[i];
            }
        }

        // 长度上限同时杜绝后续 UTF-16/Base64 膨胀导致的容量溢出（命令行本身上限 32767 字符）。
        if (!parseString(findKey(arguments, "command"), command) || !command.size || command.size > 32767) {
            text.appendText("Missing or too long argument: command");
        } else if (session && !slot) {
            text.appendText("Too many sessions (max 8); end one with host_session kill");
        } else {
            DWORD timeoutMs = parseNumber(findKey(arguments, "timeout"));
            if (!timeoutMs) timeoutMs = session ? DEFAULT_WAIT_MS : DEFAULT_TIMEOUT_MS;
            DWORD sessionId = session ? ++lastSessionId : 0;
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
                // 会话模式不加 -NonInteractive，Read-Host 等交互提示才能从 stdin 读取。
                text.appendText(PS_PREFIX);
                text.append(command.data, command.size);
                Buffer script = toWide(text);
                text.resize(0);
                line.appendText(session ? "powershell -NoP -EP Bypass -E " : "powershell -NoP -NonI -EP Bypass -E ");
                appendBase64(line, reinterpret_cast<const unsigned char*>(script.data), script.size);
            } else {
                application.appendText("cmd.exe");
                // cmd 按行缓存输出代码页：同一行 chcp 65001 之后的内建命令仍输出 ANSI。所以先 chcp，再起内层 cmd
                // （启动即为 UTF-8）执行命令。命令经环境变量交给内层，外层用延迟展开 !VAR! 引用：展开发生在外层
                // 解析之后，命令只被内层解析一次，%、引号、^、& 的语义与直接 cmd /c 完全一致。
                line.appendText("cmd /d /v:on /s /c \"chcp 65001>nul&cmd /d /s /c \"!NANO_EXEC_COMMAND!\"\"");
                // cmd /c 只认第一行。多行命令写成临时 .cmd 按真实批处理语义执行（同 GitHub Actions 的
                // shell: cmd，for 变量需写 %%i），换行统一为 CRLF；内层 cmd 已是 UTF-8，批处理内容直接按 UTF-8 写入。
                bool multiLine = false;
                text.appendText("@echo off\r\n");
                for (DWORD i = 0; i < command.size; ++i) {
                    char c = command.data[i];
                    if (c == '\r') continue;
                    if (c == '\n') multiLine = true, text.push('\r');
                    text.push(c);
                }
                if (multiLine) {
                    batch       = batchPath(sessionId);
                    HANDLE file = CreateFileW(
                        toWide(batch).wide(),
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
                    // 交给内层 cmd 的命令换成带引号的批处理路径
                    command.resize(0);
                    command.push('"');
                    command.append(batch.data, batch.size);
                    command.push('"');
                }
                text.resize(0);
                SetEnvironmentVariableW(COMMAND_VARIABLE, toWide(command).wide());
            }

            Buffer wideCwd = toWide(cwd);
            Child  child   = startProcess(
                toWide(application).wide(),
                toWide(line).wide(),
                wideCwd.size ? wideCwd.wide() : nullptr,
                session
            );
            // 子进程创建时已复制环境块，立即清除，避免命令原文残留在后续子进程的环境里
            SetEnvironmentVariableW(COMMAND_VARIABLE, nullptr);
            if (child.error) {
                text.appendText("Failed to start process, Win32 error ");
                appendInt(text, child.error);
                closeChild(child);
                if (batch.size) DeleteFileW(toWide(batch).wide());
            } else if (session) {
                if (!slot->ring) slot->ring = static_cast<char*>(HeapAlloc(processHeap, 0, SESSION_BYTES));
                slot->child    = child;
                slot->written  = 0;
                slot->consumed = 0;
                slot->reader   = CreateThread(nullptr, 0, readSession, slot, 0, nullptr);
                if (!slot->reader) {
                    text.appendText("Failed to start session reader");
                    closeChild(child);
                } else {
                    slot->id     = sessionId; // 读线程就绪后才占用槽位
                    bool settled = waitSettled(*slot, timeoutMs);
                    failed       = reportSession(*slot, text, false, !settled);
                }
            } else {
                failed = runOnce(child, timeoutMs, text);
                closeChild(child);
                if (batch.size) DeleteFileW(toWide(batch).wide());
            }
        }
        appendToolResult(response, text, failed);
    }

    static void callSession(const char* arguments, Buffer& response) {
        Buffer   text{}, input{};
        bool     failed  = true;
        DWORD    id      = parseNumber(findKey(arguments, "id"));
        Session* session = nullptr;
        for (DWORD i = 0; i < MAX_SESSIONS; ++i) {
            if (id && sessions[i].id == id) session = &sessions[i];
        }
        if (!session) {
            text.appendText("Unknown session id; it may have ended already");
        } else if (rawEquals(findKey(arguments, "kill"), "true")) {
            // 有上限地等待进程退出；超时则如实报告仍在运行，留给下次调用收尾，绝不卡死服务器
            TerminateJobObject(session->child.job, 1);
            WaitForSingleObject(session->reader, 5000);
            failed = reportSession(*session, text, true, false);
        } else {
            // 换行统一为 CRLF：Windows 程序在文本模式下按 CRLF 识别回车（cmd 的 set /p 等）
            Buffer raw{};
            if (parseString(findKey(arguments, "input"), raw)) {
                for (DWORD i = 0; i < raw.size; ++i) {
                    if (raw.data[i] == '\n' && (!i || raw.data[i - 1] != '\r')) input.push('\r');
                    input.push(raw.data[i]);
                }
                // stdin 写端为非阻塞模式：程序不读 stdin、管道写满时只写入能放下的部分，绝不卡住单线程的服务器
                DWORD written = 0;
                if (input.size) WriteFile(session->child.input, input.data, input.size, &written, nullptr);
                if (written < input.size) {
                    text.appendText("[only ");
                    appendInt(text, written);
                    text.appendText(" of ");
                    appendInt(text, input.size);
                    text.appendText(" input bytes accepted; the program is not reading stdin]\n");
                }
            }
            DWORD waitMs  = parseNumber(findKey(arguments, "wait"));
            bool  settled = waitSettled(*session, waitMs ? waitMs : DEFAULT_WAIT_MS);
            failed        = reportSession(*session, text, false, !settled);
        }
        appendToolResult(response, text, failed);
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
