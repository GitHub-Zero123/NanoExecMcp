#pragma once
// 编码转换：协议侧一律 UTF-8，系统侧一律 UTF-16；子进程输出的编码识别与规范化。
#include "buffer.h"

namespace NanoExecMcp {
    // UTF-8 → UTF-16，结果放在新 Buffer 中（随请求堆释放），size 为字节数。
    Buffer toWide(const Buffer& text);

    // UTF-16 → UTF-8，追加到 out 末尾。
    void appendWideAsUtf8(Buffer& out, const wchar_t* text, int length);

    // 追加标准 Base64（PowerShell -EncodedCommand 用）。
    void appendBase64(Buffer& out, const unsigned char* bytes, DWORD length);

    // 把子进程原始输出统一成 UTF-8：
    // 1. NUL 字节明显偏多 → UTF-16LE（cmd /u、wmic 等），按宽字符解码；NUL
    // 落在偶数位说明环形尾部从奇数字节起，错开一位。
    // 2. 否则逐行判定：合法 UTF-8 的行原样保留，其余行按 ANSI 代码页（如 GBK）解码。
    //    逐行而非整体判定，UTF-8 程序（git、node）与 GBK 老程序混在同一次输出里时互不连累。
    void normalizeOutput(Buffer& text);
} // namespace NanoExecMcp
