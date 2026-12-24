#include "missing_tex.hpp"

void FillMissingTexture(std::vector<uint8_t>& rgba, int& w, int& h) {
    w = 16;
    h = 16;
    rgba.assign((size_t)w * h * 4, 255);
    for (int y = 0; y < h; y++) {
        for (int x = 0; x < w; x++) {
            bool magenta = (((x / 8) + (y / 8)) & 1) == 0;
            size_t d = ((size_t)y * w + x) * 4;
            rgba[d + 0] = magenta ? 248 : 0;
            rgba[d + 1] = 0;
            rgba[d + 2] = magenta ? 248 : 0;
            rgba[d + 3] = 255;
        }
    }
}