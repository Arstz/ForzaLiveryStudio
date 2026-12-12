#pragma once

#include <algorithm>
#include <cmath>
#include <vector>

namespace gui::compact::gpu::vulkan {

inline constexpr int kTileExtent = 8;

struct Tile {
    int piece;
    int left;
    int top;
    int width;
    int height;
};

inline void appendTiles(std::vector<Tile> *tiles, int piece, int left, int top, int right, int bottom) {
    for (int y = top; y < bottom; y += kTileExtent) {
        for (int x = left; x < right; x += kTileExtent) {
            tiles->push_back({piece, x, y, std::min(kTileExtent, right - x),
                              std::min(kTileExtent, bottom - y)});
        }
    }
}

inline int clampIndex(double value, int limit) {
    return static_cast<int>(std::clamp(value, 0.0, static_cast<double>(limit)));
}

} // namespace gui::compact::gpu::vulkan
