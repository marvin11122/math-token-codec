// math_ir.hpp — Structural Math IR with shared-subexpression (DAG) encoding.
//
// DESIGN
//   Two encodings share one container ("MIR1"):
//
//   mode 0 (flat)       — token stream plus a whitespace-gap stream. Exact
//                         reproduction is true by construction, so it is always
//                         a safe fallback.
//
//   mode 1 (structural) — the token stream is parsed into a precedence-respecting
//                         AST. Each node records its token span [start,end) and
//                         its children, ordered by span start. A node is
//                         therefore a replayable fragment:
//
//                             emit(node):
//                               for pos in [start, end):
//                                 if a child begins at pos: emit(child); pos = child.end
//                                 else:                     emit token[pos]
//
//                         Emission walks the same positions the parser walked, so
//                         token order is reproduced exactly; the AST never has to
//                         remember how to re-print itself.
//
//   Hash-consing: a canonical node is position-independent — it holds only its
//   kind and an ordered item list (token text id, or child node id). Whitespace
//   is deliberately not part of the key, so identical structure with different
//   spacing collapses to one node. That is the shared-subexpression dictionary.
//
//   The encoder PARSES, ENCODES, DECODES and COMPARES against the input. If the
//   structural form does not reproduce the input byte-for-byte it silently emits
//   mode 0 instead. Losslessness is a verified property, not a hope.
//
// No dependencies beyond the C++20 standard library.

#pragma once

#include <cstddef>
#include <cstdint>
#include <cstring>
#include <map>
#include <stdexcept>
#include <string>
#include <vector>

namespace mir {

using u8  = std::uint8_t;
using u32 = std::uint32_t;
using u64 = std::uint64_t;

// ─────────────────────────────────────────────────────────────────────────────
// Tokens
// ─────────────────────────────────────────────────────────────────────────────

enum class TokKind : u8 {
    Num = 0,    // 123, 3.14, 1e-9
    Ident = 1,  // x, alpha, \frac, sin
    Op = 2,     // + - * / ^ _ = < > <= >= != -> %
    Punct = 3,  // ( ) [ ] { } , ;
    Other = 4,  // anything else, one character per token
};

struct Token {
    TokKind kind = TokKind::Other;
    std::string text;
};

inline bool is_digit(char c) { return c >= '0' && c <= '9'; }
inline bool is_alpha(char c) {
    return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || c == '_';
}
inline bool is_space(char c) {
    return c == ' ' || c == '\t' || c == '\n' || c == '\r';
}

// Lossless tokenisation: gaps[i] + tokens[i] ... + gaps[n] == input.
struct Tokenized {
    std::vector<Token> tokens;
    std::vector<std::string> gaps;   // gaps.size() == tokens.size() + 1
};

inline Tokenized tokenize(const std::string& s) {
    Tokenized t;
    std::string gap;
    std::size_t i = 0, n = s.size();

    auto flush = [&] {
        t.gaps.push_back(gap);
        gap.clear();
    };

    while (i < n) {
        const char c = s[i];

        if (is_space(c)) { gap.push_back(c); ++i; continue; }
        flush();

        if (is_digit(c) || (c == '.' && i + 1 < n && is_digit(s[i + 1]))) {
            std::size_t j = i;
            while (j < n && (is_digit(s[j]) || s[j] == '.')) ++j;
            if (j < n && (s[j] == 'e' || s[j] == 'E')) {
                std::size_t k = j + 1;
                if (k < n && (s[k] == '+' || s[k] == '-')) ++k;
                if (k < n && is_digit(s[k])) {
                    while (k < n && is_digit(s[k])) ++k;
                    j = k;
                }
            }
            t.tokens.push_back({TokKind::Num, s.substr(i, j - i)});
            i = j;
            continue;
        }

        if (is_alpha(c) || c == '\\') {
            std::size_t j = i;
            if (c == '\\') {
                ++j;
                while (j < n && is_alpha(s[j])) ++j;
                if (j == i + 1) ++j;   // lone backslash
            } else {
                while (j < n && (is_alpha(s[j]) || is_digit(s[j]))) ++j;
            }
            t.tokens.push_back({TokKind::Ident, s.substr(i, j - i)});
            i = j;
            continue;
        }

        if (i + 1 < n) {
            const std::string two = s.substr(i, 2);
            if (two == "<=" || two == ">=" || two == "!=" || two == "->" || two == "<-" ||
                two == "==" || two == "**" || two == "//") {
                t.tokens.push_back({TokKind::Op, two});
                i += 2;
                continue;
            }
        }

        const std::string one(1, c);
        if (std::string("+-*/^_%<>=!&|~:'").find(c) != std::string::npos)
            t.tokens.push_back({TokKind::Op, one});
        else if (std::string("()[]{},;").find(c) != std::string::npos)
            t.tokens.push_back({TokKind::Punct, one});
        else
            t.tokens.push_back({TokKind::Other, one});
        ++i;
    }

    t.gaps.push_back(gap);
    return t;
}

// ─────────────────────────────────────────────────────────────────────────────
// AST over token spans
// ─────────────────────────────────────────────────────────────────────────────

enum class NKind : u8 {
    Seq = 0,     // root sequence
    Leaf = 1,    // single token
    Bin = 2,     // left op right, or implicit product
    Un = 3,      // prefix op operand
    Call = 4,    // callee ( args )   — also \frac{a}{b}
    Group = 5,   // ( expr )
    Post = 6,    // operand op        — f', x!  (operator token after the operand)
};

struct Node {
    NKind kind = NKind::Leaf;
    u32 start = 0, end = 0;     // half-open token span
    std::vector<u32> kids;      // node ids, ascending by span start
};

// ─────────────────────────────────────────────────────────────────────────────
// String table
// ─────────────────────────────────────────────────────────────────────────────

class StringTable {
public:
    u32 intern(const std::string& s) {
        auto it = index_.find(s);
        if (it != index_.end()) return it->second;
        const u32 id = static_cast<u32>(items_.size());
        items_.push_back(s);
        index_.emplace(s, id);
        return id;
    }
    const std::string& at(u32 id) const { return items_[id]; }
    std::size_t size() const { return items_.size(); }
    const std::vector<std::string>& items() const { return items_; }

private:
    std::vector<std::string> items_;
    std::map<std::string, u32> index_;
};

// ─────────────────────────────────────────────────────────────────────────────
// Parser (precedence climbing)
// ─────────────────────────────────────────────────────────────────────────────

class Parser {
public:
    Parser(const std::vector<Token>& toks, StringTable& st) : t_(toks), st_(st) {}

    bool parse(std::vector<Node>& out_nodes, std::vector<u32>& roots) {
        nodes_.clear();
        roots.clear();
        pos_ = 0;
        failed_ = false;

        while (pos_ < t_.size()) {
            if (is_punct(";")) { ++pos_; continue; }
            const u32 id = parse_expr();
            if (failed_) return false;
            roots.push_back(id);
            if (pos_ < t_.size() && !is_punct(";")) return false;
        }
        out_nodes = std::move(nodes_);
        return !failed_;
    }

private:
    bool at_end() const { return pos_ >= t_.size(); }
    bool is_punct(const char* p) const {
        return !at_end() && t_[pos_].kind == TokKind::Punct && t_[pos_].text == p;
    }
    bool is_op(const char* o) const {
        return !at_end() && t_[pos_].kind == TokKind::Op && t_[pos_].text == o;
    }
    bool starts_primary() const {
        if (at_end()) return false;
        const TokKind k = t_[pos_].kind;
        if (k == TokKind::Num || k == TokKind::Ident || k == TokKind::Other) return true;
        return is_punct("(") || is_punct("[") || is_punct("{");
    }

    u32 add_node(NKind k, u32 s, u32 e, std::vector<u32> kids) {
        const u32 id = static_cast<u32>(nodes_.size());
        nodes_.push_back(Node{k, s, e, std::move(kids)});
        return id;
    }

    u32 parse_expr() { return parse_rel(); }

    u32 parse_rel() {
        u32 lhs = parse_add();
        if (failed_) return lhs;
        while (!at_end() && t_[pos_].kind == TokKind::Op) {
            const std::string& o = t_[pos_].text;
            if (o != "=" && o != "<" && o != ">" && o != "<=" && o != ">=" &&
                o != "!=" && o != "->" && o != "<-" && o != "==")
                break;
            ++pos_;
            const u32 rhs = parse_add();
            if (failed_) return lhs;
            lhs = add_node(NKind::Bin, nodes_[lhs].start, nodes_[rhs].end, {lhs, rhs});
        }
        return lhs;
    }

    u32 parse_add() {
        u32 lhs = parse_mul();
        if (failed_) return lhs;
        while (!at_end() && (is_op("+") || is_op("-"))) {
            ++pos_;
            const u32 rhs = parse_mul();
            if (failed_) return lhs;
            lhs = add_node(NKind::Bin, nodes_[lhs].start, nodes_[rhs].end, {lhs, rhs});
        }
        return lhs;
    }

    u32 parse_mul() {
        u32 lhs = parse_unary();
        if (failed_) return lhs;
        while (!at_end()) {
            if (is_op("*") || is_op("/") || is_op("%") || is_op("//")) {
                ++pos_;
                const u32 rhs = parse_unary();
                if (failed_) return lhs;
                lhs = add_node(NKind::Bin, nodes_[lhs].start, nodes_[rhs].end, {lhs, rhs});
                continue;
            }
            // implicit multiplication: "2 \pi r", "\int f(x) dx"
            if (starts_primary()) {
                const u32 rhs = parse_unary();
                if (failed_) return lhs;
                lhs = add_node(NKind::Bin, nodes_[lhs].start, nodes_[rhs].end, {lhs, rhs});
                continue;
            }
            break;
        }
        return lhs;
    }

    u32 parse_unary() {
        if (!at_end() && (is_op("-") || is_op("+") || is_op("~") || is_op("!"))) {
            const u32 s = static_cast<u32>(pos_);
            ++pos_;
            const u32 operand = parse_unary();
            if (failed_) return operand;
            return add_node(NKind::Un, s, nodes_[operand].end, {operand});
        }
        return parse_power();
    }

    u32 parse_power() {
        u32 base = parse_postfix();
        if (failed_) return base;
        if (!at_end() && is_op("^")) {
            ++pos_;
            const u32 exponent = parse_unary();   // right associative
            if (failed_) return base;
            return add_node(NKind::Bin, nodes_[base].start, nodes_[exponent].end, {base, exponent});
        }
        return base;
    }

    u32 parse_postfix() {
        u32 base = parse_primary();
        if (failed_) return base;
        while (!at_end()) {
            // postfix prime or factorial: f', f'', n!
            if (is_op("'") || is_op("!")) {
                ++pos_;
                base = add_node(NKind::Post, nodes_[base].start,
                                static_cast<u32>(pos_), {base});
                continue;
            }
            if (is_op("_")) {
                ++pos_;
                const u32 sub = parse_postfix();
                if (failed_) return base;
                base = add_node(NKind::Bin, nodes_[base].start, nodes_[sub].end, {base, sub});
                continue;
            }
            if (is_punct("(") || is_punct("[") || is_punct("{")) {
                const char close = t_[pos_].text == "(" ? ')' : (t_[pos_].text == "[" ? ']' : '}');
                ++pos_;
                std::vector<u32> kids;
                if (!(at_end() || (t_[pos_].kind == TokKind::Punct && t_[pos_].text[0] == close))) {
                    while (true) {
                        kids.push_back(parse_expr());
                        if (failed_) return base;
                        if (!at_end() && t_[pos_].kind == TokKind::Punct && t_[pos_].text == ",") {
                            ++pos_;
                            continue;
                        }
                        break;
                    }
                }
                if (at_end() || !(t_[pos_].kind == TokKind::Punct && t_[pos_].text[0] == close)) {
                    failed_ = true;
                    return base;
                }
                ++pos_;

                std::vector<u32> all;
                all.reserve(kids.size() + 1);
                all.push_back(base);
                for (u32 k : kids) all.push_back(k);
                base = add_node(NKind::Call, nodes_[base].start, static_cast<u32>(pos_), std::move(all));
                continue;
            }
            break;
        }
        return base;
    }

    u32 parse_primary() {
        if (at_end()) { failed_ = true; return 0; }
        const std::size_t s = pos_;

        if (t_[pos_].kind == TokKind::Num || t_[pos_].kind == TokKind::Ident ||
            t_[pos_].kind == TokKind::Other) {
            ++pos_;
            return add_node(NKind::Leaf, static_cast<u32>(s), static_cast<u32>(pos_), {});
        }

        if (is_punct("(") || is_punct("[") || is_punct("{")) {
            const char close = t_[pos_].text == "(" ? ')' : (t_[pos_].text == "[" ? ']' : '}');
            ++pos_;
            const u32 inner = parse_expr();
            if (failed_) return inner;
            if (at_end() || !(t_[pos_].kind == TokKind::Punct && t_[pos_].text[0] == close)) {
                failed_ = true;
                return inner;
            }
            ++pos_;
            return add_node(NKind::Group, static_cast<u32>(s), static_cast<u32>(pos_), {inner});
        }

        failed_ = true;
        return 0;
    }

    const std::vector<Token>& t_;
    StringTable& st_;
    std::vector<Node> nodes_;
    std::size_t pos_ = 0;
    bool failed_ = false;
};

// ─────────────────────────────────────────────────────────────────────────────
// Byte helpers
// ─────────────────────────────────────────────────────────────────────────────

namespace detail {

inline void put_varint(std::vector<u8>& out, u64 v) {
    do {
        u8 b = static_cast<u8>(v & 0x7F);
        v >>= 7;
        if (v) b |= 0x80;
        out.push_back(b);
    } while (v);
}

inline bool get_varint(const std::vector<u8>& in, std::size_t& i, u64& v) {
    v = 0;
    int shift = 0;
    while (i < in.size()) {
        const u8 b = in[i++];
        v |= static_cast<u64>(b & 0x7F) << shift;
        if ((b & 0x80) == 0) return true;
        shift += 7;
        if (shift > 63) return false;
    }
    return false;
}

// item encoding: token -> text_id*2, child -> child_id*2+1
inline u64 item_token(u32 text_id) { return static_cast<u64>(text_id) << 1; }
inline u64 item_child(u32 cid)     { return (static_cast<u64>(cid) << 1) | 1ull; }
inline bool item_is_child(u64 it)  { return (it & 1ull) != 0ull; }

struct CNode {
    NKind kind = NKind::Leaf;
    std::vector<u64> items;
};

inline constexpr int kMaxDepth = 2048;

inline void emit_node(u32 cid, const std::vector<CNode>& cn, std::vector<u32>& text_ids, int depth) {
    if (depth > kMaxDepth) throw std::runtime_error("IR: node depth exceeded");
    if (cid >= cn.size()) throw std::runtime_error("IR: node id out of range");
    for (u64 it : cn[cid].items) {
        if (item_is_child(it)) emit_node(static_cast<u32>((it - 1) >> 1), cn, text_ids, depth + 1);
        else text_ids.push_back(static_cast<u32>(it >> 1));
    }
}

} // namespace detail

// ─────────────────────────────────────────────────────────────────────────────
// DAG builder (shared-subexpression dictionary)
// ─────────────────────────────────────────────────────────────────────────────

class DagBuilder {
public:
    DagBuilder(const std::vector<Token>& toks, StringTable& st) : t_(&toks), st_(st) {}

    bool build(const std::vector<Node>& nodes, const std::vector<u32>& roots,
               std::vector<detail::CNode>& out, std::vector<u32>& out_roots) {
        nodes_ = &nodes;
        out.clear();
        out_roots.clear();
        cid_.assign(nodes.size(), 0xFFFFFFFFu);
        for (u32 r : roots) {
            u32 cid = 0;
            if (!canon(r, out, cid, 0)) return false;
            out_roots.push_back(cid);
        }
        return true;
    }

    // Batch mode: `out` and dict_ persist across documents, so structurally
    // identical subtrees appearing in different documents resolve to the same
    // node id. Per-document position is irrelevant to the key, which is exactly
    // why the sharing works across documents and not just within one.
    bool add_doc(const std::vector<Token>& toks, const std::vector<Node>& nodes,
                 const std::vector<u32>& roots,
                 std::vector<detail::CNode>& out, std::vector<u32>& out_roots) {
        t_ = &toks;
        nodes_ = &nodes;
        out_roots.clear();
        cid_.assign(nodes.size(), 0xFFFFFFFFu);
        for (u32 r : roots) {
            u32 cid = 0;
            if (!canon(r, out, cid, 0)) return false;
            out_roots.push_back(cid);
        }
        return true;
    }

private:
    bool canon(u32 id, std::vector<detail::CNode>& out, u32& cid_out, int depth) {
        if (depth > detail::kMaxDepth) return false;
        if (id >= nodes_->size()) return false;
        if (cid_[id] != 0xFFFFFFFFu) { cid_out = cid_[id]; return true; }

        const Node& n = (*nodes_)[id];

        std::vector<u64> items;
        items.reserve(n.kids.size() * 2 + 4);

        std::size_t kid = 0;
        for (u32 pos = n.start; pos < n.end; ++pos) {
            if (kid < n.kids.size() && (*nodes_)[n.kids[kid]].start == pos) {
                u32 child_cid = 0;
                if (!canon(n.kids[kid], out, child_cid, depth + 1)) return false;
                items.push_back(detail::item_child(child_cid));
                pos = (*nodes_)[n.kids[kid]].end - 1;
                ++kid;
            } else {
                items.push_back(detail::item_token(st_.intern((*t_)[pos].text)));
            }
        }
        if (kid != n.kids.size()) return false;   // span/child mismatch

        std::vector<u64> key;
        key.reserve(items.size() + 1);
        key.push_back(static_cast<u64>(n.kind));
        key.insert(key.end(), items.begin(), items.end());

        auto it = dict_.find(key);
        if (it != dict_.end()) { cid_[id] = it->second; cid_out = it->second; return true; }

        const u32 cid = static_cast<u32>(out.size());
        out.push_back(detail::CNode{n.kind, items});
        dict_.emplace(std::move(key), cid);
        cid_[id] = cid;
        cid_out = cid;
        return true;
    }

    const std::vector<Token>* t_ = nullptr;
    StringTable& st_;
    const std::vector<Node>* nodes_ = nullptr;
    std::vector<u32> cid_;
    std::map<std::vector<u64>, u32> dict_;
};

// ─────────────────────────────────────────────────────────────────────────────
// Public API
// ─────────────────────────────────────────────────────────────────────────────

struct IrImage {
    std::vector<u8> bytes;
    bool structural = false;
    std::size_t token_count = 0;
    std::size_t unique_nodes = 0;
    std::size_t node_refs = 0;
    std::size_t flat_bytes = 0;        // size of the flat candidate
    std::size_t structural_bytes = 0;  // size of the structural candidate (0 if none)
    std::size_t fallback_bytes = 0;    // input bytes that needed the flat form
};

std::string ir_decode(const std::vector<u8>& in);

inline IrImage ir_encode(const std::string& text) {
    IrImage img;
    const Tokenized tk = tokenize(text);

    StringTable table;
    std::vector<u32> tok_text;
    tok_text.reserve(tk.tokens.size());
    for (const Token& t : tk.tokens) tok_text.push_back(table.intern(t.text));

    std::vector<u32> gap_ids;
    gap_ids.reserve(tk.gaps.size());
    for (const std::string& g : tk.gaps) gap_ids.push_back(table.intern(g));

    std::vector<detail::CNode> cnodes;
    std::vector<u32> roots;
    bool structural = false;

    if (!tk.tokens.empty()) {
        Parser parser(tk.tokens, table);
        std::vector<Node> nodes;
        std::vector<u32> proots;
        if (parser.parse(nodes, proots)) {
            DagBuilder db(tk.tokens, table);
            std::vector<detail::CNode> built;
            std::vector<u32> croot;
            if (db.build(nodes, proots, built, croot)) {
                cnodes = std::move(built);
                roots = std::move(croot);
                structural = true;
            }
        }
    }

    auto serialize = [&](bool use_structural) {
        std::vector<u8> b;
        b.reserve(text.size() + 64);
        b.insert(b.end(), {'M', 'I', 'R', '1'});
        b.push_back(use_structural ? 1 : 0);

        detail::put_varint(b, table.size());
        for (const std::string& s : table.items()) {
            detail::put_varint(b, s.size());
            b.insert(b.end(), s.begin(), s.end());
        }

        if (use_structural) {
            detail::put_varint(b, cnodes.size());
            for (const auto& n : cnodes) {
                b.push_back(static_cast<u8>(n.kind));
                detail::put_varint(b, n.items.size());
                for (u64 it : n.items) detail::put_varint(b, it);
            }
            detail::put_varint(b, roots.size());
            for (u32 r : roots) detail::put_varint(b, r);
        } else {
            detail::put_varint(b, tok_text.size());
            for (u32 id : tok_text) detail::put_varint(b, id);
        }

        detail::put_varint(b, gap_ids.size());
        for (u32 id : gap_ids) detail::put_varint(b, id);
        return b;
    };

    // Both candidates are built, verified, and the SMALLER one wins. Structural
    // encoding is not automatically preferred: for a single short expression the
    // node table costs more than the token list it replaces, and pretending
    // otherwise would ship a worse codec.
    std::vector<u8> flat = serialize(false);
    if (ir_decode(flat) != text)
        throw std::runtime_error("IR: flat encoding failed verification");

    img.flat_bytes = flat.size();
    img.token_count = tk.tokens.size();

    if (structural) {
        std::vector<u8> cand = serialize(true);
        bool verified = false;
        try {
            verified = (ir_decode(cand) == text);
        } catch (...) {
            verified = false;
        }
        if (verified) {
            img.structural_bytes = cand.size();
            if (cand.size() < flat.size()) {
                img.bytes = std::move(cand);
                img.structural = true;
                img.unique_nodes = cnodes.size();
                std::size_t refs = 0;
                for (const auto& n : cnodes) refs += n.items.size();
                img.node_refs = refs;
                return img;
            }
        }
    }

    img.bytes = std::move(flat);
    img.structural = false;
    img.fallback_bytes = text.size();
    return img;
}

inline std::string ir_decode(const std::vector<u8>& in) {
    if (in.size() < 5) throw std::runtime_error("IR: truncated");
    if (std::memcmp(in.data(), "MIR1", 4) != 0) throw std::runtime_error("IR: bad magic");

    std::size_t i = 4;
    const u8 mode = in[i++];

    u64 n_strings = 0;
    if (!detail::get_varint(in, i, n_strings)) throw std::runtime_error("IR: bad table");
    if (n_strings > (1ull << 24)) throw std::runtime_error("IR: table too large");

    std::vector<std::string> strings;
    strings.reserve(static_cast<std::size_t>(n_strings));
    for (u64 k = 0; k < n_strings; ++k) {
        u64 len = 0;
        if (!detail::get_varint(in, i, len)) throw std::runtime_error("IR: bad string length");
        if (i + len > in.size()) throw std::runtime_error("IR: string overruns buffer");
        strings.emplace_back(reinterpret_cast<const char*>(in.data() + i),
                             static_cast<std::size_t>(len));
        i += static_cast<std::size_t>(len);
    }

    auto at = [&](u32 id) -> const std::string& {
        if (id >= strings.size()) throw std::runtime_error("IR: string id out of range");
        return strings[id];
    };

    std::vector<u32> text_ids;

    if (mode == 1) {
        u64 n_nodes = 0;
        if (!detail::get_varint(in, i, n_nodes)) throw std::runtime_error("IR: bad node count");
        if (n_nodes > (1ull << 22)) throw std::runtime_error("IR: too many nodes");

        std::vector<detail::CNode> cn(static_cast<std::size_t>(n_nodes));
        for (u64 k = 0; k < n_nodes; ++k) {
            if (i >= in.size()) throw std::runtime_error("IR: truncated node");
            cn[k].kind = static_cast<NKind>(in[i++]);
            u64 n_items = 0;
            if (!detail::get_varint(in, i, n_items)) throw std::runtime_error("IR: bad item count");
            if (n_items > (1ull << 22)) throw std::runtime_error("IR: item count");
            cn[k].items.reserve(static_cast<std::size_t>(n_items));
            for (u64 m = 0; m < n_items; ++m) {
                u64 it = 0;
                if (!detail::get_varint(in, i, it)) throw std::runtime_error("IR: bad item");
                cn[k].items.push_back(it);
            }
        }

        u64 n_roots = 0;
        if (!detail::get_varint(in, i, n_roots)) throw std::runtime_error("IR: bad root count");
        std::vector<u32> roots;
        roots.reserve(static_cast<std::size_t>(n_roots));
        for (u64 k = 0; k < n_roots; ++k) {
            u64 r = 0;
            if (!detail::get_varint(in, i, r)) throw std::runtime_error("IR: bad root");
            if (r >= cn.size()) throw std::runtime_error("IR: root out of range");
            roots.push_back(static_cast<u32>(r));
        }
        for (u32 r : roots) detail::emit_node(r, cn, text_ids, 0);
    } else if (mode == 0) {
        u64 n_tok = 0;
        if (!detail::get_varint(in, i, n_tok)) throw std::runtime_error("IR: bad token count");
        if (n_tok > (1ull << 30)) throw std::runtime_error("IR: token count");
        text_ids.reserve(static_cast<std::size_t>(n_tok));
        for (u64 k = 0; k < n_tok; ++k) {
            u64 id = 0;
            if (!detail::get_varint(in, i, id)) throw std::runtime_error("IR: bad token id");
            text_ids.push_back(static_cast<u32>(id));
        }
    } else {
        throw std::runtime_error("IR: unknown mode");
    }

    u64 n_gaps = 0;
    if (!detail::get_varint(in, i, n_gaps)) throw std::runtime_error("IR: bad gap count");
    std::vector<u32> gap_ids;
    gap_ids.reserve(static_cast<std::size_t>(n_gaps));
    for (u64 k = 0; k < n_gaps; ++k) {
        u64 id = 0;
        if (!detail::get_varint(in, i, id)) throw std::runtime_error("IR: bad gap id");
        gap_ids.push_back(static_cast<u32>(id));
    }

    std::string out;
    out.reserve(text_ids.size() * 4 + 16);
    for (std::size_t k = 0; k < text_ids.size(); ++k) {
        if (k < gap_ids.size()) out += at(gap_ids[k]);
        out += at(text_ids[k]);
    }
    if (!gap_ids.empty()) out += at(gap_ids.back());
    return out;
}

// ─────────────────────────────────────────────────────────────────────────────
// Batch API — shared-subexpression dictionary across documents
//
// Single-document structural encoding rarely pays: a node table is overhead
// against one expression. Across a batch of related formulas it pays enormously,
// because the same subtree appears in many documents and is stored once.
// This is the measured win documented in the benchmark, not an assumption.
// ─────────────────────────────────────────────────────────────────────────────

struct BatchImage {
    std::vector<u8> bytes;
    bool structural = false;
    std::size_t docs = 0;
    std::size_t total_tokens = 0;
    std::size_t unique_nodes = 0;
    std::size_t node_refs = 0;
    std::size_t flat_bytes = 0;
    std::size_t structural_bytes = 0;
};

std::vector<std::string> ir_decode_batch(const std::vector<u8>& in);

inline BatchImage ir_encode_batch(const std::vector<std::string>& texts) {
    BatchImage img;
    img.docs = texts.size();

    StringTable table;
    std::vector<Tokenized> tks;
    tks.reserve(texts.size());
    std::vector<std::vector<u32>> tok_text(texts.size());
    std::vector<std::vector<u32>> gap_ids(texts.size());

    for (std::size_t k = 0; k < texts.size(); ++k) {
        tks.push_back(tokenize(texts[k]));
        tok_text[k].reserve(tks[k].tokens.size());
        for (const Token& t : tks[k].tokens) tok_text[k].push_back(table.intern(t.text));
        gap_ids[k].reserve(tks[k].gaps.size());
        for (const std::string& g : tks[k].gaps) gap_ids[k].push_back(table.intern(g));
        img.total_tokens += tks[k].tokens.size();
    }

    std::vector<detail::CNode> cnodes;
    std::vector<std::vector<u32>> roots(texts.size());
    std::vector<bool> doc_struct(texts.size(), false);
    bool any_structural = false;

    {
        // one builder, one dictionary, many documents
        static const std::vector<Token> kEmptyTokens;
        DagBuilder db(tks.empty() ? kEmptyTokens : tks[0].tokens, table);
        for (std::size_t k = 0; k < texts.size(); ++k) {
            if (tks[k].tokens.empty()) continue;
            Parser parser(tks[k].tokens, table);
            std::vector<Node> nodes;
            std::vector<u32> proots;
            // A document that does not parse falls back to its flat form; it must
            // not drag the rest of the batch down with it.
            if (!parser.parse(nodes, proots)) continue;
            std::vector<u32> croot;
            if (!db.add_doc(tks[k].tokens, nodes, proots, cnodes, croot)) continue;
            roots[k] = std::move(croot);
            doc_struct[k] = true;
            any_structural = true;
        }
    }

    auto serialize_batch = [&](bool use_structural) {
        std::vector<u8> b;
        std::size_t budget = 64;
        for (const std::string& t : texts) budget += t.size();
        b.reserve(budget);
        b.insert(b.end(), {'M', 'I', 'R', '1'});
        b.push_back(use_structural ? 2 : 3);

        detail::put_varint(b, table.size());
        for (const std::string& s : table.items()) {
            detail::put_varint(b, s.size());
            b.insert(b.end(), s.begin(), s.end());
        }

        if (use_structural) {
            detail::put_varint(b, cnodes.size());
            for (const auto& n : cnodes) {
                b.push_back(static_cast<u8>(n.kind));
                detail::put_varint(b, n.items.size());
                for (u64 it : n.items) detail::put_varint(b, it);
            }
        }

        detail::put_varint(b, texts.size());
        for (std::size_t k = 0; k < texts.size(); ++k) {
            const bool ds = use_structural && doc_struct[k];
            if (use_structural) b.push_back(ds ? 1 : 0);   // per-document representation
            if (ds) {
                detail::put_varint(b, roots[k].size());
                for (u32 r : roots[k]) detail::put_varint(b, r);
            } else {
                detail::put_varint(b, tok_text[k].size());
                for (u32 id : tok_text[k]) detail::put_varint(b, id);
            }
            detail::put_varint(b, gap_ids[k].size());
            for (u32 id : gap_ids[k]) detail::put_varint(b, id);
        }
        return b;
    };

    std::vector<u8> flat = serialize_batch(false);
    img.flat_bytes = flat.size();

    std::vector<u8> chosen = flat;
    bool chose_structural = false;
    if (any_structural) {
        std::vector<u8> cand = serialize_batch(true);
        bool verified = false;
        try {
            verified = (ir_decode_batch(cand) == texts);
        } catch (...) {
            verified = false;
        }
        if (verified) {
            img.structural_bytes = cand.size();
            if (cand.size() < flat.size()) { chosen = std::move(cand); chose_structural = true; }
        }
    }

    // final safety net: whatever we emit must decode back to the exact input
    if (ir_decode_batch(chosen) != texts)
        throw std::runtime_error("IR: batch encoding failed verification");

    img.bytes = std::move(chosen);
    img.structural = chose_structural;
    img.unique_nodes = cnodes.size();
    std::size_t refs = 0;
    for (const auto& n : cnodes) refs += n.items.size();
    img.node_refs = refs;
    return img;
}

inline std::vector<std::string> ir_decode_batch(const std::vector<u8>& in) {
    if (in.size() < 5) throw std::runtime_error("IR: truncated");
    if (std::memcmp(in.data(), "MIR1", 4) != 0) throw std::runtime_error("IR: bad magic");

    std::size_t i = 4;
    const u8 mode = in[i++];
    if (mode != 2 && mode != 3) throw std::runtime_error("IR: not a batch container");

    u64 n_strings = 0;
    if (!detail::get_varint(in, i, n_strings)) throw std::runtime_error("IR: bad table");
    if (n_strings > (1ull << 24)) throw std::runtime_error("IR: table too large");

    std::vector<std::string> strings;
    strings.reserve(static_cast<std::size_t>(n_strings));
    for (u64 k = 0; k < n_strings; ++k) {
        u64 len = 0;
        if (!detail::get_varint(in, i, len)) throw std::runtime_error("IR: bad string length");
        if (i + len > in.size()) throw std::runtime_error("IR: string overruns buffer");
        strings.emplace_back(reinterpret_cast<const char*>(in.data() + i),
                             static_cast<std::size_t>(len));
        i += static_cast<std::size_t>(len);
    }

    auto at = [&](u32 id) -> const std::string& {
        if (id >= strings.size()) throw std::runtime_error("IR: string id out of range");
        return strings[id];
    };

    std::vector<detail::CNode> cn;
    if (mode == 2) {
        u64 n_nodes = 0;
        if (!detail::get_varint(in, i, n_nodes)) throw std::runtime_error("IR: bad node count");
        if (n_nodes > (1ull << 22)) throw std::runtime_error("IR: too many nodes");
        cn.resize(static_cast<std::size_t>(n_nodes));
        for (u64 k = 0; k < n_nodes; ++k) {
            if (i >= in.size()) throw std::runtime_error("IR: truncated node");
            cn[k].kind = static_cast<NKind>(in[i++]);
            u64 n_items = 0;
            if (!detail::get_varint(in, i, n_items)) throw std::runtime_error("IR: bad item count");
            if (n_items > (1ull << 22)) throw std::runtime_error("IR: item count");
            cn[k].items.reserve(static_cast<std::size_t>(n_items));
            for (u64 m = 0; m < n_items; ++m) {
                u64 it = 0;
                if (!detail::get_varint(in, i, it)) throw std::runtime_error("IR: bad item");
                cn[k].items.push_back(it);
            }
        }
    }

    u64 n_docs = 0;
    if (!detail::get_varint(in, i, n_docs)) throw std::runtime_error("IR: bad doc count");
    if (n_docs > (1ull << 22)) throw std::runtime_error("IR: too many documents");

    std::vector<std::string> out;
    out.reserve(static_cast<std::size_t>(n_docs));

    for (u64 d = 0; d < n_docs; ++d) {
        std::vector<u32> text_ids;

        const u8 doc_flag = (mode == 2) ? (i < in.size() ? in[i++] : 0) : 0;
        if (mode == 2 && doc_flag == 0) {
            u64 n_tok = 0;
            if (!detail::get_varint(in, i, n_tok)) throw std::runtime_error("IR: bad token count");
            if (n_tok > (1ull << 30)) throw std::runtime_error("IR: token count");
            text_ids.reserve(static_cast<std::size_t>(n_tok));
            for (u64 k = 0; k < n_tok; ++k) {
                u64 id = 0;
                if (!detail::get_varint(in, i, id)) throw std::runtime_error("IR: bad token id");
                text_ids.push_back(static_cast<u32>(id));
            }
        } else if (mode == 2) {
            u64 n_roots = 0;
            if (!detail::get_varint(in, i, n_roots)) throw std::runtime_error("IR: bad roots");
            for (u64 k = 0; k < n_roots; ++k) {
                u64 r = 0;
                if (!detail::get_varint(in, i, r)) throw std::runtime_error("IR: bad root");
                if (r >= cn.size()) throw std::runtime_error("IR: root out of range");
                detail::emit_node(static_cast<u32>(r), cn, text_ids, 0);
            }
        } else {
            u64 n_tok = 0;
            if (!detail::get_varint(in, i, n_tok)) throw std::runtime_error("IR: bad token count");
            if (n_tok > (1ull << 30)) throw std::runtime_error("IR: token count");
            text_ids.reserve(static_cast<std::size_t>(n_tok));
            for (u64 k = 0; k < n_tok; ++k) {
                u64 id = 0;
                if (!detail::get_varint(in, i, id)) throw std::runtime_error("IR: bad token id");
                text_ids.push_back(static_cast<u32>(id));
            }
        }

        u64 n_gaps = 0;
        if (!detail::get_varint(in, i, n_gaps)) throw std::runtime_error("IR: bad gap count");
        if (n_gaps != text_ids.size() + 1)
            throw std::runtime_error("IR: gap count does not match token count");

        std::vector<u32> gap_ids;
        gap_ids.reserve(static_cast<std::size_t>(n_gaps));
        for (u64 k = 0; k < n_gaps; ++k) {
            u64 id = 0;
            if (!detail::get_varint(in, i, id)) throw std::runtime_error("IR: bad gap id");
            gap_ids.push_back(static_cast<u32>(id));
        }

        std::string doc;
        for (std::size_t k = 0; k < text_ids.size(); ++k) {
            doc += at(gap_ids[k]);
            doc += at(text_ids[k]);
        }
        doc += at(gap_ids.back());
        out.push_back(std::move(doc));
    }

    return out;
}

} // namespace mir
