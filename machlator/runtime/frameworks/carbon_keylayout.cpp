#include "carbon_keylayout.hpp"

#include <algorithm>
#include <cstring>
#include <map>
#include <string>

namespace machlator::frameworks {
namespace {

// 'uchr' formats (UnicodeUtilities.h).
constexpr uint16_t kUCKeyLayoutHeaderFormat = 0x1002;
constexpr uint16_t kUCKeyModifiersToTableNumFormat = 0x2001;
constexpr uint16_t kUCKeyToCharTableIndexFormat = 0x3001;
constexpr uint16_t kUCKeyStateRecordsIndexFormat = 0x4001;
constexpr uint16_t kUCKeyStateTerminatorsFormat = 0x5001;
constexpr uint16_t kUCKeyStateEntryTerminalFormat = 0x0001;
constexpr uint16_t kUCKeyStateEntryRangeFormat = 0x0002;
constexpr uint16_t kNoOutput = 0xFFFF;
constexpr uint16_t kStateIndexFlag = 0x4000;
constexpr int kTableSize = 128;

// Table numbers: plain, shift, caps lock, option, shift-option, control.
enum { kPlain, kShift, kCaps, kOption, kShiftOption, kControl, kTables };

// U.S. ANSI keys: virtual key code -> (no modifier, shift).
struct KeyChars {
    int code;
    uint16_t plain, shift;
};
constexpr KeyChars kUsKeys[] = {
    {0, 'a', 'A'},   {1, 's', 'S'},   {2, 'd', 'D'},  {3, 'f', 'F'},   {4, 'h', 'H'},   {5, 'g', 'G'},
    {6, 'z', 'Z'},   {7, 'x', 'X'},   {8, 'c', 'C'},  {9, 'v', 'V'},   {10, 0xA7, 0xB1}, {11, 'b', 'B'},
    {12, 'q', 'Q'},  {13, 'w', 'W'},  {14, 'e', 'E'}, {15, 'r', 'R'},  {16, 'y', 'Y'},  {17, 't', 'T'},
    {18, '1', '!'},  {19, '2', '@'},  {20, '3', '#'}, {21, '4', '$'},  {22, '6', '^'},  {23, '5', '%'},
    {24, '=', '+'},  {25, '9', '('},  {26, '7', '&'}, {27, '-', '_'},  {28, '8', '*'},  {29, '0', ')'},
    {30, ']', '}'},  {31, 'o', 'O'},  {32, 'u', 'U'}, {33, '[', '{'},  {34, 'i', 'I'},  {35, 'p', 'P'},
    {36, '\r', '\r'}, {37, 'l', 'L'}, {38, 'j', 'J'}, {39, '\'', '"'}, {40, 'k', 'K'},  {41, ';', ':'},
    {42, '\\', '|'}, {43, ',', '<'},  {44, '/', '?'}, {45, 'n', 'N'},  {46, 'm', 'M'},  {47, '.', '>'},
    {48, '\t', '\t'}, {49, ' ', ' '}, {50, '`', '~'}, {51, 0x08, 0x08}, {53, 0x1B, 0x1B},
    // keypad
    {65, '.', '.'}, {67, '*', '*'}, {69, '+', '+'}, {71, 0x1B, 0x1B}, {75, '/', '/'}, {76, 0x03, 0x03},
    {78, '-', '-'}, {81, '=', '='}, {82, '0', '0'}, {83, '1', '1'}, {84, '2', '2'}, {85, '3', '3'},
    {86, '4', '4'}, {87, '5', '5'}, {88, '6', '6'}, {89, '7', '7'}, {91, '8', '8'}, {92, '9', '9'},
    // function keys (kFunctionKeyCharCode), help, home, page up, forward delete, end, page down, arrows
    {96, 0x10, 0x10}, {97, 0x10, 0x10}, {98, 0x10, 0x10}, {99, 0x10, 0x10}, {100, 0x10, 0x10}, {101, 0x10, 0x10},
    {103, 0x10, 0x10}, {105, 0x10, 0x10}, {106, 0x10, 0x10}, {107, 0x10, 0x10}, {109, 0x10, 0x10},
    {111, 0x10, 0x10}, {113, 0x10, 0x10}, {118, 0x10, 0x10}, {120, 0x10, 0x10}, {122, 0x10, 0x10},
    {114, 0x05, 0x05}, {115, 0x01, 0x01}, {116, 0x0B, 0x0B}, {117, 0x7F, 0x7F}, {119, 0x04, 0x04},
    {121, 0x0C, 0x0C}, {123, 0x1C, 0x1C}, {124, 0x1D, 0x1D}, {125, 0x1F, 0x1F}, {126, 0x1E, 0x1E},
};

// Option and shift-option on the U.S. layout (letters, digits, punctuation).
struct OptChars {
    int code;
    uint16_t option, shift_option;
};
constexpr OptChars kUsOption[] = {
    {0, 0xE5, 0xC5},   {1, 0xDF, 0xCD},   {2, 0x2202, 0xCE}, {3, 0x192, 0xCF},  {4, 0x2D9, 0xD3},
    {5, 0xA9, 0x2DD},  {6, 0x3A9, 0xB8},  {7, 0x2248, 0x2DB}, {8, 0xE7, 0xC7},  {9, 0x221A, 0x25CA},
    {11, 0x222B, 0x131}, {12, 0x153, 0x152}, {13, 0x2211, 0x201E}, {15, 0xAE, 0x2030}, {16, 0xA5, 0xC1},
    {17, 0x2020, 0x2C7}, {18, 0xA1, 0x2044}, {19, 0x2122, 0x20AC}, {20, 0xA3, 0x2039}, {21, 0xA2, 0x203A},
    {22, 0xA7, 0xFB02}, {23, 0x221E, 0xFB01}, {24, 0x2260, 0xB1}, {25, 0xAA, 0xB7}, {26, 0xB6, 0x2021},
    {27, 0x2013, 0x2014}, {28, 0x2022, 0xB0}, {29, 0xBA, 0x201A}, {30, 0x2018, 0x2019}, {31, 0xF8, 0xD8},
    {33, 0x201C, 0x201D}, {35, 0x3C0, 0x220F}, {37, 0xAC, 0xD2}, {38, 0x2206, 0xD4}, {39, 0xE6, 0xC6},
    {40, 0x2DA, 0xF8FF}, {41, 0x2026, 0xDA}, {42, 0xAB, 0xBB}, {43, 0x2264, 0xAF}, {44, 0xF7, 0xBF},
    {46, 0xB5, 0xC2}, {47, 0x2265, 0x2D8},
    // shift-option on the dead-key letters gives the accent itself
    {14, 0, 0xB4}, {50, 0, '`'}, {34, 0, 0x2C6}, {32, 0, 0xA8}, {45, 0, 0x2DC},
};

// Dead keys (option-e, option-`, option-i, option-u, option-n): state n, its terminator and what it makes of a letter.
struct DeadKey {
    int code;
    uint16_t terminator;
    const char16_t* pairs;  // base, composed, base, composed, ...
};
constexpr DeadKey kDeadKeys[] = {
    {14, 0xB4, u"aáeéiíoóuúyýAÁEÉIÍOÓUÚYÝ"},
    {50, '`', u"aàeèiìoòuùAÀEÈIÌOÒUÙ"},
    {34, 0x2C6, u"aâeêiîoôuûAÂEÊIÎOÔUÛ"},
    {32, 0xA8, u"aäeëiïoöuüyÿAÄEËIÏOÖUÜYŸ"},
    {45, 0x2DC, u"aãnñoõAÃNÑOÕ"},
};
constexpr int kDeadCount = sizeof(kDeadKeys) / sizeof(kDeadKeys[0]);

void put16(std::vector<uint8_t>& b, size_t off, uint16_t v) { std::memcpy(b.data() + off, &v, 2); }
void put32(std::vector<uint8_t>& b, size_t off, uint32_t v) { std::memcpy(b.data() + off, &v, 4); }
void app16(std::vector<uint8_t>& b, uint16_t v) {
    b.resize(b.size() + 2);
    put16(b, b.size() - 2, v);
}
void app32(std::vector<uint8_t>& b, uint32_t v) {
    b.resize(b.size() + 4);
    put32(b, b.size() - 4, v);
}
void align4(std::vector<uint8_t>& b) {
    while (b.size() % 4) b.push_back(0);
}

std::vector<uint8_t> build_us_uchr() {
    uint16_t tables[kTables][kTableSize];
    for (auto& t : tables) {
        for (auto& c : t) c = kNoOutput;
    }
    for (const KeyChars& k : kUsKeys) {
        tables[kPlain][k.code] = k.plain;
        tables[kShift][k.code] = k.shift;
        const bool letter = k.plain >= 'a' && k.plain <= 'z';
        tables[kCaps][k.code] = letter ? k.shift : k.plain;
        tables[kOption][k.code] = k.plain;
        tables[kShiftOption][k.code] = k.shift;
        uint16_t ctl = k.plain;
        if (letter) ctl = static_cast<uint16_t>(k.plain & 0x1F);
        else if (k.plain == '[') ctl = 0x1B;
        else if (k.plain == '\\') ctl = 0x1C;
        else if (k.plain == ']') ctl = 0x1D;
        tables[kControl][k.code] = ctl;
    }
    for (const OptChars& o : kUsOption) {
        if (o.option) tables[kOption][o.code] = o.option;
        if (o.shift_option) tables[kShiftOption][o.code] = o.shift_option;
    }

    // State records: one per character that a dead key changes (and space, which gives the accent alone), one per
    // dead key. Each output that is such a character becomes a state-record index.
    struct Record {
        uint16_t zero_char, zero_next;
        std::vector<std::pair<uint16_t, uint16_t>> entries;  // state, character
    };
    std::vector<Record> records;
    std::map<uint16_t, uint16_t> record_of_char;
    for (int s = 0; s < kDeadCount; ++s) {
        for (const char16_t* p = kDeadKeys[s].pairs; p[0] && p[1]; p += 2) {
            const uint16_t base = p[0];
            auto it = record_of_char.find(base);
            if (it == record_of_char.end()) {
                it = record_of_char.emplace(base, static_cast<uint16_t>(records.size())).first;
                records.push_back(Record{base, 0, {}});
            }
            records[it->second].entries.emplace_back(static_cast<uint16_t>(s + 1), static_cast<uint16_t>(p[1]));
        }
    }
    {
        const auto idx = static_cast<uint16_t>(records.size());
        record_of_char[' '] = idx;
        Record space{' ', 0, {}};
        for (int s = 0; s < kDeadCount; ++s) space.entries.emplace_back(static_cast<uint16_t>(s + 1), kDeadKeys[s].terminator);
        records.push_back(space);
    }
    for (auto& t : tables) {
        for (auto& c : t) {
            auto it = record_of_char.find(c);
            if (c != kNoOutput && it != record_of_char.end()) c = static_cast<uint16_t>(kStateIndexFlag | it->second);
        }
    }
    for (int s = 0; s < kDeadCount; ++s) {
        tables[kOption][kDeadKeys[s].code] = static_cast<uint16_t>(kStateIndexFlag | records.size());
        records.push_back(Record{0, static_cast<uint16_t>(s + 1), {}});
    }

    std::vector<uint8_t> b(40, 0);
    put16(b, 0, kUCKeyLayoutHeaderFormat);
    put16(b, 2, 0x0100);  // data version
    put32(b, 4, 0);       // no feature info
    put32(b, 8, 1);       // one keyboard type range: every type
    put32(b, 12, 0);
    put32(b, 16, 0xFFFFFFFF);
    // modifiers -> table: index = the modifier byte (cmd 1, shift 2, caps lock 4, option 8, control 16)
    put32(b, 20, static_cast<uint32_t>(b.size()));
    app16(b, kUCKeyModifiersToTableNumFormat);
    app16(b, kPlain);
    app32(b, 32);
    for (int m = 0; m < 32; ++m) {
        const bool shift = m & 2, caps = m & 4, option = m & 8, control = m & 16;
        uint8_t t = kPlain;
        if (control) t = kControl;
        else if (option) t = shift ? kShiftOption : kOption;
        else if (shift) t = kShift;
        else if (caps) t = kCaps;
        b.push_back(t);
    }
    align4(b);
    put32(b, 24, static_cast<uint32_t>(b.size()));
    const size_t index_at = b.size();
    app16(b, kUCKeyToCharTableIndexFormat);
    app16(b, kTableSize);
    app32(b, kTables);
    for (int t = 0; t < kTables; ++t) app32(b, 0);
    for (int t = 0; t < kTables; ++t) {
        put32(b, index_at + 8 + 4 * t, static_cast<uint32_t>(b.size()));
        for (int k = 0; k < kTableSize; ++k) app16(b, tables[t][k]);
    }
    align4(b);
    put32(b, 28, static_cast<uint32_t>(b.size()));
    const size_t rec_index_at = b.size();
    app16(b, kUCKeyStateRecordsIndexFormat);
    app16(b, static_cast<uint16_t>(records.size()));
    for (size_t r = 0; r < records.size(); ++r) app32(b, 0);
    for (size_t r = 0; r < records.size(); ++r) {
        put32(b, rec_index_at + 4 + 4 * r, static_cast<uint32_t>(b.size()));
        app16(b, records[r].zero_char);
        app16(b, records[r].zero_next);
        app16(b, static_cast<uint16_t>(records[r].entries.size()));
        app16(b, kUCKeyStateEntryTerminalFormat);
        for (const auto& [state, ch] : records[r].entries) {
            app16(b, state);
            app16(b, ch);
        }
        align4(b);
    }
    put32(b, 32, static_cast<uint32_t>(b.size()));
    app16(b, kUCKeyStateTerminatorsFormat);
    app16(b, kDeadCount);
    for (const DeadKey& d : kDeadKeys) app16(b, d.terminator);
    align4(b);
    put32(b, 36, 0);  // no key sequences
    return b;
}

uint16_t rd16(const uint8_t* p, size_t off) {
    uint16_t v;
    std::memcpy(&v, p + off, 2);
    return v;
}
uint32_t rd32(const uint8_t* p, size_t off) {
    uint32_t v;
    std::memcpy(&v, p + off, 4);
    return v;
}

}  // namespace

const std::vector<uint8_t>& us_keyboard_uchr() {
    static const std::vector<uint8_t> s_layout = build_us_uchr();
    return s_layout;
}

int32_t uc_key_translate(const void* layout, uint16_t key_code, uint16_t key_action, uint32_t modifier_key_state,
                         uint32_t keyboard_type, uint32_t options, uint32_t* dead_key_state, unsigned long max_length,
                         unsigned long* actual_length, uint16_t* chars) {
    constexpr int32_t kParamErr = -50;
    constexpr uint16_t kActionUp = 1, kActionDisplay = 3;
    constexpr uint32_t kNoDeadKeys = 1;
    if (!layout || !dead_key_state || !actual_length || (max_length && !chars)) return kParamErr;
    const auto* p = static_cast<const uint8_t*>(layout);
    if (rd16(p, 0) != kUCKeyLayoutHeaderFormat) return kParamErr;
    *actual_length = 0;
    // Keyboard type ranges: the first that holds the type, else the first.
    const uint32_t type_count = rd32(p, 8);
    if (type_count == 0) return kParamErr;
    size_t th = 12;
    for (uint32_t i = 0; i < type_count; ++i) {
        const size_t e = 12 + 28 * i;
        if (keyboard_type >= rd32(p, e) && keyboard_type <= rd32(p, e + 4)) {
            th = e;
            break;
        }
    }
    const uint32_t mods_off = rd32(p, th + 8), index_off = rd32(p, th + 12), records_off = rd32(p, th + 16),
                   terms_off = rd32(p, th + 20);
    if (key_action == kActionUp) return 0;  // a key going up types nothing

    const uint32_t mod_count = rd32(p, mods_off + 4);
    const uint32_t mod_byte = modifier_key_state & 0xFF;
    const uint8_t table = mod_byte < mod_count ? p[mods_off + 8 + mod_byte] : static_cast<uint8_t>(rd16(p, mods_off + 2));
    const uint16_t table_size = rd16(p, index_off + 2);
    const uint32_t table_count = rd32(p, index_off + 4);
    const uint32_t t = table < table_count ? table : 0;
    const uint32_t table_at = rd32(p, index_off + 8 + 4 * t);
    const uint16_t out = key_code < table_size ? rd16(p, table_at + 2 * key_code) : kNoOutput;

    std::u16string text;
    uint32_t state = (options & kNoDeadKeys) ? 0 : *dead_key_state;
    const uint16_t term_count = terms_off ? rd16(p, terms_off + 2) : 0;
    auto terminator = [&](uint32_t s) -> uint16_t {
        return (s >= 1 && s <= term_count) ? rd16(p, terms_off + 4 + 2 * (s - 1)) : kNoOutput;
    };
    auto emit = [&](uint16_t c) {
        if (c != kNoOutput && c != 0xFFFE && c != 0) text.push_back(static_cast<char16_t>(c));
    };
    const bool display = key_action == kActionDisplay;
    if ((out & 0xC000) == kStateIndexFlag && records_off) {
        const uint32_t rec = rd32(p, records_off + 4 + 4 * (out & 0x3FFF));
        const uint16_t zero_char = rd16(p, rec), zero_next = rd16(p, rec + 2);
        const uint16_t entry_count = rd16(p, rec + 4), entry_format = rd16(p, rec + 6);
        bool done = false;
        if (state != 0 && !display) {
            for (uint16_t i = 0; i < entry_count && !done; ++i) {
                if (entry_format == kUCKeyStateEntryRangeFormat) {
                    // {curStateStart, curStateRange, deltaMultiplier, charData, nextState}
                    const size_t e = rec + 8 + 8 * i;
                    const uint16_t start = rd16(p, e), range = p[e + 2], mult = p[e + 3];
                    if (state >= start && state <= static_cast<uint32_t>(start + range)) {
                        emit(static_cast<uint16_t>(rd16(p, e + 4) + (state - start) * mult));
                        state = rd16(p, e + 6);
                        done = true;
                    }
                } else if (rd16(p, rec + 8 + 4 * i) == state) {
                    emit(rd16(p, rec + 8 + 4 * i + 2));
                    state = 0;
                    done = true;
                }
            }
            if (!done) {  // no entry for this state: its terminator, then the key as from state 0
                emit(terminator(state));
                state = 0;
            }
        }
        if (!done) {
            if (zero_next != 0) {
                if (display || (options & kNoDeadKeys)) emit(terminator(zero_next));
                else state = zero_next;
            } else {
                emit(zero_char);
            }
        }
    } else {
        if (state != 0 && !display) {
            emit(terminator(state));
            state = 0;
        }
        if ((out & 0xC000) == 0 || out >= 0xC000) emit(out);
    }
    if (!display && !(options & kNoDeadKeys)) *dead_key_state = state;
    const unsigned long n = std::min<unsigned long>(text.size(), max_length);
    for (unsigned long i = 0; i < n; ++i) chars[i] = static_cast<uint16_t>(text[i]);
    *actual_length = n;
    return 0;
}

}  // namespace machlator::frameworks
