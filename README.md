<p align="center">
  <img src="assets/logo.svg" alt="NanoExecMcp" width="630">
</p>

<p align="center">
  在 Windows 宿主机上执行命令的 MCP 服务器 · 11 KB · 仅依赖 <code>kernel32.dll</code>
</p>

---

## 概述

NanoExecMcp 是一个 stdio 传输的 MCP 服务器，提供单一工具 `host_exec`，在 Windows 宿主机上执行 cmd 或 PowerShell 命令。

它适用于这样的场景：Agent 的内置终端运行在沙盒中，又无法申请沙盒外权限（例如 Antigravity）。启用后，Agent 可以把需要联网、安装依赖或访问工作区外路径的命令交由宿主机执行。

| 规格 | |
|---|---|
| 平台 | Windows x64 |
| 体积 | 11 264 字节 |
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
| `timeout` | integer | 否 | `60000` | 超时（毫秒），超时后结束整个进程树 |

### 输出

stdout 与 stderr 合并为一段文本，末尾附状态行：

| 状态行 | `isError` |
|---|---|
| `[exit code: 0]` | `false` |
| `[exit code: N]`（N ≠ 0） | `true` |
| `[timed out, process tree killed]` | `true` |
| `Failed to start process, Win32 error N` | `true` |

### 执行行为

| 项目 | 行为 |
|---|---|
| 单行 cmd | `cmd /d /s /c "chcp 65001>nul&<command>"`，命令原样传入，无需转义 |
| 多行 cmd | 写入临时 `.cmd` 按批处理语义执行（`for` 变量写作 `%%i`），执行后删除 |
| PowerShell | Windows PowerShell 5.1，`-NoProfile -NonInteractive -ExecutionPolicy Bypass`，命令以 Base64 传入 |
| 标准输入 | 重定向到 `NUL`，需要确认的命令应带 `-y` 等参数 |
| 子进程 | 命令结束或超时后，其启动的所有子孙进程一并结束 |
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
| cmd 输出 | 执行前切换到代码页 65001（UTF-8） |
| PowerShell 输出 | `[Console]::OutputEncoding` 设为 UTF-8（无 BOM） |
| 非 UTF-8 输出 | 按系统 ANSI 代码页（如 GBK）重新解码 |
| 换行 | CRLF 统一为 LF |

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

端到端测试共 52 项，覆盖协议握手、编码、工作目录、超时与进程树、输出截断与日志轮换、畸形输入和消息分帧。

## 实现要点

- 不链接 CRT（`/NODEFAULTLIB`），自定义入口，自行实现 `memset` / `memcpy`。
- JSON 按需定位字段，不构建 DOM。
- 标准句柄、命令行、错误码等从 TEB / PEB 读取，以减少导入项。
- 链接参数：16 字节节对齐、最小 DOS 头、合并只读节、移除 Rich 头与调试目录。
- 每个请求使用独立私有堆，处理完毕整体释放；等待输入前裁剪工作集。

## 已知限制

- 仅支持 x64。
- 不支持 PowerShell 7（`pwsh`）。
- 不能用于启动常驻进程，命令结束后后台进程会被结束。
- 直接输出 UTF-16 的程序（如 `wmic`）输出中会含 NUL 字符。
- 执行多行 cmd 时若服务器被强制终止，`%TEMP%` 中可能残留临时 `.cmd` 文件。
