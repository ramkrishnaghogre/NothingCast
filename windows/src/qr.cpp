#include "qr.hpp"
#include <algorithm>
#include <array>
#include <cstring>

namespace nc {

// Compact QR Code encoder (ISO/IEC 18004) — Byte mode, ECC Level L, Versions 1..10 (up to 271 bytes)
namespace {

struct VerInfo {
    int ver;
    int totalCodewords;
    int ecPerBlock;
    int g1Blocks;
    int g1Data;
    int g2Blocks;
    int g2Data;
    int alignCount;
    int alignPos[4];
};

// Level L tables (ISO/IEC 18004 Table 9 & Annex E)
static const VerInfo kVersions[] = {
    {1,  26,  7, 1, 19, 0,  0, 0, {0,0,0,0}},
    {2,  44, 10, 1, 34, 0,  0, 2, {6,18,0,0}},
    {3,  70, 15, 1, 55, 0,  0, 2, {6,22,0,0}},
    {4, 100, 20, 1, 80, 0,  0, 2, {6,26,0,0}},
    {5, 134, 26, 1,108, 0,  0, 2, {6,30,0,0}},
    {6, 172, 18, 2, 68, 0,  0, 2, {6,34,0,0}},
    {7, 196, 20, 2, 78, 0,  0, 3, {6,22,38,0}},
    {8, 242, 24, 2, 97, 0,  0, 3, {6,24,42,0}},
    {9, 292, 30, 2,116, 0,  0, 3, {6,26,46,0}},
    {10,346, 18, 2, 68, 2, 69, 3, {6,28,50,0}},
};

static uint8_t gfMul(uint8_t x, uint8_t y) {
    uint8_t z = 0;
    for (int i = 7; i >= 0; --i) {
        z = static_cast<uint8_t>((z << 1) ^ ((z >> 7) * 0x1D));
        z ^= static_cast<uint8_t>(((y >> i) & 1) * x);
    }
    return z;
}

static std::vector<uint8_t> rsDivisor(int degree) {
    std::vector<uint8_t> res(degree, 0);
    res[degree - 1] = 1;
    uint8_t root = 1;
    for (int i = 0; i < degree; ++i) {
        for (int j = 0; j < degree; ++j) {
            res[j] = gfMul(res[j], root);
            if (j + 1 < degree) res[j] ^= res[j + 1];
        }
        root = gfMul(root, 0x02);
    }
    return res;
}

static std::vector<uint8_t> rsRemainder(const uint8_t* data, size_t len, const std::vector<uint8_t>& div) {
    std::vector<uint8_t> rem(div.size(), 0);
    for (size_t i = 0; i < len; ++i) {
        uint8_t factor = static_cast<uint8_t>(data[i] ^ rem[0]);
        rem.erase(rem.begin());
        rem.push_back(0);
        for (size_t j = 0; j < div.size(); ++j) rem[j] ^= gfMul(div[j], factor);
    }
    return rem;
}

struct BitBuf {
    std::vector<uint8_t> bytes;
    int bitCount = 0;
    void appendBits(uint32_t val, int len) {
        for (int i = len - 1; i >= 0; --i) {
            if ((bitCount & 7) == 0) bytes.push_back(0);
            bytes.back() |= static_cast<uint8_t>(((val >> i) & 1) << (7 - (bitCount & 7)));
            bitCount++;
        }
    }
};

static void setFunc(std::vector<uint8_t>& mods, std::vector<uint8_t>& isFunc, int sz, int x, int y, bool dark) {
    if (x < 0 || y < 0 || x >= sz || y >= sz) return;
    mods[y * sz + x] = dark ? 1 : 0;
    isFunc[y * sz + x] = 1;
}

static void drawFinder(std::vector<uint8_t>& mods, std::vector<uint8_t>& isFunc, int sz, int cx, int cy) {
    for (int dy = -4; dy <= 4; ++dy) {
        for (int dx = -4; dx <= 4; ++dx) {
            int d = std::max(std::abs(dx), std::abs(dy));
            setFunc(mods, isFunc, sz, cx + dx, cy + dy, d != 2 && d != 4);
        }
    }
}

static void drawAlign(std::vector<uint8_t>& mods, std::vector<uint8_t>& isFunc, int sz, int cx, int cy) {
    for (int dy = -2; dy <= 2; ++dy) {
        for (int dx = -2; dx <= 2; ++dx) {
            int d = std::max(std::abs(dx), std::abs(dy));
            setFunc(mods, isFunc, sz, cx + dx, cy + dy, d != 1);
        }
    }
}

static void drawFormatBits(std::vector<uint8_t>& mods, std::vector<uint8_t>& isFunc, int sz, int mask) {
    // ECC level L = 01
    int data = (1 << 3) | mask;
    int rem = data;
    for (int i = 0; i < 10; ++i) rem = (rem << 1) ^ ((rem >> 9) * 0x537);
    int bits = ((data << 10) | rem) ^ 0x5412;
    auto getBit = [&](int i) { return ((bits >> i) & 1) != 0; };

    for (int i = 0; i <= 5; ++i) setFunc(mods, isFunc, sz, 8, i, getBit(i));
    setFunc(mods, isFunc, sz, 8, 7, getBit(6));
    setFunc(mods, isFunc, sz, 8, 8, getBit(7));
    setFunc(mods, isFunc, sz, 7, 8, getBit(8));
    for (int i = 9; i < 15; ++i) setFunc(mods, isFunc, sz, 14 - i, 8, getBit(i));

    for (int i = 0; i < 8; ++i) setFunc(mods, isFunc, sz, sz - 1 - i, 8, getBit(i));
    for (int i = 8; i < 15; ++i) setFunc(mods, isFunc, sz, 8, sz - 15 + i, getBit(i));
    setFunc(mods, isFunc, sz, 8, sz - 8, true);
}

static void drawVersionBits(std::vector<uint8_t>& mods, std::vector<uint8_t>& isFunc, int sz, int ver) {
    if (ver < 7) return;
    int rem = ver;
    for (int i = 0; i < 12; ++i) rem = (rem << 1) ^ ((rem >> 11) * 0x1F25);
    int bits = (ver << 12) | rem;
    for (int i = 0; i < 18; ++i) {
        bool dark = ((bits >> i) & 1) != 0;
        int a = sz - 11 + (i % 3);
        int b = i / 3;
        setFunc(mods, isFunc, sz, a, b, dark);
        setFunc(mods, isFunc, sz, b, a, dark);
    }
}

static bool maskBit(int mask, int x, int y) {
    switch (mask) {
        case 0: return ((x + y) % 2) == 0;
        case 1: return (y % 2) == 0;
        case 2: return (x % 3) == 0;
        case 3: return ((x + y) % 3) == 0;
        case 4: return ((y / 2 + x / 3) % 2) == 0;
        case 5: return ((x * y) % 2 + (x * y) % 3) == 0;
        case 6: return (((x * y) % 2 + (x * y) % 3) % 2) == 0;
        default:return (((x + y) % 2 + (x * y) % 3) % 2) == 0;
    }
}

static int penaltyScore(const std::vector<uint8_t>& m, int sz) {
    int score = 0;
    for (int y = 0; y < sz; ++y) {
        int run = 1;
        for (int x = 1; x < sz; ++x) {
            if (m[y * sz + x] == m[y * sz + x - 1]) {
                run++;
                if (run == 5) score += 3;
                else if (run > 5) score += 1;
            } else run = 1;
        }
    }
    for (int x = 0; x < sz; ++x) {
        int run = 1;
        for (int y = 1; y < sz; ++y) {
            if (m[y * sz + x] == m[(y - 1) * sz + x]) {
                run++;
                if (run == 5) score += 3;
                else if (run > 5) score += 1;
            } else run = 1;
        }
    }
    for (int y = 0; y < sz - 1; ++y) {
        for (int x = 0; x < sz - 1; ++x) {
            uint8_t c = m[y * sz + x];
            if (c == m[y * sz + x + 1] && c == m[(y + 1) * sz + x] && c == m[(y + 1) * sz + x + 1])
                score += 3;
        }
    }
    return score;
}

} // namespace

QrCode QrCode::encode(const std::string& text) {
    QrCode qr;
    const VerInfo* vi = nullptr;
    for (const auto& v : kVersions) {
        int dataBytes = v.g1Blocks * v.g1Data + v.g2Blocks * v.g2Data;
        int lenBits = (v.ver <= 9) ? 8 : 16;
        int capBytes = (dataBytes * 8 - 4 - lenBits) / 8;
        if (static_cast<int>(text.size()) <= capBytes) {
            vi = &v;
            break;
        }
    }
    if (!vi) return qr;

    int totalData = vi->g1Blocks * vi->g1Data + vi->g2Blocks * vi->g2Data;
    int lenBits = (vi->ver <= 9) ? 8 : 16;

    BitBuf bb;
    bb.appendBits(0b0100, 4); // Byte mode
    bb.appendBits(static_cast<uint32_t>(text.size()), lenBits);
    for (uint8_t c : text) bb.appendBits(c, 8);
    int term = std::min(4, totalData * 8 - bb.bitCount);
    bb.appendBits(0, term);
    while ((bb.bitCount & 7) != 0) bb.appendBits(0, 1);
    int padToggle = 0;
    while (static_cast<int>(bb.bytes.size()) < totalData) {
        bb.appendBits(padToggle == 0 ? 0xEC : 0x11, 8);
        padToggle ^= 1;
    }

    // Split into blocks & compute Reed-Solomon ECC
    auto div = rsDivisor(vi->ecPerBlock);
    int totalBlocks = vi->g1Blocks + vi->g2Blocks;
    std::vector<std::vector<uint8_t>> dataBlocks(totalBlocks);
    std::vector<std::vector<uint8_t>> ecBlocks(totalBlocks);
    size_t pos = 0;
    for (int b = 0; b < totalBlocks; ++b) {
        int dLen = (b < vi->g1Blocks) ? vi->g1Data : vi->g2Data;
        dataBlocks[b].assign(bb.bytes.begin() + pos, bb.bytes.begin() + pos + dLen);
        ecBlocks[b] = rsRemainder(dataBlocks[b].data(), dataBlocks[b].size(), div);
        pos += dLen;
    }

    // Interleave
    std::vector<uint8_t> finalCw;
    finalCw.reserve(vi->totalCodewords);
    int maxData = std::max(vi->g1Data, vi->g2Data);
    for (int i = 0; i < maxData; ++i) {
        for (int b = 0; b < totalBlocks; ++b) {
            if (i < static_cast<int>(dataBlocks[b].size())) finalCw.push_back(dataBlocks[b][i]);
        }
    }
    for (int i = 0; i < vi->ecPerBlock; ++i) {
        for (int b = 0; b < totalBlocks; ++b) finalCw.push_back(ecBlocks[b][i]);
    }

    // Build function module matrix
    int sz = 17 + 4 * vi->ver;
    std::vector<uint8_t> mods(sz * sz, 0);
    std::vector<uint8_t> isFunc(sz * sz, 0);

    for (int i = 0; i < sz; ++i) {
        setFunc(mods, isFunc, sz, 6, i, (i % 2) == 0);
        setFunc(mods, isFunc, sz, i, 6, (i % 2) == 0);
    }
    drawFinder(mods, isFunc, sz, 3, 3);
    drawFinder(mods, isFunc, sz, sz - 4, 3);
    drawFinder(mods, isFunc, sz, 3, sz - 4);

    for (int i = 0; i < vi->alignCount; ++i) {
        for (int j = 0; j < vi->alignCount; ++j) {
            if ((i == 0 && j == 0) || (i == 0 && j == vi->alignCount - 1) || (i == vi->alignCount - 1 && j == 0))
                continue;
            drawAlign(mods, isFunc, sz, vi->alignPos[i], vi->alignPos[j]);
        }
    }
    drawFormatBits(mods, isFunc, sz, 0);
    drawVersionBits(mods, isFunc, sz, vi->ver);

    // Zigzag data placement
    size_t bitIdx = 0;
    size_t totalBits = finalCw.size() * 8;
    for (int right = sz - 1; right >= 1; right -= 2) {
        if (right == 6) right = 5;
        for (int vert = 0; vert < sz; ++vert) {
            for (int j = 0; j < 2; ++j) {
                int x = right - j;
                bool upward = ((right + 1) & 2) == 0;
                int y = upward ? (sz - 1 - vert) : vert;
                if (!isFunc[y * sz + x] && bitIdx < totalBits) {
                    bool dark = ((finalCw[bitIdx >> 3] >> (7 - (bitIdx & 7))) & 1) != 0;
                    mods[y * sz + x] = dark ? 1 : 0;
                    bitIdx++;
                }
            }
        }
    }

    // Choose lowest-penalty mask
    int bestMask = 0;
    int bestScore = 1 << 30;
    std::vector<uint8_t> bestMods;
    for (int mask = 0; mask < 8; ++mask) {
        auto cand = mods;
        for (int y = 0; y < sz; ++y) {
            for (int x = 0; x < sz; ++x) {
                if (!isFunc[y * sz + x] && maskBit(mask, x, y)) {
                    cand[y * sz + x] ^= 1;
                }
            }
        }
        auto dummy = isFunc;
        drawFormatBits(cand, dummy, sz, mask);
        int sc = penaltyScore(cand, sz);
        if (sc < bestScore) {
            bestScore = sc;
            bestMask = mask;
            bestMods = std::move(cand);
        }
    }
    (void)bestMask;

    qr.size = sz;
    qr.modules = std::move(bestMods);
    return qr;
}

} // namespace nc
