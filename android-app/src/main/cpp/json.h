#pragma once

// Minimal self-contained JSON parser/writer for the AndroWIN native engine.
// Supports objects, arrays, strings, numbers, booleans and null — enough for
// VmConfiguration files and QMP messages. No external dependencies (GLib is
// not guaranteed available inside the Android app process).

#include <cctype>
#include <cmath>
#include <cstring>
#include <map>
#include <memory>
#include <stdexcept>
#include <string>
#include <vector>

namespace androwin::json {

class Value;
using Object = std::map<std::string, Value>;
using Array = std::vector<Value>;

class Value {
public:
    enum class Type { Null, Bool, Number, String, Array, Object };

    Value() : type_(Type::Null) {}
    Value(std::nullptr_t) : type_(Type::Null) {}
    Value(bool b) : type_(Type::Bool), bool_(b) {}
    Value(double n) : type_(Type::Number), num_(n) {}
    Value(int n) : type_(Type::Number), num_(n) {}
    Value(long n) : type_(Type::Number), num_(static_cast<double>(n)) {}
    Value(const char* s) : type_(Type::String), str_(s) {}
    Value(std::string s) : type_(Type::String), str_(std::move(s)) {}
    Value(Array a) : type_(Type::Array), arr_(std::move(a)) {}
    Value(Object o) : type_(Type::Object), obj_(std::move(o)) {}

    Type type() const { return type_; }
    bool isNull() const { return type_ == Type::Null; }
    bool isBool() const { return type_ == Type::Bool; }
    bool isNumber() const { return type_ == Type::Number; }
    bool isString() const { return type_ == Type::String; }
    bool isArray() const { return type_ == Type::Array; }
    bool isObject() const { return type_ == Type::Object; }

    bool asBool(bool def = false) const { return isBool() ? bool_ : def; }
    double asNumber(double def = 0) const { return isNumber() ? num_ : def; }
    long asLong(long def = 0) const { return isNumber() ? static_cast<long>(num_) : def; }
    const std::string& asString() const {
        static const std::string empty;
        return isString() ? str_ : empty;
    }
    const Array& asArray() const { static const Array empty; return isArray() ? arr_ : empty; }
    const Object& asObject() const { static const Object empty; return isObject() ? obj_ : empty; }

    // Object access helpers -------------------------------------------------
    bool has(const std::string& key) const {
        return isObject() && obj_.find(key) != obj_.end();
    }
    const Value& operator[](const std::string& key) const {
        static const Value nullValue;
        if (!isObject()) return nullValue;
        auto it = obj_.find(key);
        return it == obj_.end() ? nullValue : it->second;
    }

    std::string dump() const { return dumpImpl(false); }
    std::string dumpPretty() const { return dumpImpl(true); }

    // -----------------------------------------------------------------------
    static Value parse(const std::string& text) {
        Parser p(text);
        Value v = p.parseValue();
        p.skipWs();
        if (!p.eof()) throw std::runtime_error("JSON: trailing characters");
        return v;
    }

private:
    std::string dumpImpl(bool pretty, int depth = 0) const {
        switch (type_) {
            case Type::Null: return "null";
            case Type::Bool: return bool_ ? "true" : "false";
            case Type::Number: {
                double integral;
                if (std::modf(num_, &integral) == 0.0 && std::abs(num_) < 1e15) {
                    return std::to_string(static_cast<long>(num_));
                }
                return std::to_string(num_);
            }
            case Type::String: return quote(str_);
            case Type::Array: {
                std::string out = "[";
                for (size_t i = 0; i < arr_.size(); ++i) {
                    if (i) out += ",";
                    if (pretty) out += "\n" + std::string((depth + 1) * 2, ' ');
                    out += arr_[i].dumpImpl(pretty, depth + 1);
                }
                if (pretty && !arr_.empty()) out += "\n" + std::string(depth * 2, ' ');
                return out + "]";
            }
            case Type::Object: {
                std::string out = "{";
                bool first = true;
                for (const auto& [k, v] : obj_) {
                    if (!first) out += ",";
                    first = false;
                    if (pretty) out += "\n" + std::string((depth + 1) * 2, ' ');
                    out += quote(k) + (pretty ? ": " : ":") + v.dumpImpl(pretty, depth + 1);
                }
                if (pretty && !obj_.empty()) out += "\n" + std::string(depth * 2, ' ');
                return out + "}";
            }
        }
        return "null";
    }

    static std::string quote(const std::string& s) {
        std::string out = "\"";
        for (char c : s) {
            switch (c) {
                case '"': out += "\\\""; break;
                case '\\': out += "\\\\"; break;
                case '\n': out += "\\n"; break;
                case '\r': out += "\\r"; break;
                case '\t': out += "\\t"; break;
                default:
                    if (static_cast<unsigned char>(c) < 0x20) {
                        char buf[8];
                        snprintf(buf, sizeof buf, "\\u%04x", c);
                        out += buf;
                    } else {
                        out += c;
                    }
            }
        }
        return out + "\"";
    }

    class Parser {
    public:
        explicit Parser(const std::string& text) : s_(text) {}

        void skipWs() { while (!eof() && std::isspace(static_cast<unsigned char>(s_[pos_]))) ++pos_; }
        bool eof() const { return pos_ >= s_.size(); }

        Value parseValue() {
            skipWs();
            if (eof()) throw std::runtime_error("JSON: unexpected end");
            char c = s_[pos_];
            switch (c) {
                case '{': return parseObject();
                case '[': return parseArray();
                case '"': return Value(parseString());
                case 't': expect("true"); return Value(true);
                case 'f': expect("false"); return Value(false);
                case 'n': expect("null"); return Value(nullptr);
                default: return parseNumber();
            }
        }

    private:
        Value parseObject() {
            ++pos_; // {
            Object obj;
            skipWs();
            if (!eof() && s_[pos_] == '}') { ++pos_; return Value(std::move(obj)); }
            while (true) {
                skipWs();
                if (eof() || s_[pos_] != '"') throw std::runtime_error("JSON: expected key");
                std::string key = parseString();
                skipWs();
                if (eof() || s_[pos_] != ':') throw std::runtime_error("JSON: expected ':'");
                ++pos_;
                obj[key] = parseValue();
                skipWs();
                if (eof()) throw std::runtime_error("JSON: unterminated object");
                if (s_[pos_] == ',') { ++pos_; continue; }
                if (s_[pos_] == '}') { ++pos_; return Value(std::move(obj)); }
                throw std::runtime_error("JSON: expected ',' or '}'");
            }
        }

        Value parseArray() {
            ++pos_; // [
            Array arr;
            skipWs();
            if (!eof() && s_[pos_] == ']') { ++pos_; return Value(std::move(arr)); }
            while (true) {
                arr.push_back(parseValue());
                skipWs();
                if (eof()) throw std::runtime_error("JSON: unterminated array");
                if (s_[pos_] == ',') { ++pos_; continue; }
                if (s_[pos_] == ']') { ++pos_; return Value(std::move(arr)); }
                throw std::runtime_error("JSON: expected ',' or ']'");
            }
        }

        std::string parseString() {
            ++pos_; // "
            std::string out;
            while (!eof()) {
                char c = s_[pos_++];
                if (c == '"') return out;
                if (c == '\\') {
                    if (eof()) break;
                    char e = s_[pos_++];
                    switch (e) {
                        case '"': out += '"'; break;
                        case '\\': out += '\\'; break;
                        case '/': out += '/'; break;
                        case 'n': out += '\n'; break;
                        case 'r': out += '\r'; break;
                        case 't': out += '\t'; break;
                        case 'b': out += '\b'; break;
                        case 'f': out += '\f'; break;
                        case 'u': {
                            if (pos_ + 4 > s_.size()) throw std::runtime_error("JSON: bad \\u");
                            std::string hex = s_.substr(pos_, 4);
                            pos_ += 4;
                            out += static_cast<char>(std::stoul(hex, nullptr, 16) & 0xFF);
                            break;
                        }
                        default: throw std::runtime_error("JSON: bad escape");
                    }
                } else {
                    out += c;
                }
            }
            throw std::runtime_error("JSON: unterminated string");
        }

        Value parseNumber() {
            size_t start = pos_;
            if (!eof() && (s_[pos_] == '-' || s_[pos_] == '+')) ++pos_;
            while (!eof() && (std::isdigit(static_cast<unsigned char>(s_[pos_])) ||
                              s_[pos_] == '.' || s_[pos_] == 'e' || s_[pos_] == 'E' ||
                              s_[pos_] == '-' || s_[pos_] == '+')) {
                ++pos_;
            }
            if (start == pos_) throw std::runtime_error("JSON: bad value");
            return Value(std::stod(s_.substr(start, pos_ - start)));
        }

        void expect(const char* lit) {
            size_t len = std::strlen(lit);
            if (s_.compare(pos_, len, lit) != 0) throw std::runtime_error("JSON: bad literal");
            pos_ += len;
        }

        const std::string& s_;
        size_t pos_ = 0;
    };

    Type type_;
    bool bool_ = false;
    double num_ = 0;
    std::string str_;
    Array arr_;
    Object obj_;
};

} // namespace androwin::json
