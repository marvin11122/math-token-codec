#!/usr/bin/env python3
"""Offline end-to-end test for http_request / google_oauth / google_api.

Spins a local HTTP server that mimics a paginated Google-style JSON API.
No Google account, no internet, no quota involved: everything below must
hold with the binary alone.
"""
import json
import subprocess
import sys
import threading
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
from urllib.parse import urlparse, parse_qs

BIN = "./math_token_mcp"
fails = []


def check(name, cond, extra=""):
    print(("  PASS  " if cond else "  FAIL  ") + name + (f"  [{extra}]" if extra and not cond else ""))
    if not cond:
        fails.append(name)


class Handler(BaseHTTPRequestHandler):
    hits = {}
    protocol_version = "HTTP/1.1"

    def log_message(self, *a):
        pass

    def _send(self, code, body, ctype="application/json"):
        b = body.encode() if isinstance(body, str) else body
        self.send_response(code)
        self.send_header("Content-Type", ctype)
        self.send_header("Content-Length", str(len(b)))
        self.end_headers()
        self.wfile.write(b)

    def do_GET(self):
        u = urlparse(self.path)
        q = parse_qs(u.query)
        type(self).hits[u.path] = type(self).hits.get(u.path, 0) + 1
        if u.path == "/get":
            self._send(200, json.dumps({"hello": "world", "n": 42}))
        elif u.path == "/big":
            big = json.dumps([{"id": i, "name": f"file-{i}", "mime": "application/pdf",
                               "padding": "x" * 40} for i in range(300)])
            self._send(200, big)
        elif u.path == "/drive/v3/files":
            if self.headers.get("Authorization") != "Bearer tok-test-1234567890":
                self._send(401, json.dumps({"error": {"message": "no auth"}}))
                return
            tok = q.get("pageToken", [""])[0]
            if tok == "p2":
                self._send(200, json.dumps({"files": [{"id": "4"}, {"id": "5"}]}))
            elif tok == "":
                self._send(200, json.dumps({"files": [{"id": "1"}, {"id": "2"}, {"id": "3"}],
                                            "nextPageToken": "p2"}))
            else:
                self._send(400, json.dumps({"error": {"message": "bad pageToken"}}))
        else:
            self._send(404, json.dumps({"error": "not found"}))

    def do_POST(self):
        u = urlparse(self.path)
        length = int(self.headers.get("Content-Length", 0))
        body = self.rfile.read(length).decode() if length else ""
        type(self).hits[u.path] = type(self).hits.get(u.path, 0) + 1
        if u.path == "/echo":
            self._send(200, json.dumps({"echo": body}))
        else:
            self._send(404, json.dumps({"error": "not found"}))


def main():
    server = ThreadingHTTPServer(("127.0.0.1", 0), Handler)
    port = server.server_address[1]
    threading.Thread(target=server.serve_forever, daemon=True).start()
    base = f"http://127.0.0.1:{port}"

    p = subprocess.Popen([BIN], stdin=subprocess.PIPE, stdout=subprocess.PIPE, text=True)
    seq = [0]

    def rpc(m):
        p.stdin.write(json.dumps(m) + "\n")
        p.stdin.flush()
        return json.loads(p.stdout.readline())

    def call(name, args):
        seq[0] += 1
        r = rpc({"jsonrpc": "2.0", "id": seq[0], "method": "tools/call",
                 "params": {"name": name, "arguments": args}})
        res = r["result"]
        if res.get("isError"):
            return {"_error": res["content"][0]["text"]}
        return json.loads(res["content"][0]["text"])

    rpc({"jsonrpc": "2.0", "id": 0, "method": "initialize",
         "params": {"protocolVersion": "2025-06-18", "capabilities": {}}})

    # tools/list exposes the new tools
    tl = rpc({"jsonrpc": "2.0", "id": 900, "method": "tools/list"})["result"]["tools"]
    names = {t["name"] for t in tl}
    check("http_request listed", "http_request" in names)
    check("google_oauth listed", "google_oauth" in names)
    check("google_api listed", "google_api" in names)
    check("cache_stats/clear listed", {"cache_stats", "cache_clear"} <= names)

    # 1. http_request: first call hits network, second is served from cache
    r1 = call("http_request", {"method": "GET", "url": base + "/get"})
    check("http_request ok", r1.get("ok") is True, str(r1)[:200])
    check("first call not cached", r1.get("cached") is False)
    check("small body inline", "world" in r1.get("body", ""))
    r2 = call("http_request", {"method": "GET", "url": base + "/get"})
    check("second call cached", r2.get("cached") is True)
    check("cache saved the network hit", Handler.hits.get("/get", 0) == 1,
          str(Handler.hits))

    # 2. large body: preview + handle, full body retrievable losslessly
    rb = call("http_request", {"method": "GET", "url": base + "/big"})
    check("big response stored, not inline", rb.get("stored") is True and "body" not in rb or rb.get("body", "") == "", str(rb)[:200])
    check("big response has handle+preview", bool(rb.get("handle")) and bool(rb.get("preview")))
    check("compression reported", rb.get("raw_bytes", 0) > rb.get("packed_bytes", 0) > 0)
    rd = call("token_decompress", {"handle": rb["handle"]})
    check("handle roundtrip is the full body", rd.get("text", "").endswith("]") and "file-299" in rd.get("text", ""))

    # 3. POST body through http_request
    rp = call("http_request", {"method": "POST", "url": base + "/echo",
                               "body": {"a": 1}, "cache": False})
    try:
        echoed = json.loads(json.loads(rp.get("body", "{}")).get("echo", "{}"))
    except Exception:
        echoed = {}
    check("POST json body echoed", echoed.get("a") == 1, str(rp)[:200])

    # 4. google_oauth: authorize_url offline, set_token, masked get_token
    ra = call("google_oauth", {"action": "authorize_url", "client_id": "cid123",
                               "redirect_uri": "http://127.0.0.1:8080/callback"})
    check("authorize_url built", "accounts.google.com" in ra.get("authorize_url", "") and "cid123" in ra.get("authorize_url", ""), str(ra)[:200])
    rs = call("google_oauth", {"action": "set_token", "label": "test",
                               "access_token": "tok-test-1234567890", "expires_in": 3600})
    check("set_token stored", rs.get("stored") is True)
    rg = call("google_oauth", {"action": "get_token", "label": "test"})
    check("get_token masked by default", "tok-test-1234567890" not in json.dumps(rg) and rg.get("access_token_masked", "").endswith("7890"), str(rg)[:200])
    rg2 = call("google_oauth", {"action": "get_token", "label": "test", "reveal": True})
    check("get_token reveal works", rg2.get("access_token") == "tok-test-1234567890")

    # 5. google_api: auth attached server-side, pagination aggregated
    r = call("google_api", {"endpoint": "/drive/v3/files", "base_url": base,
                            "label": "test", "auto_paginate": True})
    check("google_api ok", r.get("ok") is True, str(r)[:300])
    check("pages aggregated server-side", r.get("pages_fetched") == 2 and r.get("item_count") == 5, str(r)[:300])
    check("items inline when not stored", [i["id"] for i in r.get("items", [])] == ["1", "2", "3", "4", "5"])
    hits_before = Handler.hits.get("/drive/v3/files", 0)
    r = call("google_api", {"endpoint": "/drive/v3/files", "base_url": base,
                            "label": "test", "auto_paginate": True})
    check("repeat google_api call fully cached", r.get("cached_pages") == 2 and Handler.hits.get("/drive/v3/files", 0) == hits_before,
          f"cached_pages={r.get('cached_pages')} hits={Handler.hits.get('/drive/v3/files')}")

    # 6. google_api with store: handle + preview only
    r = call("google_api", {"endpoint": "/drive/v3/files", "base_url": base, "label": "test",
                            "auto_paginate": True, "store": True})
    check("store=true returns handle, no full items", bool(r.get("handle")) and len(r.get("preview_items", [])) == 3 and "items" not in r, str(r)[:300])
    rd = call("token_decompress", {"handle": r["handle"]})
    arr = json.loads(rd.get("text", "[]"))
    check("handle holds all 5 aggregated items", [i["id"] for i in arr] == ["1", "2", "3", "4", "5"])

    # 7. wrong/missing token is an error, not a silent failure
    r = call("google_api", {"endpoint": "/drive/v3/files", "base_url": base, "label": "nope"})
    check("missing token errors clearly", "no stored Google token" in r.get("_error", ""), str(r)[:200])

    # 8. cache_stats / cache_clear
    r = call("cache_stats", {})
    check("cache_stats sees entries + label", r.get("http_cache_entries", 0) >= 3 and "test" in r.get("google_token_labels", []), str(r)[:200])
    r = call("cache_clear", {"what": "http"})
    r = call("cache_stats", {})
    check("cache_clear http empties http cache only", r.get("http_cache_entries") == 0 and r.get("handle_store_entries", 0) >= 1, str(r)[:200])

    # 9. 404 surfaces as an error with the body snippet
    r = call("http_request", {"method": "GET", "url": base + "/missing"})
    check("404 reported as error", "404" in r.get("_error", ""), str(r)[:200])

    p.stdin.close()
    p.wait()
    server.shutdown()

    if fails:
        print(f"\nGOOGLE/HTTP TESTS FAILED ({len(fails)}): {fails}")
        sys.exit(1)
    print("\nGOOGLE/HTTP WIRE TESTS PASSED")


if __name__ == "__main__":
    main()
