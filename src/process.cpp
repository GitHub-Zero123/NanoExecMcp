// 子进程：启动（管道 + KILL_ON_JOB_CLOSE Job）与一次性执行（头尾截断、完整输出落盘）。
#include "process.h"
#include "config.h"
#include "json.h"
#include "text.h"

namespace NanoExecMcp {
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

    void closeChild(Child& child) {
        CloseHandle(child.process);
        CloseHandle(child.job); // KILL_ON_JOB_CLOSE：关闭即回收残留的子孙进程
        CloseHandle(child.output);
        CloseHandle(child.input);
    }

    Child startProcess(const wchar_t* application, wchar_t* commandLine, const wchar_t* cwd, bool interactive) {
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

    Buffer batchPath(DWORD sessionId) {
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

    bool runOnce(Child& child, DWORD timeoutMs, Buffer& text) {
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

} // namespace NanoExecMcp
