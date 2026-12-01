<p align="center">
  <img src="assets/logo.svg" alt="NanoExecMcp" width="630">
</p>

<p align="center">
  在 Windows 宿主机上执行命令的 MCP 服务器 · 11 KB · 仅依赖 <code>kernel32.dll</code>
</p>

---

## 概述

NanoExecMcp 是一个 stdio 传输的 MCP 服务器，在用户当前可见的交互式桌面会话中执行 cmd 或 PowerShell 命令。它提供两个工具：

| 工具 | 用途 |
|---|---|
| `host_exec` | 执行命令并返回输出；`session=true` 时以交互会话方式启动 |
| `host_session` | 向会话写入输入、读取新输出、结束会话 |

适用于 Agent 内置终端受限的场景：运行在沙盒中、需要逐条审批，或运行在用户看不到的独立桌面上。

以 Antigravity 为例，实测结果如下：

| 检查项 | 内置 `run_command` | `host_exec` |
|---|---|---|
| Window Station | `WinSta0` | `WinSta0` |
| Desktop | `exebox-…`（独立的隐藏桌面） | `Default`（用户桌面） |
| 令牌完整性级别 | Medium（不在 AppContainer 中） | Medium |

两者权限相同，区别在于桌面：内置终端启动的 GUI 窗口用户看不到，`host_exec` 启动的窗口直接出现在用户桌面上。

| 规格 | |
|---|---|
| 平台 | Windows x64 |
| 体积 | 16 256 字节 |
| 依赖 | 仅 `kernel32.dll`，无需 C 运行时、Node 或 Python |
| 协议 | MCP（stdio，JSON-RPC 2.0）；协议版本回显客户端，缺省 `2025-06-18` |
| 空闲内存 | 约 92 KB（私有工作集） |

## 安全须知

- 命令以当前用户权限执行，没有逐条确认。
- 启用本服务器即表示信任宿主环境、接入的 Agent，以及它可能执行的命令。
- Agent 处理的网页、文档等内容可能包含提示词注入。不建议在存有敏感凭据或生产数据的环境中长期启用。

## 快速开始

1. 构建或获取 `NanoExecMcp.exe`（见[构建](#构建)），放到任意目录。
2. 在客户端中注册服务器，参数填工作区路径。

**mcpServers 格式**（Antigravity、Cursor、Claude Desktop 等）

```json
{
  "mcpServers": {
    "nano-exec": {
      "command": "D:\\Tools\\NanoExecMcp.exe",
      "args": ["D:\\Projects\\my-app"]
    }
  }
}
```

**VS Code**（`.vscode/mcp.json`）

```json
{
  "servers": {
    "nano-exec": {
      "type": "stdio",
      "command": "D:\\Tools\\NanoExecMcp.exe",
      "args": ["${workspaceFolder}"]
    }
  }
}
```

**Claude Code**

```powershell
claude mcp add nano-exec -- D:\Tools\NanoExecMcp.exe D:\Projects\my-app
```

## 启动参数

```text
NanoExecMcp.exe [workspace]
```

| 参数 | 说明 |
|---|---|
| `workspace` | 可选。命令的默认工作目录，也是相对 `cwd` 的基准。路径无效时进程以退出码 2 退出。 |

## 工具参考：`host_exec`

### 输入

| 参数 | 类型 | 必填 | 默认值 | 说明 |
|---|---|---|---|---|
| `command` | string | 是 | — | 要执行的命令，最长 32 767 字节 |
| `shell` | `"cmd"` \| `"powershell"` | 否 | `cmd` | 解释器 |
| `cwd` | string | 否 | 工作区 | 工作目录，可为相对路径 |
| `timeout` | integer | 否 | `60000` / `10000` | 毫秒。一次性执行时为超时，超时后结束整个进程树；会话模式下为等待输出安定的上限 |
| `session` | boolean | 否 | `false` | 以交互会话方式启动，见 [`host_session`](#工具参考host_session) |

### 输出

stdout 与 stderr 合并为一段文本，末尾附状态行：

| 状态行 | `isError` |
|---|---|
| `[exit code: 0]` | `false` |
| `[exit code: N]`（N ≠ 0） | `true` |
| `[timed out, process tree killed]` | `true` |
| `Failed to start process, Win32 error N` | `true` |
| `[session N running]` 等会话状态 | 见 `host_session` |

### 执行行为

| 项目 | 行为 |
|---|---|
| 单行 cmd | 先 `chcp 65001`，再由内层 `cmd /d /s /c` 执行，命令原样传入，无需转义，语义与直接 `cmd /c` 一致 |
| 多行 cmd | 写入临时 `.cmd` 按批处理语义执行（`for` 变量写作 `%%i`），执行后删除 |
| PowerShell | Windows PowerShell 5.1，`-NoProfile -NonInteractive -ExecutionPolicy Bypass`（会话模式不加 `-NonInteractive`），命令以 Base64 传入 |
| 标准输入 | 一次性执行时重定向到 `NUL`，需要确认的命令应带 `-y` 等参数；会话模式为可写入的管道 |
| 子进程 | 一次性执行：命令结束或超时后，其启动的所有子孙进程（包括 GUI 窗口）一并结束。会话模式：保持运行，直到全部退出、被 `kill` 或服务器退出 |
| 解释器路径 | 固定为 `%SystemRoot%\System32` 下的绝对路径，不受工作区同名文件影响 |

### 输出截断

为避免长输出占满模型上下文，返回内容只保留首尾，完整输出写入日志供后续检索。

| 项目 | 值 |
|---|---|
| 返回内容 | 开头 8 KiB + 结尾 16 KiB，中间插入省略标注 |
| 完整日志 | 仅在发生截断时写入 `%TEMP%\NanoExecMcp-{a..p}.log`，路径附在省略标注中 |
| 日志轮换 | 全局 16 个槽位，覆盖最久未写入的槽位，跨会话不累积 |
| 单个日志上限 | 16 MiB（总占用不超过 256 MiB） |

省略标注示例：

```text
[... 1204311 bytes omitted. Full log: C:\Users\me\AppData\Local\Temp\NanoExecMcp-c.log (search it with findstr /n or Select-String) ...]
```

工具描述会引导 Agent 用 `findstr`、`Select-String` 检索日志，而不是重新执行命令。

### 编码

| 环节 | 处理 |
|---|---|
| 协议 | UTF-8，完整支持 `\uXXXX` 转义与代理对 |
| 系统调用 | 统一使用 Unicode（`W`）API |
| cmd 输出 | 切换到代码页 65001 后在内层 cmd 中执行（同一行内的 `chcp` 对其后的内建命令无效） |
| PowerShell | `[Console]::OutputEncoding` 与 `$OutputEncoding` 均设为 UTF-8（无 BOM），管道传给原生程序的中文不丢失 |
| 非 UTF-8 输出 | 逐行判定，不是合法 UTF-8 的行按系统 ANSI 代码页（如 GBK）解码，混合输出互不影响 |
| UTF-16 输出 | 按 NUL 字节分布识别（如 `cmd /u`、`wmic`），按 UTF-16LE 解码 |
| 换行 | CRLF 统一为 LF；进度条用 `\r` 反复覆盖的行只保留最后一次 |

## 工具参考：`host_session`

用于交互式程序（版本选择菜单、`set /p`、`input()`、`Read-Host`）、常驻服务和 GUI 程序。先用 `host_exec` 加 `session=true` 启动，再用 `host_session` 交互。

### 输入

| 参数 | 类型 | 必填 | 默认值 | 说明 |
|---|---|---|---|---|
| `id` | integer | 是 | — | 会话 ID，由 `host_exec` 返回 |
| `input` | string | 否 | — | 写入 stdin 的内容，以换行结尾表示回车；`\n` 自动转换为 `\r\n` |
| `wait` | integer | 否 | `10000` | 等待输出安定的上限（毫秒） |
| `kill` | boolean | 否 | `false` | 结束会话的整个进程树 |

### 输出

返回自上次调用以来的新输出，末尾附会话状态：

| 状态行 | 含义 | `isError` |
|---|---|---|
| `[session N running]` | 仍在运行，可继续交互 | `false` |
| `[session N ended, exit code: X]` | 所有进程已退出，会话释放 | X ≠ 0 时为 `true` |
| `[session N killed]` | 已被 `kill` 结束，会话释放 | `false` |

### 会话行为

| 项目 | 行为 |
|---|---|
| 返回时机 | 会话结束、新输出停止增长 300 ms，或到达 `wait` 上限，三者先到为准。程序打印提示符后会立即返回 |
| 输出缓冲 | 每个会话保留最近约 28 KiB 未读输出；超出部分丢弃并标注字节数 |
| 生命周期 | 会话中所有进程（包括主进程退出后仍在运行的 GUI 程序、后台服务）全部退出时结束；服务器退出时全部回收 |
| 并发上限 | 同时最多 8 个会话；已满时自动回收已结束但未读取的会话 |
| 输入写入 | 非阻塞：程序不读 stdin 时只写入管道能容纳的部分（64 KiB），并在结果中标注实际写入字节数 |

交互示例：

```text
→ host_exec   {"command": "mcdk.exe", "session": true}
← ... Select game version [1-2] (default 1):
  [session 1 running]
→ host_session {"id": 1, "input": "1\n"}
← ... [session 1 running]
```

## 构建

依赖：MSVC（Visual Studio 2022 及以上）、CMake 3.24+、Ninja。在 x64 开发者命令行中执行：

```powershell
cmake --preset x64-msvc-release
cmake --build --preset x64-msvc-release
```

产物位于 `build/x64-msvc-release/NanoExecMcp.exe`。另提供 `x64-msvc-debug` 预设（含 PDB）。

## 测试

```powershell
python -I tests/smoke_test.py [exe 路径]
```

端到端测试共 78 项，覆盖协议握手、编码（混合编码、UTF-16、管道）、交互会话（提示符应答、常驻进程、kill、上限与回收）、工作目录、超时与进程树、输出截断与日志轮换、畸形输入和消息分帧。

## 实现要点

- 不链接 CRT（`/NODEFAULTLIB`），自定义入口，自行实现 `memset` / `memcpy`。
- JSON 按需定位字段，不构建 DOM。
- 标准句柄、命令行、错误码等从 TEB / PEB 读取，以减少导入项。
- 链接参数：16 字节节对齐、最小 DOS 头、合并只读节、移除 Rich 头与调试目录。
- 每个请求使用独立私有堆，处理完毕整体释放；等待输入前裁剪工作集。

## 已知限制

- 仅支持 x64。
- 不支持 PowerShell 7（`pwsh`）。
- 会话随服务器退出而结束，其中的进程（包括 GUI 程序）会被一并回收。
- 直接读取控制台而非 stdin 的提示（如密码输入）无法通过 `host_session` 应答。
- 执行多行 cmd 时若服务器被强制终止，`%TEMP%` 中可能残留临时 `.cmd` 文件。
