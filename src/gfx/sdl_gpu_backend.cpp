// SDL_GPU backend: Direct3D 12 (DXIL) on Windows, Vulkan (SPIR-V) elsewhere.
#include <SDL3/SDL_gpu.h>
#include <SDL3/SDL_hints.h>

#include <algorithm>
#include <cstddef>
#include <cstdlib>
#include <cstring>
#include <string>

#include "base/log.hpp"
#include "gfx/backend.hpp"
#include "gfx/shaders/generated/shaders_dxil.h"
#include "gfx/shaders/generated/shaders_spirv.h"

namespace mn::gfx::detail {

namespace {

u32 align_up(u32 v, u32 a) { return (v + a - 1) / a * a; }

u32 next_capacity(u32 need, u32 min_cap) {
    u32 c = min_cap;
    while (c < need) c = c > (1u << 30) ? need : c * 2;
    return c;
}

class GpuRenderer final : public Renderer {
public:
    explicit GpuRenderer(SDL_Window* w) : Renderer(w) {}
    ~GpuRenderer() override { shutdown(); }

    bool init() { return init_device(); }

    bool begin_frame() override;
    void render(const DrawList& list, Color clear) override;
    void end_frame() override;
    void set_vsync(bool on) override;
    BackendInfo info() const override { return info_; }
    bool capture_rgba(std::vector<u8>& rgba, int& width, int& height) override;
    bool reset_device() override;

protected:
    bool gpu_create_texture(Texture& t) override;
    void gpu_destroy_texture(Texture& t) override;

private:
    bool init_device();
    void destroy_device();
    void shutdown();
    bool create_pipelines(SDL_GPUTextureFormat fmt);
    void destroy_pipelines();
    SDL_GPUShader* make_shader(const unsigned char* dxil, size_t dxil_size, const unsigned char* spirv,
                               size_t spirv_size, const char* entry, SDL_GPUShaderStage stage,
                               u32 samplers, u32 uniforms);
    bool ensure_buffer(SDL_GPUBuffer*& buf, u32& cap, u32 need, SDL_GPUBufferUsageFlags usage);
    bool ensure_transfer(u32 need);
    void draw_batches(SDL_GPUCommandBuffer* cmd, SDL_GPURenderPass* pass, u32 w, u32 h);
    void note_failure(const char* what);
    void apply_present_mode();

    SDL_GPUDevice* dev_ = nullptr;
    SDL_GPUShaderFormat shader_format_ = 0;
    SDL_GPUGraphicsPipeline* quad_pipe_ = nullptr;
    SDL_GPUGraphicsPipeline* mesh_pipe_ = nullptr;
    SDL_GPUTextureFormat pipe_format_ = SDL_GPU_TEXTUREFORMAT_INVALID;
    SDL_GPUSampler* sampler_ = nullptr;
    SDL_GPUTexture* white_ = nullptr;

    SDL_GPUBuffer* inst_buf_ = nullptr;
    u32 inst_cap_ = 0;
    SDL_GPUBuffer* vert_buf_ = nullptr;
    u32 vert_cap_ = 0;
    SDL_GPUBuffer* idx_buf_ = nullptr;
    u32 idx_cap_ = 0;
    SDL_GPUTransferBuffer* xfer_ = nullptr;
    u32 xfer_cap_ = 0;

    SDL_GPUCommandBuffer* cmd_ = nullptr;
    SDL_GPUTexture* swap_ = nullptr;
    u32 frame_w_ = 0, frame_h_ = 0;
    bool white_pending_ = false;
    int swapchain_state_ = -1;  // last logged availability (-1 = not yet)

    // Last rendered frame, re-drawn off-screen by capture_rgba().
    std::vector<Batch> last_batches_;
    Color last_clear_;
    u32 last_w_ = 0, last_h_ = 0;
    bool have_last_ = false;

    SDL_GPUTexture* capture_tex_ = nullptr;
    u32 capture_w_ = 0, capture_h_ = 0;
    SDL_GPUTransferBuffer* download_ = nullptr;
    u32 download_cap_ = 0;

    bool vsync_ = true;
    bool lost_ = false;
    int failures_ = 0;
    BackendInfo info_;
};

// ---------------------------------------------------------------------------
// Device lifetime

SDL_GPUShader* GpuRenderer::make_shader(const unsigned char* dxil, size_t dxil_size,
                                        const unsigned char* spirv, size_t spirv_size,
                                        const char* entry, SDL_GPUShaderStage stage, u32 samplers,
                                        u32 uniforms) {
    SDL_GPUShaderCreateInfo ci{};
    if (shader_format_ == SDL_GPU_SHADERFORMAT_DXIL) {
        ci.code = dxil;
        ci.code_size = dxil_size;
    } else {
        ci.code = spirv;
        ci.code_size = spirv_size;
    }
    ci.entrypoint = entry;
    ci.format = shader_format_;
    ci.stage = stage;
    ci.num_samplers = samplers;
    ci.num_uniform_buffers = uniforms;
    SDL_GPUShader* s = SDL_CreateGPUShader(dev_, &ci);
    if (!s) MN_ERROR("gfx", "SDL_CreateGPUShader({}) failed: {}", entry, SDL_GetError());
    return s;
}

bool GpuRenderer::create_pipelines(SDL_GPUTextureFormat fmt) {
    destroy_pipelines();
    SDL_GPUShader* qvs = make_shader(k_quad_vs_dxil, sizeof(k_quad_vs_dxil), k_quad_vs_spirv,
                                     sizeof(k_quad_vs_spirv), "vs_quad", SDL_GPU_SHADERSTAGE_VERTEX, 0, 1);
    SDL_GPUShader* qfs = make_shader(k_quad_fs_dxil, sizeof(k_quad_fs_dxil), k_quad_fs_spirv,
                                     sizeof(k_quad_fs_spirv), "ps_quad", SDL_GPU_SHADERSTAGE_FRAGMENT, 1, 0);
    SDL_GPUShader* mvs = make_shader(k_mesh_vs_dxil, sizeof(k_mesh_vs_dxil), k_mesh_vs_spirv,
                                     sizeof(k_mesh_vs_spirv), "vs_mesh", SDL_GPU_SHADERSTAGE_VERTEX, 0, 1);
    SDL_GPUShader* mfs = make_shader(k_mesh_fs_dxil, sizeof(k_mesh_fs_dxil), k_mesh_fs_spirv,
                                     sizeof(k_mesh_fs_spirv), "ps_mesh", SDL_GPU_SHADERSTAGE_FRAGMENT, 0, 0);
    bool ok = qvs && qfs && mvs && mfs;

    SDL_GPUColorTargetDescription target{};
    target.format = fmt;
    target.blend_state.enable_blend = true;
    target.blend_state.src_color_blendfactor = SDL_GPU_BLENDFACTOR_ONE;
    target.blend_state.dst_color_blendfactor = SDL_GPU_BLENDFACTOR_ONE_MINUS_SRC_ALPHA;
    target.blend_state.color_blend_op = SDL_GPU_BLENDOP_ADD;
    target.blend_state.src_alpha_blendfactor = SDL_GPU_BLENDFACTOR_ONE;
    target.blend_state.dst_alpha_blendfactor = SDL_GPU_BLENDFACTOR_ONE_MINUS_SRC_ALPHA;
    target.blend_state.alpha_blend_op = SDL_GPU_BLENDOP_ADD;

    auto base_info = [&](SDL_GPUShader* vs, SDL_GPUShader* fs) {
        SDL_GPUGraphicsPipelineCreateInfo pi{};
        pi.vertex_shader = vs;
        pi.fragment_shader = fs;
        pi.primitive_type = SDL_GPU_PRIMITIVETYPE_TRIANGLELIST;
        pi.rasterizer_state.fill_mode = SDL_GPU_FILLMODE_FILL;
        pi.rasterizer_state.cull_mode = SDL_GPU_CULLMODE_NONE;
        pi.rasterizer_state.front_face = SDL_GPU_FRONTFACE_COUNTER_CLOCKWISE;
        pi.multisample_state.sample_count = SDL_GPU_SAMPLECOUNT_1;
        pi.target_info.color_target_descriptions = &target;
        pi.target_info.num_color_targets = 1;
        return pi;
    };

    if (ok) {
        using F = SDL_GPUVertexElementFormat;
        const SDL_GPUVertexAttribute qa[] = {
            {0, 0, SDL_GPU_VERTEXELEMENTFORMAT_FLOAT4, u32(offsetof(QuadInstance, rect))},
            {1, 0, SDL_GPU_VERTEXELEMENTFORMAT_FLOAT4, u32(offsetof(QuadInstance, radii))},
            {2, 0, SDL_GPU_VERTEXELEMENTFORMAT_FLOAT4, u32(offsetof(QuadInstance, geom))},
            {3, 0, SDL_GPU_VERTEXELEMENTFORMAT_UBYTE4_NORM, u32(offsetof(QuadInstance, colors))},
            {4, 0, SDL_GPU_VERTEXELEMENTFORMAT_UBYTE4_NORM, u32(offsetof(QuadInstance, colors) + 4)},
            {5, 0, SDL_GPU_VERTEXELEMENTFORMAT_UBYTE4_NORM, u32(offsetof(QuadInstance, colors) + 8)},
            {6, 0, SDL_GPU_VERTEXELEMENTFORMAT_UBYTE4_NORM, u32(offsetof(QuadInstance, colors) + 12)},
            {7, 0, SDL_GPU_VERTEXELEMENTFORMAT_UBYTE4_NORM, u32(offsetof(QuadInstance, stops))},
            {8, 0, SDL_GPU_VERTEXELEMENTFORMAT_UBYTE4_NORM, u32(offsetof(QuadInstance, border_color))},
            {9, 0, SDL_GPU_VERTEXELEMENTFORMAT_FLOAT2, u32(offsetof(QuadInstance, param))},
            {10, 0, SDL_GPU_VERTEXELEMENTFORMAT_USHORT4, u32(offsetof(QuadInstance, clip))},
            {11, 0, F(SDL_GPU_VERTEXELEMENTFORMAT_UINT), u32(offsetof(QuadInstance, flags))},
        };
        SDL_GPUVertexBufferDescription qb{0, sizeof(QuadInstance), SDL_GPU_VERTEXINPUTRATE_INSTANCE, 0};
        SDL_GPUGraphicsPipelineCreateInfo pi = base_info(qvs, qfs);
        pi.vertex_input_state.vertex_buffer_descriptions = &qb;
        pi.vertex_input_state.num_vertex_buffers = 1;
        pi.vertex_input_state.vertex_attributes = qa;
        pi.vertex_input_state.num_vertex_attributes = u32(std::size(qa));
        quad_pipe_ = SDL_CreateGPUGraphicsPipeline(dev_, &pi);

        const SDL_GPUVertexAttribute ma[] = {
            {0, 0, SDL_GPU_VERTEXELEMENTFORMAT_FLOAT2, u32(offsetof(MeshVertex, pos))},
            {1, 0, SDL_GPU_VERTEXELEMENTFORMAT_FLOAT4, u32(offsetof(MeshVertex, edge))},
            {2, 0, SDL_GPU_VERTEXELEMENTFORMAT_FLOAT4, u32(offsetof(MeshVertex, geom))},
            {3, 0, SDL_GPU_VERTEXELEMENTFORMAT_UBYTE4_NORM, u32(offsetof(MeshVertex, colors))},
            {4, 0, SDL_GPU_VERTEXELEMENTFORMAT_UBYTE4_NORM, u32(offsetof(MeshVertex, colors) + 4)},
            {5, 0, SDL_GPU_VERTEXELEMENTFORMAT_UBYTE4_NORM, u32(offsetof(MeshVertex, colors) + 8)},
            {6, 0, SDL_GPU_VERTEXELEMENTFORMAT_UBYTE4_NORM, u32(offsetof(MeshVertex, colors) + 12)},
            {7, 0, SDL_GPU_VERTEXELEMENTFORMAT_UBYTE4_NORM, u32(offsetof(MeshVertex, stops))},
            {8, 0, SDL_GPU_VERTEXELEMENTFORMAT_USHORT4, u32(offsetof(MeshVertex, clip))},
            {9, 0, SDL_GPU_VERTEXELEMENTFORMAT_FLOAT, u32(offsetof(MeshVertex, clip_radius))},
            {10, 0, SDL_GPU_VERTEXELEMENTFORMAT_UINT, u32(offsetof(MeshVertex, flags))},
        };
        SDL_GPUVertexBufferDescription mb{0, sizeof(MeshVertex), SDL_GPU_VERTEXINPUTRATE_VERTEX, 0};
        SDL_GPUGraphicsPipelineCreateInfo pm = base_info(mvs, mfs);
        pm.vertex_input_state.vertex_buffer_descriptions = &mb;
        pm.vertex_input_state.num_vertex_buffers = 1;
        pm.vertex_input_state.vertex_attributes = ma;
        pm.vertex_input_state.num_vertex_attributes = u32(std::size(ma));
        mesh_pipe_ = SDL_CreateGPUGraphicsPipeline(dev_, &pm);
        if (!quad_pipe_ || !mesh_pipe_) {
            MN_ERROR("gfx", "SDL_CreateGPUGraphicsPipeline failed: {}", SDL_GetError());
            ok = false;
        }
    }
    for (SDL_GPUShader* s : {qvs, qfs, mvs, mfs})
        if (s) SDL_ReleaseGPUShader(dev_, s);
    if (!ok) {
        destroy_pipelines();
        return false;
    }
    pipe_format_ = fmt;
    return true;
}

void GpuRenderer::destroy_pipelines() {
    if (quad_pipe_) SDL_ReleaseGPUGraphicsPipeline(dev_, quad_pipe_);
    if (mesh_pipe_) SDL_ReleaseGPUGraphicsPipeline(dev_, mesh_pipe_);
    quad_pipe_ = mesh_pipe_ = nullptr;
    pipe_format_ = SDL_GPU_TEXTUREFORMAT_INVALID;
}

bool GpuRenderer::init_device() {
    const SDL_GPUShaderFormat formats = SDL_GPU_SHADERFORMAT_DXIL | SDL_GPU_SHADERFORMAT_SPIRV;
    const char* dbg = std::getenv("MONSOON_GPU_DEBUG");
    const bool debug = dbg && dbg[0] == '1';
    dev_ = SDL_CreateGPUDevice(formats, debug, nullptr);
    if (!dev_) {
        MN_WARN("gfx", "SDL_CreateGPUDevice failed: {}", SDL_GetError());
        return false;
    }
    const SDL_GPUShaderFormat have = SDL_GetGPUShaderFormats(dev_);
    shader_format_ = (have & SDL_GPU_SHADERFORMAT_DXIL) ? SDL_GPU_SHADERFORMAT_DXIL : SDL_GPU_SHADERFORMAT_SPIRV;
    if (!(have & shader_format_)) {
        MN_WARN("gfx", "GPU device accepts neither DXIL nor SPIR-V");
        destroy_device();
        return false;
    }
    if (!SDL_ClaimWindowForGPUDevice(dev_, window_)) {
        MN_WARN("gfx", "SDL_ClaimWindowForGPUDevice failed: {}", SDL_GetError());
        destroy_device();
        return false;
    }
    apply_present_mode();

    std::string driver = SDL_GetGPUDeviceDriver(dev_) ? SDL_GetGPUDeviceDriver(dev_) : "";
    info_.backend = Backend::sdl_gpu;
    info_.api = driver == "direct3d12" ? "Direct3D 12" : driver == "vulkan" ? "Vulkan" : driver;
    SDL_PropertiesID props = SDL_GetGPUDeviceProperties(dev_);
    const char* name = props ? SDL_GetStringProperty(props, SDL_PROP_GPU_DEVICE_NAME_STRING, nullptr) : nullptr;
    const char* ver = props ? SDL_GetStringProperty(props, SDL_PROP_GPU_DEVICE_DRIVER_INFO_STRING, nullptr) : nullptr;
    if (!ver && props) ver = SDL_GetStringProperty(props, SDL_PROP_GPU_DEVICE_DRIVER_VERSION_STRING, nullptr);
    info_.device = name ? name : "unknown GPU";
    info_.driver = ver ? ver : "";

    if (!create_pipelines(SDL_GetGPUSwapchainTextureFormat(dev_, window_))) {
        destroy_device();
        return false;
    }

    SDL_GPUSamplerCreateInfo si{};
    si.min_filter = SDL_GPU_FILTER_LINEAR;
    si.mag_filter = SDL_GPU_FILTER_LINEAR;
    si.mipmap_mode = SDL_GPU_SAMPLERMIPMAPMODE_NEAREST;
    si.address_mode_u = SDL_GPU_SAMPLERADDRESSMODE_CLAMP_TO_EDGE;
    si.address_mode_v = SDL_GPU_SAMPLERADDRESSMODE_CLAMP_TO_EDGE;
    si.address_mode_w = SDL_GPU_SAMPLERADDRESSMODE_CLAMP_TO_EDGE;
    sampler_ = SDL_CreateGPUSampler(dev_, &si);

    SDL_GPUTextureCreateInfo ti{};
    ti.type = SDL_GPU_TEXTURETYPE_2D;
    ti.format = SDL_GPU_TEXTUREFORMAT_R8G8B8A8_UNORM;
    ti.usage = SDL_GPU_TEXTUREUSAGE_SAMPLER;
    ti.width = 1;
    ti.height = 1;
    ti.layer_count_or_depth = 1;
    ti.num_levels = 1;
    white_ = SDL_CreateGPUTexture(dev_, &ti);
    white_pending_ = true;
    if (!sampler_ || !white_) {
        MN_ERROR("gfx", "SDL_GPU resource creation failed: {}", SDL_GetError());
        destroy_device();
        return false;
    }

    // (Re)create every live texture; their CPU copies upload with the next frame.
    bool tex_ok = true;
    for_each_texture([&](Texture& t) {
        t.gpu = nullptr;
        if (!gpu_create_texture(t)) tex_ok = false;
        t.dirty = {0, 0, t.w, t.h};
        t.has_dirty = true;
    });
    if (!tex_ok) {
        destroy_device();
        return false;
    }
    MN_INFO("gfx", "renderer: SDL_GPU {} on {}", info_.api, info_.device);
    lost_ = false;
    failures_ = 0;
    return true;
}

void GpuRenderer::destroy_device() {
    if (!dev_) return;
    if (cmd_) {
        SDL_SubmitGPUCommandBuffer(cmd_);
        cmd_ = nullptr;
        swap_ = nullptr;
    }
    SDL_WaitForGPUIdle(dev_);
    for_each_texture([&](Texture& t) {
        if (t.gpu) SDL_ReleaseGPUTexture(dev_, static_cast<SDL_GPUTexture*>(t.gpu));
        t.gpu = nullptr;
    });
    destroy_pipelines();
    if (sampler_) SDL_ReleaseGPUSampler(dev_, sampler_);
    if (white_) SDL_ReleaseGPUTexture(dev_, white_);
    if (inst_buf_) SDL_ReleaseGPUBuffer(dev_, inst_buf_);
    if (vert_buf_) SDL_ReleaseGPUBuffer(dev_, vert_buf_);
    if (idx_buf_) SDL_ReleaseGPUBuffer(dev_, idx_buf_);
    if (xfer_) SDL_ReleaseGPUTransferBuffer(dev_, xfer_);
    if (capture_tex_) SDL_ReleaseGPUTexture(dev_, capture_tex_);
    if (download_) SDL_ReleaseGPUTransferBuffer(dev_, download_);
    sampler_ = nullptr;
    white_ = nullptr;
    inst_buf_ = vert_buf_ = idx_buf_ = nullptr;
    inst_cap_ = vert_cap_ = idx_cap_ = 0;
    xfer_ = nullptr;
    xfer_cap_ = 0;
    capture_tex_ = nullptr;
    capture_w_ = capture_h_ = 0;
    download_ = nullptr;
    download_cap_ = 0;
    have_last_ = false;
    SDL_ReleaseWindowFromGPUDevice(dev_, window_);
    SDL_DestroyGPUDevice(dev_);
    dev_ = nullptr;
}

void GpuRenderer::shutdown() { destroy_device(); }

bool GpuRenderer::reset_device() {
    MN_WARN("gfx", "recreating SDL_GPU device");
    destroy_device();
    if (!init_device()) {
        lost_ = true;
        return false;
    }
    return true;
}

void GpuRenderer::note_failure(const char* what) {
    MN_ERROR("gfx", "{} failed: {}", what, SDL_GetError());
    if (++failures_ >= 3) lost_ = true;  // assume device loss; recreate next frame
}

void GpuRenderer::apply_present_mode() {
    SDL_GPUPresentMode mode = SDL_GPU_PRESENTMODE_VSYNC;
    if (!vsync_) {
        if (SDL_WindowSupportsGPUPresentMode(dev_, window_, SDL_GPU_PRESENTMODE_IMMEDIATE))
            mode = SDL_GPU_PRESENTMODE_IMMEDIATE;
        else if (SDL_WindowSupportsGPUPresentMode(dev_, window_, SDL_GPU_PRESENTMODE_MAILBOX))
            mode = SDL_GPU_PRESENTMODE_MAILBOX;
    }
    if (!SDL_SetGPUSwapchainParameters(dev_, window_, SDL_GPU_SWAPCHAINCOMPOSITION_SDR, mode))
        MN_WARN("gfx", "SDL_SetGPUSwapchainParameters failed: {}", SDL_GetError());
}

void GpuRenderer::set_vsync(bool on) {
    vsync_ = on;
    if (dev_) apply_present_mode();
}

// ---------------------------------------------------------------------------
// Textures

bool GpuRenderer::gpu_create_texture(Texture& t) {
    if (!dev_) return true;  // created when the device comes back
    SDL_GPUTextureCreateInfo ti{};
    ti.type = SDL_GPU_TEXTURETYPE_2D;
    ti.format = t.format == TextureFormat::r8 ? SDL_GPU_TEXTUREFORMAT_R8_UNORM : SDL_GPU_TEXTUREFORMAT_R8G8B8A8_UNORM;
    ti.usage = SDL_GPU_TEXTUREUSAGE_SAMPLER;
    ti.width = u32(t.w);
    ti.height = u32(t.h);
    ti.layer_count_or_depth = 1;
    ti.num_levels = 1;
    t.gpu = SDL_CreateGPUTexture(dev_, &ti);
    if (!t.gpu) {
        MN_ERROR("gfx", "SDL_CreateGPUTexture {}x{} failed: {}", t.w, t.h, SDL_GetError());
        return false;
    }
    return true;
}

void GpuRenderer::gpu_destroy_texture(Texture& t) {
    if (dev_ && t.gpu) SDL_ReleaseGPUTexture(dev_, static_cast<SDL_GPUTexture*>(t.gpu));
    t.gpu = nullptr;
}

// ---------------------------------------------------------------------------
// Frames

bool GpuRenderer::ensure_buffer(SDL_GPUBuffer*& buf, u32& cap, u32 need, SDL_GPUBufferUsageFlags usage) {
    if (need <= cap && buf) return true;
    if (buf) SDL_ReleaseGPUBuffer(dev_, buf);
    cap = next_capacity(need, 64 * 1024);
    SDL_GPUBufferCreateInfo bi{};
    bi.usage = usage;
    bi.size = cap;
    buf = SDL_CreateGPUBuffer(dev_, &bi);
    if (!buf) {
        cap = 0;
        MN_ERROR("gfx", "SDL_CreateGPUBuffer({} bytes) failed: {}", need, SDL_GetError());
        return false;
    }
    return true;
}

bool GpuRenderer::ensure_transfer(u32 need) {
    if (need <= xfer_cap_ && xfer_) return true;
    if (xfer_) SDL_ReleaseGPUTransferBuffer(dev_, xfer_);
    xfer_cap_ = next_capacity(need, 256 * 1024);
    SDL_GPUTransferBufferCreateInfo ti{};
    ti.usage = SDL_GPU_TRANSFERBUFFERUSAGE_UPLOAD;
    ti.size = xfer_cap_;
    xfer_ = SDL_CreateGPUTransferBuffer(dev_, &ti);
    if (!xfer_) {
        xfer_cap_ = 0;
        MN_ERROR("gfx", "SDL_CreateGPUTransferBuffer failed: {}", SDL_GetError());
        return false;
    }
    return true;
}

bool GpuRenderer::begin_frame() {
    if (cmd_) return true;
    if (lost_ || !dev_) {
        if (!reset_device()) return false;
    }
    if (SDL_GetWindowFlags(window_) & SDL_WINDOW_MINIMIZED) return false;
    int pw = 0, ph = 0;
    SDL_GetWindowSizeInPixels(window_, &pw, &ph);
    if (pw <= 0 || ph <= 0) return false;

    SDL_GPUTextureFormat fmt = SDL_GetGPUSwapchainTextureFormat(dev_, window_);
    if (fmt != pipe_format_ && fmt != SDL_GPU_TEXTUREFORMAT_INVALID && !create_pipelines(fmt)) {
        lost_ = true;
        return false;
    }
    cmd_ = SDL_AcquireGPUCommandBuffer(dev_);
    if (!cmd_) {
        note_failure("SDL_AcquireGPUCommandBuffer");
        return false;
    }
    u32 sw = 0, sh = 0;
    swap_ = nullptr;
    if (!SDL_WaitAndAcquireGPUSwapchainTexture(cmd_, window_, &swap_, &sw, &sh)) {
        note_failure("SDL_WaitAndAcquireGPUSwapchainTexture");
        SDL_CancelGPUCommandBuffer(cmd_);
        cmd_ = nullptr;
        swap_ = nullptr;
        return false;
    }
    if (int(swap_ != nullptr) != swapchain_state_) {
        swapchain_state_ = int(swap_ != nullptr);
        MN_INFO("gfx", "swapchain {}", swap_ ? "available" : "unavailable (window hidden or occluded)");
    }
    if (swap_) {
        frame_w_ = sw;
        frame_h_ = sh;
    } else {
        // Occluded or hidden: still record (for capture), present nothing.
        frame_w_ = u32(pw);
        frame_h_ = u32(ph);
    }
    return true;
}

void GpuRenderer::render(const DrawList& list, Color clear) {
    if (!cmd_) return;
    const auto quads = list.quads();
    const auto verts = list.mesh_vertices();
    const auto idx = list.mesh_indices();
    const u32 qbytes = u32(quads.size_bytes());
    const u32 vbytes = u32(verts.size_bytes());
    const u32 ibytes = u32(idx.size_bytes());

    // Layout of the upload buffer: instances | vertices | indices | textures.
    // Texture rows are pitched to 256 bytes and blocks aligned to 512 bytes so
    // Direct3D 12 can copy without an intermediate buffer.
    const u32 voff = align_up(qbytes, 16);
    const u32 ioff = align_up(voff + vbytes, 16);
    u32 total = align_up(ioff + ibytes, 512);
    if (white_pending_) total += 512;
    for_each_texture([&](Texture& t) {
        if (!t.has_dirty) return;
        const u32 bpp = u32(bytes_per_pixel(t.format));
        total += align_up(align_up(u32(t.dirty.w) * bpp, 256) * u32(t.dirty.h), 512);
    });

    if (total > 0) {
        if (!ensure_transfer(total) ||
            (qbytes && !ensure_buffer(inst_buf_, inst_cap_, qbytes, SDL_GPU_BUFFERUSAGE_VERTEX)) ||
            (vbytes && !ensure_buffer(vert_buf_, vert_cap_, vbytes, SDL_GPU_BUFFERUSAGE_VERTEX)) ||
            (ibytes && !ensure_buffer(idx_buf_, idx_cap_, ibytes, SDL_GPU_BUFFERUSAGE_INDEX))) {
            lost_ = true;
            return;
        }
        u8* map = static_cast<u8*>(SDL_MapGPUTransferBuffer(dev_, xfer_, true));
        if (!map) {
            note_failure("SDL_MapGPUTransferBuffer");
            return;
        }
        if (qbytes) std::memcpy(map, quads.data(), qbytes);
        if (vbytes) std::memcpy(map + voff, verts.data(), vbytes);
        if (ibytes) std::memcpy(map + ioff, idx.data(), ibytes);

        SDL_GPUCopyPass* copy = SDL_BeginGPUCopyPass(cmd_);
        u32 toff = align_up(ioff + ibytes, 512);
        if (white_pending_) {
            const u8 white[4] = {255, 255, 255, 255};
            std::memcpy(map + toff, white, 4);
            SDL_GPUTextureTransferInfo src{xfer_, toff, 64, 1};
            SDL_GPUTextureRegion dst{};
            dst.texture = white_;
            dst.w = dst.h = dst.d = 1;
            SDL_UploadToGPUTexture(copy, &src, &dst, false);
            toff += 512;
            white_pending_ = false;
        }
        for_each_dirty([&](Texture& t) {
            if (!t.gpu) return;
            const u32 bpp = u32(bytes_per_pixel(t.format));
            const u32 pitch = align_up(u32(t.dirty.w) * bpp, 256);
            for (int y = 0; y < t.dirty.h; ++y) {
                const u8* srow = t.shadow.data() +
                                 (size_t(t.dirty.y + y) * size_t(t.w) + size_t(t.dirty.x)) * bpp;
                std::memcpy(map + toff + u32(y) * pitch, srow, size_t(t.dirty.w) * bpp);
            }
            SDL_GPUTextureTransferInfo src{xfer_, toff, pitch / bpp, u32(t.dirty.h)};
            SDL_GPUTextureRegion dst{};
            dst.texture = static_cast<SDL_GPUTexture*>(t.gpu);
            dst.x = u32(t.dirty.x);
            dst.y = u32(t.dirty.y);
            dst.w = u32(t.dirty.w);
            dst.h = u32(t.dirty.h);
            dst.d = 1;
            SDL_UploadToGPUTexture(copy, &src, &dst, false);
            toff += align_up(pitch * u32(t.dirty.h), 512);
        });
        SDL_UnmapGPUTransferBuffer(dev_, xfer_);
        if (qbytes) {
            SDL_GPUTransferBufferLocation s{xfer_, 0};
            SDL_GPUBufferRegion d{inst_buf_, 0, qbytes};
            SDL_UploadToGPUBuffer(copy, &s, &d, true);
        }
        if (vbytes) {
            SDL_GPUTransferBufferLocation s{xfer_, voff};
            SDL_GPUBufferRegion d{vert_buf_, 0, vbytes};
            SDL_UploadToGPUBuffer(copy, &s, &d, true);
        }
        if (ibytes) {
            SDL_GPUTransferBufferLocation s{xfer_, ioff};
            SDL_GPUBufferRegion d{idx_buf_, 0, ibytes};
            SDL_UploadToGPUBuffer(copy, &s, &d, true);
        }
        SDL_EndGPUCopyPass(copy);
    }

    const auto batches = list.batches();
    last_batches_.assign(batches.begin(), batches.end());
    last_clear_ = clear;
    last_w_ = frame_w_;
    last_h_ = frame_h_;
    have_last_ = true;

    if (!swap_) return;
    SDL_GPUColorTargetInfo ct{};
    ct.texture = swap_;
    ct.clear_color = {clear.r / 255.0f, clear.g / 255.0f, clear.b / 255.0f, clear.a / 255.0f};
    ct.load_op = SDL_GPU_LOADOP_CLEAR;
    ct.store_op = SDL_GPU_STOREOP_STORE;
    SDL_GPURenderPass* pass = SDL_BeginGPURenderPass(cmd_, &ct, 1, nullptr);
    if (!pass) {
        note_failure("SDL_BeginGPURenderPass");
        return;
    }
    draw_batches(cmd_, pass, frame_w_, frame_h_);
    SDL_EndGPURenderPass(pass);
}

void GpuRenderer::draw_batches(SDL_GPUCommandBuffer* cmd, SDL_GPURenderPass* pass, u32 w, u32 h) {
    const float viewport[4] = {float(w), float(h), 0, 0};
    SDL_PushGPUVertexUniformData(cmd, 0, viewport, sizeof(viewport));
    SDL_GPUGraphicsPipeline* bound = nullptr;
    for (const Batch& b : last_batches_) {
        if (b.count == 0) continue;
        if (b.kind == Batch::Kind::quads) {
            if (!inst_buf_) continue;
            if (bound != quad_pipe_) {
                SDL_BindGPUGraphicsPipeline(pass, quad_pipe_);
                bound = quad_pipe_;
            }
            SDL_GPUBufferBinding vb{inst_buf_, b.first * u32(sizeof(QuadInstance))};
            SDL_BindGPUVertexBuffers(pass, 0, &vb, 1);
            Texture* t = texture_for_batch(b.texture);
            SDL_GPUTexture* tex = (t && t->gpu) ? static_cast<SDL_GPUTexture*>(t->gpu) : white_;
            SDL_GPUTextureSamplerBinding sb{tex, sampler_};
            SDL_BindGPUFragmentSamplers(pass, 0, &sb, 1);
            SDL_DrawGPUPrimitives(pass, 6, b.count, 0, 0);
        } else {
            if (!vert_buf_ || !idx_buf_) continue;
            if (bound != mesh_pipe_) {
                SDL_BindGPUGraphicsPipeline(pass, mesh_pipe_);
                bound = mesh_pipe_;
                SDL_GPUBufferBinding vb{vert_buf_, 0};
                SDL_BindGPUVertexBuffers(pass, 0, &vb, 1);
                SDL_GPUBufferBinding ib{idx_buf_, 0};
                SDL_BindGPUIndexBuffer(pass, &ib, SDL_GPU_INDEXELEMENTSIZE_32BIT);
            }
            SDL_DrawGPUIndexedPrimitives(pass, b.count, 1, b.first, 0, 0);
        }
    }
}

void GpuRenderer::end_frame() {
    if (!cmd_) return;
    if (!SDL_SubmitGPUCommandBuffer(cmd_)) note_failure("SDL_SubmitGPUCommandBuffer");
    else failures_ = 0;
    cmd_ = nullptr;
    swap_ = nullptr;
}

// ---------------------------------------------------------------------------
// Capture

bool GpuRenderer::capture_rgba(std::vector<u8>& rgba, int& width, int& height) {
    if (!dev_ || cmd_ || !have_last_ || last_w_ == 0 || last_h_ == 0) return false;
    const u32 w = last_w_, h = last_h_;
    if (!capture_tex_ || capture_w_ != w || capture_h_ != h) {
        if (capture_tex_) SDL_ReleaseGPUTexture(dev_, capture_tex_);
        SDL_GPUTextureCreateInfo ti{};
        ti.type = SDL_GPU_TEXTURETYPE_2D;
        ti.format = pipe_format_;
        ti.usage = SDL_GPU_TEXTUREUSAGE_COLOR_TARGET;
        ti.width = w;
        ti.height = h;
        ti.layer_count_or_depth = 1;
        ti.num_levels = 1;
        capture_tex_ = SDL_CreateGPUTexture(dev_, &ti);
        if (!capture_tex_) {
            MN_ERROR("gfx", "capture texture: {}", SDL_GetError());
            return false;
        }
        capture_w_ = w;
        capture_h_ = h;
    }
    const u32 bytes = w * h * 4;
    if (!download_ || download_cap_ < bytes) {
        if (download_) SDL_ReleaseGPUTransferBuffer(dev_, download_);
        SDL_GPUTransferBufferCreateInfo ti{};
        ti.usage = SDL_GPU_TRANSFERBUFFERUSAGE_DOWNLOAD;
        ti.size = bytes;
        download_ = SDL_CreateGPUTransferBuffer(dev_, &ti);
        download_cap_ = download_ ? bytes : 0;
        if (!download_) return false;
    }
    SDL_GPUCommandBuffer* cmd = SDL_AcquireGPUCommandBuffer(dev_);
    if (!cmd) return false;
    SDL_GPUColorTargetInfo ct{};
    ct.texture = capture_tex_;
    ct.clear_color = {last_clear_.r / 255.0f, last_clear_.g / 255.0f, last_clear_.b / 255.0f,
                      last_clear_.a / 255.0f};
    ct.load_op = SDL_GPU_LOADOP_CLEAR;
    ct.store_op = SDL_GPU_STOREOP_STORE;
    SDL_GPURenderPass* pass = SDL_BeginGPURenderPass(cmd, &ct, 1, nullptr);
    if (pass) {
        draw_batches(cmd, pass, w, h);
        SDL_EndGPURenderPass(pass);
    }
    SDL_GPUCopyPass* copy = SDL_BeginGPUCopyPass(cmd);
    SDL_GPUTextureRegion src{};
    src.texture = capture_tex_;
    src.w = w;
    src.h = h;
    src.d = 1;
    SDL_GPUTextureTransferInfo dst{download_, 0, w, h};
    SDL_DownloadFromGPUTexture(copy, &src, &dst);
    SDL_EndGPUCopyPass(copy);
    SDL_GPUFence* fence = SDL_SubmitGPUCommandBufferAndAcquireFence(cmd);
    if (!fence) return false;
    SDL_WaitForGPUFences(dev_, true, &fence, 1);
    SDL_ReleaseGPUFence(dev_, fence);
    const u8* p = static_cast<const u8*>(SDL_MapGPUTransferBuffer(dev_, download_, false));
    if (!p) return false;
    rgba.resize(bytes);
    const bool bgra = pipe_format_ == SDL_GPU_TEXTUREFORMAT_B8G8R8A8_UNORM ||
                      pipe_format_ == SDL_GPU_TEXTUREFORMAT_B8G8R8A8_UNORM_SRGB;
    for (u32 i = 0; i < w * h; ++i) {
        const u8* s = p + i * 4;
        u8* d = rgba.data() + i * 4;
        d[0] = bgra ? s[2] : s[0];
        d[1] = s[1];
        d[2] = bgra ? s[0] : s[2];
        d[3] = s[3];
    }
    SDL_UnmapGPUTransferBuffer(dev_, download_);
    width = int(w);
    height = int(h);
    return true;
}

}  // namespace

std::unique_ptr<Renderer> create_sdl_gpu_renderer(SDL_Window* window) {
    auto r = std::make_unique<GpuRenderer>(window);
    if (!r->init()) return nullptr;
    return r;
}

}  // namespace mn::gfx::detail
