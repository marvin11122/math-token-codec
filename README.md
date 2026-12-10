# math-token-codec

A standalone **MCP server** (Model Context Protocol) that losslessly compresses UTF-8
text and can render the result as a **Unicode Mathematical Alphanumeric** envelope.

No external dependencies. C++20. Single binary. JSON-RPC 2.0 over stdio.

```
raw bytes ──▶ LZ77 (hash chain + lazy parse) ──▶ adaptive binary range coder ──▶ container
                                                                                    │
                                            ┌───────────────────────────────────────┤
                                            ▼                                       ▼
                                   math envelope (U+)                      base64 / hex
```

## Build

```sh
g++ -std=c++20 -O2 -o math_token_mcp main.cpp
```

## Run

```sh
./math_token_mcp                    # serve MCP on stdio (default)
./math_token_mcp --self-test        # roundtrip + ratio suite
./math_token_mcp --bench FILE       # per-file report
./math_token_mcp --compress "text" math|base64|hex
./math_token_mcp --decompress "<payload>" math|base64|hex
./math_token_mcp --info             # codec description as JSON
./bench.sh FILE...                  # head-to-head vs gzip -9 / xz -9e / zstd -19
python3 test_mcp.py                 # MCP conformance + wire roundtrip tests
```

Register with opencode:

```sh
opencode mcp add math-token-codec --global -- /absolute/path/to/math_token_mcp
```

## MCP tools

| tool | purpose |
|---|---|
| `token_compress` | `{text, mode}` → payload + byte accounting + token estimate. Verifies roundtrip before returning. |
| `token_decompress` | `{payload, mode}` → original text. |
| `codec_info` | LZ parameters, entropy coder, exact alphabet, hole-avoidance policy. |
| `roundtrip_verify` | Compress/decompress/compare in all three modes. |

## The Unicode part, and why it is fussy

Unicode's mathematical alphanumeric families are **not uniformly filled**. The
"plain" families (italic, script, fraktur, double-struck) contain *reserved* slots,
because legacy letterlike codepoints already occupy those letters — for example
`U+210E ℎ` is italic small h, so `U+1D455` is reserved and renders as nothing.

The BOLD-ish families are complete. This codec therefore draws its 256-codepoint
alphabet **only from fully-assigned ranges**, so it can never emit a blank glyph:

| range | family | count |
|---|---|---|
| `U+1D400..1D433` | bold A-Z a-z | 52 |
| `U+1D434..1D44D` | italic capitals | 26 |
| `U+1D44E..1D454` | italic a-g | 7 |
| `U+1D456..1D467` | italic i-z (resumes after the `U+1D455` hole) | 18 |
| `U+1D468..1D49B` | bold italic A-Z a-z | 52 |
| `U+1D4D0..1D503` | bold script A-Z a-z | 52 |
| `U+1D5A0..1D5D0` | sans-serif A-Z, a-w | 49 |
| | **total** | **256** |

`static_assert` fails the build if the ranges ever stop summing to 256. The mapping
is bijective, so `from_math(to_math(x)) == x` for all inputs.

## Measured results

Ratios below are `compressed / original`; smaller is better. Reference compressors
run at maximum settings on identical bytes.

| file | raw | ours | gzip -9 | xz -9e | zstd -19 |
|---|---|---|---|---|---|
| HF_DESIGN_WORKFLOW.md | 15687 | 6318 | 6314 | **6072** | 6159 |
| BRAND.md | 19530 | **6779** | 6887 | 6488 | 6661 |
| main.cpp (107 KB) | 106874 | **23094** | 23375 | 20704 | 21243 |
| math_codec.hpp | 31745 | **7799** | 7845 | 7424 | 7500 |
| `/usr/bin/gzip` (binary) | 102200 | **47122** | 49929 | 43776 | 46881 |

Speed: 107 KB compress + decompress in **~22 ms**.

**Honest summary:** this beats `gzip -9` on 4 of 5 test files and loses to `xz -9e`
by roughly 4-10%. That is expected — LZMA adds optimal parsing and a much larger
model. No claim is made that this beats xz.

## What the "math mode" is and is not

The math envelope is a **transport/watermark layer, not an entropy win**. Every
container byte becomes a 4-byte UTF-8 codepoint, so the payload grows ~4x:

| mode | payload for a 76-byte string |
|---|---|
| base64 | 97 bytes |
| hex | 141 bytes |
| math | 281 bytes |

It exists for channels that mangle or strip ASCII, and for marking data as
unambiguously machine-generated. Use `base64` when you want the smallest JSON-safe
payload. Do not use `math` expecting a byte reduction — measured against the
heuristic token model below, it *increases* token counts (189 → 245 on the sample
in the conformance test). That is stated as a limitation, not a feature.

## Token counting is an estimate, not a tokenizer

`token_estimate` uses a documented heuristic:

```
word (ascii [A-Za-z0-9_]+) : 1 + (len-1)/4 tokens
other ascii char           : 0.25 tokens
non-ascii codepoint        : 2.5 tokens
```

Every response echoes the model string so the number can never be mistaken for a
measurement from a specific BPE vocabulary. There is no tiktoken/HF tokenizer
dependency here; if you need exact counts, run the text through the real tokenizer
for your model.

## Test status

- `./fuzz` — prefix sweep, repeated-byte sweep, 300 randomised trials, all under
  AddressSanitizer + UndefinedBehaviorSanitizer: clean.
- `python3 test_mcp.py` — initialize / ping / tools.list / tools.call / error codes /
  all three modes × 6 payload classes (including empty and single byte) /
  envelope-codepoint validation / tamper detection: **all checks pass**.
- `--self-test` — roundtrip verified per sample in every mode.

## Layout

```
math_codec.hpp   codec + Unicode alphabet + base64   (no dependencies)
json_lite.hpp    minimal RFC 8259 JSON               (no dependencies)
main.cpp         MCP server, tools, CLI, self-test
fuzz.cpp         sanitizer fuzz harness
test_mcp.py      MCP conformance tests
bench.sh         head-to-head vs gzip/xz/zstd
```
