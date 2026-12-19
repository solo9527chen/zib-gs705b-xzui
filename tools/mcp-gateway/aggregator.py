"""XiaoZhi MCP Aggregator Gateway.

把几个上游 MCP 服务合并成一个 MCP 服务，这样小智的智能体只需要配置一个 MCP 接入点，
就能用到所有的工具。默认合并两个上游：

- Home Assistant 的 MCP 服务（/api/mcp），工具名以 "ha__" 开头
- Argus 任务管理器的 MCP 服务（经电脑上的转接服务变成 HTTP），工具名以 "pc__" 开头

上游都是通过 HTTP（POST）访问的 JSON-RPC。本程序对外提供一个 MCP over HTTP 的接口
（POST /mcp），由 ws_bridge.py 把它接到小智云端；设备上的 xzui 也直接调用这个接口
来取电脑的状态。

Env:
  HA_MCP_URL     Home Assistant 的 MCP 地址，例如 http://192.168.1.100:8123/api/mcp。不设置时不接入 Home Assistant
  HA_TOKEN       Home Assistant 的长期访问令牌
  PC_MCP_URL     Argus 转接服务的地址，例如 http://100.1.2.3:8092/mcp。不设置时不接入电脑信息
  GATEWAY_PORT   监听端口，默认 8090
"""
from __future__ import annotations

import json
import logging
import os
import threading
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
from typing import Any

import requests

logging.basicConfig(level=os.getenv("LOG_LEVEL", "INFO"), format="[%(asctime)s] %(levelname)s %(message)s")
log = logging.getLogger("aggregator")

HA_MCP_URL = os.getenv("HA_MCP_URL", "")
HA_TOKEN = os.getenv("HA_TOKEN", "")
PC_MCP_URL = os.getenv("PC_MCP_URL", "")
GATEWAY_PORT = int(os.getenv("GATEWAY_PORT", "8090"))
UPSTREAM_TIMEOUT = float(os.getenv("UPSTREAM_TIMEOUT", "20"))

PROTOCOL_VERSION = "2024-11-05"


class Upstream:
    def __init__(self, name: str, url: str, prefix: str, headers: dict[str, str] | None = None):
        self.name = name
        self.url = url
        self.prefix = prefix
        self.headers = {"Content-Type": "application/json", "Accept": "application/json, text/event-stream"}
        if headers:
            self.headers.update(headers)
        self._id = 0
        self.tools: list[dict[str, Any]] = []

    def _rpc(self, method: str, params: dict[str, Any] | None = None) -> dict[str, Any]:
        self._id += 1
        body = {"jsonrpc": "2.0", "id": self._id, "method": method}
        if params is not None:
            body["params"] = params
        resp = requests.post(self.url, headers=self.headers, data=json.dumps(body), timeout=UPSTREAM_TIMEOUT)
        resp.raise_for_status()
        data = resp.json()
        if "error" in data:
            raise RuntimeError(f"{self.name} error: {data['error']}")
        return data.get("result", {})

    def initialize(self) -> None:
        self._rpc("initialize", {
            "protocolVersion": PROTOCOL_VERSION,
            "capabilities": {},
            "clientInfo": {"name": "xiaozhi-aggregator", "version": "1.0"},
        })
        # notifications/initialized is a notification; send best-effort
        try:
            body = {"jsonrpc": "2.0", "method": "notifications/initialized"}
            requests.post(self.url, headers=self.headers, data=json.dumps(body), timeout=UPSTREAM_TIMEOUT)
        except Exception:  # noqa: BLE001
            pass

    def refresh_tools(self) -> None:
        result = self._rpc("tools/list", {})
        self.tools = result.get("tools", [])
        log.info("%s: %d tools from %s", self.name, len(self.tools), self.url)

    def call(self, real_name: str, arguments: dict[str, Any]) -> dict[str, Any]:
        return self._rpc("tools/call", {"name": real_name, "arguments": arguments})


upstreams: list[Upstream] = []
if HA_MCP_URL:
    upstreams.append(Upstream("HA", HA_MCP_URL, "ha__", {"Authorization": f"Bearer {HA_TOKEN}"} if HA_TOKEN else None))
if PC_MCP_URL:
    upstreams.append(Upstream("PC", PC_MCP_URL, "pc__", None))


def refresh_all() -> None:
    for u in upstreams:
        try:
            u.initialize()
            u.refresh_tools()
        except Exception as exc:  # noqa: BLE001
            log.warning("upstream %s unavailable: %s", u.name, exc)


class Handler(BaseHTTPRequestHandler):
    protocol_version = "HTTP/1.1"

    def log_message(self, fmt: str, *args: Any) -> None:  # noqa: A003
        log.debug("%s %s", self.address_string(), fmt % args)

    def _json(self, status: int, payload: dict[str, Any]) -> None:
        body = json.dumps(payload, ensure_ascii=False).encode("utf-8")
        self.send_response(status)
        self.send_header("Content-Type", "application/json; charset=utf-8")
        self.send_header("Content-Length", str(len(body)))
        self.end_headers()
        self.wfile.write(body)

    def _result(self, rid: Any, result: Any) -> None:
        self._json(200, {"jsonrpc": "2.0", "id": rid, "result": result})

    def _error(self, rid: Any, code: int, msg: str) -> None:
        self._json(200, {"jsonrpc": "2.0", "id": rid, "error": {"code": code, "message": msg}})

    def do_GET(self) -> None:  # noqa: N802
        if self.path.rstrip("/") in ("/mcp", "/health"):
            self._json(200, {
                "status": "ok",
                "upstreams": [{"name": u.name, "url": u.url, "tools": len(u.tools)} for u in upstreams],
                "total_tools": sum(len(u.tools) for u in upstreams),
            })
        else:
            self._json(404, {"error": "not found"})

    def do_POST(self) -> None:  # noqa: N802
        if self.path.rstrip("/") not in ("/mcp", ""):
            self._json(404, {"error": "not found"})
            return
        try:
            length = int(self.headers.get("Content-Length", "0"))
            msg = json.loads(self.rfile.read(length).decode("utf-8")) if length else {}
        except Exception as exc:  # noqa: BLE001
            self._error(None, -32700, f"parse error: {exc}")
            return
        method = msg.get("method")
        rid = msg.get("id")

        if method == "initialize":
            self._result(rid, {
                "protocolVersion": PROTOCOL_VERSION,
                "capabilities": {"tools": {"listChanged": False}},
                "serverInfo": {"name": "xiaozhi-aggregator", "version": "1.0"},
            })
            return
        if method in ("notifications/initialized", "notifications/cancelled"):
            self._json(200, {})
            return
        if method == "ping":
            self._result(rid, {})
            return
        if method == "tools/list":
            merged = []
            for u in upstreams:
                for t in u.tools:
                    merged.append({
                        "name": u.prefix + t["name"],
                        "description": t.get("description", ""),
                        "inputSchema": t.get("inputSchema", {"type": "object", "properties": {}}),
                    })
            self._result(rid, {"tools": merged})
            return
        if method == "tools/call":
            params = msg.get("params") or {}
            name = params.get("name", "")
            arguments = params.get("arguments") or {}
            target = next((u for u in upstreams if name.startswith(u.prefix)), None)
            if target is None:
                self._error(rid, -32601, f"Unknown tool namespace: {name}")
                return
            real = name[len(target.prefix):]
            try:
                result = target.call(real, arguments)
                self._result(rid, result)
            except Exception as exc:  # noqa: BLE001
                log.exception("tool call failed: %s", name)
                self._result(rid, {
                    "content": [{"type": "text", "text": json.dumps({"success": False, "message": str(exc)})}],
                    "isError": True,
                })
            return
        self._error(rid, -32601, f"Method not found: {method}")


def main() -> None:
    log.info("Aggregator starting; HA=%s PC=%s", HA_MCP_URL, PC_MCP_URL)
    refresh_all()
    total = sum(len(u.tools) for u in upstreams)
    log.info("Aggregated %d tools total (%s)", total,
             ", ".join("%s=%d" % (u.name, len(u.tools)) for u in upstreams))
    server = ThreadingHTTPServer(("0.0.0.0", GATEWAY_PORT), Handler)
    server.daemon_threads = True
    log.info("Gateway MCP endpoint: http://0.0.0.0:%d/mcp", GATEWAY_PORT)
    # periodic refresh in background
    def _refresh_loop():
        import time
        while True:
            time.sleep(300)
            refresh_all()
    threading.Thread(target=_refresh_loop, daemon=True).start()
    server.serve_forever()


if __name__ == "__main__":
    main()
