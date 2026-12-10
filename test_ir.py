#!/usr/bin/env python3
"""Drive the IR tools over the real MCP stdio wire and verify the roundtrip."""
import json, subprocess, sys

BIN = "/home/eeee/Downloads/mcp_math_token_server/math_token_mcp"

FORMULAS = [
    r"f(x) = a*x^2 + b*x + c",
    r"g(x) = a*x^2 + b*x + c",
    r"f'(x) = 2*a*x + b",
    r"g'(x) = 2*a*x + b",
    r"h(x) = (a*x^2 + b*x + c)/(2*a*x + b)",
    r"delta = b^2 - 4*a*c",
    r"x_1 = (-b + sqrt(b^2 - 4*a*c))/(2*a)",
    r"x_2 = (-b - sqrt(b^2 - 4*a*c))/(2*a)",
]
DOCS = [f.replace("a", f"a{i%3}") for i in range(8) for f in FORMULAS]


def rpc(proc, msg):
    proc.stdin.write(json.dumps(msg) + "\n")
    proc.stdin.flush()
    line = proc.stdout.readline()
    if not line:
        raise SystemExit("server closed the pipe")
    return json.loads(line)


def call(proc, name, args, i):
    r = rpc(proc, {"jsonrpc": "2.0", "id": i, "method": "tools/call",
                   "params": {"name": name, "arguments": args}})
    if "error" in r:
        raise SystemExit(f"{name}: protocol error {r['error']}")
    res = r["result"]
    if res.get("isError"):
        raise SystemExit(f"{name}: tool error {res['content'][0]['text']}")
    return json.loads(res["content"][0]["text"])


def main():
    proc = subprocess.Popen([BIN], stdin=subprocess.PIPE, stdout=subprocess.PIPE, text=True)
    try:
        init = rpc(proc, {"jsonrpc": "2.0", "id": 1, "method": "initialize",
                          "params": {"protocolVersion": "2025-06-18", "capabilities": {}}})
        assert init["result"]["serverInfo"]["name"] == "math-token-codec"
        tools = rpc(proc, {"jsonrpc": "2.0", "id": 2, "method": "tools/list"})
        names = [t["name"] for t in tools["result"]["tools"]]
        assert "ir_compress" in names and "ir_decompress" in names, names
        print("tools:", ", ".join(names))

        for mode in ("base64", "math", "pua", "hybrid", "hex"):
            for pack in (True, False):
                enc = call(proc, "ir_compress", {"texts": DOCS, "mode": mode, "pack": pack}, 10)
                dec = call(proc, "ir_decompress", {"payload": enc["payload"], "mode": mode, "pack": pack}, 11)
                ok = dec["texts"] == DOCS
                print(f"{mode:<7} pack={str(pack):<5} raw={enc['raw_bytes']:>5} "
                      f"ir={enc['ir_bytes']:>4} packed={enc['packed_bytes']:>4} "
                      f"payload={enc['payload_utf8_bytes']:>5} dag={enc['used_shared_dag']} "
                      f"nodes={enc['unique_nodes']:>3} rt={'OK' if ok else 'FAIL'}")
                if not ok:
                    return 1

        # single document, and a document with no parseable structure
        for docs in (["x^2 + 2*x + 1"], ["hello world, this is prose. it is not a formula."],
                     ["", "   ", "\n\t"]):
            enc = call(proc, "ir_compress", {"texts": docs, "mode": "base64", "pack": False}, 20)
            dec = call(proc, "ir_decompress", {"payload": enc["payload"], "mode": "base64", "pack": False}, 21)
            ok = dec["texts"] == docs
            print(f"edge {len(docs)} doc -> ir={enc['ir_bytes']:>3} rt={'OK' if ok else 'FAIL'} {docs[0][:40]!r}")
            if not ok:
                return 1

        print("IR WIRE TESTS PASSED")
        return 0
    finally:
        proc.stdin.close()
        proc.wait(timeout=10)


if __name__ == "__main__":
    sys.exit(main())
