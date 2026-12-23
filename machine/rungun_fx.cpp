// SPDX-License-Identifier: GPL-3.0-only
// Run and Gun Recomp — Enhanced Graphical Layer Pipeline & FX Compositor
#include "rungun_fx.h"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>

namespace rungun_fx {

bool g_wideCulling = false;

namespace {

inline uint16_t ReadBE16(const uint8_t *p) {
    return static_cast<uint16_t>((static_cast<uint16_t>(p[0]) << 8) | p[1]);
}

inline void DecodePalette(const uint8_t *pal, uint32_t out[1024]) {
    for (int i = 0; i < 1024; ++i) {
        const uint16_t entry = ReadBE16(pal + i * 2);
        const uint32_t r5 = (entry >> 0) & 0x1Fu;
        const uint32_t g5 = (entry >> 5) & 0x1Fu;
        const uint32_t b5 = (entry >> 10) & 0x1Fu;
        const uint32_t r = (r5 << 3) | (r5 >> 2);
        const uint32_t g = (g5 << 3) | (g5 >> 2);
        const uint32_t b = (b5 << 3) | (b5 >> 2);
        out[i] = 0xFF000000u | r | (g << 8) | (b << 16);
    }
}

inline float Clamp01(float v) {
    return v < 0.0f ? 0.0f : (v > 1.0f ? 1.0f : v);
}

inline float Luma(float r, float g, float b) {
    return 0.2126f * r + 0.7152f * g + 0.0722f * b;
}

inline bool EnvFlag(const char *name, bool fallback) {
    const char *v = std::getenv(name);
    if (!v || !*v) return fallback;
    if (std::strcmp(v, "0") == 0 || std::strcmp(v, "off") == 0 || std::strcmp(v, "false") == 0) return false;
    return true;
}

void BlurBoxSeparable(std::vector<float> &buf, std::vector<float> &tmp, int w, int h, int radius) {
    if (radius <= 0 || w <= 0 || h <= 0) return;
    tmp.resize(buf.size());
    for (int y = 0; y < h; ++y) {
        const int row = y * w;
        float sum = 0.0f;
        int count = 0;
        for (int x = 0; x <= std::min(radius, w - 1); ++x) {
            sum += buf[static_cast<size_t>(row + x)];
            ++count;
        }
        for (int x = 0; x < w; ++x) {
            tmp[static_cast<size_t>(row + x)] = sum / static_cast<float>(count);
            const int addX = x + radius + 1;
            const int remX = x - radius;
            if (addX < w) { sum += buf[static_cast<size_t>(row + addX)]; ++count; }
            if (remX >= 0) { sum -= buf[static_cast<size_t>(row + remX)]; --count; }
        }
    }
    for (int x = 0; x < w; ++x) {
        float sum = 0.0f;
        int count = 0;
        for (int y = 0; y <= std::min(radius, h - 1); ++y) {
            sum += tmp[static_cast<size_t>(y * w + x)];
            ++count;
        }
        for (int y = 0; y < h; ++y) {
            buf[static_cast<size_t>(y * w + x)] = sum / static_cast<float>(count);
            const int addY = y + radius + 1;
            const int remY = y - radius;
            if (addY < h) { sum += tmp[static_cast<size_t>(addY * w + x)]; ++count; }
            if (remY >= 0) { sum -= tmp[static_cast<size_t>(remY * w + x)]; --count; }
        }
    }
}

void BlurRGBQuarter(const std::vector<float> &inR, const std::vector<float> &inG, const std::vector<float> &inB,
                    std::vector<float> &tmpR, std::vector<float> &tmpG, std::vector<float> &tmpB,
                    std::vector<float> &outR, std::vector<float> &outG, std::vector<float> &outB,
                    int w, int h) {
    const int qw = std::max(1, (w + 3) / 4);
    const int qh = std::max(1, (h + 3) / 4);
    const size_t qn = static_cast<size_t>(qw) * static_cast<size_t>(qh);
    tmpR.assign(qn, 0.0f); tmpG.assign(qn, 0.0f); tmpB.assign(qn, 0.0f);
    outR.assign(qn, 0.0f); outG.assign(qn, 0.0f); outB.assign(qn, 0.0f);

    for (int qy = 0; qy < qh; ++qy) {
        const int y0 = qy * 4;
        const int y1 = std::min(h, y0 + 4);
        for (int qx = 0; qx < qw; ++qx) {
            const int x0 = qx * 4;
            const int x1 = std::min(w, x0 + 4);
            float sr = 0.0f, sg = 0.0f, sb = 0.0f;
            int c = 0;
            for (int y = y0; y < y1; ++y) {
                for (int x = x0; x < x1; ++x) {
                    const size_t i = static_cast<size_t>(y * w + x);
                    sr += inR[i]; sg += inG[i]; sb += inB[i];
                    ++c;
                }
            }
            const float inv = c > 0 ? 1.0f / static_cast<float>(c) : 0.0f;
            const size_t qi = static_cast<size_t>(qy * qw + qx);
            outR[qi] = sr * inv; outG[qi] = sg * inv; outB[qi] = sb * inv;
        }
    }

    for (int pass = 0; pass < 2; ++pass) {
        BlurBoxSeparable(outR, tmpR, qw, qh, 3);
        BlurBoxSeparable(outG, tmpG, qw, qh, 3);
        BlurBoxSeparable(outB, tmpB, qw, qh, 3);
    }
}

// Finds the ground shadow centroid directly underneath a sprite from the real hardware shadowMask.
// On Run and Gun GX247, when a player jumps or the ball is airborne, the 68000 places the hardware
// shadow oval below the sprite at the ground plane coordinate.
int FindGroundShadowY(const Layers &layers, const SpriteBox &sb, int maxDropPx) {
    const int w = layers.width;
    const int h = layers.height;
    const int x0 = std::max(0, sb.minX - 4);
    const int x1 = std::min(w - 1, sb.maxX + 4);
    const int y0 = std::max(0, sb.footY - 6);
    const int y1 = std::min(h - 1, sb.footY + maxDropPx);

    long long sumY = 0;
    int count = 0;
    for (int y = y0; y <= y1; ++y) {
        const int row = y * w;
        for (int x = x0; x <= x1; ++x) {
            if (layers.shadowMask[static_cast<size_t>(row + x)]) {
                sumY += y;
                ++count;
            }
        }
    }
    if (count < 4) return sb.footY; // grounded or no matching hardware shadow
    return static_cast<int>(sumY / count);
}

} // namespace

void Compositor::LoadFromEnv() {
    if (m_envLoaded) return;
    m_envLoaded = true;
    const bool master = EnvFlag("CPS2RECOMP_RG_FX", false);
    if (master) {
        cfg.shadows = true;
        cfg.reflections = true;
        cfg.lighting = true;
        cfg.bloom = true;
        cfg.particles = true;
        cfg.trails = true;
    }
    cfg.shadows = EnvFlag("CPS2RECOMP_RG_SHADOWS", cfg.shadows);
    cfg.reflections = EnvFlag("CPS2RECOMP_RG_REFLECTIONS", cfg.reflections);
    cfg.lighting = EnvFlag("CPS2RECOMP_RG_LIGHTING", cfg.lighting);
    cfg.bloom = EnvFlag("CPS2RECOMP_RG_BLOOM", cfg.bloom);
    cfg.particles = EnvFlag("CPS2RECOMP_RG_PARTICLES", cfg.particles);
    cfg.trails = EnvFlag("CPS2RECOMP_RG_TRAILS", cfg.trails);
    cfg.wide16_9 = EnvFlag("CPS2RECOMP_RG_WIDE", cfg.wide16_9);
    m_logPerf = EnvFlag("CPS2RECOMP_RG_PERF", false);
}

void Compositor::ResetTemporalState() {
    m_particles.clear();
    m_prevSprites.clear();
    m_trailA.clear();
    m_trailR.clear();
    m_trailG.clear();
    m_trailB.clear();
    m_prevSprA.clear();
    m_trailW = 0;
    m_trailH = 0;
    m_prevAvgLuma = 0.0f;
    m_flashEnergy = 0.0f;
    m_seeded = false;
    m_hasBaseline = false; // (a baseline saved before the reset is not the state to composite from)
}

void Compositor::CaptureInto(TemporalState &s) const {
    // (F5/120 Hz: only the state the active effects actually advance is copied)
    if (cfg.particles) {
        s.particles = m_particles;
        s.prevSprites = m_prevSprites;
        s.curSprites = m_curSprites;
    }
    if (cfg.trails) {
        s.trailR = m_trailR;
        s.trailG = m_trailG;
        s.trailB = m_trailB;
        s.trailA = m_trailA;
        s.prevSprA = m_prevSprA;
    }
    s.trailW = m_trailW;
    s.trailH = m_trailH;
    s.prevAvgLuma = m_prevAvgLuma;
    s.flashEnergy = m_flashEnergy;
    s.rng = m_rng;
    s.lastFrame = m_lastFrame;
    s.seeded = m_seeded;
    if (m_logPerf) {
        s.frameTimesMs = m_frameTimesMs;
    }
}

void Compositor::ApplyFrom(const TemporalState &s) {
    if (cfg.particles) {
        m_particles = s.particles;
        m_prevSprites = s.prevSprites;
        m_curSprites = s.curSprites;
    }
    if (cfg.trails) {
        m_trailR = s.trailR;
        m_trailG = s.trailG;
        m_trailB = s.trailB;
        m_trailA = s.trailA;
        m_prevSprA = s.prevSprA;
    }
    m_trailW = s.trailW;
    m_trailH = s.trailH;
    m_prevAvgLuma = s.prevAvgLuma;
    m_flashEnergy = s.flashEnergy;
    m_rng = s.rng;
    m_lastFrame = s.lastFrame;
    m_seeded = s.seeded;
    if (m_logPerf) {
        m_frameTimesMs = s.frameTimesMs;
    }
}

void Compositor::SaveBaseline() {
    CaptureInto(m_baseline);
    m_hasBaseline = true;
}

void Compositor::PushState() {
    CaptureInto(m_pushed);
}

void Compositor::PopState() {
    ApplyFrom(m_pushed);
}

void Compositor::RestoreBaseline() {
    if (m_hasBaseline) {
        ApplyFrom(m_baseline);
    }
}

float Compositor::Rand01() {
    uint32_t x = m_rng;
    x ^= x << 13;
    x ^= x >> 17;
    x ^= x << 5;
    m_rng = x ? x : 0x9E3779B9u;
    return static_cast<float>(x & 0x00FFFFFFu) / static_cast<float>(0x01000000u);
}

void Compositor::EnsureBuffers(int w, int h) {
    const size_t n = static_cast<size_t>(w) * static_cast<size_t>(h);
    if (m_baseR.size() != n) {
        m_courtMask.assign(n, 0);
        m_softShadow.assign(n, 0.0f);
        m_softShadowFar.assign(n, 0.0f);
        m_reflR.assign(n, 0.0f); m_reflG.assign(n, 0.0f); m_reflB.assign(n, 0.0f); m_reflA.assign(n, 0.0f);
        m_bloomSrcR.assign(n, 0.0f); m_bloomSrcG.assign(n, 0.0f); m_bloomSrcB.assign(n, 0.0f);
        m_baseR.assign(n, 0.0f); m_baseG.assign(n, 0.0f); m_baseB.assign(n, 0.0f);
        m_sprR.assign(n, 0.0f); m_sprG.assign(n, 0.0f); m_sprB.assign(n, 0.0f);
        m_sprA.assign(n, 0);
        m_rowCourtVotes.assign(static_cast<size_t>(h), 0);
    }
    if (m_trailW != w || m_trailH != h) {
        m_trailW = w;
        m_trailH = h;
        m_trailR.assign(n, 0.0f);
        m_trailG.assign(n, 0.0f);
        m_trailB.assign(n, 0.0f);
        m_trailA.assign(n, 0.0f);
        m_prevSprA.assign(n, 0);
    }
}

void Compositor::BuildCourtMask(const Layers &layers, const uint32_t *palRgba) {
    const int w = layers.width;
    const int h = layers.height;
    std::fill(m_courtMask.begin(), m_courtMask.end(), 0);
    if (!layers.lineMode) return;

    m_rowCourtVotes.assign(static_cast<size_t>(h), 0);
    for (int y = 48; y < h; ++y) {
        const int row = y * w;
        int votes = 0;
        for (int x = 0; x < w; ++x) {
            const uint16_t pen = layers.rozPens[static_cast<size_t>(row + x)];
            if (pen == kEmptyPen || pen >= 1024) continue;
            const uint32_t c = palRgba[pen];
            const int r = static_cast<int>(c & 0xFFu);
            const int g = static_cast<int>((c >> 8) & 0xFFu);
            const int b = static_cast<int>((c >> 16) & 0xFFu);
            const int luma = (r * 3 + g * 6 + b) / 10;
            const bool isParquet = (r >= 145 && g >= 95 && b <= g - 12 && r >= g + 8);
            const int maxC = std::max(r, std::max(g, b));
            const int minC = std::min(r, std::min(g, b));
            const int sat = maxC - minC;
            const bool isPainted = (sat >= 65 && maxC >= 120 && y >= 72);
            const bool isLine = (luma >= 210 && sat <= 35 && y >= 76);
            if (isParquet || isPainted || isLine) ++votes;
        }
        m_rowCourtVotes[static_cast<size_t>(y)] = votes;
    }

    int courtTopY = h;
    const int threshold = (w * 42) / 100;
    for (int y = 48; y < h - 4; ++y) {
        if (m_rowCourtVotes[static_cast<size_t>(y)] > threshold &&
            m_rowCourtVotes[static_cast<size_t>(y + 1)] > threshold &&
            m_rowCourtVotes[static_cast<size_t>(y + 2)] > threshold) {
            courtTopY = y;
            break;
        }
    }
    if (courtTopY >= h) return;

    for (int y = courtTopY; y < h; ++y) {
        const float rowRamp = Clamp01(static_cast<float>(y - courtTopY + 1) / 5.0f);
        const int row = y * w;
        for (int x = 0; x < w; ++x) {
            const uint16_t pen = layers.rozPens[static_cast<size_t>(row + x)];
            if (pen == kEmptyPen || pen >= 1024) continue;
            const uint32_t c = palRgba[pen];
            const int r = static_cast<int>(c & 0xFFu);
            const int g = static_cast<int>((c >> 8) & 0xFFu);
            const int b = static_cast<int>((c >> 16) & 0xFFu);
            const int maxC = std::max(r, std::max(g, b));
            const int minC = std::min(r, std::min(g, b));
            const int luma = (r * 3 + g * 6 + b) / 10;

            float conf = 0.0f;
            if (r >= 135 && g >= 85 && r >= g + 6 && b <= g) {
                conf = 1.0f; // hardwood parquet reflects strongly
            } else if ((maxC - minC) >= 55 && maxC >= 105) {
                conf = 0.78f; // painted keys & team logos reflect moderately
            } else if (luma >= 200) {
                conf = 0.62f; // chalk lines
            } else if (y >= courtTopY + 12 && luma >= 40) {
                conf = 0.45f; // logo outlines still receive shadows
            }
            m_courtMask[static_cast<size_t>(row + x)] = static_cast<uint8_t>(std::lround(Clamp01(conf * rowRamp) * 255.0f));
        }
    }
}

void Compositor::UpdateParticles(const Layers &layers, int courtTopY, bool isGameplay) {
    const int w = layers.width;
    const int h = layers.height;

    if (!m_seeded) {
        m_seeded = true;
        m_particles.reserve(160);
        for (int i = 0; i < 42; ++i) {
            Particle p;
            p.x = Rand01() * static_cast<float>(w);
            p.y = Rand01() * static_cast<float>(h);
            p.vx = (Rand01() - 0.5f) * 0.24f;
            p.vy = -0.05f - Rand01() * 0.16f;
            p.life = 1.0f;
            p.maxLife = 1.0f;
            p.size = 1.0f + Rand01() * 1.4f;
            p.r = 255; p.g = 240; p.b = 195;
            p.kind = 0; // floating arena dust mote
            m_particles.push_back(p);
        }
    }

    for (size_t i = 0; i < m_particles.size(); ) {
        Particle &p = m_particles[i];
        p.x += p.vx;
        p.y += p.vy;
        if (p.kind == 0) {
            if (p.x < 0.0f) p.x += static_cast<float>(w);
            if (p.x >= static_cast<float>(w)) p.x -= static_cast<float>(w);
            if (p.y < 0.0f) p.y += static_cast<float>(h);
            if (p.y >= static_cast<float>(h)) p.y -= static_cast<float>(h);
            ++i;
        } else {
            p.life -= 1.0f;
            if (p.kind == 1) {
                p.vx *= 0.90f;
                p.vy *= 0.92f;
                p.size += 0.14f;
            } else if (p.kind == 3) {
                p.vy += 0.08f;
            }
            if (p.life <= 0.0f) {
                m_particles[i] = m_particles.back();
                m_particles.pop_back();
            } else {
                ++i;
            }
        }
    }

    if (!isGameplay) {
        m_prevSprites.clear();
        return;
    }

    // Sneaker dust puffs from fast-moving court sprites (zero per-frame heap alloc).
    m_curSprites.clear();
    for (const SpriteBox &sb : layers.sprites) {
        if (sb.isShadowOnly) continue;
        const int sw = sb.maxX - sb.minX + 1;
        const int sh = sb.maxY - sb.minY + 1;
        if (sw < 14 || sh < 28 || sh > 140) continue;
        const float cx = 0.5f * static_cast<float>(sb.minX + sb.maxX);
        const float fy = static_cast<float>(std::clamp(sb.footY, 0, h - 1));
        if (fy < static_cast<float>(courtTopY)) continue;

        m_curSprites.push_back({cx, fy, sw, sh});

        float bestDist = 18.0f;
        float bestDx = 0.0f;
        bool matched = false;
        for (const PrevSprite &ps : m_prevSprites) {
            const float dx = cx - ps.cx;
            const float dy = fy - ps.footY;
            const float d = std::sqrt(dx * dx + dy * dy);
            if (d < bestDist) {
                bestDist = d;
                bestDx = dx;
                matched = true;
            }
        }
        if (matched && std::fabs(bestDx) >= 1.8f && m_particles.size() < 150 && Rand01() < 0.50f) {
            Particle p;
            p.x = cx + (Rand01() - 0.5f) * 10.0f;
            p.y = fy - 1.0f - Rand01() * 3.0f;
            p.vx = -bestDx * 0.16f + (Rand01() - 0.5f) * 0.30f;
            p.vy = -0.22f - Rand01() * 0.35f;
            p.maxLife = 16.0f + Rand01() * 12.0f;
            p.life = p.maxLife;
            p.size = 1.8f + Rand01() * 2.0f;
            p.r = 240; p.g = 216; p.b = 176;
            p.kind = 1; // court sneaker dust puff
            m_particles.push_back(p);
        }
    }
    std::swap(m_prevSprites, m_curSprites);

    // NO synthetic random crowd/photographer flashes!
    // Only real game flash spikes (dunk whiteout in ROZ/palette) spawn subtle impact sparks.
    if (m_flashEnergy > 0.45f && m_particles.size() < 155) {
        for (int b = 0; b < 3; ++b) {
            Particle p;
            const float ang = Rand01() * 6.2831853f;
            const float spd = 0.8f + Rand01() * 2.0f;
            p.x = static_cast<float>(w) * (0.38f + Rand01() * 0.24f);
            p.y = static_cast<float>(h) * (0.18f + Rand01() * 0.20f);
            p.vx = std::cos(ang) * spd;
            p.vy = std::sin(ang) * spd - 0.45f;
            p.maxLife = 14.0f + Rand01() * 12.0f;
            p.life = p.maxLife;
            p.size = 1.3f + Rand01() * 1.4f;
            p.r = 255; p.g = 228; p.b = 150;
            p.kind = 3; // dunk flash spark
            m_particles.push_back(p);
        }
    }
}

void Compositor::RenderParticles(float *r, float *g, float *b, int w, int h, bool isGameplay) {
    for (const Particle &p : m_particles) {
        if (p.kind == 0 && !isGameplay) continue;
        float alpha = 1.0f;
        if (p.kind == 0) {
            const float nx = (p.x / static_cast<float>(w)) * 2.0f - 1.0f;
            const float ny = (p.y / static_cast<float>(h)) * 2.0f - 1.0f;
            const float spot = Clamp01(1.0f - (nx * nx * 0.75f + ny * ny * 0.55f));
            alpha = 0.26f * spot;
        } else if (p.kind == 1) {
            alpha = 0.36f * Clamp01(p.life / p.maxLife);
        } else if (p.kind == 3) {
            alpha = 0.68f * Clamp01(p.life / p.maxLife);
        }
        if (alpha <= 0.01f) continue;

        const int rad = std::max(1, static_cast<int>(std::ceil(p.size)));
        const int px0 = std::max(0, static_cast<int>(p.x) - rad);
        const int px1 = std::min(w - 1, static_cast<int>(p.x) + rad);
        const int py0 = std::max(0, static_cast<int>(p.y) - rad);
        const int py1 = std::min(h - 1, static_cast<int>(p.y) + rad);
        const float pr = static_cast<float>(p.r) / 255.0f;
        const float pg = static_cast<float>(p.g) / 255.0f;
        const float pb = static_cast<float>(p.b) / 255.0f;
        const float invR2 = 1.0f / std::max(0.5f, p.size * p.size);

        for (int py = py0; py <= py1; ++py) {
            const float dy = static_cast<float>(py) - p.y;
            for (int px = px0; px <= px1; ++px) {
                const float dx = static_cast<float>(px) - p.x;
                const float d2 = (dx * dx + dy * dy) * invR2;
                if (d2 >= 1.0f) continue;
                const float fall = (1.0f - d2) * alpha;
                const size_t idx = static_cast<size_t>(py * w + px);
                if (p.kind == 1) {
                    r[idx] = r[idx] * (1.0f - fall) + pr * fall;
                    g[idx] = g[idx] * (1.0f - fall) + pg * fall;
                    b[idx] = b[idx] * (1.0f - fall) + pb * fall;
                } else {
                    r[idx] = std::min(1.0f, r[idx] + pr * fall);
                    g[idx] = std::min(1.0f, g[idx] + pg * fall);
                    b[idx] = std::min(1.0f, b[idx] + pb * fall);
                }
            }
        }
    }
}

void Compositor::Composite(const Layers &layers, const uint8_t *pal, uint32_t *dst, int dstStride, uint64_t frame) {
    const auto tStart = m_logPerf ? std::chrono::steady_clock::now() : std::chrono::steady_clock::time_point{};
    const int w = layers.width;
    const int h = layers.height;
    const size_t n = static_cast<size_t>(w) * static_cast<size_t>(h);
    EnsureBuffers(w, h);

    if (frame < m_lastFrame || frame > m_lastFrame + 10) {
        ResetTemporalState();
    }
    m_lastFrame = frame;

    uint32_t palRgba[1024];
    DecodePalette(pal, palRgba);

    // 1. Decode ROZ base layer and measure average luma (for real dunk flash detection)
    float lumaSum = 0.0f;
    for (size_t i = 0; i < n; ++i) {
        const uint16_t pen = layers.rozPens[i];
        if (pen == kEmptyPen || pen >= 1024) {
            m_baseR[i] = 0.0f; m_baseG[i] = 0.0f; m_baseB[i] = 0.0f;
        } else {
            const uint32_t c = palRgba[pen];
            const float r = static_cast<float>(c & 0xFFu) / 255.0f;
            const float g = static_cast<float>((c >> 8) & 0xFFu) / 255.0f;
            const float b = static_cast<float>((c >> 16) & 0xFFu) / 255.0f;
            m_baseR[i] = r; m_baseG[i] = g; m_baseB[i] = b;
            lumaSum += Luma(r, g, b);
        }
    }
    const float avgLuma = n > 0 ? lumaSum / static_cast<float>(n) : 0.0f;
    const float lumaJump = avgLuma - m_prevAvgLuma;
    m_prevAvgLuma = avgLuma;
    if (lumaJump > 0.16f) {
        m_flashEnergy = std::min(1.0f, m_flashEnergy + lumaJump * 2.2f);
    } else {
        m_flashEnergy *= 0.80f;
    }

    // 2. Build court/parquet mask when needed
    int courtTopY = h;
    if (layers.lineMode && (cfg.reflections || cfg.shadows || cfg.particles || cfg.lighting)) {
        BuildCourtMask(layers, palRgba);
        for (int y = 0; y < h; ++y) {
            int cnt = 0;
            const int row = y * w;
            for (int x = 0; x < w; ++x) {
                if (m_courtMask[static_cast<size_t>(row + x)] > 120) ++cnt;
            }
            if (cnt > (w * 35) / 100) { courtTopY = y; break; }
        }
    } else {
        std::fill(m_courtMask.begin(), m_courtMask.end(), 0);
    }

    // 3. Decode sprite layer into RGB + Alpha
    for (size_t i = 0; i < n; ++i) {
        const uint16_t pen = layers.spritePens[i];
        if (pen == kEmptyPen || pen >= 1024) {
            m_sprA[i] = 0;
            m_sprR[i] = 0.0f; m_sprG[i] = 0.0f; m_sprB[i] = 0.0f;
        } else {
            const uint32_t c = palRgba[pen];
            m_sprA[i] = 255;
            m_sprR[i] = static_cast<float>(c & 0xFFu) / 255.0f;
            m_sprG[i] = static_cast<float>((c >> 8) & 0xFFu) / 255.0f;
            m_sprB[i] = static_cast<float>((c >> 16) & 0xFFu) / 255.0f;
        }
    }

    // 4. Court Parquet Reflections (clearly perceptible, strictly masked to court floor)
    if (cfg.reflections && layers.lineMode) {
        std::fill(m_reflR.begin(), m_reflR.end(), 0.0f);
        std::fill(m_reflG.begin(), m_reflG.end(), 0.0f);
        std::fill(m_reflB.begin(), m_reflB.end(), 0.0f);
        std::fill(m_reflA.begin(), m_reflA.end(), 0.0f);

        const float wavePhase = static_cast<float>(frame) * 0.055f;
        for (const SpriteBox &sb : layers.sprites) {
            if (sb.isShadowOnly) continue;
            const int sh = sb.maxY - sb.minY + 1;
            const int sw = sb.maxX - sb.minX + 1;
            if (sh < 14 || sw < 8 || sh > 160) continue;
            const int footY = std::clamp(sb.footY, 0, h - 1);
            if (footY < courtTopY - 2) continue;

            // Fade reflection softly if the player jumps high off the floor
            const int groundY = FindGroundShadowY(layers, sb, 56);
            const int airH = std::max(0, groundY - footY);
            const float groundFade = Clamp01(1.0f - static_cast<float>(airH) / 44.0f);
            if (groundFade <= 0.05f) continue;

            const int reflHeight = std::min(34, std::max(12, (sh * 48) / 100));
            const int x0 = std::max(0, sb.minX);
            const int x1 = std::min(w - 1, sb.maxX);

            for (int dy = 1; dy <= reflHeight; ++dy) {
                const int dstY = groundY + dy;
                if (dstY >= h) break;
                const int srcY = footY - static_cast<int>(static_cast<float>(dy) / 0.52f);
                if (srcY < sb.minY || srcY < 0 || srcY >= h) break;

                const float fade = 1.0f - static_cast<float>(dy) / static_cast<float>(reflHeight);
                const float rowAlpha = 0.36f * fade * fade * groundFade;
                const int wobble = static_cast<int>(std::lround(std::sin(static_cast<float>(dy) * 0.65f + wavePhase) * 0.55f));

                for (int x = x0; x <= x1; ++x) {
                    const int dstX = x + wobble;
                    if (dstX < 0 || dstX >= w) continue;
                    const size_t dIdx = static_cast<size_t>(dstY * w + dstX);
                    const uint8_t cm = m_courtMask[dIdx];
                    if (cm < 56) continue;
                    const size_t sIdx = static_cast<size_t>(srcY * w + x);
                    if (m_sprA[sIdx] == 0) continue;
                    const float a = rowAlpha * (static_cast<float>(cm) / 255.0f);
                    if (a > m_reflA[dIdx]) {
                        m_reflR[dIdx] = m_sprR[sIdx];
                        m_reflG[dIdx] = m_sprG[sIdx];
                        m_reflB[dIdx] = m_sprB[sIdx];
                        m_reflA[dIdx] = a;
                    }
                }
            }
        }

        for (size_t i = 0; i < n; ++i) {
            const float a = m_reflA[i];
            if (a <= 0.001f) continue;
            const float rr = m_reflR[i] * 0.90f + 0.10f * m_baseR[i];
            const float rg = m_reflG[i] * 0.88f + 0.12f * m_baseG[i];
            const float rb = m_reflB[i] * 0.82f + 0.18f * m_baseB[i];
            m_baseR[i] = m_baseR[i] * (1.0f - a) + rr * a;
            m_baseG[i] = m_baseG[i] * (1.0f - a) + rg * a;
            m_baseB[i] = m_baseB[i] * (1.0f - a) + rb * a;
        }
    }

    // 5. Height-Aware Dynamic Shadows (grounded contact vs airborne soft expanded shadows)
    if (cfg.shadows) {
        std::fill(m_softShadow.begin(), m_softShadow.end(), 0.0f);
        std::fill(m_softShadowFar.begin(), m_softShadowFar.end(), 0.0f);

        // Start from the real hardware shadow oval mask, split by whether a grounded sprite overlaps it.
        for (size_t i = 0; i < n; ++i) {
            if (layers.shadowMask[i]) {
                m_softShadow[i] = 0.82f;
            }
        }

        if (layers.lineMode) {
            const float centerX = static_cast<float>(w) * 0.5f;
            for (const SpriteBox &sb : layers.sprites) {
                if (sb.isShadowOnly) continue;
                const int sh = sb.maxY - sb.minY + 1;
                const int sw = sb.maxX - sb.minX + 1;
                if (sw < 6 || sh < 6 || sh > 150) continue;

                // Measure real height above the ground from the paired hardware shadow oval.
                const int groundY = FindGroundShadowY(layers, sb, 64);
                const int heightPx = std::max(0, groundY - sb.footY);
                const float airT = Clamp01(static_cast<float>(heightPx) / 48.0f); // 0=grounded, 1=high jump/ball

                // Small sprite (likely basketball): dynamic round shadow anchored on the ground.
                if (sw <= 22 && sh <= 22) {
                    if (groundY < courtTopY || groundY >= h) continue;
                    const float cx = 0.5f * static_cast<float>(sb.minX + sb.maxX);
                    const float rx = (4.5f + airT * 4.0f);
                    const float ry = (2.0f + airT * 1.6f);
                    const float strength = 0.65f * (1.0f - airT * 0.55f);
                    const int px0 = std::max(0, static_cast<int>(cx - rx - 1));
                    const int px1 = std::min(w - 1, static_cast<int>(cx + rx + 1));
                    const int py0 = std::max(0, static_cast<int>(groundY - ry - 1));
                    const int py1 = std::min(h - 1, static_cast<int>(groundY + ry + 1));
                    for (int py = py0; py <= py1; ++py) {
                        const float dy = (static_cast<float>(py) - static_cast<float>(groundY)) / ry;
                        for (int px = px0; px <= px1; ++px) {
                            const float dx = (static_cast<float>(px) - cx) / rx;
                            const float d2 = dx * dx + dy * dy;
                            if (d2 >= 1.0f) continue;
                            const size_t dIdx = static_cast<size_t>(py * w + px);
                            if (m_courtMask[dIdx] < 48) continue;
                            const float val = (1.0f - d2) * strength;
                            if (airT > 0.25f) m_softShadowFar[dIdx] = std::max(m_softShadowFar[dIdx], val);
                            else m_softShadow[dIdx] = std::max(m_softShadow[dIdx], val);
                        }
                    }
                    continue;
                }

                // Tall player/referee sprite: grounded contact + directional cast silhouette
                if (sh < 24 || sw < 12) continue;
                if (groundY < courtTopY || groundY >= h) continue;

                const float spriteCX = 0.5f * static_cast<float>(sb.minX + sb.maxX);
                const float shearPerY = ((spriteCX - centerX) / centerX) * 0.28f + 0.06f;
                const int castH = std::min(24, std::max(8, (sh * 30) / 100));
                const float peakStrength = 0.62f * (1.0f - airT * 0.52f);
                const int x0 = std::max(0, sb.minX);
                const int x1 = std::min(w - 1, sb.maxX);

                for (int dy = 0; dy < castH; ++dy) {
                    const int dstY = groundY + dy;
                    if (dstY >= h) break;
                    const int srcY = sb.footY - static_cast<int>(static_cast<float>(dy) / (0.28f + airT * 0.08f));
                    if (srcY < sb.minY || srcY < 0 || srcY >= h) break;
                    const float fall = 1.0f - static_cast<float>(dy) / static_cast<float>(castH);
                    const float strength = peakStrength * fall;
                    const int shiftX = static_cast<int>(std::lround(static_cast<float>(dy) * shearPerY));
                    for (int x = x0; x <= x1; ++x) {
                        if (m_sprA[static_cast<size_t>(srcY * w + x)] == 0) continue;
                        const int dstX = x + shiftX;
                        if (dstX < 0 || dstX >= w) continue;
                        const size_t dIdx = static_cast<size_t>(dstY * w + dstX);
                        if (m_courtMask[dIdx] < 48) continue;
                        if (airT > 0.22f) {
                            // Jumping player: shadow goes into the softer, wider blur buffer
                            m_softShadowFar[dIdx] = std::max(m_softShadowFar[dIdx], strength);
                        } else {
                            // Grounded player: sharper, denser contact shadow
                            m_softShadow[dIdx] = std::max(m_softShadow[dIdx], strength);
                        }
                    }
                }
            }
        }

        // Near/contact shadows get a tight blur (radius 1); airborne shadows get a wider blur (radius 3).
        BlurBoxSeparable(m_softShadow, m_bloomTmpR, w, h, 1);
        BlurBoxSeparable(m_softShadowFar, m_bloomTmpR, w, h, 3);

        for (size_t i = 0; i < n; ++i) {
            const float s = Clamp01(std::max(m_softShadow[i], m_softShadowFar[i] * 0.85f));
            if (s <= 0.005f) continue;
            const float amt = s * 0.54f;
            m_baseR[i] *= (1.0f - amt * 1.03f);
            m_baseG[i] *= (1.0f - amt * 1.00f);
            m_baseB[i] *= (1.0f - amt * 0.82f);
        }
    } else {
        for (size_t i = 0; i < n; ++i) {
            if (layers.shadowMask[i]) {
                m_baseR[i] *= 0.6f;
                m_baseG[i] *= 0.6f;
                m_baseB[i] *= 0.6f;
            }
        }
    }

    // 6. Speed-Gated Motion Trails (only where sprite pixels actually vacated — no doubling on slow players)
    if (cfg.trails) {
        const float decay = 0.40f;
        for (size_t i = 0; i < n; ++i) {
            if (!m_sprA[i] && m_trailA[i] > 0.04f) {
                const float ta = m_trailA[i] * 0.14f;
                m_baseR[i] = m_baseR[i] * (1.0f - ta) + m_trailR[i] * ta;
                m_baseG[i] = m_baseG[i] * (1.0f - ta) + m_trailG[i] * ta;
                m_baseB[i] = m_baseB[i] * (1.0f - ta) + m_trailB[i] * ta;
            }
            if (m_sprA[i]) {
                m_trailR[i] = m_sprR[i];
                m_trailG[i] = m_sprG[i];
                m_trailB[i] = m_sprB[i];
                m_trailA[i] = 1.0f;
            } else {
                m_trailA[i] *= decay;
            }
        }
    }

    // 7. Composite Sprites over Base (with perceptible overhead Rim Lighting on edges)
    if (layers.spritesFirst) {
        for (size_t i = 0; i < n; ++i) {
            if (layers.rozPens[i] == kEmptyPen && m_sprA[i]) {
                m_baseR[i] = m_sprR[i];
                m_baseG[i] = m_sprG[i];
                m_baseB[i] = m_sprB[i];
            }
        }
    } else {
        for (int y = 0; y < h; ++y) {
            const int row = y * w;
            for (int x = 0; x < w; ++x) {
                const size_t i = static_cast<size_t>(row + x);
                if (!m_sprA[i]) continue;
                float sr = m_sprR[i], sg = m_sprG[i], sb = m_sprB[i];
                if (cfg.lighting && layers.lineMode && y > 0 && x > 0 && x < w - 1) {
                    const bool topEdge = (m_sprA[static_cast<size_t>((y - 1) * w + x)] == 0);
                    const bool sideEdge = (m_sprA[i - 1] == 0) || (m_sprA[i + 1] == 0);
                    if (topEdge) {
                        sr = std::min(1.0f, sr + 0.14f);
                        sg = std::min(1.0f, sg + 0.12f);
                        sb = std::min(1.0f, sb + 0.06f);
                    } else if (sideEdge) {
                        sr = std::min(1.0f, sr + 0.05f);
                        sg = std::min(1.0f, sg + 0.05f);
                        sb = std::min(1.0f, sb + 0.03f);
                    }
                }
                m_baseR[i] = sr;
                m_baseG[i] = sg;
                m_baseB[i] = sb;
            }
        }
    }

    // 8. Dynamic Arena Lighting (perceptible dual overhead spotlights + cool falloff + real flash response)
    if (cfg.lighting) {
        const float invW = 1.0f / static_cast<float>(w);
        const float invH = 1.0f / static_cast<float>(h);
        const float flashGlow = m_flashEnergy * 0.16f;
        for (int y = 0; y < h; ++y) {
            const float ny = static_cast<float>(y) * invH;
            const float spotY = Clamp01(1.0f - (ny - 0.58f) * (ny - 0.58f) * 1.65f);
            const int row = y * w;
            for (int x = 0; x < w; ++x) {
                const float nx = static_cast<float>(x) * invW;
                const float d1 = (nx - 0.28f) * (nx - 0.28f);
                const float d2 = (nx - 0.72f) * (nx - 0.72f);
                const float spot = Clamp01(1.0f - std::min(d1, d2) * 3.1f) * spotY;
                const float cx = nx * 2.0f - 1.0f;
                const float cy = ny * 2.0f - 1.0f;
                const float vig = Clamp01(1.0f - (cx * cx * 0.22f + cy * cy * 0.18f));

                const float lr = 0.78f * vig + 0.34f * spot + flashGlow;
                const float lg = 0.78f * vig + 0.30f * spot + flashGlow * 0.92f;
                const float lb = 0.85f * vig + 0.18f * spot + flashGlow * 0.76f;

                const size_t i = static_cast<size_t>(row + x);
                m_baseR[i] = Clamp01(m_baseR[i] * lr);
                m_baseG[i] = Clamp01(m_baseG[i] * lg);
                m_baseB[i] = Clamp01(m_baseB[i] * lb);
            }
        }
    }

    // 9. Ambient & Reactive Particles (no synthetic photographer flashes)
    if (cfg.particles) {
        UpdateParticles(layers, courtTopY, layers.lineMode);
        RenderParticles(m_baseR.data(), m_baseG.data(), m_baseB.data(), w, h, layers.lineMode);
    }

    // 10. Selective Bloom (clear soft glow on bright jerseys/lines/flashes, TTL untouched)
    if (cfg.bloom) {
        const float thresh = 0.68f;
        const float invSpan = 1.0f / (1.0f - thresh);
        for (size_t i = 0; i < n; ++i) {
            const float l = Luma(m_baseR[i], m_baseG[i], m_baseB[i]);
            if (l > thresh) {
                const float k = (l - thresh) * invSpan;
                m_bloomSrcR[i] = m_baseR[i] * k;
                m_bloomSrcG[i] = m_baseG[i] * k;
                m_bloomSrcB[i] = m_baseB[i] * k;
            } else {
                m_bloomSrcR[i] = 0.0f;
                m_bloomSrcG[i] = 0.0f;
                m_bloomSrcB[i] = 0.0f;
            }
        }
        BlurRGBQuarter(m_bloomSrcR, m_bloomSrcG, m_bloomSrcB,
                       m_bloomTmpR, m_bloomTmpG, m_bloomTmpB,
                       m_bloomOutR, m_bloomOutG, m_bloomOutB, w, h);
        const int qw = std::max(1, (w + 3) / 4);
        const int qh = std::max(1, (h + 3) / 4);
        const float bloomStrength = 0.42f;
        for (int y = 0; y < h; ++y) {
            const float fy = static_cast<float>(y) * 0.25f;
            const int y0 = std::min(qh - 1, static_cast<int>(fy));
            const int y1 = std::min(qh - 1, y0 + 1);
            const float wy = fy - static_cast<float>(y0);
            const int row = y * w;
            for (int x = 0; x < w; ++x) {
                const float fx = static_cast<float>(x) * 0.25f;
                const int x0 = std::min(qw - 1, static_cast<int>(fx));
                const int x1 = std::min(qw - 1, x0 + 1);
                const float wx = fx - static_cast<float>(x0);

                const size_t i00 = static_cast<size_t>(y0 * qw + x0);
                const size_t i10 = static_cast<size_t>(y0 * qw + x1);
                const size_t i01 = static_cast<size_t>(y1 * qw + x0);
                const size_t i11 = static_cast<size_t>(y1 * qw + x1);

                const float br = ((m_bloomOutR[i00] * (1.0f - wx) + m_bloomOutR[i10] * wx) * (1.0f - wy) +
                                  (m_bloomOutR[i01] * (1.0f - wx) + m_bloomOutR[i11] * wx) * wy) * bloomStrength;
                const float bg = ((m_bloomOutG[i00] * (1.0f - wx) + m_bloomOutG[i10] * wx) * (1.0f - wy) +
                                  (m_bloomOutG[i01] * (1.0f - wx) + m_bloomOutG[i11] * wx) * wy) * bloomStrength;
                const float bb = ((m_bloomOutB[i00] * (1.0f - wx) + m_bloomOutB[i10] * wx) * (1.0f - wy) +
                                  (m_bloomOutB[i01] * (1.0f - wx) + m_bloomOutB[i11] * wx) * wy) * bloomStrength;

                const size_t i = static_cast<size_t>(row + x);
                m_baseR[i] = std::min(1.0f, m_baseR[i] + br);
                m_baseG[i] = std::min(1.0f, m_baseG[i] + bg);
                m_baseB[i] = std::min(1.0f, m_baseB[i] + bb);
            }
        }
    }

    // 11. Output RGBA + crisp TTL HUD layer ALWAYS on top
    for (int y = 0; y < h; ++y) {
        const int row = y * w;
        uint32_t *out = dst + static_cast<size_t>(y) * static_cast<size_t>(dstStride);
        for (int x = 0; x < w; ++x) {
            const size_t i = static_cast<size_t>(row + x);
            const uint16_t ttlPen = layers.ttlPens[i];
            if (ttlPen != kEmptyPen && ttlPen < 1024) {
                out[x] = palRgba[ttlPen];
            } else {
                const uint32_t r = static_cast<uint32_t>(std::lround(Clamp01(m_baseR[i]) * 255.0f));
                const uint32_t g = static_cast<uint32_t>(std::lround(Clamp01(m_baseG[i]) * 255.0f));
                const uint32_t b = static_cast<uint32_t>(std::lround(Clamp01(m_baseB[i]) * 255.0f));
                out[x] = 0xFF000000u | r | (g << 8) | (b << 16);
            }
        }
    }

    if (m_logPerf) {
        const double ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - tStart).count();
        m_frameTimesMs.push_back(ms);
        if (m_frameTimesMs.size() == 500) {
            std::vector<double> sorted = m_frameTimesMs;
            std::sort(sorted.begin(), sorted.end());
            double sum = 0.0;
            for (double v : sorted) sum += v;
            const double avg = sum / static_cast<double>(sorted.size());
            const double p95 = sorted[static_cast<size_t>(sorted.size() * 95 / 100)];
            const double maxMs = sorted.back();
            fprintf(stderr, "RG_FX_PERF width=%d avg=%.2fms p95=%.2fms max=%.2fms\n", w, avg, p95, maxMs);
            m_frameTimesMs.clear();
        }
    }
}

} // namespace rungun_fx
