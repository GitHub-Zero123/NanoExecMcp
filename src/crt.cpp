// 零 CRT 运行时补丁：编译器会为结构体清零/拷贝隐式生成 memset/memcpy 调用，不链接 CRT 时必须自己提供。
#include "platform.h"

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
