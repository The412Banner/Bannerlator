#pragma once

// The signature of a Mac program or .app bundle, read and checked here: what Security's SecCode / SecStaticCode calls
// need. No trust store and no system service: the question answered is the one a program asks of its own update, "was
// this signed by whoever signed me, and is it whole?". See verify() for what that covers.

#include <cstdint>
#include <string>
#include <vector>

namespace machlator::frameworks::codesign {

struct CodeDirectory {
    std::vector<uint8_t> bytes;  // the whole blob: what the signature and the cdhash are made of
    uint8_t hash_type = 0;       // 1 SHA-1, 2 SHA-256, 3 SHA-256 cut to 20 bytes, 4 SHA-384
    uint8_t hash_size = 0;
    uint32_t page_shift = 0;     // 0: the whole code is one page
    uint32_t hash_offset = 0, special_slots = 0, code_slots = 0;
    uint64_t code_limit = 0;
    std::string identifier, team;
};

struct Code {
    std::string path;        // as asked for: a program or a bundle
    std::string program;     // the executable
    std::string contents;    // "<bundle>/Contents"; "" for a program of its own
    uint64_t slice = 0;      // where the arm64 program starts in the file
    std::vector<CodeDirectory> directories;         // the first one is what the signature covers
    std::vector<uint8_t> cms;                       // the signature itself; empty: signed for this Mac only ("ad hoc")
    std::vector<std::vector<uint8_t>> certificates; // of the signature, DER
    const std::string& identifier() const { return directories[0].identifier; }
    const std::string& team() const { return directories[0].team; }
};

// Reads the signature of a program or bundle; nothing is checked yet. false: not signed or not readable (`why`).
// `program_of_bundle` finds the executable of a bundle's "Contents".
bool read_code(const std::string& path, std::string (*program_of_bundle)(const std::string& contents), Code* out,
               std::string* why);

// What verify() reads again besides the signature. `executable`: every page of the program; `resources`: every file
// CodeResources seals (a UE game's bundle seals its paks: tens of GB). Info.plist and CodeResources themselves are
// always checked, they are small. Security's kSecCSDoNotValidateExecutable / kSecCSDoNotValidateResources turn them off.
struct Checks {
    bool executable = true;
    bool resources = true;
};

// The program is exactly what was signed (every page, Info.plist, every sealed resource, as far as `checks` asks), the
// signature over it is genuine, its certificate is `signer`'s, or a newer one issued to the same team by the authority
// that issued `signer`'s, and identifier and team are the same.
bool verify(const Code& code, const Code& signer, std::string* why, Checks checks = {});

// RSA signature check (PKCS #1 v1.5), for the tests: hash_type as in CodeDirectory.
bool rsa_verify(const std::vector<uint8_t>& modulus, const std::vector<uint8_t>& exponent, const std::vector<uint8_t>& signature,
                int hash_type, const std::vector<uint8_t>& digest);

}  // namespace machlator::frameworks::codesign
