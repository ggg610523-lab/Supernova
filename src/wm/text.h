// Text for the shell chrome: title bars, taskbar clock, Start menu, Alt-Tab.
//
// We rasterise with FreeType and hand the coverage bitmap straight to OpenGL as
// an RGBA texture (RGB = white, A = coverage) so the one shader used for every
// primitive can tint text with `color.a`. Strings are cached because the shell
// re-draws the same handful of labels every frame at 60Hz.
//
// The GL texture objects are only touched from the thread that owns the
// context, which for us is the single WM thread that also runs the event loop.
#pragma once

#include <cstdint>
#include <deque>
#include <string>
#include <unordered_map>
#include <vector>

namespace wm {

struct TextTex {
    unsigned int tex = 0;
    int w = 0;
    int h = 0;
};

// One string inside a shared text texture. The UV rect is normalised; `w`/`h`
// are the pixels the string occupied in the atlas.
struct TextAtlasEntry {
    float u0 = 0.f, v0 = 0.f, u1 = 0.f, v1 = 0.f;
    int w = 0;
    int h = 0;
};

struct TextAtlas {
    TextTex tex;
    std::vector<TextAtlasEntry> entries;
};

enum class Weight { Regular, Medium, Bold };

class Text {
public:
    ~Text();
    Text() = default;
    Text(const Text&) = delete;
    Text& operator=(const Text&) = delete;

    // fontconfig + FreeType only: no GL context needed yet. `fontDir` is the
    // directory the bundled UI font lives in (see scripts/fetch-assets.sh);
    // when it holds Roboto.ttf that variable font is used directly, with the
    // static instances and fontconfig as fallbacks.
    bool init(const std::string& fontDir = std::string());
    // Loads one specific file for every weight slot. The digital clock's display
    // face is a single heavy weight, not a family with Regular/Medium/Bold, so all
    // three slots open the same cut and the widget can ask for Bold and still get
    // the display weight it wants. False leaves the instance unusable, which the
    // caller falls back from.
    bool initFromFile(const std::string& path);
    bool ready() const { return ready_; }
    void shutdown();

    // Rasterise `utf8` at `px` pixels and return its GL texture (cached).
    TextTex get(const std::string& utf8, int px, Weight w = Weight::Regular);
    // Pack several strings into one texture so their quads can share a draw
    // call. The atlas is cached for the last request; callers that need stable
    // UVs across frames should use the same list until it changes.
    const TextAtlas& getAtlas(const std::vector<std::string>& strings, int px,
                              Weight w = Weight::Regular);
    // Width in pixels without touching GL. `outH` receives the line height.
    int measure(const std::string& utf8, int px, Weight w = Weight::Regular,
                int* outH = nullptr);
    int lineHeight(int px);
    const std::string& family() const { return family_; }

private:
    struct Key {
        std::string text;
        int px = 0;
        int weight = 0;
        bool operator==(const Key& o) const {
            return px == o.px && weight == o.weight && text == o.text;
        }
    };
    struct KeyHash {
        size_t operator()(const Key& k) const {
            return std::hash<std::string>()(k.text) ^ (size_t(k.px) * 2654435761u) ^
                   (size_t(k.weight) << 7);
        }
    };
    struct Entry {
        TextTex tex;
        Key key;
    };

    void* faceFor(int px, Weight w);          // FT_Face (size already set)
    // CJK fallback face for a weight, sized to `px`; null when none is loaded.
    void* fallbackFor(Weight w, int px);
    // The primary face for `cp`, or the fallback face when the primary one has
    // no glyph for it. Both are FT_Face pointers with the pixel size set.
    void* glyphFace(void* primary, uint32_t cp, int px, Weight w);
    bool stringUsesFallback(void* primary, const std::string& utf8, int px, Weight w);
    // Resolves a Han-capable face through fontconfig; false when the system has
    // none, in which case Chinese text falls back to the primary face's .notdef.
    bool loadFallback(void* lib);
    void layout(const std::string& utf8, void* face, int px, Weight w, int* outW, int* outH);
    void rasterise(const std::string& utf8, void* face, int px, Weight w, TextTex* out,
                   int width, int height);
    void drawIntoBuffer(const std::string& utf8, void* face, int px, Weight w,
                        std::vector<unsigned char>& buf, int bufW, int bufH, int ox, int oy);
    void evictLocked();

    void* lib_ = nullptr;
    void* faces_[3] = {nullptr, nullptr, nullptr};  // Regular, Medium, Bold
    int facePx_[3] = {0, 0, 0};
    // Han fallback, also in three weights: an installed Roboto CJK build, or the
    // official Roboto companion (Noto Sans SC / Noto Sans CJK SC). Only consulted
    // for codepoints the primary face lacks, so Latin and Cyrillic keep Roboto's
    // proportions while Chinese renders in a face that actually has the glyphs.
    void* fallbackFaces_[3] = {nullptr, nullptr, nullptr};
    int fallbackPx_[3] = {0, 0, 0};
    std::string fallbackFamily_;
    // Optical size axis of a variable font; absent for static faces.
    bool hasOpsz_[3] = {false, false, false};
    double opszMin_[3] = {0.0, 0.0, 0.0};
    double opszMax_[3] = {0.0, 0.0, 0.0};
    std::string family_;
    bool bundled_ = false;
    // A static bundled face has no real Bold; the Bold slot is thickened with
    // FT_GlyphSlot_Embolden so headings keep their emphasis in the one family.
    bool synthBold_ = false;
    bool ready_ = false;
    bool attempted_ = false;
    std::unordered_map<Key, Entry, KeyHash> cache_;
    std::deque<Key> order_;
    std::string atlasKey_;
    TextAtlas atlas_;
};

// UTF-8 helper: number of bytes in the codepoint starting at `i`.
int utf8Len(unsigned char lead);

}  // namespace wm
