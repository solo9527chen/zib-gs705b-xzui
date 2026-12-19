# -*- coding: utf-8 -*-
"""把 Argus 的 MCP 接口转成 HTTP，供飞牛上的聚合网关访问。

Argus 只能用标准输入输出通信（"C:\\Program Files\\Argus\\argus.exe" --mcp），而飞牛上的聚合网关
是通过 HTTP 访问电脑端的，所以电脑上需要运行这个程序做转换。运行期间它保持一个 argus.exe 子进程，
除了日志以外不在磁盘上写任何东西。

用法:
    python tools/argus_mcp_http.py                  在前台运行，输出显示在窗口里（Ctrl+C 停止）
    python tools/argus_mcp_http.py --selftest       自检后退出
    pythonw tools/argus_mcp_http.py                 在后台运行（没有窗口），输出写进日志文件
    python tools/argus_mcp_http.py --log 文件        把输出写进指定的文件

登录 Windows 后自动在后台运行：执行一次 tools\\argus_bridge_autostart.ps1（见那个文件开头的说明）。

接口（与聚合网关连接电脑端的协议一致）:
    POST /mcp   JSON-RPC：initialize、tools/list、tools/call、ping
    GET  /mcp    查看状态

默认只监听 Tailscale 地址，这样只有加入同一个 Tailscale 网络的设备（例如飞牛）能访问。
Tailscale 还没有准备好时，程序每 5 秒重试一次，不会退出。
Argus 的工具都是只读的，但会返回这台电脑的进程、服务、启动项等信息。"""
import argparse
import errno
import http.client
import json
import os
import queue
import socket
import subprocess
import sys
import threading
import time
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer

EXE = r'C:\Program Files\Argus\argus.exe'
ARGS = ['--mcp']
CALL_TIMEOUT = 30.0          # 等待 argus.exe 回应的最长时间（秒）
RETRY_SEC = 5.0              # 监听失败或服务出错后，隔多久重试
NO_WINDOW = 0x08000000       # Windows: 不给子进程弹出窗口
LOG_MAX = 2 * 1024 * 1024    # 日志文件超过这个大小时，改名留作备份，再新建一个


class Log:
    """输出到窗口（前台运行时）或者日志文件（后台运行时）。每小时检查一次日志文件的大小。"""

    def __init__(self, path=None):
        self.path = path
        self.file = None
        self.checked = 0.0
        if path:
            os.makedirs(os.path.dirname(path), exist_ok=True)
            self.rotate()
            self.open()

    def open(self):
        self.file = open(self.path, 'a', encoding='utf-8', buffering=1)

    def rotate(self):
        try:
            if os.path.exists(self.path) and os.path.getsize(self.path) > LOG_MAX:
                os.replace(self.path, self.path + '.1')
        except OSError:
            pass

    def __call__(self, msg):
        if self.file is None:
            print(time.strftime('%H:%M:%S ') + msg)
            return
        if time.time() - self.checked > 3600:
            self.checked = time.time()
            try:
                self.file.close()
                self.rotate()
                self.open()
            except OSError:
                pass
        try:
            self.file.write(time.strftime('%Y-%m-%d %H:%M:%S ') + msg + '\n')
        except OSError:
            pass


log = Log()


class Argus:
    """保持一个 argus.exe --mcp 子进程。它退出后，下一次请求时会重新启动。"""

    def __init__(self, exe, args):
        self.cmd = [exe] + list(args)
        self.lock = threading.Lock()
        self.proc = None
        self.queue = queue.Queue()
        self.next_id = 0
        self.init_result = None

    def _start(self):
        kw = {'creationflags': NO_WINDOW} if sys.platform == 'win32' else {}
        self.proc = subprocess.Popen(self.cmd, stdin=subprocess.PIPE, stdout=subprocess.PIPE,
                                     stderr=subprocess.PIPE, **kw)
        self.queue = queue.Queue()
        threading.Thread(target=self._read, args=(self.proc.stdout,), daemon=True).start()
        threading.Thread(target=self._drain, args=(self.proc.stderr,), daemon=True).start()
        self.init_result = self._rpc('initialize', {
            'protocolVersion': '2024-11-05', 'capabilities': {},
            'clientInfo': {'name': 'argus-mcp-http', 'version': '1.0'}})['result']
        self._send({'jsonrpc': '2.0', 'method': 'notifications/initialized'})
        log('argus.exe 已启动（进程号 %d）' % self.proc.pid)

    def _stop(self):
        """结束子进程并回收。已经结束的不做任何事。"""
        if self.proc and self.proc.poll() is None:
            try:
                self.proc.stdin.close()
                self.proc.wait(timeout=3)
            except Exception:       # noqa: BLE001
                self.proc.kill()
                try:
                    self.proc.wait(timeout=3)
                except Exception:   # noqa: BLE001
                    pass
        self.proc = None

    def _read(self, stream):
        for line in iter(stream.readline, b''):
            self.queue.put(line)
        self.queue.put(None)                  # 进程结束

    @staticmethod
    def _drain(stream):
        for _ in iter(stream.readline, b''):
            pass

    def _send(self, msg):
        self.proc.stdin.write((json.dumps(msg, ensure_ascii=False) + '\n').encode())
        self.proc.stdin.flush()

    def _rpc(self, method, params=None, timeout=CALL_TIMEOUT):
        self.next_id += 1
        rid = self.next_id
        msg = {'jsonrpc': '2.0', 'id': rid, 'method': method}
        if params is not None:
            msg['params'] = params
        self._send(msg)
        deadline = time.time() + timeout
        while True:
            try:
                line = self.queue.get(timeout=max(deadline - time.time(), 0.01))
            except queue.Empty:
                raise TimeoutError('%s 等了 %.0f 秒没有回应' % (method, timeout))
            if line is None:
                raise RuntimeError('argus.exe 已经退出（退出码 %s）' % self.proc.poll())
            try:
                reply = json.loads(line)
            except ValueError:
                continue
            if reply.get('id') == rid:
                return reply                   # 别的请求的迟到回应在这里被丢弃

    def request(self, method, params=None):
        """执行一个请求，返回 JSON-RPC 的整个回应。同一时刻只处理一个请求。"""
        with self.lock:
            if self.proc is None or self.proc.poll() is not None:
                self._start()
            if method == 'initialize':
                return {'jsonrpc': '2.0', 'id': (params or {}).get('_id'), 'result': self.init_result}
            try:
                return self._rpc(method, params)
            except TimeoutError:
                self._stop()                   # 子进程没有回应（例如电脑刚从睡眠中醒来）：结束它，下次请求时重新启动
                raise

    def close(self):
        with self.lock:
            self._stop()


def tailscale_ipv4():
    """这台电脑的 Tailscale 地址；Tailscale 还没有准备好时返回 None。"""
    try:
        out = subprocess.run(['tailscale', 'ip', '-4'], capture_output=True, text=True, timeout=10)
    except (OSError, subprocess.SubprocessError):
        return None
    lines = (out.stdout or '').split()
    return lines[0] if lines else None


def wait_tailscale():
    """等待 Tailscale 地址出现。开机后 Tailscale 可能比本程序晚启动，所以一直等。"""
    for attempt in range(1, 100000):
        addr = tailscale_ipv4()
        if addr:
            if attempt > 1:
                log('Tailscale 已就绪')
            return addr
        if attempt == 1 or attempt % 120 == 0:
            log('还在等待 Tailscale 就绪（已等待 %d 秒）' % ((attempt - 1) * int(RETRY_SEC)))
        time.sleep(RETRY_SEC)
    return None


def make_handler(argus):
    class Handler(BaseHTTPRequestHandler):
        protocol_version = 'HTTP/1.1'

        def log_message(self, fmt, *args):      # noqa: A002   下面每个请求已经记录过一次，不再用默认格式重复
            pass

        def _json(self, status, payload):
            body = json.dumps(payload, ensure_ascii=False).encode('utf-8')
            self.send_response(status)
            self.send_header('Content-Type', 'application/json; charset=utf-8')
            self.send_header('Content-Length', str(len(body)))
            self.end_headers()
            if self.command != 'HEAD':
                self.wfile.write(body)
            return len(body)

        def do_GET(self):                        # noqa: N802
            if self.path.rstrip('/') in ('/mcp', '/health'):
                t0 = time.time()
                try:
                    tools = argus.request('tools/list', {}).get('result', {}).get('tools', [])
                    info = {'status': 'ok', 'server': 'argus', 'tools': len(tools),
                            'names': [t.get('name') for t in tools]}
                except Exception as exc:        # noqa: BLE001
                    info = {'status': 'error', 'message': str(exc)}
                self._json(200, info)
                log('GET /mcp -> %s (%.0f ms)' % (info.get('status'), (time.time() - t0) * 1000))
            else:
                self._json(404, {'error': 'not found'})

        def do_POST(self):                       # noqa: N802
            if self.path.rstrip('/') != '/mcp':
                self._json(404, {'error': 'not found'})
                return
            length = int(self.headers.get('Content-Length', '0'))
            try:
                msg = json.loads(self.rfile.read(length).decode('utf-8')) if length else {}
            except ValueError as exc:
                self._json(400, {'error': 'bad json: %s' % exc})
                return
            method = msg.get('method')
            rid = msg.get('id')
            t0 = time.time()
            if rid is None:                      # 通知不需要回应
                self._json(200, {})
                return
            try:
                if method == 'ping':
                    reply = {'jsonrpc': '2.0', 'id': rid, 'result': {}}
                else:
                    reply = argus.request(method, msg.get('params'))
                    reply['id'] = rid
            except Exception as exc:            # noqa: BLE001
                reply = {'jsonrpc': '2.0', 'id': rid, 'error': {'code': -32603, 'message': str(exc)}}
            n = self._json(200, reply)
            if 'error' in reply:
                log('%s -> error: %s' % (method, reply['error'].get('message')))
            else:
                log('%s -> result, %d 字节, %.0f ms' % (method, n, (time.time() - t0) * 1000))

    return Handler


class Server(ThreadingHTTPServer):
    """HTTP 服务。监听的端口只允许一个程序使用：在 Windows 上，默认的地址复用选项会让两个程序
    同时监听同一个端口（连接分给谁不确定），所以关掉它，改用独占的方式。出错时才能发现已经有一个在运行。"""
    allow_reuse_address = False
    daemon_threads = True

    def server_bind(self):
        if hasattr(socket, 'SO_EXCLUSIVEADDRUSE'):
            self.socket.setsockopt(socket.SOL_SOCKET, socket.SO_EXCLUSIVEADDRUSE, 1)
        super().server_bind()


def listen(argus, addr, port):
    """开始监听。暂时失败时每隔一会儿重试；端口已经被别的程序占用时返回 None。"""
    for attempt in range(1, 100000):
        try:
            return Server((addr, port), make_handler(argus))
        except OSError as exc:
            busy = getattr(exc, 'winerror', None) == 10048 or exc.errno in (errno.EADDRINUSE, 10048)
            if busy:
                log('端口 %d 已经被别的程序占用，可能已经有一个转接服务在运行，本程序退出。' % port)
                return None
            if attempt == 1 or attempt % 120 == 0:
                log('暂时无法监听 %s:%d（%s），%.0f 秒后重试' % (addr, port, exc, RETRY_SEC))
            time.sleep(RETRY_SEC)
    return None


def selftest(argus):
    """在 127.0.0.1 的临时端口上启动服务，自己发三个请求，然后退出。"""
    srv = Server(('127.0.0.1', 0), make_handler(argus))
    threading.Thread(target=srv.serve_forever, daemon=True).start()

    def post(body):
        t0 = time.time()
        c = http.client.HTTPConnection('127.0.0.1', srv.server_address[1], timeout=10)
        c.request('POST', '/mcp', json.dumps(body), {'Content-Type': 'application/json'})
        r = c.getresponse()
        data = json.loads(r.read())
        c.close()
        return data, (time.time() - t0) * 1000

    r, ms = post({'jsonrpc': '2.0', 'id': 1, 'method': 'initialize', 'params': {}})
    print('initialize: %s，serverInfo=%s，%.0f ms' % ('通过' if 'result' in r else '失败', r.get('result', {}).get('serverInfo'), ms))
    ok = 'result' in r
    r, ms = post({'jsonrpc': '2.0', 'id': 2, 'method': 'tools/list', 'params': {}})
    tools = r.get('result', {}).get('tools', [])
    size = len(json.dumps(r, ensure_ascii=False).encode())
    print('tools/list: %s，%d 个工具，%d 字节，%.0f ms' % ('通过' if tools else '失败', len(tools), size, ms))
    ok = ok and bool(tools)
    r, ms = post({'jsonrpc': '2.0', 'id': 3, 'method': 'tools/call',
                  'params': {'name': 'get_overview', 'arguments': {}}})
    text = ''.join(c.get('text', '') for c in r.get('result', {}).get('content', []))
    try:
        ov = json.loads(text)
    except ValueError:
        ov = {}
    print('tools/call get_overview: %s，处理器占用 %s%%，内存占用 %s%%，%.0f ms' % (
        '通过' if ov else '失败', ov.get('cpu', {}).get('usagePercent'), ov.get('memory', {}).get('usedPercent'), ms))
    ok = ok and bool(ov)
    srv.shutdown()
    srv.server_close()
    print('自检%s' % ('通过' if ok else '失败'))
    return 0 if ok else 1


def main():
    global log
    ap = argparse.ArgumentParser(description='把 Argus 的 MCP 接口转成 HTTP')
    ap.add_argument('--exe', default=EXE, help='Argus 程序的路径')
    ap.add_argument('--port', type=int, default=8092)
    ap.add_argument('--bind', default='tailscale', help="监听地址，默认 tailscale（自动取这台电脑的 Tailscale 地址）")
    ap.add_argument('--log', default=None, help='输出写进这个文件（不加时，前台运行显示在窗口里，后台运行写进 logs 目录）')
    ap.add_argument('--selftest', action='store_true', help='自检后退出')
    a = ap.parse_args()
    argus = Argus(a.exe, ARGS)
    if a.selftest:
        sys.exit(selftest(argus))
    path = a.log
    if not path and sys.stdout is None:         # 用 pythonw 运行时没有窗口
        root = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
        path = os.path.join(root, 'logs', 'argus_mcp_http.log')
    if path:
        log = Log(path)
    bind = a.bind
    while True:
        addr = bind if bind != 'tailscale' else wait_tailscale()
        if not addr:
            return 2
        srv = listen(argus, addr, a.port)
        if srv is None:
            argus.close()
            return 0
        log('Argus 转接服务已启动：%s:%d/mcp' % (addr, a.port))
        try:
            srv.serve_forever()
            argus.close()
            return 0
        except KeyboardInterrupt:
            argus.close()
            log('已停止')
            return 0
        except Exception as exc:            # noqa: BLE001   很少发生。发生后关掉旧的服务，重新监听
            log('服务出错（%s），%.0f 秒后重新启动' % (exc, RETRY_SEC))
            try:
                srv.server_close()
            except Exception:               # noqa: BLE001
                pass
            time.sleep(RETRY_SEC)


if __name__ == '__main__':
    sys.exit(main())
