// 交互会话：后台读线程 + 无锁环形缓冲，按需取增量输出、写入 stdin、回收进程树。
#include "session.h"
#include "config.h"
#include "json.h"
#include "text.h"

namespace NanoExecMcp {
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

    bool openSession(Session& slot, const Child& child, DWORD id) {
        if (!slot.ring) slot.ring = static_cast<char*>(HeapAlloc(processHeap, 0, SESSION_BYTES));
        slot.child    = child;
        slot.written  = 0;
        slot.consumed = 0;
        slot.reader   = CreateThread(nullptr, 0, readSession, &slot, 0, nullptr);
        if (!slot.reader) return false;
        slot.id = id; // 读线程就绪后才占用槽位
        return true;
    }

    bool waitSettled(Session& session, DWORD waitMs) {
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

    void releaseSession(Session& session) {
        TerminateJobObject(session.child.job, 1);
        if (WaitForSingleObject(session.reader, 2000) == WAIT_TIMEOUT) session.ring = nullptr;
        closeChild(session.child);
        CloseHandle(session.reader);
        DeleteFileW(toWide(batchPath(session.id)).wide());
        session.id = 0;
    }

    bool reportSession(Session& session, Buffer& text, bool killed, bool holdPartial) {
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

} // namespace NanoExecMcp
