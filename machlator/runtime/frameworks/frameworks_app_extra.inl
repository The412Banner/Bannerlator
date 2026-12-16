// Part of frameworks_core.cpp, after frameworks_core_extra.inl and frameworks_net.inl: what an application of its own
// engine asks of AppKit, Foundation, MetalKit and IOSurface beyond the sets above. Registered with the other extras
// (register_foundation_extras).
//
// Found with Path of Exile (0.3.81 log 075751), from the classes and functions the runtime did not have. Nothing of
// AppKit is drawn on the phone: panels answer "cancelled", texts go to the log. Compiled nibs are still not decoded;
// which classes a window, a controller and a view get is read from the class names in them.
namespace {

// =====================================================================================================================
// Helpers
// =====================================================================================================================
template <typename... A>
void invoke_block(void* blk, A... args) {
    void* fn = *reinterpret_cast<void**>(static_cast<uint8_t*>(blk) + 0x10);
    reinterpret_cast<void (*)(void*, A...)>(fn)(blk, args...);
}
// Runs `fn` once at the next turn of the main run loop.
void on_main_queue(std::function<void()> fn) {
    darwin_dispatch_async_f(darwin_dispatch_main_q, new std::function<void()>(std::move(fn)), +[](void* p) {
        auto* f = static_cast<std::function<void()>*>(p);
        (*f)();
        delete f;
    });
}
bool class_is_kind(const objc::ObjcClass* cls, const objc::ObjcClass* base) {
    for (; cls && base; cls = cls->superclass) {
        if (cls == base) return true;
    }
    return false;
}
// A class of the object's chain below `base` has `sel` itself: the game's subclass overrides it.
bool overrides(const void* obj, const objc::ObjcClass* base, const char* sel) {
    for (const objc::ObjcClass* c = obj ? objc::object_class(obj) : nullptr; c && c != base; c = c->superclass) {
        if (c->methods.find(std::string_view(sel)) != c->methods.end()) return true;
    }
    return false;
}
void release_any(void* obj) {
    if (obj) objc::release_object(static_cast<objc::ObjcObject*>(obj));
}
void* retain_any(void* obj) {
    if (obj) objc::retain_object(static_cast<objc::ObjcObject*>(obj));
    return obj;
}
void* new_text(const std::string& s) { return objc::autorelease_owed(make_nsstring(s)); }
void set_cocoa_error(void** error, int64_t code, const std::string& text) {
    if (!error) return;
    auto* info = new_dict();
    info->kv["NSLocalizedDescription"] = make_nsstring(text);
    *error = make_error(&g_cocoa_err, code, info);
}

// =====================================================================================================================
// JSON (NSJSONSerialization)
// =====================================================================================================================
class JsonReader {
public:
    JsonReader(const std::string& text, bool mutable_containers) : s_(text), mutable_(mutable_containers) {}
    // The value (+1), or nullptr with the reason in `error`.
    void* read(bool fragments, std::string* error) {
        if (s_.compare(0, 3, "\xEF\xBB\xBF") == 0) p_ = 3;
        skip_space();
        if (!fragments && p_ < s_.size() && s_[p_] != '{' && s_[p_] != '[') fail("JSON text did not start with array or object");
        void* v = error_.empty() ? value(0) : nullptr;
        skip_space();
        if (v && p_ != s_.size()) {
            release_any(v);
            v = nullptr;
            fail("Garbage at end");
        }
        if (!v) *error = error_ + " around character " + std::to_string(p_) + ".";
        return v;
    }

private:
    void fail(const char* why) {
        if (error_.empty()) error_ = why;
    }
    void skip_space() {
        while (p_ < s_.size() && (s_[p_] == ' ' || s_[p_] == '\t' || s_[p_] == '\n' || s_[p_] == '\r')) ++p_;
    }
    bool word(const char* w) {
        const size_t n = std::strlen(w);
        if (s_.compare(p_, n, w) != 0) return false;
        p_ += n;
        return true;
    }
    void* value(int depth) {
        if (depth > 512) {
            fail("Too many nested arrays or dictionaries");
            return nullptr;
        }
        skip_space();
        if (p_ >= s_.size()) {
            fail("Unexpected end of file");
            return nullptr;
        }
        switch (s_[p_]) {
            case '{': return object(depth);
            case '[': return array(depth);
            case '"': {
                std::string t;
                return string(t) ? make_nsstring(t) : nullptr;
            }
            case 't': if (word("true")) return g_cf_boolean_true_ptr; break;
            case 'f': if (word("false")) return g_cf_boolean_false_ptr; break;
            case 'n': if (word("null")) return retain_any(fw_msg(objc::lookup_class("NSNull"), "null")); break;
            default: return number();
        }
        fail("Invalid value");
        return nullptr;
    }
    void* number() {
        const size_t start = p_;
        const auto digits = [&] {
            const size_t from = p_;
            while (p_ < s_.size() && s_[p_] >= '0' && s_[p_] <= '9') ++p_;
            return p_ != from;
        };
        bool real = false;
        if (s_[p_] == '-') ++p_;
        const size_t first = p_;
        if (!digits() || (s_[first] == '0' && p_ - first > 1)) {
            fail("Invalid value");
            return nullptr;
        }
        if (p_ < s_.size() && s_[p_] == '.') {
            real = true;
            ++p_;
            if (!digits()) return fail("Number with no digits after the decimal point"), nullptr;
        }
        if (p_ < s_.size() && (s_[p_] == 'e' || s_[p_] == 'E')) {
            real = true;
            ++p_;
            if (p_ < s_.size() && (s_[p_] == '+' || s_[p_] == '-')) ++p_;
            if (!digits()) return fail("Number with no digits in the exponent"), nullptr;
        }
        const std::string t = s_.substr(start, p_ - start);
        if (!real) {
            errno = 0;
            const long long v = std::strtoll(t.c_str(), nullptr, 10);
            if (errno == 0) return new_number(v, static_cast<double>(v), false);
        }
        const double d = std::strtod(t.c_str(), nullptr);
        return new_number(std::abs(d) < 9.2e18 ? static_cast<int64_t>(d) : 0, d, true);
    }
    bool hex4(uint32_t& out) {
        if (p_ + 4 > s_.size()) return false;
        out = 0;
        for (int i = 0; i < 4; ++i) {
            const char c = s_[p_++];
            const int v = c >= '0' && c <= '9' ? c - '0' : c >= 'a' && c <= 'f' ? c - 'a' + 10 : c >= 'A' && c <= 'F' ? c - 'A' + 10 : -1;
            if (v < 0) return false;
            out = out * 16 + static_cast<uint32_t>(v);
        }
        return true;
    }
    bool string(std::string& out) {
        ++p_;  // the opening quote
        while (p_ < s_.size()) {
            const char c = s_[p_++];
            if (c == '"') return true;
            if (static_cast<unsigned char>(c) < 0x20) break;
            if (c != '\\') {
                out += c;
                continue;
            }
            const char e = p_ < s_.size() ? s_[p_++] : '\0';
            switch (e) {
                case '"': case '\\': case '/': out += e; break;
                case 'b': out += '\b'; break;
                case 'f': out += '\f'; break;
                case 'n': out += '\n'; break;
                case 'r': out += '\r'; break;
                case 't': out += '\t'; break;
                case 'u': {
                    uint32_t u = 0, low = 0;
                    if (!hex4(u)) return fail("Invalid unicode sequence"), false;
                    if (u >= 0xD800 && u < 0xDC00) {
                        if (s_.compare(p_, 2, "\\u") != 0) return fail("Missing low code point in surrogate pair"), false;
                        p_ += 2;
                        if (!hex4(low) || low < 0xDC00 || low > 0xDFFF) return fail("Invalid unicode sequence"), false;
                        u = 0x10000 + ((u - 0xD800) << 10) + (low - 0xDC00);
                    }
                    append_utf32(out, u);
                    break;
                }
                default: return fail("Invalid escape sequence"), false;
            }
        }
        fail("Unterminated string");
        return false;
    }
    void* array(int depth) {
        ++p_;
        auto* a = static_cast<CFArrayObj*>(make_owning_array(new_array(mutable_ ? g_cls_nsmutable_array : g_cls_nsarray)));
        skip_space();
        if (p_ < s_.size() && s_[p_] == ']') return ++p_, a;
        for (;;) {
            void* v = value(depth + 1);
            if (!v) break;
            a->items.push_back(v);  // its +1 is the array's
            skip_space();
            if (p_ < s_.size() && s_[p_] == ',') {
                ++p_;
                continue;
            }
            if (p_ < s_.size() && s_[p_] == ']') return ++p_, a;
            fail("Badly formed array");
            break;
        }
        objc::release_object(a);
        return nullptr;
    }
    void* object(int depth) {
        ++p_;
        auto* d = static_cast<CFDictObj*>(make_owning_dict(new_dict(mutable_ ? g_cls_nsmutable_dict : g_cls_nsdict)));
        skip_space();
        if (p_ < s_.size() && s_[p_] == '}') return ++p_, d;
        for (;;) {
            skip_space();
            std::string key;
            if (p_ >= s_.size() || s_[p_] != '"') {
                fail("No string key for value in object");
                break;
            }
            if (!string(key)) break;
            skip_space();
            if (p_ >= s_.size() || s_[p_] != ':') {
                fail("No value for key in object");
                break;
            }
            ++p_;
            void* v = value(depth + 1);
            if (!v) break;
            void*& slot = d->kv[key];
            release_any(slot);  // the last of equal keys stays
            slot = v;
            skip_space();
            if (p_ < s_.size() && s_[p_] == ',') {
                ++p_;
                continue;
            }
            if (p_ < s_.size() && s_[p_] == '}') return ++p_, d;
            fail("Badly formed object");
            break;
        }
        objc::release_object(d);
        return nullptr;
    }

    const std::string& s_;
    const bool mutable_;
    size_t p_ = 0;
    std::string error_;
};

constexpr uint64_t kJsonPretty = 1, kJsonFragments = 4, kJsonPlainSlashes = 8;
void json_write_string(const std::string& s, uint64_t options, std::string& out) {
    out += '"';
    for (const char c : s) {
        switch (c) {
            case '"': out += "\\\""; break;
            case '\\': out += "\\\\"; break;
            case '/': out += options & kJsonPlainSlashes ? "/" : "\\/"; break;
            case '\b': out += "\\b"; break;
            case '\f': out += "\\f"; break;
            case '\n': out += "\\n"; break;
            case '\r': out += "\\r"; break;
            case '\t': out += "\\t"; break;
            default:
                if (static_cast<unsigned char>(c) < 0x20) {
                    char b[8];
                    std::snprintf(b, sizeof(b), "\\u%04x", c);
                    out += b;
                } else {
                    out += c;
                }
        }
    }
    out += '"';
}
// False: an object JSON has no form for (`why` says which).
bool json_write(const void* v, uint64_t options, int depth, std::string& out, std::string& why) {
    if (depth > 512) return why = "too many nested containers", false;
    const auto new_line = [&](int levels) {
        if (options & kJsonPretty) out.append("\n").append(static_cast<size_t>(levels) * 2, ' ');
    };
    switch (cf_kind_of(v)) {
        case CfKind::kString: json_write_string(cf_string_utf8(v), options, out); return true;
        case CfKind::kBoolean: out += v == g_cf_boolean_true_ptr ? "true" : "false"; return true;
        case CfKind::kNumber: {
            CfNumberValue n;
            if (!cf_number_value(v, &n)) return why = "an unreadable number", false;
            char b[40];
            if (!n.is_float) {
                std::snprintf(b, sizeof(b), n.is_unsigned ? "%llu" : "%lld", static_cast<long long>(n.i));
            } else {
                if (!std::isfinite(n.f)) return why = "Invalid number value (NaN or infinity) in JSON write", false;
                for (int digits = 15; digits <= 17; ++digits) {  // the shortest text that reads back as the same number
                    std::snprintf(b, sizeof(b), "%.*g", digits, n.f);
                    if (std::strtod(b, nullptr) == n.f) break;
                }
            }
            out += b;
            return true;
        }
        case CfKind::kArray: {
            const auto& items = static_cast<const CFArrayObj*>(v)->items;
            out += '[';
            for (size_t i = 0; i < items.size(); ++i) {
                if (i) out += ',';
                new_line(depth + 1);
                if (!json_write(items[i], options, depth + 1, out, why)) return false;
            }
            if (!items.empty()) new_line(depth);
            out += ']';
            return true;
        }
        case CfKind::kDictionary: {
            // Always in the order of the keys: the option asks for it, and any order is right without it.
            const auto& kv = static_cast<const CFDictObj*>(v)->kv;
            const std::map<std::string, void*> sorted(kv.begin(), kv.end());
            out += '{';
            bool first = true;
            for (const auto& [key, item] : sorted) {
                if (!key.empty() && (key[0] == '\x01' || key[0] == '\x02')) return why = "Invalid (non-string) key in JSON dictionary", false;
                if (!first) out += ',';
                first = false;
                new_line(depth + 1);
                json_write_string(key, options, out);
                out += options & kJsonPretty ? " : " : ":";
                if (!json_write(item, options, depth + 1, out, why)) return false;
            }
            if (!first) new_line(depth);
            out += '}';
            return true;
        }
        default: break;
    }
    if (v && v == fw_msg(objc::lookup_class("NSNull"), "null")) {
        out += "null";
        return true;
    }
    why = std::string("Invalid type in JSON write (") + objc_class_name(v) + ")";
    return false;
}

// =====================================================================================================================
// Compiled nibs and storyboards: the strings in them
// =====================================================================================================================
// A binary property list ("bplist00"): what plutil and ibtool write. Everything is checked against the file's size.
class BinaryPlist {
public:
    explicit BinaryPlist(const std::string& bytes) : b_(bytes) {
        if (b_.size() < 40 || b_.compare(0, 6, "bplist") != 0) return;
        const size_t t = b_.size() - 32;
        offset_size_ = byte(t + 6);
        ref_size_ = byte(t + 7);
        count_ = be(t + 8, 8);
        top_ = be(t + 16, 8);
        table_ = be(t + 24, 8);
        ok_ = offset_size_ >= 1 && offset_size_ <= 8 && ref_size_ >= 1 && ref_size_ <= 8 && table_ < t &&
              count_ <= (t - table_) / offset_size_ && top_ < count_;
    }
    bool ok() const { return ok_; }
    uint64_t count() const { return ok_ ? count_ : 0; }
    uint64_t top() const { return top_; }
    // The text of a string object, "" for any other.
    std::string text(uint64_t i) const {
        size_t p = 0, n = 0;
        const int type = head(i, p, n);
        if (type == 5 && n <= b_.size() - p) return b_.substr(p, n);
        if (type != 6 || n > (b_.size() - p) / 2) return {};
        std::u16string u(n, u'\0');
        for (size_t k = 0; k < n; ++k) u[k] = static_cast<char16_t>(be(p + k * 2, 2));
        return utf16_to_utf8(u.data(), n);
    }
    // The index of the value of `key` in dictionary `i`; UINT64_MAX when it has none.
    uint64_t value(uint64_t i, const char* key) const {
        for (const auto& [k, v] : entries(i)) {
            if (text(k) == key) return v;
        }
        return UINT64_MAX;
    }
    std::vector<std::pair<uint64_t, uint64_t>> entries(uint64_t i) const {
        std::vector<std::pair<uint64_t, uint64_t>> out;
        size_t p = 0, n = 0;
        if (head(i, p, n) != 13 || n > (b_.size() - p) / (2 * ref_size_)) return out;
        for (size_t k = 0; k < n; ++k) out.emplace_back(be(p + k * ref_size_, ref_size_), be(p + (n + k) * ref_size_, ref_size_));
        return out;
    }
    std::vector<uint64_t> array(uint64_t i) const {
        std::vector<uint64_t> out;
        size_t p = 0, n = 0;
        if (head(i, p, n) != 10 || n > (b_.size() - p) / ref_size_) return out;
        for (size_t k = 0; k < n; ++k) out.push_back(be(p + k * ref_size_, ref_size_));
        return out;
    }
    // The number of a keyed archive's reference to another of its objects; UINT64_MAX for anything else.
    uint64_t uid(uint64_t i) const {
        size_t p = 0, n = 0;
        return head(i, p, n) == 8 && n < 8 ? be(p, n + 1) : UINT64_MAX;
    }

private:
    uint8_t byte(size_t p) const { return p < b_.size() ? static_cast<uint8_t>(b_[p]) : 0; }
    uint64_t be(size_t p, size_t n) const {
        uint64_t v = 0;
        for (size_t k = 0; k < n; ++k) v = v << 8 | byte(p + k);
        return v;
    }
    // The type (the high half of the marker) of object `i`, where its contents start and how many there are.
    int head(uint64_t i, size_t& p, size_t& n) const {
        if (!ok_ || i >= count_) return -1;
        p = be(table_ + i * offset_size_, offset_size_);
        if (p >= table_) return -1;
        const uint8_t marker = byte(p++);
        n = marker & 15;
        if (n == 15 && marker >> 4 >= 4) {  // the count is an integer object of its own
            const uint8_t size = byte(p++);
            if (size >> 4 != 1 || (size & 15) > 3) return -1;
            n = be(p, size_t{1} << (size & 15));
            p += size_t{1} << (size & 15);
        }
        return p <= b_.size() ? marker >> 4 : -1;
    }

    const std::string& b_;
    bool ok_ = false;
    size_t offset_size_ = 0, ref_size_ = 0;
    uint64_t count_ = 0, top_ = 0, table_ = 0;
};

// The top-level string values of a binary property list (an Info.plist written by plutil or Xcode); a value of any
// other type, and an empty string, are left out.
std::unordered_map<std::string, std::string> binary_plist_top_strings(const std::string& bytes) {
    std::unordered_map<std::string, std::string> m;
    const BinaryPlist plist(bytes);
    if (!plist.ok()) return m;
    for (const auto& [k, v] : plist.entries(plist.top())) {
        std::string value = plist.text(v);
        if (!value.empty()) m.emplace(plist.text(k), std::move(value));
    }
    return m;
}

// Every string of a compiled nib (a keyed archive, or the names in any other format), each once, in their order.
std::vector<std::string> nib_strings(const std::string& nib) {
    std::vector<std::string> files, out;
    std::unordered_set<std::string> seen;
    const auto add = [&](std::string s) {
        if (s.size() >= 3 && s.size() < 128 && seen.insert(s).second) out.push_back(std::move(s));
    };
    if (!nib.empty()) add_nib_files(nib, files);
    for (const std::string& f : files) {
        const std::string bytes = read_file_bytes(f);
        if (const BinaryPlist plist(bytes); plist.ok()) {
            for (uint64_t i = 0; i < plist.count(); ++i) add(plist.text(i));
            continue;
        }
        const auto part_of_name = [](char c) { return std::isalnum(static_cast<unsigned char>(c)) || c == '_' || c == '-'; };
        for (size_t i = 0; i < bytes.size();) {
            size_t j = i;
            while (j < bytes.size() && part_of_name(bytes[j])) ++j;
            if (j > i) add(bytes.substr(i, j - i));
            i = j + 1;
        }
    }
    return out;
}
// The class the nib makes for an object that has to be a `base`: the game's own if it names one, else a class of the
// system below `base`, else `base`.
objc::ObjcClass* class_of_nib(const std::vector<std::string>& strings, std::initializer_list<objc::ObjcClass*> bases) {
    objc::ObjcClass* found = nullptr;
    for (const std::string& s : strings) {
        objc::ObjcClass* c = objc::lookup_class(s.c_str());
        if (!c || (found && (found->from_game || !c->from_game))) continue;
        for (objc::ObjcClass* base : bases) {
            if (c != base && class_is_kind(c, base)) found = c;
        }
    }
    return found ? found : *bases.begin();
}
// The objects of a compiled nib that is a keyed archive: their classes and the connections between them.
class NibObjects {
public:
    struct Connection {
        std::string label, source, destination;  // the outlet or action; the classes at its two ends
    };
    explicit NibObjects(std::string bytes) : bytes_(std::move(bytes)), plist_(bytes_) {
        if (!plist_.ok()) return;
        objects_ = plist_.array(plist_.value(plist_.top(), "$objects"));
        for (const uint64_t o : objects_) {
            const std::string cls = class_name(o);
            if (cls.empty()) continue;
            if (cls.rfind("NSNib", 0) == 0 && cls.find("Connector") != std::string::npos) {
                const std::string label = string_at(o, "NSLabel");
                if (!label.empty()) connections.push_back({label, class_name(at(o, "NSSource")), class_name(at(o, "NSDestination"))});
            } else if (std::find(classes.begin(), classes.end(), cls) == classes.end()) {
                classes.push_back(cls);
            }
        }
    }
    NibObjects(const NibObjects&) = delete;
    std::vector<std::string> classes;  // each once, in their order
    std::vector<Connection> connections;

private:
    // The object that `key` of object `i` refers to.
    uint64_t at(uint64_t i, const char* key) const {
        const uint64_t n = plist_.uid(plist_.value(i, key));
        return n < objects_.size() ? objects_[n] : UINT64_MAX;
    }
    std::string string_at(uint64_t i, const char* key) const {
        const uint64_t o = at(i, key);
        const std::string s = plist_.text(o);
        return s.empty() ? plist_.text(plist_.value(o, "NS.string")) : s;
    }
    // The class the object has in the running program: a custom one is named beside the class it was archived as.
    std::string class_name(uint64_t i) const {
        for (const char* key : {"NSClassName", "NSWindowClass"}) {
            if (std::string s = string_at(i, key); !s.empty()) return s;
        }
        return plist_.text(plist_.value(at(i, "$class"), "$classname"));
    }

    const std::string bytes_;
    const BinaryPlist plist_;
    std::vector<uint64_t> objects_;
};
// What a nib holds, once per nib: the log is all there is to see of a game's interface that is not made here.
void log_nib(const std::string& nib, const NibObjects& n) {
    static std::unordered_set<std::string> s_seen;  // main thread only
    if (!s_seen.insert(nib).second) return;
    std::string list;
    for (size_t i = 0; i < n.classes.size() && i < 60; ++i) list += (i ? ", " : "") + n.classes[i];
    const std::string name = nib.substr(nib.rfind('/') + 1);
    MLR_LOGI(kTag, "Nib '%s': classes: %s", name.c_str(), list.empty() ? "unknown (not a keyed archive)" : list.c_str());
    list.clear();
    for (size_t i = 0; i < n.connections.size() && i < 60; ++i) {
        const auto& c = n.connections[i];
        list += (i ? ", " : "") + c.source + "." + c.label + " = " + c.destination;
    }
    if (!list.empty()) MLR_LOGI(kTag, "Nib '%s': %zu connections (not made): %s", name.c_str(), n.connections.size(), list.c_str());
}
// "<name>.nib" of the app; "" when there is none.
std::string nib_path(const std::string& name) { return name.empty() ? std::string() : find_ui_resource(name + ".nib"); }

// The view of a nib (+1): of the class it names, the size of the screen. Without a nib: an empty NSView, AppKit's answer.
void* new_view_of_nib(const std::string& nib) {
    objc::ObjcClass* cls = g_cls_nsview;
    if (!nib.empty()) {
        const std::vector<std::string> strings = nib_strings(nib);
        cls = class_of_nib(strings, {g_cls_nsview});
        // A Metal view is what the window is for, whatever labels and buttons the nib has beside it.
        objc::ObjcClass* metal = objc::lookup_class("MTKView");
        if (std::find(strings.begin(), strings.end(), "MTKView") != strings.end() && !class_is_kind(cls, metal)) cls = metal;
        // What the controller's "view" outlet is connected to is certain.
        std::vector<std::string> files;
        add_nib_files(nib, files);
        if (!files.empty()) {
            const NibObjects objects(read_file_bytes(files[0]));
            log_nib(nib, objects);
            for (const auto& c : objects.connections) {
                objc::ObjcClass* named = c.label == "view" ? objc::lookup_class(c.destination.c_str()) : nullptr;
                if (named && class_is_kind(named, g_cls_nsview)) cls = named;
            }
        }
        MLR_LOGI(kTag, "View from the nib '%s': a %s the size of the screen (its other objects, outlets and actions are not made)",
                 nib.c_str(), cls->name);
    }
    void* v = fw_msg(cls, "alloc");
    v = overrides(v, g_cls_nsview, "initWithCoder:") ? fw_msg(v, "initWithCoder:", static_cast<void*>(nullptr))
                                                     : fw_msg(v, "initWithFrame:", NSRect{0.0, 0.0, view_w(), view_h()});
    if (!nib.empty()) fw_msg<void>(v, "awakeFromNib");
    return v;
}

struct Storyboard : objc::ObjcObject {
    std::string dir;                                     // <name>.storyboardc; "" when it was not found
    std::string initial;                                 // the identifier of the first controller
    std::unordered_map<std::string, std::string> nibs;   // controller identifier -> nib name
};
objc::ObjcClass* g_cls_storyboard = nullptr;
void* g_main_storyboard = nullptr;

Storyboard* new_storyboard(const std::string& dir) {
    auto* sb = objc::make_object<Storyboard>(g_cls_storyboard);
    sb->dir = dir;
    const std::string bytes = dir.empty() ? std::string() : read_file_bytes(dir + "/Info.plist");
    if (const BinaryPlist plist(bytes); plist.ok()) {
        sb->initial = plist.text(plist.value(plist.top(), "NSStoryboardDesignatedEntryPointIdentifier"));
        for (const auto& [k, v] : plist.entries(plist.value(plist.top(), "NSViewControllerIdentifiersToNibNames"))) {
            sb->nibs[plist.text(k)] = plist.text(v);
        }
    } else {
        sb->initial = info_plist_xml_string(bytes, "NSStoryboardDesignatedEntryPointIdentifier");
    }
    std::string list;
    for (const auto& [id, nib] : sb->nibs) list += (list.empty() ? "" : ", ") + id + " = " + nib;
    MLR_LOGI(kTag, "Storyboard '%s': first controller '%s'; controllers: %s; nibs: %zu", dir.c_str(), sb->initial.c_str(),
             list.empty() ? "none listed" : list.c_str(), list_nibs(dir).size());
    return sb;
}
// The path of the nib of a controller, by its identifier or by the nib's own name.
std::string storyboard_nib(const Storyboard* sb, const std::string& id) {
    if (sb->dir.empty() || id.empty()) return {};
    const auto it = sb->nibs.find(id);
    const std::string path = sb->dir + "/" + (it != sb->nibs.end() ? it->second : id) + ".nib";
    struct stat st{};
    return stat(path.c_str(), &st) == 0 ? path : std::string();
}
// Main thread only, as all of this: what the controllers and windows made here belong to.
std::unordered_map<const void*, void*> g_controller_storyboard;  // controller -> its storyboard, retained
std::unordered_map<const void*, void*> g_window_controller;      // window -> its controller (not retained, as in AppKit)
std::unordered_set<const void*> g_windows_to_show;               // made, not on screen yet

// A window of a storyboard comes on screen: its content's controller hears that its view appears, not before.
void window_shown(void* w) {
    if (!g_windows_to_show.erase(w)) return;
    fw_msg<void>(w, "setIsVisible:", true);
    void* c = fw_msg(w, "contentViewController");
    fw_msg<void>(c, "viewWillAppear");
    fw_msg<void>(c, "viewDidAppear");
}
bool window_waits_to_show(const void* w) { return g_windows_to_show.count(w) != 0; }

void* new_controller_object(Storyboard* sb, objc::ObjcClass* cls) {
    void* c = fw_msg(fw_msg(cls, "alloc"), "initWithCoder:", static_cast<void*>(nullptr));
    if (c) g_controller_storyboard[c] = retain_any(sb);
    return c;
}
// The nib of the view of a controller that is described in `strings`: named there, else (`or_only`) the only one there is.
std::string storyboard_view_nib(const Storyboard* sb, const std::vector<std::string>& strings, bool or_only) {
    for (const std::string& s : strings) {
        if (s.find("-view-") == std::string::npos) continue;
        if (std::string nib = storyboard_nib(sb, s); !nib.empty()) return nib;
    }
    if (!or_only) return {};
    std::string only;
    for (const std::string& n : list_nibs(sb->dir)) {
        if (n.find("-view-") == std::string::npos) continue;
        if (!only.empty()) return {};
        only = n;
    }
    return only.empty() || sb->dir.empty() ? std::string() : sb->dir + "/" + only;
}
// A controller of the storyboard (+1): its class by name, its window and view made when it has them.
//
// ibtool names a controller's nib by its identifier, or "<kind>-<object>" when it has none ("NSWindowController-B8D-0N-5wS").
// The nib of a window's controller also describes the controller of the window's content, unless that one has an identifier
// and so a nib of its own; the view is always in a nib of its own ("<controller>-view-<view>.nib"), loaded when asked for.
void* new_controller(Storyboard* sb, const std::string& id, int depth = 0) {
    objc::ObjcClass* const vc = objc::lookup_class("NSViewController");
    objc::ObjcClass* const wc = objc::lookup_class("NSWindowController");
    const std::string path = storyboard_nib(sb, id);
    const std::vector<std::string> strings = nib_strings(path);
    if (!path.empty()) log_nib(path, NibObjects(read_file_bytes(path)));
    const auto named = [&](const char* s) { return std::find(strings.begin(), strings.end(), s) != strings.end(); };
    const bool of_window = path.find("/NSWindowController-") != std::string::npos || named("NSWindowController") ||
                           class_of_nib(strings, {wc}) != wc;
    objc::ObjcClass* cls = class_of_nib(strings, {of_window ? wc : vc});
    // No nib by that name: an identifier is often the name of the class.
    if (objc::ObjcClass* own = objc::lookup_class(id.c_str()); path.empty() && own && (class_is_kind(own, vc) || class_is_kind(own, wc))) cls = own;
    MLR_LOGI(kTag, "Storyboard controller '%s' (%s): a %s", id.c_str(), path.empty() ? "no nib of its own" : path.c_str(), cls->name);
    void* c = new_controller_object(sb, cls);
    if (!c) return nullptr;
    if (!class_is_kind(cls, wc)) {
        const std::string view_nib = storyboard_view_nib(sb, strings, false);
        {
            std::lock_guard lock(g_vc_nib_mtx);
            g_vc_nibs[c] = view_nib.empty() ? path : view_nib;
        }
        fw_msg<void>(c, "awakeFromNib");
        return c;
    }
    objc::ObjcClass* win_cls = class_of_nib(strings, {g_cls_nswindow});
    constexpr uint64_t kTitledClosableResizable = 1 | 2 | 4 | 8;
    void* w = fw_msg(fw_msg(win_cls, "alloc"), "initWithContentRect:styleMask:backing:defer:",
                     NSRect{0.0, 0.0, view_w(), view_h()}, kTitledClosableResizable, uint64_t{2}, false);
    fw_msg<void>(c, "setWindow:", w);  // the controller keeps it for good, as the window is on screen for the whole run
    g_window_controller[w] = c;
    fw_msg<void>(w, "setIsVisible:", false);
    g_windows_to_show.insert(w);
    void* inner = nullptr;
    for (const std::string& s : strings) {  // a nib of its own
        if (inner || depth > 4 || s.find("-view-") != std::string::npos) continue;
        const std::string other = storyboard_nib(sb, s);
        if (!other.empty() && other != path) inner = new_controller(sb, s, depth + 1);
    }
    if (inner && !class_is_kind(objc::object_class(inner), vc)) release_any(std::exchange(inner, nullptr));
    if (!inner) {
        const std::string view_nib = storyboard_view_nib(sb, strings, true);
        objc::ObjcClass* inner_cls = class_of_nib(strings, {vc});
        if (inner_cls == vc && !view_nib.empty()) inner_cls = class_of_nib(nib_strings(view_nib), {vc});  // its owner
        if (inner_cls != vc || !view_nib.empty()) {
            MLR_LOGI(kTag, "Storyboard: the window's content is a %s, its view from '%s'", inner_cls->name,
                     view_nib.empty() ? "none" : view_nib.c_str() + sb->dir.size() + 1);
            inner = new_controller_object(sb, inner_cls);
            if (inner) {
                {
                    std::lock_guard lock(g_vc_nib_mtx);
                    g_vc_nibs[inner] = view_nib;
                }
                fw_msg<void>(inner, "awakeFromNib");
            }
        }
    }
    if (inner) {
        fw_msg<void>(w, "setContentViewController:", inner);
        release_any(inner);
    }
    for (void* o : {w, c}) fw_msg<void>(o, "awakeFromNib");
    fw_msg<void>(c, "windowDidLoad");
    return c;
}
void show_initial_controller(const std::string& storyboard_dir) {
    auto* sb = new_storyboard(storyboard_dir);
    g_main_storyboard = sb;
    if (sb->initial.empty()) return;  // the application makes its window itself
    void* c = new_controller(sb, sb->initial);  // kept for the whole run
    if (!c) return;
    if (class_is_kind(objc::object_class(c), objc::lookup_class("NSWindowController"))) {
        fw_msg<void>(c, "showWindow:", static_cast<void*>(nullptr));
        return;
    }
    void* w = fw_msg(fw_msg(g_cls_nswindow, "alloc"), "initWithContentRect:styleMask:backing:defer:",
                     NSRect{0.0, 0.0, view_w(), view_h()}, uint64_t{15}, uint64_t{2}, false);
    fw_msg<void>(w, "setContentViewController:", c);
    fw_msg<void>(w, "makeKeyAndOrderFront:", static_cast<void*>(nullptr));
}

// =====================================================================================================================
// MTKView
// =====================================================================================================================
struct MtkClearColor {
    double r = 0.0, g = 0.0, b = 0.0, a = 1.0;
};
// Called by the display link's thread; lives as long as the process, as that thread may be in its last call.
struct MtkTicker {
    const void* view = nullptr;
    void* link = nullptr;
    std::atomic<bool> pending{false};  // a draw is already on its way to the main thread
    std::atomic<int> every{1};         // screen refreshes per frame
    int count = 0;
    bool running = false;
};
struct MtkState {
    void* device = nullptr;     // retained, as all but the delegate
    void* drawable = nullptr;   // of the frame being drawn
    void* pass = nullptr;
    void* depth = nullptr;
    void* multisample = nullptr;
    NSSize attachments{};       // the size the two above were made for
    void** delegate = new void*(nullptr);  // weak slot, outlives the view
    MtkTicker* ticker = nullptr;
    uint64_t color_format = 80;  // BGRA8Unorm
    uint64_t depth_format = 0;
    uint64_t samples = 1;
    MtkClearColor clear;
    double clear_depth = 1.0;
    uint32_t clear_stencil = 0;
    int64_t fps = 60;
    bool paused = false, on_demand = false, auto_resize = true, framebuffer_only = true;
    NSSize size{};              // the drawable's
    NSSize told{};              // what the delegate was told last
};
// Views are used on the main thread; the lock is for the table.
std::mutex g_mtk_mtx;
std::unordered_map<const void*, std::unique_ptr<MtkState>> g_mtk;
objc::ObjcClass* g_cls_mtkview = nullptr;
loader::SymbolResolver* g_app_resolver = nullptr;

MtkState* mtk_if_alive(const void* view) {
    std::lock_guard lock(g_mtk_mtx);
    const auto it = g_mtk.find(view);
    return it == g_mtk.end() ? nullptr : it->second.get();
}
void mtk_run_ticker(MtkTicker* t, bool on) {
    if (!t || t->running == on) return;
    if (auto* fn = reinterpret_cast<int32_t (*)(void*)>(
            g_app_resolver->resolve("CoreVideo", on ? "_CVDisplayLinkStart" : "_CVDisplayLinkStop", true))) {
        t->running = fn(t->link) == 0 && on;
    }
}
void mtk_dtor(objc::ObjcObject* view) {
    std::unique_ptr<MtkState> s;
    {
        std::lock_guard lock(g_mtk_mtx);
        const auto it = g_mtk.find(view);
        if (it == g_mtk.end()) return;
        s = std::move(it->second);
        g_mtk.erase(it);
    }
    mtk_run_ticker(s->ticker, false);
    objc::weak_store(s->delegate, nullptr);
    for (void* o : {s->drawable, s->pass, s->depth, s->multisample, s->device}) release_any(o);
}
MtkState& mtk(void* view) {
    if (MtkState* s = mtk_if_alive(view)) return *s;
    auto made = std::make_unique<MtkState>();
    made->size = {view_w() * static_cast<double>(g_display.scale_factor), view_h() * static_cast<double>(g_display.scale_factor)};
    MtkState& s = *made;
    objc::set_object_dtor(static_cast<objc::ObjcObject*>(view), &mtk_dtor);
    std::lock_guard lock(g_mtk_mtx);
    g_mtk[view] = std::move(made);
    return s;
}
// The delegate, +1.
void* mtk_delegate(const MtkState& s) { return objc::weak_load_retained(s.delegate); }

// The frame is over: the next one takes a new drawable.
void mtk_end_frame(MtkState& s) {
    release_any(std::exchange(s.drawable, nullptr));
    release_any(std::exchange(s.pass, nullptr));
}
void mtk_tell_size(void* view, MtkState& s) {
    if (s.told.w == s.size.w && s.told.h == s.size.h) return;
    void* d = mtk_delegate(s);
    if (d && fw_responds(d, "mtkView:drawableSizeWillChange:")) {
        s.told = s.size;
        fw_msg<void>(d, "mtkView:drawableSizeWillChange:", view, s.size);
    }
    release_any(d);
}
// One frame: the subclass's -drawRect:, else the delegate's -drawInMTKView:.
void mtk_draw(void* view) {
    MtkState& s = mtk(view);
    objc::AutoreleasePoolScope pool;
    retain_any(view);
    mtk_tell_size(view, s);
    if (overrides(view, g_cls_mtkview, "drawRect:")) {
        fw_msg<void>(view, "drawRect:", NSRect{0.0, 0.0, view_w(), view_h()});
    } else if (void* d = mtk_delegate(s)) {
        if (fw_responds(d, "drawInMTKView:")) fw_msg<void>(d, "drawInMTKView:", view);
        release_any(d);
    }
    mtk_end_frame(s);
    release_any(view);
}
int32_t mtk_tick(void*, const void*, const void*, uint64_t, uint64_t*, void* ctx) {
    auto* t = static_cast<MtkTicker*>(ctx);
    if (++t->count < t->every.load(std::memory_order_relaxed)) return 0;
    t->count = 0;
    if (t->pending.exchange(true, std::memory_order_acq_rel)) return 0;
    darwin_dispatch_async_f(darwin_dispatch_main_q, t, +[](void* p) {
        auto* tick = static_cast<MtkTicker*>(p);
        tick->pending.store(false, std::memory_order_release);
        const MtkState* s = mtk_if_alive(tick->view);
        if (s && !s->paused && !s->on_demand) mtk_draw(const_cast<void*>(tick->view));
    });
    return 0;
}
// Starts or stops the frames after something they depend on changed. The view draws by itself unless it is paused or
// draws on -setNeedsDisplay: only; one that nothing draws into (its layer is used directly) needs no display link.
void mtk_update(void* view) {
    MtkState& s = mtk(view);
    void* d = mtk_delegate(s);
    const bool draws = fw_responds(d, "drawInMTKView:") || overrides(view, g_cls_mtkview, "drawRect:");
    release_any(d);
    const bool on = draws && !s.paused && !s.on_demand;
    if (on && !s.ticker) {
        auto* t = new MtkTicker();
        t->view = view;
        const auto create = reinterpret_cast<int32_t (*)(void**)>(
            g_app_resolver->resolve("CoreVideo", "_CVDisplayLinkCreateWithActiveCGDisplays", true));
        const auto set_callback = reinterpret_cast<int32_t (*)(void*, decltype(&mtk_tick), void*)>(
            g_app_resolver->resolve("CoreVideo", "_CVDisplayLinkSetOutputCallback", true));
        if (!create || !set_callback || create(&t->link) != 0) {
            MLR_LOGE(kTag, "MTKView: no display link: the view draws no frames of its own");
            delete t;
            return;
        }
        set_callback(t->link, &mtk_tick, t);
        s.ticker = t;
    }
    if (!s.ticker) return;
    const double screen = g_display.refresh_hz > 1.0f ? static_cast<double>(g_display.refresh_hz) : 60.0;
    s.ticker->every.store(std::max(1, static_cast<int>(std::lround(screen / static_cast<double>(std::max<int64_t>(1, s.fps))))),
                          std::memory_order_relaxed);
    mtk_run_ticker(s.ticker, on);
}
// The same at the next turn of the run loop, when the code that makes the view has set the rest of it; the delegate
// hears the size of the drawable then, as at the first layout.
void mtk_update_later(void* view) {
    on_main_queue([view] {
        MtkState* s = mtk_if_alive(view);
        if (!s) return;
        mtk_tell_size(view, *s);
        mtk_update(view);
    });
}
void* mtk_init(void* self, void* device) {
    if (!self) return nullptr;
    MtkState& s = mtk(self);
    s.device = retain_any(device);
    fw_msg<void>(self, "setWantsLayer:", true);
    mtk_update_later(self);
    static std::atomic<bool> s_logged{false};
    if (!s_logged.exchange(true)) {
        MLR_LOGI(kTag, "MTKView: the first one is a %s, drawable %.0fx%.0f", objc_class_name(self), s.size.w, s.size.h);
    }
    return self;
}
void* mtk_layer(void* view) { return fw_msg(view, "layer"); }
void* mtk_current_drawable(void* view) {
    MtkState& s = mtk(view);
    if (!s.drawable) s.drawable = retain_any(fw_msg(mtk_layer(view), "nextDrawable"));
    return s.drawable;
}
void* mtk_new_attachment(const MtkState& s, uint64_t format, uint64_t samples) {
    void* desc = fw_msg(objc::lookup_class("MTLTextureDescriptor"), "texture2DDescriptorWithPixelFormat:width:height:mipmapped:",
                        format, static_cast<uint64_t>(s.size.w), static_cast<uint64_t>(s.size.h), false);
    if (samples > 1) {
        fw_msg<void>(desc, "setTextureType:", uint64_t{4});  // 2DMultisample
        fw_msg<void>(desc, "setSampleCount:", samples);
    }
    fw_msg<void>(desc, "setStorageMode:", uint64_t{2});  // private
    fw_msg<void>(desc, "setUsage:", uint64_t{4});        // render target
    return fw_msg(s.device, "newTextureWithDescriptor:", desc);
}
void* mtk_depth_texture(MtkState& s) {
    if (s.attachments.w != s.size.w || s.attachments.h != s.size.h) {
        release_any(std::exchange(s.depth, nullptr));
        release_any(std::exchange(s.multisample, nullptr));
        s.attachments = s.size;
    }
    if (!s.depth && s.depth_format && s.device) s.depth = mtk_new_attachment(s, s.depth_format, s.samples);
    return s.depth;
}
void* mtk_multisample_texture(MtkState& s) {
    mtk_depth_texture(s);
    if (!s.multisample && s.samples > 1 && s.device) s.multisample = mtk_new_attachment(s, s.color_format, s.samples);
    return s.multisample;
}
void* mtk_current_pass(void* view) {
    MtkState& s = mtk(view);
    if (s.pass) return s.pass;
    void* drawable = mtk_current_drawable(view);
    if (!drawable) return nullptr;
    constexpr uint64_t kLoadClear = 2, kStore = 1, kResolve = 2, kDontCare = 0;
    void* rpd = retain_any(fw_msg(objc::lookup_class("MTLRenderPassDescriptor"), "renderPassDescriptor"));
    void* color = fw_msg(fw_msg(rpd, "colorAttachments"), "objectAtIndexedSubscript:", uint64_t{0});
    void* target = fw_msg(drawable, "texture");
    if (void* ms = mtk_multisample_texture(s)) {
        fw_msg<void>(color, "setTexture:", ms);
        fw_msg<void>(color, "setResolveTexture:", target);
        fw_msg<void>(color, "setStoreAction:", kResolve);
    } else {
        fw_msg<void>(color, "setTexture:", target);
        fw_msg<void>(color, "setStoreAction:", kStore);
    }
    fw_msg<void>(color, "setLoadAction:", kLoadClear);
    fw_msg<void>(color, "setClearColor:", s.clear);
    if (void* depth = mtk_depth_texture(s)) {
        const bool stencil = s.depth_format == 253 || s.depth_format == 255 || s.depth_format == 260;
        if (s.depth_format != 253) {
            void* a = fw_msg(rpd, "depthAttachment");
            fw_msg<void>(a, "setTexture:", depth);
            fw_msg<void>(a, "setLoadAction:", kLoadClear);
            fw_msg<void>(a, "setStoreAction:", kDontCare);
            fw_msg<void>(a, "setClearDepth:", s.clear_depth);
        }
        if (stencil) {
            void* a = fw_msg(rpd, "stencilAttachment");
            fw_msg<void>(a, "setTexture:", depth);
            fw_msg<void>(a, "setLoadAction:", kLoadClear);
            fw_msg<void>(a, "setStoreAction:", kDontCare);
            fw_msg<void>(a, "setClearStencil:", s.clear_stencil);
        }
    }
    s.pass = rpd;
    return rpd;
}

// =====================================================================================================================
// IOSurface: plain memory with the layout it was asked for (nothing shares it with another process or the GPU)
// =====================================================================================================================
struct SurfacePlane {
    size_t width = 0, height = 0, bytes_per_element = 4, element_width = 1, element_height = 1, bytes_per_row = 0, offset = 0;
};
struct IoSurface : objc::ObjcObject {
    SurfacePlane whole;
    std::vector<SurfacePlane> planes;
    uint32_t pixel_format = 0;
    std::vector<uint8_t> memory;
};
objc::ObjcClass* g_cls_iosurface = nullptr;

size_t dict_size(const void* dict, const char* key, size_t otherwise) {
    const auto& kv = static_cast<const CFDictObj*>(dict)->kv;
    const auto it = kv.find(key);
    CfNumberValue n;
    if (it == kv.end() || !cf_number_value(it->second, &n)) return otherwise;
    const double v = n.is_float ? n.f : static_cast<double>(n.i);
    return v >= 0.0 && v < 1e12 ? static_cast<size_t>(v) : otherwise;
}
size_t plane_bytes(SurfacePlane& p) {
    const size_t across = (p.width + p.element_width - 1) / std::max<size_t>(1, p.element_width);
    const size_t rows = (p.height + p.element_height - 1) / std::max<size_t>(1, p.element_height);
    p.bytes_per_row = std::max(p.bytes_per_row, (across * p.bytes_per_element + 15) & ~size_t{15});
    return p.bytes_per_row * rows;
}
void* io_surface_create(const void* props) {
    if (!props || cf_kind_of(props) != CfKind::kDictionary) return nullptr;
    SurfacePlane w;
    w.width = dict_size(props, "IOSurfaceWidth", 0);
    w.height = dict_size(props, "IOSurfaceHeight", 0);
    w.bytes_per_element = dict_size(props, "IOSurfaceBytesPerElement", 4);
    w.element_width = dict_size(props, "IOSurfaceElementWidth", 1);
    w.element_height = dict_size(props, "IOSurfaceElementHeight", 1);
    w.bytes_per_row = dict_size(props, "IOSurfaceBytesPerRow", 0);
    if (w.width > 65536 || w.height > 65536 || w.bytes_per_element > 64 || w.bytes_per_row > (1u << 24)) return nullptr;
    std::vector<SurfacePlane> planes;
    size_t total = 0;
    const auto& kv = static_cast<const CFDictObj*>(props)->kv;
    if (const auto it = kv.find("IOSurfacePlaneInfo"); it != kv.end() && cf_kind_of(it->second) == CfKind::kArray) {
        for (const void* info : static_cast<const CFArrayObj*>(it->second)->items) {
            if (cf_kind_of(info) != CfKind::kDictionary) return nullptr;
            SurfacePlane p;
            p.width = dict_size(info, "IOSurfacePlaneWidth", 0);
            p.height = dict_size(info, "IOSurfacePlaneHeight", 0);
            p.bytes_per_element = dict_size(info, "IOSurfacePlaneBytesPerElement", 1);
            p.element_width = dict_size(info, "IOSurfacePlaneElementWidth", 1);
            p.element_height = dict_size(info, "IOSurfacePlaneElementHeight", 1);
            p.bytes_per_row = dict_size(info, "IOSurfacePlaneBytesPerRow", 0);
            if (p.width > 65536 || p.height > 65536 || p.bytes_per_element > 64 || p.bytes_per_row > (1u << 24)) return nullptr;
            p.offset = total;
            total += plane_bytes(p);
            planes.push_back(p);
        }
    }
    if (planes.empty()) total = plane_bytes(w);
    total = std::max(total, dict_size(props, "IOSurfaceAllocSize", 0));
    if (total == 0 || total > (size_t{1} << 30)) return nullptr;
    auto* s = objc::make_object<IoSurface>(g_cls_iosurface);
    s->whole = w;
    s->planes = std::move(planes);
    s->pixel_format = static_cast<uint32_t>(dict_size(props, "IOSurfacePixelFormat", 0));
    s->memory.resize(total);
    MLR_LOGI(kTag, "IOSurfaceCreate: %zux%zu, %zu plane(s), %zu bytes of plain memory", w.width, w.height, s->planes.size(), total);
    return s;
}
// A surface without planes answers for plane 0 as a whole, as IOSurface does.
template <size_t SurfacePlane::*Field>
size_t surface_field(const IoSurface* s) { return s ? s->whole.*Field : 0; }
template <size_t SurfacePlane::*Field>
size_t surface_plane_field(const IoSurface* s, size_t plane) {
    if (!s) return 0;
    if (s->planes.empty()) return plane == 0 ? s->whole.*Field : 0;
    return plane < s->planes.size() ? s->planes[plane].*Field : 0;
}
void register_io_surface(loader::SymbolResolver& resolver, objc::ObjcClass* nsobj) {
    g_cls_iosurface = objc::register_class("IOSurface", nsobj, sizeof(IoSurface));
    auto reg = [&](const char* name, auto fn) {
        resolver.register_host_library_symbol("IOSurface", name, reinterpret_cast<void*>(fn));
    };
    reg("_IOSurfaceCreate", &io_surface_create);
    reg("_IOSurfaceGetWidth", &surface_field<&SurfacePlane::width>);
    reg("_IOSurfaceGetHeight", &surface_field<&SurfacePlane::height>);
    reg("_IOSurfaceGetBytesPerElement", &surface_field<&SurfacePlane::bytes_per_element>);
    reg("_IOSurfaceGetElementWidth", &surface_field<&SurfacePlane::element_width>);
    reg("_IOSurfaceGetElementHeight", &surface_field<&SurfacePlane::element_height>);
    reg("_IOSurfaceGetBytesPerRow", &surface_field<&SurfacePlane::bytes_per_row>);
    reg("_IOSurfaceGetWidthOfPlane", &surface_plane_field<&SurfacePlane::width>);
    reg("_IOSurfaceGetHeightOfPlane", &surface_plane_field<&SurfacePlane::height>);
    reg("_IOSurfaceGetBytesPerElementOfPlane", &surface_plane_field<&SurfacePlane::bytes_per_element>);
    reg("_IOSurfaceGetElementWidthOfPlane", &surface_plane_field<&SurfacePlane::element_width>);
    reg("_IOSurfaceGetElementHeightOfPlane", &surface_plane_field<&SurfacePlane::element_height>);
    reg("_IOSurfaceGetBytesPerRowOfPlane", &surface_plane_field<&SurfacePlane::bytes_per_row>);
    reg("_IOSurfaceGetPlaneCount", +[](const IoSurface* s) -> size_t { return s ? s->planes.size() : 0; });
    reg("_IOSurfaceGetPixelFormat", +[](const IoSurface* s) -> uint32_t { return s ? s->pixel_format : 0; });
    reg("_IOSurfaceGetAllocSize", +[](const IoSurface* s) -> size_t { return s ? s->memory.size() : 0; });
    reg("_IOSurfaceGetBaseAddress", +[](IoSurface* s) -> void* { return s ? s->memory.data() : nullptr; });
    reg("_IOSurfaceGetBaseAddressOfPlane", +[](IoSurface* s, size_t plane) -> void* {
        return s ? s->memory.data() + surface_plane_field<&SurfacePlane::offset>(s, plane) : nullptr;
    });
    for (const char* s : {"_IOSurfaceLock", "_IOSurfaceUnlock"}) {
        reg(s, +[](void*, uint32_t, uint32_t* seed) -> int32_t {
            if (seed) *seed = 0;
            return 0;
        });
    }
    for (const char* key : {"_kIOSurfaceWidth", "_kIOSurfaceHeight", "_kIOSurfaceBytesPerElement", "_kIOSurfaceElementWidth",
                            "_kIOSurfaceElementHeight", "_kIOSurfaceBytesPerRow", "_kIOSurfaceAllocSize", "_kIOSurfacePixelFormat",
                            "_kIOSurfaceIsGlobal", "_kIOSurfacePlaneInfo", "_kIOSurfacePlaneWidth", "_kIOSurfacePlaneHeight",
                            "_kIOSurfacePlaneBytesPerElement", "_kIOSurfacePlaneElementWidth", "_kIOSurfacePlaneElementHeight",
                            "_kIOSurfacePlaneBytesPerRow"}) {
        reg(key, new void*(framework_string_constant(key + 2)));  // the text has no "k": "IOSurfaceWidth"
    }
}

// =====================================================================================================================
// NSTask, NSPasteboard
// =====================================================================================================================
// A helper program of the Mac: there is none to start here. What the game asked for is logged; -launch leaves the task
// ended with "command not found", its output pipes closed (the game reads them to the end), its handler called.
struct TaskObj : objc::ObjcObject {
    std::string path, directory;
    void* arguments = nullptr;    // retained, as the rest
    void* environment = nullptr;
    void* out = nullptr;
    void* err = nullptr;
    void* in = nullptr;
    void* handler = nullptr;      // a copy
    bool launched = false;
    ~TaskObj() {
        for (void* o : {arguments, environment, out, err, in}) release_any(o);
        if (handler) darwin_Block_release(handler);
    }
};
constexpr int kTaskNotFound = 127;
void task_log(const TaskObj* t) {
    MLR_LOGW(kTag, "NSTask: '%s' %s: no Mac programs run here, the task ends at once with status %d", t->path.c_str(),
             ns_describe(t->arguments).c_str(), kTaskNotFound);
}
void task_launch(TaskObj* t) {
    if (!t || t->launched) return;
    t->launched = true;
    task_log(t);
    for (void* pipe : {t->out, t->err}) {
        if (fw_responds(pipe, "fileHandleForWriting")) fw_msg<void>(fw_msg(pipe, "fileHandleForWriting"), "closeFile");
    }
    if (!t->handler) return;
    void* handler = darwin_Block_copy(t->handler);
    objc::retain_object(t);
    on_main_queue([t, handler] {
        invoke_block(handler, static_cast<void*>(t));
        darwin_Block_release(handler);
        objc::release_object(t);
    });
}
template <void* TaskObj::*Field>
void task_set(TaskObj* t, objc::SEL, void* v) {
    if (!t) return;
    retain_any(v);
    release_any(std::exchange(t->*Field, v));
}
template <void* TaskObj::*Field>
void* task_get(TaskObj* t, objc::SEL) { return t ? t->*Field : nullptr; }

// The general pasteboard: what the game copies it can paste; it is not the phone's clipboard.
struct Pasteboard {
    std::mutex mtx;
    std::vector<std::pair<std::string, void*>> items;  // type -> NSString / NSData, retained
    int64_t changes = 1;
};
Pasteboard& pasteboard() {
    static Pasteboard s;
    return s;
}
constexpr const char* kPasteText = "public.utf8-plain-text";
std::string paste_type(const void* type) {
    const std::string t = cf_string_utf8(type);
    return t == "NSStringPboardType" ? kPasteText : t;
}
void paste_clear_locked(Pasteboard& p) {
    for (auto& [type, v] : p.items) release_any(v);
    p.items.clear();
    ++p.changes;
}
bool paste_put(const std::string& type, void* value) {
    if (!value) return false;
    static std::atomic<bool> s_logged{false};
    if (!s_logged.exchange(true)) MLR_LOGI(kTag, "NSPasteboard: text copied in the game stays in the game (not the phone's clipboard)");
    Pasteboard& p = pasteboard();
    std::lock_guard lock(p.mtx);
    retain_any(value);
    for (auto& [t, v] : p.items) {
        if (t == type) {
            release_any(std::exchange(v, value));
            return true;
        }
    }
    p.items.emplace_back(type, value);
    return true;
}
void* paste_get(const std::string& type) {
    Pasteboard& p = pasteboard();
    std::lock_guard lock(p.mtx);
    for (auto& [t, v] : p.items) {
        if (t == type) return v;
    }
    return nullptr;
}

// =====================================================================================================================
void register_app_extras(loader::SymbolResolver& resolver) {
    using objc::IMP;
    using objc::ObjcClass;
    using objc::ObjcObject;
    using objc::SEL;
    g_app_resolver = &resolver;
    ObjcClass* nsobj = objc::lookup_class("NSObject");
    auto cls_or_new = [&](const char* name, ObjcClass* super, size_t size = sizeof(ObjcObject)) {
        ObjcClass* c = objc::lookup_class(name);
        if (!c) c = objc::register_class(name, super, size);
        resolver.register_host_symbol(std::string("_OBJC_CLASS_$_") + name, c);
        resolver.register_host_symbol(std::string("_OBJC_METACLASS_$_") + name, c->isa);
        return c;
    };
#define M(cls, sel, ...) objc::register_method(cls, sel, reinterpret_cast<IMP>(__VA_ARGS__))
#define CM(cls, sel, ...) objc::register_class_method(cls, sel, reinterpret_cast<IMP>(__VA_ARGS__))
    // Settings of an object nothing on the phone shows: accepted, not kept.
    const auto accept = [&](ObjcClass* c, std::initializer_list<const char*> flags, std::initializer_list<const char*> objects) {
        for (const char* s : flags) M(c, s, +[](ObjcObject*, SEL, uint64_t) {});
        for (const char* s : objects) M(c, s, +[](ObjcObject*, SEL, void*) {});
    };

    register_io_surface(resolver, nsobj);

    // --- NSJSONSerialization -------------------------------------------------------------------------------------
    ObjcClass* json = cls_or_new("NSJSONSerialization", nsobj);
    CM(json, "JSONObjectWithData:options:error:", +[](ObjcClass*, SEL, CFDataObj* data, uint64_t options, void** error) -> void* {
        if (error) *error = nullptr;
        const std::string text = data ? std::string(data->bytes.begin(), data->bytes.end()) : std::string();
        std::string why;
        void* v = JsonReader(text, (options & 1) != 0).read((options & kJsonFragments) != 0, &why);
        if (v) return objc::autorelease_object(static_cast<ObjcObject*>(v));
        MLR_LOGW(kTag, "NSJSONSerialization: %zu bytes are not JSON: %s", text.size(), why.c_str());
        set_cocoa_error(error, 3840, "The data couldn\xE2\x80\x99t be read because it isn\xE2\x80\x99t in the correct format. " + why);
        return nullptr;
    });
    CM(json, "dataWithJSONObject:options:error:", +[](ObjcClass*, SEL, void* obj, uint64_t options, void** error) -> void* {
        if (error) *error = nullptr;
        std::string out, why;
        const CfKind kind = cf_kind_of(obj);
        const bool top = kind == CfKind::kArray || kind == CfKind::kDictionary || (options & kJsonFragments);
        if (!top) why = "Invalid top-level type in JSON write";
        if (!top || !json_write(obj, options, 0, out, why)) {
            MLR_LOGW(kTag, "NSJSONSerialization: %s", why.c_str());
            set_cocoa_error(error, 3852, why);
            return nullptr;
        }
        return objc::autorelease_object(new_data(reinterpret_cast<const uint8_t*>(out.data()), out.size()));
    });
    CM(json, "isValidJSONObject:", +[](ObjcClass*, SEL, void* obj) -> bool {
        const CfKind kind = cf_kind_of(obj);
        std::string out, why;
        return (kind == CfKind::kArray || kind == CfKind::kDictionary) && json_write(obj, 0, 0, out, why);
    });

    // --- NSByteCountFormatter ------------------------------------------------------------------------------------
    // Sizes as the Finder writes them: 1000s (1024s for the memory and binary styles), no decimals up to KB, one for MB,
    // two above; trailing zeros dropped unless asked for.
    struct ByteFormatter : ObjcObject {
        int64_t style = 0;  // file, memory, decimal, binary
        uint64_t units = 0;
        bool unit = true, count = true, zeros = false, words = true, adaptive = true;
        std::string format(int64_t bytes) const {
            static constexpr const char* kUnits[] = {"bytes", "KB", "MB", "GB", "TB", "PB", "EB"};
            const double step = style == 1 || style == 3 ? 1024.0 : 1000.0;
            double v = std::abs(static_cast<double>(bytes));
            size_t u = 0;
            const auto allowed = [&](size_t k) { return units == 0 || (units >> k & 1) != 0; };
            size_t last = 0;
            for (size_t k = 0; k < std::size(kUnits); ++k) {
                if (allowed(k)) last = k;
            }
            while (u < last && (!allowed(u) || v >= step)) v /= step, ++u;
            while (u < last && !allowed(u)) v /= step, ++u;
            char b[48];
            std::snprintf(b, sizeof(b), "%.*f", u < 2 ? 0 : !adaptive || u > 2 ? 2 : 1, bytes < 0 ? -v : v);
            std::string number = b;
            if (!zeros && number.find('.') != std::string::npos) {
                while (number.back() == '0') number.pop_back();
                if (number.back() == '.') number.pop_back();
            }
            if (bytes == 0 && words) number = "Zero";
            std::string name = bytes == 0 && units == 0 ? "KB" : u == 0 && bytes == 1 ? "byte" : kUnits[u];
            return !unit ? number : !count ? name : number + " " + name;
        }
    };
    ObjcClass* bcf = cls_or_new("NSByteCountFormatter", nsobj, sizeof(ByteFormatter));
    CM(bcf, "alloc", +[](ObjcClass* c, SEL) -> void* { return objc::make_object<ByteFormatter>(c); });
    CM(bcf, "stringFromByteCount:countStyle:", +[](ObjcClass*, SEL, int64_t bytes, int64_t style) -> void* {
        ByteFormatter f;
        f.style = style;
        return new_text(f.format(bytes));
    });
    M(bcf, "stringFromByteCount:", +[](ByteFormatter* f, SEL, int64_t bytes) -> void* { return f ? new_text(f->format(bytes)) : nullptr; });
    M(bcf, "setCountStyle:", +[](ByteFormatter* f, SEL, int64_t v) { if (f) f->style = v; });
    M(bcf, "setAllowedUnits:", +[](ByteFormatter* f, SEL, uint64_t v) { if (f) f->units = v & 0x7F; });
    M(bcf, "setIncludesUnit:", +[](ByteFormatter* f, SEL, bool v) { if (f) f->unit = v; });
    M(bcf, "setIncludesCount:", +[](ByteFormatter* f, SEL, bool v) { if (f) f->count = v; });
    M(bcf, "setZeroPadsFractionDigits:", +[](ByteFormatter* f, SEL, bool v) { if (f) f->zeros = v; });
    M(bcf, "setAllowsNonnumericFormatting:", +[](ByteFormatter* f, SEL, bool v) { if (f) f->words = v; });
    M(bcf, "setAdaptive:", +[](ByteFormatter* f, SEL, bool v) { if (f) f->adaptive = v; });

    // --- NSTask --------------------------------------------------------------------------------------------------
    ObjcClass* task = cls_or_new("NSTask", nsobj, sizeof(TaskObj));
    CM(task, "alloc", +[](ObjcClass* c, SEL) -> void* { return objc::make_object<TaskObj>(c); });
    M(task, "setLaunchPath:", +[](TaskObj* t, SEL, void* p) { if (t) t->path = cf_string_utf8(p); });
    M(task, "launchPath", +[](TaskObj* t, SEL) -> void* { return t ? new_text(t->path) : nullptr; });
    M(task, "setExecutableURL:", +[](TaskObj* t, SEL, CFStringObj* url) { if (t) t->path = url ? url->utf8 : std::string(); });
    M(task, "setCurrentDirectoryPath:", +[](TaskObj* t, SEL, void* p) { if (t) t->directory = cf_string_utf8(p); });
    M(task, "setCurrentDirectoryURL:", +[](TaskObj* t, SEL, CFStringObj* url) { if (t) t->directory = url ? url->utf8 : std::string(); });
    M(task, "setArguments:", &task_set<&TaskObj::arguments>);
    M(task, "arguments", &task_get<&TaskObj::arguments>);
    M(task, "setEnvironment:", &task_set<&TaskObj::environment>);
    M(task, "environment", &task_get<&TaskObj::environment>);
    M(task, "setStandardOutput:", &task_set<&TaskObj::out>);
    M(task, "standardOutput", &task_get<&TaskObj::out>);
    M(task, "setStandardError:", &task_set<&TaskObj::err>);
    M(task, "standardError", &task_get<&TaskObj::err>);
    M(task, "setStandardInput:", &task_set<&TaskObj::in>);
    M(task, "standardInput", &task_get<&TaskObj::in>);
    M(task, "setTerminationHandler:", +[](TaskObj* t, SEL, void* blk) {
        if (!t) return;
        void* copy = blk ? darwin_Block_copy(blk) : nullptr;
        if (void* old = std::exchange(t->handler, copy)) darwin_Block_release(old);
    });
    M(task, "setQualityOfService:", +[](TaskObj*, SEL, int64_t) {});
    M(task, "launch", +[](TaskObj* t, SEL) { task_launch(t); });
    // The call that can say it: no such program, and the task never started.
    M(task, "launchAndReturnError:", +[](TaskObj* t, SEL, void** error) -> bool {
        if (t) task_log(t);
        set_cocoa_error(error, 4 /* NSFileNoSuchFileError */, "The file \xE2\x80\x9C" + (t ? t->path : std::string()) + "\xE2\x80\x9D doesn\xE2\x80\x99t exist.");
        return false;
    });
    CM(task, "launchedTaskWithLaunchPath:arguments:", +[](ObjcClass* c, SEL, void* path, void* args) -> void* {
        auto* t = objc::make_object<TaskObj>(c);
        t->path = cf_string_utf8(path);
        t->arguments = retain_any(args);
        task_launch(t);
        return objc::autorelease_object(t);
    });
    CM(task, "launchedTaskWithExecutableURL:arguments:error:terminationHandler:", +[](ObjcClass*, SEL, CFStringObj* url, void* args, void** error, void*) -> void* {
        MLR_LOGW(kTag, "NSTask: '%s' %s: no Mac programs run here", url ? url->utf8.c_str() : "", ns_describe(args).c_str());
        set_cocoa_error(error, 4, "no such program");
        return nullptr;
    });
    M(task, "isRunning", +[](TaskObj*, SEL) -> bool { return false; });
    M(task, "processIdentifier", +[](TaskObj*, SEL) -> int { return 0; });
    M(task, "terminationStatus", +[](TaskObj*, SEL) -> int { return kTaskNotFound; });
    M(task, "terminationReason", +[](TaskObj*, SEL) -> int64_t { return 1; });  // exit
    for (const char* s : {"waitUntilExit", "terminate", "interrupt"}) M(task, s, +[](TaskObj*, SEL) {});

    // --- NSPasteboard --------------------------------------------------------------------------------------------
    ObjcClass* pb = cls_or_new("NSPasteboard", nsobj);
    for (const char* s : {"generalPasteboard", "pasteboardWithUniqueName"}) {
        CM(pb, s, +[](ObjcClass* c, SEL) -> void* {
            static ObjcObject* const s_one = objc::alloc_object(c, sizeof(ObjcObject));
            return s_one;
        });
    }
    CM(pb, "pasteboardWithName:", +[](ObjcClass* c, SEL, void*) -> void* { return fw_msg(c, "generalPasteboard"); });
    M(pb, "clearContents", +[](ObjcObject*, SEL) -> int64_t {
        Pasteboard& p = pasteboard();
        std::lock_guard lock(p.mtx);
        paste_clear_locked(p);
        return p.changes;
    });
    M(pb, "declareTypes:owner:", +[](ObjcObject* self, SEL, void*, void*) -> int64_t { return fw_msg<int64_t>(self, "clearContents"); });
    M(pb, "addTypes:owner:", +[](ObjcObject* self, SEL, void*, void*) -> int64_t { return fw_msg<int64_t>(self, "changeCount"); });
    M(pb, "changeCount", +[](ObjcObject*, SEL) -> int64_t {
        std::lock_guard lock(pasteboard().mtx);
        return pasteboard().changes;
    });
    M(pb, "setString:forType:", +[](ObjcObject*, SEL, void* s, void* type) -> bool {
        void* copy = s ? make_nsstring(cf_string_utf8(s)) : nullptr;
        const bool ok = paste_put(paste_type(type), copy);
        release_any(copy);
        return ok;
    });
    M(pb, "stringForType:", +[](ObjcObject*, SEL, void* type) -> void* {
        void* v = paste_get(paste_type(type));
        return v && cf_is_string(v) ? new_text(cf_string_utf8(v)) : nullptr;
    });
    M(pb, "setData:forType:", +[](ObjcObject*, SEL, void* d, void* type) -> bool { return paste_put(paste_type(type), d); });
    M(pb, "dataForType:", +[](ObjcObject*, SEL, void* type) -> void* {
        void* v = paste_get(paste_type(type));
        if (!v || !cf_is_string(v)) return v;
        const std::string s = cf_string_utf8(v);
        return objc::autorelease_object(new_data(reinterpret_cast<const uint8_t*>(s.data()), s.size()));
    });
    M(pb, "types", +[](ObjcObject*, SEL) -> void* {
        auto* a = static_cast<CFArrayObj*>(make_owning_array(new_array()));
        std::lock_guard lock(pasteboard().mtx);
        for (const auto& item : pasteboard().items) a->items.push_back(make_nsstring(item.first));
        return objc::autorelease_object(a);
    });
    M(pb, "availableTypeFromArray:", +[](ObjcObject*, SEL, CFArrayObj* types) -> void* {
        for (void* t : types ? types->items : std::vector<void*>()) {
            if (paste_get(paste_type(t))) return t;
        }
        return nullptr;
    });
    M(pb, "writeObjects:", +[](ObjcObject*, SEL, CFArrayObj* objects) -> bool {
        for (void* o : objects ? objects->items : std::vector<void*>()) {
            if (cf_is_string(o)) return paste_put(kPasteText, o);
        }
        return false;
    });
    const auto has_string_class = +[](const CFArrayObj* classes) {
        return classes && paste_get(kPasteText) &&
               std::find(classes->items.begin(), classes->items.end(), static_cast<void*>(g_cls_nsstring)) != classes->items.end();
    };
    static bool (*const s_has_text)(const CFArrayObj*) = has_string_class;
    M(pb, "canReadObjectForClasses:options:", +[](ObjcObject*, SEL, CFArrayObj* classes, void*) -> bool { return s_has_text(classes); });
    M(pb, "readObjectsForClasses:options:", +[](ObjcObject*, SEL, CFArrayObj* classes, void*) -> void* {
        auto* a = static_cast<CFArrayObj*>(make_owning_array(new_array()));
        if (s_has_text(classes)) a->items.push_back(make_nsstring(cf_string_utf8(paste_get(kPasteText))));
        return objc::autorelease_object(a);
    });

    // --- NSSavePanel / NSOpenPanel -------------------------------------------------------------------------------
    // The answer is "cancelled": there is no window to pick a file in.
    ObjcClass* save = cls_or_new("NSSavePanel", g_cls_nswindow);
    ObjcClass* open = cls_or_new("NSOpenPanel", save);
    CM(save, "savePanel", +[](ObjcClass* c, SEL) -> void* { return objc::autorelease_object(objc::alloc_object(c, sizeof(ObjcObject))); });
    CM(open, "openPanel", +[](ObjcClass* c, SEL) -> void* { return objc::autorelease_object(objc::alloc_object(c, sizeof(ObjcObject))); });
    accept(save, {"setCanCreateDirectories:", "setShowsHiddenFiles:", "setExtensionHidden:", "setCanSelectHiddenExtension:",
                  "setAllowsOtherFileTypes:", "setTreatsFilePackagesAsDirectories:", "setShowsTagField:"},
           {"setMessage:", "setPrompt:", "setNameFieldStringValue:", "setNameFieldLabel:", "setAllowedFileTypes:",
            "setAllowedContentTypes:", "setDirectoryURL:", "setAccessoryView:"});
    accept(open, {"setCanChooseFiles:", "setCanChooseDirectories:", "setAllowsMultipleSelection:", "setResolvesAliases:"}, {});
    M(save, "runModal", +[](ObjcObject* self, SEL) -> int64_t {
        MLR_LOGW(kTag, "-[%s runModal]: no file panels on the phone: cancelled", objc_class_name(self));
        return 0;  // NSModalResponseCancel
    });
    static void (*const s_cancel)(void*) = +[](void* blk) {
        MLR_LOGW(kTag, "NSSavePanel / NSOpenPanel: no file panels on the phone: cancelled");
        if (!blk) return;
        void* copy = darwin_Block_copy(blk);
        on_main_queue([copy] {
            invoke_block(copy, int64_t{0});
            darwin_Block_release(copy);
        });
    };
    M(save, "beginWithCompletionHandler:", +[](ObjcObject*, SEL, void* blk) { s_cancel(blk); });
    M(save, "beginSheetModalForWindow:completionHandler:", +[](ObjcObject*, SEL, void*, void* blk) { s_cancel(blk); });
    M(save, "URL", +[](ObjcObject*, SEL) -> void* { return nullptr; });
    M(open, "URLs", +[](ObjcObject*, SEL) -> void* { return objc::autorelease_object(new_array()); });

    // --- NSFontManager, NSSecureTextField, NSWorkspaceOpenConfiguration, CAEDRMetadata ---------------------------
    // No fonts of the Mac are here: the lists are empty and there is no font by name, as for an unknown one.
    ObjcClass* fonts = cls_or_new("NSFontManager", nsobj);
    CM(fonts, "sharedFontManager", +[](ObjcClass* c, SEL) -> void* {
        static ObjcObject* const s_one = objc::alloc_object(c, sizeof(ObjcObject));
        return s_one;
    });
    for (const char* s : {"availableFonts", "availableFontFamilies"}) {
        M(fonts, s, +[](ObjcObject*, SEL) -> void* { return objc::autorelease_object(new_array()); });
    }
    M(fonts, "availableMembersOfFontFamily:", +[](ObjcObject*, SEL, void*) -> void* { return nullptr; });
    M(fonts, "fontWithFamily:traits:weight:size:", +[](ObjcObject*, SEL, void* family, uint64_t, int64_t, double size) -> void* {
        MLR_LOGW(kTag, "-[NSFontManager fontWithFamily:'%s' size:%.0f]: the Mac's fonts are not here (nil)", cf_string_utf8(family).c_str(), size);
        return nullptr;
    });
    for (const char* s : {"convertFont:toHaveTrait:", "convertFont:toNotHaveTrait:"}) {
        M(fonts, s, +[](ObjcObject*, SEL, void* font, uint64_t) -> void* { return font; });
    }
    M(fonts, "convertFont:toSize:", +[](ObjcObject*, SEL, void* font, double) -> void* { return font; });

    ObjcClass* field = objc::lookup_class("NSTextField");
    cls_or_new("NSSecureTextField", field, field->instance_size);

    ObjcClass* cfg = cls_or_new("NSWorkspaceOpenConfiguration", nsobj);
    CM(cfg, "configuration", +[](ObjcClass* c, SEL) -> void* { return objc::autorelease_object(objc::alloc_object(c, sizeof(ObjcObject))); });
    accept(cfg, {"setActivates:", "setHides:", "setHidesOthers:", "setAddsToRecentItems:", "setCreatesNewApplicationInstance:",
                 "setPromptsUserIfNeeded:", "setForPrinting:", "setAllowsRunningApplicationSubstitution:"},
           {"setArguments:", "setEnvironment:", "setAppleEvent:"});
    // Another application (an updater, a launcher, the game itself once more): none can be opened, the handler hears so.
    M(g_cls_nsworkspace, "openApplicationAtURL:configuration:completionHandler:", +[](ObjcObject*, SEL, CFStringObj* url, void*, void* blk) {
        const std::string what = url ? url->utf8 : std::string();
        MLR_LOGW(kTag, "-[NSWorkspace openApplicationAtURL:'%s']: no other applications here", what.c_str());
        if (!blk) return;
        void* copy = darwin_Block_copy(blk);
        on_main_queue([copy, what] {
            void* error = nullptr;
            set_cocoa_error(&error, 256 /* NSFileReadUnknownError */, "The application \xE2\x80\x9C" + what + "\xE2\x80\x9D can\xE2\x80\x99t be opened.");
            invoke_block(copy, static_cast<void*>(nullptr), error);
            darwin_Block_release(copy);
            release_any(error);
        });
    });

    // What a layer's HDR frames were mastered for; -[CAMetalLayer setEDRMetadata:] does not read it.
    ObjcClass* edr = cls_or_new("CAEDRMetadata", nsobj);
    static void* (*const s_edr)(ObjcClass*) = +[](ObjcClass* c) -> void* { return objc::autorelease_object(objc::alloc_object(c, sizeof(ObjcObject))); };
    CM(edr, "isAvailable", +[](ObjcClass*, SEL) -> bool { return true; });
    CM(edr, "HLGMetadata", +[](ObjcClass* c, SEL) -> void* { return s_edr(c); });
    CM(edr, "HDR10MetadataWithMinLuminance:maxLuminance:opticalOutputScale:", +[](ObjcClass* c, SEL, float, float, float) -> void* { return s_edr(c); });
    CM(edr, "HDR10MetadataWithDisplayInfo:contentInfo:opticalOutputScale:", +[](ObjcClass* c, SEL, void*, void*, float) -> void* { return s_edr(c); });

    // --- NSView: subviews. NSWindowController: the window of a storyboard ----------------------------------------
    static std::mutex s_sub_mtx;
    static std::unordered_map<const void*, std::vector<void*>> s_subviews;  // view -> its subviews, retained
    static std::unordered_map<const void*, const void*> s_parents;
    static void (*const s_add_subview)(void*, void*) = +[](void* parent, void* child) {
        if (!parent || !child) return;
        retain_any(child);
        fw_msg<void>(child, "removeFromSuperview");
        {
            std::lock_guard lock(s_sub_mtx);
            s_subviews[parent].push_back(child);
            s_parents[child] = parent;
        }
        // A Metal view put into the window's content view covers it: the mouse is over the view, not what is under it.
        if (class_is_kind(objc::object_class(child), g_cls_mtkview)) {
            void* expected = parent;
            g_event_view.compare_exchange_strong(expected, child, std::memory_order_acq_rel);
        }
    };
    ObjcClass* view = g_cls_nsview;
    M(view, "addSubview:", +[](ObjcObject* self, SEL, void* v) { s_add_subview(self, v); });
    M(view, "addSubview:positioned:relativeTo:", +[](ObjcObject* self, SEL, void* v, int64_t, void*) { s_add_subview(self, v); });
    M(view, "removeFromSuperview", +[](ObjcObject* self, SEL) {
        {
            std::lock_guard lock(s_sub_mtx);
            const auto it = s_parents.find(self);
            if (it == s_parents.end()) return;
            auto& list = s_subviews[it->second];
            list.erase(std::remove(list.begin(), list.end(), static_cast<void*>(self)), list.end());
            s_parents.erase(it);
        }
        release_any(self);
    });
    M(view, "subviews", +[](ObjcObject* self, SEL) -> void* {
        auto* a = static_cast<CFArrayObj*>(make_owning_array(new_array()));
        std::lock_guard lock(s_sub_mtx);
        if (const auto it = s_subviews.find(self); it != s_subviews.end()) {
            for (void* v : it->second) a->items.push_back(retain_any(v));
        }
        return objc::autorelease_object(a);
    });
    M(view, "initWithCoder:", +[](ObjcObject* self, SEL, void*) -> void* { return self; });
    accept(view, {"setNeedsDisplay:", "setNeedsLayout:", "setHidden:"}, {});
    M(view, "setNeedsDisplayInRect:", +[](ObjcObject*, SEL, NSRect) {});

    ObjcClass* wc = cls_or_new("NSWindowController", nsobj);
    M(wc, "initWithCoder:", +[](ObjcObject* self, SEL, void*) -> void* { return self; });
    M(wc, "showWindow:", +[](ObjcObject* self, SEL, void* sender) { fw_msg<void>(fw_msg(self, "window"), "makeKeyAndOrderFront:", sender); });
    M(wc, "close", +[](ObjcObject* self, SEL) { fw_msg<void>(fw_msg(self, "window"), "close"); });
    M(wc, "contentViewController", +[](ObjcObject* self, SEL) -> void* { return fw_msg(fw_msg(self, "window"), "contentViewController"); });
    M(wc, "setContentViewController:", +[](ObjcObject* self, SEL, void* c) { fw_msg<void>(fw_msg(self, "window"), "setContentViewController:", c); });
    for (const char* s : {"windowWillLoad", "windowDidLoad"}) M(wc, s, +[](ObjcObject*, SEL) {});
    // Its window is there from the start: made with it by the storyboard, or handed to -initWithWindow:.
    M(wc, "loadWindow", +[](ObjcObject*, SEL) {});
    M(wc, "isWindowLoaded", +[](ObjcObject*, SEL) -> bool { return true; });
    for (ObjcClass* c : {wc, cls_or_new("NSViewController", nsobj)}) {
        M(c, "storyboard", +[](ObjcObject* self, SEL) -> void* {
            const auto it = g_controller_storyboard.find(self);
            return it == g_controller_storyboard.end() ? nullptr : it->second;
        });
    }
    M(g_cls_nswindow, "windowController", +[](ObjcObject* self, SEL) -> void* {
        const auto it = g_window_controller.find(self);
        return it == g_window_controller.end() ? nullptr : it->second;
    });
    M(g_cls_nswindow, "setWindowController:", +[](ObjcObject* self, SEL, void* c) { g_window_controller[self] = c; });
    M(nsobj, "awakeFromNib", +[](ObjcObject*, SEL) {});

    // --- NSStoryboard --------------------------------------------------------------------------------------------
    g_cls_storyboard = cls_or_new("NSStoryboard", nsobj, sizeof(Storyboard));
    CM(g_cls_storyboard, "storyboardWithName:bundle:", +[](ObjcClass*, SEL, void* name, void*) -> void* {
        const std::string n = cf_string_utf8(name);
        const std::string dir = find_ui_resource(n + ".storyboardc");
        if (dir.empty()) MLR_LOGW(kTag, "NSStoryboard '%s': no such folder in the app's resources", n.c_str());
        return objc::autorelease_object(new_storyboard(dir));
    });
    CM(g_cls_storyboard, "mainStoryboard", +[](ObjcClass*, SEL) -> void* { return g_main_storyboard; });
    M(g_cls_storyboard, "instantiateInitialController", +[](Storyboard* sb, SEL) -> void* {
        void* c = sb && !sb->initial.empty() ? new_controller(sb, sb->initial) : nullptr;
        return c ? objc::autorelease_object(static_cast<ObjcObject*>(c)) : nullptr;
    });
    M(g_cls_storyboard, "instantiateControllerWithIdentifier:", +[](Storyboard* sb, SEL, void* id) -> void* {
        void* c = sb && id ? new_controller(sb, cf_string_utf8(id)) : nullptr;
        return c ? objc::autorelease_object(static_cast<ObjcObject*>(c)) : nullptr;
    });

    // --- MTKView -------------------------------------------------------------------------------------------------
    g_cls_mtkview = cls_or_new("MTKView", g_cls_nsview);
    ObjcClass* mv = g_cls_mtkview;
    M(mv, "initWithFrame:device:", +[](ObjcObject* self, SEL, NSRect, void* device) -> void* { return mtk_init(self, device); });
    M(mv, "initWithFrame:", +[](ObjcObject* self, SEL, NSRect) -> void* { return mtk_init(self, nullptr); });
    M(mv, "initWithCoder:", +[](ObjcObject* self, SEL, void*) -> void* { return mtk_init(self, nullptr); });
    M(mv, "makeBackingLayer", +[](ObjcObject* self, SEL) -> void* {
        const MtkState& s = mtk(self);
        void* l = fw_msg(objc::lookup_class("CAMetalLayer"), "layer");
        if (s.device) fw_msg<void>(l, "setDevice:", s.device);
        fw_msg<void>(l, "setPixelFormat:", s.color_format);
        fw_msg<void>(l, "setFramebufferOnly:", s.framebuffer_only);
        fw_msg<void>(l, "setDrawableSize:", s.size);
        fw_msg<void>(l, "setDelegate:", static_cast<void*>(self));
        return l;
    });
    M(mv, "device", +[](ObjcObject* self, SEL) -> void* { return mtk(self).device; });
    M(mv, "setDevice:", +[](ObjcObject* self, SEL, void* device) {
        retain_any(device);
        release_any(std::exchange(mtk(self).device, device));
        fw_msg<void>(mtk_layer(self), "setDevice:", device);
    });
    M(mv, "preferredDevice", +[](ObjcObject* self, SEL) -> void* { return fw_msg(mtk_layer(self), "device"); });
    M(mv, "delegate", +[](ObjcObject* self, SEL) -> void* {
        void* d = mtk_delegate(mtk(self));
        return d ? objc::autorelease_object(static_cast<ObjcObject*>(d)) : nullptr;
    });
    M(mv, "setDelegate:", +[](ObjcObject* self, SEL, void* d) {
        MtkState& s = mtk(self);
        objc::weak_store(s.delegate, d);
        s.told = NSSize{};
        mtk_update_later(self);
    });
    M(mv, "currentDrawable", +[](ObjcObject* self, SEL) -> void* { return mtk_current_drawable(self); });
    M(mv, "currentRenderPassDescriptor", +[](ObjcObject* self, SEL) -> void* { return mtk_current_pass(self); });
    M(mv, "depthStencilTexture", +[](ObjcObject* self, SEL) -> void* { return mtk_depth_texture(mtk(self)); });
    M(mv, "multisampleColorTexture", +[](ObjcObject* self, SEL) -> void* { return mtk_multisample_texture(mtk(self)); });
    M(mv, "releaseDrawables", +[](ObjcObject* self, SEL) {
        MtkState& s = mtk(self);
        mtk_end_frame(s);
        release_any(std::exchange(s.depth, nullptr));
        release_any(std::exchange(s.multisample, nullptr));
    });
    M(mv, "draw", +[](ObjcObject* self, SEL) { mtk_draw(self); });
    M(mv, "drawRect:", +[](ObjcObject*, SEL, NSRect) {});
    M(mv, "setNeedsDisplay:", +[](ObjcObject* self, SEL, bool v) {
        if (!v || !mtk(self).on_demand) return;
        on_main_queue([self] { if (mtk_if_alive(self)) mtk_draw(self); });
    });
    M(mv, "colorPixelFormat", +[](ObjcObject* self, SEL) -> uint64_t { return mtk(self).color_format; });
    M(mv, "setColorPixelFormat:", +[](ObjcObject* self, SEL, uint64_t v) {
        MtkState& s = mtk(self);
        s.color_format = v;
        release_any(std::exchange(s.multisample, nullptr));
        fw_msg<void>(mtk_layer(self), "setPixelFormat:", v);
    });
    M(mv, "depthStencilPixelFormat", +[](ObjcObject* self, SEL) -> uint64_t { return mtk(self).depth_format; });
    M(mv, "setDepthStencilPixelFormat:", +[](ObjcObject* self, SEL, uint64_t v) {
        MtkState& s = mtk(self);
        s.depth_format = v;
        release_any(std::exchange(s.depth, nullptr));
    });
    M(mv, "sampleCount", +[](ObjcObject* self, SEL) -> uint64_t { return mtk(self).samples; });
    M(mv, "setSampleCount:", +[](ObjcObject* self, SEL, uint64_t v) {
        MtkState& s = mtk(self);
        s.samples = std::max<uint64_t>(1, v);
        release_any(std::exchange(s.depth, nullptr));
        release_any(std::exchange(s.multisample, nullptr));
    });
    M(mv, "clearColor", +[](ObjcObject* self, SEL) -> MtkClearColor { return mtk(self).clear; });
    M(mv, "setClearColor:", +[](ObjcObject* self, SEL, MtkClearColor c) { mtk(self).clear = c; });
    M(mv, "clearDepth", +[](ObjcObject* self, SEL) -> double { return mtk(self).clear_depth; });
    M(mv, "setClearDepth:", +[](ObjcObject* self, SEL, double v) { mtk(self).clear_depth = v; });
    M(mv, "clearStencil", +[](ObjcObject* self, SEL) -> uint32_t { return mtk(self).clear_stencil; });
    M(mv, "setClearStencil:", +[](ObjcObject* self, SEL, uint32_t v) { mtk(self).clear_stencil = v; });
    M(mv, "preferredFramesPerSecond", +[](ObjcObject* self, SEL) -> int64_t { return mtk(self).fps; });
    M(mv, "setPreferredFramesPerSecond:", +[](ObjcObject* self, SEL, int64_t v) {
        mtk(self).fps = v;
        mtk_update_later(self);
    });
    M(mv, "isPaused", +[](ObjcObject* self, SEL) -> bool { return mtk(self).paused; });
    M(mv, "setPaused:", +[](ObjcObject* self, SEL, bool v) {
        mtk(self).paused = v;
        mtk_update_later(self);
    });
    M(mv, "enableSetNeedsDisplay", +[](ObjcObject* self, SEL) -> bool { return mtk(self).on_demand; });
    M(mv, "setEnableSetNeedsDisplay:", +[](ObjcObject* self, SEL, bool v) {
        mtk(self).on_demand = v;
        mtk_update_later(self);
    });
    M(mv, "autoResizeDrawable", +[](ObjcObject* self, SEL) -> bool { return mtk(self).auto_resize; });
    M(mv, "setAutoResizeDrawable:", +[](ObjcObject* self, SEL, bool v) { mtk(self).auto_resize = v; });
    M(mv, "framebufferOnly", +[](ObjcObject* self, SEL) -> bool { return mtk(self).framebuffer_only; });
    M(mv, "setFramebufferOnly:", +[](ObjcObject* self, SEL, bool v) {
        mtk(self).framebuffer_only = v;
        fw_msg<void>(mtk_layer(self), "setFramebufferOnly:", v);
    });
    M(mv, "presentsWithTransaction", +[](ObjcObject*, SEL) -> bool { return false; });
    accept(mv, {"setPresentsWithTransaction:", "setDepthStencilAttachmentTextureUsage:", "setMultisampleColorAttachmentTextureUsage:",
                "setDepthStencilStorageMode:"}, {"setColorspace:"});
    for (const char* s : {"drawableSize", "preferredDrawableSize"}) {
        M(mv, s, +[](ObjcObject* self, SEL) -> NSSize { return mtk(self).size; });
    }
    M(mv, "setDrawableSize:", +[](ObjcObject* self, SEL, NSSize v) {
        if (v.w < 1.0 || v.h < 1.0) return;
        mtk(self).size = v;
        fw_msg<void>(mtk_layer(self), "setDrawableSize:", v);
        mtk_update_later(self);
    });
#undef M
#undef CM
    MLR_LOGI(kTag, "Application extras registered (NSJSONSerialization, NSTask, NSPasteboard, NSByteCountFormatter, file "
             "panels, NSStoryboard, MTKView, IOSurface)");
}
}  // namespace
