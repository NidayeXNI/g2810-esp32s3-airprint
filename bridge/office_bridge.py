# -*- coding: utf-8 -*-
"""G2810 本地 Office -> PDF 转换桥（仅监听 127.0.0.1，零第三方依赖）

控制端页面在电脑端打开时，POST 原始 Office 文件到 /convert，
本服务调用 convert.ps1 通过 WPS/Office COM 导出 PDF 并返回二进制。
手机端访问不到 127.0.0.1，页面会自动提示改用 WPS「输出为 PDF」。
"""
import os
import sys
import shutil
import tempfile
import subprocess
import datetime
import urllib.parse
import urllib.request
from http.server import ThreadingHTTPServer, BaseHTTPRequestHandler

PORT = 18765
BASE = os.path.dirname(os.path.abspath(__file__))
PS1 = os.path.join(BASE, "convert.ps1")
LOG_FILE = os.path.join(BASE, "bridge.log")
RUN_KEY = r"Software\Microsoft\Windows\CurrentVersion\Run"
RUN_VALUE = "G2810OfficeBridge"

ALLOW_EXT = {
    ".doc", ".docx", ".wps", ".rtf",
    ".xls", ".xlsx", ".et", ".csv",
    ".ppt", ".pptx", ".dps",
}
KIND_BY_EXT = {
    ".doc": "word", ".docx": "word", ".wps": "word", ".rtf": "word",
    ".xls": "excel", ".xlsx": "excel", ".et": "excel", ".csv": "excel",
    ".ppt": "ppt", ".pptx": "ppt", ".dps": "ppt",
}
PROGIDS = {
    "word": ["kwps.Application", "Word.Application"],
    "excel": ["ket.Application", "Excel.Application"],
    "ppt": ["kwpp.Application", "PowerPoint.Application"],
}


def log(msg):
    now = datetime.datetime.now().strftime("%H:%M:%S")
    line = "[%s] %s" % (now, msg)
    try:
        print(line, flush=True)
    except Exception:
        pass  # pythonw 无控制台时 print 会失败，忽略
    try:
        if os.path.isfile(LOG_FILE) and os.path.getsize(LOG_FILE) > 256 * 1024:
            os.replace(LOG_FILE, LOG_FILE + ".old")
        with open(LOG_FILE, "a", encoding="utf-8") as f:
            f.write(line + "\n")
    except Exception:
        pass


def powershell_exe():
    """用绝对路径调用 Windows PowerShell，避免宿主进程 PATH 异常时静默失败。"""
    cand = os.path.join(
        os.environ.get("SystemRoot", r"C:\Windows"),
        r"System32\WindowsPowerShell\v1.0\powershell.exe",
    )
    return cand if os.path.isfile(cand) else "powershell.exe"


def registered_progids():
    """只读注册表判断组件是否安装，不实例化 COM。"""
    try:
        import winreg
        found = []
        for group in PROGIDS.values():
            for pid in group:
                try:
                    with winreg.OpenKey(winreg.HKEY_CLASSES_ROOT, pid + r"\CLSID"):
                        found.append(pid)
                except OSError:
                    pass
        return found
    except Exception as e:
        return ["check-error:%s" % e]


def convert_office(raw, filename):
    ext = os.path.splitext(filename)[1].lower()
    if ext not in ALLOW_EXT:
        raise ValueError("unsupported extension: %s" % ext)
    if len(raw) > 80 * 1024 * 1024:
        raise ValueError("file too large (>80MB)")

    tmpdir = tempfile.mkdtemp(prefix="g2810_off_")
    src = os.path.join(tmpdir, "input" + ext)
    pdf = os.path.join(tmpdir, "output.pdf")
    status = os.path.join(tmpdir, "status.txt")
    try:
        with open(src, "wb") as f:
            f.write(raw)
        cmd = [
            powershell_exe(), "-NoProfile", "-NonInteractive",
            "-ExecutionPolicy", "Bypass",
            "-File", PS1,
            "-InFile", src,
            "-OutFile", pdf,
            "-Kind", KIND_BY_EXT[ext],
            "-StatusFile", status,
        ]
        # 无控制台宿主（pythonw/计划任务）下 stdout 可能丢失，结果以 StatusFile 为权威
        p = subprocess.run(
            cmd, stdin=subprocess.DEVNULL, stdout=subprocess.PIPE, stderr=subprocess.PIPE,
            timeout=150, creationflags=getattr(subprocess, "CREATE_NO_WINDOW", 0),
        )
        def dec(b):
            try:
                return b.decode("utf-8").strip()
            except UnicodeDecodeError:
                return b.decode("gbk", errors="replace").strip()
        stdout = dec(p.stdout)
        stderr = dec(p.stderr)
        info = ""
        if os.path.isfile(status):
            try:
                with open(status, "rb") as f:
                    info = dec(f.read())
            except OSError:
                info = ""
        if not info:
            info = stdout
        if p.returncode != 0 or not os.path.isfile(pdf):
            log("convert fail detail: rc=%s pdf=%s status=%s tmp=%s stdout=%r stderr=%r" % (
                p.returncode, os.path.isfile(pdf), os.path.isfile(status),
                os.listdir(tmpdir), stdout[:300], stderr[:500]))
            raise RuntimeError("convert failed (rc=%s): %s %s" % (p.returncode, info, stderr))
        with open(pdf, "rb") as f:
            return f.read(), info
    finally:
        shutil.rmtree(tmpdir, ignore_errors=True)


class Handler(BaseHTTPRequestHandler):
    def log_message(self, fmt, *args):
        pass  # 用自定义 log 输出，避免重复噪音

    def cors(self, extra=None):
        self.send_header("Access-Control-Allow-Origin", "*")
        self.send_header("Access-Control-Allow-Methods", "GET, POST, OPTIONS")
        self.send_header("Access-Control-Allow-Headers", "Content-Type, X-Filename")
        # Chrome/Edge 私有网络访问（局域网页面 -> 127.0.0.1）预检要求
        self.send_header("Access-Control-Allow-Private-Network", "true")
        self.send_header("Access-Control-Expose-Headers", "X-Converted-From, X-Converter")
        self.send_header("Cache-Control", "no-store")
        if extra:
            for k, v in extra.items():
                self.send_header(k, v)

    def do_OPTIONS(self):
        self.send_response(204)
        self.cors()
        self.end_headers()

    def do_GET(self):
        path = urllib.parse.urlparse(self.path).path
        if path == "/ping":
            import json
            body = json.dumps({
                "ok": True,
                "service": "g2810-office-bridge",
                "progids": registered_progids(),
            }).encode("utf-8")
            self.send_response(200)
            self.cors({"Content-Type": "application/json; charset=utf-8"})
            self.send_header("Content-Length", str(len(body)))
            self.end_headers()
            self.wfile.write(body)
        elif path == "/diag":
            import json
            probes = {"cwd": os.getcwd(), "ps": powershell_exe(), "python": sys.executable}
            try:
                r = subprocess.run([powershell_exe(), "-NoProfile", "-Command", "Write-Output hi; exit 0"],
                                   stdin=subprocess.DEVNULL, capture_output=True, timeout=20,
                                   creationflags=getattr(subprocess, "CREATE_NO_WINDOW", 0))
                probes["ps_echo"] = {"rc": r.returncode, "out": r.stdout[:100].decode("utf-8", "replace")}
            except Exception as e:
                probes["ps_echo"] = {"exc": repr(e)}
            body = json.dumps(probes, ensure_ascii=False).encode("utf-8")
            self.send_response(200)
            self.cors({"Content-Type": "application/json; charset=utf-8"})
            self.send_header("Content-Length", str(len(body)))
            self.end_headers()
            self.wfile.write(body)
        else:
            self.send_response(404)
            self.cors()
            self.end_headers()

    def do_POST(self):
        path = urllib.parse.urlparse(self.path).path
        if path != "/convert":
            self.send_response(404)
            self.cors()
            self.end_headers()
            return
        try:
            length = int(self.headers.get("Content-Length", "0"))
            raw_name = self.headers.get("X-Filename", "")
            filename = urllib.parse.unquote(raw_name)
            if not filename or length <= 0:
                raise ValueError("missing X-Filename or empty body")
            raw = self.rfile.read(length)
            log("convert request: %s (%d bytes)" % (filename, len(raw)))
            pdf, info = convert_office(raw, filename)
            log("OK: %s -> PDF %d bytes [%s]" % (filename, len(pdf), info))
            self.send_response(200)
            self.cors({
                "Content-Type": "application/pdf",
                "Content-Length": str(len(pdf)),
                "X-Converted-From": urllib.parse.quote(filename),
                "X-Converter": urllib.parse.quote(info),
            })
            self.end_headers()
            self.wfile.write(pdf)
        except subprocess.TimeoutExpired:
            log("TIMEOUT: COM conversion exceeded 150s")
            self._err(504, "转换超时，请关闭 WPS/Office 弹窗后重试")
        except Exception as e:
            log("ERROR: %s" % e)
            self._err(400, str(e))

    def _err(self, code, msg):
        body = msg.encode("utf-8", errors="replace")
        self.send_response(code)
        self.cors({"Content-Type": "text/plain; charset=utf-8"})
        self.send_header("Content-Length", str(len(body)))
        self.end_headers()
        self.wfile.write(body)


def _pythonw():
    """安装自启/后台启动时优先用 pythonw（无控制台窗口）。"""
    exe = sys.executable or "python.exe"
    base = os.path.dirname(exe)
    for name in ("pythonw.exe", "python.exe"):
        p = os.path.join(base, name)
        if os.path.isfile(p):
            return p
    return exe


def install_autostart():
    import winreg
    exe = _pythonw()
    cmd = '"%s" "%s"' % (exe, os.path.abspath(__file__))
    key = winreg.OpenKey(winreg.HKEY_CURRENT_USER, RUN_KEY, 0, winreg.KEY_SET_VALUE)
    try:
        winreg.SetValueEx(key, RUN_VALUE, 0, winreg.REG_SZ, cmd)
    finally:
        winreg.CloseKey(key)
    return cmd


def uninstall_autostart():
    import winreg
    try:
        key = winreg.OpenKey(winreg.HKEY_CURRENT_USER, RUN_KEY, 0, winreg.KEY_SET_VALUE)
    except FileNotFoundError:
        return False
    try:
        winreg.DeleteValue(key, RUN_VALUE)
        return True
    except FileNotFoundError:
        return False
    finally:
        winreg.CloseKey(key)


def autostart_command():
    try:
        import winreg
        key = winreg.OpenKey(winreg.HKEY_CURRENT_USER, RUN_KEY, 0, winreg.KEY_READ)
        try:
            val, _ = winreg.QueryValueEx(key, RUN_VALUE)
            return val
        finally:
            winreg.CloseKey(key)
    except OSError:
        return None


def ping_running():
    try:
        with urllib.request.urlopen("http://127.0.0.1:%d/ping" % PORT, timeout=1.0) as r:
            return r.status == 200
    except Exception:
        return False


def spawn_background():
    exe = _pythonw()
    flags = 0
    if os.name == "nt":
        flags = (getattr(subprocess, "DETACHED_PROCESS", 0) |
                 getattr(subprocess, "CREATE_NEW_PROCESS_GROUP", 0) |
                 getattr(subprocess, "CREATE_NO_WINDOW", 0))
    subprocess.Popen(
        [exe, os.path.abspath(__file__)],
        cwd=BASE,
        stdin=subprocess.DEVNULL, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL,
        creationflags=flags, close_fds=True,
    )


def handle_cli():
    """处理 --install-autostart / --uninstall-autostart / --status，返回退出码；非这些参数返回 None。"""
    args = sys.argv[1:]
    if "--install-autostart" in args:
        try:
            cmd = install_autostart()
            print("已设置开机自启: " + cmd, flush=True)
        except Exception as e:
            print("设置开机自启失败: %s" % e, flush=True)
            return 1
        if ping_running():
            print("转换桥已在运行 (127.0.0.1:%d)，无需重复启动。" % PORT, flush=True)
        else:
            spawn_background()
            print("已在后台启动转换桥 (127.0.0.1:%d)。" % PORT, flush=True)
        return 0
    if "--uninstall-autostart" in args:
        ok = uninstall_autostart()
        print("已移除开机自启。" if ok else "未找到开机自启项（可能尚未安装）。", flush=True)
        return 0
    if "--status" in args:
        cmd = autostart_command()
        print("running=%s autostart=%s" % (ping_running(), cmd or "(none)"), flush=True)
        return 0
    return None


def main():
    rc = handle_cli()
    if rc is not None:
        sys.exit(rc)
    if not os.path.isfile(PS1):
        log("missing convert.ps1 next to office_bridge.py")
        sys.exit(1)
    if ping_running():
        log("Bridge already running at 127.0.0.1:%d; exiting." % PORT)
        return
    log("=" * 56)
    log(" G2810 Office -> PDF Bridge  (127.0.0.1:%d)" % PORT)
    log(" registered COM: %s" % ", ".join(registered_progids()))
    log(" log file: %s" % LOG_FILE)
    log("=" * 56)
    srv = ThreadingHTTPServer(("127.0.0.1", PORT), Handler)
    try:
        srv.serve_forever()
    except KeyboardInterrupt:
        pass
    finally:
        srv.server_close()


if __name__ == "__main__":
    main()
