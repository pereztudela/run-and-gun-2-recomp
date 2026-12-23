// SPDX-License-Identifier: GPL-3.0-only
// Copyright (C) 2026 Tommy McLeroy. Part of cps2recomp.
//
// Experimental (F8): see rife_interp.h. Compiled only with RG_RIFE (ncnn). The Warp layer is
// the bilinear sampler the RIFE models use (sample the image at x+flow, y+flow, clamped).
#include "rife_interp.h"

#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>

#include <SDL3/SDL.h>
#include <net.h> // (the installed ncnn headers live in include/ncnn: net.h, not ncnn/net.h)
#include <pipeline.h>

#include "shaders/warp.spv.h"
#include "shaders/warp_pack4.spv.h"

namespace port {
namespace {

// Bilinear warp: out(x,y) = in(x + flow_x(x,y), y + flow_y(x,y)), edges clamped (computed with
// the clamped neighbour indices, as the reference implementation does)
class WarpRg : public ncnn::Layer {
public:
    WarpRg() {
        one_blob_only = false;
        support_vulkan = true;
        pipeline_warp = 0;
        pipeline_warp_pack4 = 0;
        pipeline_warp_pack8 = 0;
    }
    int create_pipeline(const ncnn::Option &opt) override {
        if (!vkdev) {
            return 0;
        }
        const std::vector<ncnn::vk_specialization_type> specializations;
        auto make = [&](const unsigned char *spirv, size_t size) {
            ncnn::Pipeline *pipe = new ncnn::Pipeline(vkdev);
            pipe->set_optimal_local_size_xyz();
            pipe->create(reinterpret_cast<const uint32_t *>(spirv), size, specializations);
            return pipe;
        };
        pipeline_warp = make(warp_spv, sizeof(warp_spv));
        pipeline_warp_pack4 = make(warp_pack4_spv, sizeof(warp_pack4_spv));
        return 0;
    }
    int destroy_pipeline(const ncnn::Option &opt) override {
        (void)opt;
        delete pipeline_warp;
        pipeline_warp = 0;
        delete pipeline_warp_pack4;
        pipeline_warp_pack4 = 0;
        delete pipeline_warp_pack8;
        pipeline_warp_pack8 = 0;
        return 0;
    }
    int forward(const std::vector<ncnn::VkMat> &bottom_blobs, std::vector<ncnn::VkMat> &top_blobs,
                ncnn::VkCompute &cmd, const ncnn::Option &opt) const override {
        const ncnn::VkMat &image = bottom_blobs[0];
        const ncnn::VkMat &flow = bottom_blobs[1];
        ncnn::VkMat &top = top_blobs[0];
        top.create(image.w, image.h, image.c, image.elemsize, image.elempack, opt.blob_vkallocator);
        if (top.empty()) {
            return -100;
        }
        std::vector<ncnn::VkMat> bindings(3);
        bindings[0] = image;
        bindings[1] = flow;
        bindings[2] = top;
        std::vector<ncnn::vk_constant_type> constants(4);
        constants[0].i = top.w;
        constants[1].i = top.h;
        constants[2].i = top.c;
        constants[3].i = top.cstep;
        ncnn::Pipeline *pipe = image.elempack == 8 && pipeline_warp_pack8 ? pipeline_warp_pack8
                               : image.elempack >= 4 ? pipeline_warp_pack4
                                                     : pipeline_warp;
        if (!pipe) {
            return -1;
        }
        cmd.record_pipeline(pipe, bindings, constants, top);
        return 0;
    }
    int forward(const std::vector<ncnn::Mat> &bottom_blobs, std::vector<ncnn::Mat> &top_blobs,
                const ncnn::Option &opt) const override {
        const ncnn::Mat &image = bottom_blobs[0];
        const ncnn::Mat &flow = bottom_blobs[1];
        const int w = image.w, h = image.h, channels = image.c;
        ncnn::Mat &top = top_blobs[0];
        top.create(w, h, channels);
        if (top.empty()) {
            return -100;
        }
        const float *fxptr = flow.channel(0);
        const float *fyptr = flow.channel(1);
        for (int q = 0; q < channels; ++q) {
            float *outptr = top.channel(q);
            const ncnn::Mat plane = image.channel(q);
            const float *fx = fxptr, *fy = fyptr;
            for (int y = 0; y < h; ++y) {
                for (int x = 0; x < w; ++x, ++fx, ++fy, ++outptr) {
                    const float sx = x + *fx, sy = y + *fy;
                    const float x0f = std::floor(sx), y0f = std::floor(sy);
                    const int x0 = std::min(std::max(static_cast<int>(x0f), 0), w - 1);
                    const int y0 = std::min(std::max(static_cast<int>(y0f), 0), h - 1);
                    const int x1 = std::min(x0 + 1, w - 1);
                    const int y1 = std::min(y0 + 1, h - 1);
                    const float alpha = sx - x0;
                    const float beta = sy - y0;
                    const float v0 = plane.row(y0)[x0], v1 = plane.row(y0)[x1];
                    const float v2 = plane.row(y1)[x0], v3 = plane.row(y1)[x1];
                    const float topRow = v0 * (1 - alpha) + v1 * alpha;
                    const float botRow = v2 * (1 - alpha) + v3 * alpha;
                    *outptr = topRow * (1 - beta) + botRow * beta;
                }
            }
        }
        (void)opt;
        return 0;
    }

private:
    ncnn::Pipeline *pipeline_warp = nullptr;
    ncnn::Pipeline *pipeline_warp_pack4 = nullptr;
    ncnn::Pipeline *pipeline_warp_pack8 = nullptr;
};

DEFINE_LAYER_CREATOR(WarpRg)

ncnn::Mat PaddedFloat(const uint32_t *pixels, int w, int h, int wp, int hp) {
    ncnn::Mat m(wp, hp, 3);
    m.fill(0.f);
    for (int q = 0; q < 3; ++q) {
        float *dst = m.channel(q);
        const int shift = q == 0 ? 0 : (q == 1 ? 8 : 16); // (port pixels: R low byte, then G, B)
        for (int y = 0; y < h; ++y) {
            for (int x = 0; x < w; ++x) {
                dst[y * wp + x] = static_cast<float>((pixels[y * w + x] >> shift) & 0xFF) * (1.f / 255.f);
            }
        }
        (void)dst;
    }
    return m;
}

} // namespace

struct RifeInterp::Impl {
    ncnn::Net flownet;
};

RifeInterp::RifeInterp() = default;
RifeInterp::~RifeInterp() = default;

bool RifeInterp::Init(const std::string &modelDir) {
    if (modelDir.empty()) {
        return false;
    }
    m_impl = std::make_unique<Impl>();
    ncnn::Option opt;
    opt.num_threads = 4;
    // (F8 GPU: Vulkan compute when a device exists — the RX 6600 here; packing layout and
    // fp16 off for now (pack1 fp32 tensors end to end, matching the precompiled Warp SPIR-V);
    // CPS2RECOMP_RG_RIFE_CPU=1 forces the CPU backend for comparison)
    const bool forceCpu = getenv("CPS2RECOMP_RG_RIFE_CPU") != nullptr;
    const int gpuCount = forceCpu ? 0 : ncnn::get_gpu_count();
    opt.use_vulkan_compute = gpuCount > 0;
    opt.use_packing_layout = false;
    opt.use_fp16_packed = false;
    opt.use_fp16_storage = false;
    opt.use_fp16_arithmetic = false;
    if (gpuCount > 0) {
        m_impl->flownet.set_vulkan_device(ncnn::get_gpu_device(0));
    }
    fprintf(stderr, "RG_RIFE backend=%s device=%s (GPUs=%d)\n", gpuCount > 0 ? "VULKAN" : "CPU",
            gpuCount > 0 ? ncnn::get_gpu_device(0)->info.device_name() : "-", gpuCount);
    m_vulkan = gpuCount > 0;
    m_impl->flownet.opt = opt;
    m_impl->flownet.register_custom_layer("rife.Warp", WarpRg_layer_creator);
    const std::string param = modelDir + "/flownet.param";
    const std::string bin = modelDir + "/flownet.bin";
    if (m_impl->flownet.load_param(param.c_str()) != 0 || m_impl->flownet.load_model(bin.c_str()) != 0) {
        m_impl.reset();
        return false;
    }
    m_ready = true;
    return true;
}

bool RifeInterp::Infer(const uint32_t *in0, const uint32_t *in1, float at, int w, int h, uint32_t *out) {
    if (!m_ready || !in0 || !in1 || !out || w <= 0 || h <= 0) {
        return false;
    }
    if (at <= 0.f) {
        std::memcpy(out, in0, static_cast<size_t>(w) * h * sizeof(uint32_t));
        return true;
    }
    if (at >= 1.f) {
        std::memcpy(out, in1, static_cast<size_t>(w) * h * sizeof(uint32_t));
        return true;
    }
    const int wp = (w + 31) / 32 * 32;
    const int hp = (h + 31) / 32 * 32;
    ncnn::Mat timestep(wp, hp, 1);
    timestep.fill(at);
    ncnn::Extractor ex = m_impl->flownet.create_extractor();
    ex.input("in0", PaddedFloat(in0, w, h, wp, hp));
    ex.input("in1", PaddedFloat(in1, w, h, wp, hp));
    ex.input("in2", timestep);
    ncnn::Mat result;
    if (ex.extract("out0", result) != 0 || result.c < 3) {
        return false;
    }
    for (int q = 0; q < 3; ++q) {
        const float *plane = result.channel(q);
        const int shiftOut = q == 0 ? 0 : (q == 1 ? 8 : 16);
        for (int y = 0; y < h; ++y) {
            for (int x = 0; x < w; ++x) {
                const float v = plane[y * result.w + x] * 255.f + 0.5f;
                const int byte = std::min(255, std::max(0, static_cast<int>(v)));
                uint32_t &dst = out[y * w + x];
                dst = (dst & ~(0xFFu << shiftOut)) | (static_cast<uint32_t>(byte) << shiftOut);
            }
        }
    }
    for (int i = 0; i < w * h; ++i) {
        out[i] |= 0xFF000000u;
    }
    return true;
}

std::string RifeModelDir() {
    if (const char *env = getenv("CPS2RECOMP_RIFE_MODEL")) {
        return env;
    }
    auto hasModel = [](const std::string &dir) {
        FILE *f = fopen((dir + "/flownet.param").c_str(), "rb");
        if (f) {
            fclose(f);
            return true;
        }
        return false;
    };
    if (const char *base = SDL_GetBasePath()) {
        const std::string exeDir = std::string(base) + "models/rife-v4.6";
        if (hasModel(exeDir)) {
            return exeDir;
        }
    }
    if (hasModel("models/rife-v4.6")) {
        return "models/rife-v4.6";
    }
    return SDL_GetBasePath() ? std::string(SDL_GetBasePath()) + "models/rife-v4.6" : "models/rife-v4.6";
}

} // namespace port
