<p align="center">
  <img src="assets/logo.svg" alt="NanoExecMcp" width="630">
</p>

# NanoExecMcp

一个 11 KB 左右的 MCP 服务器，只提供一个工具 `host_exec`，让 Agent 在 Windows 宿主机上执行 cmd 或 PowerShell 命令。

它不链接 C 运行时，只导入 `kernel32.dll`，源码只有一个 cpp 文件。exe 拷过去、配好路径就能用，不需要装 Node 或 Python。

## 为什么写它

有些 Agent（比如 Antigravity）把命令放在沙盒里执行。遇到装依赖、联网、访问工作区以外的目录这类操作就会失败，而且没有办法申请沙盒外的权限，只能卡住。装上这个 MCP 之后，Agent 可以把这些命令转到宿主机上执行。

另外，这也是一个体积挑战：想看看一个能实际使用的 MCP 服务器最小能做到多小。

## 先说风险

`host_exec` 以你的账户权限直接执行命令，中间没有任何确认。装上它，就等于你信任这台机器上的环境，也信任接入的 Agent 不会乱来。Agent 读到的网页、文档里可能夹带恶意指令，所以不要在放着重要凭据或生产数据的机器上长期开着它。

## 配置

只有一个启动参数：工作区路径，可以不填。命令默认在这个目录下执行，`cwd` 传相对路径时也以它为基准。路径不存在时进程会直接退出（退出码 2），这样配错了马上就能发现。

大多数客户端（Antigravity、Cursor、Claude Desktop 等）用的是 `mcpServers` 格式：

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

VS Code 写在 `.vscode/mcp.json` 里，可以用 `${workspaceFolder}`：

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

Claude Code：

```powershell
claude mcp add nano-exec -- D:\Tools\NanoExecMcp.exe D:\Projects\my-app
```

## host_exec

| 参数 | 说明 |
|---|---|
| `command` | 必填，要执行的命令，最长 32767 字节 |
| `shell` | `cmd`（默认）或 `powershell` |
| `cwd` | 工作目录，相对路径以工作区为基准 |
| `timeout` | 超时时间，单位毫秒，默认 60000 |

返回的是 stdout 和 stderr 合在一起的文本，最后一行是 `[exit code: N]`，超时则是 `[timed out, process tree killed]`。退出码不为 0 或者超时，`isError` 都是 `true`。

使用前最好知道这几点：

- 多行的 cmd 命令会写成临时 `.cmd` 文件执行，所以按批处理语法来，`for` 里的变量要写成 `%%i`。单行命令仍然走 `cmd /c`。
- PowerShell 命令以 Base64 编码传进去，不用操心引号转义。
- 子进程的标准输入是 `NUL`，等待输入的命令只会读到 EOF，需要确认的命令记得加 `-y` 之类的参数。
- 命令结束时，它启动的后台进程会一起被结束，所以没法用来常驻运行开发服务器。
- `cmd.exe` 和 `powershell.exe` 都用 System32 下的绝对路径启动，工作区里放一个同名的 exe 也不会被执行到。

## 输出太长怎么办

输出只保留开头 8 KB 和结尾 16 KB。中间省略的部分连同完整输出会写进 `%TEMP%` 下的日志文件，路径就在省略提示里：

```text
[... 1204311 bytes omitted. Full log: C:\Users\me\AppData\Local\Temp\NanoExecMcp-c.log (search it with findstr /n or Select-String) ...]
```

截断只能由工具来做：Agent 事先不知道输出会有多大，截掉的内容也找不回来。各家 Agent 对过长结果的处理也不统一，很多只保留开头，可编译错误往往出现在末尾。至于在日志里搜索，`findstr` 和 `Select-String` 已经够用，所以工具里没有再加 grep 或分页参数，只在工具描述里提示 Agent 这样做。

日志一共只有 16 个文件（`NanoExecMcp-a.log` 到 `NanoExecMcp-p.log`），所有会话共用，每次覆盖最久没写过的那个，单个最大 16 MiB。所以磁盘占用最多 256 MiB，开多少次会话都不会变多。输出没超长时不写文件。

## 中文乱码

cmd 会先执行 `chcp 65001`，PowerShell 会把输出编码设成 UTF-8，这样大部分程序都会输出 UTF-8。个别程序不认这个设置，照样输出 GBK，这时输出不是合法的 UTF-8，就整体按系统代码页重新解码。输出里的 CRLF 会统一换成 LF。

## 体积和内存

Release 版是 11264 字节。空闲时，任务管理器里显示的内存在 92 KB 左右。作为对照，一个只调用 `ReadFile`、其他什么都不做的零 CRT 程序是 264 KB。能比这个空程序还低，是因为每次等待输入前都会裁剪工作集，把暂时用不到的内存还给系统。

体积主要是这样压下来的：

- 不链接 CRT，`memset` 和 `memcpy` 自己实现；
- 不完整解析 JSON，用到哪个字段就按 key 去原文里找；
- 链接时把节对齐改成 16 字节，换成 64 字节的 DOS 头，并合并只读节；
- `GetStdHandle`、`GetCommandLineW`、`GetLastError` 这类函数不导入，直接读 TEB/PEB 里对应的字段，每少一个导入大约省 40 字节；
- 每个请求用一个临时堆，处理完整个销毁，代码里不需要写释放逻辑。

## 构建与测试

需要 MSVC（VS 2022 或更新）、CMake 3.24+ 和 Ninja。在 x64 开发者命令行里执行：

```powershell
cmake --preset x64-msvc-release
cmake --build --preset x64-msvc-release
```

测试脚本以 stdio 方式驱动 exe，共 52 项检查：

```powershell
python -I tests/smoke_test.py
```

## 限制

- 只支持 x64，因为代码里写死了 TEB/PEB 字段的偏移。
- PowerShell 只支持 Windows PowerShell 5.1，不支持 pwsh。
- 少数直接输出 UTF-16 的老工具（比如 `wmic`），输出里会夹带 NUL 字符。
- 执行多行 cmd 命令时如果服务器被强行结束，`%TEMP%` 里可能残留一个几百字节的 `.cmd` 文件。
