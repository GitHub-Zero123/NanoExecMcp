#pragma once
// 平台层：Windows 头文件，以及直接读取 x64 系统结构所需的固定偏移。
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#include <intrin.h>

namespace NanoExecMcp {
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
    // 用函数而非全局常量：reinterpret_cast 不是常量表达式，全局变量可能需要 CRT 动态初始化，而这里没有 CRT。
    inline const wchar_t* systemRoot() { return reinterpret_cast<const wchar_t*>(0x7FFE0030); }
} // namespace NanoExecMcp
