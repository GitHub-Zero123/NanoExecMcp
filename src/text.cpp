// 编码转换：协议侧一律 UTF-8，系统侧一律 UTF-16；子进程输出的编码识别与规范化。
#include "text.h"

namespace NanoExecMcp {
    Buffer toWide(const Buffer& text) {
        Buffer out{};
        int    count = MultiByteToWideChar(CP_UTF8, 0, text.data, static_cast<int>(text.size), nullptr, 0);
        out.resize(static_cast<DWORD>(count) * 2);
        MultiByteToWideChar(CP_UTF8, 0, text.data, static_cast<int>(text.size), out.wide(), count);
        return out;
    }

    void appendWideAsUtf8(Buffer& out, const wchar_t* text, int length) {
        int count = WideCharToMultiByte(CP_UTF8, 0, text, length, nullptr, 0, nullptr, nullptr);
        out.reserve(out.size + count + 2);
        WideCharToMultiByte(CP_UTF8, 0, text, length, out.data + out.size, count, nullptr, nullptr);
        out.resize(out.size + count);
    }

    void appendBase64(Buffer& out, const unsigned char* bytes, DWORD length) {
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

    void normalizeOutput(Buffer& text) {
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

} // namespace NanoExecMcp
