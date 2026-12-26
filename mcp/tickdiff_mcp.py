#!/usr/bin/env python3
"""Minimal zero-dependency stdio JSON-RPC 2.0 MCP server wrapping the tickdiff C++20 binary."""

from __future__ import annotations

import json
import os
import shutil
import subprocess
import sys
from pathlib import Path
from typing import Any

TOOLS = [
    {
        "name": "tickdiff_diff",
        "description": "Bisect two binary .tdf gameplay frame traces in O(log N) probes and return a compact JSON root-cause report.",
        "inputSchema": {
            "type": "object",
            "properties": {
                "baseline_path": {"type": "string"},
                "candidate_path": {"type": "string"},
                "max_ulp": {"type": "integer", "minimum": 0, "default": 0},
            },
            "required": ["baseline_path", "candidate_path"],
        },
    },
    {
        "name": "tickdiff_bench",
        "description": "Run the built-in 65,536-frame Merkle bisection + 128-input ddmin shrinking benchmark.",
        "inputSchema": {"type": "object", "properties": {}},
    },
]


def _resolve_binary() -> str:
    env_bin = os.environ.get("TICKDIFF_BIN")
    if env_bin and Path(env_bin).is_file():
        return env_bin
    for candidate in ("build/tickdiff", "build/Release/tickdiff.exe", shutil.which("tickdiff")):
        if candidate and Path(candidate).is_file():
            return str(candidate)
    raise FileNotFoundError("tickdiff binary not found; build with CMake or set TICKDIFF_BIN")


def _call_tool(name: str, args: dict[str, Any]) -> dict[str, Any]:
    binary = _resolve_binary()
    if name == "tickdiff_bench":
        cmd = [binary, "bench"]
    elif name == "tickdiff_diff":
        cmd = [binary, "diff", str(args["baseline_path"]), str(args["candidate_path"])]
        max_ulp = int(args.get("max_ulp", 0))
        if max_ulp > 0:
            cmd.extend(["--max-ulp", str(max_ulp)])
    else:
        return {"isError": True, "content": [{"type": "text", "text": f"Unknown tool: {name}"}]}

    proc = subprocess.run(cmd, capture_output=True, text=True, check=False)
    output = (proc.stdout or proc.stderr).strip()
    return {"isError": proc.returncode not in (0, 2), "content": [{"type": "text", "text": output}]}


def main() -> None:
    for raw in sys.stdin:
        raw = raw.strip()
        if not raw:
            continue
        req = json.loads(raw)
        method = req.get("method")
        req_id = req.get("id")
        if method == "initialize":
            result: dict[str, Any] = {
                "protocolVersion": "2024-11-05",
                "capabilities": {"tools": {}},
                "serverInfo": {"name": "tickdiff-mcp", "version": "0.1.0"},
            }
        elif method == "ping":
            result = {}
        elif method == "tools/list":
            result = {"tools": TOOLS}
        elif method == "tools/call":
            params = req.get("params") or {}
            result = _call_tool(params.get("name", ""), params.get("arguments") or {})
        else:
            if req_id is None:
                continue
            sys.stdout.write(
                json.dumps({"jsonrpc": "2.0", "id": req_id, "error": {"code": -32601, "message": "Method not found"}})
                + "\n"
            )
            sys.stdout.flush()
            continue

        if req_id is not None:
            sys.stdout.write(json.dumps({"jsonrpc": "2.0", "id": req_id, "result": result}) + "\n")
            sys.stdout.flush()


if __name__ == "__main__":
    main()
