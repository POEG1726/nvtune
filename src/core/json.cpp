#include "json.h"

#include <cerrno>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <stdexcept>

namespace nvtune {

namespace {
const Json kNull;

[[noreturn]] void typeError(const char* want) {
    throw std::runtime_error(std::string("JSON value is not ") + want);
}
}  // namespace

bool Json::asBool() const {
    if (type_ != Type::Bool) typeError("a boolean");
    return b_;
}

int64_t Json::asInt() const {
    if (type_ == Type::Int) return i_;
    if (type_ == Type::Double) {
        // Only accept doubles that are exact integers (e.g. 1e3); never truncate.
        double r = std::floor(d_);
        if (r == d_ && std::fabs(d_) < 9.0e15) return static_cast<int64_t>(d_);
        typeError("an integer");
    }
    typeError("a number");
}

double Json::asDouble() const {
    if (type_ == Type::Int) return static_cast<double>(i_);
    if (type_ == Type::Double) return d_;
    typeError("a number");
}

const std::string& Json::asString() const {
    if (type_ != Type::String) typeError("a string");
    return s_;
}

Json& Json::push(Json v) {
    if (type_ == Type::Null) type_ = Type::Array;
    if (type_ != Type::Array) typeError("an array");
    arr_.push_back(std::move(v));
    return arr_.back();
}

size_t Json::size() const {
    if (type_ == Type::Array) return arr_.size();
    if (type_ == Type::Object) return obj_.size();
    return 0;
}

const Json& Json::at(size_t i) const {
    if (type_ != Type::Array) typeError("an array");
    return arr_.at(i);
}

Json& Json::set(const std::string& key, Json v) {
    if (type_ == Type::Null) type_ = Type::Object;
    if (type_ != Type::Object) typeError("an object");
    for (auto& kv : obj_) {
        if (kv.first == key) {
            kv.second = std::move(v);
            return kv.second;
        }
    }
    obj_.emplace_back(key, std::move(v));
    return obj_.back().second;
}

bool Json::has(const std::string& key) const { return find(key) != nullptr; }

const Json* Json::find(const std::string& key) const {
    if (type_ != Type::Object) return nullptr;
    for (const auto& kv : obj_)
        if (kv.first == key) return &kv.second;
    return nullptr;
}

Json* Json::find(const std::string& key) {
    if (type_ != Type::Object) return nullptr;
    for (auto& kv : obj_)
        if (kv.first == key) return &kv.second;
    return nullptr;
}

const Json& Json::get(const std::string& key) const {
    const Json* p = find(key);
    if (!p) throw std::runtime_error("missing JSON key '" + key + "'");
    return *p;
}

static void escapeTo(const std::string& s, std::string& out) {
    out.push_back('"');
    for (unsigned char c : s) {
        switch (c) {
            case '"': out += "\\\""; break;
            case '\\': out += "\\\\"; break;
            case '\n': out += "\\n"; break;
            case '\r': out += "\\r"; break;
            case '\t': out += "\\t"; break;
            default:
                if (c < 0x20) {
                    char buf[8];
                    std::snprintf(buf, sizeof buf, "\\u%04x", c);
                    out += buf;
                } else {
                    out.push_back(static_cast<char>(c));
                }
        }
    }
    out.push_back('"');
}

void Json::dumpTo(std::string& out) const {
    switch (type_) {
        case Type::Null: out += "null"; break;
        case Type::Bool: out += b_ ? "true" : "false"; break;
        case Type::Int: out += std::to_string(i_); break;
        case Type::Double: {
            if (!std::isfinite(d_)) { out += "null"; break; }
            char buf[64];
            std::snprintf(buf, sizeof buf, "%.6g", d_);
            out += buf;
            break;
        }
        case Type::String: escapeTo(s_, out); break;
        case Type::Array: {
            out.push_back('[');
            for (size_t i = 0; i < arr_.size(); ++i) {
                if (i) out.push_back(',');
                arr_[i].dumpTo(out);
            }
            out.push_back(']');
            break;
        }
        case Type::Object: {
            out.push_back('{');
            for (size_t i = 0; i < obj_.size(); ++i) {
                if (i) out.push_back(',');
                escapeTo(obj_[i].first, out);
                out.push_back(':');
                obj_[i].second.dumpTo(out);
            }
            out.push_back('}');
            break;
        }
    }
}

std::string Json::dump() const {
    std::string out;
    dumpTo(out);
    return out;
}

namespace {

class Parser {
public:
    explicit Parser(const std::string& t) : t_(t) {}

    Json parseDocument() {
        skipWs();
        Json v = parseValue(0);
        skipWs();
        if (p_ != t_.size()) fail("trailing characters");
        return v;
    }

private:
    [[noreturn]] void fail(const std::string& what) {
        throw std::runtime_error("JSON parse error at offset " + std::to_string(p_) + ": " + what);
    }

    void skipWs() {
        while (p_ < t_.size() && (t_[p_] == ' ' || t_[p_] == '\t' || t_[p_] == '\n' || t_[p_] == '\r')) ++p_;
    }

    bool consume(const char* lit) {
        size_t n = std::char_traits<char>::length(lit);
        if (t_.compare(p_, n, lit) == 0) { p_ += n; return true; }
        return false;
    }

    Json parseValue(int depth) {
        if (depth > 64) fail("nesting too deep");
        if (p_ >= t_.size()) fail("unexpected end of input");
        char c = t_[p_];
        if (c == '{') return parseObject(depth);
        if (c == '[') return parseArray(depth);
        if (c == '"') return Json(parseString());
        if (consume("true")) return Json(true);
        if (consume("false")) return Json(false);
        if (consume("null")) return Json(nullptr);
        if (c == '-' || (c >= '0' && c <= '9')) return parseNumber();
        fail(std::string("unexpected character '") + c + "'");
    }

    Json parseObject(int depth) {
        ++p_;  // '{'
        Json obj = Json::object();
        skipWs();
        if (p_ < t_.size() && t_[p_] == '}') { ++p_; return obj; }
        for (;;) {
            skipWs();
            if (p_ >= t_.size() || t_[p_] != '"') fail("expected object key");
            std::string key = parseString();
            if (obj.has(key)) fail("duplicate key '" + key + "'");
            skipWs();
            if (p_ >= t_.size() || t_[p_] != ':') fail("expected ':'");
            ++p_;
            skipWs();
            obj.set(key, parseValue(depth + 1));
            skipWs();
            if (p_ < t_.size() && t_[p_] == ',') { ++p_; continue; }
            if (p_ < t_.size() && t_[p_] == '}') { ++p_; return obj; }
            fail("expected ',' or '}'");
        }
    }

    Json parseArray(int depth) {
        ++p_;  // '['
        Json arr = Json::array();
        skipWs();
        if (p_ < t_.size() && t_[p_] == ']') { ++p_; return arr; }
        for (;;) {
            skipWs();
            arr.push(parseValue(depth + 1));
            skipWs();
            if (p_ < t_.size() && t_[p_] == ',') { ++p_; continue; }
            if (p_ < t_.size() && t_[p_] == ']') { ++p_; return arr; }
            fail("expected ',' or ']'");
        }
    }

    static void appendUtf8(std::string& out, unsigned cp) {
        if (cp < 0x80) {
            out.push_back(static_cast<char>(cp));
        } else if (cp < 0x800) {
            out.push_back(static_cast<char>(0xC0 | (cp >> 6)));
            out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
        } else if (cp < 0x10000) {
            out.push_back(static_cast<char>(0xE0 | (cp >> 12)));
            out.push_back(static_cast<char>(0x80 | ((cp >> 6) & 0x3F)));
            out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
        } else {
            out.push_back(static_cast<char>(0xF0 | (cp >> 18)));
            out.push_back(static_cast<char>(0x80 | ((cp >> 12) & 0x3F)));
            out.push_back(static_cast<char>(0x80 | ((cp >> 6) & 0x3F)));
            out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
        }
    }

    unsigned parseHex4() {
        if (p_ + 4 > t_.size()) fail("truncated \\u escape");
        unsigned v = 0;
        for (int i = 0; i < 4; ++i) {
            char c = t_[p_++];
            v <<= 4;
            if (c >= '0' && c <= '9') v |= static_cast<unsigned>(c - '0');
            else if (c >= 'a' && c <= 'f') v |= static_cast<unsigned>(c - 'a' + 10);
            else if (c >= 'A' && c <= 'F') v |= static_cast<unsigned>(c - 'A' + 10);
            else fail("bad hex digit in \\u escape");
        }
        return v;
    }

    std::string parseString() {
        ++p_;  // opening quote
        std::string out;
        while (p_ < t_.size()) {
            char c = t_[p_++];
            if (c == '"') return out;
            if (static_cast<unsigned char>(c) < 0x20) fail("control character in string");
            if (c != '\\') { out.push_back(c); continue; }
            if (p_ >= t_.size()) fail("truncated escape");
            char e = t_[p_++];
            switch (e) {
                case '"': out.push_back('"'); break;
                case '\\': out.push_back('\\'); break;
                case '/': out.push_back('/'); break;
                case 'b': out.push_back('\b'); break;
                case 'f': out.push_back('\f'); break;
                case 'n': out.push_back('\n'); break;
                case 'r': out.push_back('\r'); break;
                case 't': out.push_back('\t'); break;
                case 'u': {
                    unsigned cp = parseHex4();
                    if (cp >= 0xD800 && cp <= 0xDBFF) {
                        if (!consume("\\u")) fail("unpaired surrogate");
                        unsigned lo = parseHex4();
                        if (lo < 0xDC00 || lo > 0xDFFF) fail("bad low surrogate");
                        cp = 0x10000 + ((cp - 0xD800) << 10) + (lo - 0xDC00);
                    }
                    appendUtf8(out, cp);
                    break;
                }
                default: fail("unknown escape");
            }
        }
        fail("unterminated string");
    }

    Json parseNumber() {
        size_t start = p_;
        if (t_[p_] == '-') ++p_;
        bool isFloat = false;
        while (p_ < t_.size()) {
            char c = t_[p_];
            if (c >= '0' && c <= '9') { ++p_; continue; }
            if (c == '.' || c == 'e' || c == 'E' || c == '+' || c == '-') { isFloat = true; ++p_; continue; }
            break;
        }
        std::string num = t_.substr(start, p_ - start);
        if (num == "-" || num.empty()) fail("bad number");
        char* end = nullptr;
        if (!isFloat) {
            errno = 0;
            long long v = std::strtoll(num.c_str(), &end, 10);
            if (errno != 0 || *end != '\0') fail("integer out of range: " + num);
            return Json(v);
        }
        double d = std::strtod(num.c_str(), &end);
        if (*end != '\0' || !std::isfinite(d)) fail("bad number: " + num);
        return Json(d);
    }

    const std::string& t_;
    size_t p_ = 0;
};

}  // namespace

Json Json::parse(const std::string& text) {
    // Skip a UTF-8 BOM, which Windows editors like to add.
    if (text.size() >= 3 && static_cast<unsigned char>(text[0]) == 0xEF &&
        static_cast<unsigned char>(text[1]) == 0xBB && static_cast<unsigned char>(text[2]) == 0xBF) {
        return Parser(text.substr(3)).parseDocument();
    }
    return Parser(text).parseDocument();
}

std::string hex32(uint32_t v) {
    char buf[16];
    std::snprintf(buf, sizeof buf, "0x%08X", v);
    return buf;
}

}  // namespace nvtune
