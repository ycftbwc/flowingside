#pragma once

#include <cstdint>
#include <cstring>
#include <initializer_list>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include <variant>
#include <vector>

namespace fs_app {

struct Json;
struct JsonKv;
using JsonArray = std::vector<Json>;

struct FlatJsonObject {
    using value_type = JsonKv;
    using iterator = std::vector<JsonKv>::iterator;
    using const_iterator = std::vector<JsonKv>::const_iterator;

    FlatJsonObject();
    ~FlatJsonObject();
    FlatJsonObject(const FlatJsonObject&);
    FlatJsonObject(FlatJsonObject&&) noexcept;
    FlatJsonObject& operator=(const FlatJsonObject&);
    FlatJsonObject& operator=(FlatJsonObject&&) noexcept;
    FlatJsonObject(std::initializer_list<JsonKv> init);

    iterator begin();
    iterator end();
    const_iterator begin() const;
    const_iterator end() const;
    const_iterator cbegin() const;
    const_iterator cend() const;

    bool empty() const;
    size_t size() const;
    void reserve(size_t n);
    void clear();

    iterator find(std::string_view key);
    const_iterator find(std::string_view key) const;
    bool contains(std::string_view key) const;
    size_t erase(std::string_view key);

    std::pair<iterator, bool> emplace(std::string key, Json val);
    std::pair<iterator, bool> insert_or_assign(std::string key, Json val);
    void emplace_back_unchecked(std::string key, Json val);
    void emplace_back_sv(std::string_view key, Json val);

    Json& operator[](std::string_view key);
    Json& operator[](const std::string& key);

private:
    std::vector<JsonKv> entries_;
};

using JsonObject = FlatJsonObject;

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

    bool is_null() const { return data.index() == 0; }
    bool is_bool() const { return data.index() == 1; }
    bool is_int() const { return data.index() == 2; }
    bool is_double() const { return data.index() == 3; }
    bool is_number() const { return is_int() || is_double(); }
    bool is_string() const { return data.index() == 4; }
    bool is_array() const { return data.index() == 5; }
    bool is_object() const { return data.index() == 6; }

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

    bool contains(std::string_view key) const;
    const Json& get(std::string_view key) const;
    Json& operator[](const std::string& key);
    Json& operator[](const char* key) {
        return (*this)[std::string_view(key ? key : "")];
    }
    Json& operator[](std::string_view key);
    void push_back(Json v) {
        as_array_mut().push_back(std::move(v));
    }

    std::string dump(int indent = -1) const;
    static Json parse(std::string_view input);
};

struct JsonKv {
    std::string first;
    Json second;
};

inline FlatJsonObject::FlatJsonObject() = default;
inline FlatJsonObject::~FlatJsonObject() = default;
inline FlatJsonObject::FlatJsonObject(const FlatJsonObject&) = default;
inline FlatJsonObject::FlatJsonObject(FlatJsonObject&&) noexcept = default;
inline FlatJsonObject& FlatJsonObject::operator=(const FlatJsonObject&) = default;
inline FlatJsonObject& FlatJsonObject::operator=(FlatJsonObject&&) noexcept = default;
inline FlatJsonObject::FlatJsonObject(std::initializer_list<JsonKv> init) {
    entries_.reserve(init.size());
    for (const auto& kv : init) {
        insert_or_assign(kv.first, kv.second);
    }
}

inline FlatJsonObject::iterator FlatJsonObject::begin() { return entries_.begin(); }
inline FlatJsonObject::iterator FlatJsonObject::end() { return entries_.end(); }
inline FlatJsonObject::const_iterator FlatJsonObject::begin() const { return entries_.begin(); }
inline FlatJsonObject::const_iterator FlatJsonObject::end() const { return entries_.end(); }
inline FlatJsonObject::const_iterator FlatJsonObject::cbegin() const { return entries_.cbegin(); }
inline FlatJsonObject::const_iterator FlatJsonObject::cend() const { return entries_.cend(); }

inline bool FlatJsonObject::empty() const { return entries_.empty(); }
inline size_t FlatJsonObject::size() const { return entries_.size(); }
inline void FlatJsonObject::reserve(size_t n) { entries_.reserve(n); }
inline void FlatJsonObject::clear() { entries_.clear(); }

inline FlatJsonObject::iterator FlatJsonObject::find(std::string_view key) {
    const size_t klen = key.size();
    const char* kdata = key.data();
    for (auto it = entries_.begin(); it != entries_.end(); ++it) {
        if (it->first.size() == klen &&
            (klen == 0 || (it->first[0] == kdata[0] && std::memcmp(it->first.data(), kdata, klen) == 0))) {
            return it;
        }
    }
    return entries_.end();
}

inline FlatJsonObject::const_iterator FlatJsonObject::find(std::string_view key) const {
    const size_t klen = key.size();
    const char* kdata = key.data();
    for (auto it = entries_.begin(); it != entries_.end(); ++it) {
        if (it->first.size() == klen &&
            (klen == 0 || (it->first[0] == kdata[0] && std::memcmp(it->first.data(), kdata, klen) == 0))) {
            return it;
        }
    }
    return entries_.end();
}

inline bool FlatJsonObject::contains(std::string_view key) const {
    return find(key) != entries_.end();
}

inline size_t FlatJsonObject::erase(std::string_view key) {
    auto it = find(key);
    if (it == entries_.end()) return 0;
    entries_.erase(it);
    return 1;
}

inline std::pair<FlatJsonObject::iterator, bool> FlatJsonObject::emplace(std::string key, Json val) {
    auto it = find(key);
    if (it != entries_.end()) return {it, false};
    entries_.push_back(JsonKv{std::move(key), std::move(val)});
    return {entries_.end() - 1, true};
}

inline std::pair<FlatJsonObject::iterator, bool> FlatJsonObject::insert_or_assign(std::string key, Json val) {
    auto it = find(key);
    if (it != entries_.end()) {
        it->second = std::move(val);
        return {it, false};
    }
    entries_.push_back(JsonKv{std::move(key), std::move(val)});
    return {entries_.end() - 1, true};
}

inline void FlatJsonObject::emplace_back_unchecked(std::string key, Json val) {
    entries_.push_back(JsonKv{std::move(key), std::move(val)});
}

inline void FlatJsonObject::emplace_back_sv(std::string_view key, Json val) {
    entries_.push_back(JsonKv{std::string(key), std::move(val)});
}

inline Json& FlatJsonObject::operator[](std::string_view key) {
    auto it = find(key);
    if (it != entries_.end()) return it->second;
    entries_.push_back(JsonKv{std::string(key), Json{}});
    return entries_.back().second;
}

inline Json& FlatJsonObject::operator[](const std::string& key) {
    return (*this)[std::string_view(key)];
}

inline bool Json::contains(std::string_view key) const {
    if (auto p = std::get_if<JsonObject>(&data)) return p->contains(key);
    return false;
}

inline const Json& Json::get(std::string_view key) const {
    static const Json null_json;
    if (auto p = std::get_if<JsonObject>(&data)) {
        auto it = p->find(key);
        if (it != p->end()) return it->second;
    }
    return null_json;
}

inline Json& Json::operator[](const std::string& key) {
    return as_object_mut()[std::string_view(key)];
}

inline Json& Json::operator[](std::string_view key) {
    return as_object_mut()[key];
}

}  // namespace fs_app
