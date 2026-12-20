#pragma once

#include <cstdint>
#include <functional>
#include <map>
#include <stdexcept>
#include <string>
#include <string_view>
#include <variant>
#include <vector>

namespace fs_app {

struct Json;
using JsonArray = std::vector<Json>;
using JsonObject = std::map<std::string, Json, std::less<>>;

struct Json {
    using Variant = std::variant<std::nullptr_t, bool, int64_t, double, std::string, JsonArray, JsonObject>;
    Variant data;

    Json() : data(nullptr) {}
    Json(std::nullptr_t) : data(nullptr) {}
    Json(bool b) : data(b) {}
    Json(int i) : data(static_cast<int64_t>(i)) {}
    Json(int64_t i) : data(i) {}
    Json(uint64_t i) : data(static_cast<int64_t>(i)) {}
    Json(double d) : data(d) {}
    Json(const char* s) : data(std::string(s ? s : "")) {}
    Json(std::string s) : data(std::move(s)) {}
    Json(std::string_view s) : data(std::string(s)) {}
    Json(JsonArray a) : data(std::move(a)) {}
    Json(JsonObject o) : data(std::move(o)) {}

    static Json array() { return Json(JsonArray{}); }
    static Json object() { return Json(JsonObject{}); }

    bool is_null() const { return std::holds_alternative<std::nullptr_t>(data); }
    bool is_bool() const { return std::holds_alternative<bool>(data); }
    bool is_int() const { return std::holds_alternative<int64_t>(data); }
    bool is_double() const { return std::holds_alternative<double>(data); }
    bool is_number() const { return is_int() || is_double(); }
    bool is_string() const { return std::holds_alternative<std::string>(data); }
    bool is_array() const { return std::holds_alternative<JsonArray>(data); }
    bool is_object() const { return std::holds_alternative<JsonObject>(data); }

    bool as_bool(bool def = false) const {
        if (auto p = std::get_if<bool>(&data)) return *p;
        return def;
    }
    int64_t as_int(int64_t def = 0) const {
        if (auto p = std::get_if<int64_t>(&data)) return *p;
        if (auto p = std::get_if<double>(&data)) return static_cast<int64_t>(*p);
        return def;
    }
    double as_double(double def = 0.0) const {
        if (auto p = std::get_if<double>(&data)) return *p;
        if (auto p = std::get_if<int64_t>(&data)) return static_cast<double>(*p);
        return def;
    }
    const std::string& as_string() const {
        static const std::string empty;
        if (auto p = std::get_if<std::string>(&data)) return *p;
        return empty;
    }
    std::string as_string_or(std::string_view def) const {
        if (auto p = std::get_if<std::string>(&data)) return *p;
        return std::string(def);
    }
    const JsonArray& as_array() const {
        static const JsonArray empty;
        if (auto p = std::get_if<JsonArray>(&data)) return *p;
        return empty;
    }
    JsonArray& as_array_mut() {
        if (!is_array()) data = JsonArray{};
        return std::get<JsonArray>(data);
    }
    const JsonObject& as_object() const {
        static const JsonObject empty;
        if (auto p = std::get_if<JsonObject>(&data)) return *p;
        return empty;
    }
    JsonObject& as_object_mut() {
        if (!is_object()) data = JsonObject{};
        return std::get<JsonObject>(data);
    }

    bool contains(std::string_view key) const {
        if (auto p = std::get_if<JsonObject>(&data)) return p->find(key) != p->end();
        return false;
    }
    const Json& get(std::string_view key) const {
        static const Json null_json;
        if (auto p = std::get_if<JsonObject>(&data)) {
            auto it = p->find(key);
            if (it != p->end()) return it->second;
        }
        return null_json;
    }
    Json& operator[](const std::string& key) {
        return as_object_mut()[key];
    }
    Json& operator[](const char* key) {
        return (*this)[std::string_view(key ? key : "")];
    }
    Json& operator[](std::string_view key) {
        auto& obj = as_object_mut();
        auto it = obj.find(key);
        if (it != obj.end()) return it->second;
        return obj.emplace(std::string(key), Json{}).first->second;
    }
    void push_back(Json v) {
        as_array_mut().push_back(std::move(v));
    }

    std::string dump(int indent = -1) const;
    static Json parse(std::string_view input);
};

}  // namespace fs_app
