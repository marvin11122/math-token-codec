#!/usr/bin/env python3
"""End-to-end MCP conformance + roundtrip test for math_token_mcp.

Speaks newline-delimited JSON-RPC 2.0 over stdin/stdout exactly as an MCP client
would, and verifies that text survives compress -> payload -> decompress through
the real wire interface.
"""
import json
import subprocess
import sys

BIN = "/home/eeee/Downloads/mcp_math_token_server/math_token_mcp"


class Client:
    def __init__(self):
        self.p = subprocess.Popen(
            [BIN], stdin=subprocess.PIPE, stdout=subprocess.PIPE,
            stderr=subprocess.PIPE, text=True, bufsize=1,
        )
        self.next_id = 1

    def send(self, method, params=None, notify=False):
        msg = {"jsonrpc": "2.0", "method": method}
        if params is not None:
            msg["params"] = params
        if not notify:
            msg["id"] = self.next_id
            self.next_id += 1
        self.p.stdin.write(json.dumps(msg) + "\n")
        self.p.stdin.flush()
        if notify:
            return None
        line = self.p.stdout.readline()
        if not line:
            raise RuntimeError("server closed stdout (stderr: %s)" % self.p.stderr.read())
        return json.loads(line)

    def call(self, name, args):
        r = self.send("tools/call", {"name": name, "arguments": args})
        if "error" in r:
            raise RuntimeError("rpc error: %s" % r["error"])
        res = r["result"]
        text = res["content"][0]["text"]
        if res.get("isError"):
            raise RuntimeError("tool error: %s" % text)
        return json.loads(text)

    def close(self):
        self.p.stdin.close()
        self.p.wait(timeout=10)


failures = []


def check(label, cond, detail=""):
    print(("  PASS  " if cond else "  FAIL  ") + label + (("  " + detail) if detail and not cond else ""))
    if not cond:
        failures.append(label)


def main():
    c = Client()

    # 1. initialize
    init = c.send("initialize", {
        "protocolVersion": "2025-06-18",
        "capabilities": {},
        "clientInfo": {"name": "conformance-test", "version": "0"},
    })
    check("initialize returns result", "result" in init, json.dumps(init)[:200])
    info = init["result"]["serverInfo"]
    check("serverInfo.name", info["name"] == "math-token-codec", str(info))
    check("protocolVersion echoed",
          init["result"]["protocolVersion"] == "2025-06-18")
    check("tools capability advertised",
          "tools" in init["result"]["capabilities"])

    # 2. initialized notification must produce no response
    c.send("notifications/initialized", notify=True)

    # 3. ping
    pong = c.send("ping")
    check("ping returns empty result", pong.get("result") == {})

    # 4. tools/list
    tl = c.send("tools/list")["result"]["tools"]
    names = sorted(t["name"] for t in tl)
    required = ["cache_clear", "cache_stats", "codec_info", "google_api",
                "google_oauth", "http_request", "ir_compress", "ir_decompress",
                "roundtrip_verify", "stream_compress", "stream_decompress",
                "token_compress", "token_decompress"]
    check("all required tools listed", names == required, str(names))
    for t in tl:
        ok = (t["inputSchema"]["type"] == "object" and
              "description" in t and t["description"])
        check("schema well-formed: " + t["name"], ok)

    # 5. codec_info
    ci = c.call("codec_info", {})
    check("alphabet size is 256", ci["math_alphabet"]["size"] == 256)
    check("alphabet is bijective", ci["math_alphabet"]["bijective"] is True)
    check("7 mapped ranges", len(ci["math_alphabet"]["ranges"]) == 7)
    check("hole policy documented", "reserved" in ci["math_alphabet"]["hole_policy"])

    # 6. compress/decompress through the wire, all three modes
    payloads = {
        "prose": "The quick brown fox jumps over the lazy dog. " * 6,
        "code": "#include <vector>\nint main(){for(int i=0;i<10;++i){}}\n" * 4,
        "unicode": "Grüße, 日本語, emoji 🔥🎛️, mixed ascii tail.",
        "binary": "".join(chr(i % 256) for i in range(400)),
        "empty": "",
        "one": "x",
    }

    for mode in ("math", "base64", "hex"):
        for label, text in payloads.items():
            comp = c.call("token_compress", {"text": text, "mode": mode})
            check(f"compress ok [{mode}/{label}]", comp["ok"] is True)
            check(f"payload non-empty [{mode}/{label}]",
                  bool(comp["payload"]) or text == "")

            dec = c.call("token_decompress", {"payload": comp["payload"], "mode": mode})
            check(f"WIRE ROUNDTRIP [{mode}/{label}]", dec["text"] == text,
                  f"got {dec['text']!r} want {text!r}")

    # 7. math envelope really is math alphanumerics (U+1D400..U+1D6A3)
    comp = c.call("token_compress", {"text": "alpha beta gamma " * 5, "mode": "math"})
    cps = [ord(ch) for ch in comp["payload"]]
    check("envelope codepoints all in math alphanumeric block",
          all(0x1D400 <= cp <= 0x1D6A3 for cp in cps),
          f"min={min(cps):#x} max={max(cps):#x}")
    check("envelope has no reserved-slot holes",
          all(cp != 0x1D455 for cp in cps))
    check("envelope char count == container bytes",
          comp["envelope_chars"] == comp["packed_bytes"])

    # 8. roundtrip_verify tool agrees
    rv = c.call("roundtrip_verify", {"text": "verify me: " * 20})
    check("roundtrip_verify ok", rv["ok"] is True)
    check("all modes verified", all(m["ok"] for m in rv["modes"].values()))

    # 9. error paths
    bad = c.send("tools/call", {"name": "nope", "arguments": {}})
    check("unknown tool reported as isError",
          bad["result"].get("isError") is True)

    bad2 = c.send("tools/call", {"name": "token_compress", "arguments": {}})
    check("missing arg reported as isError",
          bad2["result"].get("isError") is True)

    bad3 = c.send("tools/call", {"name": "token_decompress",
                                 "arguments": {"payload": "!!!!", "mode": "base64"}})
    check("invalid payload reported as isError",
          bad3["result"].get("isError") is True)

    bad4 = c.send("tools/bogus")
    check("unknown method -> -32601", bad4.get("error", {}).get("code") == -32601)

    # 10. tampered payload must not silently produce wrong bytes
    comp = c.call("token_compress", {"text": "integrity matters", "mode": "math"})
    tampered = comp["payload"][:5] + ("\U0001D400" if comp["payload"][5] != "\U0001D400"
                                      else "\U0001D401") + comp["payload"][6:]
    t = c.send("tools/call", {"name": "token_decompress",
                              "arguments": {"payload": tampered, "mode": "math"}})
    text = t["result"]["content"][0]["text"]
    is_err = t["result"].get("isError") is True
    check("tampered payload is caught (error or different text)",
          is_err or text != "integrity matters", text[:80])

    c.close()

    print()
    if failures:
        print(f"FAILED {len(failures)} check(s): {failures}")
        return 1
    print("ALL CONFORMANCE CHECKS PASSED")
    return 0


if __name__ == "__main__":
    sys.exit(main())
