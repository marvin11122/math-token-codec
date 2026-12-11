#!/usr/bin/env python3
"""One-shot loopback listener for the Google OAuth2 desktop flow.

Why this exists: our MCP server is stdio-only and cannot receive the browser
redirect. This helper listens once on http://127.0.0.1:8080/callback, catches
the ?code=... after you approve the consent screen, prints it, and exits.

Typical flow (server side):
  1. google_oauth {action:"authorize_url", client_id:"...",
                   redirect_uri:"http://127.0.0.1:8080/callback"}
  2. Run this script, then open the authorize_url in your browser.
  3. Approve. This script prints the code (and a ready exchange_code call).
  4. google_oauth {action:"exchange_code", code:"...", client_id:"...",
                   client_secret:"...", redirect_uri:"http://127.0.0.1:8080/callback"}

client_id / client_secret are read from flags or the environment variables
GOOGLE_CLIENT_ID / GOOGLE_CLIENT_SECRET. They are never written anywhere.
"""
import argparse
import json
import os
import sys
from http.server import BaseHTTPRequestHandler, HTTPServer
from urllib.parse import urlparse, parse_qs


def main():
    ap = argparse.ArgumentParser(description="Catch one Google OAuth2 loopback redirect.")
    ap.add_argument("--port", type=int, default=8080)
    ap.add_argument("--path", default="/callback")
    ap.add_argument("--host", default="127.0.0.1")
    ap.add_argument("--client-id", default=os.environ.get("GOOGLE_CLIENT_ID", ""))
    ap.add_argument("--client-secret", default=os.environ.get("GOOGLE_CLIENT_SECRET", ""))
    ap.add_argument("--label", default="default")
    ap.add_argument("--timeout", type=int, default=300, help="seconds to wait (default 300)")
    args = ap.parse_args()

    redirect_uri = f"http://{args.host}:{args.port}{args.path}"
    result = {}

    class Handler(BaseHTTPRequestHandler):
        def log_message(self, *a):
            pass

        def do_GET(self):
            u = urlparse(self.path)
            if u.path != args.path:
                self.send_response(404)
                self.send_header("Content-Length", "0")
                self.end_headers()
                return
            q = {k: v[0] for k, v in parse_qs(u.query).items()}
            result.update(q)
            body = (b"<html><head><title>math-token-codec</title></head><body>"
                    b"<h3>Authorization received.</h3>"
                    b"<p>You can close this tab and return to your agent.</p>"
                    b"</body></html>")
            self.send_response(200)
            self.send_header("Content-Type", "text/html")
            self.send_header("Content-Length", str(len(body)))
            self.end_headers()
            self.wfile.write(body)

    server = HTTPServer((args.host, args.port), Handler)
    server.timeout = args.timeout
    print(f"listening on {redirect_uri} (waiting up to {args.timeout}s, one shot)", file=sys.stderr)
    print("now open the authorize_url from google_oauth action=authorize_url", file=sys.stderr)
    server.handle_request()  # exactly one request that reaches us

    if "error" in result:
        print(f"ERROR from Google: {result['error']} {result.get('error_description', '')}")
        return 1
    code = result.get("code", "")
    if not code:
        print("no ?code= in the redirect - did the consent complete? run again.")
        return 1

    print(f"\nCODE={code}\n")
    if args.client_id and args.client_secret:
        call = {
            "action": "exchange_code",
            "label": args.label,
            "code": code,
            "client_id": args.client_id,
            "client_secret": args.client_secret,
            "redirect_uri": redirect_uri,
        }
        print("paste this into google_oauth:")
        print(json.dumps(call, indent=2))
    else:
        print("no --client-id/--client-secret given: pass the code to google_oauth")
        print('action=exchange_code with code, client_id, client_secret,')
        print(f'redirect_uri="{redirect_uri}" (must match authorize_url exactly)')
    return 0


if __name__ == "__main__":
    sys.exit(main())
