#pragma once
#include <cstdint>
#include <string>
#include <vector>

namespace nc {

struct QrCode {
    int size = 0; // e.g., 21..57
    std::vector<uint8_t> modules; // size * size, 1 = dark, 0 = light

    bool at(int x, int y) const {
        if (x < 0 || y < 0 || x >= size || y >= size) return false;
        return modules[static_cast<size_t>(y) * size + x] != 0;
    }

    static QrCode encode(const std::string& text);
};

} // namespace nc
