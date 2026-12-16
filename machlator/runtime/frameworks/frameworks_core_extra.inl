// Part of frameworks_core.cpp (included there at namespace machlator::frameworks level): Foundation / CoreFoundation
// classes and functions beyond what Cyberpunk 2077 needs. First user: Unreal Engine 4.27 (Lies of P); carried over
// from that game's port, where this code sat inside its copy of frameworks_core.cpp. Nothing here is registered
// unless an engine module asks for it (register_foundation_extras).

}  // namespace machlator::frameworks (reopened below; the stubs need C linkage)


// Variadic methods: Darwin arm64 passes the anonymous arguments on the stack, so each stub hands the impl a pointer
// to them (the stack as the caller left it: objc_msgSend tail-calls).
extern "C" void* ue4_fw_str_with_format(void*, const char*, void*, ...);
extern "C" void* ue4_fw_str_init_with_format(void*, const char*, void*, ...);
extern "C" void* ue4_fw_str_append_format(void*, const char*, void*, ...);
extern "C" void* ue4_fw_dict_with_objects_and_keys(void*, const char*, void*, ...);
extern "C" void* ue4_fw_dict_init_with_objects_and_keys(void*, const char*, void*, ...);
extern "C" void* ue4_fw_arr_with_objects(void*, const char*, void*, ...);
extern "C" void* ue4_fw_predicate_with_format(void*, const char*, void*, ...);
extern "C" void ue4_fw_exc_raise_format(void*, const char*, void*, void*, ...);
extern "C" void ue4_fw_nslog(void*, ...);
#define UE4_FW_VA_STUB(name, reg)                    \
    ".globl " #name "\n"                             \
    ".type " #name ", %function\n"                   \
    ".p2align 2\n" #name ":\n"                       \
    "    mov " #reg ", sp\n"                         \
    "    b " #name "_impl\n"                         \
    ".size " #name ", .-" #name "\n"
__asm__(".text\n"
        UE4_FW_VA_STUB(ue4_fw_str_with_format, x3)
        UE4_FW_VA_STUB(ue4_fw_str_init_with_format, x3)
        UE4_FW_VA_STUB(ue4_fw_str_append_format, x3)
        UE4_FW_VA_STUB(ue4_fw_dict_with_objects_and_keys, x3)
        UE4_FW_VA_STUB(ue4_fw_dict_init_with_objects_and_keys, x3)
        UE4_FW_VA_STUB(ue4_fw_arr_with_objects, x3)
        UE4_FW_VA_STUB(ue4_fw_predicate_with_format, x3)
        UE4_FW_VA_STUB(ue4_fw_exc_raise_format, x4)
        UE4_FW_VA_STUB(ue4_fw_nslog, x1));
#undef UE4_FW_VA_STUB

extern "C" int darwin_stat(const char*, machlator::darwin::DarwinStat*);
extern "C" int darwin_mkdir(const char*, mode_t);
extern "C" int darwin_unlink(const char*);
extern "C" int darwin_rmdir(const char*);
extern "C" int darwin_access(const char*, int);
extern "C" void* darwin_opendir(const char*);
extern "C" machlator::darwin::DarwinDirent* darwin_readdir(void*);
extern "C" int darwin_closedir(void*);

namespace machlator::frameworks {
namespace {

// --- Mutable CFDictionary, CFNumberCreate, CFEqual, CFBooleanGetValue (Lies of P: IOKit HID matching dictionaries,
// FMacPlatformMisc). Keys go through cf_dictionary_key like the immutable dictionaries; with key / value callbacks
// (kCFTypeDictionary*CallBacks) the dictionary retains its values until it is released.
std::mutex g_retaining_dicts_mtx;
std::unordered_set<const void*> g_retaining_dicts;  // mutable dictionaries created with value callbacks
void cf_dict_release_values(objc::ObjcObject* o) {
    auto* d = static_cast<CFDictObj*>(o);
    for (auto& kv : d->kv) objc::release_object(static_cast<objc::ObjcObject*>(kv.second));
    d->kv.~DictStore();
    std::lock_guard lock(g_retaining_dicts_mtx);
    g_retaining_dicts.erase(o);
}
void* cf_dict_create_mutable(void*, long, const void* key_callbacks, const void* value_callbacks) {
    auto* d = static_cast<CFDictObj*>(objc::alloc_object(g_cls_nsmutable_dict, sizeof(CFDictObj)));
    new (&d->kv) DictStore();
    if (value_callbacks) {
        objc::set_object_dtor(d, &cf_dict_release_values);
        std::lock_guard lock(g_retaining_dicts_mtx);
        g_retaining_dicts.insert(d);
    } else {
        objc::set_object_dtor(d, &cf_dict_obj_dtor);
    }
    (void)key_callbacks;
    return d;
}
bool cf_dict_retains(const CFDictObj* d) {
    std::lock_guard lock(g_retaining_dicts_mtx);
    return g_retaining_dicts.count(d) != 0;
}
// The copy holds its values as the source does (it was made with the same callbacks).
void* cf_dict_create_mutable_copy(void*, long, const void* source) {
    if (!source || cf_kind_of(source) != CfKind::kDictionary) return nullptr;
    const auto* s = static_cast<const CFDictObj*>(source);
    const bool retains = s->owns_values || cf_dict_retains(s);
    auto* d = static_cast<CFDictObj*>(cf_dict_create_mutable(nullptr, 0, nullptr, retains ? source : nullptr));
    d->kv = s->kv;
    if (retains) {
        for (auto& kv : d->kv) {
            if (kv.second) objc::retain_object(static_cast<objc::ObjcObject*>(kv.second));
        }
    }
    return d;
}
// A message box of the system (no window of the game needed): like NSAlert, its text goes to the log and the answer is
// the default button. The last two arguments come on the stack in both ABIs.
int32_t cf_user_notification_display_alert(double, uint64_t flags, void*, void*, void*, void* header, void* message,
                                           void* button, void* alternate, void* other, uint64_t* response) {
    MLR_LOGW(kTag, "CFUserNotificationDisplayAlert (flags 0x%llx, not shown on the phone): '%s' | '%s' | buttons: '%s' '%s' "
             "'%s' -> the first one", static_cast<unsigned long long>(flags), cf_string_utf8(header).c_str(),
             cf_string_utf8(message).c_str(), cf_string_utf8(button).c_str(), cf_string_utf8(alternate).c_str(),
             cf_string_utf8(other).c_str());
    if (response) *response = 0;  // kCFUserNotificationDefaultResponse
    return 0;
}
void cf_dict_put(void* dict, const void* key, const void* value, bool replace) {
    if (!dict || !key) return;
    if (cf_kind_of(dict) != CfKind::kDictionary) {
        cf_log_once_per_class("CFDictionarySetValue on a non-dictionary (ignored)", dict, __builtin_return_address(0));
        return;
    }
    auto* d = static_cast<CFDictObj*>(dict);
    const std::string k = cf_dictionary_key(key);
    auto it = d->kv.find(k);
    if (it != d->kv.end() && !replace) return;
    const bool retains = d->owns_values || cf_dict_retains(d);
    if (retains) objc::retain_object(static_cast<objc::ObjcObject*>(const_cast<void*>(value)));
    if (it != d->kv.end()) {
        if (retains) objc::release_object(static_cast<objc::ObjcObject*>(it->second));
        it->second = const_cast<void*>(value);
    } else {
        d->kv.emplace(k, const_cast<void*>(value));
    }
}
void cf_dict_set_value(void* d, const void* k, const void* v) { cf_dict_put(d, k, v, true); }
void cf_dict_add_value(void* d, const void* k, const void* v) { cf_dict_put(d, k, v, false); }
bool cf_dict_contains_key(void* dict, const void* key) {
    if (!dict || !key || cf_kind_of(dict) != CfKind::kDictionary) return false;
    return static_cast<CFDictObj*>(dict)->kv.count(cf_dictionary_key(key)) != 0;
}
// The applier gets each key as a new string (the shim keeps key contents, not key objects); kept alive for good.
void cf_dict_apply(void* dict, void (*applier)(const void*, const void*, void*), void* ctx) {
    if (!dict || !applier || cf_kind_of(dict) != CfKind::kDictionary) return;
    std::vector<std::pair<std::string, void*>> items;
    for (auto& kv : static_cast<CFDictObj*>(dict)->kv) items.emplace_back(kv.first, kv.second);
    for (auto& it : items) applier(make_nsstring(it.first), it.second, ctx);
}
// CFNumberType: 1..4 SInt8/16/32/64, 5 Float32, 6 Float64, 7 char, 8 short, 9 int, 10 long, 11 long long, 12 float,
// 13 double, 14 CFIndex, 15 NSInteger, 16 CGFloat.
void* cf_number_create(void*, long type, const void* value) {
    if (!value) return nullptr;
    auto* num = static_cast<CFNumberObj*>(objc::alloc_object(g_cls_nsnumber, sizeof(CFNumberObj)));
    switch (type) {
        case 1: case 7: num->i64 = *static_cast<const int8_t*>(value); break;
        case 2: case 8: num->i64 = *static_cast<const int16_t*>(value); break;
        case 3: case 9: num->i64 = *static_cast<const int32_t*>(value); break;
        case 5: case 12: num->f64 = *static_cast<const float*>(value); num->is_float = true; break;
        case 6: case 13: case 16: num->f64 = *static_cast<const double*>(value); num->is_float = true; break;
        default: num->i64 = *static_cast<const int64_t*>(value); break;
    }
    if (num->is_float) {
        num->i64 = static_cast<int64_t>(num->f64);
    } else {
        num->f64 = static_cast<double>(num->i64);
    }
    return num;
}
bool cf_boolean_get_value(const void* b) {
    if (b == g_cf_boolean_true_ptr) return true;
    if (b == g_cf_boolean_false_ptr || !b) return false;
    CfNumberValue v;
    return cf_number_value(b, &v) && (v.is_float ? v.f != 0.0 : v.i != 0);
}
bool cf_equal(const void* a, const void* b) {
    if (a == b) return true;
    if (!a || !b) return false;
    const CfKind ka = cf_kind_of(a), kb = cf_kind_of(b);
    if (ka == CfKind::kString && kb == CfKind::kString) return cf_string_utf8(a) == cf_string_utf8(b);
    CfNumberValue va, vb;
    if (cf_number_value(a, &va) && cf_number_value(b, &vb)) {
        if (va.is_float || vb.is_float) {
            return (va.is_float ? va.f : static_cast<double>(va.i)) == (vb.is_float ? vb.f : static_cast<double>(vb.i));
        }
        return va.i == vb.i;
    }
    // Collections and data by contents, as CFEqual compares them (Unity 6's TLS compares the subject and issuer name
    // arrays SecCertificateCopyValues gives to tell self-signed roots).
    if (ka == CfKind::kData && kb == CfKind::kData) {
        return static_cast<const CFDataObj*>(a)->bytes == static_cast<const CFDataObj*>(b)->bytes;
    }
    if (ka == CfKind::kArray && kb == CfKind::kArray) {
        const auto& x = static_cast<const CFArrayObj*>(a)->items;
        const auto& y = static_cast<const CFArrayObj*>(b)->items;
        if (x.size() != y.size()) return false;
        for (size_t i = 0; i < x.size(); ++i) {
            if (!cf_equal(x[i], y[i])) return false;
        }
        return true;
    }
    if (ka == CfKind::kDictionary && kb == CfKind::kDictionary) {
        const auto& x = static_cast<const CFDictObj*>(a)->kv;
        const auto& y = static_cast<const CFDictObj*>(b)->kv;
        if (x.size() != y.size()) return false;
        for (const auto& [k, v] : x) {
            auto it = y.find(k);
            if (it == y.end() || !cf_equal(v, it->second)) return false;
        }
        return true;
    }
    cf_log_once_per_class("CFEqual of two distinct objects that are neither strings nor numbers (false)", a,
                          __builtin_return_address(0));
    return false;
}



std::string ns_describe(const void* obj);
// frameworks_app_extra.inl
void register_app_extras(loader::SymbolResolver& resolver);
// frameworks_foundation_more.inl
void register_foundation_more(loader::SymbolResolver& resolver);
// frameworks_controls.inl
void register_controls(loader::SymbolResolver& resolver);
std::string nib_path(const std::string& name);
void* new_view_of_nib(const std::string& nib);
std::mutex g_vc_nib_mtx;
std::unordered_map<const void*, std::string> g_vc_nibs;  // view controller -> the nib its view comes from

void append_utf32(std::string& out, uint32_t cp) {
    if (cp < 0x80) {
        out += static_cast<char>(cp);
    } else if (cp < 0x800) {
        out += static_cast<char>(0xC0 | (cp >> 6));
        out += static_cast<char>(0x80 | (cp & 0x3F));
    } else if (cp < 0x10000) {
        out += static_cast<char>(0xE0 | (cp >> 12));
        out += static_cast<char>(0x80 | ((cp >> 6) & 0x3F));
        out += static_cast<char>(0x80 | (cp & 0x3F));
    } else if (cp < 0x110000) {
        out += static_cast<char>(0xF0 | (cp >> 18));
        out += static_cast<char>(0x80 | ((cp >> 12) & 0x3F));
        out += static_cast<char>(0x80 | ((cp >> 6) & 0x3F));
        out += static_cast<char>(0x80 | (cp & 0x3F));
    } else {
        out += "\xEF\xBF\xBD";
    }
}

// NSString format (printf plus %@ objects, %C unichar, %S unichar strings, %ls UTF-32 strings). `va` = the caller's
// anonymous arguments, one 8-byte slot each (Darwin arm64).
std::string ns_format(const char* fmt, const uint64_t* va) {
    std::string out;
    if (!fmt) return out;
    size_t ai = 0;
    auto next = [&]() -> uint64_t { return va ? va[ai++] : 0; };
    for (const char* p = fmt; *p; ++p) {
        if (*p != '%') {
            out += *p;
            continue;
        }
        ++p;
        if (*p == '%') {
            out += '%';
            continue;
        }
        std::string spec = "%";
        while (*p && std::strchr("-+ #0'", *p)) spec += *p++;
        if (*p == '*') {
            spec += std::to_string(static_cast<int>(next()));
            ++p;
        } else {
            while (*p >= '0' && *p <= '9') spec += *p++;
        }
        if (*p == '.') {
            spec += *p++;
            if (*p == '*') {
                spec += std::to_string(static_cast<int>(next()));
                ++p;
            } else {
                while (*p >= '0' && *p <= '9') spec += *p++;
            }
        }
        std::string len;
        while (*p && std::strchr("hlqLzjt", *p)) len += *p++;
        const char conv = *p;
        if (!conv) break;
        const bool wide = len.find('l') != std::string::npos || len.find('q') != std::string::npos ||
                          len.find('z') != std::string::npos || len.find('j') != std::string::npos ||
                          len.find('t') != std::string::npos;
        char buf[512];
        buf[0] = 0;
        switch (conv) {
            case '@':
            case 'K':
                out += ns_describe(reinterpret_cast<void*>(next()));
                continue;
            case 'd': case 'i': {
                const uint64_t raw = next();
                long long v = wide ? static_cast<long long>(raw)
                                   : (len == "hh" ? static_cast<signed char>(raw)
                                      : len == "h" ? static_cast<short>(raw) : static_cast<int>(raw));
                std::snprintf(buf, sizeof(buf), (spec + "ll" + conv).c_str(), v);
                break;
            }
            case 'u': case 'x': case 'X': case 'o': {
                const uint64_t raw = next();
                unsigned long long v = wide ? raw
                                            : (len == "hh" ? static_cast<unsigned char>(raw)
                                               : len == "h" ? static_cast<unsigned short>(raw) : static_cast<uint32_t>(raw));
                std::snprintf(buf, sizeof(buf), (spec + "ll" + conv).c_str(), v);
                break;
            }
            case 'f': case 'F': case 'e': case 'E': case 'g': case 'G': case 'a': case 'A': {
                const uint64_t raw = next();
                double d;
                std::memcpy(&d, &raw, sizeof(d));
                std::snprintf(buf, sizeof(buf), (spec + conv).c_str(), d);
                break;
            }
            case 'c':
                std::snprintf(buf, sizeof(buf), (spec + 'c').c_str(), static_cast<int>(next()));
                break;
            case 'C': {
                std::string u;
                append_utf32(u, static_cast<uint16_t>(next()));
                out += u;
                continue;
            }
            case 'p':
                std::snprintf(buf, sizeof(buf), (spec + 'p').c_str(), reinterpret_cast<void*>(next()));
                break;
            case 's': {
                const uint64_t raw = next();
                if (wide) {  // %ls: wchar_t (UTF-32) string
                    std::string u;
                    for (const auto* w = reinterpret_cast<const uint32_t*>(raw); w && *w; ++w) append_utf32(u, *w);
                    std::snprintf(buf, sizeof(buf), (spec + 's').c_str(), u.c_str());
                } else {
                    const char* s = reinterpret_cast<const char*>(raw);
                    if (spec == "%") {  // no width / precision: no length limit
                        out += s ? s : "(null)";
                        continue;
                    }
                    std::snprintf(buf, sizeof(buf), (spec + 's').c_str(), s ? s : "(null)");
                }
                break;
            }
            case 'S': {  // unichar (UTF-16) string
                const auto* w = reinterpret_cast<const char16_t*>(next());
                size_t n = 0;
                while (w && w[n]) ++n;
                out += w ? utf16_to_utf8(w, n) : std::string("(null)");
                continue;
            }
            case 'n':
                next();
                continue;
            default:
                out += spec + len + conv;  // unknown conversion: kept as written
                continue;
        }
        out += buf;
    }
    return out;
}

std::string ns_describe(const void* obj) {
    if (!obj) return "(null)";
    switch (cf_kind_of(obj)) {
        case CfKind::kString: return cf_string_utf8(obj);
        case CfKind::kBoolean:
        case CfKind::kNumber: {
            CfNumberValue v;
            if (!cf_number_value(obj, &v)) break;
            char b[48];
            if (v.is_float) std::snprintf(b, sizeof(b), "%.17g", v.f);
            else if (v.is_unsigned) std::snprintf(b, sizeof(b), "%llu", static_cast<unsigned long long>(v.i));
            else std::snprintf(b, sizeof(b), "%lld", static_cast<long long>(v.i));
            return b;
        }
        case CfKind::kArray: {
            std::string s = "(";
            const auto* a = static_cast<const CFArrayObj*>(obj);
            for (size_t i = 0; i < a->items.size(); ++i) s += (i ? ", " : "") + ns_describe(a->items[i]);
            return s + ")";
        }
        default: break;
    }
    const auto* o = static_cast<const objc::ObjcObject*>(obj);
    // A game class with its own -description (NSObject's answers the same text as below, no recursion).
    if (o->isa && o->isa->name) {
        for (auto* c = o->isa; c && c != objc::lookup_class("NSObject"); c = c->superclass) {
            if (c->methods.count("description")) {
                using Fn = void* (*)(const void*, objc::SEL);
                void* d = reinterpret_cast<Fn>(&objc::mlr_objc_msgSend)(obj, objc::register_selector("description"));
                if (d && cf_is_string(d)) return cf_string_utf8(d);
                break;
            }
        }
    }
    char b[160];
    std::snprintf(b, sizeof(b), "<%s: %p>", o->isa && o->isa->name ? o->isa->name : "?", obj);
    return b;
}

template <typename R = void*, typename... A>
R fw_msg(const void* obj, const char* sel, A... args) {
    using Fn = R (*)(const void*, objc::SEL, A...);
    return reinterpret_cast<Fn>(&objc::mlr_objc_msgSend)(obj, objc::register_selector(sel), args...);
}

bool fw_responds(const void* obj, const char* sel) {
    return obj && fw_msg<bool>(obj, "respondsToSelector:", objc::register_selector(sel));
}

// String encodings (NSStringEncoding).
constexpr uint64_t kEncASCII = 1, kEncUTF8 = 4, kEncLatin1 = 5, kEncUnicode = 10, kEncUTF16BE = 0x90000100,
                   kEncUTF16LE = 0x94000100, kEncUTF32 = 0x8c000100, kEncUTF32BE = 0x98000100,
                   kEncUTF32LE = 0x9c000100, kEncMacRoman = 30, kEncWindowsLatin1 = 12;

// Bytes in `enc` -> UTF-8. false: an encoding not handled here (logged by the caller).
bool decode_bytes(const uint8_t* b, size_t n, uint64_t enc, std::string* out) {
    out->clear();
    if (!b) return true;
    switch (enc) {
        case kEncUTF8: case kEncASCII: case kEncMacRoman: case 0:
            out->assign(reinterpret_cast<const char*>(b), n);
            return true;
        case kEncLatin1: case kEncWindowsLatin1:
            for (size_t i = 0; i < n; ++i) append_utf32(*out, b[i]);
            return true;
        case kEncUnicode: case kEncUTF16LE: case kEncUTF16BE: {
            const bool be = enc == kEncUTF16BE;
            std::u16string u(n / 2, u'\0');
            for (size_t i = 0; i < n / 2; ++i) {
                u[i] = be ? static_cast<char16_t>((b[2 * i] << 8) | b[2 * i + 1])
                          : static_cast<char16_t>(b[2 * i] | (b[2 * i + 1] << 8));
            }
            size_t start = (!u.empty() && u[0] == 0xFEFF) ? 1 : 0;  // NSUnicodeStringEncoding may carry a BOM
            *out = utf16_to_utf8(u.data() + start, u.size() - start);
            return true;
        }
        case kEncUTF32: case kEncUTF32LE: case kEncUTF32BE: {
            const bool be = enc == kEncUTF32BE;
            for (size_t i = 0; i + 4 <= n; i += 4) {
                uint32_t cp = be ? (uint32_t(b[i]) << 24 | uint32_t(b[i + 1]) << 16 | uint32_t(b[i + 2]) << 8 | b[i + 3])
                                 : (uint32_t(b[i]) | uint32_t(b[i + 1]) << 8 | uint32_t(b[i + 2]) << 16 | uint32_t(b[i + 3]) << 24);
                if (i == 0 && cp == 0xFEFF) continue;
                append_utf32(*out, cp);
            }
            return true;
        }
        default:
            return false;
    }
}

// UTF-8 -> bytes in `enc` (no terminator). false: not handled.
bool encode_string(const std::string& s, uint64_t enc, std::string* out) {
    out->clear();
    switch (enc) {
        case kEncUTF8: case kEncASCII: case kEncMacRoman: case kEncLatin1: case kEncWindowsLatin1: case 0:
            *out = s;
            return true;
        case kEncUnicode: case kEncUTF16LE: case kEncUTF16BE: {
            const std::u16string u = utf8_to_utf16(s);
            for (char16_t c : u) {
                if (enc == kEncUTF16BE) { out->push_back(char(c >> 8)); out->push_back(char(c & 0xFF)); }
                else { out->push_back(char(c & 0xFF)); out->push_back(char(c >> 8)); }
            }
            return true;
        }
        case kEncUTF32: case kEncUTF32LE: case kEncUTF32BE: {
            const std::u16string u = utf8_to_utf16(s);
            for (size_t i = 0; i < u.size(); ++i) {
                uint32_t cp = u[i];
                if (cp >= 0xD800 && cp < 0xDC00 && i + 1 < u.size() && u[i + 1] >= 0xDC00 && u[i + 1] < 0xE000) {
                    cp = 0x10000 + ((cp - 0xD800) << 10) + (u[i + 1] - 0xDC00);
                    ++i;
                }
                for (int k = 0; k < 4; ++k) {
                    const int sh = enc == kEncUTF32BE ? (24 - 8 * k) : 8 * k;
                    out->push_back(char((cp >> sh) & 0xFF));
                }
            }
            return true;
        }
        default:
            return false;
    }
}

// The receiver of an -init... method: a fresh NSString from +alloc (zeroed: its std::string is constructed here).
void* str_init(void* self, const std::string& s) {
    if (!self) return nullptr;
    auto* o = static_cast<CFStringObj*>(self);
    if (!instance_of(o, g_cls_nsstring)) return make_nsstring(s);
    new (&o->utf8) std::string(s);
    objc::set_object_dtor(o, &cf_string_obj_dtor);
    return o;
}

CFArrayObj* new_array(objc::ObjcClass* cls = nullptr) {
    return static_cast<CFArrayObj*>(nsarr_cls_array(cls ? cls : g_cls_nsarray, nullptr));
}
CFDictObj* new_dict(objc::ObjcClass* cls = nullptr) {
    return static_cast<CFDictObj*>(nsdict_cls_dict(cls ? cls : g_cls_nsdict, nullptr));
}
// A container a creator made for the game: an NSMutableArray / NSMutableDictionary itself retains its values (and
// those added later, make_owning_*), and since 0.3.8 so does an NSArray / NSDictionary ([NSArray arrayWithObjects:],
// @[...], @{...}: the game drops its own references after making one). Subclasses keep the old behaviour.
template <typename T>
T* own_if_mutable(T* r) {
    if constexpr (std::is_same_v<T, CFArrayObj>) {
        if (r && (r->isa == g_cls_nsmutable_array || r->isa == g_cls_nsarray)) make_owning_array(r);
    } else {
        if (r && (r->isa == g_cls_nsmutable_dict || r->isa == g_cls_nsdict)) make_owning_dict(r);
    }
    return r;
}
CFNumberObj* new_number(int64_t i, double f, bool is_float) {
    auto* n = static_cast<CFNumberObj*>(objc::alloc_object(g_cls_nsnumber, sizeof(CFNumberObj)));
    n->i64 = i;
    n->f64 = f;
    n->is_float = is_float;
    return n;
}
// The key object of a stored dictionary key (strings are kept as text, numbers as "\x02<value>").
void* key_object(const std::string& k) {
    if (!k.empty() && k[0] == '\x02') {
        const char* t = k.c_str() + 1;
        if (std::strpbrk(t, ".eEn")) { const double d = std::strtod(t, nullptr); return new_number(int64_t(d), d, true); }
        const long long v = std::strtoll(t, nullptr, 10);
        return new_number(v, double(v), false);
    }
    if (!k.empty() && k[0] == '\x01') return reinterpret_cast<void*>(std::strtoull(k.c_str() + 1, nullptr, 16));
    return make_nsstring(k);
}

bool objects_equal(const void* a, const void* b) {
    if (a == b) return true;
    if (!a || !b) return false;
    const CfKind ka = cf_kind_of(a), kb = cf_kind_of(b);
    if (ka == CfKind::kString && kb == CfKind::kString) return cf_string_utf8(a) == cf_string_utf8(b);
    const bool na = ka == CfKind::kNumber || ka == CfKind::kBoolean, nb = kb == CfKind::kNumber || kb == CfKind::kBoolean;
    if (na && nb) return cf_dictionary_key(a) == cf_dictionary_key(b);
    if (ka == CfKind::kData && kb == CfKind::kData) {
        return static_cast<const CFDataObj*>(a)->bytes == static_cast<const CFDataObj*>(b)->bytes;
    }
    return false;
}

std::string host_path(const void* ns_path) { return cf_string_utf8(ns_path); }

void set_error_out(void** error_out, int darwin_errno, const std::string& what);
void set_file_error_out(void** error_out, int err, bool writing, const std::string& what);

// -[NSFileManager createDirectoryAtPath:withIntermediateDirectories:...] through the game's own mkdir (path remapping,
// letter case).
bool make_dirs(const std::string& path, bool intermediates) {
    if (path.empty()) return false;
    darwin::DarwinStat st{};
    if (darwin_stat(path.c_str(), &st) == 0) return (st.st_mode & 0170000) == 0040000;
    if (intermediates) {
        const auto slash = path.find_last_of('/');
        if (slash != std::string::npos && slash > 0) make_dirs(path.substr(0, slash), true);
    }
    return darwin_mkdir(path.c_str(), 0755) == 0 || (darwin_stat(path.c_str(), &st) == 0);
}

bool remove_tree(const std::string& path) {
    darwin::DarwinStat st{};
    if (darwin_stat(path.c_str(), &st) != 0) return false;
    if ((st.st_mode & 0170000) != 0040000) return darwin_unlink(path.c_str()) == 0;
    if (void* d = darwin_opendir(path.c_str())) {
        while (darwin::DarwinDirent* e = darwin_readdir(d)) {
            const std::string n = e->d_name;
            if (n == "." || n == "..") continue;
            remove_tree(path + "/" + n);
        }
        darwin_closedir(d);
    }
    return darwin_rmdir(path.c_str()) == 0;
}

// NSError: domain / code / userInfo in a side table (the class has no ivars of ours).
struct ErrorInfo {
    void* domain = nullptr;
    int64_t code = 0;
    void* user_info = nullptr;
};
std::mutex g_err_mtx;
std::unordered_map<const void*, ErrorInfo> g_errors;

void* make_error(void* domain, int64_t code, void* user_info) {
    auto* e = objc::alloc_object(g_cls_nserror, sizeof(objc::ObjcObject));
    std::lock_guard lock(g_err_mtx);
    g_errors[e] = ErrorInfo{domain, code, user_info};
    return e;
}
void set_error_out(void** error_out, int darwin_errno, const std::string& what) {
    if (!error_out) return;
    static void* s_posix = make_nsstring("NSPOSIXErrorDomain");
    auto* info = new_dict();
    info->kv["NSLocalizedDescription"] = make_nsstring(what);
    *error_out = make_error(s_posix, darwin_errno, info);
}
// A file operation's error as Foundation's NSFileManager / NSURL give it: NSCocoaErrorDomain with the file codes (4 / 260
// no such file, 513 / 257 no permission, 516 exists, 640 disk full, 512 / 256 other; `writing`: the first of each
// pair), the POSIX error under NSUnderlyingError. `err` is an errno (2, 13, 17... are the same number on both
// systems). Until 0.4.8 these errors were NSPOSIXErrorDomain with the bare errno: a missing file was code 2, not 4, so
// a game that leaves out NSFileNoSuchFileError took a remove of a file that is not there for a real failure (found
// with Path of Exile's updater, whose error log then crashed on a string that is nil until later).
void set_file_error_out(void** error_out, int err, bool writing, const std::string& what) {
    if (!error_out) return;
    int64_t code = writing ? 512 : 256;
    switch (err) {
        case 2: case 20: code = writing ? 4 : 260; break;           // ENOENT, ENOTDIR
        case 1: case 13: case 30: code = writing ? 513 : 257; break;  // EPERM, EACCES, EROFS
        case 28: case 69: case 122: code = 640; break;               // ENOSPC, EDQUOT (Darwin 69, Linux 122)
        case 17: code = 516; break;                                  // EEXIST
        default: break;
    }
    static void* s_posix = make_nsstring("NSPOSIXErrorDomain");
    auto* info = new_dict();
    info->kv["NSLocalizedDescription"] = make_nsstring(what);
    info->kv["NSUnderlyingError"] = make_error(s_posix, err, nullptr);
    *error_out = make_error(&g_cocoa_err, code, info);
}

// The top-level string values of a binary property list (frameworks_app_extra.inl, next to BinaryPlist).
std::unordered_map<std::string, std::string> binary_plist_top_strings(const std::string& bytes);
// The top-level <key>/<string> pairs of an Info.plist, XML or binary; keys of dictionaries inside (document types,
// URL types...) are left out, so they cannot stand for the bundle's own.
std::unordered_map<std::string, std::string> plist_top_strings(const std::string& t) {
    if (t.rfind("bplist", 0) == 0) return binary_plist_top_strings(t);
    std::unordered_map<std::string, std::string> m;
    const auto unescape = [](std::string s) {
        static const std::pair<const char*, const char*> kEnt[] = {{"&lt;", "<"}, {"&gt;", ">"}, {"&quot;", "\""}, {"&apos;", "'"}, {"&amp;", "&"}};
        for (const auto& [from, to] : kEnt) {
            for (size_t p = s.find(from); p != std::string::npos; p = s.find(from, p + std::strlen(to))) s.replace(p, std::strlen(from), to);
        }
        return s;
    };
    int depth = 0;  // 1 = inside the root dictionary
    std::string key;
    bool have_key = false;
    for (size_t p = t.find('<'); p != std::string::npos; p = t.find('<', p)) {
        const size_t e = t.find('>', p);
        if (e == std::string::npos) break;
        const std::string tag = t.substr(p + 1, e - p - 1);
        p = e + 1;
        if (tag == "dict" || tag == "array") {
            ++depth;
            have_key = false;
        } else if (tag == "/dict" || tag == "/array") {
            --depth;
        } else if (depth == 1 && (tag == "key" || tag == "string")) {
            const size_t c = t.find(tag == "key" ? "</key>" : "</string>", p);
            if (c == std::string::npos) break;
            if (tag == "key") {
                key = unescape(t.substr(p, c - p));
                have_key = true;
            } else if (have_key) {
                m.emplace(key, unescape(t.substr(p, c - p)));
                have_key = false;
            }
            p = c;
        } else if (depth == 1 && !tag.empty() && tag[0] != '/') {
            if (tag == "string/" && have_key) m.emplace(key, std::string());
            have_key = false;  // that, or a value of another type
        }
    }
    return m;
}

// NSCondition: a mutex and a condition variable per object (side table; the class has no ivars of ours).
struct CondInfo {
    std::mutex m;
    std::condition_variable_any cv;
    // NSRecursiveLock only: the same thread may lock it again (until 2026-12-09 it shared `m` and a nested -lock hung
    // the thread for good).
    std::recursive_mutex rm;
};
std::mutex g_cond_mtx;
std::unordered_map<const void*, std::unique_ptr<CondInfo>> g_conds;
CondInfo& cond_of(const void* self) {
    std::lock_guard lock(g_cond_mtx);
    auto& p = g_conds[self];
    if (!p) p = std::make_unique<CondInfo>();
    return *p;
}

// --- Property-list values in a file (NSUserDefaults, NSUbiquitousKeyValueStore) ------------------------------------
// One value: kind (1 byte), payload length (4), payload. Kinds: 1 boolean, 2 integer, 3 double, 4 string (UTF-8),
// 5 data, 6 array (values in a row), 7 dictionary (key length, key, value ...), 8 date. A file: count, then
// key length, value per entry. Own format, both files are the runtime's (the folder of the game's HOME).
bool pref_encode(void* v, std::string& out, int depth = 0) {
    uint8_t kind = 0;
    std::string payload;
    auto put_u32 = [](std::string& to, size_t n) {
        const auto u = static_cast<uint32_t>(n);
        to.append(reinterpret_cast<const char*>(&u), 4);
    };
    if (!v || depth > 32) return false;
    switch (cf_kind_of(v)) {
        case CfKind::kBoolean:
            kind = 1;
            payload.push_back(v == g_cf_boolean_true_ptr ? 1 : 0);
            break;
        case CfKind::kNumber: {
            CfNumberValue nv{};
            if (!cf_number_value(v, &nv)) return false;
            kind = nv.is_float ? 3 : 2;
            const int64_t iv = static_cast<int64_t>(nv.i);
            const double dv = nv.f;
            payload.assign(nv.is_float ? reinterpret_cast<const char*>(&dv) : reinterpret_cast<const char*>(&iv), 8);
            break;
        }
        case CfKind::kString:
            kind = 4;
            payload = cf_string_utf8(v);
            break;
        case CfKind::kData: {
            const auto* d = static_cast<const CFDataObj*>(v);
            kind = 5;
            payload.assign(reinterpret_cast<const char*>(d->bytes.data()), d->bytes.size());
            break;
        }
        case CfKind::kArray:
            kind = 6;
            for (void* item : static_cast<CFArrayObj*>(v)->items) {
                if (!pref_encode(item, payload, depth + 1)) return false;
            }
            break;
        case CfKind::kDictionary:
            kind = 7;
            for (auto& [k, item] : static_cast<CFDictObj*>(v)->kv) {
                put_u32(payload, k.size());
                payload += k;
                if (!pref_encode(item, payload, depth + 1)) return false;
            }
            break;
        default: {
            static objc::ObjcClass* const s_date = objc::lookup_class("NSDate");
            if (!s_date || static_cast<objc::ObjcObject*>(v)->isa != s_date) return false;
            kind = 8;
            payload.assign(reinterpret_cast<const char*>(&static_cast<NSDateObj*>(v)->abs_time), 8);
        }
    }
    out.push_back(static_cast<char>(kind));
    put_u32(out, payload.size());
    out += payload;
    return true;
}
// The value at `pos` as a new object (+1), or null when the bytes are damaged; pos moves past it.
void* pref_decode(const std::string& in, size_t& pos, size_t end, int depth = 0) {
    auto get_u32 = [&](size_t& p, size_t limit, uint32_t& u) {
        if (limit - p < 4) return false;
        std::memcpy(&u, in.data() + p, 4);
        p += 4;
        return u <= limit - p;
    };
    if (pos >= end || depth > 32) return nullptr;
    const auto kind = static_cast<uint8_t>(in[pos++]);
    uint32_t len = 0;
    if (!get_u32(pos, end, len)) return nullptr;
    size_t p = pos;
    const size_t stop = pos + len;
    pos = stop;
    int64_t iv = 0;
    double dv = 0;
    if (kind == 2 || kind == 3 || kind == 8) {
        if (len != 8) return nullptr;
        std::memcpy(&iv, in.data() + p, 8);
        std::memcpy(&dv, in.data() + p, 8);
    }
    switch (kind) {
        case 1: return len == 1 ? (in[p] ? g_cf_boolean_true_ptr : g_cf_boolean_false_ptr) : nullptr;
        case 2: return new_number(iv, static_cast<double>(iv), false);
        case 3: return new_number(static_cast<int64_t>(dv), dv, true);
        case 4: return make_nsstring(in.substr(p, len));
        case 5: {
            if (!g_cls_nsdata) return nullptr;
            auto* d = static_cast<CFDataObj*>(objc::alloc_object(g_cls_nsdata, sizeof(CFDataObj)));
            new (&d->bytes) std::vector<uint8_t>(in.begin() + static_cast<ptrdiff_t>(p), in.begin() + static_cast<ptrdiff_t>(stop));
            objc::set_object_dtor(d, &cf_data_obj_dtor);
            return d;
        }
        case 6: {
            auto* a = static_cast<CFArrayObj*>(make_owning_array(cf_array_create(nullptr, nullptr, 0, nullptr)));
            while (p < stop) {
                void* item = pref_decode(in, p, stop, depth + 1);
                if (!item) { objc::release_object(a); return nullptr; }
                a->items.push_back(item);  // its +1 is the array's
            }
            return a;
        }
        case 7: {
            auto* d = static_cast<CFDictObj*>(make_owning_dict(cf_dict_create(nullptr, nullptr, nullptr, 0, nullptr, nullptr)));
            while (p < stop) {
                uint32_t klen = 0;
                if (!get_u32(p, stop, klen)) { objc::release_object(d); return nullptr; }
                std::string k = in.substr(p, klen);
                p += klen;
                void* item = pref_decode(in, p, stop, depth + 1);
                if (!item || !d->kv.emplace(std::move(k), item).second) {
                    if (item) objc::release_object(static_cast<objc::ObjcObject*>(item));
                    objc::release_object(d);
                    return nullptr;
                }
            }
            return d;
        }
        case 8: {
            objc::ObjcClass* c = objc::lookup_class("NSDate");
            if (!c) return nullptr;
            auto* d = static_cast<NSDateObj*>(objc::alloc_object(c, sizeof(NSDateObj)));
            d->abs_time = dv;
            return d;
        }
        default: return nullptr;
    }
}
// A whole file replaced at once: written beside it, flushed, renamed. False (logged): the old one is as it was.
bool write_file_whole(const std::string& path, const std::string& bytes) {
    const std::string tmp = path + ".tmp";
    std::FILE* f = std::fopen(tmp.c_str(), "wb");
    bool ok = f && std::fwrite(bytes.data(), 1, bytes.size(), f) == bytes.size() && std::fflush(f) == 0 && ::fsync(::fileno(f)) == 0;
    int e = ok ? 0 : errno;
    if (f && std::fclose(f) != 0 && ok) { ok = false; e = errno; }
    if (ok && std::rename(tmp.c_str(), path.c_str()) != 0) { ok = false; e = errno; }
    if (!ok) {
        MLR_LOGW(kTag, "%s could not be written: %s", path.c_str(), std::strerror(e));
        ::unlink(tmp.c_str());
    }
    return ok;
}
using PrefMap = std::unordered_map<std::string, void*>;
std::string pref_file(const char* name) {
    const char* h = std::getenv("HOME");
    const std::string dir = std::string(h ? h : "/data/local/tmp") + "/Library/Preferences";
    make_dirs(dir, true);
    return dir + "/" + name;
}
void pref_load(const std::string& path, PrefMap& to) {
    std::FILE* f = std::fopen(path.c_str(), "rb");
    if (!f) return;
    std::string in;
    char buf[16384];
    for (size_t n; (n = std::fread(buf, 1, sizeof(buf), f)) > 0;) in.append(buf, n);
    std::fclose(f);
    uint32_t count = 0;
    if (in.size() < 4) return;
    std::memcpy(&count, in.data(), 4);
    size_t pos = 4;
    uint32_t i = 0;
    for (; i < count && in.size() - pos >= 5; ++i) {
        uint32_t klen = 0;
        std::memcpy(&klen, in.data() + pos, 4);
        pos += 4;
        if (klen >= in.size() - pos) break;
        std::string k = in.substr(pos, klen);
        pos += klen;
        void* v = pref_decode(in, pos, in.size());
        if (!v) break;
        if (!to.emplace(std::move(k), v).second) objc::release_object(static_cast<objc::ObjcObject*>(v));
    }
    if (i != count) MLR_LOGW(kTag, "%s is damaged after entry %u of %u: the rest is lost", path.c_str(), i, count);
}
std::string pref_bytes(const PrefMap& from, const char* what) {
    std::string body;
    uint32_t count = 0;
    for (const auto& [k, v] : from) {
        std::string one;
        if (!pref_encode(v, one)) {
            MLR_LOGW(kTag, "%s: '%s' is not a property-list value and is not kept after this run", what, k.c_str());
            continue;
        }
        const auto klen = static_cast<uint32_t>(k.size());
        body.append(reinterpret_cast<const char*>(&klen), 4);
        body += k;
        body += one;
        ++count;
    }
    return std::string(reinterpret_cast<const char*>(&count), 4) + body;
}
// What a store keeps for a value: an array or dictionary is copied deep (the stores keep what was set, not what the
// container becomes, and the runtime's containers do not all hold their items); anything else is retained. +1.
void* pref_keep(void* v) {
    const CfKind k = cf_kind_of(v);
    if (k == CfKind::kArray || k == CfKind::kDictionary || k == CfKind::kString) {
        std::string bytes;
        size_t pos = 0;
        if (pref_encode(v, bytes)) {
            if (void* copy = pref_decode(bytes, pos, bytes.size())) return copy;
        }
    }
    objc::retain_object(static_cast<objc::ObjcObject*>(v));
    return v;
}

// NSUserDefaults: kept between runs in <HOME>/Library/Preferences/.machlator_defaults.dat since 0.3.8 (until then every
// value was gone with the process: Unity's PlayerPrefs, the settings of games that use nothing else). As on a Mac, the
// values of -registerDefaults: are a layer below and are not stored. A change is written a second later by one
// background thread, and at -synchronize.
std::mutex g_defaults_mtx;
PrefMap g_defaults;             // under g_defaults_mtx: what was set, +1 each
PrefMap g_registered_defaults;  // under g_defaults_mtx: registerDefaults:, +1 each
bool g_defaults_loaded = false, g_defaults_dirty = false, g_defaults_saver = false;
std::condition_variable g_defaults_cv;
std::mutex g_defaults_file_mtx;  // one writer of the file at a time; taken before g_defaults_mtx

// Unity keeps the window's size and mode in its PlayerPrefs. Here they come from the launcher at every start, and a
// size kept from the last run would win over the one the player chose now.
bool default_not_kept(const std::string& key) { return key.rfind("Screenmanager ", 0) == 0; }

void defaults_load_locked() {
    if (g_defaults_loaded) return;
    g_defaults_loaded = true;
    pref_load(pref_file(".machlator_defaults.dat"), g_defaults);
    MLR_LOGI(kTag, "NSUserDefaults: %zu values kept from earlier runs", g_defaults.size());
}
bool defaults_save() {
    std::lock_guard file_lock(g_defaults_file_mtx);
    std::string bytes;
    {
        std::lock_guard lock(g_defaults_mtx);
        if (!g_defaults_dirty) return true;
        PrefMap kept;
        for (const auto& [k, v] : g_defaults) {
            if (!default_not_kept(k)) kept.emplace(k, v);
        }
        bytes = pref_bytes(kept, "NSUserDefaults");
        g_defaults_dirty = false;
    }
    if (write_file_whole(pref_file(".machlator_defaults.dat"), bytes)) return true;
    std::lock_guard lock(g_defaults_mtx);
    g_defaults_dirty = true;  // the next change or -synchronize tries again
    return false;
}
void defaults_changed_locked() {
    g_defaults_dirty = true;
    if (!g_defaults_saver) {
        g_defaults_saver = true;
        std::thread([] {
            pthread_setname_np(pthread_self(), "mlr-defaults");
            for (;;) {
                {
                    std::unique_lock lock(g_defaults_mtx);
                    g_defaults_cv.wait(lock, [] { return g_defaults_dirty; });
                }
                std::this_thread::sleep_for(std::chrono::seconds(1));  // a game sets its settings one by one
                if (!defaults_save()) std::this_thread::sleep_for(std::chrono::seconds(30));
            }
        }).detach();
    }
    g_defaults_cv.notify_one();
}
void* defaults_get(const std::string& key) {
    void* v = nullptr;
    {
        std::lock_guard lock(g_defaults_mtx);
        defaults_load_locked();
        auto it = g_defaults.find(key);
        if (it != g_defaults.end()) {
            v = it->second;
        } else if (it = g_registered_defaults.find(key); it != g_registered_defaults.end()) {
            v = it->second;
        }
        if (!v) return nullptr;
        objc::retain_object(static_cast<objc::ObjcObject*>(v));  // another thread may replace it at any moment
    }
    return objc::autorelease_object(static_cast<objc::ObjcObject*>(v));
}
// v: +1, taken over; null removes the key.
void defaults_put(const std::string& key, void* v) {
    void* old = nullptr;
    {
        std::lock_guard lock(g_defaults_mtx);
        defaults_load_locked();
        auto it = g_defaults.find(key);
        if (it != g_defaults.end()) {
            old = it->second;
            if (v) it->second = v; else g_defaults.erase(it);
        } else if (v) {
            g_defaults.emplace(key, v);
        } else {
            return;
        }
        defaults_changed_locked();
    }
    if (old) objc::release_object(static_cast<objc::ObjcObject*>(old));
}

}  // namespace

namespace {
// A host string of class `cls`: NSMutableString when the receiver is it (+[NSMutableString stringWithFormat:] ...),
// otherwise a plain NSString.
CFStringObj* make_string_of_class(const void* cls, const std::string& s) {
    if (!cls || cls != g_cls_nsmutablestring) return make_nsstring(s);
    auto* o = static_cast<CFStringObj*>(objc::alloc_object(g_cls_nsmutablestring, sizeof(CFStringObj)));
    new (&o->utf8) std::string(s);
    objc::set_object_dtor(o, &cf_string_obj_dtor);
    return o;
}
bool is_mutable_string(void* self) { return self && static_cast<objc::ObjcObject*>(self)->isa == g_cls_nsmutablestring; }
}  // namespace

extern "C" void* ue4_fw_str_with_format_impl(void* cls, objc::SEL, void* fmt, const uint64_t* va) {
    return objc::autorelease_owed(make_string_of_class(cls, ns_format(cf_string_utf8(fmt).c_str(), va)));
}
// -[NSMutableString appendFormat:] (Project Zomboid's JavaAppLauncher builds the JVM's class path with it).
extern "C" void ue4_fw_mstr_append_format(void*, objc::SEL, void*, ...);
extern "C" void ue4_fw_mstr_append_format_impl(void* self, objc::SEL, void* fmt, const uint64_t* va) {
    if (!is_mutable_string(self)) return;
    static_cast<CFStringObj*>(self)->utf8 += ns_format(cf_string_utf8(fmt).c_str(), va);
}
__asm__(".text\n"
        ".globl ue4_fw_mstr_append_format\n"
        ".type ue4_fw_mstr_append_format, %function\n"
        ".p2align 2\nue4_fw_mstr_append_format:\n"
        "    mov x3, sp\n"
        "    b ue4_fw_mstr_append_format_impl\n"
        ".size ue4_fw_mstr_append_format, .-ue4_fw_mstr_append_format\n");
extern "C" void* ue4_fw_str_init_with_format_impl(void* self, objc::SEL, void* fmt, const uint64_t* va) {
    return str_init(self, ns_format(cf_string_utf8(fmt).c_str(), va));
}
extern "C" void* ue4_fw_str_append_format_impl(void* self, objc::SEL, void* fmt, const uint64_t* va) {
    return make_nsstring(cf_string_utf8(self) + ns_format(cf_string_utf8(fmt).c_str(), va));
}
namespace {
// The pairs of ...WithObjectsAndKeys: (object, key, object, key, ..., nil): `first` is the first object, `va` the
// anonymous arguments from its key on.
void dict_fill_objects_and_keys(CFDictObj* d, void* first, const uint64_t* va) {
    void* obj = first;
    for (size_t i = 0; obj && i < 4096; i += 2) {
        void* key = reinterpret_cast<void*>(va[i]);
        if (!key) break;
        d->kv[cf_dictionary_key(key)] = obj;
        obj = reinterpret_cast<void*>(va[i + 1]);
    }
}
}  // namespace

extern "C" void* ue4_fw_dict_with_objects_and_keys_impl(void* cls, objc::SEL, void* first, const uint64_t* va) {
    auto* d = new_dict(static_cast<objc::ObjcClass*>(cls));
    dict_fill_objects_and_keys(d, first, va);
    return own_if_mutable(d);
}
// -[NSDictionary / NSMutableDictionary initWithObjectsAndKeys:] on a fresh object from +alloc. Unity 6's movie reader
// builds the output settings of a sound track with it: [[NSMutableDictionary alloc] initWithObjectsAndKeys:
// @('lpcm'), AVFormatIDKey, @32, AVLinearPCMBitDepthKey, @NO, AVLinearPCMIsBigEndianKey, @YES, AVLinearPCMIsFloatKey,
// @NO, AVLinearPCMIsNonInterleaved, @(channels), AVNumberOfChannelsKey, @(rate), AVSampleRateKey, nil] (UnityPlayer
// 6000.3.19f1 0x130e55c). Up to and including 0.3.56 the selector was missing, the settings arrived as nil (Valheim's
// log 20261213_121609, line 10811) and AVAssetReaderTrackOutput could not tell what had been asked for.
extern "C" void* ue4_fw_dict_init_with_objects_and_keys_impl(void* self, objc::SEL, void* first, const uint64_t* va) {
    auto* d = static_cast<CFDictObj*>(self);
    if (!d) return nullptr;
    nsdict_init(d, nullptr);
    dict_fill_objects_and_keys(d, first, va);
    return own_if_mutable(d);
}
extern "C" void* ue4_fw_arr_with_objects_impl(void* cls, objc::SEL, void* first, const uint64_t* va) {
    auto* a = new_array(static_cast<objc::ObjcClass*>(cls));
    if (!first) return own_if_mutable(a);
    a->items.push_back(first);
    for (size_t i = 0; i < 4096 && va[i]; ++i) a->items.push_back(reinterpret_cast<void*>(va[i]));
    return own_if_mutable(a);
}
struct PredicateObj : objc::ObjcObject {
    std::string text;
};
extern "C" void* ue4_fw_predicate_with_format_impl(void* cls, objc::SEL, void* fmt, const uint64_t* va) {
    auto* c = static_cast<objc::ObjcClass*>(cls);
    auto* p = static_cast<PredicateObj*>(objc::alloc_object(c, sizeof(PredicateObj)));
    new (&p->text) std::string(ns_format(cf_string_utf8(fmt).c_str(), va));
    objc::set_object_dtor(p, +[](objc::ObjcObject* o) { static_cast<PredicateObj*>(o)->text.~basic_string(); });
    return objc::autorelease_object(p);
}
extern "C" void ue4_fw_nslog_impl(void* fmt, const uint64_t* va) {
    std::string s = ns_format(cf_string_utf8(fmt).c_str(), va);
    while (!s.empty() && (s.back() == '\n' || s.back() == '\r')) s.pop_back();
    MLR_LOGI(kTag, "[NSLog] %s", s.c_str());
    if (auto* fn = g_nslog_observer.load(std::memory_order_acquire)) fn(s);
}
extern "C" void ue4_fw_exc_raise_format_impl(void*, objc::SEL, void* name, void* fmt, const uint64_t* va) {
    MLR_LOGE(kTag, "+[NSException raise:%s format:] \"%s\" (called from %p): the game raised an Objective-C exception",
             cf_string_utf8(name).c_str(), ns_format(cf_string_utf8(fmt).c_str(), va).c_str(),
             __builtin_return_address(0));
    flush_log();
    std::abort();
}

namespace {

#include "frameworks_appkit_extra.inl"

// --- Text input: NSTextInputContext, -interpretKeyEvents: (0.1.78) ----------------------------------------------------
// AppKit's text system as far as a game's NSTextInputClient view uses it. UE (FCocoaTextView): while a text field has
// focus, its local event monitor sends key-downs to -imkKeyDown:, which asks [[self inputContext] handleEvent:]; the
// context turns the key into -insertText:replacementRange: (printable text) or -doCommandBySelector: (deleteBackward:,
// insertNewline:, moveLeft: ...), as the key bindings of a Mac do. Until 0.1.78 -inputContext was nil everywhere.
// No input method: no marked text, every key is committed at once.
struct TextInputContextObj : objc::ObjcObject {
    void* client;
};
objc::ObjcClass* g_cls_text_input_ctx = nullptr;
std::mutex g_text_ctx_mtx;
std::unordered_map<void*, TextInputContextObj*> g_text_ctx_by_view;  // never freed (one per text view)

struct NSRangeArg {
    uint64_t location, length;
};

// The command selector of a non-text key, nullptr when the key is text (or nothing).
const char* key_command(uint32_t ch) {
    switch (ch) {
        case 0x7F: case 0x08: return "deleteBackward:";
        case 0xF728: return "deleteForward:";
        case '\r': case '\n': case 0x03: return "insertNewline:";
        case '\t': return "insertTab:";
        case 0x19: return "insertBacktab:";
        case 0x1B: return "cancelOperation:";
        case 0xF702: return "moveLeft:";
        case 0xF703: return "moveRight:";
        case 0xF700: return "moveUp:";
        case 0xF701: return "moveDown:";
        case 0xF729: return "moveToBeginningOfLine:";  // Home
        case 0xF72B: return "moveToEndOfLine:";        // End
        default: return nullptr;
    }
}

// What the Mac key bindings do with one key-down for `client`. true: the key was text or a command (sent).
bool interpret_key_event(void* client, void* ev) {
    if (!client || !ev || !g_cls_nsevent || static_cast<objc::ObjcObject*>(ev)->isa != g_cls_nsevent) return false;
    auto* e = static_cast<NSEventObj*>(ev);
    if (e->type != kEvKeyDown) return false;
    if (e->flags & ((1ull << 20) | (1ull << 18))) return false;  // Command / Control: shortcuts, not text
    const std::string text = cf_string_utf8(e->chars);
    const std::u16string u = utf8_to_utf16(text);
    if (u.empty()) return false;
    const uint32_t first = u[0];
    static std::atomic<uint32_t> s_logs{0};
    const bool log = s_logs.fetch_add(1, std::memory_order_relaxed) < 24;
    const objc::ObjcClass* cls = objc::object_class(client);
    if (const char* cmd = key_command(first)) {
        if (log) MLR_LOGI(kTag, "Text input: key %u -> -[%s doCommandBySelector:%s]", e->key_code,
                          cls && cls->name ? cls->name : "?", cmd);
        if (input_path_first(std::string("doCommand ") + objc_class_name(client))) {
            MLR_LOGI(kInputTag, "Input path: editing key -> -[%s doCommandBySelector:] (NSTextInputContext; %s)",
                     objc_class_name(client), cmd);
        }
        if (object_responds(client, "doCommandBySelector:")) {
            reinterpret_cast<void (*)(void*, objc::SEL, objc::SEL)>(&objc::mlr_objc_msgSend)(
                client, objc::register_selector("doCommandBySelector:"), objc::register_selector(cmd));
        } else if (object_responds(client, cmd)) {
            reinterpret_cast<void (*)(void*, objc::SEL, void*)>(&objc::mlr_objc_msgSend)(
                client, objc::register_selector(cmd), nullptr);
        }
        return true;
    }
    if (first < 0x20 || (first >= 0xF700 && first <= 0xF8FF)) return false;  // other control / function keys
    if (log) MLR_LOGI(kTag, "Text input: key %u -> -[%s insertText:'%s' replacementRange:]", e->key_code,
                      cls && cls->name ? cls->name : "?", text.c_str());
    bool is_view = false;
    for (const objc::ObjcClass *c = cls, *view = objc::lookup_class("NSView"); c && view; c = c->superclass) is_view |= c == view;
    const char* how = responder::text_method(is_view, object_responds(client, "insertText:replacementRange:"),
                                             object_responds(client, "insertText:"));
    const bool with_range = how && std::strcmp(how, "insertText:") != 0;
    if (!how) {
        // The view asked for text (it has an input context) but cannot take any: say so instead of eating the key.
        if (input_path_first(std::string("no insertText ") + objc_class_name(client))) {
            MLR_LOGW(kInputTag, "Text '%s' has nowhere to go: %s %p implements neither insertText:replacementRange: "
                     "nor insertText: (key left to the engine's own key handling)", text.c_str(),
                     objc_class_name(client), client);
        }
        return false;
    }
    if (input_path_first(std::string("insertText ") + objc_class_name(client))) {
        MLR_LOGI(kInputTag, "Input path: text -> -[%s %s] (NSTextInputContext, key %u%s)", objc_class_name(client),
                 how, e->key_code, e->key_code == kTextKeyCode ? ", Android keyboard" : "");
    }
    void* str = make_nsstring(text);
    if (with_range) {
        reinterpret_cast<void (*)(void*, objc::SEL, void*, NSRangeArg)>(&objc::mlr_objc_msgSend)(
            client, objc::register_selector("insertText:replacementRange:"), str,
            NSRangeArg{static_cast<uint64_t>(INT64_MAX), 0});  // {NSNotFound, 0}: at the selection
    } else {
        reinterpret_cast<void (*)(void*, objc::SEL, void*)>(&objc::mlr_objc_msgSend)(
            client, objc::register_selector("insertText:"), str);
    }
    return true;
}

// -interpretKeyEvents: of any responder (Path of Exile's view controller gets its text this way): the key bindings over an
// array of key-downs, as handleEvent: does for one.
void interpret_key_events(void* self, objc::SEL, void* events) {
    if (!events) return;
    if (input_path_first(std::string("interpretKeyEvents ") + objc_class_name(self))) {
        MLR_LOGI(kInputTag, "Input path: -[%s interpretKeyEvents:]", objc_class_name(self));
    }
    const uint64_t n = reinterpret_cast<uint64_t (*)(void*, objc::SEL)>(&objc::mlr_objc_msgSend)(
        events, objc::register_selector("count"));
    for (uint64_t i = 0; i < n; ++i) {
        void* ev = reinterpret_cast<void* (*)(void*, objc::SEL, uint64_t)>(&objc::mlr_objc_msgSend)(
            events, objc::register_selector("objectAtIndex:"), i);
        interpret_key_event(self, ev);
    }
}

TextInputContextObj* text_context_for(void* view) {
    if (!view || !g_cls_text_input_ctx || !object_responds(view, "insertText:replacementRange:")) return nullptr;
    std::lock_guard lock(g_text_ctx_mtx);
    TextInputContextObj*& ctx = g_text_ctx_by_view[view];
    if (!ctx) {
        ctx = static_cast<TextInputContextObj*>(objc::alloc_object(g_cls_text_input_ctx, sizeof(TextInputContextObj)));
        ctx->client = view;
        const objc::ObjcClass* cls = objc::object_class(view);
        MLR_LOGI(kTag, "Text input: NSTextInputContext %p for %s %p", static_cast<void*>(ctx),
                 cls && cls->name ? cls->name : "?", view);
    }
    return ctx;
}

void register_text_input(loader::SymbolResolver& resolver) {
    using objc::IMP;
    using objc::ObjcClass;
    using objc::SEL;
#define M(cls, sel, ...) objc::register_method(cls, sel, reinterpret_cast<IMP>(__VA_ARGS__))
#define CM(cls, sel, ...) objc::register_class_method(cls, sel, reinterpret_cast<IMP>(__VA_ARGS__))
    ObjcClass* nsobj = objc::lookup_class("NSObject");
    ObjcClass* c = objc::lookup_class("NSTextInputContext");
    if (!c) c = objc::register_class("NSTextInputContext", nsobj, sizeof(TextInputContextObj));
    resolver.register_host_symbol("_OBJC_CLASS_$_NSTextInputContext", c);
    resolver.register_host_symbol("_OBJC_METACLASS_$_NSTextInputContext", c->isa);
    g_cls_text_input_ctx = c;
    M(c, "initWithClient:", +[](TextInputContextObj* self, SEL, void* client) -> void* {
        if (self) self->client = client;
        return self;
    });
    M(c, "client", +[](TextInputContextObj* self, SEL) -> void* { return self ? self->client : nullptr; });
    M(c, "handleEvent:", +[](TextInputContextObj* self, SEL, void* ev) -> bool {
        if (self && input_path_first(std::string("handleEvent ") + objc_class_name(self->client))) {
            MLR_LOGI(kInputTag, "Input path: -[NSTextInputContext handleEvent:] for %s %p (the game's text input "
                     "client asks for the key's text)", objc_class_name(self->client), self->client);
        }
        return self && interpret_key_event(self->client, ev);
    });
    M(c, "activate", +[](TextInputContextObj* self, SEL) {
        static std::atomic<uint32_t> s_logs{0};
        if (s_logs.fetch_add(1, std::memory_order_relaxed) < 8) MLR_LOGI(kTag, "Text input: context %p activated", self);
    });
    M(c, "deactivate", +[](TextInputContextObj* self, SEL) {
        static std::atomic<uint32_t> s_logs{0};
        if (s_logs.fetch_add(1, std::memory_order_relaxed) < 8) MLR_LOGI(kTag, "Text input: context %p deactivated", self);
    });
    M(c, "discardMarkedText", +[](TextInputContextObj*, SEL) {});
    M(c, "invalidateCharacterCoordinates", +[](TextInputContextObj*, SEL) {});
    M(c, "acceptsGlyphInfo", +[](TextInputContextObj*, SEL) -> bool { return false; });
    M(c, "setAllowedInputSourceLocales:", +[](TextInputContextObj*, SEL, void*) {});
    M(c, "allowedInputSourceLocales", +[](TextInputContextObj*, SEL) -> void* { return nullptr; });
    M(c, "selectedKeyboardInputSource", +[](TextInputContextObj*, SEL) -> void* {
        static void* s = make_nsstring("com.apple.keylayout.US");
        return s;
    });
    M(c, "keyboardInputSources", +[](TextInputContextObj*, SEL) -> void* { return nullptr; });
    CM(c, "currentInputContext", +[](ObjcClass*, SEL) -> void* {
        // The first responder; UE never sets one (no -makeFirstResponder:), its content view is the text view.
        void* r = g_first_responder.load(std::memory_order_acquire);
        return text_context_for(r ? r : g_event_view.load(std::memory_order_acquire));
    });
    CM(c, "localizedNameForInputSource:", +[](ObjcClass*, SEL, void*) -> void* { return make_nsstring("U.S."); });

    if (ObjcClass* view = objc::lookup_class("NSView")) {
        // A view that is a text input client has a context (AppKit: NSView's -inputContext is non-nil only for
        // NSTextInputClient views); any other view keeps nil.
        M(view, "inputContext", +[](void* self, SEL) -> void* { return text_context_for(self); });
    }
    // NSViewController, made later, gets it where it is made.
    for (const char* name : {"NSResponder", "NSView", "NSWindow"}) {
        if (ObjcClass* resp = objc::lookup_class(name)) M(resp, "interpretKeyEvents:", &interpret_key_events);
    }
#undef M
#undef CM
}

void register_foundation_extras_impl(loader::SymbolResolver& resolver) {
    using objc::IMP;
    using objc::ObjcClass;
    using objc::ObjcObject;
    using objc::SEL;
    ObjcClass* nsobj = objc::lookup_class("NSObject");
    auto cls_or_new = [&](const char* name, ObjcClass* super, size_t size = 0) {
        ObjcClass* c = objc::lookup_class(name);
        if (!c) c = size ? objc::register_class(name, super, size) : objc::register_class(name, super);
        resolver.register_host_symbol(std::string("_OBJC_CLASS_$_") + name, c);
        resolver.register_host_symbol(std::string("_OBJC_METACLASS_$_") + name, c->isa);
        return c;
    };
#define M(cls, sel, ...) objc::register_method(cls, sel, reinterpret_cast<IMP>(__VA_ARGS__))
#define CM(cls, sel, ...) objc::register_class_method(cls, sel, reinterpret_cast<IMP>(__VA_ARGS__))

    // --- NSObject ------------------------------------------------------------------------------------------------
    M(nsobj, "isEqual:", +[](ObjcObject* self, SEL, void* other) -> bool { return self == other; });
    M(nsobj, "hash", +[](ObjcObject* self, SEL) -> uint64_t { return reinterpret_cast<uintptr_t>(self) >> 4; });
    M(nsobj, "description", +[](ObjcObject* self, SEL) -> void* {
        char b[160];
        std::snprintf(b, sizeof(b), "<%s: %p>", self && self->isa && self->isa->name ? self->isa->name : "?", self);
        return make_nsstring(b);
    });
    M(nsobj, "debugDescription", +[](ObjcObject* self, SEL) -> void* { return make_nsstring(ns_describe(self)); });
    // -copy is -copyWithZone:nil (NSObject). A class without it is immutable here: the same object, retained.
    M(nsobj, "copy", +[](ObjcObject* self, SEL) -> void* {
        if (fw_responds(self, "copyWithZone:")) return fw_msg(self, "copyWithZone:", static_cast<void*>(nullptr));
        objc::retain_object(self);
        return self;
    });
    M(nsobj, "mutableCopy", +[](ObjcObject* self, SEL) -> void* {
        if (fw_responds(self, "mutableCopyWithZone:")) return fw_msg(self, "mutableCopyWithZone:", static_cast<void*>(nullptr));
        if (fw_responds(self, "copyWithZone:")) return fw_msg(self, "copyWithZone:", static_cast<void*>(nullptr));
        objc::retain_object(self);
        return self;
    });
    M(nsobj, "self", +[](ObjcObject* self, SEL) -> void* { return self; });
    M(nsobj, "retainCount", +[](ObjcObject*, SEL) -> uint64_t { return 1; });
    M(nsobj, "dealloc", +[](ObjcObject*, SEL) {});  // [super dealloc] of the game's classes; memory is freed by release
    M(nsobj, "zone", +[](ObjcObject*, SEL) -> void* { return nullptr; });
    M(nsobj, "isMemberOfClass:", +[](ObjcObject* self, SEL, ObjcClass* c) -> bool { return self && self->isa == c; });
    M(nsobj, "conformsToProtocol:", +[](ObjcObject*, SEL, void*) -> bool { return false; });
    M(nsobj, "performSelector:", +[](ObjcObject* self, SEL, SEL s) -> void* {
        using Fn = void* (*)(void*, SEL);
        return reinterpret_cast<Fn>(&objc::mlr_objc_msgSend)(self, s);
    });
    M(nsobj, "performSelector:withObject:", +[](ObjcObject* self, SEL, SEL s, void* o) -> void* {
        using Fn = void* (*)(void*, SEL, void*);
        return reinterpret_cast<Fn>(&objc::mlr_objc_msgSend)(self, s, o);
    });
    // +allocWithZone: is +alloc for the runtime's own classes (some have their own, NSAutoreleasePool). A game class
    // that overrides +alloc / +allocWithZone: and calls super ends here: plain memory then, else the two would call
    // each other (objc4's NSObject +allocWithZone: allocates too).
    CM(nsobj, "allocWithZone:", +[](ObjcClass* c, SEL, void*) -> void* {
        // The receiver may be the game's raw class: its (host) metaclass says whether the class is the game's.
        const ObjcClass* meta = objc::object_class(c);
        if (meta && meta->from_game) return objc::alloc_object(c, 0);  // alloc_object maps the raw class, sizes it
        return fw_msg(c, "alloc");
    });
    CM(nsobj, "initialize", +[](ObjcClass*, SEL) {});
    CM(nsobj, "conformsToProtocol:", +[](ObjcClass*, SEL, void*) -> bool { return false; });

    // --- NSString ------------------------------------------------------------------------------------------------
    ObjcClass* s = g_cls_nsstring;
    M(s, "isEqual:", +[](void* self, SEL, void* other) -> bool { return objects_equal(self, other); });
    M(s, "hash", +[](void* self, SEL) -> uint64_t { return std::hash<std::string>{}(cf_string_utf8(self)); });
    M(s, "description", +[](void* self, SEL) -> void* { return self; });
    M(s, "copy", +[](void* self, SEL) -> void* { return make_nsstring(cf_string_utf8(self)); });
    M(s, "mutableCopy", +[](void* self, SEL) -> void* {
        return make_string_of_class(g_cls_nsmutablestring, cf_string_utf8(self));
    });
    M(s, "precomposedStringWithCanonicalMapping", +[](void* self, SEL) -> void* { return self; });
    CM(s, "string", +[](ObjcClass*, SEL) -> void* { return objc::autorelease_owed(make_nsstring("")); });
    CM(s, "stringWithString:", +[](ObjcClass*, SEL, void* o) -> void* {
        return objc::autorelease_owed(make_nsstring(cf_string_utf8(o)));
    });
    CM(s, "stringWithFormat:", &ue4_fw_str_with_format);
    // --- NSMutableString (Project Zomboid's JavaAppLauncher, 0.2.42: the class was unresolved and
    // +stringWithFormat: answered nil). Same storage as NSString (UTF-8 in CFStringObj); ranges and indexes are UTF-16
    // units as in Foundation. -UTF8String hands out an autoreleased copy, so a later append cannot move it.
    if (!g_cls_nsmutablestring) {
        g_cls_nsmutablestring = cls_or_new("NSMutableString", s, sizeof(CFStringObj));
        objc::set_owed_on_autorelease(g_cls_nsmutablestring, true);
        ObjcClass* ms = g_cls_nsmutablestring;
        CM(ms, "string", +[](ObjcClass* c, SEL) -> void* { return objc::autorelease_owed(make_string_of_class(c, "")); });
        CM(ms, "stringWithCapacity:", +[](ObjcClass* c, SEL, uint64_t) -> void* {
            return objc::autorelease_owed(make_string_of_class(c, ""));
        });
        CM(ms, "stringWithString:", +[](ObjcClass* c, SEL, void* o) -> void* {
            return objc::autorelease_owed(make_string_of_class(c, cf_string_utf8(o)));
        });
        CM(ms, "stringWithUTF8String:", +[](ObjcClass* c, SEL, const char* u) -> void* {
            return u ? objc::autorelease_owed(make_string_of_class(c, u)) : nullptr;
        });
        M(ms, "initWithCapacity:", +[](void* self, SEL, uint64_t) -> void* { return str_init(self, ""); });
        M(ms, "appendString:", +[](void* self, SEL, void* o) {
            if (is_mutable_string(self)) static_cast<CFStringObj*>(self)->utf8 += cf_string_utf8(o);
        });
        M(ms, "appendFormat:", &ue4_fw_mstr_append_format);
        M(ms, "setString:", +[](void* self, SEL, void* o) {
            if (is_mutable_string(self)) static_cast<CFStringObj*>(self)->utf8 = cf_string_utf8(o);
        });
        // Range edits in UTF-16 units; out-of-range requests are clamped and logged (Foundation would raise).
        using EditFn = void (*)(void*, uint64_t, uint64_t, const std::string&, const char*);
        static const EditFn edit = +[](void* self, uint64_t loc, uint64_t len, const std::string& with, const char* what) {
            if (!is_mutable_string(self)) return;
            auto* o = static_cast<CFStringObj*>(self);
            std::u16string u = utf8_to_utf16(o->utf8);
            if (loc > u.size() || len > u.size() - loc) {
                MLR_LOGW(kTag, "-[NSMutableString %s] range {%llu, %llu} beyond length %zu (clamped), called from %p",
                         what, static_cast<unsigned long long>(loc), static_cast<unsigned long long>(len), u.size(),
                         __builtin_return_address(0));
                if (loc > u.size()) loc = u.size();
                if (len > u.size() - loc) len = u.size() - loc;
            }
            u.replace(loc, len, utf8_to_utf16(with));
            o->utf8 = utf16_to_utf8(u.data(), u.size());
        };
        M(ms, "insertString:atIndex:", +[](void* self, SEL, void* o, uint64_t i) {
            edit(self, i, 0, cf_string_utf8(o), "insertString:atIndex:");
        });
        M(ms, "deleteCharactersInRange:", +[](void* self, SEL, uint64_t loc, uint64_t len) {
            edit(self, loc, len, std::string(), "deleteCharactersInRange:");
        });
        M(ms, "replaceCharactersInRange:withString:", +[](void* self, SEL, uint64_t loc, uint64_t len, void* o) {
            edit(self, loc, len, cf_string_utf8(o), "replaceCharactersInRange:withString:");
        });
        M(ms, "UTF8String", +[](void* self, SEL) -> const char* {
            auto* copy = make_nsstring(cf_string_utf8(self));
            objc::autorelease_object(copy);
            return copy->utf8.c_str();
        });
        M(ms, "fileSystemRepresentation", +[](void* self, SEL) -> const char* {
            auto* copy = make_nsstring(cf_string_utf8(self));
            objc::autorelease_object(copy);
            return copy->utf8.c_str();
        });
    }
    M(s, "initWithFormat:", &ue4_fw_str_init_with_format);
    M(s, "stringByAppendingFormat:", &ue4_fw_str_append_format);
    M(s, "initWithString:", +[](void* self, SEL, void* o) -> void* { return str_init(self, cf_string_utf8(o)); });
    M(s, "initWithBytes:length:encoding:", +[](void* self, SEL, const uint8_t* b, uint64_t n, uint64_t enc) -> void* {
        std::string out;
        if (!decode_bytes(b, n, enc, &out)) {
            MLR_LOGW(kTag, "-[NSString initWithBytes:length:encoding:] encoding 0x%llx not handled (read as UTF-8)",
                     static_cast<unsigned long long>(enc));
            out.assign(reinterpret_cast<const char*>(b), b ? n : 0);
        }
        return str_init(self, out);
    });
    M(s, "initWithBytesNoCopy:length:encoding:freeWhenDone:",
      +[](void* self, SEL, uint8_t* b, uint64_t n, uint64_t enc, bool free_when_done) -> void* {
          std::string out;
          if (!decode_bytes(b, n, enc, &out)) out.assign(reinterpret_cast<const char*>(b), b ? n : 0);
          if (free_when_done) std::free(b);
          return str_init(self, out);
      });
    M(s, "initWithCharacters:length:", +[](void* self, SEL, const char16_t* c, uint64_t n) -> void* {
        return str_init(self, c ? utf16_to_utf8(c, n) : std::string());
    });
    M(s, "initWithData:encoding:", +[](void* self, SEL, void* data, uint64_t enc) -> void* {
        std::string out;
        if (data && cf_kind_of(data) == CfKind::kData) {
            const auto* d = static_cast<const CFDataObj*>(data);
            if (!decode_bytes(d->bytes.data(), d->bytes.size(), enc, &out)) out.assign(d->bytes.begin(), d->bytes.end());
        }
        return str_init(self, out);
    });
    M(s, "initWithContentsOfFile:", +[](void* self, SEL, void* path) -> void* {
        std::string text;
        const std::string host = darwin::remap_darwin_path(cf_string_utf8(path).c_str());
        if (!vfs::ensure_file(host)) return nullptr;  // a network game's file (runtime/vfs)
        if (FILE* f = std::fopen(host.c_str(), "rb")) {
            char buf[4096];
            size_t n;
            while ((n = std::fread(buf, 1, sizeof(buf), f)) > 0) text.append(buf, n);
            std::fclose(f);
        } else {
            return nullptr;
        }
        return str_init(self, text);
    });
    M(s, "writeToFile:atomically:", +[](void* self, SEL, void* path, bool) -> bool {
        // A network game's folder (runtime/vfs): the file is written into the overlay.
        const vfs::OpenPlan plan = vfs::plan_open(darwin::remap_darwin_path(cf_string_utf8(path).c_str()),
                                                  O_WRONLY | O_CREAT | O_TRUNC, false);
        if (plan.err) return false;
        darwin::note_host_path_changed(plan.path);
        FILE* f = std::fopen(plan.path.c_str(), "wb");
        if (!f) return false;
        const std::string t = cf_string_utf8(self);
        const bool ok = std::fwrite(t.data(), 1, t.size(), f) == t.size();
        std::fclose(f);
        return ok;
    });
    M(s, "getCString:maxLength:encoding:", +[](void* self, SEL, char* buf, uint64_t max, uint64_t enc) -> bool {
        std::string out;
        if (!buf || max == 0 || !encode_string(cf_string_utf8(self), enc, &out)) return false;
        const size_t unit = (enc == kEncUnicode || enc == kEncUTF16LE || enc == kEncUTF16BE) ? 2
                            : (enc == kEncUTF32 || enc == kEncUTF32LE || enc == kEncUTF32BE) ? 4 : 1;
        if (out.size() + unit > max) return false;
        std::memcpy(buf, out.data(), out.size());
        std::memset(buf + out.size(), 0, unit);
        return true;
    });
    // -cStringUsingEncoding: honours the encoding (0.2.17). It returned UTF-8 whatever was asked: Resident Evil Village
    // (RE Engine) takes its paths as NSUTF16LittleEndianStringEncoding, read the UTF-8 bytes as UTF-16 units and
    // chdir'ed to "зЊЇжЅґ..." ("/storage..." two bytes per unit), so runtime.args and its data were not found. The bytes
    // live in an autoreleased NSData (as in Foundation: valid until the pool drains), terminated by one zero unit.
    M(s, "cStringUsingEncoding:", +[](void* self, SEL, uint64_t enc) -> const char* {
        std::string out;
        if (enc == kEncUTF8 || enc == kEncASCII || enc == 0 || !encode_string(cf_string_utf8(self), enc, &out)) {
            static std::atomic<uint32_t> s_warn{0};
            if (enc != kEncUTF8 && enc != kEncASCII && enc != 0 && s_warn.fetch_add(1, std::memory_order_relaxed) < 8) {
                MLR_LOGW(kTag, "-[NSString cStringUsingEncoding:0x%llx] not implemented: UTF-8 returned, called from %p",
                         static_cast<unsigned long long>(enc), __builtin_return_address(0));
            }
            return cf_string_get_cstr_ptr(static_cast<objc::ObjcObject*>(self));
        }
        const size_t unit = (enc == kEncUnicode || enc == kEncUTF16LE || enc == kEncUTF16BE) ? 2
                            : (enc == kEncUTF32 || enc == kEncUTF32LE || enc == kEncUTF32BE) ? 4 : 1;
        auto* d = static_cast<CFDataObj*>(objc::alloc_object(g_cls_nsdata, sizeof(CFDataObj)));
        new (&d->bytes) std::vector<uint8_t>(out.begin(), out.end());
        objc::set_object_dtor(d, &cf_data_obj_dtor);
        d->bytes.resize(d->bytes.size() + unit, 0);
        objc::autorelease_object(reinterpret_cast<objc::ObjcObject*>(d));
        return reinterpret_cast<const char*>(d->bytes.data());
    });
    M(s, "lengthOfBytesUsingEncoding:", +[](void* self, SEL, uint64_t enc) -> uint64_t {
        std::string out;
        if (!encode_string(cf_string_utf8(self), enc, &out)) return cf_string_utf8(self).size();
        return out.size();
    });
    M(s, "characterAtIndex:", +[](void* self, SEL, uint64_t i) -> uint16_t {
        const std::u16string u = cf_string_utf16(self);
        return i < u.size() ? static_cast<uint16_t>(u[i]) : 0;
    });
    M(s, "componentsSeparatedByString:", +[](void* self, SEL, void* sep_obj) -> void* {
        const std::string t = cf_string_utf8(self), sep = cf_string_utf8(sep_obj);
        auto* a = new_array();
        if (sep.empty()) {
            a->items.push_back(make_nsstring(t));
            return a;
        }
        size_t pos = 0;
        for (;;) {
            const size_t at = t.find(sep, pos);
            a->items.push_back(make_nsstring(t.substr(pos, at == std::string::npos ? std::string::npos : at - pos)));
            if (at == std::string::npos) break;
            pos = at + sep.size();
        }
        return a;
    });
    M(s, "stringByReplacingOccurrencesOfString:withString:", +[](void* self, SEL, void* a, void* b) -> void* {
        std::string t = cf_string_utf8(self);
        const std::string from = cf_string_utf8(a), to = cf_string_utf8(b);
        if (!from.empty()) {
            for (size_t pos = 0; (pos = t.find(from, pos)) != std::string::npos; pos += to.size()) t.replace(pos, from.size(), to);
        }
        return make_nsstring(t);
    });
    struct NSRange64 {
        uint64_t location, length;
    };
    static auto range_of = [](void* self, void* needle_obj, uint64_t opts) -> NSRange64 {
        // UTF-16 offsets, like Foundation. Options: 1 case-insensitive, 4 backwards, 8 anchored.
        std::u16string hay = cf_string_utf16(self), needle = cf_string_utf16(needle_obj);
        if (needle.empty() || needle.size() > hay.size()) return {static_cast<uint64_t>(INT64_MAX), 0};
        if (opts & 1) {
            auto low = [](std::u16string& x) { for (auto& c : x) if (c >= u'A' && c <= u'Z') c = c - u'A' + u'a'; };
            low(hay);
            low(needle);
        }
        size_t at;
        if (opts & 8) at = (opts & 4) ? (hay.compare(hay.size() - needle.size(), needle.size(), needle) == 0 ? hay.size() - needle.size() : std::u16string::npos)
                                      : (hay.compare(0, needle.size(), needle) == 0 ? 0 : std::u16string::npos);
        else at = (opts & 4) ? hay.rfind(needle) : hay.find(needle);
        if (at == std::u16string::npos) return {static_cast<uint64_t>(INT64_MAX), 0};
        return {at, needle.size()};
    };
    M(s, "rangeOfString:", +[](void* self, SEL, void* n) -> NSRange64 { return range_of(self, n, 0); });
    M(s, "rangeOfString:options:", +[](void* self, SEL, void* n, uint64_t o) -> NSRange64 { return range_of(self, n, o); });
    M(s, "substringFromIndex:", +[](void* self, SEL, uint64_t i) -> void* {
        const std::u16string u = cf_string_utf16(self);
        return make_nsstring(i < u.size() ? utf16_to_utf8(u.data() + i, u.size() - i) : std::string());
    });
    M(s, "substringToIndex:", +[](void* self, SEL, uint64_t i) -> void* {
        const std::u16string u = cf_string_utf16(self);
        return make_nsstring(utf16_to_utf8(u.data(), std::min<size_t>(i, u.size())));
    });
    M(s, "compare:", +[](void* self, SEL, void* o) -> int64_t {
        const int c = cf_string_utf8(self).compare(cf_string_utf8(o));
        return c < 0 ? -1 : (c > 0 ? 1 : 0);
    });
    M(s, "caseInsensitiveCompare:", +[](void* self, SEL, void* o) -> int64_t {
        const int c = strcasecmp(cf_string_utf8(self).c_str(), cf_string_utf8(o).c_str());
        return c < 0 ? -1 : (c > 0 ? 1 : 0);
    });
    M(s, "lowercaseString", +[](void* self, SEL) -> void* {
        std::string t = cf_string_utf8(self);
        for (auto& c : t) if (c >= 'A' && c <= 'Z') c = char(c - 'A' + 'a');
        return make_nsstring(t);
    });
    M(s, "uppercaseString", +[](void* self, SEL) -> void* {
        std::string t = cf_string_utf8(self);
        for (auto& c : t) if (c >= 'a' && c <= 'z') c = char(c - 'a' + 'A');
        return make_nsstring(t);
    });
    M(s, "intValue", +[](void* self, SEL) -> int { return std::atoi(cf_string_utf8(self).c_str()); });
    M(s, "integerValue", +[](void* self, SEL) -> int64_t { return std::atoll(cf_string_utf8(self).c_str()); });
    M(s, "longLongValue", +[](void* self, SEL) -> int64_t { return std::atoll(cf_string_utf8(self).c_str()); });
    M(s, "floatValue", +[](void* self, SEL) -> float { return std::strtof(cf_string_utf8(self).c_str(), nullptr); });
    M(s, "doubleValue", +[](void* self, SEL) -> double { return std::strtod(cf_string_utf8(self).c_str(), nullptr); });
    M(s, "boolValue", +[](void* self, SEL) -> bool {
        const std::string t = cf_string_utf8(self);
        const char c = t.empty() ? 0 : t.find_first_not_of(" \t") == std::string::npos ? 0 : t[t.find_first_not_of(" \t")];
        return c == 'Y' || c == 'y' || c == 'T' || c == 't' || (c >= '1' && c <= '9');
    });
    M(s, "isAbsolutePath", +[](void* self, SEL) -> bool {
        const std::string t = cf_string_utf8(self);
        return !t.empty() && (t[0] == '/' || t[0] == '~');
    });
    M(s, "stringByExpandingTildeInPath", +[](void* self, SEL) -> void* {
        std::string t = cf_string_utf8(self);
        if (!t.empty() && t[0] == '~') {
            const char* home = std::getenv("HOME");
            t = std::string(home ? home : "/Users/player") + t.substr(1);
        }
        return make_nsstring(t);
    });
    M(s, "stringByStandardizingPath", +[](void* self, SEL) -> void* {
        // Collapses "//", "/./" and "x/.." the way -stringByStandardizingPath does for absolute paths.
        const std::string t = cf_string_utf8(self);
        std::vector<std::string> parts;
        size_t pos = 0;
        while (pos <= t.size()) {
            size_t at = t.find('/', pos);
            if (at == std::string::npos) at = t.size();
            const std::string part = t.substr(pos, at - pos);
            if (part == "..") {
                if (!parts.empty() && parts.back() != "..") parts.pop_back();
                else if (t.empty() || t[0] != '/') parts.push_back(part);
            } else if (!part.empty() && part != ".") {
                parts.push_back(part);
            }
            pos = at + 1;
        }
        std::string out = (!t.empty() && t[0] == '/') ? "/" : "";
        for (size_t i = 0; i < parts.size(); ++i) out += (i ? "/" : "") + parts[i];
        return make_nsstring(out.empty() ? t : out);
    });
    M(s, "stringByResolvingSymlinksInPath", +[](void* self, SEL) -> void* { return make_nsstring(cf_string_utf8(self)); });
    M(s, "pathComponents", +[](void* self, SEL) -> void* {
        const std::string t = cf_string_utf8(self);
        auto* a = new_array();
        if (!t.empty() && t[0] == '/') a->items.push_back(make_nsstring("/"));
        size_t pos = 0;
        while (pos < t.size()) {
            size_t at = t.find('/', pos);
            if (at == std::string::npos) at = t.size();
            if (at > pos) a->items.push_back(make_nsstring(t.substr(pos, at - pos)));
            pos = at + 1;
        }
        return a;
    });
    M(s, "stringByRemovingPercentEncoding", +[](void* self, SEL) -> void* {
        const std::string t = cf_string_utf8(self);
        std::string out;
        for (size_t i = 0; i < t.size(); ++i) {
            if (t[i] == '%' && i + 2 < t.size() && std::isxdigit(uint8_t(t[i + 1])) && std::isxdigit(uint8_t(t[i + 2]))) {
                out += static_cast<char>(std::strtol(t.substr(i + 1, 2).c_str(), nullptr, 16));
                i += 2;
            } else {
                out += t[i];
            }
        }
        return make_nsstring(out);
    });
    M(s, "stringByAddingPercentEncodingWithAllowedCharacters:", +[](void* self, SEL, void* allowed) -> void* {
        // The bytes of the UTF-8 form outside the set are escaped. A set of ours (NSCharacterSet +URL...AllowedCharacterSet)
        // is read; another keeps URL path / query characters (the game builds http URLs with it).
        const std::string t = cf_string_utf8(self);
        const CharSetObj* set = char_set_of(allowed);
        std::string out;
        for (unsigned char c : t) {
            if (set ? (c < 0x80 && set->has(c)) : (std::isalnum(c) || std::strchr("-._~/:?=&+@!$'()*,;", c))) {
                out += static_cast<char>(c);
            } else {
                char b[4];
                std::snprintf(b, sizeof(b), "%%%02X", c);
                out += b;
            }
        }
        return make_nsstring(out);
    });
    // The older form, with RFC 2396's set: everything a URL cannot hold is escaped, '%' and '#' too (Unity's movie player
    // makes the URL of a clip with it; unanswered, the URL was nil). The bytes are those of the encoding asked for.
    M(s, "stringByAddingPercentEscapesUsingEncoding:", +[](void* self, SEL, uint64_t enc) -> void* {
        std::string t;
        if (!encode_string(cf_string_utf8(self), enc, &t)) return nullptr;
        std::string out;
        for (unsigned char c : t) {
            if (c && c < 0x80 && (std::isalnum(c) || std::strchr("-._~/:?=&+@!$'()*,;", c))) {
                out += static_cast<char>(c);
            } else {
                char b[4];
                std::snprintf(b, sizeof(b), "%%%02X", c);
                out += b;
            }
        }
        return make_nsstring(out);
    });
    M(s, "dataUsingEncoding:", +[](void* self, SEL, uint64_t enc) -> void* {
        std::string out;
        if (!encode_string(cf_string_utf8(self), enc, &out)) out = cf_string_utf8(self);
        auto* d = static_cast<CFDataObj*>(objc::alloc_object(g_cls_nsdata, sizeof(CFDataObj)));
        new (&d->bytes) std::vector<uint8_t>(out.begin(), out.end());
        objc::set_object_dtor(d, &cf_data_obj_dtor);
        return d;
    });
    M(s, "canBeConvertedToEncoding:", +[](void*, SEL, uint64_t) -> bool { return true; });

    // --- NSNumber ------------------------------------------------------------------------------------------------
    ObjcClass* n = g_cls_nsnumber;
    CM(n, "numberWithBool:", +[](ObjcClass*, SEL, bool v) -> void* { return v ? g_cf_boolean_true_ptr : g_cf_boolean_false_ptr; });
    CM(n, "numberWithLong:", +[](ObjcClass*, SEL, int64_t v) -> void* { return literal(new_number(v, double(v), false)); });
    CM(n, "numberWithLongLong:", +[](ObjcClass*, SEL, int64_t v) -> void* { return literal(new_number(v, double(v), false)); });
    CM(n, "numberWithUnsignedLong:", +[](ObjcClass*, SEL, uint64_t v) -> void* { return literal(new_number(int64_t(v), double(v), false)); });
    CM(n, "numberWithUnsignedLongLong:", +[](ObjcClass*, SEL, uint64_t v) -> void* { return literal(new_number(int64_t(v), double(v), false)); });
    CM(n, "numberWithUnsignedInteger:", +[](ObjcClass*, SEL, uint64_t v) -> void* { return literal(new_number(int64_t(v), double(v), false)); });
    CM(n, "numberWithShort:", +[](ObjcClass*, SEL, int16_t v) -> void* { return literal(new_number(v, double(v), false)); });
    CM(n, "numberWithChar:", +[](ObjcClass*, SEL, int8_t v) -> void* { return literal(new_number(v, double(v), false)); });
    CM(n, "numberWithFloat:", +[](ObjcClass*, SEL, float v) -> void* { return literal(new_number(int64_t(v), double(v), true)); });
    CM(n, "numberWithDouble:", +[](ObjcClass*, SEL, double v) -> void* { return literal(new_number(int64_t(v), v, true)); });
    static void* (*const init_num)(CFNumberObj*, int64_t, double, bool) =
        +[](CFNumberObj* x, int64_t i, double f, bool is_float) -> void* {
            if (!x) return nullptr;
            x->i64 = i;
            x->f64 = f;
            x->is_float = is_float;
            return x;
        };
    M(n, "initWithInt:", +[](CFNumberObj* x, SEL, int v) -> void* { return init_num(x, v, double(v), false); });
    M(n, "initWithUnsignedInt:", +[](CFNumberObj* x, SEL, uint32_t v) -> void* { return init_num(x, int64_t(v), double(v), false); });
    M(n, "initWithInteger:", +[](CFNumberObj* x, SEL, int64_t v) -> void* { return init_num(x, v, double(v), false); });
    M(n, "initWithUnsignedInteger:", +[](CFNumberObj* x, SEL, uint64_t v) -> void* { return init_num(x, int64_t(v), double(v), false); });
    M(n, "initWithLong:", +[](CFNumberObj* x, SEL, int64_t v) -> void* { return init_num(x, v, double(v), false); });
    M(n, "initWithLongLong:", +[](CFNumberObj* x, SEL, int64_t v) -> void* { return init_num(x, v, double(v), false); });
    M(n, "initWithUnsignedLong:", +[](CFNumberObj* x, SEL, uint64_t v) -> void* { return init_num(x, int64_t(v), double(v), false); });
    M(n, "initWithUnsignedLongLong:", +[](CFNumberObj* x, SEL, uint64_t v) -> void* { return init_num(x, int64_t(v), double(v), false); });
    M(n, "initWithShort:", +[](CFNumberObj* x, SEL, int16_t v) -> void* { return init_num(x, v, double(v), false); });
    M(n, "initWithChar:", +[](CFNumberObj* x, SEL, int8_t v) -> void* { return init_num(x, v, double(v), false); });
    M(n, "initWithFloat:", +[](CFNumberObj* x, SEL, float v) -> void* { return init_num(x, int64_t(v), double(v), true); });
    M(n, "initWithDouble:", +[](CFNumberObj* x, SEL, double v) -> void* { return init_num(x, int64_t(v), v, true); });
    M(n, "initWithBool:", +[](CFNumberObj* x, SEL, bool v) -> void* {
        if (x) objc::release_object(x);
        return v ? g_cf_boolean_true_ptr : g_cf_boolean_false_ptr;
    });
    M(n, "longValue", +[](CFNumberObj* x, SEL) -> int64_t { return x ? (x->is_float ? int64_t(x->f64) : x->i64) : 0; });
    M(n, "longLongValue", +[](CFNumberObj* x, SEL) -> int64_t { return x ? (x->is_float ? int64_t(x->f64) : x->i64) : 0; });
    M(n, "unsignedLongValue", +[](CFNumberObj* x, SEL) -> uint64_t { return x ? (x->is_float ? uint64_t(x->f64) : uint64_t(x->i64)) : 0; });
    M(n, "unsignedLongLongValue", +[](CFNumberObj* x, SEL) -> uint64_t { return x ? (x->is_float ? uint64_t(x->f64) : uint64_t(x->i64)) : 0; });
    // The Objective-C type encoding of the stored value. UnityPlayer's PlayerPrefs reads a number from NSUserDefaults
    // and tells an integer ("cCiIsSlLqQ") from a float by it; a NULL here was passed to strlen (Combat Master 0.2.32,
    // UnityPlayer.dylib + 0x11c7b4c: SIGSEGV at address 0 on the game thread). Numbers keep an int64 or a double.
    M(n, "objCType", +[](CFNumberObj* x, SEL) -> const char* {
        if (x == g_cf_boolean_true_ptr || x == g_cf_boolean_false_ptr) return "c";
        return (x && x->is_float) ? "d" : "q";
    });
    M(n, "isEqual:", +[](void* self, SEL, void* o) -> bool { return objects_equal(self, o); });
    M(n, "isEqualToNumber:", +[](void* self, SEL, void* o) -> bool { return objects_equal(self, o); });
    // NSComparisonResult -1 / 0 / 1 (Palworld 0.1.67 log 174012: called from a dylib on the completion thread).
    M(n, "compare:", +[](void* a, SEL, void* b) -> int64_t {
        if (!a || !b) return a ? 1 : (b ? -1 : 0);
        CfNumberValue x{}, y{};
        cf_number_value(a, &x);
        cf_number_value(b, &y);
        if (!x.is_float && !y.is_float) return x.i < y.i ? -1 : (x.i > y.i ? 1 : 0);
        return x.f < y.f ? -1 : (x.f > y.f ? 1 : 0);
    });
    M(n, "hash", +[](void* self, SEL) -> uint64_t { return std::hash<std::string>{}(cf_dictionary_key(self)); });
    M(n, "stringValue", +[](void* self, SEL) -> void* { return make_nsstring(ns_describe(self)); });
    M(n, "description", +[](void* self, SEL) -> void* { return make_nsstring(ns_describe(self)); });

    // --- NSArray / NSMutableArray --------------------------------------------------------------------------------
    ObjcClass* a = g_cls_nsarray;
    CM(a, "arrayWithObject:", +[](ObjcClass* c, SEL, void* o) -> void* {
        auto* r = new_array(c);
        if (o) r->items.push_back(o);
        return own_if_mutable(r);
    });
    CM(a, "arrayWithObjects:", &ue4_fw_arr_with_objects);
    CM(a, "arrayWithObjects:count:", +[](ObjcClass* c, SEL, void* const* objs, uint64_t cnt) -> void* {
        auto* r = new_array(c);
        for (uint64_t i = 0; objs && i < cnt; ++i) if (objs[i]) r->items.push_back(objs[i]);
        return literal(own_if_mutable(r));
    });
    CM(a, "arrayWithArray:", +[](ObjcClass* c, SEL, CFArrayObj* o) -> void* {
        auto* r = new_array(c);
        if (o && cf_kind_of(o) == CfKind::kArray) r->items = o->items;
        return own_if_mutable(r);
    });
    M(a, "initWithObjects:count:", +[](CFArrayObj* self, SEL, void* const* objs, uint64_t cnt) -> void* {
        nsarr_init(self, nullptr);
        for (uint64_t i = 0; self && objs && i < cnt; ++i) if (objs[i]) self->items.push_back(objs[i]);
        return own_if_mutable(self);
    });
    M(a, "initWithArray:", +[](CFArrayObj* self, SEL, CFArrayObj* o) -> void* {
        nsarr_init(self, nullptr);
        if (self && o && cf_kind_of(o) == CfKind::kArray) self->items = o->items;
        return own_if_mutable(self);
    });
    // The copy retains its values like the array it was made from (Foundation): up to 0.4.2 it kept them by plain
    // pointer, so they were gone in the copy once the original went.
    M(a, "copy", +[](CFArrayObj* self, SEL) -> void* {
        auto* r = new_array();
        if (self) r->items = self->items;
        return own_if_mutable(r);
    });
    M(a, "mutableCopy", +[](CFArrayObj* self, SEL) -> void* {
        auto* r = new_array(g_cls_nsmutable_array);
        if (self) r->items = self->items;
        return make_owning_array(r);
    });
    M(a, "arrayByAddingObject:", +[](CFArrayObj* self, SEL, void* o) -> void* {
        auto* r = new_array();
        if (self) r->items = self->items;
        if (o) r->items.push_back(o);
        return objc::autorelease_object(own_if_mutable(r));
    });
    M(a, "arrayByAddingObjectsFromArray:", +[](CFArrayObj* self, SEL, CFArrayObj* o) -> void* {
        auto* r = new_array();
        if (self) r->items = self->items;
        if (o && cf_kind_of(o) == CfKind::kArray) {
            r->items.insert(r->items.end(), o->items.begin(), o->items.end());
        }
        return objc::autorelease_object(own_if_mutable(r));
    });
    M(a, "componentsJoinedByString:", +[](CFArrayObj* self, SEL, void* sep) -> void* {
        std::string out;
        const std::string sp = cf_string_utf8(sep);
        for (size_t i = 0; self && i < self->items.size(); ++i) out += (i ? sp : "") + ns_describe(self->items[i]);
        return make_nsstring(out);
    });
    M(a, "isEqualToArray:", +[](CFArrayObj* self, SEL, CFArrayObj* o) -> bool {
        if (!self || !o || self->items.size() != o->items.size()) return self == o;
        for (size_t i = 0; i < self->items.size(); ++i) if (!objects_equal(self->items[i], o->items[i])) return false;
        return true;
    });
    M(a, "description", +[](void* self, SEL) -> void* { return make_nsstring(ns_describe(self)); });
    // Membership by -isEqual: as in Foundation (strings by text). FCocoaRunLoopSource::Process keeps a task when its
    // run-mode array contains the current mode, a fresh string from CFRunLoopCopyCurrentMode: by address no
    // main-thread call ever ran and the game thread waited forever (run 0.1.6).
    M(a, "containsObject:", +[](CFArrayObj* self, SEL, void* o) -> bool {
        if (!self) return false;
        for (void* x : self->items) if (objects_equal(x, o)) return true;
        return false;
    });
    M(a, "indexOfObject:", +[](CFArrayObj* self, SEL, void* o) -> uint64_t {
        for (size_t i = 0; self && i < self->items.size(); ++i) if (objects_equal(self->items[i], o)) return i;
        return static_cast<uint64_t>(INT64_MAX);  // NSNotFound
    });
    // Binary search with the caller's NSComparator. Palworld's Metal RHI (FMetalFrameAllocator::RecycleBuffers, UE 5)
    // keeps its free MTLBuffers sorted by length with NSBinarySearchingInsertionIndex + insertObject:atIndex:; an
    // unimplemented selector answered 0 and the pool lost its order (0.1.64 log 170241). NSRange arrives in two
    // registers. Options: FirstEqual 1<<8, LastEqual 1<<9, InsertionIndex 1<<10.
    M(a, "indexOfObject:inSortedRange:options:usingComparator:",
      +[](CFArrayObj* self, SEL, void* o, uint64_t loc, uint64_t len, uint64_t opts, void* cmp) -> uint64_t {
          constexpr uint64_t kNotFound = static_cast<uint64_t>(INT64_MAX);
          struct Blk { void* isa; int32_t flags; int32_t reserved; int64_t (*invoke)(void*, void*, void*); };
          auto* b = static_cast<Blk*>(cmp);
          const bool insertion = (opts & (1u << 10)) != 0, last = (opts & (1u << 9)) != 0;
          if (!self || !b || !b->invoke) return insertion ? loc : kNotFound;
          const uint64_t n = self->items.size();
          uint64_t lo = std::min(loc, n), hi = std::min(loc + len, n);  // [lo, hi)
          const uint64_t begin = lo, end = hi;
          // lower bound (first element not less than o) or upper bound (first element greater) for LastEqual.
          while (lo < hi) {
              const uint64_t mid = lo + (hi - lo) / 2;
              const int64_t c = b->invoke(b, self->items[mid], o);  // NSOrderedAscending -1: items[mid] < o
              if (c < 0 || (last && c == 0)) lo = mid + 1;
              else hi = mid;
          }
          if (insertion) return lo;
          if (last) return lo > begin && b->invoke(b, self->items[lo - 1], o) == 0 ? lo - 1 : kNotFound;
          return lo < end && b->invoke(b, self->items[lo], o) == 0 ? lo : kNotFound;
      });
    // Sorting with the caller's NSComparator (a stable sort, as NSSortStable; the result is a new immutable array).
    // Unity 2020.3 orders MTLCopyAllDevices() with it before it picks a GPU (UnityPlayer.dylib +0xd3f9e0, comparator
    // +0xd3fa7c: isLowPower, isRemovable, registryID); unanswered, the player had no device list.
    struct CmpBlk { void* isa; int32_t flags; int32_t reserved; int64_t (*invoke)(void*, void*, void*); };
    static void (*const sort_items)(std::vector<void*>&, void*) = +[](std::vector<void*>& v, void* cmp) {
        auto* blk = static_cast<CmpBlk*>(cmp);
        if (!blk || !blk->invoke || v.size() < 2) return;
        std::stable_sort(v.begin(), v.end(), [blk](void* x, void* y) { return blk->invoke(blk, x, y) < 0; });
    };
    M(a, "sortedArrayUsingComparator:", +[](CFArrayObj* self, SEL, void* cmp) -> void* {
        auto* r = new_array();
        if (self) r->items = self->items;
        sort_items(r->items, cmp);
        return r;
    });
    M(a, "sortedArrayWithOptions:usingComparator:", +[](CFArrayObj* self, SEL, uint64_t, void* cmp) -> void* {
        auto* r = new_array();
        if (self) r->items = self->items;
        sort_items(r->items, cmp);
        return r;
    });
    ObjcClass* ma = g_cls_nsmutable_array;
    M(ma, "sortUsingComparator:", +[](CFArrayObj* self, SEL, void* cmp) {
        if (self) sort_items(self->items, cmp);
    });
    M(ma, "sortWithOptions:usingComparator:", +[](CFArrayObj* self, SEL, uint64_t, void* cmp) {
        if (self) sort_items(self->items, cmp);
    });
    // Mutators go through arr_insert / arr_replace / arr_erase: an owning array (made by the game) retains its values.
    M(ma, "removeObject:", +[](CFArrayObj* self, SEL, void* o) {
        if (self) arr_erase_if(self, [o](void* x) { return objects_equal(x, o); });
    });
    M(ma, "addObjectsFromArray:", +[](CFArrayObj* self, SEL, CFArrayObj* o) {
        if (!self || !o || cf_kind_of(o) != CfKind::kArray) return;
        const std::vector<void*> add = o->items;  // o may be self
        for (void* v : add) arr_insert(self, self->items.size(), v);
    });
    M(ma, "insertObject:atIndex:", +[](CFArrayObj* self, SEL, void* o, uint64_t i) {
        if (self && o) arr_insert(self, static_cast<size_t>(i), o);
    });
    M(ma, "removeObjectAtIndex:", +[](CFArrayObj* self, SEL, uint64_t i) {
        if (self && i < self->items.size()) arr_erase(self, static_cast<size_t>(i), static_cast<size_t>(i) + 1);
    });
    M(ma, "removeLastObject", +[](CFArrayObj* self, SEL) {
        if (self && !self->items.empty()) arr_erase(self, self->items.size() - 1, self->items.size());
    });
    M(ma, "replaceObjectAtIndex:withObject:", +[](CFArrayObj* self, SEL, uint64_t i, void* o) {
        if (self && i < self->items.size() && o) arr_replace(self, static_cast<size_t>(i), o);
    });
    M(ma, "setObject:atIndexedSubscript:", +[](CFArrayObj* self, SEL, void* o, uint64_t i) {
        if (!self || !o) return;
        if (i < self->items.size()) arr_replace(self, static_cast<size_t>(i), o);
        else if (i == self->items.size()) arr_insert(self, self->items.size(), o);
    });

    // --- NSDictionary / NSMutableDictionary ----------------------------------------------------------------------
    ObjcClass* d = g_cls_nsdict;
    CM(d, "dictionaryWithObject:forKey:", +[](ObjcClass* c, SEL, void* v, void* k) -> void* {
        auto* r = new_dict(c);
        if (v && k) r->kv[cf_dictionary_key(k)] = v;
        return own_if_mutable(r);
    });
    CM(d, "dictionaryWithObjects:forKeys:", +[](ObjcClass* c, SEL, CFArrayObj* vals, CFArrayObj* keys) -> void* {
        auto* r = new_dict(c);
        for (size_t i = 0; vals && keys && i < vals->items.size() && i < keys->items.size(); ++i) {
            if (keys->items[i] && vals->items[i]) r->kv[cf_dictionary_key(keys->items[i])] = vals->items[i];
        }
        return own_if_mutable(r);
    });
    CM(d, "dictionaryWithObjectsAndKeys:", &ue4_fw_dict_with_objects_and_keys);
    CM(d, "dictionaryWithDictionary:", +[](ObjcClass* c, SEL, CFDictObj* o) -> void* {
        auto* r = new_dict(c);
        if (o && cf_kind_of(o) == CfKind::kDictionary) r->kv = o->kv;
        return own_if_mutable(r);
    });
    M(d, "initWithObjectsAndKeys:", &ue4_fw_dict_init_with_objects_and_keys);
    M(d, "initWithObjects:forKeys:", +[](CFDictObj* self, SEL, CFArrayObj* vals, CFArrayObj* keys) -> void* {
        nsdict_init(self, nullptr);
        for (size_t i = 0; self && vals && keys && i < vals->items.size() && i < keys->items.size(); ++i) {
            if (keys->items[i] && vals->items[i]) self->kv[cf_dictionary_key(keys->items[i])] = vals->items[i];
        }
        return own_if_mutable(self);
    });
    M(d, "allKeys", +[](CFDictObj* self, SEL) -> void* {
        auto* r = new_array();
        if (self) for (auto& [k, v] : self->kv) r->items.push_back(key_object(k));
        return r;
    });
    M(d, "allValues", +[](CFDictObj* self, SEL) -> void* {
        auto* r = new_array();
        if (self) for (auto& [k, v] : self->kv) r->items.push_back(v);
        return r;
    });
    M(d, "valueForKey:", &nsdict_objectForKey);
    // Retains its values like the dictionary it was made from (see NSArray -copy).
    M(d, "copy", +[](CFDictObj* self, SEL) -> void* {
        auto* r = new_dict();
        if (self) r->kv = self->kv;
        return own_if_mutable(r);
    });
    M(d, "mutableCopy", +[](CFDictObj* self, SEL) -> void* {
        auto* r = new_dict(g_cls_nsmutable_dict);
        if (self) r->kv = self->kv;
        return make_owning_dict(r);
    });
    ObjcClass* md = g_cls_nsmutable_dict;
    // Through dict_put / dict_erase / dict_clear: an owning dictionary (made by the game) retains its values.
    M(md, "removeObjectForKey:", +[](CFDictObj* self, SEL, void* k) { if (self && k) dict_erase(self, cf_dictionary_key(k)); });
    M(md, "removeAllObjects", +[](CFDictObj* self, SEL) { if (self) dict_clear(self); });
    M(md, "setValue:forKey:", &nsdict_setObjectForKey);
    M(md, "setObject:forKeyedSubscript:", &nsdict_setObjectForKey);
    M(md, "addEntriesFromDictionary:", +[](CFDictObj* self, SEL, CFDictObj* o) {
        if (!self || !o || cf_kind_of(o) != CfKind::kDictionary) return;
        const std::vector<std::pair<std::string, void*>> add(o->kv.begin(), o->kv.end());  // o may be self
        for (const auto& [k, v] : add) dict_put(self, k, v);
    });

    // --- NSFileManager (through the game's own stat / mkdir: path remapping and letter case) -------------------
    ObjcClass* fm = g_cls_nsfilemanager;
    M(fm, "fileExistsAtPath:", +[](void*, SEL, void* p) -> bool {
        darwin::DarwinStat st{};
        return darwin_stat(host_path(p).c_str(), &st) == 0;
    });
    M(fm, "fileExistsAtPath:isDirectory:", +[](void*, SEL, void* p, bool* is_dir) -> bool {
        darwin::DarwinStat st{};
        const bool ok = darwin_stat(host_path(p).c_str(), &st) == 0;
        if (is_dir) *is_dir = ok && (st.st_mode & 0170000) == 0040000;
        return ok;
    });
    M(fm, "isReadableFileAtPath:", +[](void*, SEL, void* p) -> bool { return darwin_access(host_path(p).c_str(), 4) == 0; });
    M(fm, "isWritableFileAtPath:", +[](void*, SEL, void* p) -> bool { return darwin_access(host_path(p).c_str(), 2) == 0; });
    M(fm, "isExecutableFileAtPath:", +[](void*, SEL, void* p) -> bool { return darwin_access(host_path(p).c_str(), 1) == 0; });
    M(fm, "isFilePackageAtPath:", +[](void*, SEL, void* p) -> bool {
        const std::string t = host_path(p);
        return t.size() > 4 && t.compare(t.size() - 4, 4, ".app") == 0;
    });
    M(fm, "createDirectoryAtPath:withIntermediateDirectories:attributes:error:",
      +[](void*, SEL, void* p, bool inter, void*, void** err) -> bool {
          const std::string t = host_path(p);
          if (make_dirs(t, inter)) return true;
          MLR_LOGW(kTag, "-[NSFileManager createDirectoryAtPath:] failed: '%s' (errno %d)", t.c_str(), *darwin::darwin_errno_ptr());
          set_file_error_out(err, *darwin::darwin_errno_ptr(), true, "cannot create " + t);
          return false;
      });
    M(fm, "removeItemAtPath:error:", +[](void*, SEL, void* p, void** err) -> bool {
        const std::string t = host_path(p);
        if (remove_tree(t)) return true;
        set_file_error_out(err, *darwin::darwin_errno_ptr(), true, "cannot remove " + t);
        return false;
    });
    M(fm, "contentsOfDirectoryAtPath:error:", +[](void*, SEL, void* p, void** err) -> void* {
        void* dir = darwin_opendir(host_path(p).c_str());
        if (!dir) {
            set_file_error_out(err, *darwin::darwin_errno_ptr(), false, "cannot list " + host_path(p));
            return nullptr;
        }
        auto* r = new_array();
        while (darwin::DarwinDirent* e = darwin_readdir(dir)) {
            const std::string nm = e->d_name;
            if (nm != "." && nm != "..") r->items.push_back(make_nsstring(nm));
        }
        darwin_closedir(dir);
        return r;
    });
    M(fm, "currentDirectoryPath", +[](void*, SEL) -> void* {
        char b[4096];
        return make_nsstring(::getcwd(b, sizeof(b)) ? b : "/");
    });
    M(fm, "changeCurrentDirectoryPath:", +[](void*, SEL, void* p) -> bool {
        const std::string target = darwin::remap_darwin_path(host_path(p).c_str());
        const bool ok = ::chdir(target.c_str()) == 0;
        MLR_LOGI("MLR_FS", "-[NSFileManager changeCurrentDirectoryPath:'%s'] -> %s (errno=%d)", target.c_str(),
                 ok ? "YES" : "NO", ok ? 0 : errno);
        return ok;
    });
    // Standard directories (NSSearchPathDirectory) of the user domain, under HOME as NSSearchPathForDirectoriesInDomains
    // answers them. Control asks -URLsForDirectory:inDomains: at start-up (0.1.73: unimplemented, nil).
    static std::string (*const user_dir)(uint64_t) = +[](uint64_t dir) -> std::string {
        const char* h = getenv("HOME");
        const std::string home = h ? h : "/data/local/tmp";
        switch (dir) {
            case 5: return home + "/Library";                          // NSLibraryDirectory
            case 9: return home + "/Documents";                        // NSDocumentDirectory
            case 12: return home + "/Desktop";                         // NSDesktopDirectory
            case 13: return home + "/Library/Caches";                  // NSCachesDirectory
            case 14: return home + "/Library/Application Support";     // NSApplicationSupportDirectory
            case 15: return home + "/Downloads";                       // NSDownloadsDirectory
            case 17: return home + "/Movies";                          // NSMoviesDirectory
            case 18: return home + "/Music";                           // NSMusicDirectory
            case 19: return home + "/Pictures";                        // NSPicturesDirectory
            case 21: return home + "/Public";                          // NSSharedPublicDirectory
            case 22: return home + "/Library/PreferencePanes";         // NSPreferencePanesDirectory
            case 99: return home + "/Library/Caches/TemporaryItems";  // NSItemReplacementDirectory
            default:
                MLR_LOGW(kTag, "NSFileManager: search path directory %llu not mapped, answers HOME",
                         static_cast<unsigned long long>(dir));
                return home;
        }
    };
    M(fm, "URLsForDirectory:inDomains:", +[](void*, SEL, uint64_t dir, uint64_t domains) -> void* {
        auto* r = new_array();
        const std::string path = user_dir(dir);
        r->items.push_back(nsurl_fileURLWithPath(g_cls_nsurl, nullptr, make_nsstring(path)));
        static std::atomic<int> logged{0};
        if (logged.fetch_add(1) < 16)
            MLR_LOGI(kTag, "-[NSFileManager URLsForDirectory:%llu inDomains:0x%llx] -> '%s'",
                     static_cast<unsigned long long>(dir), static_cast<unsigned long long>(domains), path.c_str());
        return r;
    });
    M(fm, "URLForDirectory:inDomain:appropriateForURL:create:error:",
      +[](void*, SEL, uint64_t dir, uint64_t, void*, bool create, void** err) -> void* {
          const std::string path = user_dir(dir);
          if (create && !make_dirs(path, true)) {
              MLR_LOGW(kTag, "-[NSFileManager URLForDirectory:%llu create:YES] failed: '%s' (errno %d)",
                       static_cast<unsigned long long>(dir), path.c_str(), *darwin::darwin_errno_ptr());
              set_file_error_out(err, *darwin::darwin_errno_ptr(), true, "cannot create " + path);
              return nullptr;
          }
          return nsurl_fileURLWithPath(g_cls_nsurl, nullptr, make_nsstring(path));
      });
    M(fm, "fileSystemRepresentationWithPath:", +[](void*, SEL, void* p) -> const char* {
        // An autoreleased C string in Foundation; kept for the run here (few calls).
        return strdup(host_path(p).c_str());
    });
    M(fm, "attributesOfFileSystemForPath:error:", +[](void*, SEL, void* p, void** err) -> void* {
        const std::string target = darwin::remap_darwin_path(host_path(p).c_str());
        struct statvfs sv{};
        if (::statvfs(target.c_str(), &sv) != 0) {
            set_file_error_out(err, errno, false, "statvfs failed for " + target);
            return nullptr;
        }
        const uint64_t fr = sv.f_frsize ? static_cast<uint64_t>(sv.f_frsize) : static_cast<uint64_t>(sv.f_bsize);
        const uint64_t total = static_cast<uint64_t>(sv.f_blocks) * fr;
        const uint64_t avail = static_cast<uint64_t>(sv.f_bavail) * fr;
        auto* d = new_dict();
        d->kv["NSFileSystemSize"] = new_number(static_cast<int64_t>(total), static_cast<double>(total), false);
        d->kv["NSFileSystemFreeSize"] = new_number(static_cast<int64_t>(avail), static_cast<double>(avail), false);
        return objc::autorelease_object(d);
    });

    // --- NSProcessInfo ---------------------------------------------------------------------------------------------
    ObjcClass* pi = g_cls_nsprocessinfo;
    M(pi, "arguments", +[](void*, SEL) -> void* {
        auto* r = new_array();
        r->items.push_back(make_nsstring(g_bundle_dir + "/Contents/MacOS/" + g_executable_name));
        return r;
    });
    M(pi, "disableSuddenTermination", +[](void*, SEL) {});
    M(pi, "enableSuddenTermination", +[](void*, SEL) {});
    M(pi, "disableAutomaticTermination:", +[](void*, SEL, void*) {});
    M(pi, "beginActivityWithOptions:reason:", +[](void*, SEL, uint64_t, void*) -> void* {
        return objc::alloc_object(objc::lookup_class("NSObject"), sizeof(ObjcObject));
    });
    M(pi, "endActivity:", +[](void*, SEL, void*) {});
    M(pi, "processName", +[](void*, SEL) -> void* { return make_nsstring(g_executable_name); });
    M(pi, "processIdentifier", +[](void*, SEL) -> int { return ::getpid(); });
    M(pi, "hostName", +[](void*, SEL) -> void* { return make_nsstring("localhost"); });
    M(pi, "globallyUniqueString", +[](void*, SEL) -> void* {
        static std::atomic<uint64_t> s_n{0};
        char b[96];
        std::snprintf(b, sizeof(b), "LOPORT-%d-%llu-%llu", ::getpid(),
                      static_cast<unsigned long long>(std::chrono::steady_clock::now().time_since_epoch().count()),
                      static_cast<unsigned long long>(s_n.fetch_add(1)));
        return make_nsstring(b);
    });
    M(pi, "environment", +[](void*, SEL) -> void* {
        auto* r = new_dict();
        for (char** e = environ; e && *e; ++e) {
            const char* eq = std::strchr(*e, '=');
            if (eq) r->kv[std::string(*e, static_cast<size_t>(eq - *e))] = make_nsstring(eq + 1);
        }
        return r;
    });
    M(pi, "isLowPowerModeEnabled", +[](void*, SEL) -> bool { return false; });
    M(pi, "thermalState", +[](void*, SEL) -> int64_t { return 0; });
    M(pi, "isOperatingSystemAtLeastVersion:", +[](void*, SEL, const int64_t* v) -> bool {
        return !v || v[0] < 15 || (v[0] == 15 && v[1] <= 5);
    });
    M(pi, "systemUptime", +[](void*, SEL) -> double {
        timespec ts{};
        clock_gettime(CLOCK_MONOTONIC, &ts);
        return double(ts.tv_sec) + double(ts.tv_nsec) * 1e-9;
    });

    // --- NSError -------------------------------------------------------------------------------------------------
    ObjcClass* er = g_cls_nserror;
    CM(er, "errorWithDomain:code:userInfo:", +[](ObjcClass*, SEL, void* dom, int64_t code, void* info) -> void* {
        return make_error(dom, code, info);
    });
    M(er, "initWithDomain:code:userInfo:", +[](void* self, SEL, void* dom, int64_t code, void* info) -> void* {
        std::lock_guard lock(g_err_mtx);
        g_errors[self] = ErrorInfo{dom, code, info};
        return self;
    });
    M(er, "code", +[](void* self, SEL) -> int64_t {
        std::lock_guard lock(g_err_mtx);
        auto it = g_errors.find(self);
        return it == g_errors.end() ? 0 : it->second.code;
    });
    M(er, "domain", +[](void* self, SEL) -> void* {
        std::lock_guard lock(g_err_mtx);
        auto it = g_errors.find(self);
        return it == g_errors.end() ? nullptr : it->second.domain;
    });
    M(er, "userInfo", +[](void* self, SEL) -> void* {
        std::lock_guard lock(g_err_mtx);
        auto it = g_errors.find(self);
        return it == g_errors.end() ? nullptr : it->second.user_info;
    });
    M(er, "localizedDescription", +[](void* self, SEL) -> void* {
        ErrorInfo info;
        {
            std::lock_guard lock(g_err_mtx);
            auto it = g_errors.find(self);
            if (it != g_errors.end()) info = it->second;
        }
        if (info.user_info && cf_kind_of(info.user_info) == CfKind::kDictionary) {
            auto& kv = static_cast<CFDictObj*>(info.user_info)->kv;
            auto it = kv.find("NSLocalizedDescription");
            if (it != kv.end()) return it->second;
        }
        char b[256];
        std::snprintf(b, sizeof(b), "The operation couldn't be completed. (%s error %lld.)",
                      cf_string_utf8(info.domain).c_str(), static_cast<long long>(info.code));
        return make_nsstring(b);
    });
    for (const char* sel : {"localizedFailureReason", "localizedRecoverySuggestion", "localizedRecoveryOptions"}) {
        M(er, sel, +[](void*, SEL) -> void* { return nullptr; });
    }

    // --- NSURL -----------------------------------------------------------------------------------------------------
    ObjcClass* url = g_cls_nsurl;
    CM(url, "fileURLWithPath:isDirectory:", +[](ObjcClass* c, SEL, void* p, bool) -> void* {
        return nsurl_fileURLWithPath(c, nullptr, p);
    });
    CM(url, "URLWithString:", +[](ObjcClass* c, SEL, void* str) -> void* {
        std::string t = cf_string_utf8(str);
        if (t.rfind("file://", 0) == 0) t = t.substr(7);
        auto* u = static_cast<CFStringObj*>(objc::alloc_object(c ? c : g_cls_nsurl, sizeof(CFStringObj)));
        new (&u->utf8) std::string(t);
        objc::set_object_dtor(u, &cf_string_obj_dtor);
        return u;
    });
    M(url, "absoluteString", +[](CFStringObj* self, SEL) -> void* {
        if (!self) return nullptr;
        const std::string& t = self->utf8;
        return make_nsstring(t.find("://") == std::string::npos ? "file://" + t : t);
    });
    M(url, "scheme", +[](CFStringObj* self, SEL) -> void* {
        if (!self) return nullptr;
        const auto at = self->utf8.find("://");
        return make_nsstring(at == std::string::npos ? std::string("file") : self->utf8.substr(0, at));
    });
    M(url, "isFileURL", +[](CFStringObj* self, SEL) -> bool { return self && self->utf8.find("://") == std::string::npos; });

    // File URLs made by +fileURLWithPath: (and the NSFileManager / NSBundle URL methods) are NSStrings holding the path,
    // those of +URLWithString: NSURL objects with the same layout. Both answer NSURL's path methods; the result is of
    // the receiver's kind. Control builds its settings paths with -URLByAppendingPathComponent: (0.1.75: unanswered,
    // it opened "/renderer.ini" and stopped on a FileException).
    static void* (*const url_like)(void*, const std::string&) = +[](void* self, const std::string& t) -> void* {
        if (objc::object_class(self) == g_cls_nsurl) {
            auto* u = static_cast<CFStringObj*>(objc::alloc_object(g_cls_nsurl, sizeof(CFStringObj)));
            new (&u->utf8) std::string(t);
            objc::set_object_dtor(u, &cf_string_obj_dtor);
            return u;
        }
        return make_nsstring(t);
    };
    static std::string (*const join_path)(std::string, std::string) = +[](std::string a, std::string b) -> std::string {
        while (a.size() > 1 && a.back() == '/') a.pop_back();
        size_t s = 0;
        while (s < b.size() && b[s] == '/') ++s;
        b.erase(0, s);
        if (b.empty()) return a;
        if (a.empty()) return b;
        return a == "/" ? "/" + b : a + "/" + b;
    };
    static std::string (*const parent_path)(std::string) = +[](std::string a) -> std::string {
        while (a.size() > 1 && a.back() == '/') a.pop_back();
        const size_t at = a.rfind('/');
        if (at == std::string::npos) return std::string();
        return at == 0 ? std::string("/") : a.substr(0, at);
    };
    for (ObjcClass* c : {url, g_cls_nsstring}) {
        M(c, "URLByAppendingPathComponent:", +[](void* self, SEL, void* comp) -> void* {
            if (!self) return nullptr;
            return url_like(self, join_path(cf_string_utf8(self), comp ? cf_string_utf8(comp) : std::string()));
        });
        M(c, "URLByAppendingPathComponent:isDirectory:", +[](void* self, SEL, void* comp, bool) -> void* {
            if (!self) return nullptr;
            return url_like(self, join_path(cf_string_utf8(self), comp ? cf_string_utf8(comp) : std::string()));
        });
        M(c, "URLByDeletingLastPathComponent", +[](void* self, SEL) -> void* {
            return self ? url_like(self, parent_path(cf_string_utf8(self))) : nullptr;
        });
        M(c, "URLByAppendingPathExtension:", +[](void* self, SEL, void* ext) -> void* {
            if (!self) return nullptr;
            std::string t = cf_string_utf8(self);
            while (t.size() > 1 && t.back() == '/') t.pop_back();
            const std::string e = ext ? cf_string_utf8(ext) : std::string();
            return url_like(self, e.empty() ? t : t + "." + e);
        });
        M(c, "URLByDeletingPathExtension", +[](void* self, SEL) -> void* {
            if (!self) return nullptr;
            std::string t = cf_string_utf8(self);
            const size_t slash = t.rfind('/'), dot = t.rfind('.');
            if (dot != std::string::npos && (slash == std::string::npos || dot > slash + 1)) t.erase(dot);
            return url_like(self, t);
        });
        for (const char* sel : {"URLByStandardizingPath", "URLByResolvingSymlinksInPath", "standardizedURL",
                                "absoluteURL", "fileReferenceURL", "filePathURL"}) {
            M(c, sel, +[](void* self, SEL) -> void* { return self; });
        }
        M(c, "relativePath", +[](void* self, SEL) -> void* { return self ? make_nsstring(cf_string_utf8(self)) : nullptr; });
        M(c, "getFileSystemRepresentation:maxLength:", +[](void* self, SEL, char* buf, uint64_t max) -> bool {
            if (!self || !buf || max == 0) return false;
            const std::string t = host_path(self);
            if (t.size() + 1 > max) return false;
            std::memcpy(buf, t.c_str(), t.size() + 1);
            return true;
        });
        M(c, "checkResourceIsReachableAndReturnError:", +[](void* self, SEL, void** err) -> bool {
            darwin::DarwinStat st{};
            if (self && darwin_stat(host_path(self).c_str(), &st) == 0) return true;
            set_file_error_out(err, 2, false, "not reachable: " + (self ? cf_string_utf8(self) : std::string()));
            return false;
        });
    }
    // An NSString standing for a file URL answers -path / -absoluteString / -isFileURL as that URL.
    M(g_cls_nsstring, "path", +[](void* self, SEL) -> void* { return self; });
    M(g_cls_nsstring, "isFileURL", +[](void* self, SEL) -> bool {
        return self && cf_string_utf8(self).find("://") == std::string::npos;
    });
    M(g_cls_nsstring, "absoluteString", +[](void* self, SEL) -> void* {
        if (!self) return nullptr;
        const std::string t = cf_string_utf8(self);
        return make_nsstring(t.find("://") == std::string::npos ? "file://" + t : t);
    });

    // --- NSBundle ------------------------------------------------------------------------------------------------
    if (ObjcClass* b = objc::lookup_class("NSBundle")) {
        M(b, "bundleURL", +[](void* self, SEL) -> void* { return nsurl_fileURLWithPath(g_cls_nsurl, nullptr, fw_msg(self, "bundlePath")); });
        M(b, "executableURL", +[](void* self, SEL) -> void* { return nsurl_fileURLWithPath(g_cls_nsurl, nullptr, fw_msg(self, "executablePath")); });
        // -appStoreReceiptURL: <bundle>/Contents/_MASReceipt/receipt, the place macOS gives whether or not the file is
        // there. A Mac App Store game reads and checks the receipt itself; Resident Evil Village (App Store) got nil
        // here (an unimplemented selector) and quit with exit(173), "no valid receipt" (0.3.21 log from a Galaxy S26).
        M(b, "appStoreReceiptURL", +[](void* self, SEL) -> void* {
            void* bundle_path = fw_msg(self, "bundlePath");
            if (!bundle_path) return nullptr;
            const std::string path = cf_string_utf8(bundle_path) + "/Contents/_MASReceipt/receipt";
            static std::once_flag s_once;
            std::call_once(s_once, [&] {
                darwin::DarwinStat st{};
                const bool there = darwin_stat(path.c_str(), &st) == 0;
                if (there) {
                    MLR_LOGI(kTag, "-[NSBundle appStoreReceiptURL]: %s (%lld bytes)", path.c_str(),
                             static_cast<long long>(st.st_size));
                } else {
                    MLR_LOGW(kTag, "-[NSBundle appStoreReceiptURL]: %s is not there: the game was copied without its "
                             "App Store receipt (the folder Contents/_MASReceipt of the .app), so an App Store game "
                             "quits (exit 173)", path.c_str());
                }
            });
            return nsurl_fileURLWithPath(g_cls_nsurl, nullptr, make_nsstring(path));
        });
        M(b, "localizedStringForKey:value:table:", +[](void*, SEL, void* key, void* value, void*) -> void* {
            return (value && !cf_string_utf8(value).empty()) ? value : key;
        });
        // A system framework this runtime provides (it has a symbol table of that name, e.g. "Metal") is a bundle of
        // its own: -load answers YES, its paths and identifier are those of macOS. Unity 2020.3 (UnityPlayer.dylib
        // +0xd3f974) asks [[NSBundle bundleWithPath:@"/System/Library/Frameworks/Metal.framework"] load] before it
        // looks up MTLCreateSystemDefaultDevice with dlsym; a nil bundle there means "no Metal": the player went on
        // without a graphics device, its video material ("Hidden/VideoDecode") was never made and the first intro
        // video dereferenced it (0.1.92 log 001730: SIGSEGV addr 0x38 at UnityPlayer +0x62e140).
        struct FrameworkBundleObj : ObjcObject {
            std::string path;  // "/System/Library/Frameworks/Metal.framework"
            std::string name;  // "Metal"
        };
        static loader::SymbolResolver* s_resolver = &resolver;
        static ObjcClass* s_fw_bundle = objc::register_class("MLRSystemFrameworkBundle", b, sizeof(FrameworkBundleObj));
        static void* (*const framework_bundle)(const std::string&) = +[](const std::string& raw) -> void* {
            static constexpr std::string_view kPrefix = "/System/Library/Frameworks/";
            static constexpr std::string_view kSuffix = ".framework";
            std::string t = raw;
            while (t.size() > 1 && t.back() == '/') t.pop_back();
            if (t.size() <= kPrefix.size() + kSuffix.size() || t.compare(0, kPrefix.size(), kPrefix) != 0 ||
                t.compare(t.size() - kSuffix.size(), kSuffix.size(), kSuffix) != 0) {
                return nullptr;
            }
            const std::string name = t.substr(kPrefix.size(), t.size() - kPrefix.size() - kSuffix.size());
            if (name.find('/') != std::string::npos) return nullptr;
            static std::mutex s_mtx;
            static std::unordered_map<std::string, FrameworkBundleObj*> s_bundles;  // kept for the whole run
            std::lock_guard lock(s_mtx);
            if (auto it = s_bundles.find(name); it != s_bundles.end()) return it->second;
            const bool provided = s_resolver && s_resolver->has_library(name);
            MLR_LOGI(kTag, "+[NSBundle bundleWithPath:'%s']: system framework %s %s", t.c_str(), name.c_str(),
                     provided ? "provided by the runtime: a bundle (-load YES)" : "not provided by the runtime: nil");
            if (!provided) {
                s_bundles.emplace(name, nullptr);
                return nullptr;
            }
            auto* o = static_cast<FrameworkBundleObj*>(objc::alloc_object(s_fw_bundle, sizeof(FrameworkBundleObj)));
            new (&o->path) std::string(t);
            new (&o->name) std::string(name);
            s_bundles.emplace(name, o);
            return o;
        };
        // Another bundle on the disk: an app, plug-in or framework folder that is not the game's own. Its paths and its
        // Info.plist are its own; its code is not loaded (-load answers NO). Until 0.4.9 +bundleWithPath: of any bundle
        // but the game's answered nil: Path of Exile's standalone launcher reads the version of the client it installed
        // into Application Support that way (vm 0x100027b0c, CFBundleVersion against the patch server's), took nil
        // for "not installed" and downloaded the 60 MB client again at every start.
        struct DiskBundleObj : ObjcObject {
            std::string path;      // the folder, no '/' at the end
            std::string contents;  // path + "/Contents" (a Mac bundle), or path itself (a flat one, no Contents)
            std::unordered_map<std::string, std::string> info;  // Info.plist's top-level string values
            void* info_dict = nullptr;  // made at the first -infoDictionary, kept
        };
        static ObjcClass* s_disk_bundle = objc::register_class("MLRDiskBundle", b, sizeof(DiskBundleObj));
        static void* (*const disk_bundle)(std::string) = +[](std::string t) -> void* {
            if (t.rfind("file://", 0) == 0) t.erase(0, 7);
            while (t.size() > 1 && t.back() == '/') t.pop_back();
            darwin::DarwinStat st{};
            if (t.empty() || darwin_stat(t.c_str(), &st) != 0 || (st.st_mode & 0170000) != 0040000) return nullptr;
            static std::mutex s_mtx;
            static std::unordered_map<std::string, DiskBundleObj*> s_bundles;  // one per folder, kept for the run (as macOS)
            std::lock_guard lock(s_mtx);
            if (auto it = s_bundles.find(t); it != s_bundles.end()) return it->second;
            auto* o = static_cast<DiskBundleObj*>(objc::alloc_object(s_disk_bundle, sizeof(DiskBundleObj)));
            new (&o->path) std::string(t);
            const bool mac = darwin_stat((t + "/Contents").c_str(), &st) == 0 && (st.st_mode & 0170000) == 0040000;
            new (&o->contents) std::string(mac ? t + "/Contents" : t);
            new (&o->info) std::unordered_map<std::string, std::string>(
                plist_top_strings(read_file_bytes(darwin::remap_darwin_path((o->contents + "/Info.plist").c_str()))));
            o->info_dict = nullptr;
            const auto value = [o](const char* k) { auto it = o->info.find(k); return it == o->info.end() ? std::string() : it->second; };
            MLR_LOGI(kTag, "+[NSBundle bundleWithPath:'%s']: a bundle on the disk, Info.plist %zu string keys "
                     "(CFBundleIdentifier '%s', CFBundleVersion '%s', CFBundleShortVersionString '%s'); its code is not loaded",
                     t.c_str(), o->info.size(), value("CFBundleIdentifier").c_str(), value("CFBundleVersion").c_str(),
                     value("CFBundleShortVersionString").c_str());
            s_bundles.emplace(t, o);
            return o;
        };
        CM(b, "bundleWithPath:", +[](ObjcClass* c, SEL, void* p) -> void* {
            // The game's own bundle, a system framework the runtime provides, or another bundle on the disk.
            const std::string t = cf_string_utf8(p);
            if (t == g_bundle_dir || t == g_bundle_dir + "/") return fw_msg(c, "mainBundle");
            if (void* fw = framework_bundle(t)) return fw;
            if (t.rfind("/System/Library/Frameworks/", 0) == 0) return nullptr;  // logged by framework_bundle
            if (void* db = disk_bundle(t)) return db;
            MLR_LOGW(kTag, "+[NSBundle bundleWithPath:'%s']: no such folder, nil", t.c_str());
            return nullptr;
        });
        CM(b, "bundleWithURL:", +[](ObjcClass* c, SEL, CFStringObj* u) -> void* {
            std::string t = u ? u->utf8 : std::string();
            if (t.rfind("file://", 0) == 0) t.erase(0, 7);
            if (t == g_bundle_dir || t == g_bundle_dir + "/") return fw_msg(c, "mainBundle");
            if (void* fw = framework_bundle(t)) return fw;
            if (t.rfind("/System/Library/Frameworks/", 0) == 0) return nullptr;
            if (void* db = disk_bundle(t)) return db;
            MLR_LOGW(kTag, "+[NSBundle bundleWithURL:'%s']: no such folder, nil", t.c_str());
            return nullptr;
        });
        // [[NSBundle alloc] initWithPath:]: the same bundle (retained), the allocated object given back.
        M(b, "initWithPath:", +[](ObjcObject* self, SEL, void* p) -> void* {
            void* r = fw_msg(objc::lookup_class("NSBundle"), "bundleWithPath:", p);
            if (self) objc::release_object(self);
            if (r) objc::retain_object(static_cast<ObjcObject*>(r));
            return r;
        });
        M(b, "initWithURL:", +[](ObjcObject* self, SEL, void* u) -> void* {
            void* r = fw_msg(objc::lookup_class("NSBundle"), "bundleWithURL:", u);
            if (self) objc::release_object(self);
            if (r) objc::retain_object(static_cast<ObjcObject*>(r));
            return r;
        });
        {
            ObjcClass* db = s_disk_bundle;
            M(db, "bundlePath", +[](DiskBundleObj* self, SEL) -> void* { return make_nsstring(self->path); });
            M(db, "resourcePath", +[](DiskBundleObj* self, SEL) -> void* {
                return make_nsstring(self->contents == self->path ? self->path : self->contents + "/Resources");
            });
            M(db, "builtInPlugInsPath", +[](DiskBundleObj* self, SEL) -> void* { return make_nsstring(self->contents + "/PlugIns"); });
            M(db, "executablePath", +[](DiskBundleObj* self, SEL) -> void* {
                auto it = self->info.find("CFBundleExecutable");
                if (it == self->info.end() || it->second.empty()) return nullptr;
                return make_nsstring(self->contents == self->path ? self->path + "/" + it->second
                                                                  : self->contents + "/MacOS/" + it->second);
            });
            M(db, "bundleIdentifier", +[](DiskBundleObj* self, SEL) -> void* {
                auto it = self->info.find("CFBundleIdentifier");
                return it == self->info.end() ? nullptr : make_nsstring(it->second);
            });
            M(db, "objectForInfoDictionaryKey:", +[](DiskBundleObj* self, SEL, void* key) -> void* {
                auto it = key ? self->info.find(cf_string_utf8(key)) : self->info.end();
                return it == self->info.end() ? nullptr : make_nsstring(it->second);
            });
            for (const char* sel : {"infoDictionary", "localizedInfoDictionary"}) {
                M(db, sel, +[](DiskBundleObj* self, SEL) -> void* {
                    static std::mutex s_mtx;
                    std::lock_guard lock(s_mtx);
                    if (!self->info_dict) {
                        auto* d = new_dict();
                        for (const auto& [k, v] : self->info) d->kv[k] = make_nsstring(v);
                        self->info_dict = d;
                    }
                    return self->info_dict;
                });
            }
            // A file of its resources (or of a folder in them), nil when it is not there.
            static void* (*const resource)(DiskBundleObj*, void*, void*, void*) =
                +[](DiskBundleObj* self, void* name, void* type, void* sub) -> void* {
                    std::string file = name ? cf_string_utf8(name) : std::string();
                    const std::string ext = type ? cf_string_utf8(type) : std::string();
                    if (!ext.empty()) file += (ext[0] == '.' ? "" : ".") + ext;
                    std::string dir = self->contents == self->path ? self->path : self->contents + "/Resources";
                    if (sub && !cf_string_utf8(sub).empty()) dir += "/" + cf_string_utf8(sub);
                    const std::string path = dir + "/" + file;
                    darwin::DarwinStat st{};
                    return (!file.empty() && darwin_stat(path.c_str(), &st) == 0) ? make_nsstring(path) : nullptr;
                };
            M(db, "pathForResource:ofType:", +[](DiskBundleObj* self, SEL, void* n, void* t) -> void* { return resource(self, n, t, nullptr); });
            M(db, "pathForResource:ofType:inDirectory:",
              +[](DiskBundleObj* self, SEL, void* n, void* t, void* d) -> void* { return resource(self, n, t, d); });
            M(db, "URLForResource:withExtension:", +[](DiskBundleObj* self, SEL, void* n, void* t) -> void* {
                void* p = resource(self, n, t, nullptr);
                return p ? nsurl_fileURLWithPath(g_cls_nsurl, nullptr, p) : nullptr;
            });
            // Its code is not loaded through NSBundle: the runtime maps a game's images only through dlopen.
            for (const char* sel : {"load", "loadAndReturnError:", "preflightAndReturnError:"}) {
                M(db, sel, +[](DiskBundleObj* self, SEL) -> bool {
                    MLR_LOGW(kTag, "-[NSBundle load] of %s: code of another bundle is not loaded through NSBundle (NO)",
                             self->path.c_str());
                    return false;
                });
            }
            M(db, "isLoaded", +[](DiskBundleObj*, SEL) -> bool { return false; });
            M(db, "unload", +[](DiskBundleObj*, SEL) -> bool { return false; });
            M(db, "principalClass", +[](DiskBundleObj*, SEL) -> void* { return nullptr; });
        }
        ObjcClass* fb = s_fw_bundle;
        for (const char* sel : {"load", "isLoaded", "preflightAndReturnError:", "loadAndReturnError:"}) {
            M(fb, sel, +[](FrameworkBundleObj*, SEL) -> bool { return true; });
        }
        M(fb, "unload", +[](FrameworkBundleObj*, SEL) -> bool { return false; });
        M(fb, "bundlePath", +[](FrameworkBundleObj* self, SEL) -> void* { return make_nsstring(self->path); });
        M(fb, "resourcePath", +[](FrameworkBundleObj* self, SEL) -> void* {
            return make_nsstring(self->path + "/Versions/A/Resources");
        });
        M(fb, "executablePath", +[](FrameworkBundleObj* self, SEL) -> void* {
            return make_nsstring(self->path + "/Versions/A/" + self->name);
        });
        M(fb, "bundleIdentifier", +[](FrameworkBundleObj* self, SEL) -> void* {
            return make_nsstring("com.apple." + self->name);
        });
        M(fb, "principalClass", +[](FrameworkBundleObj*, SEL) -> void* { return nullptr; });
        M(fb, "classNamed:", +[](FrameworkBundleObj*, SEL, void* n) -> void* {
            return n ? objc::lookup_class(cf_string_utf8(n).c_str()) : nullptr;
        });
        M(fb, "infoDictionary", +[](FrameworkBundleObj*, SEL) -> void* { return new_dict(); });
        M(fb, "objectForInfoDictionaryKey:", +[](FrameworkBundleObj* self, SEL, void* key) -> void* {
            const std::string k = key ? cf_string_utf8(key) : std::string();
            if (k == "CFBundleIdentifier") return make_nsstring("com.apple." + self->name);
            if (k == "CFBundleName" || k == "CFBundleExecutable") return make_nsstring(self->name);
            MLR_LOGW(kTag, "-[NSBundle(%s) objectForInfoDictionaryKey:'%s']: nil", self->name.c_str(), k.c_str());
            return nullptr;
        });
        for (const char* sel : {"pathForResource:ofType:", "URLForResource:withExtension:"}) {
            M(fb, sel, +[](FrameworkBundleObj* self, SEL, void* n, void* t) -> void* {
                MLR_LOGW(kTag, "NSBundle(%s): resource '%s.%s' asked: system framework resources are not here (nil)",
                         self->name.c_str(), n ? cf_string_utf8(n).c_str() : "", t ? cf_string_utf8(t).c_str() : "");
                return nullptr;
            });
        }
    }

    // --- NSLocale (CoreFoundation) -------------------------------------------------------------------------------
    ObjcClass* loc = cls_or_new("NSLocale", nsobj);
    CM(loc, "currentLocale", +[](ObjcClass* c, SEL) -> void* {
        static ObjcObject* s_loc = objc::alloc_object(c, sizeof(ObjcObject));
        return s_loc;
    });
    CM(loc, "systemLocale", +[](ObjcClass* c, SEL) -> void* { return fw_msg(c, "currentLocale"); });
    CM(loc, "autoupdatingCurrentLocale", +[](ObjcClass* c, SEL) -> void* { return fw_msg(c, "currentLocale"); });
    CM(loc, "localeWithLocaleIdentifier:", +[](ObjcClass* c, SEL, void*) -> void* { return fw_msg(c, "currentLocale"); });
    // The phone's language and region (darwin::system_locale: the launcher's MACHLATOR_LOCALE).
    CM(loc, "preferredLanguages", +[](ObjcClass*, SEL) -> void* {
        auto* r = new_array();
        r->items.push_back(make_nsstring(darwin::system_locale().tag));
        return r;
    });
    M(loc, "localeIdentifier", +[](void*, SEL) -> void* { return make_nsstring(darwin::system_locale().identifier); });
    M(loc, "languageCode", +[](void*, SEL) -> void* { return make_nsstring(darwin::system_locale().language); });
    M(loc, "countryCode", +[](void*, SEL) -> void* { return make_nsstring(darwin::system_locale().country); });
    // languageIdentifier (macOS 13+): the language with its script / region parts, BCP 47 ("en-US"). Control asks it.
    M(loc, "languageIdentifier", +[](void*, SEL) -> void* {
        const auto& l = darwin::system_locale();
        return make_nsstring(l.country.empty() ? l.language : l.language + "-" + l.country);
    });
    M(loc, "regionCode", +[](void*, SEL) -> void* { return make_nsstring(darwin::system_locale().country); });
    M(loc, "currencyCode", +[](void*, SEL) -> void* { return make_nsstring(darwin::system_locale().currency); });
    M(loc, "currencySymbol", +[](void*, SEL) -> void* { return make_nsstring(darwin::system_locale().currency_symbol); });
    M(loc, "decimalSeparator", +[](void*, SEL) -> void* { return make_nsstring(darwin::system_locale().decimal_separator); });
    M(loc, "groupingSeparator", +[](void*, SEL) -> void* { return make_nsstring(darwin::system_locale().grouping_separator); });
    M(loc, "usesMetricSystem", +[](void*, SEL) -> bool { return darwin::system_locale().metric; });
    M(loc, "objectForKey:", +[](void*, SEL, void* key) -> void* {
        const std::string k = cf_string_utf8(key);
        const darwin::SystemLocale& l = darwin::system_locale();
        if (k == "kCFLocaleLanguageCodeKey" || k == "languageCode") return make_nsstring(l.language);
        if (k == "kCFLocaleCountryCodeKey" || k == "countryCode") return make_nsstring(l.country);
        if (k == "currency") return make_nsstring(l.currency);
        if (k == "currencySymbol") return make_nsstring(l.currency_symbol);
        if (k == "decimal") return make_nsstring(l.decimal_separator);
        if (k == "grouping") return make_nsstring(l.grouping_separator);
        if (k == "locale:identifier" || k == "kCFLocaleIdentifierKey") return make_nsstring(l.identifier);
        MLR_LOGW(kTag, "-[NSLocale objectForKey:'%s']: nil", k.c_str());
        return nullptr;
    });

    // --- NSTimeZone / NSCalendar / NSDateFormatter / NSUUID --------------------------------------------------------
    ObjcClass* tz = cls_or_new("NSTimeZone", nsobj);
    CM(tz, "localTimeZone", +[](ObjcClass* c, SEL) -> void* {
        static ObjcObject* s_tz = objc::alloc_object(c, sizeof(ObjcObject));
        return s_tz;
    });
    CM(tz, "systemTimeZone", +[](ObjcClass* c, SEL) -> void* { return fw_msg(c, "localTimeZone"); });
    M(tz, "secondsFromGMT", +[](void*, SEL) -> int64_t {
        const std::time_t now = std::time(nullptr);
        std::tm tm{};
        localtime_r(&now, &tm);
        return static_cast<int64_t>(tm.tm_gmtoff);
    });
    M(tz, "isDaylightSavingTime", +[](void*, SEL) -> bool {
        const std::time_t now = std::time(nullptr);
        std::tm tm{};
        localtime_r(&now, &tm);
        return tm.tm_isdst > 0;
    });

    ObjcClass* cal = cls_or_new("NSCalendar", nsobj);
    CM(cal, "currentCalendar", +[](ObjcClass* c, SEL) -> void* {
        static ObjcObject* s_cal = objc::alloc_object(c, sizeof(ObjcObject));
        return s_cal;
    });
    M(cal, "timeZone", +[](void*, SEL) -> void* {
        return fw_msg(objc::lookup_class("NSTimeZone"), "localTimeZone");
    });

    {
        struct UUIDObj : ObjcObject { uint8_t bytes[16]{}; };
        ObjcClass* uu = objc::lookup_class("NSUUID");
        if (uu) {
            uu->instance_size = std::max<size_t>(uu->instance_size, sizeof(UUIDObj));
            static void (*const fill_v4)(UUIDObj*) = +[](UUIDObj* u) {
                arc4random_buf(u->bytes, 16);
                u->bytes[6] = static_cast<uint8_t>((u->bytes[6] & 0x0F) | 0x40);
                u->bytes[8] = static_cast<uint8_t>((u->bytes[8] & 0x3F) | 0x80);
            };
            M(uu, "init", +[](UUIDObj* u, SEL) -> void* {
                if (!u) return nullptr;
                fill_v4(u);
                return u;
            });
            M(uu, "initWithUUIDBytes:", +[](UUIDObj* u, SEL, const uint8_t* b) -> void* {
                if (!u) return nullptr;
                if (b) std::memcpy(u->bytes, b, 16);
                return u;
            });
            CM(uu, "UUID", +[](ObjcClass* c, SEL) -> void* {
                auto* u = static_cast<UUIDObj*>(objc::alloc_object(c, sizeof(UUIDObj)));
                fill_v4(u);
                return objc::autorelease_object(u);
            });
            M(uu, "getUUIDBytes:", +[](UUIDObj* u, SEL, uint8_t* out) {
                if (u && out) std::memcpy(out, u->bytes, 16);
            });
            M(uu, "UUIDString", +[](UUIDObj* u, SEL) -> void* {
                if (!u) return nullptr;
                char s[40];
                const auto* b = u->bytes;
                std::snprintf(s, sizeof(s), "%02X%02X%02X%02X-%02X%02X-%02X%02X-%02X%02X-%02X%02X%02X%02X%02X%02X",
                              b[0], b[1], b[2], b[3], b[4], b[5], b[6], b[7],
                              b[8], b[9], b[10], b[11], b[12], b[13], b[14], b[15]);
                return objc::autorelease_object(make_nsstring(s));
            });
        }
    }

    ObjcClass* df = cls_or_new("NSDateFormatter", nsobj);
    CM(df, "dateFormatFromTemplate:options:locale:", +[](ObjcClass*, SEL, void* tmpl, uint64_t, void*) -> void* {
        const std::string t = cf_string_utf8(tmpl);
        return objc::autorelease_object(make_nsstring(t.empty() ? "yyyy-MM-dd HH:mm:ss" : t));
    });
    M(df, "setDateStyle:", +[](void*, SEL, int64_t) {});
    M(df, "setTimeStyle:", +[](void*, SEL, int64_t) {});
    M(df, "setDateFormat:", +[](void*, SEL, void*) {});
    M(df, "setLocale:", +[](void*, SEL, void*) {});
    M(df, "setTimeZone:", +[](void*, SEL, void*) {});
    M(df, "stringFromDate:", +[](void*, SEL, void*) -> void* {
        const std::time_t now = std::time(nullptr);
        std::tm tm{};
        localtime_r(&now, &tm);
        char buf[32];
        std::snprintf(buf, sizeof(buf), "%04d-%02d-%02d %02d:%02d:%02d",
                      tm.tm_year + 1900, tm.tm_mon + 1, tm.tm_mday, tm.tm_hour, tm.tm_min, tm.tm_sec);
        return objc::autorelease_object(make_nsstring(buf));
    });

    // --- NSUserDefaults --------------------------------------------------------------------------------------------
    ObjcClass* ud = cls_or_new("NSUserDefaults", nsobj);
    CM(ud, "standardUserDefaults", +[](ObjcClass* c, SEL) -> void* {
        static ObjcObject* s_ud = objc::alloc_object(c, sizeof(ObjcObject));
        return s_ud;
    });
    static auto ud_get = [](void* key) -> void* { return key ? defaults_get(cf_string_utf8(key)) : nullptr; };

    M(ud, "objectForKey:", +[](void*, SEL, void* k) -> void* { return ud_get(k); });
    // Key-value coding on the defaults is objectForKey: (Unity's player reads a default with -valueForKey:).
    M(ud, "valueForKey:", +[](void*, SEL, void* k) -> void* { return k ? ud_get(k) : nullptr; });
    M(ud, "stringForKey:", +[](void*, SEL, void* k) -> void* { void* v = ud_get(k); return cf_is_string(v) ? v : nullptr; });
    M(ud, "boolForKey:", +[](void*, SEL, void* k) -> bool {
        CfNumberValue v;
        return cf_number_value(ud_get(k), &v) && (v.is_float ? v.f != 0 : v.i != 0);
    });
    M(ud, "integerForKey:", +[](void*, SEL, void* k) -> int64_t {
        CfNumberValue v;
        return cf_number_value(ud_get(k), &v) ? (v.is_float ? int64_t(v.f) : v.i) : 0;
    });
    M(ud, "setObject:forKey:", +[](void*, SEL, void* v, void* k) {
        if (k) defaults_put(cf_string_utf8(k), v ? pref_keep(v) : nullptr);

    });
    M(ud, "setBool:forKey:", +[](void*, SEL, bool v, void* k) {
        defaults_put(cf_string_utf8(k), pref_keep(v ? g_cf_boolean_true_ptr : g_cf_boolean_false_ptr));

    });
    M(ud, "setInteger:forKey:", +[](void*, SEL, int64_t v, void* k) {
        defaults_put(cf_string_utf8(k), new_number(v, double(v), false));

    });
    M(ud, "removeObjectForKey:", +[](void*, SEL, void* k) {
        if (k) defaults_put(cf_string_utf8(k), nullptr);

    });
    M(ud, "registerDefaults:", +[](void*, SEL, CFDictObj* dict) {
        if (!dict || cf_kind_of(dict) != CfKind::kDictionary) return;
        std::lock_guard lock(g_defaults_mtx);
        for (auto& [k, v] : dict->kv) {
            if (v && !g_registered_defaults.count(k)) g_registered_defaults.emplace(k, pref_keep(v));
        }
    });
    M(ud, "synchronize", +[](void*, SEL) -> bool { return defaults_save(); });
    // Unity's PlayerPrefs (UnityPlayer.dylib: setFloat:forKey:, dictionaryRepresentation for HasKey / DeleteAll).
    M(ud, "setFloat:forKey:", +[](void*, SEL, float v, void* k) {
        defaults_put(cf_string_utf8(k), new_number(int64_t(v), double(v), true));

    });
    M(ud, "setDouble:forKey:", +[](void*, SEL, double v, void* k) {
        defaults_put(cf_string_utf8(k), new_number(int64_t(v), v, true));

    });
    M(ud, "floatForKey:", +[](void*, SEL, void* k) -> float {
        CfNumberValue v;
        return cf_number_value(ud_get(k), &v) ? static_cast<float>(v.is_float ? v.f : double(v.i)) : 0.0f;
    });
    M(ud, "doubleForKey:", +[](void*, SEL, void* k) -> double {
        CfNumberValue v;
        return cf_number_value(ud_get(k), &v) ? (v.is_float ? v.f : double(v.i)) : 0.0;
    });
    M(ud, "dictionaryRepresentation", +[](void*, SEL) -> void* {
        CFDictObj* d = new_dict();
        std::lock_guard lock(g_defaults_mtx);
        defaults_load_locked();
        d->kv = g_defaults;
        for (const auto& [k, v] : g_registered_defaults) d->kv.emplace(k, v);
        return make_owning_dict(d);
    });

    // --- NSNull: one object, +null (Unity's player imports the class; it was a placeholder that answered nil) ------
    {
        ObjcClass* nn = cls_or_new("NSNull", nsobj);
        CM(nn, "null", +[](ObjcClass* c, SEL) -> void* {
            static ObjcObject* s_null = objc::alloc_object(c, sizeof(ObjcObject));
            return s_null;
        });
        M(nn, "isEqual:", +[](void* self, SEL, void* other) -> bool { return self == other; });
        M(nn, "description", +[](void*, SEL) -> void* { return make_nsstring("<null>"); });
    }

    // --- NSCondition / NSLock ------------------------------------------------------------------------------------
    for (const char* name : {"NSCondition", "NSLock"}) {
        ObjcClass* c = cls_or_new(name, nsobj);
        // The game takes and gives back the lock in two calls of its own: nothing for the lock analysis to pair up.
        M(c, "lock", +[](void* self, SEL) MLR_NO_THREAD_SAFETY_ANALYSIS { cond_of(self).m.lock(); });
        M(c, "unlock", +[](void* self, SEL) MLR_NO_THREAD_SAFETY_ANALYSIS { cond_of(self).m.unlock(); });
        M(c, "tryLock", +[](void* self, SEL) -> bool { return cond_of(self).m.try_lock(); });
    }
    {
        ObjcClass* c = cls_or_new("NSRecursiveLock", nsobj);
        M(c, "lock", +[](void* self, SEL) { cond_of(self).rm.lock(); });
        M(c, "unlock", +[](void* self, SEL) { cond_of(self).rm.unlock(); });
        M(c, "tryLock", +[](void* self, SEL) -> bool { return cond_of(self).rm.try_lock(); });
    }
    if (ObjcClass* c = objc::lookup_class("NSCondition")) {
        M(c, "wait", +[](void* self, SEL) {
            CondInfo& ci = cond_of(self);
            std::unique_lock<std::mutex> lk(ci.m, std::adopt_lock);
            ci.cv.wait(lk);
            lk.release();
        });
        M(c, "waitUntilDate:", +[](void* self, SEL, void* date) -> bool {
            double sec = date ? static_cast<NSDateObj*>(date)->abs_time - reference_date_now() : 0.0;

            sec = std::clamp(sec, 0.0, 3600.0 * 24);
            CondInfo& ci = cond_of(self);
            std::unique_lock<std::mutex> lk(ci.m, std::adopt_lock);
            const bool signaled = ci.cv.wait_for(lk, std::chrono::duration<double>(sec)) == std::cv_status::no_timeout;
            lk.release();
            return signaled;
        });
        M(c, "signal", +[](void* self, SEL) { cond_of(self).cv.notify_one(); });
        M(c, "broadcast", +[](void* self, SEL) { cond_of(self).cv.notify_all(); });
    }

    // --- Palworld (UE 5, 0.1.64 logs 170157 / 170241): selectors met at start ----------------------------------------
    // +[NSThread isMultiThreaded]: the game has started threads long before anyone asks.
    CM(cls_or_new("NSThread", nsobj), "isMultiThreaded", +[](ObjcClass*, SEL) -> bool { return true; });
    // -[NSURL getResourceValue:forKey:error:] (FMacPlatformApplicationMisc::PreInit; an NSURL is an NSString here): no
    // resource values are known, answered as Foundation does for a key it cannot read: NO, value nil.
    M(g_cls_nsstring, "getResourceValue:forKey:error:", +[](void*, SEL, void** value, void* key, void** error) -> bool {
        if (value) *value = nullptr;
        if (error) *error = nullptr;
        static std::atomic<uint32_t> s_log{0};
        if (s_log.fetch_add(1, std::memory_order_relaxed) < 4) {
            MLR_LOGI(kTag, "NSURL getResourceValue:forKey: %s -> NO (resource values are not provided)",
                     cf_string_utf8(key).c_str());
        }
        return false;
    });
    // The menu bar (FMacMenu / FCocoaMenu, Control's app.dylib builds the application menu with
    // -initWithTitle:action:keyEquivalent: and -addItem: on -[NSApp mainMenu]). Android shows no menu bar, but the
    // objects are real: an item keeps its title, action, target, key equivalent, tag, state and submenu, a menu its
    // items in order, and the game reads back what it set. Nothing sends an item's action (no menu is shown).
    {
        struct MenuItem {
            void* title = nullptr;
            SEL action = nullptr;
            void* target = nullptr;
            void* key = nullptr;
            uint64_t key_mask = 1u << 20;  // NSEventModifierFlagCommand, AppKit's default
            int64_t tag = 0;
            int64_t state = 0;
            bool enabled = true;
            bool hidden = false;
            void* submenu = nullptr;
            void* represented = nullptr;
            void* menu = nullptr;  // the menu it was added to
        };
        struct Menu {
            void* title = nullptr;
            std::vector<void*> items;
            bool autoenables = true;
        };
        // Recursive: the last release of an item or a submenu runs its destructor, which takes the lock again (until 0.3.8
        // that was a deadlock of the main thread).
        static std::recursive_mutex s_menu_mtx;
        static std::unordered_map<const void*, MenuItem> s_items;
        static std::unordered_map<const void*, Menu> s_menus;
        static auto own = +[](void* o) -> void* {  // retained while the item / menu keeps it
            if (o) objc::retain_object(static_cast<ObjcObject*>(o));
            return o;
        };
        static auto drop = +[](void* o) {
            if (o) objc::release_object(static_cast<ObjcObject*>(o));
        };
        static auto set_field = +[](void*& field, void* v) {
            if (field == v) return;
            own(v);
            drop(field);
            field = v;
        };
        ObjcClass* mi = cls_or_new("NSMenuItem", nsobj);
        static auto item_dtor = +[](ObjcObject* o) {
            std::lock_guard l(s_menu_mtx);
            auto it = s_items.find(o);
            if (it == s_items.end()) return;
            for (void* f : {it->second.title, it->second.key, it->second.submenu, it->second.represented}) drop(f);
            s_items.erase(it);
        };
        M(mi, "initWithTitle:action:keyEquivalent:", +[](ObjcObject* self, SEL, void* title, SEL action, void* key) -> void* {
            if (!self) return nullptr;
            std::lock_guard l(s_menu_mtx);
            MenuItem& m = s_items[self];
            set_field(m.title, title);
            m.action = action;
            set_field(m.key, key);
            objc::set_object_dtor(self, item_dtor);
            return self;
        });
        M(mi, "init", +[](ObjcObject* self, SEL) -> void* {
            if (!self) return nullptr;
            std::lock_guard l(s_menu_mtx);
            s_items[self];
            objc::set_object_dtor(self, item_dtor);
            return self;
        });
        CM(mi, "separatorItem", +[](ObjcClass* c, SEL) -> void* {
            static ObjcObject* const s_sep = [c] {
                ObjcObject* o = objc::alloc_object(c, sizeof(ObjcObject));
                std::lock_guard l(s_menu_mtx);
                s_items[o].enabled = false;
                return o;
            }();
            return s_sep;
        });
        M(mi, "isSeparatorItem", +[](ObjcObject* self, SEL) -> bool {
            static void* const s_sep = objc::mlr_objc_msgSend(objc::lookup_class("NSMenuItem"), objc::register_selector("separatorItem"));
            return self == s_sep;
        });
#define MLR_MI_OBJ(getter, setter, field)                                                                         \
        M(mi, getter, +[](ObjcObject* self, SEL) -> void* {                                                      \
            std::lock_guard l(s_menu_mtx);                                                                         \
            auto it = s_items.find(self);                                                                          \
            return it != s_items.end() ? it->second.field : nullptr;                                               \
        });                                                                                                        \
        M(mi, setter, +[](ObjcObject* self, SEL, void* v) {                                                      \
            std::lock_guard l(s_menu_mtx);                                                                         \
            set_field(s_items[self].field, v);                                                                     \
        });
        MLR_MI_OBJ("title", "setTitle:", title)
        MLR_MI_OBJ("keyEquivalent", "setKeyEquivalent:", key)
        MLR_MI_OBJ("submenu", "setSubmenu:", submenu)
        MLR_MI_OBJ("representedObject", "setRepresentedObject:", represented)
#undef MLR_MI_OBJ
        M(mi, "target", +[](ObjcObject* self, SEL) -> void* {  // weak in AppKit: not retained
            std::lock_guard l(s_menu_mtx);
            auto it = s_items.find(self);
            return it != s_items.end() ? it->second.target : nullptr;
        });
        M(mi, "setTarget:", +[](ObjcObject* self, SEL, void* t) { std::lock_guard l(s_menu_mtx); s_items[self].target = t; });
        M(mi, "action", +[](ObjcObject* self, SEL) -> SEL {
            std::lock_guard l(s_menu_mtx);
            auto it = s_items.find(self);
            return it != s_items.end() ? it->second.action : nullptr;
        });
        M(mi, "setAction:", +[](ObjcObject* self, SEL, SEL a) { std::lock_guard l(s_menu_mtx); s_items[self].action = a; });
        M(mi, "tag", +[](ObjcObject* self, SEL) -> int64_t {
            std::lock_guard l(s_menu_mtx);
            auto it = s_items.find(self);
            return it != s_items.end() ? it->second.tag : 0;
        });
        M(mi, "setTag:", +[](ObjcObject* self, SEL, int64_t v) { std::lock_guard l(s_menu_mtx); s_items[self].tag = v; });
        M(mi, "state", +[](ObjcObject* self, SEL) -> int64_t {
            std::lock_guard l(s_menu_mtx);
            auto it = s_items.find(self);
            return it != s_items.end() ? it->second.state : 0;
        });
        M(mi, "setState:", +[](ObjcObject* self, SEL, int64_t v) { std::lock_guard l(s_menu_mtx); s_items[self].state = v; });
        M(mi, "isEnabled", +[](ObjcObject* self, SEL) -> bool {
            std::lock_guard l(s_menu_mtx);
            auto it = s_items.find(self);
            return it == s_items.end() || it->second.enabled;
        });
        M(mi, "setEnabled:", +[](ObjcObject* self, SEL, bool v) { std::lock_guard l(s_menu_mtx); s_items[self].enabled = v; });
        M(mi, "isHidden", +[](ObjcObject* self, SEL) -> bool {
            std::lock_guard l(s_menu_mtx);
            auto it = s_items.find(self);
            return it != s_items.end() && it->second.hidden;
        });
        M(mi, "setHidden:", +[](ObjcObject* self, SEL, bool v) { std::lock_guard l(s_menu_mtx); s_items[self].hidden = v; });
        M(mi, "keyEquivalentModifierMask", +[](ObjcObject* self, SEL) -> uint64_t {
            std::lock_guard l(s_menu_mtx);
            auto it = s_items.find(self);
            return it != s_items.end() ? it->second.key_mask : (1u << 20);
        });
        M(mi, "setKeyEquivalentModifierMask:", +[](ObjcObject* self, SEL, uint64_t v) { std::lock_guard l(s_menu_mtx); s_items[self].key_mask = v; });
        M(mi, "menu", +[](ObjcObject* self, SEL) -> void* {
            std::lock_guard l(s_menu_mtx);
            auto it = s_items.find(self);
            return it != s_items.end() ? it->second.menu : nullptr;
        });
        M(mi, "hasSubmenu", +[](ObjcObject* self, SEL) -> bool {
            std::lock_guard l(s_menu_mtx);
            auto it = s_items.find(self);
            return it != s_items.end() && it->second.submenu;
        });

        ObjcClass* menu = cls_or_new("NSMenu", nsobj);
        static auto menu_dtor = +[](ObjcObject* o) {
            std::lock_guard l(s_menu_mtx);
            auto it = s_menus.find(o);
            if (it == s_menus.end()) return;
            drop(it->second.title);
            for (void* item : it->second.items) {
                if (auto mi_it = s_items.find(item); mi_it != s_items.end() && mi_it->second.menu == o) mi_it->second.menu = nullptr;
                drop(item);
            }
            s_menus.erase(it);
        };
        static auto menu_init = +[](ObjcObject* self, void* title) -> void* {
            if (!self) return nullptr;
            std::lock_guard l(s_menu_mtx);
            set_field(s_menus[self].title, title);
            objc::set_object_dtor(self, menu_dtor);
            return self;
        };
        M(menu, "initWithTitle:", +[](ObjcObject* self, SEL, void* t) -> void* { return menu_init(self, t); });
        M(menu, "init", +[](ObjcObject* self, SEL) -> void* { return menu_init(self, nullptr); });
        M(menu, "title", +[](ObjcObject* self, SEL) -> void* {
            std::lock_guard l(s_menu_mtx);
            auto it = s_menus.find(self);
            return it != s_menus.end() ? it->second.title : nullptr;
        });
        M(menu, "setTitle:", +[](ObjcObject* self, SEL, void* t) { std::lock_guard l(s_menu_mtx); set_field(s_menus[self].title, t); });
        static auto insert_item = +[](ObjcObject* self, void* item, int64_t index) {
            if (!self || !item) return;
            std::lock_guard l(s_menu_mtx);
            auto& items = s_menus[self].items;
            if (index < 0 || static_cast<size_t>(index) > items.size()) index = static_cast<int64_t>(items.size());
            items.insert(items.begin() + index, own(item));
            s_items[item].menu = self;
        };
        M(menu, "addItem:", +[](ObjcObject* self, SEL, void* item) { insert_item(self, item, -1); });
        M(menu, "insertItem:atIndex:", +[](ObjcObject* self, SEL, void* item, int64_t i) { insert_item(self, item, i); });
        M(menu, "addItemWithTitle:action:keyEquivalent:", +[](ObjcObject* self, SEL, void* title, SEL action, void* key) -> void* {
            ObjcClass* c = objc::lookup_class("NSMenuItem");
            void* item = reinterpret_cast<void* (*)(void*, SEL, void*, SEL, void*)>(&objc::mlr_objc_msgSend)(
                objc::alloc_object(c, sizeof(ObjcObject)), objc::register_selector("initWithTitle:action:keyEquivalent:"),
                title, action, key);
            insert_item(self, item, -1);
            objc::release_object(static_cast<ObjcObject*>(item));  // the menu keeps it; returned at +0
            return item;
        });
        M(menu, "removeItem:", +[](ObjcObject* self, SEL, void* item) {
            std::lock_guard l(s_menu_mtx);
            auto& items = s_menus[self].items;
            auto it = std::find(items.begin(), items.end(), item);
            if (it == items.end()) return;
            items.erase(it);
            s_items[item].menu = nullptr;
            drop(item);
        });
        M(menu, "removeItemAtIndex:", +[](ObjcObject* self, SEL, int64_t i) {
            std::lock_guard l(s_menu_mtx);
            auto& items = s_menus[self].items;
            if (i < 0 || static_cast<size_t>(i) >= items.size()) return;
            void* item = items[static_cast<size_t>(i)];
            items.erase(items.begin() + i);
            s_items[item].menu = nullptr;
            drop(item);
        });
        M(menu, "removeAllItems", +[](ObjcObject* self, SEL) {
            std::lock_guard l(s_menu_mtx);
            for (void* item : s_menus[self].items) {
                s_items[item].menu = nullptr;
                drop(item);
            }
            s_menus[self].items.clear();
        });
        M(menu, "numberOfItems", +[](ObjcObject* self, SEL) -> int64_t {
            std::lock_guard l(s_menu_mtx);
            auto it = s_menus.find(self);
            return it != s_menus.end() ? static_cast<int64_t>(it->second.items.size()) : 0;
        });
        M(menu, "itemAtIndex:", +[](ObjcObject* self, SEL, int64_t i) -> void* {
            std::lock_guard l(s_menu_mtx);
            auto it = s_menus.find(self);
            if (it == s_menus.end() || i < 0 || static_cast<size_t>(i) >= it->second.items.size()) return nullptr;
            return it->second.items[static_cast<size_t>(i)];
        });
        M(menu, "indexOfItem:", +[](ObjcObject* self, SEL, void* item) -> int64_t {
            std::lock_guard l(s_menu_mtx);
            auto it = s_menus.find(self);
            if (it == s_menus.end()) return -1;
            auto pos = std::find(it->second.items.begin(), it->second.items.end(), item);
            return pos == it->second.items.end() ? -1 : static_cast<int64_t>(pos - it->second.items.begin());
        });
        M(menu, "itemWithTag:", +[](ObjcObject* self, SEL, int64_t tag) -> void* {
            std::lock_guard l(s_menu_mtx);
            auto it = s_menus.find(self);
            if (it == s_menus.end()) return nullptr;
            for (void* item : it->second.items) {
                if (auto mi_it = s_items.find(item); mi_it != s_items.end() && mi_it->second.tag == tag) return item;
            }
            return nullptr;
        });
        M(menu, "itemArray", +[](ObjcObject* self, SEL) -> void* {
            std::vector<const void*> items;
            {
                std::lock_guard l(s_menu_mtx);
                auto it = s_menus.find(self);
                if (it != s_menus.end()) items.assign(it->second.items.begin(), it->second.items.end());
            }
            return cf_array_create(nullptr, items.data(), static_cast<long>(items.size()), nullptr);
        });
        M(menu, "autoenablesItems", +[](ObjcObject* self, SEL) -> bool {
            std::lock_guard l(s_menu_mtx);
            auto it = s_menus.find(self);
            return it == s_menus.end() || it->second.autoenables;
        });
        M(menu, "setAutoenablesItems:", +[](ObjcObject* self, SEL, bool v) { std::lock_guard l(s_menu_mtx); s_menus[self].autoenables = v; });
        M(menu, "setSubmenu:forItem:", +[](ObjcObject*, SEL, void* sub, void* item) {
            std::lock_guard l(s_menu_mtx);
            set_field(s_items[item].submenu, sub);
        });
        M(menu, "update", +[](ObjcObject*, SEL) {});
    }

    // NSTextField (Control's rl.dylib builds a text input dialog: +textFieldWithString:, -setEditable:, added to a
    // view). An NSView whose text and flags the game sets and reads back; Android draws no AppKit views, so the field
    // is never shown and the player cannot type into it: -stringValue stays what the game put there.
    {
        struct TextField {
            void* text = nullptr;
            void* placeholder = nullptr;
            bool editable = true, selectable = true, bezeled = true, bordered = false, draws_background = true;
            uint64_t alignment = 4;  // NSTextAlignmentNatural
            void* font = nullptr;
            void* color = nullptr;
        };
        static std::mutex s_tf_mtx;
        static std::unordered_map<const void*, TextField> s_tf;
        ObjcClass* view = objc::lookup_class("NSView");
        ObjcClass* tf = cls_or_new("NSTextField", view ? view : nsobj);
        // An NSView inside: the view's own methods (frame, superview) write its fields.
        if (view && tf->instance_size < view->instance_size) tf->instance_size = view->instance_size;
        static auto tf_dtor = +[](ObjcObject* o) {
            std::lock_guard l(s_tf_mtx);
            auto it = s_tf.find(o);
            if (it == s_tf.end()) return;
            for (void* f : {it->second.text, it->second.placeholder}) {
                if (f) objc::release_object(static_cast<ObjcObject*>(f));
            }
            s_tf.erase(it);
        };
        static auto tf_set_text = +[](void* self, void* s, bool placeholder) {
            void* copy = s ? make_nsstring(cf_string_utf8(s)) : nullptr;  // NSTextField copies the string
            std::lock_guard l(s_tf_mtx);
            void*& field = placeholder ? s_tf[self].placeholder : s_tf[self].text;
            if (field) objc::release_object(static_cast<ObjcObject*>(field));
            field = copy;
        };
        static auto tf_make = +[](ObjcClass* c, void* s, bool label) -> void* {
            ObjcObject* o = objc::alloc_object(c, std::max<size_t>(c->instance_size, sizeof(ObjcObject)));
            o = static_cast<ObjcObject*>(objc::mlr_objc_msgSend(o, objc::register_selector("init")));
            if (!o) return nullptr;
            objc::set_object_dtor(o, tf_dtor);
            tf_set_text(o, s, false);
            // Nothing draws these fields on Android, so their text goes to the log: the game's error and assert
            // dialogs (Control 0.1.78 / 0.1.84: rl.dylib -[DialogHelper addTextField:frame:] from
            // r::PlatformSpecific::showErrorDialog right before the CoherentGT crash) say there what went wrong.
            static std::atomic<int> s_logged{0};
            if (s && s_logged.fetch_add(1, std::memory_order_relaxed) < 32) {
                std::string text = cf_string_utf8(s);
                if (text.size() > 1500) text.resize(1500);
                MLR_LOGW("MLR_FW", "NSTextField %s text (not shown on Android): \"%s\"", label ? "label" : "field",
                         text.c_str());
            }
            if (label) {
                std::lock_guard l(s_tf_mtx);
                TextField& t = s_tf[o];
                t.editable = t.selectable = t.bezeled = t.draws_background = false;
            }
            return objc::autorelease_object(o);
        };
        CM(tf, "textFieldWithString:", +[](ObjcClass* c, SEL, void* s) -> void* { return tf_make(c, s, false); });
        CM(tf, "labelWithString:", +[](ObjcClass* c, SEL, void* s) -> void* { return tf_make(c, s, true); });
        CM(tf, "wrappingLabelWithString:", +[](ObjcClass* c, SEL, void* s) -> void* { return tf_make(c, s, true); });
        M(tf, "stringValue", +[](ObjcObject* self, SEL) -> void* {
            std::lock_guard l(s_tf_mtx);
            auto it = s_tf.find(self);
            if (it != s_tf.end() && it->second.text) return it->second.text;
            static void* const s_empty = make_nsstring("");
            return s_empty;
        });
        M(tf, "setStringValue:", +[](ObjcObject* self, SEL, void* s) { objc::set_object_dtor(self, tf_dtor); tf_set_text(self, s, false); });
        M(tf, "placeholderString", +[](ObjcObject* self, SEL) -> void* {
            std::lock_guard l(s_tf_mtx);
            auto it = s_tf.find(self);
            return it != s_tf.end() ? it->second.placeholder : nullptr;
        });
        M(tf, "setPlaceholderString:", +[](ObjcObject* self, SEL, void* s) { objc::set_object_dtor(self, tf_dtor); tf_set_text(self, s, true); });
#define MLR_TF_BOOL(getter, setter, field)                                                                        \
        M(tf, getter, +[](ObjcObject* self, SEL) -> bool {                                                       \
            std::lock_guard l(s_tf_mtx);                                                                           \
            auto it = s_tf.find(self);                                                                             \
            return it != s_tf.end() ? it->second.field : TextField{}.field;                                        \
        });                                                                                                        \
        M(tf, setter, +[](ObjcObject* self, SEL, bool v) {                                                       \
            objc::set_object_dtor(self, tf_dtor);                                                                  \
            std::lock_guard l(s_tf_mtx);                                                                           \
            s_tf[self].field = v;                                                                                  \
        });
        MLR_TF_BOOL("isEditable", "setEditable:", editable)
        MLR_TF_BOOL("isSelectable", "setSelectable:", selectable)
        MLR_TF_BOOL("isBezeled", "setBezeled:", bezeled)
        MLR_TF_BOOL("isBordered", "setBordered:", bordered)
        MLR_TF_BOOL("drawsBackground", "setDrawsBackground:", draws_background)
#undef MLR_TF_BOOL
        M(tf, "alignment", +[](ObjcObject* self, SEL) -> uint64_t {
            std::lock_guard l(s_tf_mtx);
            auto it = s_tf.find(self);
            return it != s_tf.end() ? it->second.alignment : 4;
        });
        M(tf, "setAlignment:", +[](ObjcObject* self, SEL, uint64_t v) {
            objc::set_object_dtor(self, tf_dtor);
            std::lock_guard l(s_tf_mtx);
            s_tf[self].alignment = v;
        });
        // Font and colour: kept as given (not retained, as the game keeps its fonts), never drawn.
        M(tf, "font", +[](ObjcObject* self, SEL) -> void* {
            std::lock_guard l(s_tf_mtx);
            auto it = s_tf.find(self);
            return it != s_tf.end() ? it->second.font : nullptr;
        });
        M(tf, "setFont:", +[](ObjcObject* self, SEL, void* f) {
            objc::set_object_dtor(self, tf_dtor);
            std::lock_guard l(s_tf_mtx);
            s_tf[self].font = f;
        });
        M(tf, "textColor", +[](ObjcObject* self, SEL) -> void* {
            std::lock_guard l(s_tf_mtx);
            auto it = s_tf.find(self);
            return it != s_tf.end() ? it->second.color : nullptr;
        });
        M(tf, "setTextColor:", +[](ObjcObject* self, SEL, void* c) {
            objc::set_object_dtor(self, tf_dtor);
            std::lock_guard l(s_tf_mtx);
            s_tf[self].color = c;
        });
        M(tf, "intValue", +[](ObjcObject* self, SEL) -> int {
            void* s = objc::mlr_objc_msgSend(self, objc::register_selector("stringValue"));
            return std::atoi(cf_string_utf8(s).c_str());
        });
        M(tf, "doubleValue", +[](ObjcObject* self, SEL) -> double {
            void* s = objc::mlr_objc_msgSend(self, objc::register_selector("stringValue"));
            return std::strtod(cf_string_utf8(s).c_str(), nullptr);
        });
        M(tf, "sizeToFit", +[](ObjcObject*, SEL) {});
        M(tf, "selectText:", +[](ObjcObject*, SEL, void*) {});
    }
    // NSMutableURLRequest: the request's fields, kept for the getters (side table; there is no network here, the
    // session that would send it fails its tasks). Palworld's HTTP module and the EOS SDK build requests at start.
    {
        struct UrlReq {
            void* url = nullptr;
            void* method = nullptr;
            void* body = nullptr;
            double timeout = 60.0;
            uint64_t cache_policy = 0;
            std::unordered_map<std::string, void*> headers;
            std::vector<void*> owned;  // every value ever set, +1 each: released with the request
        };
        static std::mutex s_mtx;
        static std::unordered_map<const void*, UrlReq> s_reqs;
        static auto kept = +[](UrlReq& r, void* o) -> void* {  // a value a getter handed out stays valid with the request
            if (!o) return nullptr;
            objc::retain_object(static_cast<ObjcObject*>(o));
            r.owned.push_back(o);
            return o;
        };
        // The entry goes when the request does: until 0.3.8 it stayed, its values leaked, and the next request made at
        // the same address began with the old one's method, body and headers.
        static auto req_of = +[](void* self) -> UrlReq& {
            objc::set_object_dtor(static_cast<ObjcObject*>(self), +[](ObjcObject* o) {
                std::vector<void*> owned;
                {
                    std::lock_guard l(s_mtx);
                    auto it = s_reqs.find(o);
                    if (it == s_reqs.end()) return;
                    owned.swap(it->second.owned);
                    s_reqs.erase(it);
                }
                for (void* v : owned) objc::release_object(static_cast<ObjcObject*>(v));
            });
            return s_reqs[self];
        };
        ObjcClass* rq = cls_or_new("NSMutableURLRequest", nsobj);
        M(rq, "setURL:", +[](void* self, SEL, void* u) { std::lock_guard l(s_mtx); auto& r = req_of(self); r.url = kept(r, u); });
        M(rq, "URL", +[](void* self, SEL) -> void* { std::lock_guard l(s_mtx); auto it = s_reqs.find(self); return it == s_reqs.end() ? nullptr : it->second.url; });
        M(rq, "setHTTPMethod:", +[](void* self, SEL, void* m) { std::lock_guard l(s_mtx); auto& r = req_of(self); r.method = kept(r, m); });
        M(rq, "HTTPMethod", +[](void* self, SEL) -> void* {
            std::lock_guard l(s_mtx);
            auto it = s_reqs.find(self);
            if (it != s_reqs.end() && it->second.method) return it->second.method;
            static void* const s_get = make_nsstring("GET");
            return s_get;
        });
        M(rq, "setHTTPBody:", +[](void* self, SEL, void* b) { std::lock_guard l(s_mtx); auto& r = req_of(self); r.body = kept(r, b); });
        M(rq, "HTTPBody", +[](void* self, SEL) -> void* { std::lock_guard l(s_mtx); auto it = s_reqs.find(self); return it == s_reqs.end() ? nullptr : it->second.body; });
        M(rq, "setTimeoutInterval:", +[](void* self, SEL, double t) { std::lock_guard l(s_mtx); req_of(self).timeout = t; });
        M(rq, "timeoutInterval", +[](void* self, SEL) -> double { std::lock_guard l(s_mtx); auto it = s_reqs.find(self); return it == s_reqs.end() ? 60.0 : it->second.timeout; });
        M(rq, "setCachePolicy:", +[](void* self, SEL, uint64_t p) { std::lock_guard l(s_mtx); req_of(self).cache_policy = p; });
        M(rq, "cachePolicy", +[](void* self, SEL) -> uint64_t { std::lock_guard l(s_mtx); auto it = s_reqs.find(self); return it == s_reqs.end() ? 0 : it->second.cache_policy; });
        // Header names are matched without regard to case, as Foundation does (the name first set is kept).
        static auto find_header = +[](std::unordered_map<std::string, void*>& h, const std::string& name) {
            for (auto it = h.begin(); it != h.end(); ++it) {
                if (net::header_name_equal(it->first, name)) return it;
            }
            return h.end();
        };
        M(rq, "setValue:forHTTPHeaderField:", +[](void* self, SEL, void* v, void* f) {
            std::lock_guard l(s_mtx);
            auto& r = req_of(self);
            auto& h = r.headers;
            const std::string name = cf_string_utf8(f);
            auto it = find_header(h, name);
            if (it != h.end()) {
                if (v) {
                    it->second = kept(r, v);
                    return;
                }
                h.erase(it);
                return;
            }
            if (v) h[name] = kept(r, v);
        });
        M(rq, "addValue:forHTTPHeaderField:", +[](void* self, SEL, void* v, void* f) {
            if (!v) return;
            std::lock_guard l(s_mtx);
            auto& r = req_of(self);
            auto& h = r.headers;
            const std::string name = cf_string_utf8(f);
            auto it = find_header(h, name);
            if (it == h.end()) {
                h[name] = kept(r, v);
            } else {
                r.owned.push_back(it->second = make_nsstring(cf_string_utf8(it->second) + "," + cf_string_utf8(v)));
            }
        });
        M(rq, "valueForHTTPHeaderField:", +[](void* self, SEL, void* f) -> void* {
            std::lock_guard l(s_mtx);
            auto it = s_reqs.find(self);
            if (it == s_reqs.end()) return nullptr;
            auto h = find_header(it->second.headers, cf_string_utf8(f));
            return h == it->second.headers.end() ? nullptr : h->second;
        });
        M(rq, "allHTTPHeaderFields", +[](void* self, SEL) -> void* {
            auto* d = new_dict();
            {
                std::lock_guard l(s_mtx);
                auto it = s_reqs.find(self);
                if (it != s_reqs.end()) d->kv = it->second.headers;
                make_owning_dict(d);
            }
            return objc::autorelease_object(d);
        });
        M(rq, "setAllHTTPHeaderFields:", +[](void* self, SEL, void* fields) {
            std::lock_guard l(s_mtx);
            auto& r = req_of(self);
            auto& h = r.headers;
            h.clear();
            if (fields && cf_kind_of(fields) == CfKind::kDictionary) {
                for (const auto& [k, v] : static_cast<CFDictObj*>(fields)->kv) {
                    if (v && cf_is_string(v)) h[k] = kept(r, v);
                }
            }
        });
        M(rq, "setHTTPBodyStream:", +[](void* self, SEL, void* s) {
            if (!s) return;
            MLR_LOGW(kTag, "NSMutableURLRequest %p: a body stream is not sent (only HTTPBody is)", self);
        });
        for (const char* sel : {"setHTTPShouldHandleCookies:", "setHTTPShouldUsePipelining:", "setAllowsCellularAccess:"}) {
            M(rq, sel, +[](void*, SEL, bool) {});
        }
        M(rq, "HTTPShouldHandleCookies", +[](void*, SEL) -> bool { return false; });
        // +requestWithURL: / -initWithURL: (and the forms with a cache policy and a timeout).
        static auto init_url = +[](void* self, void* u, uint64_t policy, double timeout) -> void* {
            if (!self) return nullptr;
            std::lock_guard l(s_mtx);
            auto& r = req_of(self);
            r.url = kept(r, u);
            r.cache_policy = policy;
            r.timeout = timeout;
            return self;
        };
        M(rq, "initWithURL:", +[](void* self, SEL, void* u) -> void* { return init_url(self, u, 0, 60.0); });
        M(rq, "initWithURL:cachePolicy:timeoutInterval:", +[](void* self, SEL, void* u, uint64_t p, double t) -> void* {
            return init_url(self, u, p, t);
        });
        CM(rq, "requestWithURL:", +[](ObjcClass* c, SEL, void* u) -> void* {
            return objc::autorelease_object(static_cast<ObjcObject*>(init_url(fw_msg(c, "alloc"), u, 0, 60.0)));
        });
        CM(rq, "requestWithURL:cachePolicy:timeoutInterval:", +[](ObjcClass* c, SEL, void* u, uint64_t p, double t) -> void* {
            return objc::autorelease_object(static_cast<ObjcObject*>(init_url(fw_msg(c, "alloc"), u, p, t)));
        });
        // NSURLRequest (the immutable class, which the EOS SDK names) is this class here: on Apple NSMutableURLRequest
        // is its subclass, so an object of ours is still -isKindOfClass: NSURLRequest.
        resolver.register_host_symbol("_OBJC_CLASS_$_NSURLRequest", rq);
        resolver.register_host_symbol("_OBJC_METACLASS_$_NSURLRequest", rq->isa);
        // -mutableCopy: a request with the same fields.
        static ObjcClass* const s_rq_cls = rq;
        M(rq, "mutableCopy", +[](void* self, SEL) -> void* {
            void* copy = fw_msg(s_rq_cls, "alloc");
            std::lock_guard l(s_mtx);
            auto it = s_reqs.find(self);
            if (copy && it != s_reqs.end()) {
                UrlReq r = it->second;
                r.owned.clear();
                for (void* o : {r.url, r.method, r.body}) kept(r, o);
                for (auto& kv : r.headers) kept(r, kv.second);
                req_of(copy) = std::move(r);
            }
            return copy;
        });
    }

    // NSURLConnection: frameworks_net.inl (register_host_net_shims), on the host's network since 0.2.20. Until then it
    // refused every connection (nil), which kept Epic Online Services from its first request (Palworld log 014642).
    // GKLocalPlayer: no Game Center here. +localPlayer is one player that is not signed in; an authenticate handler is
    // called once, on the main queue, with no view controller and an error, and an identity signature request fails
    // with that error. Why: UE's FOnlineIdentityMac::Login (Palworld) sets the handler on [GKLocalPlayer localPlayer]
    // and waits for it; with the placeholder class (nil player) the handler was never called and the login never
    // ended (0.1.67 log 174012). With the error it ends as a failed login, as on a Mac signed out of Game Center.
    {
        static ObjcClass* s_gk = cls_or_new("GKLocalPlayer", nsobj);
        static std::mutex s_gk_mtx;
        static void* s_handler = nullptr;  // the authenticate handler (a copy of the block), kept like Game Center does
        static auto gk_error = +[]() -> void* {
            auto* info = new_dict();
            info->kv["NSLocalizedDescription"] = make_nsstring("Game Center is not available on this device");
            static void* const s_domain = make_nsstring("GKErrorDomain");
            return make_error(s_domain, 6 /* GKErrorNotAuthenticated */, info);
        };
        struct GuestBlock {
            void* isa;
            int32_t flags;
            int32_t reserved;
            void* invoke;
            void* descriptor;
        };
        CM(s_gk, "localPlayer", +[](ObjcClass*, SEL) -> void* {
            static ObjcObject* s_player = objc::alloc_object(s_gk, sizeof(ObjcObject));
            return s_player;
        });
        CM(s_gk, "local", +[](ObjcClass* c, SEL) -> void* { return objc::mlr_objc_msgSend(c, objc::register_selector("localPlayer")); });
        M(s_gk, "isAuthenticated", +[](void*, SEL) -> bool { return false; });
        M(s_gk, "isUnderage", +[](void*, SEL) -> bool { return false; });
        for (const char* sel : {"alias", "displayName"}) {
            M(s_gk, sel, +[](void*, SEL) -> void* {
                static void* const s_empty = make_nsstring("");
                return s_empty;
            });
        }
        for (const char* sel : {"playerID", "gamePlayerID", "teamPlayerID"}) M(s_gk, sel, +[](void*, SEL) -> void* { return nullptr; });
        M(s_gk, "authenticateHandler", +[](void*, SEL) -> void* {
            std::lock_guard l(s_gk_mtx);
            return s_handler;
        });
        M(s_gk, "setAuthenticateHandler:", +[](void*, SEL, void* blk) {
            void* copy = blk ? darwin_Block_copy(blk) : nullptr;
            {
                std::lock_guard l(s_gk_mtx);
                if (s_handler) darwin_Block_release(s_handler);
                s_handler = copy;
            }
            if (!copy) return;
            MLR_LOGW(kTag, "GKLocalPlayer: no Game Center here, the authenticate handler gets 'not authenticated' on "
                     "the main queue");
            darwin_Block_copy(copy);  // the call's own reference
            darwin_dispatch_async_f(darwin_dispatch_main_q, copy, +[](void* b) {
                using Fn = void (*)(void*, void*, void*);
                reinterpret_cast<Fn>(static_cast<GuestBlock*>(b)->invoke)(b, nullptr, gk_error());
                darwin_Block_release(b);
            });
        });
        M(s_gk, "generateIdentityVerificationSignatureWithCompletionHandler:", +[](void*, SEL, void* blk) {
            if (!blk) return;
            void* copy = darwin_Block_copy(blk);
            darwin_dispatch_async_f(darwin_dispatch_main_q, copy, +[](void* b) {
                using Fn = void (*)(void*, void*, void*, void*, uint64_t, void*);
                reinterpret_cast<Fn>(static_cast<GuestBlock*>(b)->invoke)(b, nullptr, nullptr, nullptr, 0, gk_error());
                darwin_Block_release(b);
            });
        });
        M(s_gk, "fetchItemsForIdentityVerificationSignature:", +[](void*, SEL, void* blk) {
            if (!blk) return;
            void* copy = darwin_Block_copy(blk);
            darwin_dispatch_async_f(darwin_dispatch_main_q, copy, +[](void* b) {
                using Fn = void (*)(void*, void*, void*, void*, uint64_t, void*);
                reinterpret_cast<Fn>(static_cast<GuestBlock*>(b)->invoke)(b, nullptr, nullptr, nullptr, 0, gk_error());
                darwin_Block_release(b);
            });
        });
    }

    // GKAchievement: Game Center's achievement progress, kept on this device in <data dir>/game_center_achievements.txt
    // ("<identifier> <percent>" per line). +loadAchievementsWithCompletionHandler: gives the stored ones,
    // +reportAchievements:withCompletionHandler: raises the stored percentage (Game Center never lowers it) and writes
    // the file, +resetAchievementsWithCompletionHandler: clears it. Completion handlers run on the main queue. Control's
    // platform.dylib (AAPLGameCenterAchievements) imports the class (0.1.67 log 174258).
    {
        struct AchievementObj : ObjcObject {
            void* identifier;
            double percent;
            bool banner;
        };
        static ObjcClass* s_ach = cls_or_new("GKAchievement", nsobj, sizeof(AchievementObj));
        s_ach->instance_size = sizeof(AchievementObj);
        static std::mutex s_ach_mtx;
        static std::map<std::string, double>* s_store = nullptr;  // identifier -> percent, loaded once
        static auto store_path = +[]() { return g_docs_dir + "/game_center_achievements.txt"; };
        static auto store_locked = +[]() -> std::map<std::string, double>& {
            if (!s_store) {
                s_store = new std::map<std::string, double>();
                std::ifstream in(store_path());
                std::string id;
                double pct = 0.0;
                while (in >> id >> pct) (*s_store)[id] = std::clamp(pct, 0.0, 100.0);
            }
            return *s_store;
        };
        static auto save_locked = +[]() {
            const std::string path = store_path(), tmp = path + ".tmp";
            {
                std::ofstream out(tmp, std::ios::trunc);
                for (const auto& [id, pct] : store_locked()) out << id << ' ' << pct << '\n';
                if (!out) {
                    MLR_LOGW(kTag, "GKAchievement: cannot write %s", tmp.c_str());
                    return;
                }
            }
            std::rename(tmp.c_str(), path.c_str());
        };
        static auto make_ach = +[](const std::string& id, double pct) -> void* {
            auto* a = static_cast<AchievementObj*>(objc::alloc_object(s_ach, sizeof(AchievementObj)));
            a->identifier = make_nsstring(id);
            a->percent = pct;
            a->banner = false;
            return a;
        };
        // Calls `blk` (void (^)(NSArray* or nothing, NSError*)) on the main queue with (arg, nil).
        static auto complete = +[](void* blk, void* arg, bool with_arg) {
            if (!blk) return;
            struct Call { void* blk; void* arg; bool with_arg; };
            auto* c = new Call{darwin_Block_copy(blk), arg, with_arg};
            darwin_dispatch_async_f(darwin_dispatch_main_q, c, +[](void* p) {
                auto* call = static_cast<Call*>(p);
                void* invoke = *reinterpret_cast<void**>(static_cast<uint8_t*>(call->blk) + 0x10);
                if (call->with_arg) {
                    reinterpret_cast<void (*)(void*, void*, void*)>(invoke)(call->blk, call->arg, nullptr);
                } else {
                    reinterpret_cast<void (*)(void*, void*)>(invoke)(call->blk, nullptr);
                }
                darwin_Block_release(call->blk);
                delete call;
            });
        };
        M(s_ach, "initWithIdentifier:", +[](AchievementObj* a, SEL, void* id) -> void* {
            if (!a) return nullptr;
            a->identifier = id ? make_nsstring(cf_string_utf8(id)) : nullptr;
            std::lock_guard l(s_ach_mtx);
            auto& st = store_locked();
            auto it = st.find(cf_string_utf8(id));
            a->percent = it != st.end() ? it->second : 0.0;
            return a;
        });
        M(s_ach, "init", +[](AchievementObj* a, SEL) -> void* { return a; });
        M(s_ach, "identifier", +[](AchievementObj* a, SEL) -> void* { return a ? a->identifier : nullptr; });
        M(s_ach, "setIdentifier:", +[](AchievementObj* a, SEL, void* id) { if (a) a->identifier = id ? make_nsstring(cf_string_utf8(id)) : nullptr; });
        M(s_ach, "percentComplete", +[](AchievementObj* a, SEL) -> double { return a ? a->percent : 0.0; });
        M(s_ach, "setPercentComplete:", +[](AchievementObj* a, SEL, double p) { if (a) a->percent = std::clamp(p, 0.0, 100.0); });
        M(s_ach, "isCompleted", +[](AchievementObj* a, SEL) -> bool { return a && a->percent >= 100.0; });
        M(s_ach, "showsCompletionBanner", +[](AchievementObj* a, SEL) -> bool { return a && a->banner; });
        M(s_ach, "setShowsCompletionBanner:", +[](AchievementObj* a, SEL, bool v) { if (a) a->banner = v; });
        M(s_ach, "isHidden", +[](AchievementObj*, SEL) -> bool { return false; });
        M(s_ach, "player", +[](AchievementObj*, SEL) -> void* {
            return objc::mlr_objc_msgSend(objc::lookup_class("GKLocalPlayer"), objc::register_selector("localPlayer"));
        });
        CM(s_ach, "loadAchievementsWithCompletionHandler:", +[](ObjcClass*, SEL, void* blk) {
            std::vector<const void*> items;
            {
                std::lock_guard l(s_ach_mtx);
                for (const auto& [id, pct] : store_locked()) items.push_back(make_ach(id, pct));
            }
            MLR_LOGI(kTag, "GKAchievement: %zu achievement(s) loaded from this device", items.size());
            complete(blk, cf_array_create(nullptr, items.data(), static_cast<long>(items.size()), nullptr), true);
        });
        CM(s_ach, "reportAchievements:withCompletionHandler:", +[](ObjcClass*, SEL, void* list, void* blk) {
            size_t n = 0;
            if (list && cf_kind_of(list) == CfKind::kArray) {
                const uint64_t count = reinterpret_cast<uint64_t (*)(void*, SEL)>(&objc::mlr_objc_msgSend)(
                    list, objc::register_selector("count"));
                std::lock_guard l(s_ach_mtx);
                auto& st = store_locked();
                for (uint64_t i = 0; i < count; ++i) {
                    auto* a = static_cast<AchievementObj*>(reinterpret_cast<void* (*)(void*, SEL, uint64_t)>(
                        &objc::mlr_objc_msgSend)(list, objc::register_selector("objectAtIndex:"), i));
                    if (!a || !instance_of(a, s_ach)) continue;
                    std::string id = cf_string_utf8(a->identifier);
                    if (id.empty() || id.find_first_of(" \t\r\n") != std::string::npos) continue;
                    double& stored = st[id];
                    if (a->percent > stored) {
                        stored = a->percent;
                        MLR_LOGI(kTag, "GKAchievement: %s -> %.1f%%", id.c_str(), stored);
                    }
                    ++n;
                }
                save_locked();
            }
            (void)n;
            complete(blk, nullptr, false);
        });
        CM(s_ach, "resetAchievementsWithCompletionHandler:", +[](ObjcClass*, SEL, void* blk) {
            {
                std::lock_guard l(s_ach_mtx);
                store_locked().clear();
                save_locked();
            }
            MLR_LOGI(kTag, "GKAchievement: progress on this device reset by the game");
            complete(blk, nullptr, false);
        });
    }

    // --- RE Village (RE Engine, 0.2.16 log 000404): selectors met at start ---------------------------------------------
    // -[NSData initWithBytes:length:] (0x10831c914): the receiver is an +alloc'ed NSData / NSMutableData; it gets a
    // copy of the bytes, as +dataWithBytes:length: makes.
    static CFDataObj* (*const init_data_buf)(CFDataObj*, size_t, size_t) =
        +[](CFDataObj* d, size_t len, size_t reserve_cap) -> CFDataObj* {
            if (!d) return nullptr;
            new (&d->bytes) std::vector<uint8_t>();
            objc::set_object_dtor(d, &cf_data_obj_dtor);
            if (len > 0) d->bytes.assign(len, 0);
            else if (reserve_cap > 0) d->bytes.reserve(reserve_cap);
            return d;
        };
    if (g_cls_nsdata) {
        CM(g_cls_nsdata, "data", +[](ObjcClass* c, SEL) -> void* {
            auto* d = static_cast<CFDataObj*>(objc::alloc_object(c ? c : g_cls_nsdata, sizeof(CFDataObj)));
            return objc::autorelease_object(init_data_buf(d, 0, 0));
        });
        M(g_cls_nsdata, "init", +[](CFDataObj* self, SEL) -> void* {
            return init_data_buf(self, 0, 0);
        });
        M(g_cls_nsdata, "isEqual:", +[](void* self, SEL, void* other) -> bool {
            return objects_equal(self, other);
        });
        M(g_cls_nsdata, "isEqualToData:", +[](void* self, SEL, void* other) -> bool {
            return self && other && cf_kind_of(self) == CfKind::kData && cf_kind_of(other) == CfKind::kData &&
                   objects_equal(self, other);
        });
        M(g_cls_nsdata, "base64EncodedStringWithOptions:", +[](CFDataObj* self, SEL, uint64_t opts) -> void* {
            static constexpr char kAlphabet[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
            if (!self || self->bytes.empty()) return objc::autorelease_object(static_cast<ObjcObject*>(make_nsstring("")));
            const size_t line_len = (opts & 1u) ? 64u : ((opts & 2u) ? 76u : 0u);
            const char* eol = (opts & (1u << 4)) && (opts & (1u << 5)) ? "\r\n"
                            : (opts & (1u << 4)) ? "\r"
                            : (opts & (1u << 5)) ? "\n"
                            : "\r\n";
            const size_t n = self->bytes.size();
            const uint8_t* p = self->bytes.data();
            std::string out;
            out.reserve(((n + 2) / 3) * 4 + (line_len ? (n / 48) * 2 : 0));
            size_t col = 0;
            auto emit_ch = [&](char ch) {
                if (line_len && col == line_len) {
                    out += eol;
                    col = 0;
                }
                out.push_back(ch);
                ++col;
            };
            for (size_t i = 0; i < n; i += 3) {
                const uint32_t b0 = p[i];
                const bool has1 = (i + 1) < n;
                const bool has2 = (i + 2) < n;
                const uint32_t b1 = has1 ? p[i + 1] : 0;
                const uint32_t b2 = has2 ? p[i + 2] : 0;
                const uint32_t v = (b0 << 16) | (b1 << 8) | b2;
                emit_ch(kAlphabet[(v >> 18) & 0x3F]);
                emit_ch(kAlphabet[(v >> 12) & 0x3F]);
                emit_ch(has1 ? kAlphabet[(v >> 6) & 0x3F] : '=');
                emit_ch(has2 ? kAlphabet[v & 0x3F] : '=');
            }
            return objc::autorelease_object(static_cast<ObjcObject*>(make_nsstring(out)));
        });
        M(g_cls_nsdata, "initWithBytes:length:", +[](CFDataObj* self, SEL, const void* bytes, size_t len) -> void* {
            if (!self) return nullptr;
            new (&self->bytes) std::vector<uint8_t>();
            objc::set_object_dtor(self, &cf_data_obj_dtor);
            if (bytes && len > 0) {
                const auto* p = static_cast<const uint8_t*>(bytes);
                self->bytes.assign(p, p + len);
            }
            return self;
        });
        // The bytes are copied (these objects own theirs), and the caller's block, which frees the buffer, still runs
        // only when the data object goes: until then the caller may use the buffer.
        struct NoCopy {
            void* bytes;
            size_t len;
            void* block;
        };
        static std::mutex s_no_copy_mtx;
        static std::unordered_map<void*, NoCopy> s_no_copy;
        M(g_cls_nsdata, "initWithBytesNoCopy:length:deallocator:", +[](CFDataObj* self, SEL, void* bytes, size_t len, void* blk) -> void* {
            if (!self) return nullptr;
            new (&self->bytes) std::vector<uint8_t>();
            if (bytes && len > 0) {
                const auto* p = static_cast<const uint8_t*>(bytes);
                self->bytes.assign(p, p + len);
            }
            if (!blk) {
                objc::set_object_dtor(self, &cf_data_obj_dtor);
                return self;
            }
            {
                std::lock_guard lock(s_no_copy_mtx);
                s_no_copy[self] = NoCopy{bytes, len, darwin_Block_copy(blk)};
            }
            objc::set_object_dtor(self, +[](ObjcObject* o) {
                NoCopy n{};
                {
                    std::lock_guard lock(s_no_copy_mtx);
                    const auto it = s_no_copy.find(o);
                    if (it != s_no_copy.end()) {
                        n = it->second;
                        s_no_copy.erase(it);
                    }
                }
                cf_data_obj_dtor(o);
                if (!n.block) return;
                struct Lit { void* isa; int32_t flags; int32_t reserved; void (*invoke)(void*, void*, uint64_t); void* desc; };
                static_cast<Lit*>(n.block)->invoke(n.block, n.bytes, n.len);
                darwin_Block_release(n.block);
            });
            return self;
        });
    }
    if (g_cls_nsmutable_data) {
        CM(g_cls_nsmutable_data, "dataWithLength:", +[](ObjcClass* c, SEL, size_t len) -> void* {
            auto* d = static_cast<CFDataObj*>(objc::alloc_object(c ? c : g_cls_nsmutable_data, sizeof(CFDataObj)));
            return objc::autorelease_object(init_data_buf(d, len, 0));
        });
        CM(g_cls_nsmutable_data, "dataWithCapacity:", +[](ObjcClass* c, SEL, size_t cap) -> void* {
            auto* d = static_cast<CFDataObj*>(objc::alloc_object(c ? c : g_cls_nsmutable_data, sizeof(CFDataObj)));
            return objc::autorelease_object(init_data_buf(d, 0, cap));
        });
        M(g_cls_nsmutable_data, "initWithLength:", +[](CFDataObj* self, SEL, size_t len) -> void* {
            return init_data_buf(self, len, 0);
        });
        M(g_cls_nsmutable_data, "initWithCapacity:", +[](CFDataObj* self, SEL, size_t cap) -> void* {
            return init_data_buf(self, 0, cap);
        });
        M(g_cls_nsmutable_data, "mutableBytes", +[](CFDataObj* self, SEL) -> void* {
            return (self && !self->bytes.empty()) ? self->bytes.data() : nullptr;
        });
        M(g_cls_nsmutable_data, "setLength:", +[](CFDataObj* self, SEL, size_t len) {
            if (self) self->bytes.resize(len, 0);
        });
        M(g_cls_nsmutable_data, "appendBytes:length:", +[](CFDataObj* self, SEL, const void* bytes, size_t len) {
            if (!self || !bytes || len == 0) return;
            const auto* p = static_cast<const uint8_t*>(bytes);
            self->bytes.insert(self->bytes.end(), p, p + len);
        });
        M(g_cls_nsmutable_data, "appendData:", +[](CFDataObj* self, SEL, CFDataObj* other) {
            if (!self || !other || cf_kind_of(other) != CfKind::kData || other->bytes.empty()) return;
            if (other == self) {
                std::vector<uint8_t> copy = self->bytes;
                self->bytes.insert(self->bytes.end(), copy.begin(), copy.end());
            } else {
                self->bytes.insert(self->bytes.end(), other->bytes.begin(), other->bytes.end());
            }
        });
    }
    // -[NSUserDefaults initWithSuiteName:] (0x1081e1f38): the suite's defaults are the standard ones (one domain here,
    // not kept between runs either way). The +alloc'ed receiver is dropped; the shared object is returned retained,
    // since the caller owns what -init returns and releases it.
    M(ud, "initWithSuiteName:", +[](ObjcObject* self, SEL, void* suite) -> void* {
        void* shared = fw_msg(objc::lookup_class("NSUserDefaults"), "standardUserDefaults");
        MLR_LOGI(kTag, "-[NSUserDefaults initWithSuiteName:'%s']: the standard defaults", suite ? cf_string_utf8(suite).c_str() : "(nil)");
        if (shared && shared != self) {
            objc::retain_object(static_cast<ObjcObject*>(shared));
            if (self) objc::release_object(self);
        }
        return shared;
    });
    // +[NSColor blackColor / clearColor / whiteColor] (0x10826b770: the window's background): one immortal object per
    // colour; the colours draw nothing here (the Metal layer covers the window), -CGColor gives kCGColorBlack.
    {
        ObjcClass* color = cls_or_new("NSColor", nsobj);
        CM(color, "blackColor", +[](ObjcClass* c, SEL) -> void* {
            static ObjcObject* s = [c] { ObjcObject* o = objc::alloc_object(c, sizeof(ObjcObject)); objc::retain_object(o); return o; }();
            return s;
        });
        CM(color, "clearColor", +[](ObjcClass* c, SEL) -> void* {
            static ObjcObject* s = [c] { ObjcObject* o = objc::alloc_object(c, sizeof(ObjcObject)); objc::retain_object(o); return o; }();
            return s;
        });
        CM(color, "whiteColor", +[](ObjcClass* c, SEL) -> void* {
            static ObjcObject* s = [c] { ObjcObject* o = objc::alloc_object(c, sizeof(ObjcObject)); objc::retain_object(o); return o; }();
            return s;
        });
    }
    // NSViewController: -initWithNibName:bundle: (no nib is decoded, see new_view_of_nib; a nil nib is what RE passes), -view
    // loads the view once through -loadView (the game's MetalViewController2 makes its MetalView2 there) and then
    // -viewDidLoad, as AppKit does. The view is kept in a side table (the game's subclass lays out its own ivars after
    // NSViewController's, which this runtime does not know), retained like AppKit's ivar.
    static std::mutex s_vc_mtx;
    static std::unordered_map<const void*, void*> s_vc_view;            // view controller -> its view
    static std::unordered_map<const void*, void*> s_window_vc;          // window -> its content view controller
    {
        ObjcClass* vc = cls_or_new("NSViewController", objc::lookup_class("NSResponder") ? objc::lookup_class("NSResponder") : nsobj);
        M(vc, "initWithNibName:bundle:", +[](ObjcObject* self, SEL, void* nib, void*) -> void* {
            if (self && nib) {
                std::lock_guard l(g_vc_nib_mtx);
                g_vc_nibs[self] = nib_path(cf_string_utf8(nib));
            }
            return self;
        });
        M(vc, "initWithCoder:", +[](ObjcObject* self, SEL, void*) -> void* { return self; });
        M(vc, "loadView", +[](ObjcObject* self, SEL) {
            // The nib it was given, else the one named after the class, else an empty view.
            std::string nib;
            {
                std::lock_guard l(g_vc_nib_mtx);
                if (const auto it = g_vc_nibs.find(self); it != g_vc_nibs.end()) nib = it->second;
            }
            if (nib.empty()) nib = nib_path(objc_class_name(self));
            void* v = new_view_of_nib(nib);
            fw_msg<void>(self, "setView:", v);
            if (v) objc::release_object(static_cast<ObjcObject*>(v));
        });
        M(vc, "setView:", +[](ObjcObject* self, SEL, void* v) {
            if (!self) return;
            if (v) objc::retain_object(static_cast<ObjcObject*>(v));
            void* old = nullptr;
            {
                std::lock_guard l(s_vc_mtx);
                void*& slot = s_vc_view[self];
                old = slot;
                slot = v;
            }
            note_view_controller(self, old, v);
            if (old && old != v) objc::release_object(static_cast<ObjcObject*>(old));
        });
        M(vc, "isViewLoaded", +[](ObjcObject* self, SEL) -> bool {
            std::lock_guard l(s_vc_mtx);
            auto it = s_vc_view.find(self);
            return it != s_vc_view.end() && it->second;
        });
        M(vc, "viewIfLoaded", +[](ObjcObject* self, SEL) -> void* {
            std::lock_guard l(s_vc_mtx);
            auto it = s_vc_view.find(self);
            return it == s_vc_view.end() ? nullptr : it->second;
        });
        M(vc, "view", +[](ObjcObject* self, SEL) -> void* {
            if (!self) return nullptr;
            {
                std::lock_guard l(s_vc_mtx);
                auto it = s_vc_view.find(self);
                if (it != s_vc_view.end() && it->second) return it->second;
            }
            fw_msg<void>(self, "loadView");
            void* v = nullptr;
            {
                std::lock_guard l(s_vc_mtx);
                auto it = s_vc_view.find(self);
                if (it != s_vc_view.end()) v = it->second;
            }
            MLR_LOGI(kTag, "-[%s view]: loaded %p", self->isa ? self->isa->name : "NSViewController", v);
            if (v) fw_msg<void>(self, "viewDidLoad");
            return v;
        });
        for (const char* s : {"viewDidLoad", "viewWillAppear", "viewDidAppear", "viewWillDisappear", "viewDidDisappear",
                              "viewWillLayout", "viewDidLayout", "updateViewConstraints"}) {
            M(vc, s, +[](ObjcObject*, SEL) {});
        }
        M(vc, "setTitle:", +[](ObjcObject*, SEL, void*) {});
        M(vc, "setRepresentedObject:", +[](ObjcObject*, SEL, void*) {});
        // A responder: its view hands on to it what the view does not take.
        M(vc, "nextResponder", +[](ObjcObject* self, SEL) -> void* { return responder::next(static_cast<void*>(self), ResponderLinks{}); });
        M(vc, "setNextResponder:", &set_next_responder);
        M(vc, "interpretKeyEvents:", &interpret_key_events);
    }
    // -[NSWindow setContentViewController:] (0x10826b524): the window keeps the controller and its content view becomes
    // the controller's view (loaded now, through -setContentView: so the game's window subclass sees it), then the
    // controller is told its view appears (the one window is on screen for the whole run).
    if (ObjcClass* win = objc::lookup_class("NSWindow")) {
        M(win, "setContentViewController:", +[](ObjcObject* w, SEL, void* vc) {
            if (!w) return;
            if (vc) objc::retain_object(static_cast<ObjcObject*>(vc));
            void* old = nullptr;
            {
                std::lock_guard l(s_vc_mtx);
                void*& slot = s_window_vc[w];
                old = slot;
                slot = vc;
            }
            if (old && old != vc) objc::release_object(static_cast<ObjcObject*>(old));
            if (!vc) return;
            void* v = fw_msg(vc, "view");
            fw_msg<void>(w, "setContentView:", v);
            if (!window_waits_to_show(w)) {
                fw_msg<void>(vc, "viewWillAppear");
                fw_msg<void>(vc, "viewDidAppear");
            }
            MLR_LOGI(kTag, "-[NSWindow setContentViewController:%p]: content view %p", vc, v);
        });
        M(win, "contentViewController", +[](ObjcObject* w, SEL) -> void* {
            std::lock_guard l(s_vc_mtx);
            auto it = s_window_vc.find(w);
            return it == s_window_vc.end() ? nullptr : it->second;
        });
        // Full-screen content size limits: the window is always the full screen here, nothing to limit.
        M(win, "setMinFullScreenContentSize:", +[](ObjcObject*, SEL, NSSize) {});
        M(win, "setMaxFullScreenContentSize:", +[](ObjcObject*, SEL, NSSize) {});
    }
    // --- Local iCloud container, KVS, NSMetadataQuery, NSFileVersion & NSFileCoordinator ------------------------
    // Local storage in $HOME/Library/Mobile Documents so macOS App Store titles requiring iCloud Drive run offline.
    static std::string (*const ubiquity_root)(void*) = +[](void* ident) -> std::string {
        const char* h = std::getenv("HOME");
        const std::string base = std::string(h ? h : "/data/local/tmp") + "/Library/Mobile Documents";
        std::string sub = ident ? cf_string_utf8(ident) : std::string();
        if (sub.empty()) sub = g_bundle_id.empty() ? "com~apple~CloudDocs" : ("iCloud~" + g_bundle_id);
        for (char& ch : sub) {
            if (ch == '/' || ch == '\\') ch = '~';
        }
        const std::string dir = base + "/" + sub;
        make_dirs(dir, true);
        return dir;
    };
    static bool (*const wildcard_match)(const char*, const char*) = +[](const char* pat, const char* str) -> bool {
        const char* star = nullptr;
        const char* ss = str;
        while (*str) {
            if (*pat == '?' || *pat == *str) { ++pat; ++str; }
            else if (*pat == '*') { star = pat++; ss = str; }
            else if (star) { pat = star + 1; str = ++ss; }
            else return false;
        }
        while (*pat == '*') ++pat;
        return *pat == '\0';
    };
    static bool (*const copy_host_file)(const std::string&, const std::string&, void**) =
        +[](const std::string& src, const std::string& dst, void** err) -> bool {
            const std::string s = darwin::remap_darwin_path(src.c_str());
            const std::string d = darwin::remap_darwin_path(dst.c_str());
            const size_t sl = d.rfind('/');
            if (sl != std::string::npos && sl > 0) make_dirs(d.substr(0, sl), true);
            std::FILE* in = std::fopen(s.c_str(), "rb");
            if (!in) { set_file_error_out(err, errno, false, "cannot open " + s); return false; }
            // Into a file beside it and renamed once it is whole on the disk: a full disk or a killed process leaves
            // the old file (a save) as it was, never a part of the new one under its name.
            const std::string part = d + ".mlr_part";
            darwin::note_host_path_changed(d);
            std::FILE* out = std::fopen(part.c_str(), "wb");
            if (!out) { const int e = errno; std::fclose(in); set_file_error_out(err, e, true, "cannot write " + d); return false; }
            char buf[32768];
            size_t n = 0;
            bool ok = true;
            while ((n = std::fread(buf, 1, sizeof(buf), in)) > 0) {
                if (std::fwrite(buf, 1, n, out) != n) { ok = false; break; }
            }
            if (std::ferror(in) || (ok && (std::fflush(out) != 0 || ::fsync(::fileno(out)) != 0))) ok = false;
            int e = ok ? 0 : (errno ? errno : EIO);
            std::fclose(in);
            if (std::fclose(out) != 0 && ok) { ok = false; e = errno; }
            if (ok && std::rename(part.c_str(), d.c_str()) != 0) { ok = false; e = errno; }
            if (!ok) {
                ::unlink(part.c_str());
                MLR_LOGW(kTag, "Copy of %s to %s failed: %s", s.c_str(), d.c_str(), std::strerror(e));
                set_file_error_out(err, e, true, "copy failed " + d);
            }
            return ok;
        };

    if (ObjcClass* dt = objc::lookup_class("NSDate")) {
        static auto new_date = [](ObjcClass* c, double abs_time) -> void* {
            auto* d = static_cast<NSDateObj*>(objc::alloc_object(c, sizeof(NSDateObj)));
            d->abs_time = abs_time;
            return objc::autorelease_object(d);
        };
        CM(dt, "dateWithTimeIntervalSinceReferenceDate:", +[](ObjcClass* c, SEL, double s) -> void* { return new_date(c, s); });
        CM(dt, "dateWithTimeIntervalSince1970:", +[](ObjcClass* c, SEL, double s) -> void* { return new_date(c, s - kReferenceDateUnix); });
        M(dt, "dateByAddingTimeInterval:", +[](NSDateObj* self, SEL, double s) -> void* { return new_date(self->isa, self->abs_time + s); });
        M(dt, "timeIntervalSinceReferenceDate", +[](NSDateObj* self, SEL) -> double { return self ? self->abs_time : 0.0; });
        M(dt, "timeIntervalSince1970", +[](NSDateObj* self, SEL) -> double { return self ? self->abs_time + kReferenceDateUnix : 0.0; });
        M(dt, "timeIntervalSinceNow", +[](NSDateObj* self, SEL) -> double { return self ? self->abs_time - reference_date_now() : 0.0; });
        M(dt, "timeIntervalSinceDate:", +[](NSDateObj* self, SEL, NSDateObj* other) -> double {
            return self && other ? self->abs_time - other->abs_time : 0.0;
        });
        M(dt, "compare:", +[](NSDateObj* self, SEL, NSDateObj* other) -> int64_t {
            return !self || !other || self->abs_time == other->abs_time ? 0 : self->abs_time < other->abs_time ? -1 : 1;
        });
        M(dt, "isEqualToDate:", +[](NSDateObj* self, SEL, NSDateObj* other) -> bool {
            if (self == other) return true;
            if (!self || !other) return false;
            return std::fabs(self->abs_time - other->abs_time) < 1e-6;
        });
    }
    if (ObjcClass* opq = objc::lookup_class("NSOperationQueue")) {
        static std::mutex s_opq_mtx;
        static std::unordered_map<void*, std::string> s_opq_names;
        M(opq, "setName:", +[](void* self, SEL, void* n) {
            std::lock_guard l(s_opq_mtx);
            s_opq_names[self] = n ? cf_string_utf8(n) : std::string();
        });
        M(opq, "name", +[](void* self, SEL) -> void* {
            std::lock_guard l(s_opq_mtx);
            auto it = s_opq_names.find(self);
            return objc::autorelease_object(make_nsstring(it == s_opq_names.end() ? "" : it->second));
        });
    }
    if (g_cls_nsdata) {
        CM(g_cls_nsdata, "dataWithContentsOfURL:", +[](ObjcClass*, SEL, void* url) -> void* {
            if (!url) return nullptr;
            const std::string p = darwin::remap_darwin_path(host_path(url).c_str());
            std::FILE* fp = std::fopen(p.c_str(), "rb");
            if (!fp) return nullptr;
            std::fseek(fp, 0, SEEK_END);
            const long sz = std::ftell(fp);
            std::fseek(fp, 0, SEEK_SET);
            auto* d = static_cast<CFDataObj*>(objc::alloc_object(g_cls_nsdata, sizeof(CFDataObj)));
            new (&d->bytes) std::vector<uint8_t>();
            objc::set_object_dtor(d, &cf_data_obj_dtor);
            if (sz > 0) {
                d->bytes.resize(static_cast<size_t>(sz));
                const size_t got = std::fread(d->bytes.data(), 1, static_cast<size_t>(sz), fp);
                d->bytes.resize(got);
            }
            std::fclose(fp);
            return objc::autorelease_object(d);
        });
        M(g_cls_nsdata, "subdataWithRange:", +[](CFDataObj* self, SEL, uint64_t loc, uint64_t len) -> void* {
            auto* d = static_cast<CFDataObj*>(objc::alloc_object(g_cls_nsdata, sizeof(CFDataObj)));
            new (&d->bytes) std::vector<uint8_t>();
            objc::set_object_dtor(d, &cf_data_obj_dtor);
            if (self && loc < self->bytes.size()) {
                const size_t end = std::min(self->bytes.size(), static_cast<size_t>(loc + len));
                d->bytes.assign(self->bytes.begin() + loc, self->bytes.begin() + end);
            }
            return objc::autorelease_object(d);
        });
    }

    if (ObjcClass* fmc = objc::lookup_class("NSFileManager")) {
        M(fmc, "ubiquityIdentityToken", +[](ObjcObject*, SEL) -> void* {
            static void* s_tok = [ ] {
                void* s = make_nsstring("machlator-local-icloud");
                objc::retain_object(static_cast<objc::ObjcObject*>(s));
                return s;
            }();
            return s_tok;
        });
        M(fmc, "URLForUbiquityContainerIdentifier:", +[](ObjcObject*, SEL, void* ident) -> void* {
            const std::string dir = ubiquity_root(ident);
            return objc::autorelease_object(static_cast<ObjcObject*>(nsurl_fileURLWithPath(g_cls_nsurl, nullptr, make_nsstring(dir))));
        });
        M(fmc, "removeItemAtURL:error:", +[](ObjcObject*, SEL, void* url, void** err) -> bool {
            const std::string t = host_path(url);
            if (remove_tree(t)) return true;
            set_file_error_out(err, *darwin::darwin_errno_ptr(), true, "cannot remove " + t);
            return false;
        });
        M(fmc, "copyItemAtURL:toURL:error:", +[](ObjcObject*, SEL, void* src, void* dst, void** err) -> bool {
            return copy_host_file(host_path(src), host_path(dst), err);
        });
        M(fmc, "setUbiquitous:itemAtURL:destinationURL:error:",
          +[](ObjcObject*, SEL, bool flag, void* src, void* dst, void** err) -> bool {
              const std::string s = host_path(src);
              const std::string d = host_path(dst);
              if (s == d) return true;
              if (!copy_host_file(s, d, err)) return false;
              if (flag) darwin_unlink(s.c_str());
              return true;
          });
        M(fmc, "startDownloadingUbiquitousItemAtURL:error:", +[](ObjcObject*, SEL, void* url, void** err) -> bool {
            darwin::DarwinStat st{};
            if (darwin_stat(host_path(url).c_str(), &st) == 0) return true;
            set_error_out(err, ENOENT, "missing ubiquitous item " + host_path(url));
            return false;
        });
    }
    {
        static std::mutex s_kvs_mtx;
        static std::unordered_map<std::string, void*> s_kvs;
        static bool s_kvs_loaded = false;
        static void (*const kvs_load_locked)() = +[]() {
            if (s_kvs_loaded) return;
            s_kvs_loaded = true;
            pref_load(pref_file(".machlator_ubikvs2.dat"), s_kvs);
            if (!s_kvs.empty()) return;
            // The file of 0.3.7 and older: key length, kind, value length, key, value (kinds 1 to 5).
            std::FILE* fp = std::fopen(pref_file(".machlator_ubikvs.dat").c_str(), "rb");
            if (!fp) return;
            uint32_t count = 0;
            if (std::fread(&count, sizeof(count), 1, fp) != 1) count = 0;
            for (uint32_t i = 0; i < count && i < 4096; ++i) {
                uint32_t klen = 0;
                char head[5];  // kind, value length: as in the new file
                uint32_t vlen = 0;
                if (std::fread(&klen, 4, 1, fp) != 1 || std::fread(head, 1, 5, fp) != 5) break;
                std::memcpy(&vlen, head + 1, 4);
                if (klen > 4096 || vlen > (4u << 20)) break;
                std::string k(klen, '\0'), v(vlen, '\0');
                if (std::fread(k.data(), 1, klen, fp) != klen || std::fread(v.data(), 1, vlen, fp) != vlen) break;
                const std::string one = std::string(head, 5) + v;
                size_t pos = 0;
                if (void* obj = pref_decode(one, pos, one.size())) s_kvs.emplace(std::move(k), obj);
            }
            std::fclose(fp);
        };
        static bool (*const kvs_save_locked)() = +[]() -> bool {
            return write_file_whole(pref_file(".machlator_ubikvs2.dat"), pref_bytes(s_kvs, "NSUbiquitousKeyValueStore"));
        };
        static void* (*const kvs_get_locked)(void*) = +[](void* k) -> void* {
            kvs_load_locked();
            auto it = s_kvs.find(cf_string_utf8(k));
            return it == s_kvs.end() ? nullptr : it->second;
        };
        static void (*const kvs_set_locked)(void*, void*) = +[](void* k, void* v) {
            kvs_load_locked();
            const std::string key = cf_string_utf8(k);
            auto it = s_kvs.find(key);
            if (v) v = pref_keep(v);
            if (it != s_kvs.end()) {
                if (it->second) objc::release_object(static_cast<ObjcObject*>(it->second));
                if (v) it->second = v; else s_kvs.erase(it);
            } else if (v) {
                s_kvs.emplace(key, v);
            }
        };
        ObjcClass* kvs = cls_or_new("NSUbiquitousKeyValueStore", nsobj);
        CM(kvs, "defaultStore", +[](ObjcClass* c, SEL) -> void* {
            static ObjcObject* s = [c] { ObjcObject* o = objc::alloc_object(c, sizeof(ObjcObject)); objc::retain_object(o); return o; }();
            return s;
        });
        M(kvs, "synchronize", +[](ObjcObject*, SEL) -> bool {
            std::lock_guard l(s_kvs_mtx);
            kvs_load_locked();
            return kvs_save_locked();
        });
        M(kvs, "objectForKey:", +[](ObjcObject*, SEL, void* k) -> void* {
            std::lock_guard l(s_kvs_mtx);
            return kvs_get_locked(k);
        });
        M(kvs, "valueForKey:", +[](ObjcObject*, SEL, void* k) -> void* {
            std::lock_guard l(s_kvs_mtx);
            return kvs_get_locked(k);
        });
        M(kvs, "setObject:forKey:", +[](ObjcObject*, SEL, void* v, void* k) {
            std::lock_guard l(s_kvs_mtx);
            kvs_set_locked(k, v);
        });
        M(kvs, "setValue:forKey:", +[](ObjcObject*, SEL, void* v, void* k) {
            std::lock_guard l(s_kvs_mtx);
            kvs_set_locked(k, v);
        });
        M(kvs, "setBool:forKey:", +[](ObjcObject*, SEL, bool v, void* k) {
            std::lock_guard l(s_kvs_mtx);
            kvs_set_locked(k, v ? g_cf_boolean_true_ptr : g_cf_boolean_false_ptr);
        });
        M(kvs, "boolForKey:", +[](ObjcObject*, SEL, void* k) -> bool {
            std::lock_guard l(s_kvs_mtx);
            CfNumberValue cv;
            return cf_number_value(kvs_get_locked(k), &cv) && (cv.is_float ? cv.f != 0 : cv.i != 0);
        });
        M(kvs, "setLongLong:forKey:", +[](ObjcObject*, SEL, int64_t v, void* k) {
            auto* n = new_number(v, double(v), false);
            {
                std::lock_guard l(s_kvs_mtx);
                kvs_set_locked(k, n);
            }
            objc::release_object(n);
        });
        M(kvs, "longLongForKey:", +[](ObjcObject*, SEL, void* k) -> int64_t {
            std::lock_guard l(s_kvs_mtx);
            CfNumberValue cv;
            return cf_number_value(kvs_get_locked(k), &cv) ? (cv.is_float ? int64_t(cv.f) : cv.i) : 0;
        });
        M(kvs, "setInteger:forKey:", +[](ObjcObject*, SEL, int64_t v, void* k) {
            auto* n = new_number(v, double(v), false);
            {
                std::lock_guard l(s_kvs_mtx);
                kvs_set_locked(k, n);
            }
            objc::release_object(n);
        });
        M(kvs, "integerForKey:", +[](ObjcObject*, SEL, void* k) -> int64_t {
            std::lock_guard l(s_kvs_mtx);
            CfNumberValue cv;
            return cf_number_value(kvs_get_locked(k), &cv) ? (cv.is_float ? int64_t(cv.f) : cv.i) : 0;
        });
        M(kvs, "setDouble:forKey:", +[](ObjcObject*, SEL, double v, void* k) {
            auto* n = new_number(int64_t(v), v, true);
            {
                std::lock_guard l(s_kvs_mtx);
                kvs_set_locked(k, n);
            }
            objc::release_object(n);
        });
        M(kvs, "doubleForKey:", +[](ObjcObject*, SEL, void* k) -> double {
            std::lock_guard l(s_kvs_mtx);
            CfNumberValue cv;
            return cf_number_value(kvs_get_locked(k), &cv) ? (cv.is_float ? cv.f : double(cv.i)) : 0.0;
        });
        M(kvs, "setString:forKey:", +[](ObjcObject*, SEL, void* v, void* k) {
            auto* s = v ? make_nsstring(cf_string_utf8(v)) : nullptr;
            {
                std::lock_guard l(s_kvs_mtx);
                kvs_set_locked(k, s);
            }
            if (s) objc::release_object(s);
        });
        M(kvs, "stringForKey:", +[](ObjcObject*, SEL, void* k) -> void* {
            std::lock_guard l(s_kvs_mtx);
            void* v = kvs_get_locked(k);
            return cf_is_string(v) ? v : nullptr;
        });
        M(kvs, "setData:forKey:", +[](ObjcObject*, SEL, void* v, void* k) {
            std::lock_guard l(s_kvs_mtx);
            kvs_set_locked(k, v);
        });
        M(kvs, "dataForKey:", +[](ObjcObject*, SEL, void* k) -> void* {
            std::lock_guard l(s_kvs_mtx);
            void* v = kvs_get_locked(k);
            return cf_kind_of(v) == CfKind::kData ? v : nullptr;
        });
        M(kvs, "setArray:forKey:", +[](ObjcObject*, SEL, void* v, void* k) {
            std::lock_guard l(s_kvs_mtx);
            kvs_set_locked(k, v);
        });
        M(kvs, "arrayForKey:", +[](ObjcObject*, SEL, void* k) -> void* {
            std::lock_guard l(s_kvs_mtx);
            void* v = kvs_get_locked(k);
            return cf_kind_of(v) == CfKind::kArray ? v : nullptr;
        });
        M(kvs, "setDictionary:forKey:", +[](ObjcObject*, SEL, void* v, void* k) {
            std::lock_guard l(s_kvs_mtx);
            kvs_set_locked(k, v);
        });
        M(kvs, "dictionaryForKey:", +[](ObjcObject*, SEL, void* k) -> void* {
            std::lock_guard l(s_kvs_mtx);
            void* v = kvs_get_locked(k);
            return cf_kind_of(v) == CfKind::kDictionary ? v : nullptr;
        });
        M(kvs, "removeObjectForKey:", +[](ObjcObject*, SEL, void* k) {
            std::lock_guard l(s_kvs_mtx);
            kvs_load_locked();
            auto it = s_kvs.find(cf_string_utf8(k));
            if (it == s_kvs.end()) return;
            if (it->second) objc::release_object(static_cast<ObjcObject*>(it->second));
            s_kvs.erase(it);
        });
        M(kvs, "dictionaryRepresentation", +[](ObjcObject*, SEL) -> void* {
            CFDictObj* d = new_dict();
            std::lock_guard l(s_kvs_mtx);
            kvs_load_locked();
            d->kv = s_kvs;
            return objc::autorelease_object(static_cast<ObjcObject*>(make_owning_dict(d)));
        });
    }

    {
        ObjcClass* pred = cls_or_new("NSPredicate", nsobj, sizeof(PredicateObj));
        CM(pred, "predicateWithFormat:", &ue4_fw_predicate_with_format);
        M(pred, "predicateFormat", +[](PredicateObj* self, SEL) -> void* {
            return objc::autorelease_object(make_nsstring(self ? self->text : std::string()));
        });

        struct MetadataItemObj : ObjcObject { std::string path; };
        ObjcClass* mitem = cls_or_new("NSMetadataItem", nsobj, sizeof(MetadataItemObj));
        M(mitem, "valueForAttribute:", +[](MetadataItemObj* self, SEL, void* attr) -> void* {
            if (!self) return nullptr;
            const std::string k = cf_string_utf8(attr);
            if (k == "NSMetadataItemURLKey") {
                return objc::autorelease_object(static_cast<ObjcObject*>(nsurl_fileURLWithPath(g_cls_nsurl, nullptr, make_nsstring(self->path))));
            }
            if (k == "NSMetadataItemPathKey" || k == "NSMetadataItemFSNameKey") {
                if (k == "NSMetadataItemFSNameKey") {
                    const size_t sl = self->path.rfind('/');
                    return objc::autorelease_object(make_nsstring(sl == std::string::npos ? self->path : self->path.substr(sl + 1)));
                }
                return objc::autorelease_object(make_nsstring(self->path));
            }
            if (k == "NSMetadataUbiquitousItemDownloadingStatusKey") {
                return objc::autorelease_object(make_nsstring("NSMetadataUbiquitousItemDownloadingStatusCurrent"));
            }
            if (k == "NSMetadataUbiquitousItemIsDownloadingKey" || k == "NSMetadataUbiquitousItemIsUploadingKey") {
                return g_cf_boolean_false_ptr;
            }
            if (k == "NSMetadataUbiquitousItemIsUploadedKey") return g_cf_boolean_true_ptr;
            if (k == "NSMetadataUbiquitousItemPercentDownloadedKey" || k == "NSMetadataUbiquitousItemPercentUploadedKey") {
                return objc::autorelease_object(new_number(100, 100.0, true));
            }
            if (k == "NSMetadataUbiquitousItemDownloadingErrorKey" || k == "NSMetadataUbiquitousItemUploadingErrorKey") {
                return nullptr;
            }
            return nullptr;
        });

        struct MetadataQueryObj : ObjcObject {
            std::mutex mtx;
            void* scopes = nullptr;
            void* predicate = nullptr;
            void* op_queue = nullptr;
            std::vector<void*> items;
            bool started = false;
            bool gathering = false;
            bool stopped = false;
            bool updates_disabled = false;
        };
        static ObjcClass* g_cls_mitem = mitem;
        ObjcClass* mq = cls_or_new("NSMetadataQuery", nsobj, sizeof(MetadataQueryObj));
        M(mq, "init", +[](MetadataQueryObj* self, SEL) -> void* {
            if (!self) return nullptr;
            new (&self->mtx) std::mutex();
            self->scopes = nullptr;
            self->predicate = nullptr;
            self->op_queue = nullptr;
            new (&self->items) std::vector<void*>();
            self->started = self->gathering = self->stopped = self->updates_disabled = false;
            objc::set_object_dtor(self, +[](ObjcObject* o) {
                auto* q = static_cast<MetadataQueryObj*>(o);
                if (q->scopes) objc::release_object(static_cast<ObjcObject*>(q->scopes));
                if (q->predicate) objc::release_object(static_cast<ObjcObject*>(q->predicate));
                if (q->op_queue) objc::release_object(static_cast<ObjcObject*>(q->op_queue));
                for (void* it : q->items) if (it) objc::release_object(static_cast<ObjcObject*>(it));
                q->items.~vector();
                q->mtx.~mutex();
            });
            return self;
        });
        M(mq, "setSearchScopes:", +[](MetadataQueryObj* self, SEL, void* v) {
            if (!self) return;
            std::lock_guard l(self->mtx);
            if (v) objc::retain_object(static_cast<ObjcObject*>(v));
            if (self->scopes) objc::release_object(static_cast<ObjcObject*>(self->scopes));
            self->scopes = v;
        });
        M(mq, "searchScopes", +[](MetadataQueryObj* self, SEL) -> void* {
            if (!self) return nullptr;
            std::lock_guard l(self->mtx);
            return self->scopes;
        });
        M(mq, "setPredicate:", +[](MetadataQueryObj* self, SEL, void* v) {
            if (!self) return;
            std::lock_guard l(self->mtx);
            if (v) objc::retain_object(static_cast<ObjcObject*>(v));
            if (self->predicate) objc::release_object(static_cast<ObjcObject*>(self->predicate));
            self->predicate = v;
        });
        M(mq, "predicate", +[](MetadataQueryObj* self, SEL) -> void* {
            if (!self) return nullptr;
            std::lock_guard l(self->mtx);
            return self->predicate;
        });
        M(mq, "setOperationQueue:", +[](MetadataQueryObj* self, SEL, void* v) {
            if (!self) return;
            std::lock_guard l(self->mtx);
            if (v) objc::retain_object(static_cast<ObjcObject*>(v));
            if (self->op_queue) objc::release_object(static_cast<ObjcObject*>(self->op_queue));
            self->op_queue = v;
        });
        M(mq, "operationQueue", +[](MetadataQueryObj* self, SEL) -> void* {
            if (!self) return nullptr;
            std::lock_guard l(self->mtx);
            return self->op_queue;
        });
        M(mq, "disableUpdates", +[](MetadataQueryObj* self, SEL) {
            if (self) { std::lock_guard l(self->mtx); self->updates_disabled = true; }
        });
        M(mq, "enableUpdates", +[](MetadataQueryObj* self, SEL) {
            if (self) { std::lock_guard l(self->mtx); self->updates_disabled = false; }
        });
        M(mq, "isStarted", +[](MetadataQueryObj* self, SEL) -> bool {
            if (!self) return false;
            std::lock_guard l(self->mtx);
            return self->started;
        });
        M(mq, "isGathering", +[](MetadataQueryObj* self, SEL) -> bool {
            if (!self) return false;
            std::lock_guard l(self->mtx);
            return self->gathering;
        });
        M(mq, "isStopped", +[](MetadataQueryObj* self, SEL) -> bool {
            if (!self) return true;
            std::lock_guard l(self->mtx);
            return self->stopped;
        });
        M(mq, "stopQuery", +[](MetadataQueryObj* self, SEL) {
            if (!self) return;
            std::lock_guard l(self->mtx);
            self->started = false;
            self->gathering = false;
            self->stopped = true;
        });
        M(mq, "startQuery", +[](MetadataQueryObj* self, SEL) -> bool {
            if (!self) return false;
            std::string pattern;
            void* q_target = nullptr;
            {
                std::lock_guard l(self->mtx);
                self->started = true;
                self->stopped = false;
                self->gathering = false;
                q_target = self->op_queue;
                if (self->predicate) {
                    const std::string& ptxt = static_cast<PredicateObj*>(self->predicate)->text;
                    const size_t q1 = ptxt.find('\'');
                    const size_t q2 = q1 == std::string::npos ? std::string::npos : ptxt.find('\'', q1 + 1);
                    if (q1 != std::string::npos && q2 != std::string::npos && q2 > q1) {
                        pattern = ptxt.substr(q1 + 1, q2 - q1 - 1);
                    }
                }
            }
            std::vector<std::string> found;
            const std::string root = ubiquity_root(nullptr);
            std::vector<std::string> stack{root};
            while (!stack.empty()) {
                const std::string cur = std::move(stack.back());
                stack.pop_back();
                void* dir = darwin_opendir(cur.c_str());
                if (!dir) continue;
                while (darwin::DarwinDirent* de = darwin_readdir(dir)) {
                    const std::string nm = de->d_name;
                    if (nm == "." || nm == "..") continue;
                    const std::string full = cur + "/" + nm;
                    darwin::DarwinStat st{};
                    if (darwin_stat(full.c_str(), &st) != 0) continue;
                    if ((st.st_mode & 0170000) == 0040000) stack.push_back(full);
                    else if (pattern.empty() || wildcard_match(pattern.c_str(), full.c_str())) found.push_back(full);
                }
                darwin_closedir(dir);
            }
            {
                std::lock_guard l(self->mtx);
                for (void* it : self->items) if (it) objc::release_object(static_cast<ObjcObject*>(it));
                self->items.clear();
                for (const std::string& p : found) {
                    auto* it = static_cast<MetadataItemObj*>(objc::alloc_object(g_cls_mitem, sizeof(MetadataItemObj)));
                    new (&it->path) std::string(p);
                    objc::set_object_dtor(it, +[](ObjcObject* o) { static_cast<MetadataItemObj*>(o)->path.~basic_string(); });
                    self->items.push_back(it);
                }
            }
            void* main_q = objc::mlr_objc_msgSend(objc::lookup_class("NSOperationQueue"), objc::register_selector("mainQueue"));
            void* dq = (q_target == nullptr || q_target == main_q) ? darwin_dispatch_main_q : darwin_dispatch_get_global_queue(0, 0);
            objc::retain_object(self);
            darwin_dispatch_async_f(dq, self, +[](void* ctx) {
                auto* q = static_cast<MetadataQueryObj*>(ctx);
                void* note_name = framework_string_constant("NSMetadataQueryDidFinishGatheringNotification");
                post_new_notification(make_notification(note_name, q, nullptr));
                objc::release_object(q);
            });
            return true;
        });
        M(mq, "resultCount", +[](MetadataQueryObj* self, SEL) -> uint64_t {
            if (!self) return 0;
            std::lock_guard l(self->mtx);
            return static_cast<uint64_t>(self->items.size());
        });
        M(mq, "results", +[](MetadataQueryObj* self, SEL) -> void* {
            auto* arr = new_array();
            if (self) {
                std::lock_guard l(self->mtx);
                arr->items = self->items;
                for (void* it : arr->items) if (it) objc::retain_object(static_cast<ObjcObject*>(it));
            }
            return objc::autorelease_object(arr);
        });
        M(mq, "enumerateResultsUsingBlock:", +[](MetadataQueryObj* self, SEL, void* block) {
            struct EnumBlk { void* isa; int32_t flags; int32_t reserved; void (*invoke)(void*, void*, uint64_t, bool*); };
            auto* blk = static_cast<EnumBlk*>(block);
            if (!self || !blk || !blk->invoke) return;
            std::vector<void*> snap;
            {
                std::lock_guard l(self->mtx);
                snap = self->items;
                for (void* it : snap) if (it) objc::retain_object(static_cast<ObjcObject*>(it));
            }
            bool stop = false;
            for (size_t i = 0; i < snap.size() && !stop; ++i) {
                blk->invoke(blk, snap[i], static_cast<uint64_t>(i), &stop);
            }
            for (void* it : snap) if (it) objc::release_object(static_cast<ObjcObject*>(it));
        });

        struct FileVersionObj : ObjcObject {
            std::string url_str;
            double mtime_abs = 0.0;
        };
        ObjcClass* fv = cls_or_new("NSFileVersion", nsobj, sizeof(FileVersionObj));
        CM(fv, "currentVersionOfItemAtURL:", +[](ObjcClass* c, SEL, void* url) -> void* {
            if (!url) return nullptr;
            const std::string p = host_path(url);
            darwin::DarwinStat st{};
            if (darwin_stat(p.c_str(), &st) != 0) return nullptr;
            auto* o = static_cast<FileVersionObj*>(objc::alloc_object(c, sizeof(FileVersionObj)));
            new (&o->url_str) std::string(p);
            o->mtime_abs = static_cast<double>(st.st_mtimespec.tv_sec) - kReferenceDateUnix;
            objc::set_object_dtor(o, +[](ObjcObject* x) { static_cast<FileVersionObj*>(x)->url_str.~basic_string(); });
            return objc::autorelease_object(o);
        });
        CM(fv, "unresolvedConflictVersionsOfItemAtURL:", +[](ObjcClass*, SEL, void*) -> void* {
            return objc::autorelease_object(new_array());
        });
        M(fv, "URL", +[](FileVersionObj* self, SEL) -> void* {
            return self ? objc::autorelease_object(static_cast<ObjcObject*>(nsurl_fileURLWithPath(g_cls_nsurl, nullptr, make_nsstring(self->url_str)))) : nullptr;
        });
        M(fv, "modificationDate", +[](FileVersionObj* self, SEL) -> void* {
            ObjcClass* dt = objc::lookup_class("NSDate");
            if (!self || !dt) return nullptr;
            auto* d = static_cast<NSDateObj*>(objc::alloc_object(dt, sizeof(NSDateObj)));
            d->abs_time = self->mtime_abs;
            return objc::autorelease_object(d);
        });
        M(fv, "localizedName", +[](FileVersionObj* self, SEL) -> void* {
            if (!self) return nullptr;
            const size_t sl = self->url_str.rfind('/');
            return objc::autorelease_object(make_nsstring(sl == std::string::npos ? self->url_str : self->url_str.substr(sl + 1)));
        });
        M(fv, "localizedNameOfSavingComputer", +[](ObjcObject*, SEL) -> void* {
            return objc::autorelease_object(make_nsstring("Android"));
        });
        M(fv, "isConflict", +[](ObjcObject*, SEL) -> bool { return false; });

        ObjcClass* fc = cls_or_new("NSFileCoordinator", nsobj);
        CM(fc, "addFilePresenter:", +[](ObjcClass*, SEL, void*) {});
        CM(fc, "removeFilePresenter:", +[](ObjcClass*, SEL, void*) {});
        M(fc, "initWithFilePresenter:", +[](ObjcObject* self, SEL, void*) -> void* { return self; });
        M(fc, "coordinateReadingItemAtURL:options:error:byAccessor:", +[](ObjcObject*, SEL, void* url, uint64_t, void** err, void* blk) {
            if (err) *err = nullptr;
            struct Blk { void* isa; int32_t flags; int32_t reserved; void (*invoke)(void*, void*); };
            if (auto* b = static_cast<Blk*>(blk); b && b->invoke) b->invoke(b, url);
        });
        M(fc, "coordinateWritingItemAtURL:options:error:byAccessor:", +[](ObjcObject*, SEL, void* url, uint64_t, void** err, void* blk) {
            if (err) *err = nullptr;
            struct Blk { void* isa; int32_t flags; int32_t reserved; void (*invoke)(void*, void*); };
            if (auto* b = static_cast<Blk*>(blk); b && b->invoke) b->invoke(b, url);
        });
    }

    // --- NSAppleEventManager (Apple events do not exist here: handlers are accepted and never called) -------------
    ObjcClass* aem = cls_or_new("NSAppleEventManager", nsobj);
    CM(aem, "sharedAppleEventManager", +[](ObjcClass* c, SEL) -> void* {
        static ObjcObject* s_mgr = objc::alloc_object(c, sizeof(ObjcObject));
        return s_mgr;
    });
    M(aem, "setEventHandler:andSelector:forEventClass:andEventID:", +[](void*, SEL, void*, SEL, uint32_t, uint32_t) {});
    M(aem, "removeEventHandlerForEventClass:andEventID:", +[](void*, SEL, uint32_t, uint32_t) {});

    // --- NSException -----------------------------------------------------------------------------------------------
    ObjcClass* exc = cls_or_new("NSException", nsobj);
    CM(exc, "raise:format:", &ue4_fw_exc_raise_format);
    // +exceptionWithName:reason:userInfo: / -raise (Project Zomboid's JavaAppLauncher, 0.2.42: "JRELoadError" when no
    // JLI_Launch was found; nil came back and the launcher crashed later on). -raise ends the game with the name and
    // the reason in the log, as +raise:format: does: no Objective-C exception is thrown across the runtime.
    struct ExceptionObj : ObjcObject {
        void* name;
        void* reason;
        void* user_info;
    };
    CM(exc, "exceptionWithName:reason:userInfo:", +[](ObjcClass* c, SEL, void* name, void* reason, void* info) -> void* {
        auto* e = static_cast<ExceptionObj*>(objc::alloc_object(c, sizeof(ExceptionObj)));
        e->name = name ? fw_msg(name, "copy") : nullptr;
        e->reason = reason ? fw_msg(reason, "copy") : nullptr;
        e->user_info = info;
        return objc::autorelease_object(e);
    });
    M(exc, "name", +[](ObjcObject* self, SEL) -> void* { return static_cast<ExceptionObj*>(self)->name; });
    M(exc, "reason", +[](ObjcObject* self, SEL) -> void* { return static_cast<ExceptionObj*>(self)->reason; });
    M(exc, "userInfo", +[](ObjcObject* self, SEL) -> void* { return static_cast<ExceptionObj*>(self)->user_info; });
    M(exc, "raise", +[](ObjcObject* self, SEL) {
        auto* e = static_cast<ExceptionObj*>(self);
        MLR_LOGE(kTag, "-[NSException raise] name '%s' reason \"%s\" (called from %p): the game raised an Objective-C "
                 "exception", cf_string_utf8(e->name).c_str(), cf_string_utf8(e->reason).c_str(),
                 __builtin_return_address(0));
        flush_log();
        std::abort();
    });

    register_text_input(resolver);
#undef M
#undef CM
    register_appkit_files_and_images(resolver);
    MLR_LOGI(kTag, "Foundation for UE4 registered (NSObject / NSString / NSNumber / NSArray / NSDictionary / "
             "NSFileManager / NSProcessInfo / NSError / NSURL / NSBundle / NSLocale / NSUserDefaults / NSCondition; "
             "NSImage / NSBitmapImageRep / NSFileHandle / NSPipe / NSWorkspace)");
}

}  // namespace

void register_foundation_extras(loader::SymbolResolver& resolver) {
    register_foundation_extras_impl(resolver);
    register_app_extras(resolver);
    register_foundation_more(resolver);
    register_controls(resolver);
    auto reg_cf = [&](const char* name, auto ptr) {
        resolver.register_host_library_symbol("CoreFoundation", name, reinterpret_cast<void*>(ptr));
    };
    reg_cf("_CFDictionaryCreateMutable", &cf_dict_create_mutable);
    reg_cf("_CFDictionaryCreateMutableCopy", &cf_dict_create_mutable_copy);
    reg_cf("_CFAbsoluteTimeGetCurrent", &reference_date_now);
    reg_cf("_CFUserNotificationDisplayAlert", &cf_user_notification_display_alert);
    reg_cf("_CFDictionarySetValue", &cf_dict_set_value);
    reg_cf("_CFDictionaryAddValue", &cf_dict_add_value);
    reg_cf("_CFDictionaryContainsKey", &cf_dict_contains_key);
    reg_cf("_CFDictionaryApplyFunction", &cf_dict_apply);
    reg_cf("_CFNumberCreate", &cf_number_create);
    reg_cf("_CFBooleanGetValue", &cf_boolean_get_value);
    reg_cf("_CFEqual", &cf_equal);
    // NSLog that formats its arguments (the core's prints the format string only): UE4 writes its whole log through
    // NSLog(@"[UE4] %s", ...), and the engine module's observer reads the fatal-error text from those lines.
    resolver.register_host_library_symbol("Foundation", "_NSLog", reinterpret_cast<void*>(&ue4_fw_nslog));
}

