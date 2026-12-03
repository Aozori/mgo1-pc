// The player's disc 2 image: identification, integrity check against the shipped
// manifest (file sizes and SHA-1 hashes, disc_manifest.inc), and building the game's
// executable from it (MGS/NET/MGS3_N.ELF unpacked as its own loader stub does).
// Used by the launcher through mgo1-run --verify-disc / --build-game.
#pragma once
#include <cstdint>
#include <functional>
#include <string>
#include <vector>

struct Iso;

// Progress: bytes done of total (called now and then).
using DiscProgress = std::function<void(uint64_t done, uint64_t total)>;

// The disc is MGS3 Subsistence disc 2 (NTSC-U, SLUS-21243): SYSTEM.CNF boots SLUS_212.43
// and MGS/NET/MGS3_N.ELF is there. err says what's wrong otherwise.
bool disc_identify(Iso& iso, std::string& err);

struct DiscCheck {
    std::string path;      // as in the manifest ("/MGS/NET/MGS3_N.ELF")
    bool found = false, size_ok = false, hash_ok = false;
};
// Every file of the manifest hashed and compared; true when all match.
bool disc_verify(Iso& iso, std::vector<DiscCheck>& out, const DiscProgress& progress);

// MGS3_N.ELF unpacked (inflate + the stub's checksum fix) into the image mgo1-run loads at
// 0x00100000, checked against the manifest's hash.
bool disc_build_exe(Iso& iso, std::vector<uint8_t>& image, std::string& err);

// SHA-1 (Windows' bcrypt), lowercase hex.
std::string sha1_hex(const void* data, size_t n);
