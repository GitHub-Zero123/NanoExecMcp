// 极简 JSON：只做"按需定位 + 原样拷贝"，输入以 0 结尾作为哨兵，宽松但永不越界。
#include "json.h"

namespace NanoExecMcp {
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

    const char* skipSpace(const char* p) {
        while (*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n') ++p;
        return p;
    }

    const char* skipValue(const char* p) {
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

    bool rawEquals(const char* p, const char* literal) {
        if (!p) return false;
        while (*literal) {
            if (*p++ != *literal++) return false;
        }
        return true;
    }

    const char* findKey(const char* p, const char* key) {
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

    bool isValidId(const char* id) {
        const char* end = skipValue(id);
        if (!end || end == id) return false;
        if (*id == '"') return true;
        for (; id < end; ++id) {
            if ((*id < '0' || *id > '9') && *id != '-') return false;
        }
        return true;
    }

    bool parseString(const char* p, Buffer& out) {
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

    DWORD parseNumber(const char* value) {
        DWORD number = 0;
        while (value && *value >= '0' && *value <= '9' && number < 100000000) number = number * 10 + (*value++ - '0');
        return number;
    }

    void appendJsonString(Buffer& out, const char* text, DWORD length) {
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

    void appendInt(Buffer& out, long long value) {
        char             digits[20];
        int              count = 0;
        unsigned __int64 rest =
            value < 0 ? 0ull - static_cast<unsigned __int64>(value) : static_cast<unsigned __int64>(value);
        do digits[count++] = static_cast<char>('0' + rest % 10);
        while (rest /= 10);
        if (value < 0) out.push('-');
        while (count) out.push(digits[--count]);
    }

} // namespace NanoExecMcp
