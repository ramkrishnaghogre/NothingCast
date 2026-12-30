#pragma once
#include <array>
#include <cstdint>
#include <string>
#include <vector>

namespace nc {

struct SessionKeys {
    std::array<uint8_t, 32> keyC2S{};
    std::array<uint8_t, 32> keyS2C{};
    std::array<uint8_t, 4>  noncePrefC2S{};
    std::array<uint8_t, 4>  noncePrefS2C{};
};

struct IdentityKey {
    std::vector<uint8_t> privateBlob; // BCRYPT_ECCKEY_BLOB (private)
    std::array<uint8_t, 65> publicPoint{}; // 0x04 || X(32) || Y(32)
    std::string fingerprintHex; // 64 lowercase hex chars
};

struct PairedClient {
    std::string fingerprintHex;
    std::array<uint8_t, 65> publicPoint{};
};

class Crypto {
public:
    static bool loadOrCreateIdentity(IdentityKey& out);
    static bool loadPairedClients(std::vector<PairedClient>& out);
    static bool savePairedClient(const PairedClient& client);
    static void clearPairedClients();

    static std::string sha256Hex(const uint8_t* data, size_t len);
    static std::array<uint8_t, 32> sha256(const uint8_t* data, size_t len);
    static std::array<uint8_t, 32> hmacSha256(const uint8_t* key, size_t keyLen, const uint8_t* data, size_t dataLen);
    static std::vector<uint8_t> hkdfSha256(const uint8_t* ikm, size_t ikmLen,
                                           const uint8_t* salt, size_t saltLen,
                                           const uint8_t* info, size_t infoLen,
                                           size_t outLen);

    static bool generateEphemeralEcdh(std::vector<uint8_t>& privBlobOut, std::array<uint8_t, 65>& pubPointOut);
    static bool computeEcdhSecret(const std::vector<uint8_t>& myPrivBlob,
                                  const uint8_t* peerPubPoint65,
                                  std::array<uint8_t, 32>& secretOut);

    static std::array<uint8_t, 32> derivePairKey(const std::array<uint8_t, 32>& sharedSecret, const std::string& pin);
    static SessionKeys deriveSessionKeys(const std::array<uint8_t, 32>& sharedSecret,
                                         const std::array<uint8_t, 65>& ephC,
                                         const std::array<uint8_t, 65>& ephS);

    static bool signRaw64(const std::vector<uint8_t>& ecdsaPrivBlob,
                          const uint8_t* msg, size_t msgLen,
                          std::array<uint8_t, 64>& sigOut);
    static bool verifyRaw64(const uint8_t* pubPoint65,
                            const uint8_t* msg, size_t msgLen,
                            const uint8_t* sig64);

    static bool constantTimeEq(const uint8_t* a, const uint8_t* b, size_t len);
    static std::string toHex(const uint8_t* data, size_t len);
    static bool fromHex(const std::string& hex, std::vector<uint8_t>& out);
    static std::string randomPin6();
    static std::array<uint8_t, 12> buildNonce(const std::array<uint8_t, 4>& prefix, uint64_t seq);
};

class AesGcmCipher {
public:
    AesGcmCipher() = default;
    ~AesGcmCipher();
    AesGcmCipher(const AesGcmCipher&) = delete;
    AesGcmCipher& operator=(const AesGcmCipher&) = delete;

    bool init(const uint8_t* key32);
    bool encrypt(const uint8_t* nonce12,
                 const uint8_t* aad, size_t aadLen,
                 const uint8_t* plain, size_t plainLen,
                 std::vector<uint8_t>& outCtPlusTag);
    bool decrypt(const uint8_t* nonce12,
                 const uint8_t* aad, size_t aadLen,
                 const uint8_t* ctPlusTag, size_t ctPlusTagLen,
                 uint8_t* plainOut, size_t& plainOutLen);

private:
    void* hAlg_ = nullptr;
    void* hKey_ = nullptr;
    std::vector<uint8_t> keyObj_;
};

} // namespace nc
