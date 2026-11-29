#include "text.h"

#include "util.h"

#include <epoxy/gl.h>

#include <fontconfig/fontconfig.h>
#include <ft2build.h>
#include FT_FREETYPE_H
#include FT_MULTIPLE_MASTERS_H
#include FT_SYNTHESIS_H

#include <algorithm>
#include <cstdint>
#include <cstring>
#include <string>
#include <vector>

namespace wm {
namespace {

// First family fontconfig can actually resolve wins. An installed Roboto
// (bundled or system wide) is preferred; otherwise these humanist sans faces
// keep the Windows 11 proportions.
const char* const kFamilies[] = {
    "Roboto", "Segoe UI Variable Display", "Segoe UI", "Noto Sans", "DejaVu Sans",
    "Adwaita Sans", "Liberation Sans", "FreeSans", "sans-serif",
};

constexpr size_t kMaxEntries = 900;

// Grid-fit glyphs and keep the *measure* and *render* passes on identical load
// flags, so the hinted advances used by layout() are the ones rasterise() draws
// and the texture is never a pixel narrow. Forcing the autohinter also means any
// face fontconfig resolves -- including the fallbacks used when Roboto is
// absent -- lands stems on whole pixels instead of scaling freely.
constexpr int kLoadFlags = FT_LOAD_DEFAULT | FT_LOAD_FORCE_AUTOHINT;
constexpr int kRenderFlags = FT_LOAD_RENDER | FT_LOAD_FORCE_AUTOHINT | FT_LOAD_TARGET_NORMAL;

int weightToFc(Weight w) {
    switch (w) {
        case Weight::Bold: return FC_WEIGHT_BOLD;
        case Weight::Medium: return FC_WEIGHT_DEMIBOLD;
        default: return FC_WEIGHT_REGULAR;
    }
}

bool resolveFamily(const char* family, int fcWeight, std::string* file, int* index) {
    FcPattern* pat = FcNameParse(reinterpret_cast<const FcChar8*>(family));
    if (!pat) return false;
    FcPatternDel(pat, FC_WEIGHT);
    FcPatternAddInteger(pat, FC_WEIGHT, fcWeight);
    FcConfigSubstitute(nullptr, pat, FcMatchPattern);
    FcDefaultSubstitute(pat);

    FcResult result = FcResultNoMatch;
    FcPattern* match = FcFontMatch(nullptr, pat, &result);
    FcPatternDestroy(pat);
    if (!match) return false;

    FcChar8* path = nullptr;
    int idx = 0;
    const bool ok = result != FcResultNoMatch &&
                    FcPatternGetString(match, FC_FILE, 0, &path) == FcResultMatch &&
                    path != nullptr &&
                    FcPatternGetInteger(match, FC_INDEX, 0, &idx) == FcResultMatch;
    if (ok) {
        *file = reinterpret_cast<const char*>(path);
        *index = idx;
    }
    FcPatternDestroy(match);
    return ok;
}

// A face that covers Simplified Chinese, for glyphs the primary UI face lacks.
// `lang` lets fontconfig's charset filtering pick a Han font instead of just
// honouring the family name, so Noto CJK, Source Han, WenQuanYi and friends all
// work without the shell knowing which one is installed.
bool resolveLangFace(const char* lang, int fcWeight, std::string* file, int* index) {
    FcPattern* pat = FcPatternCreate();
    if (!pat) return false;
    FcPatternAddString(pat, FC_LANG, reinterpret_cast<const FcChar8*>(lang));
    FcPatternAddString(pat, FC_FAMILY, reinterpret_cast<const FcChar8*>("sans-serif"));
    FcPatternAddInteger(pat, FC_WEIGHT, fcWeight);
    FcConfigSubstitute(nullptr, pat, FcMatchPattern);
    FcDefaultSubstitute(pat);

    FcResult result = FcResultNoMatch;
    FcPattern* match = FcFontMatch(nullptr, pat, &result);
    FcPatternDestroy(pat);
    if (!match) return false;

    FcChar8* path = nullptr;
    int idx = 0;
    const bool ok = result != FcResultNoMatch &&
                    FcPatternGetString(match, FC_FILE, 0, &path) == FcResultMatch &&
                    path != nullptr &&
                    FcPatternGetInteger(match, FC_INDEX, 0, &idx) == FcResultMatch;
    if (ok) {
        *file = reinterpret_cast<const char*>(path);
        *index = idx;
    }
    FcPatternDestroy(match);
    return ok;
}

// Decode the codepoint at `*i` and advance `*i` past it.
uint32_t nextCodepoint(const std::string& s, size_t* i) {
    const size_t n = s.size();
    const unsigned char lead = static_cast<unsigned char>(s[*i]);
    const int len = utf8Len(lead);
    if (len <= 1 || *i + static_cast<size_t>(len) > n) {
        *i += 1;
        return lead;
    }
    uint32_t cp = uint32_t(lead) & (0xFFu >> len);
    for (int k = 1; k < len; ++k) {
        cp = (cp << 6) | (uint32_t(static_cast<unsigned char>(s[*i + static_cast<size_t>(k)])) & 0x3Fu);
    }
    *i += static_cast<size_t>(len);
    return cp;
}

// ---------------------------------------------------------------------------
// Bundled font: Roboto, a variable font. One file gives us Regular / Medium /
// Bold by moving the wght axis, which is exactly the three weights the Fluent
// shell uses, and it keeps the assets to a single file.
// ---------------------------------------------------------------------------
bool loadVariableFont(FT_Library lib, const std::string& path, void* faces[3],
                      bool hasOpsz[3], double opszMin[3], double opszMax[3]) {
    // Regular / SemiBold / Bold: the three cuts Fluent uses for body text,
    // buttons and headings. 500 is too close to Regular at caption sizes.
    const int weights[3] = {400, 600, 700};
    for (int i = 0; i < 3; ++i) {
        FT_Face face = nullptr;
        if (FT_New_Face(lib, path.c_str(), 0, &face) != 0 || !face) return false;
        FT_MM_Var* mm = nullptr;
        if (FT_Get_MM_Var(face, &mm) != 0 || !mm) {
            FT_Done_Face(face);
            return false;
        }
        // FT_Set_Var_Design_Coordinates() takes plain 16.16 design values, one
        // per axis; the ranges come from the fvar table the face carries.
        bool ok = false;
        if (mm->num_axis > 0 && mm->num_axis <= 16) {
            FT_Fixed coords[16];
            for (FT_UInt a = 0; a < mm->num_axis; ++a) coords[a] = mm->axis[a].def;
            for (FT_UInt a = 0; a < mm->num_axis; ++a) {
                if (mm->axis[a].tag != FT_MAKE_TAG('w', 'g', 'h', 't')) continue;
                const double lo = double(mm->axis[a].minimum) / 65536.0;
                const double hi = double(mm->axis[a].maximum) / 65536.0;
                const double want = double(weights[i]);
                const double clamped = want < lo ? lo : (want > hi ? hi : want);
                coords[a] = FT_Fixed(clamped * 65536.0);
                ok = true;
            }
            if (ok && FT_Set_Var_Design_Coordinates(face, mm->num_axis, coords) != 0) ok = false;
            // Some variable faces (such as the old MuternVF) also carry an optical size
            // axis, which is what makes them legible at caption sizes. Remember
            // its range here; faceFor() drives it from the requested pixel size.
            // Roboto has none, so the flags simply stay false and nothing moves.
            for (FT_UInt a = 0; a < mm->num_axis; ++a) {
                if (mm->axis[a].tag != FT_MAKE_TAG('o', 'p', 's', 'z')) continue;
                opszMin[i] = double(mm->axis[a].minimum) / 65536.0;
                opszMax[i] = double(mm->axis[a].maximum) / 65536.0;
                hasOpsz[i] = true;
            }
        }
        FT_Done_MM_Var(lib, mm);
        if (!ok) {
            FT_Done_Face(face);
            return false;
        }
        faces[i] = face;
    }
    return true;
}

// The bundled face opened as an ordinary static font. Roboto ships as a
// variable font upstream, but a plain build of the same face carries no fvar
// table, and then loadVariableFont() above cannot drive a wght axis at all. In
// that case open the one file once per weight so the whole shell still renders in
// Roboto (Bold is synthesized from it -- see faceFor()).
bool loadBundledStatic(FT_Library lib, const std::string& path, void* faces[3]) {
    for (int i = 0; i < 3; ++i) {
        FT_Face face = nullptr;
        if (FT_New_Face(lib, path.c_str(), 0, &face) != 0 || !face) return false;
        faces[i] = face;
    }
    return true;
}

// Static per-weight instances shipped next to the variable font; used when the
// FreeType we link against cannot set variation coordinates.
bool loadStaticFont(FT_Library lib, const std::string& dir, void* faces[3]) {
    static const char* files[3] = {"Roboto-Regular.ttf", "Roboto-Medium.ttf", "Roboto-Bold.ttf"};
    for (int i = 0; i < 3; ++i) {
        FT_Face face = nullptr;
        if (FT_New_Face(lib, (dir + "/" + files[i]).c_str(), 0, &face) != 0 || !face) return false;
        faces[i] = face;
    }
    return true;
}

}  // namespace

int utf8Len(unsigned char lead) {
    if ((lead & 0x80u) == 0) return 1;
    if ((lead & 0xE0u) == 0xC0u) return 2;
    if ((lead & 0xF0u) == 0xE0u) return 3;
    if ((lead & 0xF8u) == 0xF0u) return 4;
    return 1;
}

Text::~Text() { shutdown(); }

bool Text::init(const std::string& fontDir) {
    if (ready_ || attempted_) return ready_;
    attempted_ = true;

    if (!FcInit()) {
        log("fontconfig: init failed");
        return false;
    }
    FT_Library lib = nullptr;
    if (FT_Init_FreeType(&lib) != 0) {
        log("FreeType: init failed");
        return false;
    }
    lib_ = lib;

    // faces_[0] = Regular, [1] = Medium, [2] = Bold. Medium and Bold are
    // optional: faceFor() falls back to Regular when a file is missing.

    // 1. The bundled Roboto variable font.
    if (!fontDir.empty()) {
        const std::string variable = fontDir + "/Roboto.ttf";
        if (loadVariableFont(lib, variable, faces_, hasOpsz_, opszMin_, opszMax_)) {
            family_ = "Roboto";
            bundled_ = true;
            for (int i = 0; i < 3; ++i) facePx_[i] = 0;
            ready_ = true;
            loadFallback(lib);
            log("font: Roboto (variable, bundled)");
            if (fallbackFaces_[0]) log("font: CJK fallback \"%s\"", fallbackFamily_.c_str());
            return true;
        }
        // 1b. The same file as a plain static face (no variable axes). This is
        // what a plain build of the face carries, so without it the whole shell
        // silently fell through to fontconfig and rendered in whatever face that
        // resolved to.
        if (loadBundledStatic(lib, variable, faces_)) {
            family_ = "Roboto";
            bundled_ = true;
            synthBold_ = true;
            for (int i = 0; i < 3; ++i) facePx_[i] = 0;
            ready_ = true;
            loadFallback(lib);
            log("font: Roboto (static, bundled; bold synthesized)");
            if (fallbackFaces_[0]) log("font: CJK fallback \"%s\"", fallbackFamily_.c_str());
            return true;
        }
        // 2. Static per-weight instances from the same family.
        if (loadStaticFont(lib, fontDir, faces_)) {
            family_ = "Roboto";
            bundled_ = true;
            for (int i = 0; i < 3; ++i) facePx_[i] = 0;
            ready_ = true;
            loadFallback(lib);
            log("font: Roboto (static instances, bundled)");
            if (fallbackFaces_[0]) log("font: CJK fallback \"%s\"", fallbackFamily_.c_str());
            return true;
        }
        log("warning: bundled font not usable in %s; falling back to system faces",
            fontDir.c_str());
    }

    // 3. fontconfig. An installed Roboto is preferred; otherwise the first
    // family that resolves wins. On Linux "Segoe UI" is normally absent, so we
    // degrade through humanist sans faces whose metrics are close enough to keep
    // the Windows 11 proportions.
    for (int i = 0; i < 3; ++i) {
        const Weight w = i == 0 ? Weight::Regular : (i == 1 ? Weight::Medium : Weight::Bold);
        std::string file;
        int index = 0;
        bool found = false;
        for (const char* fam : kFamilies) {
            if (resolveFamily(fam, weightToFc(w), &file, &index)) {
                if (family_.empty()) family_ = fam;
                found = true;
                break;
            }
        }
        if (!found) continue;
        FT_Face face = nullptr;
        if (FT_New_Face(lib, file.c_str(), index, &face) != 0 || !face) continue;
        faces_[i] = face;
        facePx_[i] = 0;
    }
    if (!faces_[0]) {
        log("no usable UI font found; the shell will render without text");
        return false;
    }
    ready_ = true;
    loadFallback(lib);
    log("font: \"%s\"%s", family_.c_str(), bundled_ ? " (bundled)" : "");
    if (fallbackFaces_[0]) log("font: CJK fallback \"%s\"", fallbackFamily_.c_str());
    return true;
}

bool Text::loadFallback(void* lib) {
    FT_Library ft = static_cast<FT_Library>(lib);
    if (!ft) return false;
    const int weights[3] = {FC_WEIGHT_REGULAR, FC_WEIGHT_DEMIBOLD, FC_WEIGHT_BOLD};
    for (int i = 0; i < 3; ++i) {
        // fontconfig can return a family without Han coverage; reject it rather
        // than claiming a fallback that still draws tofu. U+8BBE 设 is a common
        // simplified character and present in every usable CJK face.
        const auto open = [&](const std::string& file, int index) -> FT_Face {
            FT_Face f = nullptr;
            if (file.empty() || FT_New_Face(ft, file.c_str(), index, &f) != 0 || !f) return nullptr;
            if (FT_Get_Char_Index(f, 0x8BBEu) == 0) {
                FT_Done_Face(f);
                return nullptr;
            }
            return f;
        };
        std::string file;
        int index = 0;
        FT_Face face = nullptr;
        // Roboto has no Han glyphs of its own, but community "Roboto CJK" builds
        // merge Noto's Chinese into it under the Roboto name. Try those first so
        // such a variant is used for Han while the bundled Roboto keeps Latin;
        // then the official Roboto companion (Noto Sans SC / Noto Sans CJK SC),
        // then the other common Chinese families. Every candidate is validated
        // for Han coverage below, so a plain Latin Roboto is skipped.
        for (const char* family : {"Roboto SC", "Roboto CJK SC", "Roboto CJK", "Roboto",
                                   "Noto Sans SC", "Noto Sans CJK SC", "Source Han Sans SC",
                                   "Source Han Sans CN", "WenQuanYi Zen Hei",
                                   "WenQuanYi Micro Hei"}) {
            if (!resolveFamily(family, weights[i], &file, &index)) continue;
            if ((face = open(file, index))) break;
        }
        if (!face && resolveLangFace("zh-cn", weights[i], &file, &index)) face = open(file, index);
        if (!face) continue;
        fallbackFaces_[i] = face;
        fallbackPx_[i] = 0;
        if (fallbackFamily_.empty() && face->family_name) fallbackFamily_ = face->family_name;
    }
    if (!fallbackFaces_[0]) {
        for (void*& f : fallbackFaces_) {
            if (f) FT_Done_Face(static_cast<FT_Face>(f));
            f = nullptr;
        }
        fallbackPx_[0] = fallbackPx_[1] = fallbackPx_[2] = 0;
        fallbackFamily_.clear();
        return false;
    }
    return true;
}

bool Text::initFromFile(const std::string& path) {
    if (ready_ || attempted_) return ready_;
    attempted_ = true;

    if (!FcInit()) {
        log("fontconfig: init failed");
        return false;
    }
    FT_Library lib = nullptr;
    if (FT_Init_FreeType(&lib) != 0) {
        log("FreeType: init failed");
        return false;
    }
    lib_ = lib;

    // One face per weight slot: an FT_Face holds the pixel size it was last set
    // to, and the cache may hold the same string at several sizes at once, so the
    // three slots must not share a single handle.
    for (int i = 0; i < 3; ++i) {
        FT_Face face = nullptr;
        if (FT_New_Face(lib, path.c_str(), 0, &face) != 0 || !face) {
            log("display font: cannot open %s", path.c_str());
            shutdown();
            return false;
        }
        // The display face is the same variable Roboto as the UI font: use its
        // Semibold cut so the clock has presence without turning into a black
        // slab. Pushing wght to the file's 900 maximum was much heavier than the
        // Fluent widget clock.
        FT_MM_Var* mm = nullptr;
        if (FT_Get_MM_Var(face, &mm) == 0 && mm) {
            if (mm->num_axis > 0 && mm->num_axis <= 16) {
                FT_Fixed coords[16];
                bool hasWeight = false;
                for (FT_UInt a = 0; a < mm->num_axis; ++a) {
                    coords[a] = mm->axis[a].def;
                    if (mm->axis[a].tag == FT_MAKE_TAG('w', 'g', 'h', 't'))
                        hasWeight = true;
                }
                if (hasWeight) {
                    for (FT_UInt a = 0; a < mm->num_axis; ++a) {
                        if (mm->axis[a].tag != FT_MAKE_TAG('w', 'g', 'h', 't')) continue;
                        const double lo = double(mm->axis[a].minimum) / 65536.0;
                        const double hi = double(mm->axis[a].maximum) / 65536.0;
                        coords[a] = FT_Fixed(std::clamp(600.0, lo, hi) * 65536.0);
                    }
                    FT_Set_Var_Design_Coordinates(face, mm->num_axis, coords);
                }
            }
            FT_Done_MM_Var(lib, mm);
        }
        faces_[i] = face;
        facePx_[i] = 0;
        if (i == 0 && face->family_name) family_ = face->family_name;
    }
    if (family_.empty()) family_ = "display";
    bundled_ = true;
    synthBold_ = false;  // already a heavy cut; emboldening it would only smear
    ready_ = true;
    log("font: \"%s\" (display, %s)", family_.c_str(), path.c_str());
    return true;
}

void Text::shutdown() {
    for (void*& f : fallbackFaces_) {
        if (f) FT_Done_Face(static_cast<FT_Face>(f));
        f = nullptr;
    }
    fallbackPx_[0] = fallbackPx_[1] = fallbackPx_[2] = 0;
    fallbackFamily_.clear();
    for (auto& kv : cache_) {
        if (kv.second.tex.tex) {
            GLuint t = static_cast<GLuint>(kv.second.tex.tex);
            glDeleteTextures(1, &t);
        }
    }
    cache_.clear();
    order_.clear();
    if (atlas_.tex.tex) {
        GLuint t = static_cast<GLuint>(atlas_.tex.tex);
        glDeleteTextures(1, &t);
    }
    atlas_ = TextAtlas{};
    atlasKey_.clear();
    synthBold_ = false;
    for (void*& f : faces_) {
        if (f) FT_Done_Face(static_cast<FT_Face>(f));
        f = nullptr;
        facePx_[0] = facePx_[1] = facePx_[2] = 0;
        hasOpsz_[0] = hasOpsz_[1] = hasOpsz_[2] = false;
    }
    if (lib_) {
        FT_Done_FreeType(static_cast<FT_Library>(lib_));
        lib_ = nullptr;
    }
    ready_ = false;
}

void* Text::faceFor(int px, Weight w) {
    int idx = w == Weight::Bold ? 2 : (w == Weight::Medium ? 1 : 0);
    if (!faces_[idx]) idx = 0;
    FT_Face face = static_cast<FT_Face>(faces_[idx]);
    if (!face) return nullptr;
    if (facePx_[idx] != px) {
        if (FT_Set_Pixel_Sizes(face, 0, static_cast<FT_UInt>(px)) != 0) return nullptr;
        facePx_[idx] = px;
        // Optical size follows the pixel size, which is the whole point of the
        // axis: 13px caption text wants the "text" cut, not the display one.
        if (hasOpsz_[idx]) {
            FT_MM_Var* mm = nullptr;
            if (FT_Get_MM_Var(face, &mm) == 0 && mm && mm->num_axis > 0 && mm->num_axis <= 16) {
                FT_Fixed coords[16];
                for (FT_UInt a = 0; a < mm->num_axis; ++a) coords[a] = mm->axis[a].def;
                for (FT_UInt a = 0; a < mm->num_axis; ++a) {
                    if (mm->axis[a].tag != FT_MAKE_TAG('o', 'p', 's', 'z')) continue;
                    const double want = std::min(std::max(double(px), opszMin_[idx]),
                                                 opszMax_[idx]);
                    coords[a] = FT_Fixed(want * 65536.0);
                }
                FT_Set_Var_Design_Coordinates(face, mm->num_axis, coords);
                FT_Done_MM_Var(static_cast<FT_Library>(lib_), mm);
            }
        }
    }
    return face;
}

int Text::lineHeight(int px) {
    void* f = faceFor(px, Weight::Regular);
    if (!f) return px + 4;
    return static_cast<int>(static_cast<FT_Face>(f)->size->metrics.height >> 6);
}

void* Text::fallbackFor(Weight w, int px) {
    int idx = w == Weight::Bold ? 2 : (w == Weight::Medium ? 1 : 0);
    if (!fallbackFaces_[idx]) idx = 0;
    FT_Face face = static_cast<FT_Face>(fallbackFaces_[idx]);
    if (!face) return nullptr;
    if (fallbackPx_[idx] != px) {
        if (FT_Set_Pixel_Sizes(face, 0, static_cast<FT_UInt>(px)) != 0) return nullptr;
        fallbackPx_[idx] = px;
    }
    return face;
}

void* Text::glyphFace(void* primaryPtr, uint32_t cp, int px, Weight w) {
    FT_Face primary = static_cast<FT_Face>(primaryPtr);
    if (!primary) return nullptr;
    // The primary face wins whenever it has the glyph, which keeps Latin and
    // Cyrillic on Roboto and only borrows the CJK face for Han characters.
    if (FT_Get_Char_Index(primary, cp) != 0) return primary;
    void* fallback = fallbackFor(w, px);
    return fallback ? fallback : primary;
}

bool Text::stringUsesFallback(void* primaryPtr, const std::string& s, int px, Weight w) {
    FT_Face primary = static_cast<FT_Face>(primaryPtr);
    if (!primary || !fallbackFaces_[0]) return false;
    for (size_t i = 0; i < s.size();) {
        const uint32_t cp = nextCodepoint(s, &i);
        if (FT_Get_Char_Index(primary, cp) != 0) continue;
        if (fallbackFor(w, px)) return true;
    }
    return false;
}

// Metrics only (no rendering): the pen position after the last glyph is the
// string width, and the face's `height` is the line height.
void Text::layout(const std::string& s, void* facePtr, int px, Weight w, int* outW, int* outH) {
    FT_Face face = static_cast<FT_Face>(facePtr);
    int pen = 0;
    bool usedFallback = false;
    for (size_t i = 0; i < s.size();) {
        const uint32_t cp = nextCodepoint(s, &i);
        FT_Face glyph = static_cast<FT_Face>(glyphFace(facePtr, cp, px, w));
        if (!glyph) glyph = face;
        // Same flags as the render pass so measurement and drawing agree on the
        // hinted advances and the texture is never one pixel short.
        if (FT_Load_Char(glyph, cp, kLoadFlags) != 0) continue;
        // A static bundled face has no real Bold: thicken its outline so the
        // measured advance matches what rasterise() draws.
        if (synthBold_ && glyph == faces_[2]) FT_GlyphSlot_Embolden(glyph->glyph);
        pen += static_cast<int>(glyph->glyph->advance.x >> 6);
        if (glyph != face) usedFallback = true;
    }
    *outW = pen > 0 ? pen : 0;
    int height = static_cast<int>(face->size->metrics.height >> 6);
    // A CJK line box is taller than Roboto's; using the taller one keeps the
    // texture from clipping Han glyphs at the top.
    if (usedFallback) {
        if (FT_Face fb = static_cast<FT_Face>(fallbackFor(w, px)))
            height = std::max(height, static_cast<int>(fb->size->metrics.height >> 6));
    }
    *outH = height;
}


// Draw `s` into an existing RGBA coverage buffer at (ox, oy). Shared by the
// one-string textures and the packed label atlas so both use identical hinting
// and glyph placement.
void Text::drawIntoBuffer(const std::string& s, void* facePtr, int px, Weight w,
                          std::vector<unsigned char>& buf, int bufW, int bufH, int ox,
                          int oy) {
    FT_Face face = static_cast<FT_Face>(facePtr);
    int baseline = static_cast<int>(face->size->metrics.ascender >> 6);
    // Shared baseline: CJK faces have a taller ascender than Roboto, so strings
    // that mix scripts sit on the deeper one instead of clipping the Han glyphs.
    if (stringUsesFallback(facePtr, s, px, w)) {
        if (FT_Face fb = static_cast<FT_Face>(fallbackFor(w, px)))
            baseline = std::max(baseline, static_cast<int>(fb->size->metrics.ascender >> 6));
    }
    int pen = 0;

    for (size_t i = 0; i < s.size();) {
        const uint32_t cp = nextCodepoint(s, &i);
        FT_Face glyph = static_cast<FT_Face>(glyphFace(facePtr, cp, px, w));
        if (!glyph) glyph = face;
        if (FT_Load_Char(glyph, cp, kRenderFlags) != 0) continue;
        // Match layout(): synthesize the missing Bold from the static face.
        if (synthBold_ && glyph == faces_[2]) FT_GlyphSlot_Embolden(glyph->glyph);
        const FT_Bitmap& bm = glyph->glyph->bitmap;
        const int gx = ox + pen + glyph->glyph->bitmap_left;
        const int gy = oy + baseline - glyph->glyph->bitmap_top;
        const int rows = static_cast<int>(bm.rows);
        const int cols = static_cast<int>(bm.width);

        for (int row = 0; row < rows; ++row) {
            const int py = gy + row;
            if (py < 0 || py >= bufH) continue;
            const unsigned char* src = bm.buffer + static_cast<ptrdiff_t>(row) * bm.pitch;
            for (int col = 0; col < cols; ++col) {
                unsigned char cov = 0;
                if (bm.pixel_mode == FT_PIXEL_MODE_GRAY) {
                    cov = src[col];
                } else if (bm.pixel_mode == FT_PIXEL_MODE_MONO) {
                    cov = (src[col >> 3] & (0x80u >> (col & 7))) ? 255 : 0;
                } else {
                    continue;  // colour/LCD bitmaps are not used for chrome
                }
                if (!cov) continue;
                const int px = gx + col;
                if (px < 0 || px >= bufW) continue;
                const size_t o = (static_cast<size_t>(py) * static_cast<size_t>(bufW) +
                                  static_cast<size_t>(px)) * 4u;
                buf[o + 0] = 255;
                buf[o + 1] = 255;
                buf[o + 2] = 255;
                // Max-blend so overlapping glyph boxes never darken each other.
                if (cov > buf[o + 3]) buf[o + 3] = cov;
            }
        }
        pen += static_cast<int>(glyph->glyph->advance.x >> 6);
    }
}

// Render `s` into a tightly packed RGBA bitmap (white + coverage in alpha) and
// hand it to GL. One texture per cached string, alpha-blended by the shader.
void Text::rasterise(const std::string& s, void* facePtr, int px, Weight w, TextTex* out,
                     int width, int height) {
    if (std::getenv("WIN11WM_GLTIMING"))
        std::fprintf(stderr, "[text] rasterise \"%s\" %dx%d\n", s.c_str(), width, height);
    std::vector<unsigned char> buf(static_cast<size_t>(width) * static_cast<size_t>(height) * 4u, 0);
    drawIntoBuffer(s, facePtr, px, w, buf, width, height, 0, 0);

    GLuint tex = 0;
    glGenTextures(1, &tex);
    if (!tex) return;
    glBindTexture(GL_TEXTURE_2D, tex);
    glPixelStorei(GL_UNPACK_ALIGNMENT, 1);
    glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, width, height, 0, GL_RGBA, GL_UNSIGNED_BYTE, buf.data());
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
    glBindTexture(GL_TEXTURE_2D, 0);

    out->tex = tex;
    out->w = width;
    out->h = height;
}

void Text::evictLocked() {
    while (!order_.empty() && cache_.size() >= kMaxEntries) {
        const Key key = order_.front();
        order_.pop_front();
        auto it = cache_.find(key);
        if (it == cache_.end()) continue;
        if (it->second.tex.tex) {
            GLuint t = static_cast<GLuint>(it->second.tex.tex);
            glDeleteTextures(1, &t);
        }
        cache_.erase(it);
    }
}

TextTex Text::get(const std::string& s, int px, Weight w) {
    if (s.empty() || px <= 0) return TextTex{};
    const Key key{s, px, static_cast<int>(w)};
    auto it = cache_.find(key);
    if (it != cache_.end()) return it->second.tex;

    void* face = faceFor(px, w);
    if (!face) return TextTex{};

    int ww = 0, hh = 0;
    layout(s, face, px, w, &ww, &hh);
    if (ww <= 0 || hh <= 0) return TextTex{};

    TextTex out{};
    rasterise(s, face, px, w, &out, ww, hh);
    if (!out.tex) return out;

    if (cache_.size() >= kMaxEntries) evictLocked();
    cache_.emplace(key, Entry{out, key});
    order_.push_back(key);
    return out;
}

const TextAtlas& Text::getAtlas(const std::vector<std::string>& strings, int px, Weight w) {
    std::string key = std::to_string(px) + ":" + std::to_string(static_cast<int>(w));
    key.push_back('\x1f');
    for (const std::string& s : strings) {
        key += std::to_string(s.size());
        key.push_back(':');
        key += s;
        key.push_back('\x1f');
    }
    if (key == atlasKey_) return atlas_;

    if (atlas_.tex.tex) {
        GLuint old = static_cast<GLuint>(atlas_.tex.tex);
        glDeleteTextures(1, &old);
    }
    atlas_ = TextAtlas{};
    atlas_.entries.resize(strings.size());
    atlasKey_ = std::move(key);

    void* face = px > 0 ? faceFor(px, w) : nullptr;
    if (!face) return atlas_;

    struct Slot {
        int x = 0, y = 0, w = 0, h = 0;
    };
    std::vector<Slot> slots(strings.size());
    constexpr int kMaxAtlasW = 2048;
    int x = 1, y = 1, rowH = 0, maxRight = 1;
    for (size_t i = 0; i < strings.size(); ++i) {
        int ww = 0, hh = 0;
        if (!strings[i].empty()) layout(strings[i], face, px, w, &ww, &hh);
        if (ww <= 0 || hh <= 0) continue;
        if (x > 1 && x + ww + 1 > kMaxAtlasW) {
            x = 1;
            y += rowH + 1;
            rowH = 0;
        }
        slots[i] = Slot{x, y, ww, hh};
        x += ww + 1;
        rowH = std::max(rowH, hh);
        maxRight = std::max(maxRight, x);
    }
    if (maxRight <= 1 || rowH <= 0) return atlas_;

    const int atlasW = maxRight;
    const int atlasH = y + rowH + 1;
    std::vector<unsigned char> buf(static_cast<size_t>(atlasW) *
                                       static_cast<size_t>(atlasH) * 4u,
                                   0);
    for (size_t i = 0; i < strings.size(); ++i) {
        const Slot& s = slots[i];
        if (s.w <= 0 || s.h <= 0) continue;
        drawIntoBuffer(strings[i], face, px, w, buf, atlasW, atlasH, s.x, s.y);
        TextAtlasEntry& e = atlas_.entries[i];
        e.u0 = float(s.x) / float(atlasW);
        e.v0 = float(s.y) / float(atlasH);
        e.u1 = float(s.x + s.w) / float(atlasW);
        e.v1 = float(s.y + s.h) / float(atlasH);
        e.w = s.w;
        e.h = s.h;
    }

    GLuint tex = 0;
    glGenTextures(1, &tex);
    if (!tex) return atlas_;
    glBindTexture(GL_TEXTURE_2D, tex);
    glPixelStorei(GL_UNPACK_ALIGNMENT, 1);
    glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, atlasW, atlasH, 0, GL_RGBA, GL_UNSIGNED_BYTE,
                 buf.data());
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
    glBindTexture(GL_TEXTURE_2D, 0);
    atlas_.tex = TextTex{tex, atlasW, atlasH};
    return atlas_;
}

int Text::measure(const std::string& s, int px, Weight w, int* outH) {
    if (s.empty() || px <= 0) {
        if (outH) *outH = lineHeight(px);
        return 0;
    }
    auto it = cache_.find(Key{s, px, static_cast<int>(w)});
    if (it != cache_.end()) {
        if (outH) *outH = it->second.tex.h;
        return it->second.tex.w;
    }
    void* face = faceFor(px, w);
    if (!face) {
        if (outH) *outH = px + 4;
        return 0;
    }
    int ww = 0, hh = 0;
    layout(s, face, px, w, &ww, &hh);
    if (outH) *outH = hh;
    return ww;
}

}  // namespace wm
