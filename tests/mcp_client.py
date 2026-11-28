"""Drive `qc-memory serve` like an MCP client and print what came back.

usage: mcp_client.py <home> <qc-memory> [serve args...] < script

Each script line is either a raw JSON-RPC message (starts with "{"), or a tool call written as
`<tool-name> <json arguments>`. An initialize handshake is sent first. Output, one line per reply:
tool calls as `<id> <0|1 isError> <result JSON>`, other replies as `<id> <JSON>`. Every line the
server writes on stdout must be one JSON object; otherwise this prints NONJSON and exits 3.
"""
import json
import os
import subprocess
import sys


def main() -> int:
    home, binary, extra = sys.argv[1], sys.argv[2], sys.argv[3:]
    lines = [json.dumps({"jsonrpc": "2.0", "id": 0, "method": "initialize",
                         "params": {"protocolVersion": "2025-06-18", "capabilities": {},
                                    "clientInfo": {"name": "test", "version": "1"}}}),
             json.dumps({"jsonrpc": "2.0", "method": "notifications/initialized"})]
    tool_ids = set()
    next_id = 1
    for raw in sys.stdin.read().splitlines():
        raw = raw.strip()
        if not raw:
            continue
        if raw.startswith("{"):
            lines.append(raw)
            continue
        name, _, args = raw.partition(" ")
        lines.append(json.dumps({"jsonrpc": "2.0", "id": next_id, "method": "tools/call",
                                 "params": {"name": name, "arguments": json.loads(args or "{}")}}))
        tool_ids.add(next_id)
        next_id += 1
    env = dict(os.environ, HOME=home)
    out = subprocess.run([binary, "serve", *extra], input="\n".join(lines) + "\n", capture_output=True,
                         text=True, env=env, timeout=60).stdout
    for line in out.splitlines():
        try:
            msg = json.loads(line)
            assert isinstance(msg, dict)
        except (ValueError, AssertionError):
            print("NONJSON " + line)
            return 3
        mid = msg.get("id")
        if mid == 0:
            continue
        if mid in tool_ids and "result" in msg:
            r = msg["result"]
            print(mid, 1 if r.get("isError") else 0, json.dumps(json.loads(r["content"][0]["text"]), sort_keys=True))
        else:
            print(mid, json.dumps(msg.get("result", msg.get("error")), sort_keys=True))
    return 0


if __name__ == "__main__":
    sys.exit(main())
