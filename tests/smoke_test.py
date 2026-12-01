"""NanoExecMcp 端到端冒烟测试：以 stdio 方式驱动 exe，逐条校验 MCP 协议与 exec 行为。

用法: python -I tests/smoke_test.py [exe 路径]（默认 build/x64-msvc-release/NanoExecMcp.exe）
"""

import glob
import json
import re
import os
import subprocess
import sys
import tempfile
import threading
import time
import queue

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
EXE = sys.argv[1] if len(sys.argv) > 1 else os.path.join(ROOT, "build", "x64-msvc-release", "NanoExecMcp.exe")


class Client:
    def __init__(self, workspace):
        self.proc = subprocess.Popen([EXE, workspace], stdin=subprocess.PIPE, stdout=subprocess.PIPE)
        self.lines = queue.Queue()
        threading.Thread(target=self._pump, daemon=True).start()
        self.nextId = 0

    def _pump(self):
        for line in self.proc.stdout:
            self.lines.put(line)
        self.lines.put(None)

    def send(self, raw: bytes):
        self.proc.stdin.write(raw)
        self.proc.stdin.flush()

    def recv(self, timeout=30):
        line = self.lines.get(timeout=timeout)
        assert line is not None, "server closed stdout"
        assert line.endswith(b"\n"), line
        return json.loads(line.decode("utf-8"))

    def request(self, method, params=None, timeout=30):
        self.nextId += 1
        msg = {"jsonrpc": "2.0", "id": self.nextId, "method": method}
        if params is not None:
            msg["params"] = params
        self.send(json.dumps(msg, ensure_ascii=False).encode("utf-8") + b"\n")
        reply = self.recv(timeout)
        assert reply["id"] == self.nextId, reply
        return reply

    def exec(self, waitSeconds=30, **arguments):
        reply = self.request("tools/call", {"name": "host_exec", "arguments": arguments}, waitSeconds)
        result = reply["result"]
        return result["content"][0]["text"], result["isError"]

    def session(self, waitSeconds=30, **arguments):
        reply = self.request("tools/call", {"name": "host_session", "arguments": arguments}, waitSeconds)
        result = reply["result"]
        return result["content"][0]["text"], result["isError"]

    def expectSilence(self, seconds=0.5):
        try:
            line = self.lines.get(timeout=seconds)
        except queue.Empty:
            return
        raise AssertionError(f"unexpected output: {line!r}")


def sessionIdOf(text):
    match = re.search(r"\[session (\d+) running\]", text)
    return int(match.group(1)) if match else None


PASSED = []


def check(name, condition, detail=""):
    if not condition:
        print(f"FAIL {name}: {detail!r}")
        sys.exit(1)
    PASSED.append(name)
    print(f"ok   {name}")


def main():
    workspace = tempfile.mkdtemp(prefix="nano_ws_")
    os.makedirs(os.path.join(workspace, "子目录 space"))
    client = Client(workspace)

    reply = client.request("initialize", {"protocolVersion": "2025-11-25", "capabilities": {}, "clientInfo": {"name": "t", "version": "0"}})
    check("initialize echoes protocol", reply["result"]["protocolVersion"] == "2025-11-25", reply)
    check("initialize tools capability", "tools" in reply["result"]["capabilities"], reply)
    check("initialize instructions", "host_exec" in reply["result"].get("instructions", ""), reply)
    reply = client.request("initialize", {})
    check("initialize default protocol", reply["result"]["protocolVersion"] == "2025-06-18", reply)

    client.send(b'{"jsonrpc":"2.0","method":"notifications/initialized"}\n')
    client.expectSilence()
    check("notification gets no reply", True)

    check("ping", client.request("ping")["result"] == {})

    tools = client.request("tools/list")["result"]["tools"]
    check("tools/list host_exec + host_session", [t["name"] for t in tools] == ["host_exec", "host_session"], tools)

    text, isError = client.exec(command="echo 你好世界 & echo %CD%")
    check("cmd utf-8 output", "你好世界" in text and not isError, text)
    check("default cwd is workspace", os.path.normcase(workspace) in os.path.normcase(text), text)

    text, isError = client.exec(command="Write-Output '中文输出'; (Get-Location).Path", shell="powershell")
    check("powershell utf-8 output", "中文输出" in text and not isError, text)

    text, _ = client.exec(command="cd", cwd="子目录 space")
    check("relative cwd (unicode + space)", text.splitlines()[0].endswith("子目录 space"), text)

    text, _ = client.exec(command="(Get-Location).Path", shell="powershell", cwd=os.path.join(workspace, "子目录 space"))
    check("absolute cwd powershell", text.splitlines()[0].endswith("子目录 space"), text)

    text, isError = client.exec(command="exit /b 3")
    check("exit code + isError", "[exit code: 3]" in text and isError, text)

    text, isError = client.exec(command='echo "quoted & stuff" ^& more')
    check("cmd quoting verbatim", '"quoted & stuff" & more' in text, text)

    text, isError = client.exec(command="Write-Output \"dq 'sq' `$x $(1+1)\"", shell="powershell")
    check("powershell quoting verbatim", "dq 'sq' $x 2" in text, text)

    text, isError = client.exec(command="echo stdout & echo stderr 1>&2")
    check("stderr merged", "stdout" in text and "stderr" in text, text)

    text, isError = client.exec(command="Write-Error 'boom'; exit 5", shell="powershell")
    check("powershell error + exit", "boom" in text and "[exit code: 5]" in text and isError, text)

    start = time.time()
    text, isError = client.exec(command="ping -n 30 127.0.0.1 >nul", timeout=800)
    check("timeout kills", "[timed out" in text and isError and time.time() - start < 5, text)

    start = time.time()
    text, isError = client.exec(command="start /b ping -n 30 127.0.0.1 >nul & echo bg")
    check("background grandchild reaped", "bg" in text and time.time() - start < 5, (text, time.time() - start))

    text, isError = client.exec(command="set /p X= & findstr x & echo after")
    check("child stdin is NUL", "after" in text, text)
    check("protocol stream intact after stdin read", client.request("ping")["result"] == {})

    text, isError = client.exec(command="echo x", cwd="does-not-exist")
    check("bad cwd reports error", "error 267" in text and isError, text)

    # 上下文保护：头尾保留 + 完整日志落盘
    def logPathOf(text):
        match = re.search(r"Full log: (.+?\.log) \(", text)
        return match.group(1) if match else None

    text, _ = client.exec(command="1..30000 | % { \"line $_\" }", shell="powershell")
    logPath = logPathOf(text)
    check("long output trimmed to head+tail", "bytes omitted" in text and len(text.encode()) < 26000, len(text))
    check("head and tail kept", text.startswith("line 1\n") and "line 30000\n" in text, text[:40])
    check("full log saved", logPath and os.path.exists(logPath), logPath)
    with open(logPath, encoding="utf-8") as f:
        lines = f.read().split()
    check("full log complete", lines[::2] == ["line"] * 30000 and lines[-1] == "30000", len(lines))

    text, _ = client.exec(command="'x' * 1500000", shell="powershell")
    check("single huge line trimmed", "bytes omitted" in text and len(text) < 26000, len(text))

    text, _ = client.exec(command="1..2000 | % { \"row $_\" }", shell="powershell")
    check("medium output kept whole", "omitted" not in text and text.split()[1::2][:2000] == [str(i) for i in range(1, 2001)], text[-80:])

    text, _ = client.exec(command="chcp 936>nul & for /l %i in (1,1,6000) do @echo 中文行%i")
    gbkLog = logPathOf(text)
    check("ANSI output trimmed + decoded", "中文行1\n" in text and "中文行6000\n" in text and "bytes omitted" in text, text[:60])
    check("log path intact after ANSI decode", gbkLog and os.path.exists(gbkLog), gbkLog)

    text, _ = client.exec(command="echo small")
    check("small output writes no log", "Full log" not in text, text)

    # 落盘不泄漏：反复截断只会在 16 个固定槽位间 LRU 复用，文件名不含进程号，跨会话也不会累积
    paths = set()
    for _ in range(18):
        text, _ = client.exec(command="for /l %i in (1,1,3000) do @echo 0123456789abcdef")
        paths.add(logPathOf(text))
    slotLogs = glob.glob(os.path.join(tempfile.gettempdir(), "NanoExecMcp-?.log"))
    check("log files bounded to 16 slots", None not in paths and len(paths) == 16 and len(slotLogs) <= 16, (len(paths), len(slotLogs)))

    text, isError = client.exec(command="chcp 936>nul & echo 中文GBK")
    check("non-utf8 output falls back to ANSI", "中文GBK" in text, text)

    # 编码：混合输出逐行判定（UTF-8 的 echo + 强制写 GBK 字节的 python），互不连累
    python = f'"{sys.executable}"'
    text, _ = client.exec(command=f"echo 中文UTF8 & {python} -c \"import sys; sys.stdout.buffer.write('中文GBK'.encode('gbk'))\"")
    check("mixed UTF-8 + GBK lines decoded per line", text.split()[:2] == ["中文UTF8", "中文GBK"], text)
    text, _ = client.exec(command="'中文管道' | findstr .", shell="powershell")
    check("powershell pipes UTF-8 to native", text.startswith("中文管道"), text)
    text, _ = client.exec(command="cmd /u /c echo 中文UTF16")
    check("UTF-16 output detected", text.startswith("中文UTF16") and "\x00" not in text, text)
    text, _ = client.exec(command="1..5 | % { [Console]::Out.Write(\"progress $_%`r\") }; 'done'", shell="powershell")
    check("progress \\r overwrites collapsed", text.startswith("done\n"), text)

    # cmd 经内层 cmd 执行后语义不变：单次解析（% 不二次展开、^ 与 ! 原样）、带引号的程序路径
    text, _ = client.exec(command="set X=1&echo [%X%] bang! ^^caret")
    check("cmd single-parse semantics", text.startswith("[%X%] bang! ^caret"), text)
    text, _ = client.exec(command='"C:\\Windows\\System32\\where.exe" cmd')
    check("cmd quoted program path", "cmd.exe" in text.lower(), text)
    text, _ = client.exec(command="$env:NANO_EXEC_COMMAND", shell="powershell")
    check("command env var not leaked", text.startswith("[exit code: 0]"), text)

    text, isError = client.exec(shell="cmd")
    check("missing command", isError and "command" in text, text)
    text, isError = client.exec(command="")
    check("empty command rejected", isError and "command" in text, text)

    # cmd 的 echo 自身无法输出 BMP 外字符，代理对解码用 PowerShell 验证
    client.send('{"jsonrpc":"2.0","id":"str-id","method":"tools/call","params":{"name":"host_exec","arguments":{"shell":"powershell","command":"Write-Output \'\\u4f60\\ud83d\\ude00\\t\\"q\\"\'"}}}\r\n'.encode())
    reply = client.recv()
    check("string id + unicode escapes", reply["id"] == "str-id" and "你😀\t\"q\"" in reply["result"]["content"][0]["text"], reply)

    reply = client.request("tools/call", {"name": "exec", "arguments": {}})
    check("unknown tool", reply["error"]["code"] == -32602, reply)

    reply = client.request("resources/list")
    check("method not found", reply["error"]["code"] == -32601, reply)

    client.send(b"not json\n")
    reply = client.recv()
    check("parse error", reply["error"]["code"] == -32700 and reply["id"] is None, reply)

    # 两条消息一次写入 + 一条消息分两次写入
    client.send(b'{"jsonrpc":"2.0","id":100,"method":"ping"}\n{"jsonrpc":"2.0","id":101,"method":"ping"}\n{"jsonrpc":"2.0",')
    time.sleep(0.2)
    client.send(b'"id":102,"method":"ping"}\n')
    ids = [client.recv()["id"] for _ in range(3)]
    check("framing (batched + split writes)", ids == [100, 101, 102], ids)

    # 残缺/非法 id 不得崩溃，也不得输出非法 JSON
    for bad in ['{"method":"ping","id":}', '{"method":"ping","id":]}', '{"id":,"method":"ping"}', '{"method":"ping","id":é}', '{"id"::1,"method":"ping"}', '{"id":{},"method":"ping"}']:
        client.send(bad.encode() + b"\n")
        reply = client.recv()
        check(f"malformed id {bad}", reply["id"] is None and reply["error"]["code"] == -32700, reply)

    text, _ = client.exec(command="echo a\r\necho b\n\n   echo c")
    check("cmd multi-line", text.split() == ["a", "b", "c", "[exit", "code:", "0]"], text)
    text, _ = client.exec(command="if 1==0 (\n  echo no\n) else (\n  echo x\n  echo y\n)\nfor %%i in (1 2) do (\n echo i%%i\n)\necho 中文 ^\n tail\nexit /b 4")
    check("cmd multi-line runs as batch", text.split() == ["x", "y", "i1", "i2", "中文", "tail", "[exit", "code:", "4]"], text)
    batchFile = os.path.join(tempfile.gettempdir(), f"NanoExecMcp-{client.proc.pid}.cmd")
    check("temp batch deleted", not os.path.exists(batchFile), batchFile)
    text, _ = client.exec(command="$a = 1\nif ($a) {\n  'ps-multi'\n}", shell="powershell")
    check("powershell multi-line", "ps-multi" in text, text)

    text, isError = client.exec(command="x" * 40000)
    check("oversized command rejected", isError and "too long" in text, text[:80])

    # ---------------- 交互会话 ----------------
    # 与 mcdk 相同的模式：打印菜单后在提示符处等待输入（多行 → 批处理 + set /p）
    text, isError = client.exec(command="echo [1] 3.10.0\necho [2] 3.9.0\nset /p CHOICE=Select game version [1-2]: \necho You chose %CHOICE%", session=True)
    sid = sessionIdOf(text)
    check("session waits at prompt", sid and "Select game version [1-2]:" in text and not isError, text)
    start = time.time()
    text, isError = client.session(id=sid, input="2\n")
    check("session input answered", "You chose 2" in text and f"[session {sid} ended, exit code: 0]" in text and not isError, text)
    check("session returns once output settles", time.time() - start < 5, time.time() - start)
    text, isError = client.session(id=sid)
    check("ended session is released", isError and "Unknown session" in text, text)

    text, _ = client.exec(command=f"{python} -c \"name = input('Your name: '); print('Hello', name)\"", session=True)
    sid = sessionIdOf(text)
    check("python input() prompt visible", sid and "Your name:" in text, text)
    text, _ = client.session(id=sid, input="Alice\n")
    check("python input() answered", "Hello Alice" in text and "ended, exit code: 0" in text, text)

    text, _ = client.exec(command="$n = Read-Host 'Name'; \"Hi $n\"", shell="powershell", session=True)
    sid = sessionIdOf(text)
    text, _ = client.session(id=sid, input="Bob\n") if sid else (text, True)
    check("powershell Read-Host answered", "Hi Bob" in text, text)

    # 主进程退出后，仍持有输出管道的子孙进程（GUI 程序、后台服务）让会话保持存活，直到 kill
    text, _ = client.exec(command="start /b ping -n 60 127.0.0.1 >nul & echo launched", session=True, timeout=2000)
    sid = sessionIdOf(text)
    check("background process keeps session alive", sid and "launched" in text, text)
    start = time.time()
    text, isError = client.session(id=sid, kill=True)
    check("kill ends session", f"[session {sid} killed]" in text and not isError and time.time() - start < 5, text)

    # 会话输出超过环形缓冲：保留最新内容并标注丢弃字节数
    text, _ = client.exec(command="for /l %i in (1,1,5000) do @echo line%i", session=True)
    check("session overflow keeps newest output", "bytes dropped" in text and "line5000\n" in text and "ended, exit code: 0" in text, text[-120:])

    # GBK 提示符（无换行、等待输入）的最后一个字不能被"不完整 UTF-8"逻辑扣住
    text, _ = client.exec(command=f"{python} -c \"import sys; sys.stdout.buffer.write('选择版本：'.encode('gbk')); sys.stdout.flush(); input()\"", session=True)
    sid = sessionIdOf(text)
    check("GBK prompt delivered whole", sid and "选择版本：\n[session" in text, text)
    client.session(id=sid, kill=True)

    # 程序不读 stdin 时大量写入不能卡死服务器（非阻塞写，报告实际写入量）
    text, _ = client.exec(command="ping -n 30 127.0.0.1 >nul", session=True, timeout=200)
    sid = sessionIdOf(text)
    start = time.time()
    text, _ = client.session(id=sid, input="x" * 200000, wait=200)
    check("stdin write never blocks", "input bytes accepted" in text and time.time() - start < 5, text[:120])
    check("server responsive after full stdin", client.request("ping")["result"] == {})
    client.session(id=sid, kill=True)

    # 上限 8 个会话；槽位满时回收已结束但未被读取的会话
    ids = []
    for i in range(8):
        count = 3 if i == 7 else 60
        text, _ = client.exec(command=f"ping -n {count} 127.0.0.1 >nul", session=True, timeout=200)
        ids.append(sessionIdOf(text))
    text, isError = client.exec(command="echo nine", session=True, timeout=200)
    check("session limit enforced", None not in ids and isError and "Too many sessions" in text, (ids, text))
    time.sleep(3)
    text, isError = client.exec(command="echo reaped", session=True)
    check("ended unread session reaped when full", "reaped" in text and "ended, exit code: 0" in text, text)
    for sid in ids[1:7]:
        client.session(id=sid, kill=True)
    check("unknown session id", client.session(id=99999)[1])
    # ids[0] 与一个多行批处理会话故意不结束：服务器退出时应回收进程并删除会话的临时批处理
    text, _ = client.exec(command="echo waiting\nset /p X=", session=True, timeout=1000)
    leftoverBatch = os.path.join(tempfile.gettempdir(), f"NanoExecMcp-{client.proc.pid}-{sessionIdOf(text)}.cmd")
    check("session batch exists while running", os.path.exists(leftoverBatch), (leftoverBatch, text))

    # EOF 前最后一条消息没有换行也要处理
    client.send(b'{"jsonrpc":"2.0","id":999,"method":"ping"}')
    client.proc.stdin.close()
    check("last message without newline", client.recv()["id"] == 999)
    code = client.proc.wait(timeout=10)
    check("clean exit on EOF", code == 0, code)
    check("session batch deleted on exit", not os.path.exists(leftoverBatch), leftoverBatch)
    print(f"\nALL {len(PASSED)} CHECKS PASSED  ({os.path.getsize(EXE)} bytes)")


if __name__ == "__main__":
    main()
