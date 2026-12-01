#pragma once
// 内存：请求级私有堆 + 进程堆，以及同时承载 UTF-8/UTF-16 的字节缓冲区。
#include "platform.h"

namespace NanoExecMcp {
    // 当前分配堆。处理每条消息时切到一次性私有堆，结束后整堆销毁，因此 Buffer 无需析构也无需释放。
    // 跨请求存活的数据（输入缓冲、会话表、会话环形缓冲）放在进程默认堆。
    inline HANDLE currentHeap;
    inline HANDLE processHeap;

    // 字节缓冲区，同时承载 UTF-8 与 UTF-16 内容；末尾始终保留两个 0 字节，可直接当窄/宽 C 字符串使用。
    struct Buffer {
        char* data;
        DWORD size;
        DWORD capacity;

        void     reserve(DWORD bytes);
        void     resize(DWORD bytes);
        void     append(const void* src, DWORD bytes);
        void     appendText(const char* text);
        void     push(char value) { append(&value, 1); }
        wchar_t* wide() const { return reinterpret_cast<wchar_t*>(data); }
    };
} // namespace NanoExecMcp
