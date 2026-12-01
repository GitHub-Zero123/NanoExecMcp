#pragma once
// 交互会话：后台读线程 + 无锁环形缓冲，按需取增量输出、写入 stdin、回收进程树。
#include "process.h"

namespace NanoExecMcp {
    // 会话 = 一棵 stdin 保持打开的进程树。读线程把输出写进单生产者环形缓冲（不加锁、不分配内存，与请求级私有堆
    // 互不干扰）；每次 host_session 调用取走自上次以来的新输出。输出管道的所有写端都关闭（会话内进程全部退出，
    // 包括 GUI 程序）即会话结束。
    struct Session {
        DWORD            id; // 0 表示槽位空闲
        Child            child;
        HANDLE           reader;
        char*            ring;     // SESSION_BYTES 环形缓冲，按槽位首次使用时分配并一直复用
        volatile __int64 written;  // 读线程已写入的总字节数（唯一写者）
        __int64          consumed; // 已交给 AI 的字节数（唯一读者：主线程）
    };

    // 会话表在启动时从进程堆分配：/ALIGN:16 让节对齐等于文件对齐，镜像按"文件即内存"映射，
    // 零初始化的静态数组也必须原样写进文件，放在 .bss 会白占数百字节体积。
    inline Session* sessions;
    inline DWORD    lastSessionId;

    // 在空闲槽位上开启会话：分配（或复用）环形缓冲并启动读线程。读线程创建失败返回 false，槽位保持空闲。
    bool openSession(Session& slot, const Child& child, DWORD id);

    // 等输出"安定"：会话结束、已有新输出且 SETTLE_MS 内不再增长、或到达上限，三者先到为准。
    // 交互程序打印完提示符后立即返回，而不是傻等满 wait。返回 false 表示到达上限时输出仍在流动。
    bool waitSettled(Session& session, DWORD waitMs);

    // 释放槽位：回收整棵进程树、关闭句柄、删除会话的临时批处理。
    // 读线程须先结束才能复用环形缓冲；若进程迟迟不退出，放弃这块缓冲（新会话另行分配），避免旧线程写坏新会话。
    void releaseSession(Session& session);

    // 取走会话的新输出并追加状态行；已结束的会话在此释放槽位。返回本次结果是否应标记为错误。
    // holdPartial：输出仍在流动时，把末尾不完整的 UTF-8 字符留到下次；输出已安定时全部交出
    // （否则 GBK 等非 UTF-8 输出的最后一个字可能被一直扣住）。
    bool reportSession(Session& session, Buffer& text, bool killed, bool holdPartial);
} // namespace NanoExecMcp
