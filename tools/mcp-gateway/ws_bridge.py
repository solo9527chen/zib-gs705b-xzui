"""Minimal XiaoZhi WebSocket <-> Aggregator HTTP bridge.

XiaoZhi cloud connects to us over WebSocket and speaks plain MCP JSON-RPC.
We forward initialize/tools/list/tools/call to the local aggregator HTTP
endpoint and relay the result back. Bypasses mcp2xiaozhi's mcp-SDK-2.x bug.

长度保护（小智云端的 WebSocket 对单个帧有长度上限）:
  实测工具清单 67KB 时，连接立刻被以 1009 (message too big) 关闭，工具列表根本没送达；
  28.9KB 时可以长期正常使用。上限的确切数值不知道，所以这里按 28000 字节来控制：
  - tools/list 的回应：剔除用不到的工具，压缩参数定义，按剩余空间决定说明保留多长。
  - tools/call 的回应：去掉多余的空白；仍然超长就截断文本内容，并说明原因，让模型缩小查询范围。
  发给小智的 JSON 一律不带多余的空白。

Env:
  XIAOZHI_WS_URL   wss://api.xiaozhi.me/mcp/?token=...
  AGG_URL          http://127.0.0.1:8090/mcp
  LIST_MAX_BYTES   tools/list 回应的上限，默认 28000
  RESULT_MAX_BYTES tools/call 回应的上限，默认 28000
"""
from __future__ import annotations

import asyncio
import json
import logging
import os

import requests
import websockets

logging.basicConfig(level=os.getenv("LOG_LEVEL", "INFO"), format="[%(asctime)s] %(levelname)s %(message)s")
log = logging.getLogger("wsbridge")

XIAOZHI_WS_URL = os.getenv("XIAOZHI_WS_URL", "")
AGG_URL = os.getenv("AGG_URL", "http://127.0.0.1:8090/mcp")
AGG_TIMEOUT = float(os.getenv("AGG_TIMEOUT", "30"))
LIST_MAX_BYTES = int(os.getenv("LIST_MAX_BYTES", "28000"))
RESULT_MAX_BYTES = int(os.getenv("RESULT_MAX_BYTES", "28000"))

# 不报给小智的工具。Home Assistant 的配置类工具（管理集成、区域、楼层、标签、实体和设备的设置，
# 共 25 个，约占 10KB）语音里用不到，去掉以后其余工具的说明可以保留得更完整。
# 控制设备的工具（开关、调温、灯光、风速、音量等）不在这里面，不受影响。
# 想把它们报给小智时，改成 DROP_PREFIXES: tuple[str, ...] = ()
DROP_TOOLS: set[str] = set()
DROP_PREFIXES: tuple[str, ...] = ("ha__config__",)

# 工具说明保留多少个字符。电脑端（Argus）的工具说明都不长，而且写着参数怎么填，所以完整保留；
# 其余工具（主要是 Home Assistant 的）的说明统一截到同一个长度，这个长度取清单不超过上限时最大的那个，
# 不会超过 DESC_CAP 个字符。
FULL_DESC_PREFIXES = ("pc__",)
DESC_CAP = 1000

_rpc_id = 0


def dumps(obj) -> str:
    return json.dumps(obj, ensure_ascii=False, separators=(",", ":"))


def nbytes(obj) -> int:
    return len(dumps(obj).encode())


def agg_call(method: str, params: dict | None = None) -> dict:
    global _rpc_id
    _rpc_id += 1
    body = {"jsonrpc": "2.0", "id": _rpc_id, "method": method}
    if params is not None:
        body["params"] = params
    resp = requests.post(AGG_URL, data=dumps(body), headers={"Content-Type": "application/json"}, timeout=AGG_TIMEOUT)
    resp.raise_for_status()
    data = resp.json()
    if "error" in data:
        raise RuntimeError(data["error"])
    return data.get("result", {})


def _slim_tool(t: dict, desc_max: int) -> dict:
    sch = t.get("inputSchema") or {}
    props = {}
    for k, v in (sch.get("properties") or {}).items():
        v = v or {}
        p = {"type": v.get("type", "string")}
        if v.get("enum"):
            p["enum"] = v["enum"]      # 不给出枚举值，模型只能猜参数（例如 sortBy 该填什么）
        props[k] = p
    return {
        "name": t.get("name", ""),
        "description": (t.get("description") or "")[:desc_max],
        "inputSchema": {"type": "object", "properties": props, "required": sch.get("required", [])},
    }


def slim_tools(result: dict) -> dict:
    """精简工具清单，并保证它不超过 LIST_MAX_BYTES。

    电脑端工具的说明完整保留；其余工具的说明统一截到同一个长度，取放得下的最大长度。
    连说明全部去掉都放不下时，才去缩短电脑端工具的说明。"""
    tools = [t for t in (result.get("tools") or [])
             if t.get("name") not in DROP_TOOLS and not t["name"].startswith(DROP_PREFIXES)]
    full = [t for t in tools if t["name"].startswith(FULL_DESC_PREFIXES)]
    rest = [t for t in tools if not t["name"].startswith(FULL_DESC_PREFIXES)]
    full_kept = [_slim_tool(t, 10 ** 6) for t in full]

    def size(cap: int) -> int:
        return nbytes({"tools": full_kept + [_slim_tool(t, cap) for t in rest]}) + 64

    lo, hi = 0, DESC_CAP                   # 找出放得下的最大说明长度
    while lo < hi:
        mid = (lo + hi + 1) // 2
        if size(mid) <= LIST_MAX_BYTES:
            lo = mid
        else:
            hi = mid - 1
    cap = lo
    kept = full_kept + [_slim_tool(t, cap) for t in rest]
    note = "电脑端工具说明完整保留，其余工具的说明截到 %d 字符" % cap
    if size(cap) > LIST_MAX_BYTES:
        kept = [_slim_tool(t, 0) for t in full] + [_slim_tool(t, 0) for t in rest]
        note = "所有工具的说明都已去掉"
    out = dict(result)
    out["tools"] = kept
    size_out = nbytes({"tools": kept}) + 64
    if size_out > LIST_MAX_BYTES:
        log.warning("tools/list 仍然超过上限: %d 字节 (上限 %d)", size_out, LIST_MAX_BYTES)
    log.info("tools/list slimmed: %d -> %d tools, %d bytes (%s)", len(tools), len(kept), size_out, note)
    return out


def fit_result(result: dict, rid) -> dict:
    """tools/call 的回应超过上限时，截断其中的文本内容，并留下说明。"""
    resp = {"jsonrpc": "2.0", "id": rid, "result": result}
    size = nbytes(resp)
    if size <= RESULT_MAX_BYTES:
        return resp
    content = result.get("content") if isinstance(result, dict) else None
    text_items = [c for c in (content or []) if isinstance(c, dict) and c.get("type") == "text"] if isinstance(content, list) else []
    if text_items:
        # 保留第一段文本的开头，其余文本项清空
        import copy
        cut = copy.deepcopy(result)
        ccut = [c for c in cut["content"] if isinstance(c, dict) and c.get("type") == "text"]
        head = ccut[0].get("text") or ""
        for c in ccut[1:]:
            c["text"] = ""
        note = "\n[结果共 %d 字节，超过 %d 字节的上限，已经截断。需要完整数据时，请减小 limit、少查几个指标，或者缩短时间范围后重试。]" % (
            size, RESULT_MAX_BYTES)
        lo, hi = 0, len(head)
        while lo < hi:                    # 找出放得下的最长开头
            mid = (lo + hi + 1) // 2
            ccut[0]["text"] = head[:mid] + note
            if nbytes({"jsonrpc": "2.0", "id": rid, "result": cut}) <= RESULT_MAX_BYTES:
                lo = mid
            else:
                hi = mid - 1
        ccut[0]["text"] = head[:lo] + note
        log.warning("tools/call result truncated: %d -> %d bytes", size,
                    nbytes({"jsonrpc": "2.0", "id": rid, "result": cut}))
        return {"jsonrpc": "2.0", "id": rid, "result": cut}
    log.warning("tools/call result too large and cannot be truncated: %d bytes", size)
    return resp


def handle_request(msg: dict) -> dict | None:
    """Handle one JSON-RPC request from XiaoZhi; return response dict or None for notifications."""
    method = msg.get("method")
    rid = msg.get("id")
    if rid is None:
        return None
    try:
        if method == "initialize":
            result = agg_call("initialize", msg.get("params") or {})
            result["serverInfo"] = {"name": "xiaozhi-aggregator-bridge", "version": "1.0"}
            return {"jsonrpc": "2.0", "id": rid, "result": result}
        if method == "tools/list":
            return {"jsonrpc": "2.0", "id": rid, "result": slim_tools(agg_call("tools/list", msg.get("params") or {}))}
        if method == "tools/call":
            return fit_result(agg_call("tools/call", msg.get("params") or {}), rid)
        if method == "ping":
            return {"jsonrpc": "2.0", "id": rid, "result": {}}
        if method == "prompts/list":
            return {"jsonrpc": "2.0", "id": rid, "result": {"prompts": []}}
        if method == "resources/list":
            return {"jsonrpc": "2.0", "id": rid, "result": {"resources": []}}
        return {"jsonrpc": "2.0", "id": rid, "error": {"code": -32601, "message": f"Method not found: {method}"}}
    except Exception as exc:  # noqa: BLE001
        log.exception("request failed: %s", method)
        return {"jsonrpc": "2.0", "id": rid, "error": {"code": -32603, "message": str(exc)}}


async def run_once() -> None:
    log.info("connecting to XiaoZhi: %s", XIAOZHI_WS_URL.split("?")[0])
    async with websockets.connect(XIAOZHI_WS_URL, ping_interval=20, ping_timeout=20, max_size=None) as ws:
        log.info("WebSocket connected")
        async for raw in ws:
            if isinstance(raw, bytes):
                raw = raw.decode("utf-8")
            try:
                msg = json.loads(raw)
            except Exception:  # noqa: BLE001
                log.warning("non-JSON frame: %s", raw[:120])
                continue
            if isinstance(msg, dict) and msg.get("type") == "mcp" and isinstance(msg.get("payload"), dict):
                inner = msg["payload"]
            else:
                inner = msg
            method = inner.get("method")
            rid = inner.get("id")
            log.info("<- %s (id=%s)", method, rid)
            resp = await asyncio.to_thread(handle_request, inner)
            if resp is not None:
                out = dumps(resp)
                await ws.send(out)
                log.info("-> %s (id=%s) %d bytes", "result" if "result" in resp else "error", rid, len(out.encode()))


async def main() -> None:
    delay = 2
    while True:
        try:
            await run_once()
            delay = 2
        except Exception as exc:  # noqa: BLE001
            log.warning("connection ended: %s; reconnect in %ds", exc, delay)
        await asyncio.sleep(delay)
        delay = min(delay * 2, 30)


if __name__ == "__main__":
    asyncio.run(main())
