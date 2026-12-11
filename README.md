# math-token-codec

A standalone **MCP server** (Model Context Protocol) that losslessly compresses UTF-8
text, plus a structural IR, a streaming container, and a Rust FFI adapter. No
third-party dependencies: C++20 for the core, Rust for the adapter, stdio JSON-RPC 2.0
on the wire.

```
raw bytes ──▶ LZ77 (hash chain + lazy parse) ──▶ adaptive binary range coder ──▶ MTH1
                                                        │
     text ──▶ tokenise ──▶ AST ──▶ hash-consed DAG ──▶ MIR1 (structural IR)
                                                        │
     stream ──▶ fixed blocks, each one MTH1 ───────────▶ MTS1 (bounded memory)
                                                        │
                                        ┌───────────────┴───────────────┐
                                        ▼                               ▼
                               math / pua / hybrid                 base64 / hex
```

## Build

```sh
g++ -std=c++20 -O2 -o math_token_mcp main.cpp -lssl -lcrypto   # server + CLI (needs OpenSSL; httplib.h is vendored)
g++ -std=c++20 -O1 -g -fsanitize=address,undefined -o fuzz fuzz.cpp
g++ -std=c++20 -O2 -I. -o test_stream test_stream.cpp
g++ -std=c++20 -O1 -g -fsanitize=address,undefined -I. -o test_encoding test_encoding.cpp  # strict UTF-8/JSON adversarial tests
./build_rust.sh                                    # C ABI + cargo test
```

## Run

```sh
./math_token_mcp                    # serve MCP on stdio
./math_token_mcp --self-test        # roundtrip + ratio suite
./math_token_mcp --bench FILE       # per-file report
./math_token_mcp --compress "text" math|pua|hybrid|base64|hex
./math_token_mcp --decompress "<payload>" <mode>
./math_token_mcp --info             # codec description as JSON
./bench.sh FILE...                  # vs gzip -9 / xz -9e / zstd -19
python3 test_mcp.py                 # MCP conformance
python3 test_ir.py                  # IR tools over the wire
python3 bench_tokens.py             # real BPE token counts (needs tiktoken)
```

Register with opencode:

```sh
opencode mcp add math-token-codec --global -- /absolute/path/to/math_token_mcp
```

## MCP tools

| tool | purpose |
|---|---|
| `token_compress` | `{text, mode}` → payload + byte accounting + token estimate. Roundtrip verified before returning. |
| `token_decompress` | `{payload, mode}` → original text. |
| `codec_info` | LZ parameters, entropy coder, alphabet, IR and stream containers. |
| `roundtrip_verify` | compress/decompress/compare in every envelope mode. |
| `ir_compress` | one or more documents → structural DAG container, optionally LZ-packed. Reports both candidates and which won. |
| `ir_decompress` | inverse of `ir_compress`. |
| `stream_compress` | block-framed streaming compression, memory bounded by block size. |
| `stream_decompress` | inverse; rejects truncated or corrupt streams. |
| `http_request` | generic HTTP client (TLS via vendored httplib + OpenSSL) with a compressed server-side response cache. Repeat calls cost no network. Bodies > 4 KB return preview + handle instead of flooding the context. |
| `google_oauth` | server-side Google OAuth2 token store by label: `authorize_url` → `exchange_code`, or `set_token` for a token obtained elsewhere. Auto-refresh; the model never needs to see the access token. |
| `google_api` | call any Google API (`/drive/v3/files`, `/gmail/v1/...`, `/youtube/v3/...`) with the stored token attached. `auto_paginate` aggregates all pages **server-side** into one list; `store=true` keeps even that out of the context (handle + preview). Responses are cache-backed, so re-asking costs no quota. |
| `cache_stats` | sizes of HTTP cache / handle store / stored token labels. |
| `cache_clear` | clear `http`, `handles`, `tokens`, or `all`. |

### Using the Google API heavily without bleeding tokens or quota

1. One-time: `google_oauth {action:"authorize_url", client_id, redirect_uri:"http://127.0.0.1:8080/callback"}` → approve in browser → `google_oauth {action:"exchange_code", code, client_id, client_secret, redirect_uri}`. (Or paste a token from the OAuth2 playground via `set_token`.) Tokens live in server memory only; the `client_secret` is never echoed back.

#### Getting your own Google OAuth client (2 minutes, free)

Real Google calls require **your own** OAuth client — that's Google's rule, not ours:

1. https://console.cloud.google.com → create/select a project.
2. **APIs & Services → Library**: enable what you need (e.g. Drive API, Gmail API, YouTube Data API v3).
3. **APIs & Services → OAuth consent screen**: External → fill name/support email → add your own email as a test user.
4. **APIs & Services → Credentials → Create credentials → OAuth client ID → Desktop app**. Copy `client_id` and `client_secret`. Treat the secret like a password; never commit it.
5. Loopback redirect used across this whole flow: `http://127.0.0.1:8080/callback` (desktop clients accept loopback redirects; pass the identical string to `authorize_url` and `exchange_code`).

Fastest path without a client of your own: https://developers.google.com/oauthplayground → pick scopes → Exchange for tokens → copy the access token into `google_oauth {action:"set_token", access_token:…}`. It expires after ~1 h, but proves the whole pipeline immediately.

The browser redirect lands on `127.0.0.1`, which the stdio MCP server cannot receive — use the vendored one-shot listener for step 1→2:

```sh
python3 oauth_callback.py --client-id "$GOOGLE_CLIENT_ID" --client-secret "$GOOGLE_CLIENT_SECRET"
# prints the ?code= and a ready-to-paste exchange_code call
```
2. Then just call e.g. `google_api {endpoint:"/drive/v3/files", auto_paginate:true, max_pages:20, store:true, query:{q:"mimeType='application/pdf'", fields:"files(id,name,mimeType)", pageSize:100}}`. The server flips through every page, caches each response compressed, and hands back a handle plus 3 preview items. Asking again is a cache hit — **zero Google requests**.
3. `fields=` partial responses are the cheapest lever of all: ask Google only for the keys you need.

Limits, honestly: cache, handles and tokens are process-local (gone on restart), TLS verification is on, and non-JSON endpoints (file downloads/exports) go through `http_request`.

## The Unicode part, and why it is fussy

Unicode's mathematical alphanumeric families are **not uniformly filled**. The "plain"
families contain reserved slots because legacy letterlike codepoints already occupy those
letters — `U+210E ℎ` *is* italic small h, so `U+1D455` is reserved and renders blank.

This codec draws its 256-codepoint alphabet only from fully-assigned ranges, with a
`static_assert` that fails the build if the counts stop summing to 256:

| range | family | count |
|---|---|---|
| `U+1D400..1D433` | bold A-Z a-z | 52 |
| `U+1D434..1D44D` | italic capitals | 26 |
| `U+1D44E..1D454` | italic a-g | 7 |
| `U+1D456..1D467` | italic i-z (resumes after the hole) | 18 |
| `U+1D468..1D49B` | bold italic A-Z a-z | 52 |
| `U+1D4D0..1D503` | bold script A-Z a-z | 52 |
| `U+1D5A0..1D5D0` | sans-serif A-Z, a-w | 49 |
| | **total** | **256** |

Three envelopes are available:

| mode | codepoints | UTF-8 per byte | note |
|---|---|---|---|
| `math` | `U+1D400`.. | 4 | readable mathematical alphanumerics |
| `pua` | `U+E000..E0FF` | 3 | BMP Private Use Area, no collision, no glyph |
| `hybrid` | bold math for `[A-Za-z0-9]`, PUA otherwise | 3–4 | readable where possible |
| `base64` | ASCII | 1.33 | smallest JSON-safe payload |
| `hex` | ASCII | 2 | diagnostic |

All are bijective. `fuzz.cpp` proves this for all 256 byte values in all three UTF-8
alphabets, and proves that a foreign codepoint is rejected rather than mapped.

## Measured results

### Classic file benchmark

Ratios are `compressed / original`; smaller is better. Reference compressors at maximum
settings on identical bytes.

| file | raw | ours | gzip -9 | xz -9e | zstd -19 |
|---|---|---|---|---|---|
| HF_DESIGN_WORKFLOW.md | 15687 | 6318 | 6314 | **6072** | 6159 |
| BRAND.md | 19530 | **6779** | 6887 | 6488 | 6661 |
| main.cpp (107 KB) | 106874 | **23094** | 23375 | 20704 | 21243 |
| math_codec.hpp | 31745 | **7799** | 7845 | 7424 | 7500 |
| `/usr/bin/gzip` (binary) | 102200 | **47122** | 49929 | 43776 | 46881 |

Beats `gzip -9` on 4 of 5 files, **loses to `xz -9e` by roughly 4–10 %**. That is
expected — LZMA adds optimal parsing and a far larger model. No claim is made that this
beats xz.

Speed: 107 KB compress + decompress in ~22 ms.

### Real BPE tokens (not the heuristic)

`bench_tokens.py` calls the server over the wire and counts the actual payload tokens with
`tiktoken` (`cl100k_base`, `o200k_base`). Corpus: 64 related quadratic formulas.

| representation | payload bytes | `cl100k_base` tokens | `o200k_base` tokens |
|---|---|---|---|
| raw text | 1920 | 1134 | 1134 |
| LZ + base64 | 215 | **208** | **199** |
| IR (base64, unpacked) | 2554 | 1853 | 1728 |
| IR + LZ (base64) | 223 | 211 | 200 |

Two things follow, and both contradict a comfortable story:

1. **The LZ payload is a 5.7× token reduction.** Quoting raw formulas to a model costs
   1134 tokens; quoting the payload costs ~200.
2. **The structural IR does not improve on that.** Base64 of an IR container is
   token-expensive, and the IR container is *larger* than the text it describes.

### Structural IR vs plain LZ, in bytes

| corpus | plain LZ | IR | IR + LZ | verdict |
|---|---|---|---|---|
| 64 formulas, 64 KiB window | **220** | 2554 | 703 | IR+LZ loses by 69 % |
| 2400 docs, structured filler | **29106** | 295858 | 36633 | loses by 26 % |
| 1600 docs, incompressible filler > 32 KiB | **85585** | 214837 | 89312 | loses by 4.2 % |

Even the one regime where a global dictionary *must* have an advantage — identical blocks
separated by more than the 32 KiB LZ window — the IR loses, because its per-token and
per-gap overhead is larger than the repetition it saves.

`ir_compress` therefore **builds both candidates, verifies both, and emits the smaller
one**, with `chosen` reporting which. Measured cost of the selector: 1 byte plus the
framing, and it always picks `plain-lz` on the corpora above. The structural layer is
retained because it is the substrate for semantic work and because the selector makes it
provably non-harmful — **not** because it compresses better, which it does not.

### Streaming ratio penalty

13982 bytes of prose, whole-buffer vs block-framed:

| block size | streamed | whole-buffer | penalty |
|---|---|---|---|
| 1024 | 2045 | 868 | +135.6 % |
| 4096 | 1165 | 868 | +34.2 % |
| 65536 | 880 | 868 | +1.4 % |

Small blocks bound decoder memory tightly and cost ratio. The table is the trade, not an
excuse.

## Token counting

`token_estimate` in the server is a documented heuristic and is labelled
`heuristic_v1`. Every response echoes the model string. It is not a tokenizer:

```
ascii word [A-Za-z0-9_]  : 1 + (len-1)/4 tokens
other ascii char         : 0.25 tokens
non-ascii codepoint      : 2.5 tokens
```

For real counts use `bench_tokens.py`, which measures actual payloads with `tiktoken`.

## Proof-driven validation

`fuzz.cpp`, built with AddressSanitizer + UndefinedBehaviorSanitizer, checks properties
rather than examples:

- **P1** LZ roundtrip over 300 lengths + 200 random inputs.
- **P2** envelope bijection for all 256 bytes in `math`, `pua`, `hybrid`.
- **P3** every emitted codepoint decodes to its byte; foreign codepoints are rejected.
- **P4** IR roundtrip for samples and 150 random formula token strings, including inputs
  where the structural candidate is rejected and the flat fallback is used.
- **P5** batch IR roundtrip for random document sets; duplicating one document 32 times
  does not grow the DAG node table (shared-subexpression property).
- **P6** determinism: two encodes of the same input are byte-identical.
- **P7** streaming: arbitrary chunk sizes, including one byte at a time, decode to the
  same bytes as one-shot.
- **P8** truncation is never reported complete; corrupted streams are detected
  (39/40 random single-byte flips; the miss lands in the header's block-size field, which
  does not affect decoded bytes).
- **P9** no length prefix of a random input crashes or mismatches.

Current output: `ALL PROPERTIES HOLD`.

Additional suites:

- `python3 test_mcp.py` — initialize / ping / tools.list / tools.call / error codes /
  all envelope modes × six payload classes / tamper detection: all pass.
- `python3 test_ir.py` — IR tools over the real stdio wire, all modes, `pack` on and off.
- `./test_stream` — stream invariants and the measured ratio penalty.
- `./build_rust.sh` — 8 Rust tests against the C++ static library, including truncation
  and corruption handling.

## Rust FFI adapter

`capi.cpp` exposes a C ABI (`mlc_compress`, `mlc_decompress`, `mlc_stream_compress`,
`mlc_stream_decompress`, `mlc_free`, `mlc_version`). No C++ exception crosses the
boundary; every entry point maps failures to status codes and only writes output pointers
on success.

`rust/` wraps it with checked safe functions returning `Result<Vec<u8>, CodecError>`.
`build.rs` emits link directives only, so the crate has **no third-party dependencies**
and builds offline:

```sh
./build_rust.sh        # g++ → libmlc.a → cargo build → cargo test
```

## Layout

```
math_codec.hpp    LZ77 + range coder + envelopes + base64
json_lite.hpp     minimal RFC 8259 JSON
math_ir.hpp       tokeniser, parser, hash-consed DAG, MIR1 container
stream_codec.hpp  MTS1 block framing, incremental encoder/decoder
main.cpp          MCP server, tools, CLI, self-test
capi.cpp          C ABI for FFI
fuzz.cpp          property harness (ASan/UBSan)
test_stream.cpp   streaming invariants
test_mcp.py       MCP conformance
test_ir.py        IR wire tests
bench_tokens.py   real BPE measurement
build_rust.sh     FFI build + Rust tests
rust/             safe Rust bindings
```

## What this does not do

- It does not beat xz, and it is not claimed to.
- The structural IR does not beat plain LZ on any corpus measured here.
- The math envelope expands bytes ~4×; it is a transport/watermark layer, not a
  compression win.
- `token_estimate` is a heuristic; real counts come from `bench_tokens.py`.
- Exact AST roundtrip preserves syntax, not algebraic equivalence. `a*x^2` and
  `x*x*a` are different trees, correctly.

## License

MIT — see `LICENSE`.
