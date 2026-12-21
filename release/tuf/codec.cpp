#include "codec.hpp"
#include <algorithm>
#include <sodium.h>

namespace crane::tuf {

const char* name(Err e) {
    switch (e) {
        case Err::Malformed: return "MalformedMetadata";
        case Err::Unsupported: return "UnsupportedProfile";
        case Err::Unsigned: return "UnsignedMetadataError";
        case Err::BadVersion: return "BadVersionNumberError";
        case Err::EqualVersion: return "EqualVersionNumberError";
        case Err::Expired: return "ExpiredMetadataError";
        case Err::LengthOrHash: return "LengthOrHashMismatchError";
        case Err::Repository: return "RepositoryError";
        case Err::Missing: return "Missing";
        case Err::Denied: return "Denied";
        case Err::Transport: return "TransportError";
        case Err::Storage: return "StorageError";
        case Err::Budget: return "BudgetExhausted";
        case Err::Stale: return "StaleSession";
        case Err::Revoked: return "Revoked";
    }
    return "Unknown";
}

const Value* Value::get(std::string_view key) const {
    if (kind != Obj) return nullptr;
    auto it = std::lower_bound(keys.begin(), keys.end(), key, [](const std::string& k, std::string_view x) { return k < x; });
    if (it == keys.end() || *it != key) return nullptr;
    return &a[(size_t)(it - keys.begin())];
}

namespace {
[[noreturn]] void bad(const char* why) { throw Error(Err::Malformed, why); }

struct Parser {
    std::string_view t;
    size_t pos = 0, depthLimit, valueLimit, values = 0;

    void ws() { while (pos < t.size() && (t[pos] == ' ' || t[pos] == '\t' || t[pos] == '\n' || t[pos] == '\r')) ++pos; }
    bool eat(char c) { if (pos < t.size() && t[pos] == c) { ++pos; return true; } return false; }

    static void appendUtf8(std::string& out, uint32_t cp) {
        if (cp < 0x80) out += (char)cp;
        else if (cp < 0x800) { out += (char)(0xC0 | cp >> 6); out += (char)(0x80 | (cp & 0x3F)); }
        else if (cp < 0x10000) { out += (char)(0xE0 | cp >> 12); out += (char)(0x80 | ((cp >> 6) & 0x3F)); out += (char)(0x80 | (cp & 0x3F)); }
        else { out += (char)(0xF0 | cp >> 18); out += (char)(0x80 | ((cp >> 12) & 0x3F)); out += (char)(0x80 | ((cp >> 6) & 0x3F)); out += (char)(0x80 | (cp & 0x3F)); }
    }
    uint32_t hex4() {
        if (pos + 4 > t.size()) bad("truncated unicode escape");
        uint32_t v = 0;
        for (int k = 0; k < 4; ++k) {
            char c = t[pos++]; v <<= 4;
            if (c >= '0' && c <= '9') v |= (uint32_t)(c - '0');
            else if (c >= 'a' && c <= 'f') v |= (uint32_t)(c - 'a' + 10);
            else if (c >= 'A' && c <= 'F') v |= (uint32_t)(c - 'A' + 10);
            else bad("bad unicode escape");
        }
        return v;
    }
    std::string str() {
        std::string out;
        for (;;) {
            if (pos >= t.size()) bad("unterminated string");
            unsigned char c = (unsigned char)t[pos++];
            if (c == '"') return out;
            if (c < 0x20) bad("control character in string");
            if (c == '\\') {
                if (pos >= t.size()) bad("unterminated escape");
                char e = t[pos++];
                switch (e) {
                    case '"': out += '"'; break; case '\\': out += '\\'; break; case '/': out += '/'; break;
                    case 'b': out += '\b'; break; case 'f': out += '\f'; break; case 'n': out += '\n'; break;
                    case 'r': out += '\r'; break; case 't': out += '\t'; break;
                    case 'u': {
                        uint32_t cp = hex4();
                        if (cp >= 0xD800 && cp <= 0xDBFF) {
                            if (pos + 2 > t.size() || t[pos] != '\\' || t[pos + 1] != 'u') bad("lone surrogate");
                            pos += 2;
                            uint32_t lo = hex4();
                            if (lo < 0xDC00 || lo > 0xDFFF) bad("lone surrogate");
                            cp = 0x10000 + ((cp - 0xD800) << 10) + (lo - 0xDC00);
                        } else if (cp >= 0xDC00 && cp <= 0xDFFF) bad("lone surrogate");
                        appendUtf8(out, cp);
                        break;
                    }
                    default: bad("unknown escape");
                }
                continue;
            }
            if (c < 0x80) { out += (char)c; continue; }
            // strict UTF-8: no overlongs, no surrogates, nothing above U+10FFFF
            int extra = c >= 0xF0 ? 3 : c >= 0xE0 ? 2 : c >= 0xC2 ? 1 : -1;
            if (extra < 0 || c > 0xF4 || pos + (size_t)extra > t.size()) bad("invalid UTF-8");
            uint32_t cp = c & (0x3F >> extra);
            for (int k = 0; k < extra; ++k) {
                unsigned char n = (unsigned char)t[pos++];
                if ((n & 0xC0) != 0x80) bad("invalid UTF-8");
                cp = cp << 6 | (n & 0x3F);
            }
            if ((extra == 2 && (cp < 0x800 || (cp >= 0xD800 && cp <= 0xDFFF))) || (extra == 3 && (cp < 0x10000 || cp > 0x10FFFF))) bad("invalid UTF-8");
            appendUtf8(out, cp);
        }
    }
    Value value(size_t depth) {
        if (depth > depthLimit) bad("nesting too deep");
        if (++values > valueLimit) bad("too many values");
        ws();
        if (pos >= t.size()) bad("unexpected end");
        Value v;
        char c = t[pos];
        if (c == '{') {
            ++pos; v.kind = Value::Obj;
            ws();
            std::vector<std::pair<std::string, Value>> items;
            if (!eat('}')) {
                for (;;) {
                    ws();
                    if (!eat('"')) bad("object key expected");
                    auto key = str();
                    ws();
                    if (!eat(':')) bad("':' expected");
                    items.emplace_back(std::move(key), value(depth + 1));
                    ws();
                    if (eat('}')) break;
                    if (!eat(',')) bad("',' or '}' expected");
                }
            }
            std::sort(items.begin(), items.end(), [](auto& x, auto& y) { return x.first < y.first; });
            for (size_t k = 1; k < items.size(); ++k) if (items[k].first == items[k - 1].first) bad("duplicate object key");
            for (auto& [k, x] : items) { v.keys.push_back(std::move(k)); v.a.push_back(std::move(x)); }
        } else if (c == '[') {
            ++pos; v.kind = Value::Arr;
            ws();
            if (!eat(']')) {
                for (;;) {
                    v.a.push_back(value(depth + 1));
                    ws();
                    if (eat(']')) break;
                    if (!eat(',')) bad("',' or ']' expected");
                }
            }
        } else if (c == '"') { ++pos; v.kind = Value::Str; v.s = str(); }
        else if (t.compare(pos, 4, "true") == 0) { pos += 4; v.kind = Value::Bool; v.b = true; }
        else if (t.compare(pos, 5, "false") == 0) { pos += 5; v.kind = Value::Bool; v.b = false; }
        else if (t.compare(pos, 4, "null") == 0) { pos += 4; }
        else if (c == '-' || (c >= '0' && c <= '9')) {
            size_t start = pos;
            if (t[pos] == '-') ++pos;
            if (pos >= t.size() || t[pos] < '0' || t[pos] > '9') bad("bad number");
            if (t[pos] == '0' && pos + 1 < t.size() && t[pos + 1] >= '0' && t[pos + 1] <= '9') bad("leading zero");
            while (pos < t.size() && t[pos] >= '0' && t[pos] <= '9') ++pos;
            if (pos < t.size() && (t[pos] == '.' || t[pos] == 'e' || t[pos] == 'E')) bad("floating point numbers are not supported");
            auto digits = t.substr(start, pos - start);
            bool neg = digits[0] == '-';
            if (digits.size() - (neg ? 1 : 0) > 19) bad("integer out of range");
            unsigned long long mag = 0;
            for (size_t k = neg ? 1 : 0; k < digits.size(); ++k) {
                unsigned d = (unsigned)(digits[k] - '0');
                if (mag > (UINT64_MAX - d) / 10) bad("integer out of range");
                mag = mag * 10 + d;
            }
            if (neg ? mag > (1ull << 63) : mag > (unsigned long long)INT64_MAX) bad("integer out of range");
            v.kind = Value::Int; v.i = neg ? (int64_t)(0 - mag) : (int64_t)mag;
        } else bad("unexpected character");
        return v;
    }
};

void emit(const Value& v, std::string& out) {
    switch (v.kind) {
        case Value::Null: out += "null"; break;
        case Value::Bool: out += v.b ? "true" : "false"; break;
        case Value::Int: out += std::to_string(v.i); break;
        case Value::Str:
            out += '"';
            for (char c : v.s) { if (c == '"' || c == '\\') out += '\\'; out += c; }   // exactly the reference encoder's escaping
            out += '"';
            break;
        case Value::Arr:
            out += '[';
            for (size_t k = 0; k < v.a.size(); ++k) { if (k) out += ','; emit(v.a[k], out); }
            out += ']';
            break;
        case Value::Obj:
            out += '{';
            for (size_t k = 0; k < v.keys.size(); ++k) {
                if (k) out += ',';
                emit(Value{Value::Str, false, 0, v.keys[k], {}, {}}, out);
                out += ':';
                emit(v.a[k], out);
            }
            out += '}';
            break;
    }
}
}

Value parse(std::string_view text, size_t maxDepth, size_t maxValues) {
    if (text.size() >= 3 && (unsigned char)text[0] == 0xEF && (unsigned char)text[1] == 0xBB && (unsigned char)text[2] == 0xBF) bad("byte order mark");
    Parser p{text, 0, maxDepth, maxValues};
    auto v = p.value(0);
    p.ws();
    if (p.pos != text.size()) bad("trailing data");
    return v;
}

std::string canonical(const Value& v) { std::string out; emit(v, out); return out; }

std::string toHex(const unsigned char* data, size_t n) {
    static const char d[] = "0123456789abcdef";
    std::string s; s.reserve(n * 2);
    for (size_t k = 0; k < n; ++k) { s += d[data[k] >> 4]; s += d[data[k] & 15]; }
    return s;
}
bool fromHex(std::string_view hex, unsigned char* out, size_t n) {
    if (hex.size() != n * 2) return false;
    auto nib = [](char c) -> int { return c >= '0' && c <= '9' ? c - '0' : c >= 'a' && c <= 'f' ? c - 'a' + 10 : c >= 'A' && c <= 'F' ? c - 'A' + 10 : -1; };
    for (size_t k = 0; k < n; ++k) {
        int hi = nib(hex[2 * k]), lo = nib(hex[2 * k + 1]);
        if (hi < 0 || lo < 0) return false;
        out[k] = (unsigned char)(hi << 4 | lo);
    }
    return true;
}
std::string sha256Hex(std::string_view data) {
    unsigned char d[crypto_hash_sha256_BYTES];
    crypto_hash_sha256(d, (const unsigned char*)data.data(), data.size());
    return toHex(d, sizeof d);
}
int64_t parseTime(const std::string& t) {
    if (t.size() != 20 || t[4] != '-' || t[7] != '-' || t[10] != 'T' || t[13] != ':' || t[16] != ':' || t[19] != 'Z')
        throw Error(Err::Malformed, "invalid expiry time");
    auto num = [&](size_t at, size_t len) {
        int v = 0;
        for (size_t k = 0; k < len; ++k) {
            if (t[at + k] < '0' || t[at + k] > '9') throw Error(Err::Malformed, "invalid expiry time");
            v = v * 10 + (t[at + k] - '0');
        }
        return v;
    };
    int y = num(0, 4), mo = num(5, 2), d = num(8, 2), h = num(11, 2), mi = num(14, 2), s = num(17, 2);
    static const int dim[] = {31, 28, 31, 30, 31, 30, 31, 31, 30, 31, 30, 31};
    bool leap = (y % 4 == 0 && y % 100 != 0) || y % 400 == 0;
    if (mo < 1 || mo > 12 || d < 1 || d > dim[mo - 1] + (mo == 2 && leap) || h > 23 || mi > 59 || s > 59 || y < 1970)
        throw Error(Err::Malformed, "invalid expiry time");
    // days from civil (Howard Hinnant)
    int yy = y - (mo <= 2);
    int era = yy / 400, yoe = yy - era * 400, doy = (153 * (mo + (mo > 2 ? -3 : 9)) + 2) / 5 + d - 1, doe = yoe * 365 + yoe / 4 - yoe / 100 + doy;
    int64_t days = (int64_t)era * 146097 + doe - 719468;
    return days * 86400 + h * 3600 + mi * 60 + s;
}
}
