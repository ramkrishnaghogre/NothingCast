#include "crypto.hpp"
#include "protocol.hpp"

#include <windows.h>
#include <bcrypt.h>
#include <wincrypt.h>

#include <algorithm>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <sstream>

#ifndef NT_SUCCESS
#define NT_SUCCESS(Status) (((NTSTATUS)(Status)) >= 0)
#endif

namespace nc {

static std::filesystem::path getAppDataDir() {
    wchar_t buf[MAX_PATH]{};
    DWORD n = GetEnvironmentVariableW(L"LOCALAPPDATA", buf, MAX_PATH);
    std::filesystem::path dir = (n > 0) ? std::filesystem::path(buf) / L"NothingCast" : std::filesystem::path(L".");
    std::filesystem::create_directories(dir);
    return dir;
}

static bool dpapiProtect(const std::vector<uint8_t>& plain, std::vector<uint8_t>& enc) {
    DATA_BLOB in{ static_cast<DWORD>(plain.size()), const_cast<BYTE*>(plain.data()) };
    DATA_BLOB out{};
    if (!CryptProtectData(&in, L"NothingCast", nullptr, nullptr, nullptr, CRYPTPROTECT_UI_FORBIDDEN, &out))
        return false;
    enc.assign(out.pbData, out.pbData + out.cbData);
    LocalFree(out.pbData);
    return true;
}

static bool dpapiUnprotect(const std::vector<uint8_t>& enc, std::vector<uint8_t>& plain) {
    DATA_BLOB in{ static_cast<DWORD>(enc.size()), const_cast<BYTE*>(enc.data()) };
    DATA_BLOB out{};
    if (!CryptUnprotectData(&in, nullptr, nullptr, nullptr, nullptr, CRYPTPROTECT_UI_FORBIDDEN, &out))
        return false;
    plain.assign(out.pbData, out.pbData + out.cbData);
    LocalFree(out.pbData);
    return true;
}

static bool extractPublicPointFromBlob(const std::vector<uint8_t>& blob, std::array<uint8_t, 65>& out) {
    if (blob.size() < sizeof(BCRYPT_ECCKEY_BLOB) + 64) return false;
    auto* hdr = reinterpret_cast<const BCRYPT_ECCKEY_BLOB*>(blob.data());
    if (hdr->cbKey != 32) return false;
    out[0] = 0x04;
    memcpy(out.data() + 1, blob.data() + sizeof(BCRYPT_ECCKEY_BLOB), 64);
    return true;
}

std::string Crypto::toHex(const uint8_t* data, size_t len) {
    static const char* d = "0123456789abcdef";
    std::string out;
    out.reserve(len * 2);
    for (size_t i = 0; i < len; ++i) {
        out.push_back(d[(data[i] >> 4) & 0xF]);
        out.push_back(d[data[i] & 0xF]);
    }
    return out;
}

bool Crypto::fromHex(const std::string& hex, std::vector<uint8_t>& out) {
    if (hex.size() % 2 != 0) return false;
    out.resize(hex.size() / 2);
    auto nibble = [](char c) -> int {
        if (c >= '0' && c <= '9') return c - '0';
        if (c >= 'a' && c <= 'f') return c - 'a' + 10;
        if (c >= 'A' && c <= 'F') return c - 'A' + 10;
        return -1;
    };
    for (size_t i = 0; i < out.size(); ++i) {
        int hi = nibble(hex[i * 2]);
        int lo = nibble(hex[i * 2 + 1]);
        if (hi < 0 || lo < 0) return false;
        out[i] = static_cast<uint8_t>((hi << 4) | lo);
    }
    return true;
}

bool Crypto::constantTimeEq(const uint8_t* a, const uint8_t* b, size_t len) {
    uint8_t diff = 0;
    for (size_t i = 0; i < len; ++i) diff |= static_cast<uint8_t>(a[i] ^ b[i]);
    return diff == 0;
}

std::string Crypto::randomPin6() {
    uint32_t v = 0;
    BCryptGenRandom(nullptr, reinterpret_cast<PUCHAR>(&v), sizeof(v), BCRYPT_USE_SYSTEM_PREFERRED_RNG);
    char buf[16]{};
    snprintf(buf, sizeof(buf), "%06u", v % 1000000u);
    return std::string(buf);
}

std::array<uint8_t, 12> Crypto::buildNonce(const std::array<uint8_t, 4>& prefix, uint64_t seq) {
    std::array<uint8_t, 12> nonce{};
    memcpy(nonce.data(), prefix.data(), 4);
    writeBE64(nonce.data() + 4, seq);
    return nonce;
}

std::array<uint8_t, 32> Crypto::sha256(const uint8_t* data, size_t len) {
    std::array<uint8_t, 32> out{};
    BCRYPT_ALG_HANDLE hAlg = nullptr;
    if (NT_SUCCESS(BCryptOpenAlgorithmProvider(&hAlg, BCRYPT_SHA256_ALGORITHM, nullptr, 0))) {
        BCryptHash(hAlg, nullptr, 0, const_cast<PUCHAR>(data), static_cast<ULONG>(len), out.data(), 32);
        BCryptCloseAlgorithmProvider(hAlg, 0);
    }
    return out;
}

std::string Crypto::sha256Hex(const uint8_t* data, size_t len) {
    auto h = sha256(data, len);
    return toHex(h.data(), h.size());
}

std::array<uint8_t, 32> Crypto::hmacSha256(const uint8_t* key, size_t keyLen, const uint8_t* data, size_t dataLen) {
    std::array<uint8_t, 32> out{};
    BCRYPT_ALG_HANDLE hAlg = nullptr;
    if (NT_SUCCESS(BCryptOpenAlgorithmProvider(&hAlg, BCRYPT_SHA256_ALGORITHM, nullptr, BCRYPT_ALG_HANDLE_HMAC_FLAG))) {
        BCryptHash(hAlg, const_cast<PUCHAR>(key), static_cast<ULONG>(keyLen),
                   const_cast<PUCHAR>(data), static_cast<ULONG>(dataLen), out.data(), 32);
        BCryptCloseAlgorithmProvider(hAlg, 0);
    }
    return out;
}

std::vector<uint8_t> Crypto::hkdfSha256(const uint8_t* ikm, size_t ikmLen,
                                        const uint8_t* salt, size_t saltLen,
                                        const uint8_t* info, size_t infoLen,
                                        size_t outLen) {
    uint8_t zeroSalt[32]{};
    const uint8_t* actualSalt = (saltLen == 0) ? zeroSalt : salt;
    size_t actualSaltLen = (saltLen == 0) ? 32 : saltLen;
    auto prk = hmacSha256(actualSalt, actualSaltLen, ikm, ikmLen);

    std::vector<uint8_t> okm;
    okm.reserve(outLen);
    std::vector<uint8_t> prev;
    uint8_t counter = 1;
    while (okm.size() < outLen) {
        std::vector<uint8_t> input;
        input.reserve(prev.size() + infoLen + 1);
        input.insert(input.end(), prev.begin(), prev.end());
        input.insert(input.end(), info, info + infoLen);
        input.push_back(counter++);
        auto t = hmacSha256(prk.data(), prk.size(), input.data(), input.size());
        prev.assign(t.begin(), t.end());
        size_t take = std::min(size_t(32), outLen - okm.size());
        okm.insert(okm.end(), t.begin(), t.begin() + take);
    }
    return okm;
}

bool Crypto::loadOrCreateIdentity(IdentityKey& out) {
    auto path = getAppDataDir() / L"identity.bin";
    if (std::filesystem::exists(path)) {
        std::ifstream f(path, std::ios::binary);
        std::vector<uint8_t> enc((std::istreambuf_iterator<char>(f)), std::istreambuf_iterator<char>());
        std::vector<uint8_t> plain;
        if (dpapiUnprotect(enc, plain) && extractPublicPointFromBlob(plain, out.publicPoint)) {
            out.privateBlob = std::move(plain);
            out.fingerprintHex = sha256Hex(out.publicPoint.data(), out.publicPoint.size());
            return true;
        }
    }

    BCRYPT_ALG_HANDLE hAlg = nullptr;
    BCRYPT_KEY_HANDLE hKey = nullptr;
    if (!NT_SUCCESS(BCryptOpenAlgorithmProvider(&hAlg, BCRYPT_ECDSA_P256_ALGORITHM, nullptr, 0)))
        return false;
    bool ok = false;
    if (NT_SUCCESS(BCryptGenerateKeyPair(hAlg, &hKey, 256, 0)) &&
        NT_SUCCESS(BCryptFinalizeKeyPair(hKey, 0))) {
        DWORD sz = 0;
        if (NT_SUCCESS(BCryptExportKey(hKey, nullptr, BCRYPT_ECCPRIVATE_BLOB, nullptr, 0, &sz, 0))) {
            out.privateBlob.resize(sz);
            if (NT_SUCCESS(BCryptExportKey(hKey, nullptr, BCRYPT_ECCPRIVATE_BLOB, out.privateBlob.data(), sz, &sz, 0))) {
                if (extractPublicPointFromBlob(out.privateBlob, out.publicPoint)) {
                    out.fingerprintHex = sha256Hex(out.publicPoint.data(), out.publicPoint.size());
                    std::vector<uint8_t> enc;
                    if (dpapiProtect(out.privateBlob, enc)) {
                        std::ofstream f(path, std::ios::binary | std::ios::trunc);
                        f.write(reinterpret_cast<const char*>(enc.data()), enc.size());
                    }
                    ok = true;
                }
            }
        }
    }
    if (hKey) BCryptDestroyKey(hKey);
    BCryptCloseAlgorithmProvider(hAlg, 0);
    return ok;
}

bool Crypto::loadPairedClients(std::vector<PairedClient>& out) {
    out.clear();
    auto path = getAppDataDir() / L"paired.txt";
    std::ifstream f(path);
    if (!f) return false;
    std::string line;
    while (std::getline(f, line)) {
        auto sep = line.find(':');
        if (sep == std::string::npos) continue;
        std::string fp = line.substr(0, sep);
        std::string pubHex = line.substr(sep + 1);
        std::vector<uint8_t> pubBytes;
        if (fromHex(pubHex, pubBytes) && pubBytes.size() == 65) {
            PairedClient c;
            c.fingerprintHex = fp;
            memcpy(c.publicPoint.data(), pubBytes.data(), 65);
            out.push_back(c);
        }
    }
    return true;
}

bool Crypto::savePairedClient(const PairedClient& client) {
    std::vector<PairedClient> all;
    loadPairedClients(all);
    all.erase(std::remove_if(all.begin(), all.end(), [&](const PairedClient& c) {
        return c.fingerprintHex == client.fingerprintHex;
    }), all.end());
    all.push_back(client);
    auto path = getAppDataDir() / L"paired.txt";
    std::ofstream f(path, std::ios::trunc);
    if (!f) return false;
    for (const auto& c : all) {
        f << c.fingerprintHex << ":" << toHex(c.publicPoint.data(), c.publicPoint.size()) << "\n";
    }
    return true;
}

void Crypto::clearPairedClients() {
    auto path = getAppDataDir() / L"paired.txt";
    std::error_code ec;
    std::filesystem::remove(path, ec);
}

bool Crypto::generateEphemeralEcdh(std::vector<uint8_t>& privBlobOut, std::array<uint8_t, 65>& pubPointOut) {
    BCRYPT_ALG_HANDLE hAlg = nullptr;
    BCRYPT_KEY_HANDLE hKey = nullptr;
    if (!NT_SUCCESS(BCryptOpenAlgorithmProvider(&hAlg, BCRYPT_ECDH_P256_ALGORITHM, nullptr, 0)))
        return false;
    bool ok = false;
    if (NT_SUCCESS(BCryptGenerateKeyPair(hAlg, &hKey, 256, 0)) &&
        NT_SUCCESS(BCryptFinalizeKeyPair(hKey, 0))) {
        DWORD sz = 0;
        if (NT_SUCCESS(BCryptExportKey(hKey, nullptr, BCRYPT_ECCPRIVATE_BLOB, nullptr, 0, &sz, 0))) {
            privBlobOut.resize(sz);
            if (NT_SUCCESS(BCryptExportKey(hKey, nullptr, BCRYPT_ECCPRIVATE_BLOB, privBlobOut.data(), sz, &sz, 0))) {
                ok = extractPublicPointFromBlob(privBlobOut, pubPointOut);
            }
        }
    }
    if (hKey) BCryptDestroyKey(hKey);
    BCryptCloseAlgorithmProvider(hAlg, 0);
    return ok;
}

bool Crypto::computeEcdhSecret(const std::vector<uint8_t>& myPrivBlob,
                               const uint8_t* peerPubPoint65,
                               std::array<uint8_t, 32>& secretOut) {
    if (peerPubPoint65[0] != 0x04) return false;
    BCRYPT_ALG_HANDLE hAlg = nullptr;
    BCRYPT_KEY_HANDLE hMyKey = nullptr;
    BCRYPT_KEY_HANDLE hPeerKey = nullptr;
    BCRYPT_SECRET_HANDLE hSecret = nullptr;

    if (!NT_SUCCESS(BCryptOpenAlgorithmProvider(&hAlg, BCRYPT_ECDH_P256_ALGORITHM, nullptr, 0)))
        return false;

    bool ok = false;
    std::vector<uint8_t> peerBlob(sizeof(BCRYPT_ECCKEY_BLOB) + 64);
    auto* hdr = reinterpret_cast<BCRYPT_ECCKEY_BLOB*>(peerBlob.data());
    hdr->dwMagic = BCRYPT_ECDH_PUBLIC_P256_MAGIC;
    hdr->cbKey = 32;
    memcpy(peerBlob.data() + sizeof(BCRYPT_ECCKEY_BLOB), peerPubPoint65 + 1, 64);

    if (NT_SUCCESS(BCryptImportKeyPair(hAlg, nullptr, BCRYPT_ECCPRIVATE_BLOB, &hMyKey,
                                       const_cast<PUCHAR>(myPrivBlob.data()),
                                       static_cast<ULONG>(myPrivBlob.size()), 0)) &&
        NT_SUCCESS(BCryptImportKeyPair(hAlg, nullptr, BCRYPT_ECCPUBLIC_BLOB, &hPeerKey,
                                       peerBlob.data(), static_cast<ULONG>(peerBlob.size()), 0)) &&
        NT_SUCCESS(BCryptSecretAgreement(hMyKey, hPeerKey, &hSecret, 0))) {
        DWORD derived = 0;
        // BCRYPT_KDF_RAW_SECRET returns the X-coordinate in LITTLE-ENDIAN order!
        // Reverse it to match standard big-endian ECDH output (Java/Android JCA).
        std::array<uint8_t, 32> leSecret{};
        if (NT_SUCCESS(BCryptDeriveKey(hSecret, BCRYPT_KDF_RAW_SECRET, nullptr,
                                       leSecret.data(), 32, &derived, 0)) && derived == 32) {
            for (size_t i = 0; i < 32; ++i) secretOut[i] = leSecret[31 - i];
            ok = true;
        }
    }
    if (hSecret) BCryptDestroySecret(hSecret);
    if (hPeerKey) BCryptDestroyKey(hPeerKey);
    if (hMyKey) BCryptDestroyKey(hMyKey);
    BCryptCloseAlgorithmProvider(hAlg, 0);
    return ok;
}

std::array<uint8_t, 32> Crypto::derivePairKey(const std::array<uint8_t, 32>& sharedSecret, const std::string& pin) {
    std::string salt = "NothingCast-v1-pair" + pin;
    const char* info = "pair-auth";
    auto k = hkdfSha256(sharedSecret.data(), 32,
                        reinterpret_cast<const uint8_t*>(salt.data()), salt.size(),
                        reinterpret_cast<const uint8_t*>(info), strlen(info), 32);
    std::array<uint8_t, 32> out{};
    memcpy(out.data(), k.data(), 32);
    return out;
}

SessionKeys Crypto::deriveSessionKeys(const std::array<uint8_t, 32>& sharedSecret,
                                      const std::array<uint8_t, 65>& ephC,
                                      const std::array<uint8_t, 65>& ephS) {
    uint8_t salt[130];
    memcpy(salt, ephC.data(), 65);
    memcpy(salt + 65, ephS.data(), 65);
    auto kC = hkdfSha256(sharedSecret.data(), 32, salt, 130, reinterpret_cast<const uint8_t*>("NC-v1-C2S-key"), 13, 32);
    auto kS = hkdfSha256(sharedSecret.data(), 32, salt, 130, reinterpret_cast<const uint8_t*>("NC-v1-S2C-key"), 13, 32);
    auto nC = hkdfSha256(sharedSecret.data(), 32, salt, 130, reinterpret_cast<const uint8_t*>("NC-v1-C2S-np"), 12, 4);
    auto nS = hkdfSha256(sharedSecret.data(), 32, salt, 130, reinterpret_cast<const uint8_t*>("NC-v1-S2C-np"), 12, 4);
    SessionKeys sk;
    memcpy(sk.keyC2S.data(), kC.data(), 32);
    memcpy(sk.keyS2C.data(), kS.data(), 32);
    memcpy(sk.noncePrefC2S.data(), nC.data(), 4);
    memcpy(sk.noncePrefS2C.data(), nS.data(), 4);
    return sk;
}

bool Crypto::signRaw64(const std::vector<uint8_t>& ecdsaPrivBlob,
                       const uint8_t* msg, size_t msgLen,
                       std::array<uint8_t, 64>& sigOut) {
    auto hash = sha256(msg, msgLen);
    BCRYPT_ALG_HANDLE hAlg = nullptr;
    BCRYPT_KEY_HANDLE hKey = nullptr;
    if (!NT_SUCCESS(BCryptOpenAlgorithmProvider(&hAlg, BCRYPT_ECDSA_P256_ALGORITHM, nullptr, 0)))
        return false;
    bool ok = false;
    if (NT_SUCCESS(BCryptImportKeyPair(hAlg, nullptr, BCRYPT_ECCPRIVATE_BLOB, &hKey,
                                       const_cast<PUCHAR>(ecdsaPrivBlob.data()),
                                       static_cast<ULONG>(ecdsaPrivBlob.size()), 0))) {
        DWORD outLen = 0;
        // CNG produces raw IEEE P1363 (r || s) 64-byte signatures directly!
        if (NT_SUCCESS(BCryptSignHash(hKey, nullptr, hash.data(), 32, sigOut.data(), 64, &outLen, 0)) && outLen == 64) {
            ok = true;
        }
    }
    if (hKey) BCryptDestroyKey(hKey);
    BCryptCloseAlgorithmProvider(hAlg, 0);
    return ok;
}

bool Crypto::verifyRaw64(const uint8_t* pubPoint65,
                         const uint8_t* msg, size_t msgLen,
                         const uint8_t* sig64) {
    if (pubPoint65[0] != 0x04) return false;
    auto hash = sha256(msg, msgLen);
    std::vector<uint8_t> pubBlob(sizeof(BCRYPT_ECCKEY_BLOB) + 64);
    auto* hdr = reinterpret_cast<BCRYPT_ECCKEY_BLOB*>(pubBlob.data());
    hdr->dwMagic = BCRYPT_ECDSA_PUBLIC_P256_MAGIC;
    hdr->cbKey = 32;
    memcpy(pubBlob.data() + sizeof(BCRYPT_ECCKEY_BLOB), pubPoint65 + 1, 64);

    BCRYPT_ALG_HANDLE hAlg = nullptr;
    BCRYPT_KEY_HANDLE hKey = nullptr;
    if (!NT_SUCCESS(BCryptOpenAlgorithmProvider(&hAlg, BCRYPT_ECDSA_P256_ALGORITHM, nullptr, 0)))
        return false;
    bool ok = false;
    if (NT_SUCCESS(BCryptImportKeyPair(hAlg, nullptr, BCRYPT_ECCPUBLIC_BLOB, &hKey,
                                       pubBlob.data(), static_cast<ULONG>(pubBlob.size()), 0))) {
        ok = NT_SUCCESS(BCryptVerifySignature(hKey, nullptr, hash.data(), 32,
                                              const_cast<PUCHAR>(sig64), 64, 0));
    }
    if (hKey) BCryptDestroyKey(hKey);
    BCryptCloseAlgorithmProvider(hAlg, 0);
    return ok;
}

AesGcmCipher::~AesGcmCipher() {
    if (hKey_) BCryptDestroyKey(reinterpret_cast<BCRYPT_KEY_HANDLE>(hKey_));
    if (hAlg_) BCryptCloseAlgorithmProvider(reinterpret_cast<BCRYPT_ALG_HANDLE>(hAlg_), 0);
}

bool AesGcmCipher::init(const uint8_t* key32) {
    if (hKey_) { BCryptDestroyKey(reinterpret_cast<BCRYPT_KEY_HANDLE>(hKey_)); hKey_ = nullptr; }
    if (hAlg_) { BCryptCloseAlgorithmProvider(reinterpret_cast<BCRYPT_ALG_HANDLE>(hAlg_), 0); hAlg_ = nullptr; }

    BCRYPT_ALG_HANDLE hAlg = nullptr;
    if (!NT_SUCCESS(BCryptOpenAlgorithmProvider(&hAlg, BCRYPT_AES_ALGORITHM, nullptr, 0)))
        return false;
    if (!NT_SUCCESS(BCryptSetProperty(hAlg, BCRYPT_CHAINING_MODE,
                                      reinterpret_cast<PUCHAR>(const_cast<wchar_t*>(BCRYPT_CHAIN_MODE_GCM)),
                                      sizeof(BCRYPT_CHAIN_MODE_GCM), 0))) {
        BCryptCloseAlgorithmProvider(hAlg, 0);
        return false;
    }
    DWORD objLen = 0, cbData = 0;
    BCryptGetProperty(hAlg, BCRYPT_OBJECT_LENGTH, reinterpret_cast<PUCHAR>(&objLen), sizeof(objLen), &cbData, 0);
    keyObj_.resize(objLen);
    BCRYPT_KEY_HANDLE hKey = nullptr;
    if (!NT_SUCCESS(BCryptGenerateSymmetricKey(hAlg, &hKey, keyObj_.data(), objLen,
                                               const_cast<PUCHAR>(key32), 32, 0))) {
        BCryptCloseAlgorithmProvider(hAlg, 0);
        return false;
    }
    hAlg_ = hAlg;
    hKey_ = hKey;
    return true;
}

bool AesGcmCipher::encrypt(const uint8_t* nonce12,
                           const uint8_t* aad, size_t aadLen,
                           const uint8_t* plain, size_t plainLen,
                           std::vector<uint8_t>& outCtPlusTag) {
    if (!hKey_) return false;
    outCtPlusTag.resize(plainLen + 16);
    BCRYPT_AUTHENTICATED_CIPHER_MODE_INFO info;
    BCRYPT_INIT_AUTH_MODE_INFO(info);
    info.pbNonce = const_cast<PUCHAR>(nonce12);
    info.cbNonce = 12;
    info.pbAuthData = const_cast<PUCHAR>(aad);
    info.cbAuthData = static_cast<ULONG>(aadLen);
    info.pbTag = outCtPlusTag.data() + plainLen;
    info.cbTag = 16;

    DWORD outLen = 0;
    NTSTATUS st = BCryptEncrypt(reinterpret_cast<BCRYPT_KEY_HANDLE>(hKey_),
                                const_cast<PUCHAR>(plain), static_cast<ULONG>(plainLen),
                                &info, nullptr, 0,
                                outCtPlusTag.data(), static_cast<ULONG>(plainLen),
                                &outLen, 0);
    return NT_SUCCESS(st) && outLen == plainLen;
}

bool AesGcmCipher::decrypt(const uint8_t* nonce12,
                           const uint8_t* aad, size_t aadLen,
                           const uint8_t* ctPlusTag, size_t ctPlusTagLen,
                           uint8_t* plainOut, size_t& plainOutLen) {
    if (!hKey_ || ctPlusTagLen < 16) return false;
    size_t ctLen = ctPlusTagLen - 16;
    BCRYPT_AUTHENTICATED_CIPHER_MODE_INFO info;
    BCRYPT_INIT_AUTH_MODE_INFO(info);
    info.pbNonce = const_cast<PUCHAR>(nonce12);
    info.cbNonce = 12;
    info.pbAuthData = const_cast<PUCHAR>(aad);
    info.cbAuthData = static_cast<ULONG>(aadLen);
    info.pbTag = const_cast<PUCHAR>(ctPlusTag + ctLen);
    info.cbTag = 16;

    DWORD outLen = 0;
    NTSTATUS st = BCryptDecrypt(reinterpret_cast<BCRYPT_KEY_HANDLE>(hKey_),
                                const_cast<PUCHAR>(ctPlusTag), static_cast<ULONG>(ctLen),
                                &info, nullptr, 0,
                                plainOut, static_cast<ULONG>(ctLen),
                                &outLen, 0);
    if (!NT_SUCCESS(st)) return false;
    plainOutLen = outLen;
    return true;
}

} // namespace nc
