#include "imageload.h"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>

// Only the decoders a wallpaper library actually sees. Keeping the set small
// keeps this translation unit out of the build's compile-time budget.
// Mayonnaise apps already link their own stb_image implementation (image_io),
// so the studio app compiles this file with WIN11WM_IMAGELOAD_STATIC to keep
// these symbols local instead of clashing at link time.
#ifdef WIN11WM_IMAGELOAD_STATIC
#define STB_IMAGE_STATIC
#define STB_IMAGE_WRITE_STATIC
#endif
#define STBI_ONLY_PNG
#define STBI_ONLY_JPEG
#define STBI_ONLY_BMP
#define STBI_ONLY_TGA
#define STB_IMAGE_IMPLEMENTATION
#include "../../mayonnaise/third_party/stb/stb_image.h"
#define STB_IMAGE_WRITE_IMPLEMENTATION
#include "../../mayonnaise/third_party/stb/stb_image_write.h"

namespace wm {
namespace {

std::string lowerExt(const std::string& path) {
    const size_t dot = path.find_last_of('.');
    if (dot == std::string::npos) return {};
    std::string ext = path.substr(dot + 1);
    for (char& c : ext)
        c = char(std::tolower(static_cast<unsigned char>(c)));
    return ext;
}

// Box-filter downscale. Every destination pixel averages the source rectangle
// it covers, so the result is free of the sparkle a bilinear thumbnail leaves in
// fine detail. `src` and `dst` are RGBA8.
void downscale(const unsigned char* src, int sw, int sh, unsigned char* dst, int dw, int dh) {
    if (dw <= 0 || dh <= 0 || sw <= 0 || sh <= 0) return;
    for (int y = 0; y < dh; ++y) {
        int y0 = int(int64_t(y) * sh / dh);
        int y1 = int(int64_t(y + 1) * sh / dh);
        if (y1 <= y0) y1 = std::min(sh, y0 + 1);
        for (int x = 0; x < dw; ++x) {
            int x0 = int(int64_t(x) * sw / dw);
            int x1 = int(int64_t(x + 1) * sw / dw);
            if (x1 <= x0) x1 = std::min(sw, x0 + 1);
            uint32_t r = 0, g = 0, b = 0, a = 0;
            for (int sy = y0; sy < y1; ++sy) {
                const unsigned char* row = src + (size_t(sy) * size_t(sw) + size_t(x0)) * 4;
                for (int sx = x0; sx < x1; ++sx, row += 4) {
                    r += row[0];
                    g += row[1];
                    b += row[2];
                    a += row[3];
                }
            }
            const uint32_t n = uint32_t((y1 - y0) * (x1 - x0));
            unsigned char* out = dst + (size_t(y) * size_t(dw) + size_t(x)) * 4;
            out[0] = static_cast<unsigned char>(r / n);
            out[1] = static_cast<unsigned char>(g / n);
            out[2] = static_cast<unsigned char>(b / n);
            out[3] = static_cast<unsigned char>(a / n);
        }
    }
}

}  // namespace

bool isWallpaperImage(const std::string& path) {
    const std::string ext = lowerExt(path);
    return ext == "png" || ext == "jpg" || ext == "jpeg" || ext == "bmp" || ext == "tga";
}

bool loadImageRGBA(const std::string& path, std::vector<unsigned char>* rgba, int* w, int* h) {
    if (!rgba) return false;
    rgba->clear();
    if (w) *w = 0;
    if (h) *h = 0;
    if (path.empty()) return false;
    int iw = 0, ih = 0, channels = 0;
    unsigned char* pixels = stbi_load(path.c_str(), &iw, &ih, &channels, 4);
    if (!pixels || iw <= 0 || ih <= 0) {
        if (pixels) stbi_image_free(pixels);
        return false;
    }
    rgba->assign(pixels, pixels + size_t(iw) * size_t(ih) * 4);
    stbi_image_free(pixels);
    if (w) *w = iw;
    if (h) *h = ih;
    return true;
}

bool loadImageScaled(const std::string& path, int maxDim, std::vector<unsigned char>* rgba,
                     int* w, int* h, int* fullW, int* fullH) {
    if (!rgba) return false;
    rgba->clear();
    if (w) *w = 0;
    if (h) *h = 0;
    if (fullW) *fullW = 0;
    if (fullH) *fullH = 0;
    int iw = 0, ih = 0, channels = 0;
    unsigned char* pixels = stbi_load(path.c_str(), &iw, &ih, &channels, 4);
    if (!pixels || iw <= 0 || ih <= 0) {
        if (pixels) stbi_image_free(pixels);
        return false;
    }
    if (fullW) *fullW = iw;
    if (fullH) *fullH = ih;
    maxDim = std::max(64, maxDim);
    const int longest = std::max(iw, ih);
    if (longest <= maxDim) {
        rgba->assign(pixels, pixels + size_t(iw) * size_t(ih) * 4);
        if (w) *w = iw;
        if (h) *h = ih;
        stbi_image_free(pixels);
        return true;
    }
    const double scale = double(maxDim) / double(longest);
    const int dw = std::max(1, int(std::lround(iw * scale)));
    const int dh = std::max(1, int(std::lround(ih * scale)));
    rgba->resize(size_t(dw) * size_t(dh) * 4);
    downscale(pixels, iw, ih, rgba->data(), dw, dh);
    stbi_image_free(pixels);
    if (w) *w = dw;
    if (h) *h = dh;
    return true;
}

bool writePngRGBA(const std::string& path, const unsigned char* rgba, int w, int h) {
    if (path.empty() || !rgba || w <= 0 || h <= 0) return false;
    // stbi_write_png_to_func would give a FILE*; the file API is simpler and
    // already writes atomically enough for a cache file rewritten in place.
    return stbi_write_png(path.c_str(), w, h, 4, rgba, w * 4) != 0;
}

bool convertImageToPng(const std::string& src, const std::string& dest) {
    if (src.empty() || dest.empty()) return false;
    const std::string ext = lowerExt(src);
    if (ext == "png") {
        // A byte copy keeps the pixels bit exact and costs nothing.
        FILE* in = std::fopen(src.c_str(), "rb");
        if (!in) return false;
        std::vector<unsigned char> data;
        unsigned char buf[64 * 1024];
        size_t n = 0;
        while ((n = std::fread(buf, 1, sizeof buf, in)) > 0)
            data.insert(data.end(), buf, buf + n);
        std::fclose(in);
        FILE* out = std::fopen(dest.c_str(), "wb");
        if (!out) return false;
        const size_t wrote = data.empty() ? 0 : std::fwrite(data.data(), 1, data.size(), out);
        std::fclose(out);
        return wrote == data.size();
    }
    std::vector<unsigned char> rgba;
    int w = 0, h = 0;
    if (!loadImageRGBA(src, &rgba, &w, &h)) return false;
    return writePngRGBA(dest, rgba.data(), w, h);
}

}  // namespace wm
