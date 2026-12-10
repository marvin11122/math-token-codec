#!/usr/bin/env python3
"""Real BPE measurements of this server's payloads — no heuristic.

Uses tiktoken (cl100k_base, o200k_base) to count actual tokens of
  * the raw text,
  * the plain LZ payload (base64),
  * the structural IR payload (base64),
  * the structural IR payload after LZ (base64),
and reports the objective  T_encode + T_payload + T_decode + T_correction
with T_encode/T_decode in milliseconds and T_payload in tokens.

Run with a python that has tiktoken installed.
"""
import json, statistics, subprocess, sys, time

try:
    import tiktoken
except ImportError:
    sys.exit("tiktoken is required: install it in a venv")

BIN = "/home/eeee/Downloads/mcp_math_token_server/math_token_mcp"
ENCODINGS = ["cl100k_base", "o200k_base"]

TEMPLATES = [
    "f(x) = a*x^2 + b*x + c",
    "f'(x) = 2*a*x + b",
    "delta = b^2 - 4*a*c",
    "x_1 = (-b + sqrt(b^2 - 4*a*c))/(2*a)",
    "x_2 = (-b - sqrt(b^2 - 4*a*c))/(2*a)",
    "h(x) = (a*x^2 + b*x + c)/(2*a*x + b)",
    "int_0^1 f(x) dx = (a/3) + (b/2) + c",
    "sum_(i=1)^n x_i^2 = (n*(n+1)*(2*n+1))/6",
]


def corpus(n):
    out = []
    for i in range(n):
        s = TEMPLATES[i % len(TEMPLATES)]
        out.append(s.replace("a", "abc"[i % 3]))
    return out


class Server:
    def __init__(self):
        self.p = subprocess.Popen([BIN], stdin=subprocess.PIPE, stdout=subprocess.PIPE, text=True)
        self.n = 0
        self.rpc("initialize", {"protocolVersion": "2025-06-18", "capabilities": {}})

    def rpc(self, method, params=None):
        self.n += 1
        msg = {"jsonrpc": "2.0", "id": self.n, "method": method}
        if params is not None:
            msg["params"] = params
        self.p.stdin.write(json.dumps(msg) + "\n")
        self.p.stdin.flush()
        r = json.loads(self.p.stdout.readline())
        if "error" in r:
            raise RuntimeError(f"{method}: {r['error']}")
        res = r["result"]
        if method != "tools/call":
            return res
        if res.get("isError"):
            raise RuntimeError(res["content"][0]["text"])
        return json.loads(res["content"][0]["text"])

    def call(self, name, args):
        return self.rpc("tools/call", {"name": name, "arguments": args})

    def close(self):
        self.p.stdin.close()
        self.p.wait(timeout=10)


def measure(srv, texts, enc):
    raw = "".join(texts)
    out = {"raw_chars": len(raw)}

    t0 = time.perf_counter()
    a = srv.call("token_compress", {"text": raw, "mode": "base64"})
    t1 = time.perf_counter()
    b = srv.call("token_decompress", {"payload": a["payload"], "mode": "base64"})
    t2 = time.perf_counter()
    assert b["text"] == raw

    t3 = time.perf_counter()
    c = srv.call("ir_compress", {"texts": texts, "mode": "base64", "pack": False})
    t4 = time.perf_counter()
    d = srv.call("ir_compress", {"texts": texts, "mode": "base64", "pack": True})
    t5 = time.perf_counter()
    e = srv.call("ir_decompress", {"payload": d["payload"], "mode": "base64", "pack": True})
    t6 = time.perf_counter()
    assert e["texts"] == texts

    out["variants"] = {
        "raw": {"tokens": len(enc.encode(raw)), "bytes": len(raw.encode()), "enc_ms": 0.0, "dec_ms": 0.0},
        "lz(base64)": {
            "tokens": len(enc.encode(a["payload"])),
            "bytes": a["packed_bytes"],
            "payload_utf8": len(a["payload"].encode()),
            "enc_ms": (t1 - t0) * 1e3,
            "dec_ms": (t2 - t1) * 1e3,
        },
        "ir(base64)": {
            "tokens": len(enc.encode(c["payload"])),
            "bytes": c["ir_bytes"],
            "payload_utf8": len(c["payload"].encode()),
            "enc_ms": (t4 - t3) * 1e3,
            "dec_ms": 0.0,
            "shared_dag": c["used_shared_dag"],
        },
        "ir+lz(base64)": {
            "tokens": len(enc.encode(d["payload"])),
            "bytes": d["packed_bytes"],
            "payload_utf8": len(d["payload"].encode()),
            "enc_ms": (t5 - t4) * 1e3,
            "dec_ms": (t6 - t5) * 1e3,
            "shared_dag": d["used_shared_dag"],
        },
    }
    return out


def main():
    results = {}
    srv = Server()
    try:
        for n in (8, 32, 64, 256):
            texts = corpus(n)
            row = {}
            for name in ENCODINGS:
                enc = tiktoken.get_encoding(name)
                row[name] = measure(srv, texts, enc)
            results[n] = row
            print(f"\n=== {n} formulas, raw {row[ENCODINGS[0]]['raw_chars']} chars ===")
            for name in ENCODINGS:
                r = row[name]["variants"]
                print(f"  [{name}]")
                base = r["raw"]["tokens"]
                for k in ("raw", "lz(base64)", "ir(base64)", "ir+lz(base64)"):
                    v = r[k]
                    print(f"    {k:<13} tokens={v['tokens']:>6}  ({100.0*(v['tokens']/base-1):+6.1f}%)"
                          f"  bytes={v['bytes']:>6}  enc={v['enc_ms']:7.2f}ms dec={v['dec_ms']:7.2f}ms")
    finally:
        srv.close()
    with open("/home/eeee/Downloads/mcp_math_token_server/bench_tokens.json", "w") as f:
        json.dump(results, f, indent=1)
    print("\nwrote bench_tokens.json")


if __name__ == "__main__":
    main()
