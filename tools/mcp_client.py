"""A minimal MCP client (Streamable HTTP) for testing Chameleon's MCP server without an assistant.

usage: python tools/mcp_client.py <port> <token> <out dir> <calls.json>

calls.json is a list of [tool, arguments] pairs. The client initializes, checks that requests without
the token or from another Host / Origin are refused, lists the tools, then makes the calls in order:
text results are printed, pictures saved to <out dir>.
"""
import base64
import json
import os
import sys
import time
import urllib.error
import urllib.request

port, token, outdir, script = sys.argv[1], sys.argv[2], sys.argv[3], sys.argv[4]
url = f"http://127.0.0.1:{port}/mcp"
next_id = [1]


def post(body, headers=None, auth=True):
    h = {"Content-Type": "application/json", "Accept": "application/json, text/event-stream"}
    if auth:
        h["Authorization"] = "Bearer " + token
    h.update(headers or {})
    req = urllib.request.Request(url, data=json.dumps(body).encode(), headers=h, method="POST")
    try:
        with urllib.request.urlopen(req, timeout=150) as r:
            data = r.read()
            return r.status, (json.loads(data) if data else None)
    except urllib.error.HTTPError as e:
        return e.code, e.read().decode(errors="replace")


def rpc(method, params=None):
    body = {"jsonrpc": "2.0", "id": next_id[0], "method": method}
    next_id[0] += 1
    if params is not None:
        body["params"] = params
    return post(body)


for _ in range(50):
    try:
        status, r = rpc("initialize", {"protocolVersion": "2025-06-18", "capabilities": {}, "clientInfo": {"name": "test", "version": "1"}})
        break
    except Exception:
        time.sleep(0.2)
print("initialize", status, json.dumps(r)[:300])
print("initialized", post({"jsonrpc": "2.0", "method": "notifications/initialized"})[0])
print("no token", post({"jsonrpc": "2.0", "id": 99, "method": "ping"}, auth=False)[0])
print("bad origin", post({"jsonrpc": "2.0", "id": 99, "method": "ping"}, {"Origin": "http://evil.example"})[0])
print("bad host", post({"jsonrpc": "2.0", "id": 99, "method": "ping"}, {"Host": "evil.example"})[0])
status, r = rpc("tools/list")
print("tools", [t["name"] for t in r["result"]["tools"]])

os.makedirs(outdir, exist_ok=True)
for n, (tool, args) in enumerate(json.load(open(script))):
    t0 = time.time()
    status, r = rpc("tools/call", {"name": tool, "arguments": args})
    dt = time.time() - t0
    if status != 200 or "result" not in r:
        print(f"== {tool} -> {status} {r}")
        continue
    res = r["result"]
    print(f"== {tool} {json.dumps(args)} ({dt:.1f} s) error={res.get('isError')}")
    for k, c in enumerate(res["content"]):
        if c["type"] == "text":
            print("  ", c["text"][:3000])
        elif c["type"] == "image":
            path = os.path.join(outdir, f"{n:02d}-{tool}-{k}.png")
            open(path, "wb").write(base64.b64decode(c["data"]))
            print("   image", path, len(c["data"]) * 3 // 4, "bytes")
