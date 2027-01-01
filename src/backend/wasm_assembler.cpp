#include "base/float_parse.h"
#include "backend/wasm_assembler.h"

#include "base/chars.h"
#include "base/failure.h"
#include "base/numbers.h"
#include "base/text.h"

#include <bit>
#include <charconv>
#include <cstdint>
#include <deque>
#include <limits>
#include <optional>
#include <span>
#include <unordered_map>
#include <utility>
#include <vector>

namespace azora {

namespace {

// -- S-expressions ---------------------------------------------------------------------

enum class NodeKind : uint8_t {
    Atom,  // a keyword, `$name`, number or other bare token
    Str,   // a string literal, as the bytes it denotes
    List,
};

struct Node {
    NodeKind kind = NodeKind::Atom;
    int32_t line = 0;
    /** An atom's text, or a string's bytes. */
    std::string text;
    std::vector<const Node*> items;
};

using Items = std::span<const Node* const>;

/** [items] without its first [count]. */
Items drop(Items items, size_t count) { return count >= items.size() ? Items() : items.subspan(count); }

const Node* itemAt(Items items, size_t index) { return index < items.size() ? items[index] : nullptr; }

/** [node] when it is an atom, a string or a list; none otherwise, or for no node. */
const Node* asAtom(const Node* node) { return node && node->kind == NodeKind::Atom ? node : nullptr; }
const Node* asStr(const Node* node) { return node && node->kind == NodeKind::Str ? node : nullptr; }
const Node* asList(const Node* node) { return node && node->kind == NodeKind::List ? node : nullptr; }

/** The text of [node]'s leading atom; none when it is no list or starts with none. */
const std::string* headOf(const Node* node) {
    const Node* list = asList(node);
    const Node* first = list ? asAtom(itemAt(list->items, 0)) : nullptr;
    return first ? &first->text : nullptr;
}

bool headIs(const Node* node, std::string_view word) {
    const std::string* head = headOf(node);
    return head && *head == word;
}

std::string headText(const Node& node) {
    const std::string* head = headOf(&node);
    return head ? *head : "null";
}

/** The leading `$name` of [items]; none when they start with something else. */
const std::string* leadingName(Items items) {
    const Node* first = asAtom(itemAt(items, 0));
    return first && startsWith(first->text, "$") ? &first->text : nullptr;
}

/** True for a `(result …)`, `(type …)` or `(param …)` list, what a block or call type is made of. */
bool isSignaturePart(const Node* node) { return headIs(node, "result") || headIs(node, "type") || headIs(node, "param"); }

[[noreturn]] void failAt(int32_t line, const std::string& message) {
    throw WasmAssemblyError{"line " + str(line) + ": " + message};
}

[[noreturn]] void fail(const Node& node, const std::string& message) { failAt(node.line, message); }

/** The first of [choices] that names something, or a failure at [node]. */
const Node& required(const Node* found, const Node& at, const char* message) {
    if (found == nullptr) fail(at, message);
    return *found;
}

// -- Bytes -----------------------------------------------------------------------------

struct ByteSink {
    std::string data;

    size_t size() const { return data.size(); }
    void byte(int32_t b) { data += (char)(unsigned char)b; }
    void bytes(std::string_view b) { data.append(b); }

    void u32(int64_t value) {
        if (value < 0) failArgument("u32 " + str((long long)value));
        do {
            int32_t b = (int32_t)(value & 0x7F);
            value >>= 7;
            if (value != 0) b |= 0x80;
            byte(b);
        } while (value != 0);
    }
    void u32(int32_t value) { u32((int64_t)(uint32_t)value); }
    void count(size_t value) { u32((int32_t)value); }

    void s64(int64_t value) {
        while (true) {
            int32_t b = (int32_t)(value & 0x7F);
            value >>= 7;
            bool done = (value == 0 && (b & 0x40) == 0) || (value == -1 && (b & 0x40) != 0);
            byte(done ? b : b | 0x80);
            if (done) return;
        }
    }

    void name(std::string_view text) {
        std::string utf8 = utf8BytesReplacingLoneSurrogates(text);
        count(utf8.size());
        bytes(utf8);
    }

    void section(int32_t id, const ByteSink& body) {
        byte(id);
        count(body.size());
        bytes(body.data);
    }
};

/** Writes [code] as UTF-8; a surrogate takes three bytes. */
void writeCodePoint(ByteSink& out, int32_t code) {
    if (code < 0x80) {
        out.byte(code);
    } else if (code < 0x800) {
        out.byte(0xC0 | (code >> 6));
        out.byte(0x80 | (code & 0x3F));
    } else if (code < 0x10000) {
        out.byte(0xE0 | (code >> 12));
        out.byte(0x80 | ((code >> 6) & 0x3F));
        out.byte(0x80 | (code & 0x3F));
    } else {
        out.byte(0xF0 | (code >> 18));
        out.byte(0x80 | ((code >> 12) & 0x3F));
        out.byte(0x80 | ((code >> 6) & 0x3F));
        out.byte(0x80 | (code & 0x3F));
    }
}

// -- Reading the text ------------------------------------------------------------------

struct Reader {
    std::u16string s;
    std::deque<Node>& nodes;
    size_t i = 0;
    int32_t line = 1;

    Reader(std::string_view text, std::deque<Node>& nodes) : s(units(text)), nodes(nodes) {}

    const Node* document() {
        skip();
        const Node* root = node();
        skip();
        if (i < s.size()) failHere("unexpected text after the module");
        return root;
    }

    [[noreturn]] void failHere(const std::string& message) { failAt(line, message); }

    /** The unit at [index], or 0 past the end. */
    char16_t at(size_t index) const { return index < s.size() ? s[index] : u'\0'; }

    void skip() {
        while (i < s.size()) {
            char16_t c = s[i];
            if (c == u'\n') {
                line++;
                i++;
            } else if (isWhitespace(c)) {
                i++;
            } else if (c == u';' && at(i + 1) == u';') {
                while (i < s.size() && s[i] != u'\n') i++;
            } else if (c == u'(' && at(i + 1) == u';') {
                blockComment();
            } else {
                return;
            }
        }
    }

    void blockComment() {
        int32_t depth = 0;
        while (i < s.size()) {
            if (s[i] == u'(' && at(i + 1) == u';') {
                depth++;
                i += 2;
            } else if (s[i] == u';' && at(i + 1) == u')') {
                depth--;
                i += 2;
                if (depth == 0) return;
            } else {
                if (s[i] == u'\n') line++;
                i++;
            }
        }
        failHere("unterminated block comment");
    }

    Node& newNode(NodeKind kind, int32_t at) {
        nodes.push_back(Node{kind, at, {}, {}});
        return nodes.back();
    }

    const Node* node() {
        skip();
        if (i >= s.size()) failHere("unexpected end of text");
        int32_t opened = line;
        switch (s[i]) {
        case u'(': {
            i++;
            std::vector<const Node*> items;
            while (true) {
                skip();
                if (i >= s.size()) failHere("missing ')' for the list opened on line " + str(opened));
                if (s[i] == u')') {
                    i++;
                    break;
                }
                items.push_back(node());
            }
            Node& list = newNode(NodeKind::List, opened);
            list.items = std::move(items);
            return &list;
        }
        case u')': failHere("unexpected ')'");
        case u';': failHere("unexpected ';'");
        case u'"': return string();
        default: {
            size_t start = i;
            while (i < s.size() && !isWhitespace(s[i]) && s[i] != u'(' && s[i] != u')' && s[i] != u'"' && s[i] != u';') i++;
            Node& atom = newNode(NodeKind::Atom, opened);
            atom.text = encodeUtf8(std::u16string_view(s).substr(start, i - start));
            return &atom;
        }
        }
    }

    static bool isHex(char16_t c) {
        return (c >= u'0' && c <= u'9') || (c >= u'a' && c <= u'f') || (c >= u'A' && c <= u'F');
    }

    const Node* string() {
        int32_t opened = line;
        i++;  // opening quote
        ByteSink out;
        while (true) {
            if (i >= s.size()) failHere("unterminated string");
            char16_t c = s[i];
            if (c == u'"') {
                i++;
                Node& text = newNode(NodeKind::Str, opened);
                text.text = std::move(out.data);
                return &text;
            }
            if (c == u'\\') {
                escape(out);
                continue;
            }
            if (c == u'\n') line++;
            // Text outside an escape is UTF-8: one code point at a time.
            int32_t code = c;
            if (c >= 0xD800 && c <= 0xDBFF && i + 1 < s.size()) {
                code = ((c - 0xD800) << 10) + (s[i + 1] - 0xDC00) + 0x10000;
                i++;
            }
            writeCodePoint(out, code);
            i++;
        }
    }

    /** Writes the bytes of the escape at the cursor, which moves past it. */
    void escape(ByteSink& out) {
        if (i + 1 >= s.size()) failHere("unterminated string");
        char16_t e = s[i + 1];
        int32_t simple = e == u'n' ? 0x0A : e == u't' ? 0x09 : e == u'r' ? 0x0D : e == u'\\' || e == u'\'' || e == u'"' ? e : -1;
        if (simple >= 0) {
            out.byte(simple);
            i += 2;
        } else if (e == u'u') {
            if (at(i + 2) != u'{') failHere("expected '{' after \\u");
            size_t close = s.find(u'}', i + 3);
            if (close == std::u16string::npos) failHere("unterminated \\u{…}");
            std::string digits = replaceAll(encodeUtf8(std::u16string_view(s).substr(i + 3, close - i - 3)), "_", "");
            std::optional<int32_t> code = toIntOrNull(digits, 16);
            if (!code) failHere("bad \\u{…} escape");
            writeCodePoint(out, *code);
            i = close + 1;
        } else if (isHex(e) && isHex(at(i + 2))) {
            out.byte(digitValue(e, 16) * 16 + digitValue(s[i + 2], 16));
            i += 3;
        } else {
            failHere("unknown string escape '\\" + encodeUtf8(std::u16string_view(&e, 1)) + "'");
        }
    }
};

// -- Types -----------------------------------------------------------------------------

std::optional<int32_t> valueTypeCode(std::string_view name) {
    if (name == "i32") return 0x7F;
    if (name == "i64") return 0x7E;
    if (name == "f32") return 0x7D;
    if (name == "f64") return 0x7C;
    if (name == "v128") return 0x7B;
    if (name == "funcref") return 0x70;
    if (name == "externref") return 0x6F;
    return std::nullopt;
}

struct FuncType {
    std::vector<int32_t> params;
    std::vector<int32_t> results;
    bool operator==(const FuncType&) const = default;
};

// -- Instructions ----------------------------------------------------------------------

/** How an instruction's immediates are written after its opcode. */
enum class Imm : uint8_t {
    None, Local, Global, Func, Label, Mem, MemoryIndex, I32, I64, F32, F64, Lane, V128, Shuffle, BulkCopy, BulkFill, Data, Select, BrTable,
    CallIndirect,
};

/** An opcode: [prefix] (0 for a single-byte one) then [code], and its natural alignment for a memory access. */
struct Op {
    int32_t code = 0;
    Imm imm = Imm::None;
    int32_t prefix = 0;
    int32_t align = 0;
};

std::unordered_map<std::string_view, Op> buildOps() {
    std::unordered_map<std::string_view, Op> ops = {
        {"unreachable", {0x00}}, {"nop", {0x01}},
        {"br", {0x0C, Imm::Label}}, {"br_if", {0x0D, Imm::Label}}, {"br_table", {0x0E, Imm::BrTable}},
        {"return", {0x0F}}, {"call", {0x10, Imm::Func}}, {"call_indirect", {0x11, Imm::CallIndirect}},
        {"drop", {0x1A}}, {"select", {0x1B, Imm::Select}},
        {"local.get", {0x20, Imm::Local}}, {"local.set", {0x21, Imm::Local}}, {"local.tee", {0x22, Imm::Local}},
        {"global.get", {0x23, Imm::Global}}, {"global.set", {0x24, Imm::Global}},
        {"memory.size", {0x3F, Imm::MemoryIndex}}, {"memory.grow", {0x40, Imm::MemoryIndex}},
        {"i32.const", {0x41, Imm::I32}}, {"i64.const", {0x42, Imm::I64}},
        {"f32.const", {0x43, Imm::F32}}, {"f64.const", {0x44, Imm::F64}},
        {"memory.init", {8, Imm::Data, 0xFC}}, {"data.drop", {9, Imm::Data, 0xFC}},
        {"memory.copy", {10, Imm::BulkCopy, 0xFC}}, {"memory.fill", {11, Imm::BulkFill, 0xFC}},
        // SIMD: the vector loads and stores, constants, splats and lane access.
        {"v128.load", {0, Imm::Mem, 0xFD, 4}}, {"v128.store", {11, Imm::Mem, 0xFD, 4}}, {"v128.const", {12, Imm::V128, 0xFD}},
        {"v128.not", {77, Imm::None, 0xFD}}, {"v128.and", {78, Imm::None, 0xFD}}, {"v128.andnot", {79, Imm::None, 0xFD}},
        {"v128.or", {80, Imm::None, 0xFD}}, {"v128.xor", {81, Imm::None, 0xFD}}, {"v128.any_true", {83, Imm::None, 0xFD}},
        {"i64x2.eq", {214, Imm::None, 0xFD}}, {"i64x2.ne", {215, Imm::None, 0xFD}},
        // 1 when both 64-bit lanes are nonzero: with `i64x2.eq`, whether two 128-bit integers are equal.
        {"i64x2.all_true", {195, Imm::None, 0xFD}},
    };
    static constexpr std::pair<std::string_view, int32_t> memory[] = {
        {"i32.load", 2}, {"i64.load", 3}, {"f32.load", 2}, {"f64.load", 3},
        {"i32.load8_s", 0}, {"i32.load8_u", 0}, {"i32.load16_s", 1}, {"i32.load16_u", 1},
        {"i64.load8_s", 0}, {"i64.load8_u", 0}, {"i64.load16_s", 1}, {"i64.load16_u", 1}, {"i64.load32_s", 2}, {"i64.load32_u", 2},
        {"i32.store", 2}, {"i64.store", 3}, {"f32.store", 2}, {"f64.store", 3},
        {"i32.store8", 0}, {"i32.store16", 1}, {"i64.store8", 0}, {"i64.store16", 1}, {"i64.store32", 2},
    };
    int32_t code = 0x28;
    for (const auto& [name, align] : memory) ops[name] = Op{code++, Imm::Mem, 0, align};
    static constexpr std::string_view plain[] = {
        "i32.eqz", "i32.eq", "i32.ne", "i32.lt_s", "i32.lt_u", "i32.gt_s", "i32.gt_u", "i32.le_s", "i32.le_u", "i32.ge_s", "i32.ge_u",
        "i64.eqz", "i64.eq", "i64.ne", "i64.lt_s", "i64.lt_u", "i64.gt_s", "i64.gt_u", "i64.le_s", "i64.le_u", "i64.ge_s", "i64.ge_u",
        "f32.eq", "f32.ne", "f32.lt", "f32.gt", "f32.le", "f32.ge",
        "f64.eq", "f64.ne", "f64.lt", "f64.gt", "f64.le", "f64.ge",
        "i32.clz", "i32.ctz", "i32.popcnt", "i32.add", "i32.sub", "i32.mul", "i32.div_s", "i32.div_u", "i32.rem_s", "i32.rem_u",
        "i32.and", "i32.or", "i32.xor", "i32.shl", "i32.shr_s", "i32.shr_u", "i32.rotl", "i32.rotr",
        "i64.clz", "i64.ctz", "i64.popcnt", "i64.add", "i64.sub", "i64.mul", "i64.div_s", "i64.div_u", "i64.rem_s", "i64.rem_u",
        "i64.and", "i64.or", "i64.xor", "i64.shl", "i64.shr_s", "i64.shr_u", "i64.rotl", "i64.rotr",
        "f32.abs", "f32.neg", "f32.ceil", "f32.floor", "f32.trunc", "f32.nearest", "f32.sqrt",
        "f32.add", "f32.sub", "f32.mul", "f32.div", "f32.min", "f32.max", "f32.copysign",
        "f64.abs", "f64.neg", "f64.ceil", "f64.floor", "f64.trunc", "f64.nearest", "f64.sqrt",
        "f64.add", "f64.sub", "f64.mul", "f64.div", "f64.min", "f64.max", "f64.copysign",
        "i32.wrap_i64", "i32.trunc_f32_s", "i32.trunc_f32_u", "i32.trunc_f64_s", "i32.trunc_f64_u",
        "i64.extend_i32_s", "i64.extend_i32_u", "i64.trunc_f32_s", "i64.trunc_f32_u", "i64.trunc_f64_s", "i64.trunc_f64_u",
        "f32.convert_i32_s", "f32.convert_i32_u", "f32.convert_i64_s", "f32.convert_i64_u", "f32.demote_f64",
        "f64.convert_i32_s", "f64.convert_i32_u", "f64.convert_i64_s", "f64.convert_i64_u", "f64.promote_f32",
        "i32.reinterpret_f32", "i64.reinterpret_f64", "f32.reinterpret_i32", "f64.reinterpret_i64",
        "i32.extend8_s", "i32.extend16_s", "i64.extend8_s", "i64.extend16_s", "i64.extend32_s",
    };
    code = 0x45;
    for (std::string_view name : plain) ops[name] = Op{code++};
    static constexpr std::string_view saturating[] = {
        "i32.trunc_sat_f32_s", "i32.trunc_sat_f32_u", "i32.trunc_sat_f64_s", "i32.trunc_sat_f64_u",
        "i64.trunc_sat_f32_s", "i64.trunc_sat_f32_u", "i64.trunc_sat_f64_s", "i64.trunc_sat_f64_u",
    };
    code = 0;
    for (std::string_view name : saturating) ops[name] = Op{code++, Imm::None, 0xFC};
    static constexpr std::string_view splats[] = {"i8x16.splat", "i16x8.splat", "i32x4.splat", "i64x2.splat", "f32x4.splat", "f64x2.splat"};
    code = 15;
    for (std::string_view name : splats) ops[name] = Op{code++, Imm::None, 0xFD};
    static constexpr std::string_view lanes[] = {
        "i8x16.extract_lane_s", "i8x16.extract_lane_u", "i8x16.replace_lane",
        "i16x8.extract_lane_s", "i16x8.extract_lane_u", "i16x8.replace_lane",
        "i32x4.extract_lane", "i32x4.replace_lane", "i64x2.extract_lane", "i64x2.replace_lane",
        "f32x4.extract_lane", "f32x4.replace_lane", "f64x2.extract_lane", "f64x2.replace_lane",
    };
    code = 21;
    for (std::string_view name : lanes) ops[name] = Op{code++, Imm::Lane, 0xFD};
    ops["i8x16.shuffle"] = Op{13, Imm::Shuffle, 0xFD};
    // The rest of the SIMD operations, each at its own code (an empty name skips one the proposal leaves unassigned).
    static constexpr std::pair<int32_t, std::string_view> simd[] = {
        {14, "i8x16.swizzle"},
        {35, "i8x16.eq"}, {36, "i8x16.ne"}, {37, "i8x16.lt_s"}, {38, "i8x16.lt_u"}, {39, "i8x16.gt_s"}, {40, "i8x16.gt_u"},
        {41, "i8x16.le_s"}, {42, "i8x16.le_u"}, {43, "i8x16.ge_s"}, {44, "i8x16.ge_u"},
        {45, "i16x8.eq"}, {46, "i16x8.ne"}, {47, "i16x8.lt_s"}, {48, "i16x8.lt_u"}, {49, "i16x8.gt_s"}, {50, "i16x8.gt_u"},
        {51, "i16x8.le_s"}, {52, "i16x8.le_u"}, {53, "i16x8.ge_s"}, {54, "i16x8.ge_u"},
        {55, "i32x4.eq"}, {56, "i32x4.ne"}, {57, "i32x4.lt_s"}, {58, "i32x4.lt_u"}, {59, "i32x4.gt_s"}, {60, "i32x4.gt_u"},
        {61, "i32x4.le_s"}, {62, "i32x4.le_u"}, {63, "i32x4.ge_s"}, {64, "i32x4.ge_u"},
        {65, "f32x4.eq"}, {66, "f32x4.ne"}, {67, "f32x4.lt"}, {68, "f32x4.gt"}, {69, "f32x4.le"}, {70, "f32x4.ge"},
        {71, "f64x2.eq"}, {72, "f64x2.ne"}, {73, "f64x2.lt"}, {74, "f64x2.gt"}, {75, "f64x2.le"}, {76, "f64x2.ge"},
        {82, "v128.bitselect"},
        {96, "i8x16.abs"}, {97, "i8x16.neg"}, {99, "i8x16.all_true"}, {100, "i8x16.bitmask"},
        {103, "f32x4.ceil"}, {104, "f32x4.floor"}, {105, "f32x4.trunc"}, {106, "f32x4.nearest"},
        {107, "i8x16.shl"}, {108, "i8x16.shr_s"}, {109, "i8x16.shr_u"}, {110, "i8x16.add"}, {113, "i8x16.sub"},
        {116, "f64x2.ceil"}, {117, "f64x2.floor"},
        {118, "i8x16.min_s"}, {119, "i8x16.min_u"}, {120, "i8x16.max_s"}, {121, "i8x16.max_u"},
        {122, "f64x2.trunc"},
        {128, "i16x8.abs"}, {129, "i16x8.neg"}, {131, "i16x8.all_true"}, {132, "i16x8.bitmask"},
        {139, "i16x8.shl"}, {140, "i16x8.shr_s"}, {141, "i16x8.shr_u"}, {142, "i16x8.add"}, {145, "i16x8.sub"},
        {148, "f64x2.nearest"},
        {149, "i16x8.mul"}, {150, "i16x8.min_s"}, {151, "i16x8.min_u"}, {152, "i16x8.max_s"}, {153, "i16x8.max_u"},
        {160, "i32x4.abs"}, {161, "i32x4.neg"}, {163, "i32x4.all_true"}, {164, "i32x4.bitmask"},
        {171, "i32x4.shl"}, {172, "i32x4.shr_s"}, {173, "i32x4.shr_u"}, {174, "i32x4.add"}, {177, "i32x4.sub"},
        {181, "i32x4.mul"}, {182, "i32x4.min_s"}, {183, "i32x4.min_u"}, {184, "i32x4.max_s"}, {185, "i32x4.max_u"},
        {192, "i64x2.abs"}, {193, "i64x2.neg"}, {196, "i64x2.bitmask"},
        {203, "i64x2.shl"}, {204, "i64x2.shr_s"}, {205, "i64x2.shr_u"}, {206, "i64x2.add"}, {209, "i64x2.sub"}, {213, "i64x2.mul"},
        {216, "i64x2.lt_s"}, {217, "i64x2.gt_s"}, {218, "i64x2.le_s"}, {219, "i64x2.ge_s"},
        {224, "f32x4.abs"}, {225, "f32x4.neg"}, {227, "f32x4.sqrt"}, {228, "f32x4.add"}, {229, "f32x4.sub"}, {230, "f32x4.mul"},
        {231, "f32x4.div"}, {232, "f32x4.min"}, {233, "f32x4.max"}, {234, "f32x4.pmin"}, {235, "f32x4.pmax"},
        {236, "f64x2.abs"}, {237, "f64x2.neg"}, {239, "f64x2.sqrt"}, {240, "f64x2.add"}, {241, "f64x2.sub"}, {242, "f64x2.mul"},
        {243, "f64x2.div"}, {244, "f64x2.min"}, {245, "f64x2.max"}, {246, "f64x2.pmin"}, {247, "f64x2.pmax"},
        {248, "i32x4.trunc_sat_f32x4_s"}, {249, "i32x4.trunc_sat_f32x4_u"}, {250, "f32x4.convert_i32x4_s"}, {251, "f32x4.convert_i32x4_u"},
    };
    for (const auto& [simdCode, name] : simd) ops[name] = Op{simdCode, Imm::None, 0xFD};
    return ops;
}

/** The instruction [word] names; fails at [node] when none does. */
const Op& opFor(const std::string& word, const Node& node) {
    static const std::unordered_map<std::string_view, Op> ops = buildOps();
    auto op = ops.find(word);
    if (op == ops.end()) fail(node, "unknown instruction '" + word + "'");
    return op->second;
}

// -- Numbers ---------------------------------------------------------------------------

std::string digitsOf(std::string_view text) { return replaceAll(text, "_", ""); }

/** The unsigned number [written] on [line]; the failure shows it as written. */
int64_t parseUnsigned(std::string_view written, int32_t line) {
    std::string text = digitsOf(written);
    std::optional<int64_t> value =
        startsWith(text, "0x") ? toLongOrNull(std::string_view(text).substr(2), 16) : toLongOrNull(text, 10);
    if (!value || *value < 0) failAt(line, "expected an unsigned number, found '" + std::string(written) + "'");
    return *value;
}

int64_t parseUnsigned(const Node& atom) { return parseUnsigned(atom.text, atom.line); }

/** An integer of [bits] width, written signed or unsigned; answered sign-extended from that width. */
int64_t parseInt(const Node& atom, int32_t bits) {
    std::string text = digitsOf(atom.text);
    bool negative = startsWith(text, "-");
    if (negative || startsWith(text, "+")) text.erase(0, 1);
    std::optional<uint64_t> magnitude =
        startsWith(text, "0x") ? toULongOrNull(std::string_view(text).substr(2), 16) : toULongOrNull(text, 10);
    if (!magnitude) fail(atom, "expected an integer, found '" + atom.text + "'");
    uint64_t limit = bits == 64 ? std::numeric_limits<uint64_t>::max() : (uint64_t{1} << bits) - 1;
    if (!negative && *magnitude > limit) fail(atom, atom.text + " does not fit in " + str(bits) + " bits");
    if (negative && *magnitude > (uint64_t{1} << (bits - 1))) fail(atom, atom.text + " does not fit in " + str(bits) + " bits");
    uint64_t raw = negative ? 0 - *magnitude : *magnitude;
    // Sign-extend from the width so the LEB128 encoding is the canonical one.
    int32_t shift = 64 - bits;
    return (int64_t)(raw << shift) >> shift;
}

/**
 * [text] as a decimal float rounded once to F: an optional sign, digits with at
 * most one point, an exponent, a type suffix, or `NaN`/`Infinity`. None when it
 * is anything else.
 */
template <class F>
std::optional<F> decimalFloat(std::string_view text) {
    bool negative = false;
    if (startsWith(text, "-") || startsWith(text, "+")) {
        negative = text[0] == '-';
        text.remove_prefix(1);
    }
    auto signedValue = [&](F value) { return negative ? -value : value; };
    if (text == "NaN") return std::numeric_limits<F>::quiet_NaN();
    if (text == "Infinity") return signedValue(std::numeric_limits<F>::infinity());
    size_t at = 0;
    size_t digitCount = 0;
    // Decimal position of the first nonzero digit, counted from the point.
    std::optional<int64_t> leading;
    int64_t wholeDigits = 0;
    int64_t fractionDigits = 0;
    auto isDigit = [&] { return at < text.size() && text[at] >= '0' && text[at] <= '9'; };
    size_t firstNonzero = std::string_view::npos;
    for (; isDigit(); at++, digitCount++, wholeDigits++) {
        if (text[at] != '0' && firstNonzero == std::string_view::npos) firstNonzero = digitCount;
    }
    if (firstNonzero != std::string_view::npos) leading = wholeDigits - (int64_t)firstNonzero;
    if (at < text.size() && text[at] == '.') {
        at++;
        for (; isDigit(); at++, digitCount++, fractionDigits++) {
            if (text[at] != '0' && !leading) leading = -fractionDigits;
        }
    }
    if (digitCount == 0) return std::nullopt;
    int64_t exponent = 0;
    if (at < text.size() && (text[at] == 'e' || text[at] == 'E')) {
        at++;
        bool negativeExponent = at < text.size() && text[at] == '-';
        if (at < text.size() && (text[at] == '-' || text[at] == '+')) at++;
        if (!isDigit()) return std::nullopt;
        for (; isDigit(); at++) {
            if (exponent < 1000000000) exponent = exponent * 10 + (text[at] - '0');
        }
        if (negativeExponent) exponent = -exponent;
    }
    size_t end = at;
    if (at < text.size() && contains("fFdD", text[at])) at++;
    if (at != text.size()) return std::nullopt;
    F value = 0;
    auto read = azora::readFloat(text.data(), text.data() + end, value);
    if (read.ec == std::errc::result_out_of_range) {
        // Beyond the range: infinity when it is too large, zero when too small.
        value = leading && *leading + exponent > 0 ? std::numeric_limits<F>::infinity() : F(0);
    } else if (read.ec != std::errc() || read.ptr != text.data() + end) {
        return std::nullopt;
    }
    return signedValue(value);
}

/** `1.8p3`, the digits of a hexadecimal float after its `0x`. */
double hexFloat(std::string_view text, const Node& atom) {
    size_t p = text.find_first_of("pP");
    std::string_view mantissa = text.substr(0, p);
    int32_t exponent = 0;
    if (p != std::string_view::npos) {
        std::optional<int32_t> read = toIntOrNull(text.substr(p + 1), 10);
        if (!read) fail(atom, "bad exponent");
        exponent = *read;
    }
    size_t dot = mantissa.find('.');
    std::string_view whole = mantissa.substr(0, dot);
    std::string_view fraction = dot == std::string_view::npos ? std::string_view() : mantissa.substr(dot + 1);
    auto digit = [&](char16_t c) {
        int value = digitValue(c, 16);
        if (value < 0) fail(atom, "bad hex float");
        return (double)value;
    };
    double value = 0.0;
    for (char16_t c : units(whole)) value = value * 16 + digit(c);
    double scale = 1.0 / 16;
    for (char16_t c : units(fraction)) {
        value += digit(c) * scale;
        scale /= 16;
    }
    for (; exponent > 0; exponent--) value *= 2;
    for (; exponent < 0; exponent++) value /= 2;
    return value;
}

/** A float literal: decimal, hexadecimal (`0x1.8p3`), `inf` or `nan[:0x…]`. */
double parseFloat(const Node& atom, bool single) {
    std::string digits = digitsOf(atom.text);
    std::string_view text = digits;
    bool negative = startsWith(text, "-");
    if (negative || startsWith(text, "+")) text.remove_prefix(1);
    double magnitude;
    if (text == "inf") {
        magnitude = std::numeric_limits<double>::infinity();
    } else if (text == "nan") {
        magnitude = std::numeric_limits<double>::quiet_NaN();
    } else if (startsWith(text, "nan:0x")) {
        std::optional<int64_t> payload = toLongOrNull(text.substr(6), 16);
        if (!payload) fail(atom, "bad NaN payload");
        if (single) return std::bit_cast<float>((negative ? 0xFF800000u : 0x7F800000u) | (uint32_t)*payload);
        return std::bit_cast<double>((negative ? uint64_t{1} << 63 : 0) | 0x7FF0000000000000u | (uint64_t)*payload);
    } else if (startsWith(text, "0x")) {
        magnitude = hexFloat(text.substr(2), atom);
    } else {
        // Round once, from the decimal text, to the precision asked for.
        std::optional<double> value;
        if (single) {
            if (std::optional<float> read = decimalFloat<float>(text)) value = *read;
        } else {
            value = decimalFloat<double>(text);
        }
        if (!value) fail(atom, "expected a float, found '" + atom.text + "'");
        magnitude = *value;
    }
    return negative ? -magnitude : magnitude;
}

// -- The module ------------------------------------------------------------------------

struct Func {
    std::optional<std::string> name;
    int32_t type = 0;
    /** The field that defines it; none for an import. */
    const Node* node = nullptr;
    /** The module and field names an import links by. */
    std::optional<std::pair<std::string, std::string>> import;
};

struct Global {
    int32_t type = 0;
    bool mutable_ = false;
    const Node* init = nullptr;
};

struct Limits {
    int64_t min = 0;
    std::optional<int64_t> max;
};

struct Export {
    std::string name;
    int32_t kind = 0;
    /** What is exported, as the text names it, and the line that does. */
    std::string ref;
    int32_t line = 0;
};

struct Segment {
    const Node* offset = nullptr;
    std::vector<const Node*> refs;
    std::string bytes;
};

using Names = std::unordered_map<std::string, int32_t>;

struct ModuleAssembler {
    const Node& module;
    std::deque<Node>& nodes;
    bool withNames;
    bool patch = false;
    std::vector<std::string>* layout = nullptr;

    ModuleAssembler(const Node& module, std::deque<Node>& nodes, bool names)
        : module(module), nodes(nodes), withNames(names) {}

    std::vector<FuncType> types;
    Names typeNames;
    std::vector<Func> funcs;
    Names funcNames;
    std::vector<Global> globals;
    Names globalNames;
    std::optional<Limits> memory;
    std::optional<Limits> table;
    Names tableNames;
    Names memoryNames;
    std::vector<Export> exports;
    std::vector<Segment> elems;
    std::vector<Segment> datas;
    Names dataNames;
    const Node* start = nullptr;
    bool usesDataCount = false;

    std::string assemble();

    // Declarations.
    static int32_t valueType(const Node& node);
    int32_t internType(const FuncType& type);
    void declareType(const Node& field);
    FuncType signature(Items items, const Node& at);
    int32_t typeIndex(const Node& node);
    void declareImport(const Node& field);
    void declareFunc(const Node& field);
    static std::string exportName(const Node& list);
    void declareGlobal(const Node& field);
    static Limits readLimits(Items items, const Node& at);
    void declareMemory(const Node& field);
    void declareTable(const Node& field);
    void declareExport(const Node& field);
    const Node* segmentOffset(const Node* offset);
    void declareElem(const Node& field);
    void declareData(const Node& field);

    // Code.
    int32_t indexOf(const Names& names, size_t size, const std::string& text, int32_t line, const char* what);
    int32_t funcIndex(const Node& node);
    int32_t globalIndex(const Node& node);
    std::string encodeBody(const Func& func);
    std::string constantExpression(const Node& node);
    std::string output(const std::vector<std::string>& bodies);
};

/** Writes one function's (or one constant expression's) instructions. */
struct CodeWriter {
    ModuleAssembler& module;
    ByteSink& out;
    const Names& localNames;
    int32_t localCount;
    /** The enclosing blocks' labels, innermost last. */
    std::vector<std::optional<std::string>> labels;

    CodeWriter(ModuleAssembler& module, ByteSink& out, const Names& localNames, int32_t localCount)
        : module(module), out(out), localNames(localNames), localCount(localCount) {}

    void sequence(Items items) {
        size_t i = 0;
        while (i < items.size()) i = instruction(items, i);
    }

    /** Writes the instruction starting at [items][at]; answers where the next one starts. */
    size_t instruction(Items items, size_t at) {
        const Node& node = *items[at];
        if (node.kind == NodeKind::List) {
            folded(node);
            return at + 1;
        }
        if (node.kind != NodeKind::Atom) fail(node, "expected an instruction");
        const std::string& word = node.text;
        if (word == "block" || word == "loop" || word == "if") return flatBlock(items, at, word);
        return immediates(opFor(word, node), word, node, items, at + 1);
    }

    /** A block's optional label and type at [items][i], which moves past them. */
    std::pair<std::optional<std::string>, Items> blockHeader(Items items, size_t& i) {
        std::optional<std::string> label;
        if (const std::string* name = leadingName(drop(items, i))) {
            label = *name;
            i++;
        }
        size_t first = i;
        while (isSignaturePart(itemAt(items, i))) i++;
        return {label, items.subspan(std::min(first, items.size()), i - first)};
    }

    /** `block $l (result t) … end` and its `loop`/`if … else … end` siblings in flat form. */
    size_t flatBlock(Items items, size_t at, const std::string& word) {
        size_t i = at + 1;
        auto [label, signatureItems] = blockHeader(items, i);
        out.byte(word == "block" ? 0x02 : word == "loop" ? 0x03 : 0x04);
        blockType(signatureItems);
        labels.push_back(label);
        while (i < items.size()) {
            const Node* atom = asAtom(items[i]);
            if (atom && atom->text == "end") {
                i++;
                break;
            }
            if (atom && atom->text == "else") {
                out.byte(0x05);
                i++;
                continue;
            }
            i = instruction(items, i);
        }
        labels.pop_back();
        out.byte(0x0B);
        // `end $label` may repeat the label.
        const Node* repeated = asAtom(itemAt(items, i));
        if (label && repeated && repeated->text == *label) i++;
        return i;
    }

    void blockType(Items signatureItems) {
        FuncType type;
        const Node* named = nullptr;
        for (const Node* item : signatureItems) {
            if (!headIs(item, "result")) continue;
            for (const Node* result : drop(item->items, 1)) type.results.push_back(ModuleAssembler::valueType(*result));
        }
        for (const Node* item : signatureItems) {
            if (headIs(item, "type") && named == nullptr) named = item;
            if (!headIs(item, "param")) continue;
            for (const Node* param : drop(item->items, 1)) type.params.push_back(ModuleAssembler::valueType(*param));
        }
        if (named != nullptr) {
            out.s64(module.typeIndex(required(itemAt(named->items, 1), *named, "expected a type")));
        } else if (type.params.empty() && type.results.empty()) {
            out.byte(0x40);
        } else if (type.params.empty() && type.results.size() == 1) {
            out.byte(type.results[0]);
        } else {
            out.s64(module.internType(type));
        }
    }

    void folded(const Node& node) {
        const std::string* head = headOf(&node);
        if (head == nullptr) fail(node, "expected an instruction");
        const std::string& word = *head;
        Items rest = drop(node.items, 1);
        if (word == "block" || word == "loop") {
            size_t i = 0;
            auto [label, signatureItems] = blockHeader(rest, i);
            out.byte(word == "block" ? 0x02 : 0x03);
            blockType(signatureItems);
            labels.push_back(label);
            sequence(drop(rest, i));
            labels.pop_back();
            out.byte(0x0B);
            return;
        }
        if (word == "if") {
            size_t i = 0;
            auto [label, signatureItems] = blockHeader(rest, i);
            const Node* thenNode = nullptr;
            const Node* elseNode = nullptr;
            std::vector<const Node*> condition;
            for (const Node* item : drop(rest, i)) {
                if (headIs(item, "then")) {
                    thenNode = item;
                } else if (headIs(item, "else")) {
                    elseNode = item;
                } else {
                    condition.push_back(item);
                }
            }
            sequence(condition);
            out.byte(0x04);
            blockType(signatureItems);
            labels.push_back(label);
            if (thenNode != nullptr) sequence(drop(thenNode->items, 1));
            if (elseNode != nullptr) {
                out.byte(0x05);
                sequence(drop(elseNode->items, 1));
            }
            labels.pop_back();
            out.byte(0x0B);
            return;
        }
        const Op& op = opFor(word, node);
        // Immediates come first in a folded instruction, operands after.
        size_t operandStart = 0;
        while (operandStart < rest.size() && isImmediate(op, *rest[operandStart])) operandStart++;
        sequence(drop(rest, operandStart));
        size_t consumed = immediates(op, word, node, rest.first(operandStart), 0);
        if (consumed != operandStart) fail(node, "unexpected operand to '" + word + "'");
    }

    /** Whether [node] is still an immediate of [op] in folded form. */
    static bool isImmediate(const Op& op, const Node& node) {
        // `call_indirect (type $t)` and `select (result t)` take their first
        // lists as immediates; every other list is an operand.
        if (node.kind == NodeKind::List) {
            return (op.imm == Imm::CallIndirect && isSignaturePart(&node)) || (op.imm == Imm::Select && headIs(&node, "result"));
        }
        return node.kind == NodeKind::Atom;
    }

    /** Writes [op] and its immediates, read from [items] starting at [from]; answers the index after them. */
    size_t immediates(const Op& op, const std::string& word, const Node& at, Items items, size_t from) {
        size_t i = from;
        auto nextAtom = [&](const std::string& what) -> const Node& {
            const Node* atom = asAtom(itemAt(items, i));
            if (atom == nullptr) fail(at, "'" + word + "' expects " + what);
            i++;
            return *atom;
        };
        if (op.prefix != 0) {
            out.byte(op.prefix);
            out.u32(op.code);
        } else if (op.imm != Imm::Select) {
            out.byte(op.code);
        }
        switch (op.imm) {
        case Imm::None: break;
        case Imm::Local: {
            const Node& atom = nextAtom("a local");
            out.u32(module.indexOf(localNames, (size_t)localCount, atom.text, atom.line, "local"));
            break;
        }
        case Imm::Global: out.u32(module.globalIndex(nextAtom("a global"))); break;
        case Imm::Func: out.u32(module.funcIndex(nextAtom("a function"))); break;
        case Imm::Label: out.u32(labelDepth(nextAtom("a label"))); break;
        case Imm::BrTable: {
            std::vector<int32_t> targets;
            while (i < items.size() && asAtom(items[i]) && isLabel(items[i]->text)) targets.push_back(labelDepth(nextAtom("a label")));
            if (targets.empty()) fail(at, "br_table needs a default label");
            out.count(targets.size() - 1);
            for (int32_t target : targets) out.u32(target);
            break;
        }
        case Imm::CallIndirect: {
            int32_t tableIndex = 0;
            if (const Node* atom = asAtom(itemAt(items, i))) {
                tableIndex = named(module.tableNames, *atom, "table");
                i++;
            }
            size_t first = i;
            while (isSignaturePart(itemAt(items, i))) i++;
            Items signatureItems = items.subspan(std::min(first, items.size()), i - first);
            int32_t type = 0;
            if (signatureItems.size() == 1 && headIs(signatureItems[0], "type")) {
                const Node& named = *signatureItems[0];
                type = module.typeIndex(required(itemAt(named.items, 1), named, "expected a type"));
            } else {
                type = module.internType(module.signature(signatureItems, at));
            }
            out.u32(type);
            out.u32(tableIndex);
            break;
        }
        case Imm::Select: {
            const Node* typed = itemAt(items, i);
            if (!headIs(typed, "result")) {
                out.byte(0x1B);
                break;
            }
            i++;
            out.byte(0x1C);
            std::vector<int32_t> resultTypes;
            for (const Node* result : drop(typed->items, 1)) resultTypes.push_back(ModuleAssembler::valueType(*result));
            out.count(resultTypes.size());
            for (int32_t type : resultTypes) out.byte(type);
            break;
        }
        case Imm::Mem: {
            int64_t offset = 0;
            int64_t align = int64_t{1} << op.align;
            for (; i < items.size(); i++) {
                const Node* atom = asAtom(items[i]);
                if (atom == nullptr) break;
                if (startsWith(atom->text, "offset=")) {
                    offset = parseUnsigned(std::string_view(atom->text).substr(7), atom->line);
                } else if (startsWith(atom->text, "align=")) {
                    align = parseUnsigned(std::string_view(atom->text).substr(6), atom->line);
                } else {
                    break;
                }
            }
            if (align <= 0 || (align & (align - 1)) != 0) fail(at, "alignment " + str((long long)align) + " is not a power of two");
            out.u32((int64_t)(63 - std::countl_zero((uint64_t)align)));
            out.u32(offset);
            break;
        }
        case Imm::MemoryIndex: {
            const Node* atom = asAtom(itemAt(items, i));
            if (atom && (toIntOrNull(atom->text, 10) || module.memoryNames.count(atom->text))) i++;
            out.byte(0x00);
            break;
        }
        case Imm::BulkCopy:
            out.byte(0);
            out.byte(0);
            break;
        case Imm::BulkFill: out.byte(0); break;
        case Imm::Data: {
            module.usesDataCount = true;
            out.u32(named(module.dataNames, nextAtom("a data segment"), "data segment"));
            if (word == "memory.init") out.byte(0);
            break;
        }
        case Imm::I32: out.s64(parseInt(nextAtom("an i32"), 32)); break;
        case Imm::I64: out.s64(parseInt(nextAtom("an i64"), 64)); break;
        case Imm::F32: writeBits(floatBits((float)parseFloat(nextAtom("an f32"), true)), 4); break;
        case Imm::F64: writeBits(doubleBits(parseFloat(nextAtom("an f64"), false)), 8); break;
        case Imm::Lane: {
            int64_t lane = parseUnsigned(nextAtom("a lane index"));
            if (lane > 15) fail(at, "lane " + str((long long)lane) + " is out of range");
            out.byte((int32_t)lane);
            break;
        }
        case Imm::V128: vector(nextAtom("a vector shape").text, at, nextAtom); break;
        case Imm::Shuffle:
            // Sixteen byte indices into the two operands' 32 bytes.
            for (int32_t lane = 0; lane < 16; lane++) {
                int64_t index = parseUnsigned(nextAtom("a shuffle index"));
                if (index > 31) fail(at, "shuffle index " + str((long long)index) + " is out of range");
                out.byte((int32_t)index);
            }
            break;
        }
        return i;
    }

    /** Writes the lanes of a `v128.const` of [shape], each read by [nextAtom]. */
    template <class NextAtom>
    void vector(const std::string& shape, const Node& at, NextAtom& nextAtom) {
        int32_t width = 0;
        if (shape == "i8x16") width = 1;
        if (shape == "i16x8") width = 2;
        if (shape == "i32x4" || shape == "f32x4") width = 4;
        if (shape == "i64x2" || shape == "f64x2") width = 8;
        if (width == 0) fail(at, "unknown vector shape '" + shape + "'");
        int32_t count = 16 / width;
        for (int32_t lane = 0; lane < count; lane++) {
            const Node& atom = nextAtom(str(count) + " lanes");
            uint64_t bits;
            if (shape == "f32x4") {
                bits = floatBits((float)parseFloat(atom, true));
            } else if (shape == "f64x2") {
                bits = doubleBits(parseFloat(atom, false));
            } else {
                bits = (uint64_t)parseInt(atom, width * 8);
            }
            writeBits(bits, width);
        }
    }

    /** Writes the low [width] bytes of [bits], least significant first. */
    void writeBits(uint64_t bits, int32_t width) {
        for (int32_t b = 0; b < width; b++) out.byte((int32_t)((bits >> (8 * b)) & 0xFF));
    }

    /** The index of the [what] that [atom] gives by name in [names] or as a number. */
    static int32_t named(const Names& names, const Node& atom, const char* what) {
        auto found = names.find(atom.text);
        if (found != names.end()) return found->second;
        std::optional<int32_t> number = toIntOrNull(atom.text, 10);
        if (!number) fail(atom, std::string("unknown ") + what + " '" + atom.text + "'");
        return *number;
    }

    static bool isLabel(const std::string& text) { return startsWith(text, "$") || toIntOrNull(text, 10); }

    /** How many blocks out [atom]'s label is. */
    int32_t labelDepth(const Node& atom) {
        if (std::optional<int32_t> number = toIntOrNull(atom.text, 10)) return *number;
        for (size_t depth = 0; depth < labels.size(); depth++) {
            const std::optional<std::string>& label = labels[labels.size() - 1 - depth];
            if (label && *label == atom.text) return (int32_t)depth;
        }
        fail(atom, "unknown label '" + atom.text + "'");
    }
};

std::string ModuleAssembler::assemble() {
    Items fields = drop(module.items, 1);
    for (const Node* field : fields) {
        if (asList(field) == nullptr) fail(*field, "expected a module field");
    }
    // Explicit types first: their indices are the ones `(type $t)` names.
    for (const Node* field : fields) {
        if (headIs(field, "type")) declareType(*field);
    }
    for (const Node* field : fields) {
        if (headIs(field, "type")) continue;
        if (headIs(field, "import")) {
            declareImport(*field);
        } else if (headIs(field, "func")) {
            declareFunc(*field);
        } else if (headIs(field, "global")) {
            declareGlobal(*field);
        } else if (headIs(field, "memory")) {
            declareMemory(*field);
        } else if (headIs(field, "table")) {
            declareTable(*field);
        } else if (headIs(field, "export")) {
            declareExport(*field);
        } else if (headIs(field, "elem")) {
            declareElem(*field);
        } else if (headIs(field, "data")) {
            declareData(*field);
        } else if (headIs(field, "start")) {
            start = &required(asAtom(itemAt(field->items, 1)), *field, "expected (start <func>)");
        } else {
            fail(*field, "unknown module field '" + headText(*field) + "'");
        }
    }
    std::vector<std::string> bodies;
    for (const Func& func : funcs) {
        if (!func.import) bodies.push_back(encodeBody(func));
    }
    return output(bodies);
}

// -- Declarations ----------------------------------------------------------------------

int32_t ModuleAssembler::valueType(const Node& node) {
    const Node* atom = asAtom(&node);
    if (atom != nullptr) {
        if (std::optional<int32_t> code = valueTypeCode(atom->text)) return *code;
    }
    fail(node, "unknown value type '" + (atom ? atom->text : "(…)") + "'");
}

int32_t ModuleAssembler::internType(const FuncType& type) {
    for (size_t i = 0; i < types.size(); i++) {
        if (types[i] == type) return (int32_t)i;
    }
    types.push_back(type);
    return (int32_t)types.size() - 1;
}

void ModuleAssembler::declareType(const Node& field) {
    Items rest = drop(field.items, 1);
    const std::string* name = leadingName(rest);
    if (name != nullptr) rest = drop(rest, 1);
    const Node& func = required(rest.size() == 1 ? asList(rest[0]) : nullptr, field, "expected (type (func …))");
    if (!headIs(&func, "func")) fail(func, "only function types are supported");
    // Each explicit type gets its own index, even when it repeats one.
    types.push_back(signature(drop(func.items, 1), func));
    if (name != nullptr) typeNames[*name] = (int32_t)types.size() - 1;
}

/** Reads `(type $t)? (param …)* (result …)*` among [items]. */
FuncType ModuleAssembler::signature(Items items, const Node& at) {
    FuncType type;
    std::optional<int32_t> named;
    for (const Node* list : items) {
        if (headIs(list, "type")) {
            named = typeIndex(required(itemAt(list->items, 1), *list, "expected a type"));
        } else if (headIs(list, "param")) {
            Items rest = drop(list->items, 1);
            if (leadingName(rest) != nullptr) {
                type.params.push_back(valueType(required(itemAt(rest, 1), *list, "expected a parameter type")));
            } else {
                for (const Node* param : rest) type.params.push_back(valueType(*param));
            }
        } else if (headIs(list, "result")) {
            for (const Node* result : drop(list->items, 1)) type.results.push_back(valueType(*result));
        }
    }
    if (named) {
        const FuncType& declared = types[(size_t)*named];
        if (type.params.empty() && type.results.empty()) return declared;
        if (declared != type) fail(at, "the inline signature does not match the type it names");
    }
    return type;
}

/** The index of the [what] that [text] gives by name in [names], or as a number below [size]. */
int32_t ModuleAssembler::indexOf(const Names& names, size_t size, const std::string& text, int32_t line, const char* what) {
    auto found = names.find(text);
    if (found != names.end()) return found->second;
    std::optional<int32_t> number = toIntOrNull(text, 10);
    if (!number || *number < 0 || (size_t)*number >= size) failAt(line, std::string("unknown ") + what + " '" + text + "'");
    return *number;
}

int32_t ModuleAssembler::typeIndex(const Node& node) {
    const Node& atom = required(asAtom(&node), node, "expected a type index");
    return indexOf(typeNames, types.size(), atom.text, atom.line, "type");
}

void ModuleAssembler::declareImport(const Node& field) {
    const Node& from = required(asStr(itemAt(field.items, 1)), field, "expected an import module name");
    const Node& name = required(asStr(itemAt(field.items, 2)), field, "expected an import field name");
    const Node& description = required(asList(itemAt(field.items, 3)), field, "expected an import description");
    if (!headIs(&description, "func")) fail(description, "only function imports are supported");
    Items rest = drop(description.items, 1);
    const std::string* id = leadingName(rest);
    FuncType type = signature(id ? drop(rest, 1) : rest, description);
    for (const Func& func : funcs) {
        if (!func.import) fail(field, "imports must come before the functions this module defines");
    }
    if (id != nullptr) funcNames[*id] = (int32_t)funcs.size();
    Func func;
    if (id != nullptr) func.name = *id;
    func.type = internType(type);
    func.import = {encodeUtf8(decodeUtf8(from.text)), encodeUtf8(decodeUtf8(name.text))};
    funcs.push_back(std::move(func));
}

void ModuleAssembler::declareFunc(const Node& field) {
    Items rest = drop(field.items, 1);
    const std::string* id = leadingName(rest);
    FuncType type = signature(rest, field);
    int32_t index = (int32_t)funcs.size();
    if (id != nullptr && !funcNames.emplace(*id, index).second) fail(field, "function " + *id + " is defined twice");
    for (const Node* item : rest) {
        if (headIs(item, "export")) exports.push_back(Export{exportName(*item), 0, id ? *id : str(index), item->line});
        if (headIs(item, "import")) fail(*item, "inline imports are not supported");
    }
    Func func;
    if (id != nullptr) func.name = *id;
    func.type = internType(type);
    func.node = &field;
    funcs.push_back(std::move(func));
}

std::string ModuleAssembler::exportName(const Node& list) {
    return encodeUtf8(decodeUtf8(required(asStr(itemAt(list.items, 1)), list, "expected an export name").text));
}

void ModuleAssembler::declareGlobal(const Node& field) {
    Items named = drop(field.items, 1);
    const std::string* id = leadingName(named);
    if (id != nullptr) named = drop(named, 1);
    std::vector<const Node*> inlineExports;
    std::vector<const Node*> rest;
    for (const Node* item : named) (headIs(item, "export") ? inlineExports : rest).push_back(item);
    const Node& typeNode = required(itemAt(rest, 0), field, "expected a global type");
    Global global;
    global.mutable_ = headIs(&typeNode, "mut");
    global.type = valueType(global.mutable_ ? required(itemAt(typeNode.items, 1), typeNode, "expected a type") : typeNode);
    global.init = &required(asList(itemAt(rest, 1)), field, "expected a global initializer");
    int32_t index = (int32_t)globals.size();
    if (id != nullptr) globalNames[*id] = index;
    globals.push_back(global);
    for (const Node* item : inlineExports) exports.push_back(Export{exportName(*item), 3, id ? *id : str(index), item->line});
}

Limits ModuleAssembler::readLimits(Items items, const Node& at) {
    std::vector<const Node*> numbers;
    for (const Node* item : items) {
        const Node* atom = asAtom(item);
        if (atom && !startsWith(atom->text, "$") && atom->text != "funcref" && atom->text != "externref") numbers.push_back(atom);
    }
    Limits limits;
    limits.min = parseUnsigned(required(itemAt(numbers, 0), at, "expected limits"));
    if (numbers.size() > 1) limits.max = parseUnsigned(*numbers[1]);
    return limits;
}

void ModuleAssembler::declareMemory(const Node& field) {
    if (memory) fail(field, "one memory per module");
    Items rest = drop(field.items, 1);
    if (const std::string* name = leadingName(rest)) memoryNames[*name] = 0;
    for (const Node* item : rest) {
        if (asList(item) == nullptr) continue;
        if (!headIs(item, "export")) fail(*item, "unsupported memory clause '" + headText(*item) + "'");
        exports.push_back(Export{exportName(*item), 2, "0", item->line});
    }
    memory = readLimits(rest, field);
}

void ModuleAssembler::declareTable(const Node& field) {
    if (table) fail(field, "one table per module");
    Items rest = drop(field.items, 1);
    if (const std::string* name = leadingName(rest)) tableNames[*name] = 0;
    bool holdsFunctions = false;
    for (const Node* item : rest) holdsFunctions = holdsFunctions || (asAtom(item) && item->text == "funcref");
    if (!holdsFunctions) fail(field, "only funcref tables are supported");
    for (const Node* item : rest) {
        if (asList(item) == nullptr) continue;
        if (!headIs(item, "export")) fail(*item, "unsupported table clause");
        exports.push_back(Export{exportName(*item), 1, "0", item->line});
    }
    table = readLimits(rest, field);
}

void ModuleAssembler::declareExport(const Node& field) {
    std::string name = exportName(field);
    const Node& description = required(asList(itemAt(field.items, 2)), field, "expected an export description");
    const Node& ref = required(asAtom(itemAt(description.items, 1)), description, "expected what is exported");
    int32_t kind = 0;
    if (headIs(&description, "func")) {
        kind = 0;
    } else if (headIs(&description, "table")) {
        kind = 1;
    } else if (headIs(&description, "memory")) {
        kind = 2;
    } else if (headIs(&description, "global")) {
        kind = 3;
    } else {
        fail(description, "unknown export kind '" + headText(description) + "'");
    }
    exports.push_back(Export{name, kind, ref.text, ref.line});
}

/** The expression an active segment's [offset] clause holds. */
const Node* ModuleAssembler::segmentOffset(const Node* offset) {
    if (!headIs(offset, "offset")) return offset;
    Items inner = drop(offset->items, 1);
    nodes.push_back(Node{NodeKind::List, offset->line, {}, {inner.begin(), inner.end()}});
    return &nodes.back();
}

void ModuleAssembler::declareElem(const Node& field) {
    Items rest = drop(field.items, 1);
    if (leadingName(rest) != nullptr) rest = drop(rest, 1);
    if (headIs(itemAt(rest, 0), "table")) rest = drop(rest, 1);
    Segment segment;
    segment.offset =
        segmentOffset(&required(asList(itemAt(rest, 0)), field, "only active element segments with an offset are supported"));
    for (const Node* item : drop(rest, 1)) {
        if (asAtom(item) && item->text == "func") continue;
        segment.refs.push_back(&required(asAtom(item), *item, "expected a function reference"));
    }
    elems.push_back(std::move(segment));
}

void ModuleAssembler::declareData(const Node& field) {
    Items rest = drop(field.items, 1);
    if (const std::string* name = leadingName(rest)) {
        dataNames[*name] = (int32_t)datas.size();
        rest = drop(rest, 1);
    }
    if (headIs(itemAt(rest, 0), "memory")) rest = drop(rest, 1);
    Segment segment;
    segment.offset =
        segmentOffset(&required(asList(itemAt(rest, 0)), field, "only active data segments with an offset are supported"));
    for (const Node* item : drop(rest, 1)) segment.bytes += required(asStr(item), *item, "expected a string").text;
    datas.push_back(std::move(segment));
}

// -- Code ------------------------------------------------------------------------------

int32_t ModuleAssembler::funcIndex(const Node& node) {
    const Node& atom = required(asAtom(&node), node, "expected a function");
    return indexOf(funcNames, funcs.size(), atom.text, atom.line, "function");
}

int32_t ModuleAssembler::globalIndex(const Node& node) {
    const Node& atom = required(asAtom(&node), node, "expected a global");
    return indexOf(globalNames, globals.size(), atom.text, atom.line, "global");
}

std::string ModuleAssembler::encodeBody(const Func& func) {
    const int32_t paramCount = (int32_t)types[(size_t)func.type].params.size();
    std::vector<int32_t> locals;
    Names localNames;
    std::vector<const Node*> body;
    int32_t paramIndex = 0;
    bool headerDone = false;
    for (const Node* item : drop(func.node->items, 1)) {
        if (headerDone) {
            body.push_back(item);
            continue;
        }
        if (asAtom(item) && startsWith(item->text, "$")) continue;
        if (headIs(item, "export") || headIs(item, "type") || headIs(item, "result")) continue;
        if (headIs(item, "param")) {
            Items rest = drop(item->items, 1);
            if (const std::string* name = leadingName(rest)) {
                localNames[*name] = paramIndex++;
            } else {
                paramIndex += (int32_t)rest.size();
            }
        } else if (headIs(item, "local")) {
            Items rest = drop(item->items, 1);
            if (const std::string* name = leadingName(rest)) {
                if (localNames.count(*name)) fail(*item, "local " + *name + " is declared twice");
                localNames[*name] = paramCount + (int32_t)locals.size();
                locals.push_back(valueType(required(itemAt(rest, 1), *item, "expected a local type")));
            } else {
                for (const Node* local : rest) locals.push_back(valueType(*local));
            }
        } else {
            headerDone = true;
            body.push_back(item);
        }
    }
    ByteSink out;
    // Locals as runs of one type.
    std::vector<std::pair<int32_t, int32_t>> runs;
    for (int32_t type : locals) {
        if (!runs.empty() && runs.back().second == type) {
            runs.back().first++;
        } else {
            runs.emplace_back(1, type);
        }
    }
    out.count(runs.size());
    for (const auto& [count, type] : runs) {
        out.u32(count);
        out.byte(type);
    }
    CodeWriter(*this, out, localNames, paramCount + (int32_t)locals.size()).sequence(body);
    out.byte(0x0B);
    ByteSink sized;
    sized.count(out.size());
    sized.bytes(out.data);
    return std::move(sized.data);
}

std::string ModuleAssembler::constantExpression(const Node& node) {
    ByteSink sink;
    const Node* items[] = {&node};
    CodeWriter(*this, sink, Names(), 0).sequence(items);
    sink.byte(0x0B);
    return std::move(sink.data);
}

// -- Output ----------------------------------------------------------------------------

void writeLimits(ByteSink& sink, const Limits& limits) {
    sink.byte(limits.max ? 0x01 : 0x00);
    sink.u32(limits.min);
    if (limits.max) sink.u32(*limits.max);
}

void writeTypes(ByteSink& sink, const std::vector<int32_t>& types) {
    sink.count(types.size());
    for (int32_t type : types) sink.byte(type);
}

std::string ModuleAssembler::output(const std::vector<std::string>& bodies) {
    ByteSink out;
    out.bytes(std::string_view("\0asm\1\0\0\0", 8));
    // Instructions may have added block types while the code was written, so
    // the type section is built last but written first.
    std::vector<std::string> globalInits;
    std::vector<std::string> elemOffsets;
    std::vector<std::string> dataOffsets;
    for (const Global& global : globals) globalInits.push_back(constantExpression(*global.init));
    for (const Segment& elem : elems) elemOffsets.push_back(constantExpression(*elem.offset));
    for (const Segment& data : datas) dataOffsets.push_back(constantExpression(*data.offset));

    ByteSink typeSection;
    typeSection.count(types.size());
    for (const FuncType& type : types) {
        typeSection.byte(0x60);
        writeTypes(typeSection, type.params);
        writeTypes(typeSection, type.results);
    }
    out.section(1, typeSection);

    size_t importCount = 0;
    ByteSink imports;
    ByteSink defined;
    for (const Func& func : funcs) {
        if (!func.import) {
            defined.u32(func.type);
            continue;
        }
        importCount++;
        imports.name(func.import->first);
        imports.name(func.import->second);
        imports.byte(0x00);
        imports.u32(func.type);
    }
    size_t definedCount = funcs.size() - importCount;
    if (layout) {
        auto stateImport = [&](const std::string& field, int32_t kind) {
            ++importCount;
            imports.name("state");
            imports.name(field);
            imports.byte(kind);
        };
        if (!memory || !table || start) fail(module, "live modules need memory, a table and no automatic start");
        if (patch) {
            stateImport("__live_table", 1);
            imports.byte(0x70);
            writeLimits(imports, *table);
            stateImport("memory", 2);
            writeLimits(imports, *memory);
        }
        std::vector<std::string> names(globals.size());
        for (const auto& [name, index] : globalNames) names[index] = name;
        for (size_t i = 0; i < globals.size(); ++i) {
            auto& g = globals[i];
            auto field = "__live_global." + std::to_string(i);
            layout->push_back(field + names[i] + ":" + std::to_string(g.type) + (g.mutable_ ? " mut" : ""));
            if (patch) {
                stateImport(field, 3);
                imports.byte(g.type);
                imports.byte(g.mutable_ ? 1 : 0);
            } else {
                exports.push_back(Export{field, 3, std::to_string(i), module.line});
            }
        }
    }
    // A section that is a vector: its length, then its [items].
    auto vectorSection = [&](int32_t id, size_t count, const ByteSink& items) {
        if (count == 0) return;
        ByteSink section;
        section.count(count);
        section.bytes(items.data);
        out.section(id, section);
    };
    vectorSection(2, importCount, imports);
    vectorSection(3, definedCount, defined);

    if (table && !patch) {
        ByteSink items;
        items.byte(0x70);
        writeLimits(items, *table);
        vectorSection(4, 1, items);
    }
    if (memory && !patch) {
        ByteSink items;
        writeLimits(items, *memory);
        vectorSection(5, 1, items);
    }

    ByteSink globalItems;
    for (size_t i = 0; i < globals.size(); i++) {
        globalItems.byte(globals[i].type);
        globalItems.byte(globals[i].mutable_ ? 1 : 0);
        globalItems.bytes(globalInits[i]);
    }
    if (!patch) vectorSection(6, globals.size(), globalItems);

    ByteSink exportItems;
    for (const Export& item : exports) {
        exportItems.name(item.name);
        exportItems.byte(item.kind);
        int32_t index = 0;
        if (item.kind == 0) {
            index = indexOf(funcNames, funcs.size(), item.ref, item.line, "function");
        } else if (item.kind == 3) {
            index = indexOf(globalNames, globals.size(), item.ref, item.line, "global");
        } else if (std::optional<int32_t> number = toIntOrNull(item.ref, 10)) {
            index = *number;
        } else if (!memoryNames.count(item.ref) && !tableNames.count(item.ref)) {
            failAt(item.line, "unknown export '" + item.ref + "'");
        }
        exportItems.u32(index);
    }
    vectorSection(7, exports.size(), exportItems);

    if (start != nullptr) {
        ByteSink section;
        section.u32(funcIndex(*start));
        out.section(8, section);
    }

    ByteSink elemItems;
    for (size_t i = 0; i < elems.size(); i++) {
        elemItems.byte(0x00);
        elemItems.bytes(elemOffsets[i]);
        elemItems.count(elems[i].refs.size());
        for (const Node* ref : elems[i].refs) elemItems.u32(funcIndex(*ref));
    }
    vectorSection(9, elems.size(), elemItems);

    if (usesDataCount) {
        ByteSink section;
        section.count(datas.size());
        out.section(12, section);
    }

    ByteSink code;
    for (const std::string& body : bodies) code.bytes(body);
    vectorSection(10, bodies.size(), code);

    ByteSink dataItems;
    for (size_t i = 0; i < datas.size(); i++) {
        dataItems.byte(0x00);
        dataItems.bytes(dataOffsets[i]);
        dataItems.count(datas[i].bytes.size());
        dataItems.bytes(datas[i].bytes);
    }
    vectorSection(11, datas.size(), dataItems);

    if (withNames) {
        size_t namedCount = 0;
        ByteSink named;
        for (size_t i = 0; i < funcs.size(); i++) {
            if (!funcs[i].name) continue;
            namedCount++;
            named.count(i);
            named.name(removePrefix(*funcs[i].name, "$"));
        }
        if (namedCount > 0) {
            ByteSink functionNames;
            functionNames.count(namedCount);
            functionNames.bytes(named.data);
            ByteSink section;
            section.name("name");
            section.byte(1);
            section.count(functionNames.size());
            section.bytes(functionNames.data);
            out.section(0, section);
        }
    }
    return std::move(out.data);
}

}  // namespace

std::string WasmAssembler::assemble(std::string_view wat, bool names) {
    std::deque<Node> nodes;
    const Node* root = Reader(wat, nodes).document();
    if (!headIs(root, "module")) fail(*root, "expected (module …)");
    return ModuleAssembler(*root, nodes, names).assemble();
}

std::string WasmAssembler::assembleLive(std::string_view wat, bool patch, std::vector<std::string>& layout) {
    std::deque<Node> nodes;
    const Node* root = Reader(wat, nodes).document();
    if (!headIs(root, "module")) fail(*root, "expected (module …)");
    ModuleAssembler assembler(*root, nodes, true);
    assembler.patch = patch;
    assembler.layout = &layout;
    return assembler.assemble();
}

}  // namespace azora
