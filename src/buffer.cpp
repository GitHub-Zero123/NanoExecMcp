// 内存：请求级私有堆 + 进程堆，以及同时承载 UTF-8/UTF-16 的字节缓冲区。
#include "buffer.h"

namespace NanoExecMcp {
    // 这几个方法调用点极多，强制不内联，避免每个调用点展开一份分配逻辑导致体积膨胀。
    __declspec(noinline) void Buffer::reserve(DWORD bytes) {
        if (bytes <= capacity) return;
        capacity    = bytes * 2;
        void* block = data ? HeapReAlloc(currentHeap, 0, data, capacity) : HeapAlloc(currentHeap, 0, capacity);
        if (!block) ExitProcess(1);
        data = static_cast<char*>(block);
    }

    __declspec(noinline) void Buffer::resize(DWORD bytes) {
        reserve(bytes + 2);
        size           = bytes;
        data[size]     = 0;
        data[size + 1] = 0;
    }

    __declspec(noinline) void Buffer::append(const void* src, DWORD bytes) {
        reserve(size + bytes + 2);
        memcpy(data + size, src, bytes);
        resize(size + bytes);
    }

    __declspec(noinline) void Buffer::appendText(const char* text) {
        DWORD length = 0;
        while (text[length]) ++length;
        append(text, length);
    }
} // namespace NanoExecMcp
