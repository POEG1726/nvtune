// Minimal JSON value, parser and single-line writer.
// Kept deliberately small so the whole tool stays auditable without third-party code.
#pragma once

#include <cstdint>
#include <map>
#include <memory>
#include <string>
#include <utility>
#include <vector>

namespace nvtune {

class Json {
public:
    enum class Type { Null, Bool, Int, Double, String, Array, Object };

    Json() = default;
    Json(std::nullptr_t) {}
    Json(bool b) : type_(Type::Bool), b_(b) {}
    Json(int v) : type_(Type::Int), i_(v) {}
    Json(unsigned v) : type_(Type::Int), i_(v) {}
    Json(long v) : type_(Type::Int), i_(v) {}
    Json(unsigned long v) : type_(Type::Int), i_(static_cast<int64_t>(v)) {}
    Json(long long v) : type_(Type::Int), i_(v) {}
    Json(unsigned long long v) : type_(Type::Int), i_(static_cast<int64_t>(v)) {}
    Json(double v) : type_(Type::Double), d_(v) {}
    Json(const char* s) : type_(Type::String), s_(s) {}
    Json(std::string s) : type_(Type::String), s_(std::move(s)) {}

    static Json array() { Json j; j.type_ = Type::Array; return j; }
    static Json object() { Json j; j.type_ = Type::Object; return j; }

    Type type() const { return type_; }
    bool isNull() const { return type_ == Type::Null; }
    bool isBool() const { return type_ == Type::Bool; }
    bool isNumber() const { return type_ == Type::Int || type_ == Type::Double; }
    bool isInt() const { return type_ == Type::Int; }
    bool isString() const { return type_ == Type::String; }
    bool isArray() const { return type_ == Type::Array; }
    bool isObject() const { return type_ == Type::Object; }

    bool asBool() const;
    int64_t asInt() const;     // throws if not an integral number
    double asDouble() const;   // accepts Int or Double
    const std::string& asString() const;

    // Array access.
    Json& push(Json v);
    size_t size() const;
    const Json& at(size_t i) const;
    const std::vector<Json>& items() const { return arr_; }

    // Object access. Keys keep insertion order so output is deterministic.
    Json& set(const std::string& key, Json v);
    bool has(const std::string& key) const;
    const Json* find(const std::string& key) const;
    Json* find(const std::string& key);
    const Json& get(const std::string& key) const;  // throws if missing
    const std::vector<std::pair<std::string, Json>>& members() const { return obj_; }

    std::string dump() const;  // compact, single line

    static Json parse(const std::string& text);  // throws std::runtime_error with position

private:
    void dumpTo(std::string& out) const;

    Type type_ = Type::Null;
    bool b_ = false;
    int64_t i_ = 0;
    double d_ = 0.0;
    std::string s_;
    std::vector<Json> arr_;
    std::vector<std::pair<std::string, Json>> obj_;
};

std::string hex32(uint32_t v);  // "0x2B8510DE"

}  // namespace nvtune
