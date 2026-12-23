// SPDX-License-Identifier: GPL-3.0-only
// Run and Gun Recomp — Enhanced Graphical Layer Pipeline & FX Compositor
// Inspired by deanthecoder/GoldenAxe while preserving original Run and Gun arcade art.
#pragma once

#include <cstdint>
#include <vector>

namespace rungun_fx {

// True while 16:9 gameplay is active so 68000 background-crowd culling widens from +-191 to +-288.
extern bool g_wideCulling;

constexpr int kBaseWidth = 416;
constexpr int kHeight = 224;
constexpr int kWideExtraX = 48;                          // +48 cols each side of 416 -> 512x224 (64+384+64 = EXACT 16:9 PAR)
constexpr int kWideWidth = kBaseWidth + 2 * kWideExtraX; // 512
constexpr int kMaxWidth = kWideWidth;
constexpr uint16_t kEmptyPen = 0xFFFF;

struct Config {
    bool shadows = false;     // Enhanced soft colored + directional cast shadows
    bool reflections = false; // Court parquet reflections masked to court surface
    bool lighting = false;    // Arena spotlights, vignette, dynamic rim & dunk glow
    bool bloom = false;       // Selective bloom on ROZ+Sprites (TTL stays crisp)
    bool particles = false;   // Dust motes, sneaker skid puffs, crowd camera flashes, sparks
    bool trails = false;      // Subtle motion afterimages for fast action
    bool wide16_9 = false;    // Real 16:9 widescreen during gameplay (line mode)

    bool AnyEffect() const {
        return shadows || reflections || lighting || bloom || particles || trails;
    }
    bool AnyActive() const {
        return AnyEffect() || wide16_9;
    }
};

struct SpriteBox {
    int minX = 0, minY = 0;
    int maxX = 0, maxY = 0;
    int footY = 0;
    int color = 0;
    int code = 0;
    uint8_t z = 0;
    bool hasShadow = false;
    bool isShadowOnly = false;
    int entry = -1; // (sprite list entry this box came from, -1: unknown)
};

struct Particle {
    float x = 0.0f, y = 0.0f;
    float vx = 0.0f, vy = 0.0f;
    float life = 0.0f;     // remaining seconds/frames
    float maxLife = 1.0f;
    float size = 1.0f;
    uint8_t r = 255, g = 255, b = 255;
    uint8_t kind = 0;      // 0=dust mote, 1=skid puff, 2=crowd flash, 3=impact spark
};

struct PrevSprite {
    float cx = 0.0f, footY = 0.0f;
    int w = 0, h = 0;
};

struct Layers {
    int width = kBaseWidth;
    int height = kHeight;
    bool lineMode = false;      // true during perspective gameplay court
    bool spritesFirst = false;

    std::vector<uint16_t> rozPens;     // size = width * height (kEmptyPen if empty)
    std::vector<uint16_t> spritePens;  // size = width * height (kEmptyPen if transparent)
    std::vector<uint8_t> spriteZ;      // size = width * height
    std::vector<int16_t> spriteOwner;  // size = width * height (sprite list entry owning the pixel, -1: none)
    std::vector<uint8_t> shadowMask;   // size = width * height (0..255 from hardware shadow pen)
    std::vector<uint16_t> ttlPens;     // size = width * height (kEmptyPen if transparent)
    std::vector<SpriteBox> sprites;

    void Reset(int w, int h) {
        width = w;
        height = h;
        const size_t n = static_cast<size_t>(w) * static_cast<size_t>(h);
        rozPens.assign(n, kEmptyPen);
        spritePens.assign(n, kEmptyPen);
        spriteZ.assign(n, 0);
        spriteOwner.assign(n, -1);
        shadowMask.assign(n, 0);
        ttlPens.assign(n, kEmptyPen);
        sprites.clear();
    }
};

class Compositor {
public:
    Config cfg;

    // Loads defaults from environment variables (CPS2RECOMP_RG_FX, CPS2RECOMP_RG_WIDE, etc.).
    // Safe to call once at startup.
    void LoadFromEnv();

    // Composites separated layers into dst (stride = dstStride, width = layers.width, height = layers.height).
    // pal is the 1024-entry big-endian xBGR555 palette (2048 bytes).
    void Composite(const Layers &layers, const uint8_t *pal, uint32_t *dst, int dstStride, uint64_t frame);

    void ResetTemporalState();

    // F5: a synthesized picture (between two frames) composites the same layers through the
    // same effects without advancing their temporal state. ScreenUpdate saves the baseline
    // before compositing the drawn frame; a synthesis pushes the live state, restores the
    // baseline, composites, and pops the live state back
    void SaveBaseline();
    void PushState();
    void PopState();
    void RestoreBaseline();
    bool HasBaseline() const { return m_hasBaseline; }

private:
    bool m_envLoaded = false;
    bool m_seeded = false;
    uint64_t m_lastFrame = 0;
    uint32_t m_rng = 0x12345678u;
    float m_prevAvgLuma = 0.0f;
    float m_flashEnergy = 0.0f;

    std::vector<uint8_t> m_courtMask;      // 0..255 court/parquet confidence
    std::vector<float> m_softShadow;       // blurred hardware + cast shadow strength
    std::vector<float> m_reflR, m_reflG, m_reflB, m_reflA;
    std::vector<float> m_bloomSrcR, m_bloomSrcG, m_bloomSrcB;
    std::vector<float> m_bloomTmpR, m_bloomTmpG, m_bloomTmpB;
    std::vector<float> m_bloomOutR, m_bloomOutG, m_bloomOutB;
    std::vector<float> m_baseR, m_baseG, m_baseB;
    std::vector<float> m_sprR, m_sprG, m_sprB;
    std::vector<uint8_t> m_sprA;
    std::vector<float> m_trailR, m_trailG, m_trailB, m_trailA;
    int m_trailW = 0, m_trailH = 0;

    std::vector<Particle> m_particles;
    std::vector<PrevSprite> m_prevSprites;
    std::vector<PrevSprite> m_curSprites;   // reused buffer (zero per-frame alloc)
    std::vector<int> m_rowCourtVotes;       // reused buffer (zero per-frame alloc)
    std::vector<uint8_t> m_prevSprA;        // previous frame sprite alpha for speed-gated trails
    std::vector<float> m_softShadowFar;     // wider blur pass for airborne shadows

    // Optional frame-time stats (when CPS2RECOMP_RG_PERF=1)
    bool m_logPerf = false;
    std::vector<double> m_frameTimesMs;

    // The state a synthesis must not advance (see SaveBaseline)
    struct TemporalState {
        std::vector<Particle> particles;
        std::vector<PrevSprite> prevSprites, curSprites;
        std::vector<float> trailR, trailG, trailB, trailA;
        int trailW = 0, trailH = 0;
        std::vector<uint8_t> prevSprA;
        float prevAvgLuma = 0.0f, flashEnergy = 0.0f;
        uint32_t rng = 0;
        uint64_t lastFrame = 0;
        bool seeded = false;
        std::vector<double> frameTimesMs;
    };
    TemporalState m_baseline, m_pushed;
    bool m_hasBaseline = false;
    void CaptureInto(TemporalState &s) const;
    void ApplyFrom(const TemporalState &s);

    float Rand01();
    void EnsureBuffers(int w, int h);
    void BuildCourtMask(const Layers &layers, const uint32_t *palRgba);
    void UpdateParticles(const Layers &layers, int courtTopY, bool isGameplay);
    void RenderParticles(float *r, float *g, float *b, int w, int h, bool isGameplay);
};

} // namespace rungun_fx
