# NanoExecMcp

极限体积挑战：零 CRT、纯 Win32、只依赖 `kernel32.dll` 的 stdio MCP 服务器，提供 `host_exec`（cmd / powershell，支持工作区路径与交互会话）与 `host_session` 两个工具。
最初目标：`/NODEFAULTLIB` + 纯 kernel32 + 手写极简 JSON，二进制 4–8 KB；功能扩展后以"每次改动不无谓膨胀"为准，改动前后对比 Release 体积。

## 代码结构（`src/`）

| 文件 | 职责 |
|---|---|
| `platform.h` | Windows 头文件；TEB/PEB/KUSER_SHARED_DATA 固定偏移与读取函数 |
| `config.h` | 全部可调常量：超时、头尾截断、日志槽位、会话上限 |
| `crt.cpp` | 零 CRT 补丁：`memset` / `memcpy` |
| `buffer.h/.cpp` | `Buffer` 字节缓冲区；请求级私有堆 `currentHeap` 与进程堆 `processHeap` |
| `json.h/.cpp` | 按需定位式 JSON 扫描、字符串解码与序列化 |
| `text.h/.cpp` | UTF-8 ↔ UTF-16、Base64、子进程输出编码识别与规范化 |
| `process.h/.cpp` | 启动子进程（管道 + Job）、一次性执行（头尾截断、完整日志落盘）、批处理路径 |
| `session.h/.cpp` | 交互会话：读线程、环形缓冲、增量输出、释放 |
| `tools.h/.cpp` | `host_exec` / `host_session` 实现与工具描述（提示词） |
| `main.cpp` | JSON-RPC 分发、`initialize` 的 instructions、工作区、入口 `entry` |

- 模块内部函数用 `static`，跨模块的才在头文件声明；全局变量用 C++17 `inline` 变量定义在头文件（必须零初始化，不能有动态初始化）。
- 拆分为多个编译单元后**不开 LTCG**：Release 用 `/Ob0`，实测 `/GL + /LTCG` 反而大约 100 字节（且 `crt.cpp` 不能参与 `/GL`）。拆分本身不增加体积。

## 构建与测试

CMake 预设 + C++20，Ninja 生成器（预设结构沿用 `D:\Zero123\CPP\CMAKE\MCDevTool`）。需在 VS 开发者环境（vcvars64）中执行：

```powershell
cmake --preset x64-msvc-release; cmake --build --preset x64-msvc-release
python -I tests/smoke_test.py            # 默认测 build/x64-msvc-release/NanoExecMcp.exe，可传 exe 路径
```

- `x64-msvc-release` 是体积基准；`x64-msvc-debug` 带 PDB 便于调试，同样零 CRT。
- `x64-clang-*` 预设保留与参考项目一致，本机未安装 clang-cl，未验证。
- 每次改动后必须跑冒烟测试（78 项），并记录 Release 体积变化。

## 运行方式

```json
{ "command": "NanoExecMcp.exe", "args": ["D:\\path\\to\\workspace"] }
```

`args[0]` 为工作区（可选，无效则退出码 2）；`host_exec` 参数：`command`（必填）、`shell`（`cmd`|`powershell`）、`cwd`（相对工作区）、`timeout`（毫秒，默认 60000）。

## AI 使用面设计（改动前先读）

- 工具名 `host_exec` 刻意避开 exec/run/shell 等常见名；工具描述与 `initialize.instructions` 就是提示词，改动要评估对模型行为的影响。提示词用英文（省体积、模型理解稳定）。
- 上下文管理分工：tool 负责“AI 做不到或事后无法挽回”的部分（头 8 KB + 尾 16 KB、截断时完整输出落盘到 `%TEMP%`，全局 16 个 LRU 槽位、文件名不含进程号，磁盘占用有固定上限）；检索与审查通过提示词引导 AI 用 findstr / Select-String，不在 tool 里重造 grep 或分页参数。
- `TAIL_BYTES` 必须是 2 的幂（环形缓冲用掩码取模，已加 static_assert）。
- cmd 同一行内 `chcp` 对其后的内建命令无效（按行缓存代码页），所以 cmd 命令经环境变量 `NANO_EXEC_COMMAND` + 外层 `/v:on` 延迟展开交给内层 cmd 执行，保证 UTF-8 且只解析一次。
- 交互会话（`host_exec session=true` + `host_session`）：读线程写单生产者环形缓冲，主线程按 `written`/`consumed` 取增量；读线程**不得分配内存**（请求级私有堆会在请求结束时销毁）。会话结束 = 输出管道所有写端关闭（含 GUI/后台子孙进程），服务器退出时由 KILL_ON_JOB_CLOSE 回收。
- 本机 Antigravity 可能正以 MCP 方式运行 `build/x64-msvc-release/NanoExecMcp.exe`，此时链接会因文件被锁失败（LNK1104）：不要结束该进程，改为链接到临时目录测试。

## 零 CRT 硬约束（违反会链接失败或体积暴涨）

- 不能用：STL、`new`/`delete`、异常、RTTI、浮点、带构造/析构的全局对象、函数内动态初始化的 static、大于 4 KB 的栈帧（会引入 `__chkstk`）。
- `memset`/`memcpy` 由 `crt.cpp` 自行提供（`__stosb`/`__movsb`）。
- 内存：`Buffer` 无析构；每条消息在一次性 `HeapCreate` 堆上处理，结束后 `HeapDestroy` 整体释放。常驻数据（输入缓冲、会话表、会话环形缓冲）放进程默认堆。
- 不要用大的静态数组：`/ALIGN:16 /FILEALIGN:16` 下 `.bss` 零字节会原样写进文件（会话表因此改为启动时堆分配，省约 600 字节）。
- 少量 kernel32 函数改为直接读取 TEB/PEB/KUSER_SHARED_DATA 固定偏移以省导入（见 `TEB_*`/`PEB_*`/`PARAM_*` 常量）。仅适用于 x64。
- 新增导入函数前先估算体积：每个导入约 40 字节。

## 代码风格（总结自 MCDevTool）

格式化：`.clang-format`（复制自 MCDevTool：LLVM 基础、4 空格缩进、120 列、命名空间内缩进、连续赋值/声明对齐、指针靠左）。

命名：
- 命名空间、类型（struct/class/enum）：`PascalCase`，如 `NanoExecMcp`、`Buffer`、`ExecResult`。
- 函数、方法、局部变量、成员变量、参数：`camelCase`，如 `findKey`、`timeoutMs`、`currentHeap`。
- 常量（`constexpr` 等）：`UPPER_SNAKE_CASE`，如 `MAX_OUTPUT_BYTES`、`READ_CHUNK`。
- 文件内部函数用 `static`；命名空间收尾写 `} // namespace Xxx`。
- 注释用中文，说明"为什么"而非复述代码。

错误处理：
- 尽可能少用 / 不用 `try`：靠返回值、`std::error_code` 重载、早返回处理错误（本项目零 CRT，异常已整体禁用 `/EHs-c-`）。

编码与路径：
- 统一 `/utf-8` 编译参数，源码与普通字符串字面量即 UTF-8；**不使用 `u8""` 字面量**（C++20 下其类型为 `char8_t`）。
- 文件路径一律按 UTF-8 / UTF-16 处理，避免 ANSI 代码页：常规项目中用 `std::filesystem::path` 的 `u8string()` / `generic_u8string()` 构造与转换（参考 MCDevTool `Utils::pathToUtf8`）；本项目无 STL，对应做法是协议侧 UTF-8、调用系统只用 `W` 版 API（`toWide` / `appendWideAsUtf8`），禁止 `A` 版 API。
- Windows 头文件前定义 `WIN32_LEAN_AND_MEAN` 与 `NOMINMAX`。
