// Image decoding for the wallpaper switcher.
//
// The shell's own png.cpp only inflates PNG, which is enough for the bundled
// assets and the icon theme. A wallpaper library is different: users drop JPEGs,
// BMPs and the odd TGA next to their PNGs. stb_image (vendored with Mayonnaise)
// covers those in one header, and stb_image_write lets an applied non-PNG become
// the PNG the compositor bakes.
#pragma once

#include <string>
#include <vector>

namespace wm {

// True for the extensions the loader understands. Case insensitive.
bool isWallpaperImage(const std::string& path);

// Decodes any supported image to tightly packed RGBA8. Returns false and leaves
// the outputs at zero when the file is missing or not an image.
bool loadImageRGBA(const std::string& path, std::vector<unsigned char>* rgba, int* w,
                   int* h);

// Decodes and downscales so the longest side is at most `maxDim` (never
// upscales). Area-averaged, which is what keeps a 4K photo from aliasing into a
// card-sized thumbnail.
bool loadImageScaled(const std::string& path, int maxDim,
                     std::vector<unsigned char>* rgba, int* w, int* h, int* fullW,
                     int* fullH);

// Writes tightly packed RGBA8 as PNG. Used to cache a picked JPEG where the
// compositor wants a PNG path.
bool writePngRGBA(const std::string& path, const unsigned char* rgba, int w, int h);

// Converts any supported image to a PNG at `dest`. A source that is already PNG
// is copied byte for byte so nothing is re-encoded.
bool convertImageToPng(const std::string& src, const std::string& dest);

}  // namespace wm
