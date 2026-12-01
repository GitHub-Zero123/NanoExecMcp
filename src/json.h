#pragma once
// 极简 JSON：只做"按需定位 + 原样拷贝"，输入以 0 结尾作为哨兵，宽松但永不越界。
#include "buffer.h"

namespace NanoExecMcp {
    // 跳过空白字符。
    const char* skipSpace(const char* p);

    // 跳过一个完整的 JSON 值，返回其后的位置；结构残缺返回 nullptr。宽松但永不越界。
    const char* skipValue(const char* p);

    // token 是否以给定字面量开头（字面量带引号，如 "\"exec\""，引号保证了整词匹配）。
    bool rawEquals(const char* p, const char* literal);

    // 在对象的顶层成员中查找 key，返回值的起始位置；找不到返回 nullptr。
    const char* findKey(const char* p, const char* key);

    // 合法 id：字符串，或只含数字与负号的整数；残缺值或其他形态会让回包变成非法 JSON，必须拒绝。
    bool isValidId(const char* id);

    // 解码 JSON 字符串（处理全部转义与代理对）为 UTF-8；p 必须指向开引号。
    bool parseString(const char* p, Buffer& out);

    // 解析非负整数参数；缺失或非数字返回 0。
    DWORD parseNumber(const char* value);

    // 追加带引号、已转义的 JSON 字符串；CRLF 折叠为 LF，进度条的单独回车只保留最后一次重写。
    void appendJsonString(Buffer& out, const char* text, DWORD length);

    // 追加十进制整数。
    void appendInt(Buffer& out, long long value);
} // namespace NanoExecMcp
