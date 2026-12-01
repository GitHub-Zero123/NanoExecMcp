// MCP 工具：host_exec（一次性执行 / 启动会话）与 host_session（会话交互），以及给模型看的工具描述。
#include "tools.h"
#include "config.h"
#include "json.h"
#include "text.h"
#include "process.h"
#include "session.h"

namespace NanoExecMcp {
    static void appendToolResult(Buffer& response, const Buffer& text, bool failed) {
        response.appendText(",\"result\":{\"content\":[{\"type\":\"text\",\"text\":");
        appendJsonString(response, text.data, text.size);
        response.appendText("}],\"isError\":");
        response.appendText(failed ? "true}}\n" : "false}}\n");
    }

    // PowerShell 前缀：关进度条（0 即 SilentlyContinue，避免 CLIXML 噪音），控制台输出编码切到无 BOM 的 UTF-8。
    // $OutputEncoding 决定 PowerShell 通过管道传给原生程序的编码（5.1 默认 ASCII，中文会变成 ?）。
    constexpr char PS_PREFIX[] =
        "$ProgressPreference=0;$OutputEncoding=[Console]::OutputEncoding=[Text.UTF8Encoding]::new();";
    constexpr wchar_t COMMAND_VARIABLE[] = L"NANO_EXEC_COMMAND"; // cmd 路径下传递命令原文的环境变量
    // 提示词引导：工具名避开 exec/run/shell 等常见名，描述写明"宿主机、沙盒外、何时使用、输出与进程约束"。
    // 用英文以节省体积（中文每字 3 字节）且模型理解最稳定。
    extern const char TOOLS_LIST[] =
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

    void callExec(const char* arguments, Buffer& response) {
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
            while (systemRoot()[rootLength]) ++rootLength;
            appendWideAsUtf8(application, systemRoot(), rootLength);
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
                if (!openSession(*slot, child, sessionId)) {
                    text.appendText("Failed to start session reader");
                    closeChild(child);
                } else {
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

    void callSession(const char* arguments, Buffer& response) {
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

} // namespace NanoExecMcp
