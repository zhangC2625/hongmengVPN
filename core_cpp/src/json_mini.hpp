#ifndef NATIVE_CORE_JSON_MINI_HPP
#define NATIVE_CORE_JSON_MINI_HPP

#include <cctype>
#include <cstdint>
#include <cstdlib>
#include <map>
#include <string>
#include <vector>

namespace ncore {

struct JsonValue {
    enum class Type { Null, Bool, Number, String, Array, Object };

    Type type = Type::Null;
    bool boolVal = false;
    double numVal = 0.0;
    std::string strVal;
    std::vector<JsonValue> arrVal;
    std::map<std::string, JsonValue> objVal;

    bool isNull() const { return type == Type::Null; }
    bool isBool() const { return type == Type::Bool; }
    bool isNumber() const { return type == Type::Number; }
    bool isString() const { return type == Type::String; }
    bool isArray() const { return type == Type::Array; }
    bool isObject() const { return type == Type::Object; }

    const JsonValue *find(const std::string &k) const {
        if (!isObject()) return nullptr;
        auto it = objVal.find(k);
        return it == objVal.end() ? nullptr : &it->second;
    }

    std::string getString(const std::string &k, const std::string &def = "") const {
        const auto *v = find(k);
        return (v && v->isString()) ? v->strVal : def;
    }

    bool getBool(const std::string &k, bool def = false) const {
        const auto *v = find(k);
        return (v && v->isBool()) ? v->boolVal : def;
    }

    int64_t getInt(const std::string &k, int64_t def = 0) const {
        const auto *v = find(k);
        return (v && v->isNumber()) ? static_cast<int64_t>(v->numVal) : def;
    }
};

class JsonParser {
public:
    static bool parse(const std::string &input, JsonValue &out, std::string &err) {
        JsonParser p(input);
        p.skipWs();
        if (!p.parseValue(out, 0)) {
            err = p.err_.empty() ? "invalid json" : p.err_;
            return false;
        }
        p.skipWs();
        if (p.pos_ != p.s_.size()) {
            err = "trailing characters after json root";
            return false;
        }
        return true;
    }

    static std::string escape(const std::string &s) {
        std::string out;
        out.reserve(s.size() + 4);
        for (unsigned char c : s) {
            switch (c) {
                case '"': out += "\\\""; break;
                case '\\': out += "\\\\"; break;
                case '\b': out += "\\b"; break;
                case '\f': out += "\\f"; break;
                case '\n': out += "\\n"; break;
                case '\r': out += "\\r"; break;
                case '\t': out += "\\t"; break;
                default:
                    if (c < 0x20) {
                        char buf[8];
                        std::snprintf(buf, sizeof(buf), "\\u%04x", c);
                        out += buf;
                    } else {
                        out.push_back(static_cast<char>(c));
                    }
                    break;
            }
        }
        return out;
    }

private:
    explicit JsonParser(const std::string &s) : s_(s) {}

    void skipWs() {
        while (pos_ < s_.size() && (s_[pos_] == ' ' || s_[pos_] == '\t' || s_[pos_] == '\r' || s_[pos_] == '\n')) {
            ++pos_;
        }
    }

    bool parseValue(JsonValue &v, int depth) {
        if (depth > 64) {
            err_ = "json nesting too deep";
            return false;
        }
        skipWs();
        if (pos_ >= s_.size()) {
            err_ = "unexpected end of json";
            return false;
        }
        char c = s_[pos_];
        if (c == '{') return parseObject(v, depth + 1);
        if (c == '[') return parseArray(v, depth + 1);
        if (c == '"') {
            v.type = JsonValue::Type::String;
            return parseString(v.strVal);
        }
        if (c == 't' && s_.compare(pos_, 4, "true") == 0) {
            pos_ += 4;
            v.type = JsonValue::Type::Bool;
            v.boolVal = true;
            return true;
        }
        if (c == 'f' && s_.compare(pos_, 5, "false") == 0) {
            pos_ += 5;
            v.type = JsonValue::Type::Bool;
            v.boolVal = false;
            return true;
        }
        if (c == 'n' && s_.compare(pos_, 4, "null") == 0) {
            pos_ += 4;
            v.type = JsonValue::Type::Null;
            return true;
        }
        if (c == '-' || std::isdigit(static_cast<unsigned char>(c))) {
            return parseNumber(v);
        }
        err_ = std::string("unexpected token at offset ") + std::to_string(pos_);
        return false;
    }

    static bool hexVal(char c, uint32_t &out) {
        if (c >= '0' && c <= '9') { out = c - '0'; return true; }
        if (c >= 'a' && c <= 'f') { out = 10 + (c - 'a'); return true; }
        if (c >= 'A' && c <= 'F') { out = 10 + (c - 'A'); return true; }
        return false;
    }

    static void appendUtf8(std::string &out, uint32_t cp) {
        if (cp <= 0x7F) {
            out.push_back(static_cast<char>(cp));
        } else if (cp <= 0x7FF) {
            out.push_back(static_cast<char>(0xC0 | (cp >> 6)));
            out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
        } else if (cp <= 0xFFFF) {
            out.push_back(static_cast<char>(0xE0 | (cp >> 12)));
            out.push_back(static_cast<char>(0x80 | ((cp >> 6) & 0x3F)));
            out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
        } else if (cp <= 0x10FFFF) {
            out.push_back(static_cast<char>(0xF0 | (cp >> 18)));
            out.push_back(static_cast<char>(0x80 | ((cp >> 12) & 0x3F)));
            out.push_back(static_cast<char>(0x80 | ((cp >> 6) & 0x3F)));
            out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
        }
    }

    bool parseHex4(uint32_t &val) {
        if (pos_ + 4 > s_.size()) return false;
        val = 0;
        for (int i = 0; i < 4; ++i) {
            uint32_t d = 0;
            if (!hexVal(s_[pos_ + i], d)) return false;
            val = (val << 4) | d;
        }
        pos_ += 4;
        return true;
    }

    bool parseString(std::string &out) {
        out.clear();
        if (pos_ >= s_.size() || s_[pos_] != '"') return false;
        ++pos_;
        while (pos_ < s_.size()) {
            unsigned char c = static_cast<unsigned char>(s_[pos_++]);
            if (c == '"') return true;
            if (c == '\\') {
                if (pos_ >= s_.size()) {
                    err_ = "unterminated escape";
                    return false;
                }
                char e = s_[pos_++];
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
                        uint32_t cp = 0;
                        if (!parseHex4(cp)) {
                            err_ = "invalid unicode escape";
                            return false;
                        }
                        if (cp >= 0xD800 && cp <= 0xDBFF && pos_ + 2 <= s_.size() &&
                            s_[pos_] == '\\' && s_[pos_ + 1] == 'u') {
                            pos_ += 2;
                            uint32_t low = 0;
                            if (!parseHex4(low) || low < 0xDC00 || low > 0xDFFF) {
                                err_ = "invalid surrogate pair";
                                return false;
                            }
                            cp = 0x10000 + (((cp - 0xD800) << 10) | (low - 0xDC00));
                        }
                        appendUtf8(out, cp);
                        break;
                    }
                    default:
                        err_ = "invalid escape sequence";
                        return false;
                }
            } else {
                out.push_back(static_cast<char>(c));
            }
        }
        err_ = "unterminated string";
        return false;
    }

    bool parseNumber(JsonValue &v) {
        const char *start = s_.c_str() + pos_;
        char *end = nullptr;
        double num = std::strtod(start, &end);
        if (end == start) {
            err_ = "invalid number";
            return false;
        }
        pos_ = static_cast<size_t>(end - s_.c_str());
        v.type = JsonValue::Type::Number;
        v.numVal = num;
        return true;
    }

    bool parseArray(JsonValue &v, int depth) {
        v.type = JsonValue::Type::Array;
        ++pos_; // skip '['
        skipWs();
        if (pos_ < s_.size() && s_[pos_] == ']') {
            ++pos_;
            return true;
        }
        while (pos_ < s_.size()) {
            JsonValue elem;
            if (!parseValue(elem, depth)) return false;
            v.arrVal.push_back(std::move(elem));
            skipWs();
            if (pos_ >= s_.size()) break;
            if (s_[pos_] == ']') {
                ++pos_;
                return true;
            }
            if (s_[pos_] != ',') {
                err_ = "expected ',' or ']' in array";
                return false;
            }
            ++pos_;
        }
        err_ = "unterminated array";
        return false;
    }

    bool parseObject(JsonValue &v, int depth) {
        v.type = JsonValue::Type::Object;
        ++pos_; // skip '{'
        skipWs();
        if (pos_ < s_.size() && s_[pos_] == '}') {
            ++pos_;
            return true;
        }
        while (pos_ < s_.size()) {
            skipWs();
            std::string key;
            if (!parseString(key)) {
                if (err_.empty()) err_ = "expected object key string";
                return false;
            }
            skipWs();
            if (pos_ >= s_.size() || s_[pos_] != ':') {
                err_ = "expected ':' after object key";
                return false;
            }
            ++pos_;
            JsonValue val;
            if (!parseValue(val, depth)) return false;
            v.objVal[std::move(key)] = std::move(val);
            skipWs();
            if (pos_ >= s_.size()) break;
            if (s_[pos_] == '}') {
                ++pos_;
                return true;
            }
            if (s_[pos_] != ',') {
                err_ = "expected ',' or '}' in object";
                return false;
            }
            ++pos_;
        }
        err_ = "unterminated object";
        return false;
    }

    const std::string &s_;
    size_t pos_ = 0;
    std::string err_;
};

} // namespace ncore

#endif /* NATIVE_CORE_JSON_MINI_HPP */
