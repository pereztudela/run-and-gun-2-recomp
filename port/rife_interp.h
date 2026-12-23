// SPDX-License-Identifier: GPL-3.0-only
// Copyright (C) 2026 Tommy McLeroy. Part of cps2recomp.
//
// Experimental (F8): RIFE v4 frame interpolation through ncnn, presentation only. The flownet
// model (models/rife-v4.6) and the Warp bilinear layer follow the public RIFE/ncnn architecture;
// this glue (padding, timestep plane, inference, packing) is written for this port. Built only
// when the RG_RIFE CMake option is on; without it there is no ncnn dependency at all.
#pragma once

#include <cstdint>
#include <memory>
#include <string>
#include <vector>

namespace port {

// One RIFE v4 flownet (input0/input1/timestep -> out0), CPU inference through ncnn.
// Frames are the port's uint32 XBGR8888 pictures (R in the low byte); `at` is the fraction
// between them. Returns false (nothing written) when not loaded or on any failure.
class RifeInterp {
public:
    RifeInterp();
    ~RifeInterp();
    bool Init(const std::string &modelDir);
    bool Ready() const { return m_ready; }
    bool UsingVulkan() const { return m_vulkan; } // (the backend this instance actually uses)
    bool Infer(const uint32_t *in0, const uint32_t *in1, float at, int w, int h, uint32_t *out);

private:
    struct Impl;
    std::unique_ptr<Impl> m_impl;
    bool m_ready = false;
    bool m_vulkan = false;
};

// The first model directory that loads: env CPS2RECOMP_RIFE_MODEL, then <exe>/models/rife-v4.6,
// then <cwd>/models/rife-v4.6 (empty string when none is found)
std::string RifeModelDir();

} // namespace port
