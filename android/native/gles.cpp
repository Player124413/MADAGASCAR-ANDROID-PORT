// The title's Direct3D 8 calls drawn with OpenGL ES 3.2, for Android phones whose Vulkan driver breaks.
//
// It follows vulkan.cpp draw for draw: the same state translation (host_common.cpp), the same HLSL (shaders.cpp) taken
// through SPIR-V to GLSL ES (gles_shader.cpp). The conventions that differ from Vulkan:
//   - every shader flips clip y, so a render target holds its rows top first like the console's and Vulkan's: viewport,
//     scissor and copy rectangles are the console's rows as they are, texture coordinates need nothing, and only Present
//     flips (the window's rows start at the bottom). Triangle winding is seen mirrored, so the front face is swapped.
//   - depth uses the console's conventional 0..1 ordering. Shaders always map it to GLES's core -1..1 clip range
//     before rasterization; this avoids making image correctness depend on an optional driver extension.
//   - guest textures in BGRA are uploaded as RGBA with the red and blue channels swizzled back when sampled.
#if defined(__ANDROID__)

#include <EGL/egl.h>
#include <EGL/eglext.h>
#include <GLES3/gl32.h>
#include <GLES2/gl2ext.h>
#include <android/native_window.h>

#include <imgui.h>
#include <backends/imgui_impl_opengl3.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstring>
#include <mutex>
#include <string>
#include <thread>
#include <unordered_map>
#include <vector>

#include "app/app.h"
#include "core/log.h"
#include "host.h"
#include "dxgiformat.h"
#include "gpu/android_platform.h"
#include "gpu/backend.h"
#include "gpu/gles_shader.h"
#include "gpu/host_common.h"
#include "gpu/shaders.h"
#include "gpu/spirv.h"
#include "gpu/texture.h"
#include "gpu/vertex.h"
#include "kernel/kernel.h"
#include "kernel/memory.h"

namespace gpu {

namespace {

using namespace host;

constexpr int kFrames = 3;                       // frames the CPU may write ahead of the GPU
constexpr size_t kVertexRegion = 24u << 20;      // per frame: vertices
constexpr size_t kIndexRegion = 4u << 20;        // per frame: indices
constexpr size_t kUniformRegion = 16u << 20;     // per frame: constants
constexpr float kDepthFar = 1;                   // conventional GLES depth
constexpr GLenum kDepthFormat = GL_DEPTH32F_STENCIL8;

// GL_EXT_buffer_storage and GL_EXT_texture_norm16 by value: not every NDK header names them.
constexpr GLbitfield kMapPersistent = 0x0040, kMapCoherent = 0x0080;
constexpr GLenum kR16 = 0x822A;
constexpr GLenum kMaxAnisotropy = 0x84FE, kMaxAnisotropyLimit = 0x84FF;
using BufferStorageFn = void(GL_APIENTRYP)(GLenum target, GLsizeiptr size, const void* data, GLbitfield flags);

// ---------------------------------------------------------------------------------------------------------------------
// state translation: the console's values are mostly OpenGL's own (the NV2A takes them as they are), checked here

// GLES applies separate colour and alpha factors just like D3D/Vulkan. In particular, colour factors such as
// SRC_COLOR become SRC_ALPHA for alpha blending; using glBlendFunc() made title fades and masked sprites corrupt alpha.
GLenum Blend(uint32_t v, bool alpha) {
    switch (v) {
        case 0: return GL_ZERO;
        case 1: return GL_ONE;
        case 0x300: return alpha ? GL_SRC_ALPHA : GL_SRC_COLOR;
        case 0x301: return alpha ? GL_ONE_MINUS_SRC_ALPHA : GL_ONE_MINUS_SRC_COLOR;
        case 0x302: return GL_SRC_ALPHA;
        case 0x303: return GL_ONE_MINUS_SRC_ALPHA;
        case 0x304: return GL_DST_ALPHA;
        case 0x305: return GL_ONE_MINUS_DST_ALPHA;
        case kBlendDestColor: return alpha ? GL_DST_ALPHA : GL_DST_COLOR;
        case 0x307: return alpha ? GL_ONE_MINUS_DST_ALPHA : GL_ONE_MINUS_DST_COLOR;
        case 0x308: return alpha ? GL_ONE : GL_SRC_ALPHA_SATURATE;
        case 0x8001: return GL_CONSTANT_COLOR;
        case 0x8002: return GL_ONE_MINUS_CONSTANT_COLOR;
        case 0x8003: return GL_CONSTANT_ALPHA;
        case 0x8004: return GL_ONE_MINUS_CONSTANT_ALPHA;
        default: return GL_ONE;
    }
}

GLenum BlendOp(uint32_t v) {
    switch (v) {
        case 0x800A: return GL_FUNC_SUBTRACT;
        case 0x800B: return GL_FUNC_REVERSE_SUBTRACT;
        case 0x8007: return GL_MIN;
        case 0x8008: return GL_MAX;
        default: return GL_FUNC_ADD;
    }
}

// D3DCMP_NEVER 0x200 to D3DCMP_ALWAYS 0x207 are GL_NEVER to GL_ALWAYS
GLenum Cmp(uint32_t v) { return GL_NEVER + CmpIndexU(v); }
GLenum ReversedCmp(uint32_t v) { return Cmp(ReversedCmpValue(v)); }

GLenum StencilOp(uint32_t v) {
    switch (v) {
        case 0: return GL_ZERO;
        case 0x1E01: return GL_REPLACE;
        case 0x1E02: return GL_INCR;
        case 0x1E03: return GL_DECR;
        case 0x150A: return GL_INVERT;
        case 0x8507: return GL_INCR_WRAP;
        case 0x8508: return GL_DECR_WRAP;
        default: return GL_KEEP;
    }
}

GLenum Address(uint32_t v) {
    switch (v) {
        case 2: return GL_MIRRORED_REPEAT;
        case 3: case 5: return GL_CLAMP_TO_EDGE;
        case 4: return GL_CLAMP_TO_BORDER;
        default: return GL_REPEAT;
    }
}

// a vertex element as glVertexAttrib(I)Pointer takes it
struct AttribFormat {
    GLint size;
    GLenum type;
    bool normalized, integer, bgra;
};

AttribFormat VertexFormat(uint8_t dxgi) {
    switch (dxgi) {
        case DXGI_FORMAT_R32_FLOAT: return {1, GL_FLOAT, false, false, false};
        case DXGI_FORMAT_R32G32_FLOAT: return {2, GL_FLOAT, false, false, false};
        case DXGI_FORMAT_R32G32B32_FLOAT: return {3, GL_FLOAT, false, false, false};
        case DXGI_FORMAT_R32G32B32A32_FLOAT: return {4, GL_FLOAT, false, false, false};
        case DXGI_FORMAT_B8G8R8A8_UNORM: return {4, GL_UNSIGNED_BYTE, true, false, true};  // bytes swapped on upload
        case DXGI_FORMAT_R16_SNORM: return {1, GL_SHORT, true, false, false};
        case DXGI_FORMAT_R16G16_SNORM: return {2, GL_SHORT, true, false, false};
        case DXGI_FORMAT_R16G16B16A16_SNORM: return {4, GL_SHORT, true, false, false};
        case DXGI_FORMAT_R8_UNORM: return {1, GL_UNSIGNED_BYTE, true, false, false};
        case DXGI_FORMAT_R8G8_UNORM: return {2, GL_UNSIGNED_BYTE, true, false, false};
        case DXGI_FORMAT_R8G8B8A8_UNORM: return {4, GL_UNSIGNED_BYTE, true, false, false};
        case DXGI_FORMAT_R16_SINT: return {1, GL_SHORT, false, true, false};
        case DXGI_FORMAT_R16G16_SINT: return {2, GL_SHORT, false, true, false};
        case DXGI_FORMAT_R16G16B16A16_SINT: return {4, GL_SHORT, false, true, false};
        case DXGI_FORMAT_R32_UINT: return {1, GL_UNSIGNED_INT, false, true, false};
        default: return {4, GL_FLOAT, false, false, false};
    }
}

GLenum TexTarget(TexKind k) { return k == kTex3D ? GL_TEXTURE_3D : k == kTexCube ? GL_TEXTURE_CUBE_MAP : GL_TEXTURE_2D; }

// Vulkan already treats a unit-coordinate draw as clamped when the title left a stage set to WRAP. The finite quad is
// not meant to tile, and the renderer's half-pixel target adjustment can take its edge samples just outside 0..1.
// Keeping GLES on WRAP there can read the opposite edge of a depth mask. Apply the same condition as Vulkan: only
// small raw draws whose actual UVs are unit coordinates, and only stages explicitly set to WRAP.
bool UnitTexcoords(const Assembled& a) {
    constexpr float kLo = -1e-4f, kHi = 1.0001f;
    constexpr uint32_t kSmallDrawVertices = 4096;
    if (!a.vertices.empty() || !a.vertex_count || a.vertex_count > kSmallDrawVertices) return false;
    bool any = false;
    for (int r = 0; r < 16; r++) {
        const VertexElement& e = a.elements[size_t(r)];
        if (!(a.regs >> r & 1) || e.format != DXGI_FORMAT_R32G32_FLOAT) continue;
        const VertexBuffer& vb = a.buffers[e.buffer];
        if (!vb.src || !vb.stride || uint64_t(a.vertex_count) * vb.stride > vb.bytes) return false;
        for (uint32_t v = 0; v < a.vertex_count; v++) {
            float uv[2];
            std::memcpy(uv, vb.src + size_t(v) * vb.stride + e.offset, sizeof(uv));
            if (!(uv[0] >= kLo && uv[0] <= kHi && uv[1] >= kLo && uv[1] <= kHi)) return false;
        }
        any = true;
    }
    return any;
}

constexpr uint32_t kTaddressWrap = 1;
constexpr uint32_t kTaddressClamp = 3;

bool AnyStageWraps(const State& s) {
    for (const auto& t : s.tss)
        if (t[kTssAddressU] == kTaddressWrap || t[kTssAddressV] == kTaddressWrap) return true;
    return false;
}

const char* GlError(GLenum e) {
    switch (e) {
        case GL_INVALID_ENUM: return "invalid enum";
        case GL_INVALID_VALUE: return "invalid value";
        case GL_INVALID_OPERATION: return "invalid operation";
        case GL_INVALID_FRAMEBUFFER_OPERATION: return "invalid framebuffer operation";
        case GL_OUT_OF_MEMORY: return "out of memory";
        default: return "?";
    }
}

// Report GL failures from the release APK too. LOG_FIRST writes at Info level, which release logs intentionally omit;
// that hid the only evidence when a driver rejected a framebuffer, sampler or copy and the visible game result became
// black/missing geometry. Eight reports per call site keep a broken draw loop from producing an unbounded log.
#define LOG_FIRST_REPORT(n, ...)                                                    \
    do {                                                                             \
        static std::atomic<unsigned> reports_{};                                     \
        if (reports_.fetch_add(1, std::memory_order_relaxed) < (n))                  \
            LOGR(__VA_ARGS__);                                                       \
    } while (0)

#define GL_CHECK(where)                                                              \
    do {                                                                             \
        static std::atomic<unsigned> errors_{};                                      \
        for (GLenum e_; (e_ = glGetError()) != GL_NO_ERROR;)                         \
            if (errors_.fetch_add(1, std::memory_order_relaxed) < 8)                 \
                LOGR("gles: %s at %s (0x%04X)", GlError(e_), where, e_);            \
    } while (0)

// ---------------------------------------------------------------------------------------------------------------------
// the backend

struct GlTarget {
    GLuint tex = 0;
    GLuint feedback = 0;  // snapshot used when a draw samples the colour/depth target it is writing
    bool depth = false;
    uint32_t w = 0, h = 0;    // the host texture: the guest size times the render scale
    uint32_t gw = 0, gh = 0;  // the console surface's size, which the title's rects and viewports are in
    uint32_t data = 0, bytes = 0;
    uint64_t epoch = 0, sig = 0;
    // A target may be locked and modified by the guest between GPU passes. `read` is its guest-sized BGRA image after
    // the last readback, so CPU edits can be folded back without erasing the rest of a GPU-generated picture.
    bool drawn = false;
    std::vector<uint8_t> read;
};

struct GlTex {
    GLuint tex = 0;
    TextureDesc d;
    GLenum target = GL_TEXTURE_2D, internal = GL_RGBA8;
    uint32_t levels = 1, pad_w = 0, pad_h = 0;
    uint64_t sig = 0, frame = ~0ull, palette = 0, epoch = 0;
    bool decode_bc = false, compressed = false, r16_as_float = false, unfilterable = false;
};

struct DrawShaders : DrawKind {
    uint64_t vkey = 0, vh = 0, pkey = 0, ph = 0;
    GLuint vs = 0, ps = 0;
};

struct DrawTextures {
    TexInfo info[4];
    GLenum target[4] = {GL_TEXTURE_2D, GL_TEXTURE_2D, GL_TEXTURE_2D, GL_TEXTURE_2D};
    GLuint tex[4] = {};
    bool unfilterable[4] = {};
    bool feedback[4] = {};  // temporary menu-flow capture: this stage reads a snapshot of the target being written
    uint32_t gw[4] = {};  // guest width for a colour render target; zero for an ordinary texture/depth
};

uint32_t GuestPitch(uint32_t width) { return (width * 4 + 63) & ~63u; }

// A GPU target becomes a CPU source after Sync(). A resource lock then calls MarkDirty(), allowing us to distinguish a
// real CPU edit from the readback we just delivered. The byte comparison also covers callers that only touched a part of
// the surface.
bool Changed(const GlTarget& t) {
    if (t.drawn || t.read.empty()) return false;
    const uint32_t row = t.gw * 4, pitch = GuestPitch(t.gw);
    const uint8_t* guest = static_cast<const uint8_t*>(kernel::HostPtr(t.data));
    for (uint32_t y = 0; y < t.gh; y++)
        if (std::memcmp(guest + size_t(y) * pitch, &t.read[size_t(y) * row], row)) return true;
    return false;
}

bool LatchCpuWrite(GlTarget& t) {
    const uint64_t epoch = DirtyEpoch(t.data);
    if (epoch <= t.epoch) return false;
    t.epoch = epoch;
    const uint64_t sig = MemSig(t.data, t.bytes);
    if (sig == t.sig && !Changed(t)) return false;
    t.sig = sig;
    return true;
}

// Merge guest changes made after a Sync into the cached BGRA picture. Pixels untouched by the CPU remain exactly what
// the GPU rendered, which is important for lock-and-draw HUD/video paths.
void LatchCpuChanges(GlTarget& t) {
    const uint32_t pitch = GuestPitch(t.gw);
    const uint8_t* guest = static_cast<const uint8_t*>(kernel::HostPtr(t.data));
    for (uint32_t y = 0; y < t.gh; y++)
        for (uint32_t x = 0; x < t.gw; x++) {
            const uint8_t* src = guest + size_t(y) * pitch + x * 4;
            uint8_t* dst = &t.read[(size_t(y) * t.gw + x) * 4];
            if (std::memcmp(src, dst, 4)) std::memcpy(dst, src, 4);
        }
}

// a per frame region of a streaming buffer: written by the CPU, read by draws of that frame
class Ring {
public:
    void Init(GLenum target, size_t region, GLuint align, BufferStorageFn storage) {
        target_ = target;
        region_ = region;
        align_ = std::max<GLuint>(align, 4);
        glGenBuffers(1, &buf_);
        glBindBuffer(target_, buf_);
        const size_t total = region_ * kFrames;
        if (storage) {
            storage(target_, GLsizeiptr(total), nullptr, GL_MAP_WRITE_BIT | kMapPersistent | kMapCoherent);
            map_ = static_cast<uint8_t*>(
                glMapBufferRange(target_, 0, GLsizeiptr(total), GL_MAP_WRITE_BIT | kMapPersistent | kMapCoherent));
        }
        if (!map_) glBufferData(target_, GLsizeiptr(total), nullptr, GL_STREAM_DRAW);
    }
    // the frame's region starts over
    void Begin(int frame) {
        base_ = size_t(frame % kFrames) * region_;
        used_ = 0;
    }
    bool Fits(size_t n) const { return ((used_ + align_ - 1) & ~size_t(align_ - 1)) + n <= region_; }
    // data copied in, its offset in the buffer; Fits must have been checked
    size_t Put(const void* data, size_t n) {
        const size_t at = base_ + ((used_ + align_ - 1) & ~size_t(align_ - 1));
        used_ = at - base_ + n;
        if (map_) {
            std::memcpy(map_ + at, data, n);
        } else {
            glBindBuffer(target_, buf_);
            void* p = glMapBufferRange(target_, GLintptr(at), GLsizeiptr(n),
                                       GL_MAP_WRITE_BIT | GL_MAP_UNSYNCHRONIZED_BIT | GL_MAP_INVALIDATE_RANGE_BIT);
            if (p) {
                std::memcpy(p, data, n);
                glUnmapBuffer(target_);
            }
        }
        return at;
    }
    void Reset() { used_ = 0; }  // after the GPU finished everything in the region
    GLuint buffer() const { return buf_; }
    bool persistent() const { return map_ != nullptr; }

private:
    GLenum target_ = GL_ARRAY_BUFFER;
    GLuint buf_ = 0;
    GLuint align_ = 4;
    uint8_t* map_ = nullptr;
    size_t region_ = 0, base_ = 0, used_ = 0;
};

class GlesBackend final : public Backend {
public:
    ~GlesBackend() override;
    bool Init(uint32_t width, uint32_t height) override;
    void Clear(const State& s, uint32_t count, const uint8_t* rects, uint32_t flags, uint32_t color, float z,
               uint32_t stencil) override;
    void Draw(const State& s, uint32_t prim, uint32_t start, uint32_t count, const uint8_t* indices) override;
    void Copy(const Surface& src, const Surface& dst, uint32_t count, uint32_t src_rects, uint32_t dst_points) override;
    void Present(const Surface& front) override;
    void Sync(uint32_t data, uint32_t size) override;
    void SyncLate(uint32_t data) override { Sync(data, 0); }
    void Flush() override;
    void SetGamma(const uint8_t*) override {}
    void GetReport(uint32_t report) override;
    void WaitGpuFrame(uint64_t n);

private:
    // setup
    bool CreateContext();
    bool CreateWindowSurface(ANativeWindow* window);
    bool MakeCurrent();
    void LoseSurface();
    bool CreateDummies();
    bool InitUi();
    void RenderUi();
    bool HasExtension(const char* name) const { return extensions_.find(std::string(" ") + name + " ") != std::string::npos; }
    // frame
    void EndFrame();      // a fence for the frame just drawn
    void NextFrame();     // the next frame's ring regions, once the GPU is done with them
    void WaitAll();       // the GPU finished everything recorded so far
    void ApplyScale();
    // targets
    GlTarget* FindTarget(const Surface& s, bool depth);
    GlTarget* EnsureTarget(const Surface& s, bool depth);
    void ReleaseTarget(GlTarget& t);
    bool BindFramebuffer(GlTarget* rt, GlTarget* ds);
    bool UploadTarget(GlTarget& t, const TextureDesc& d);
    bool DepthCopy(const State& s);
    // draw
    GLuint Shader(const std::string& hlsl, spirv::Stage stage, uint64_t& hash);
    GLuint Program(uint64_t vh, uint64_t ph, GLuint vs, GLuint ps);
    bool BindTexture(const State& s, int stage, DrawTextures& stages);
    void UploadTexture(GlTex& tx, const TextureDesc& d, const FormatInfo& fi, const uint8_t* guest, const uint32_t* palette);
    GLuint Sampler(const State& s, int stage, const DrawTextures& stages, bool clamp);
    bool GlowComposite(const State& s, const DrawTextures& stages) const;
    void TraceMenuOp(const char* op, const GlTarget& target, uint32_t other, uint64_t detail) const;
    void TraceMenuDraw(const State& s, const Assembled& a, const DrawShaders& sh, const DrawTextures& stages,
                       const PixelKey& pk, bool skipped) const;
    void ApplyState(const State& s, const Assembled& a, bool has_rt, bool has_ds);
    void SetScissor(bool on);

    // EGL
    EGLDisplay dpy_ = EGL_NO_DISPLAY;
    EGLConfig config_ = nullptr;
    EGLContext ctx_ = EGL_NO_CONTEXT;
    EGLSurface surface_ = EGL_NO_SURFACE;
    EGLSurface pbuffer_ = EGL_NO_SURFACE;  // current while there is no window, when surfaceless contexts are missing
    ANativeWindow* window_ = nullptr;
    bool surfaceless_ = false;
    PFNEGLCREATESYNCKHRPROC create_sync_ = nullptr;
    PFNEGLDESTROYSYNCKHRPROC destroy_sync_ = nullptr;
    PFNEGLCLIENTWAITSYNCKHRPROC wait_sync_ = nullptr;
    EGLint surf_w_ = 0, surf_h_ = 0;

    // capabilities
    std::string extensions_;
    bool s3tc_ = false, norm16_ = false, float_linear_ = false, anisotropic_ = false, ui_ = false;
    float max_anisotropy_ = 1;
    GLint ubo_align_ = 256;

    // frames: a fence per frame slot, any thread may wait on one (WaitGpuFrame)
    std::mutex fence_lock_;
    std::array<EGLSyncKHR, kFrames> fences_{};
    std::array<uint64_t, kFrames> fence_frame_{};
    uint64_t presents_ = 0;
    Ring vertices_, indices_, uniforms_;
    std::vector<uint8_t> staging_;
    std::array<uint32_t, 192 * 4> last_vsc_{};
    size_t last_vsc_at_ = ~size_t(0);
    DrawConstants last_dc_{};
    size_t last_dc_at_ = ~size_t(0);

    // resources
    std::unordered_map<uint64_t, GlTarget> targets_;
    std::unordered_map<uint64_t, GlTex> textures_;
    std::unordered_map<uint64_t, GLuint> shaders_;  // by the hash of the HLSL
    struct ShaderEntry {
        GLuint shader;
        uint64_t hash;
    };
    std::unordered_map<uint64_t, ShaderEntry> shader_keys_;  // by the draw's shader key: no HLSL written on a hit
    std::unordered_map<uint64_t, GLuint> programs_;
    std::unordered_map<uint64_t, GLuint> samplers_;
    std::unordered_map<uint64_t, GLuint> framebuffers_;  // by colour texture << 32 | depth texture
    GLuint dummy_[4] = {};                               // by TexKind
    GLuint vao_ = 0;
    GLuint present_fbo_ = 0;
    // Temporary bounded capture for stale menu-selection trails. It is removed with the corrective change.
    mutable uint32_t menu_trace_ = 0;
    GlTarget* bound_rt_ = nullptr;
    GlTarget* bound_ds_ = nullptr;
    GLuint bound_fbo_ = ~0u;
    uint16_t enabled_attribs_ = 0;

    Assembled asm_;
    Perf perf_;
    PerfClock::time_point perf_start_ = PerfClock::now();
    FramePacer pacer_;
    uint32_t guest_w_ = 640, guest_h_ = 480;
    float sx_ = 1, sy_ = 1;  // host pixels per console pixel, across and down
};

GlesBackend* g_gles = nullptr;

GlesBackend::~GlesBackend() {
    if (g_gles == this) g_gles = nullptr;
    if (ui_ && ImGui::GetCurrentContext()) {
        std::lock_guard lock(app::UiLock());
        ImGui_ImplOpenGL3_Shutdown();
    }
    if (dpy_ == EGL_NO_DISPLAY) return;
    eglMakeCurrent(dpy_, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);
    // the rest goes with the process
}

// ---- setup ----------------------------------------------------------------------------------------------------------

bool GlesBackend::CreateContext() {
    dpy_ = eglGetDisplay(EGL_DEFAULT_DISPLAY);
    if (dpy_ == EGL_NO_DISPLAY || !eglInitialize(dpy_, nullptr, nullptr)) {
        LOGE("gles: no EGL display");
        return false;
    }
    const EGLint attrs[] = {EGL_RENDERABLE_TYPE, EGL_OPENGL_ES3_BIT_KHR,
                            EGL_SURFACE_TYPE, EGL_WINDOW_BIT | EGL_PBUFFER_BIT,
                            EGL_RED_SIZE, 8, EGL_GREEN_SIZE, 8, EGL_BLUE_SIZE, 8, EGL_ALPHA_SIZE, 8,
                            EGL_DEPTH_SIZE, 0, EGL_STENCIL_SIZE, 0,
                            EGL_NONE};
    EGLint n = 0;
    if (!eglChooseConfig(dpy_, attrs, &config_, 1, &n) || n < 1) {
        LOGE("gles: no RGBA8 OpenGL ES 3 config");
        return false;
    }
    const EGLint ctx_attrs[] = {EGL_CONTEXT_MAJOR_VERSION_KHR, 3, EGL_CONTEXT_MINOR_VERSION_KHR, 2, EGL_NONE};
    ctx_ = eglCreateContext(dpy_, config_, EGL_NO_CONTEXT, ctx_attrs);
    if (ctx_ == EGL_NO_CONTEXT) {
        LOGE("gles: no OpenGL ES 3.2 context (EGL error 0x%X)", eglGetError());
        return false;
    }
    const char* egl_ext = eglQueryString(dpy_, EGL_EXTENSIONS);
    const std::string ee = std::string(" ") + (egl_ext ? egl_ext : "") + " ";
    surfaceless_ = ee.find(" EGL_KHR_surfaceless_context ") != std::string::npos;
    if (ee.find(" EGL_KHR_fence_sync ") != std::string::npos) {
        create_sync_ = reinterpret_cast<PFNEGLCREATESYNCKHRPROC>(eglGetProcAddress("eglCreateSyncKHR"));
        destroy_sync_ = reinterpret_cast<PFNEGLDESTROYSYNCKHRPROC>(eglGetProcAddress("eglDestroySyncKHR"));
        wait_sync_ = reinterpret_cast<PFNEGLCLIENTWAITSYNCKHRPROC>(eglGetProcAddress("eglClientWaitSyncKHR"));
    }
    if (!create_sync_ || !destroy_sync_ || !wait_sync_) {
        LOGE("gles: EGL_KHR_fence_sync is missing");
        return false;
    }
    if (!surfaceless_) {
        const EGLint pb[] = {EGL_WIDTH, 1, EGL_HEIGHT, 1, EGL_NONE};
        pbuffer_ = eglCreatePbufferSurface(dpy_, config_, pb);
    }
    return true;
}

bool GlesBackend::CreateWindowSurface(ANativeWindow* window) {
    if (!window) return false;
    surface_ = eglCreateWindowSurface(dpy_, config_, window, nullptr);
    if (surface_ == EGL_NO_SURFACE) {
        LOGE("gles: eglCreateWindowSurface failed (0x%X)", eglGetError());
        return false;
    }
    window_ = window;
    eglQuerySurface(dpy_, surface_, EGL_WIDTH, &surf_w_);
    eglQuerySurface(dpy_, surface_, EGL_HEIGHT, &surf_h_);
    return true;
}

// the context on this thread (Init runs on the title's thread, the rest on the render thread), drawing to the window
// when there is one
bool GlesBackend::MakeCurrent() {
    if (eglGetCurrentContext() == ctx_ && eglGetCurrentSurface(EGL_DRAW) == (surface_ ? surface_ : pbuffer_)) return true;
    EGLSurface s = surface_ != EGL_NO_SURFACE ? surface_ : pbuffer_;
    if (!eglMakeCurrent(dpy_, s, s, ctx_)) {
        LOGE("gles: eglMakeCurrent failed (0x%X)", eglGetError());
        return false;
    }
    if (surface_) eglSwapInterval(dpy_, 1);
    return true;
}

// the window went away with the app: drawing goes on into the targets, without a picture, until a new window comes
void GlesBackend::LoseSurface() {
    if (surface_ == EGL_NO_SURFACE) return;
    LOGI("gles: surface lost (window %p)", (void*)window_);
    EGLSurface none = pbuffer_;
    eglMakeCurrent(dpy_, none, none, ctx_);
    eglDestroySurface(dpy_, surface_);
    surface_ = EGL_NO_SURFACE;
    window_ = nullptr;
}

bool GlesBackend::InitUi() {
    std::lock_guard lock(app::UiLock());
    if (!ImGui::GetCurrentContext()) return false;
    ImGui::GetIO().BackendRendererName = "opengl_es3";
    // ImGui 1.91's OpenGL backend selects its GLES shader pair for exactly GLSL ES 3.00. Passing 3.20 instead makes
    // it select the desktop GLSL 1.30 fragment shader, which lacks the precision declaration required by GLES and
    // compiles to no usable UI program. GLSL ES 3.00 is fully valid in the ES 3.2 context and renders the overlay.
    return ImGui_ImplOpenGL3_Init("#version 300 es");
}

void GlesBackend::RenderUi() {
    if (!ui_) return;
    std::lock_guard lock(app::UiLock());
    ImGui_ImplOpenGL3_NewFrame();
    ui::NewFrame(float(surf_w_), float(surf_h_));
    ImGui::NewFrame();
    if (app::kGame.ui) app::kGame.ui(GetFps());
    touch::Draw();
    ImGui::Render();
    ImGui_ImplOpenGL3_RenderDrawData(ImGui::GetDrawData());
}

bool GlesBackend::CreateDummies() {
    const uint32_t zero[6] = {};
    for (int k = kTex2D; k <= kTexCube; k++) {
        const GLenum target = TexTarget(TexKind(k));
        glGenTextures(1, &dummy_[k]);
        glBindTexture(target, dummy_[k]);
        if (k == kTex3D) {
            glTexStorage3D(target, 1, GL_RGBA8, 1, 1, 1);
            glTexSubImage3D(target, 0, 0, 0, 0, 1, 1, 1, GL_RGBA, GL_UNSIGNED_BYTE, zero);
        } else {
            glTexStorage2D(target, 1, GL_RGBA8, 1, 1);
            if (k == kTexCube) {
                for (int f = 0; f < 6; f++)
                    glTexSubImage2D(GL_TEXTURE_CUBE_MAP_POSITIVE_X + f, 0, 0, 0, 1, 1, GL_RGBA, GL_UNSIGNED_BYTE, zero);
            } else {
                glTexSubImage2D(target, 0, 0, 0, 1, 1, GL_RGBA, GL_UNSIGNED_BYTE, zero);
            }
        }
    }
    dummy_[kTexNone] = dummy_[kTex2D];
    GL_CHECK("dummy textures");
    return true;
}

bool GlesBackend::Init(uint32_t width, uint32_t height) {
    guest_w_ = width;
    guest_h_ = height;
    ANativeWindow* window = GetAndroidWindow();
    if (!window) {
        LOGE("gles: no Android window; gpu::SetAndroidWindow must run before the title starts");
        return false;
    }
    if (!CreateContext() || !CreateWindowSurface(window) || !MakeCurrent()) return false;

    GLint major = 0, minor = 0;
    glGetIntegerv(GL_MAJOR_VERSION, &major);
    glGetIntegerv(GL_MINOR_VERSION, &minor);
    const char* renderer = reinterpret_cast<const char*>(glGetString(GL_RENDERER));
    const char* version = reinterpret_cast<const char*>(glGetString(GL_VERSION));
    const char* vendor = reinterpret_cast<const char*>(glGetString(GL_VENDOR));
    // The release log must carry this identity: different Adreno firmware revisions expose materially different GLES
    // behavior, and it is the only reliable way to connect a visual report to a driver workaround.
    LOGR("gles: renderer %s; version %s; vendor %s", renderer ? renderer : "?", version ? version : "?",
         vendor ? vendor : "?");
    if (major * 10 + minor < 32) {
        LOGE("gles: OpenGL ES %d.%d, the renderer needs 3.2", major, minor);
        return false;
    }
    GLint next = 0;
    glGetIntegerv(GL_NUM_EXTENSIONS, &next);
    extensions_ = " ";
    for (GLint i = 0; i < next; i++) {
        extensions_ += reinterpret_cast<const char*>(glGetStringi(GL_EXTENSIONS, GLuint(i)));
        extensions_ += ' ';
    }
    // Use one GLES-core coordinate and interpolation path on every GPU. GL_EXT_clip_control changes the clip-depth
    // transform and GL_NV_shader_noperspective_interpolation changes generated shader declarations; neither is needed
    // for the title. SPIRV-Cross performs the standard D3D-to-GLES depth mapping, while a screen quad has one w so
    // perspective interpolation produces the same values. Removing the optional paths universally prevents a driver
    // advert from selecting a materially different renderer on one phone than another.
    s3tc_ = HasExtension("GL_EXT_texture_compression_s3tc") ||
            (HasExtension("GL_EXT_texture_compression_dxt1") && HasExtension("GL_ANGLE_texture_compression_dxt3") &&
             HasExtension("GL_ANGLE_texture_compression_dxt5"));
    norm16_ = HasExtension("GL_EXT_texture_norm16");
    float_linear_ = HasExtension("GL_OES_texture_float_linear");
    anisotropic_ = HasExtension("GL_EXT_texture_filter_anisotropic");
    if (anisotropic_) glGetFloatv(kMaxAnisotropyLimit, &max_anisotropy_);
    glGetIntegerv(GL_UNIFORM_BUFFER_OFFSET_ALIGNMENT, &ubo_align_);
    auto storage = HasExtension("GL_EXT_buffer_storage")
                       ? reinterpret_cast<BufferStorageFn>(eglGetProcAddress("glBufferStorageEXT"))
                       : nullptr;
    LOGR("gles: core depth/interpolation path; BC extension %s (CPU decode); norm16 %s; float linear %s; "
         "anisotropy %.0f; buffer storage %s", s3tc_ ? "advertised" : "absent", norm16_ ? "yes" : "no",
         float_linear_ ? "yes" : "no", anisotropic_ ? max_anisotropy_ : 0.0f, storage ? "yes" : "no");

    vertices_.Init(GL_ARRAY_BUFFER, kVertexRegion, 16, storage);
    indices_.Init(GL_ELEMENT_ARRAY_BUFFER, kIndexRegion, 4, storage);
    uniforms_.Init(GL_UNIFORM_BUFFER, kUniformRegion, GLuint(ubo_align_), storage);
    vertices_.Begin(0);
    indices_.Begin(0);
    uniforms_.Begin(0);
    glGenVertexArrays(1, &vao_);
    glBindVertexArray(vao_);
    glGenFramebuffers(1, &present_fbo_);
    glPixelStorei(GL_UNPACK_ALIGNMENT, 1);
    glDisable(GL_DITHER);
    if (!CreateDummies() || !(ui_ = InitUi())) return false;
    ApplyScale();
    GL_CHECK("init");
    LOGI("gles: ready, surface %dx%d", surf_w_, surf_h_);
    // the render thread takes the context over
    eglMakeCurrent(dpy_, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);
    return true;
}

// ---- frames ---------------------------------------------------------------------------------------------------------

void GlesBackend::EndFrame() {
    EGLSyncKHR sync = create_sync_(dpy_, EGL_SYNC_FENCE_KHR, nullptr);
    glFlush();  // the fence must reach the GPU for another thread's wait to end
    std::lock_guard<std::mutex> lock(fence_lock_);
    const int slot = int(presents_ % kFrames);
    if (fences_[slot]) destroy_sync_(dpy_, fences_[slot]);  // a frame kFrames back, waited for by NextFrame already
    fences_[slot] = sync;
    fence_frame_[slot] = presents_;
}

void GlesBackend::NextFrame() {
    const int slot = int(presents_ % kFrames);  // presents_ already counts the frame just ended
    EGLSyncKHR sync = EGL_NO_SYNC_KHR;
    {
        std::lock_guard<std::mutex> lock(fence_lock_);
        sync = fences_[slot];
    }
    if (sync) {
        PerfTimer t(perf_.wait_ms);
        wait_sync_(dpy_, sync, EGL_SYNC_FLUSH_COMMANDS_BIT_KHR, EGL_FOREVER_KHR);
    }
    vertices_.Begin(slot);
    indices_.Begin(slot);
    uniforms_.Begin(slot);
    last_vsc_at_ = last_dc_at_ = ~size_t(0);
}

// a frame whose rings ran out: everything so far is waited for, and the frame's regions start over
void GlesBackend::WaitAll() {
    perf_.flushes++;
    EGLSyncKHR sync = create_sync_(dpy_, EGL_SYNC_FENCE_KHR, nullptr);
    wait_sync_(dpy_, sync, EGL_SYNC_FLUSH_COMMANDS_BIT_KHR, EGL_FOREVER_KHR);
    destroy_sync_(dpy_, sync);
    vertices_.Reset();
    indices_.Reset();
    uniforms_.Reset();
    last_vsc_at_ = last_dc_at_ = ~size_t(0);
}

void GlesBackend::Flush() {
    if (!MakeCurrent()) return;
    glFlush();
}

// A D3D lock may ask for a render target's pixels on the CPU. Read the GLES target back in the guest's top-first
// BGRA layout; glReadPixels row zero is the target's top row in this backend's flipped-target convention.
void GlesBackend::Sync(uint32_t data, uint32_t) {
    if (!MakeCurrent()) return;
    data = mem::VirtualFromPhysical(data);
    auto it = targets_.find(uint64_t(data) << 1);
    if (it == targets_.end() || it->second.depth || !it->second.drawn) return;
    GlTarget& t = it->second;
    TraceMenuOp("RD", t, 0, t.drawn ? 1 : 0);
    const GLenum attachment = GL_COLOR_ATTACHMENT0;
    glBindFramebuffer(GL_READ_FRAMEBUFFER, present_fbo_);
    glFramebufferTexture2D(GL_READ_FRAMEBUFFER, attachment, GL_TEXTURE_2D, t.tex, 0);
    glReadBuffer(attachment);
    glPixelStorei(GL_PACK_ALIGNMENT, 1);
    staging_.resize(size_t(t.w) * t.h * 4);
    glReadPixels(0, 0, GLsizei(t.w), GLsizei(t.h), GL_RGBA, GL_UNSIGNED_BYTE, staging_.data());
    glFramebufferTexture2D(GL_READ_FRAMEBUFFER, attachment, GL_TEXTURE_2D, 0, 0);
    bool read_ok = true;
    for (GLenum e; (e = glGetError()) != GL_NO_ERROR;) {
        LOG_FIRST_REPORT(8, "gles: %s at render-target read-back (0x%04X)", GlError(e), e);
        read_ok = false;
    }
    bound_fbo_ = ~0u;
    if (!read_ok) return;

    const uint32_t pitch = GuestPitch(t.gw);
    uint8_t* guest = static_cast<uint8_t*>(kernel::HostPtr(data));
    t.read.resize(size_t(t.gw) * t.gh * 4);
    for (uint32_t y = 0; y < t.gh; y++) {
        const uint32_t sy = std::min(uint32_t((uint64_t(y) * t.h + t.gh / 2) / t.gh), t.h - 1);
        uint8_t* dst = guest + size_t(y) * pitch;
        uint8_t* cached = &t.read[size_t(y) * t.gw * 4];
        for (uint32_t x = 0; x < t.gw; x++) {
            const uint32_t sx = std::min(uint32_t((uint64_t(x) * t.w + t.gw / 2) / t.gw), t.w - 1);
            const uint8_t* src = &staging_[(size_t(sy) * t.w + sx) * 4];
            // GL stores RGBA; the guest's locked colour surface is BGRA.
            dst[x * 4 + 0] = cached[x * 4 + 0] = src[2];
            dst[x * 4 + 1] = cached[x * 4 + 1] = src[1];
            dst[x * 4 + 2] = cached[x * 4 + 2] = src[0];
            dst[x * 4 + 3] = cached[x * 4 + 3] = src[3];
        }
    }
    t.drawn = false;
    t.sig = MemSig(t.data, t.bytes);
}

void GlesBackend::WaitGpuFrame(uint64_t n) {
    // any thread: EGL fences may be waited on without the context
    EGLSyncKHR sync = EGL_NO_SYNC_KHR;
    {
        std::lock_guard<std::mutex> lock(fence_lock_);
        const int slot = int(n % kFrames);
        if (fences_[slot] && fence_frame_[slot] == n) sync = fences_[slot];
    }
    if (sync) wait_sync_(dpy_, sync, 0, EGL_FOREVER_KHR);
}

void GlesBackend::GetReport(uint32_t report) {
    constexpr uint32_t kTime = 0, kTimeHigh = 4, kCount = 8, kStatus = 12;
    kernel::W32(report + kTime, uint32_t(presents_));
    kernel::W32(report + kTimeHigh, 0);
    kernel::W32(report + kCount, 0x100);
    kernel::W32(report + kStatus, 0);
}

// ---- targets --------------------------------------------------------------------------------------------------------

void GlesBackend::ReleaseTarget(GlTarget& t) {
    if (bound_rt_ == &t) bound_rt_ = nullptr;
    if (bound_ds_ == &t) bound_ds_ = nullptr;
    for (auto it = framebuffers_.begin(); it != framebuffers_.end();) {
        if (uint32_t(it->first >> 32) == t.tex || uint32_t(it->first) == t.tex) {
            if (bound_fbo_ == it->second) bound_fbo_ = ~0u;
            glDeleteFramebuffers(1, &it->second);
            it = framebuffers_.erase(it);
        } else {
            ++it;
        }
    }
    glDeleteTextures(1, &t.tex);
    if (t.feedback) glDeleteTextures(1, &t.feedback);
    t.tex = t.feedback = 0;
}

GlTarget* GlesBackend::FindTarget(const Surface& s, bool depth) {
    if (!s.header) return nullptr;
    uint32_t gw, gh;
    SurfaceSize(s, gw, gh);
    const uint32_t data = mem::VirtualFromPhysical(s.data);
    const uint64_t key = uint64_t(data) << 1 | (depth ? 1 : 0);
    auto it = targets_.find(key);
    if (it == targets_.end() || it->second.gw != gw || it->second.gh != gh) return nullptr;
    return &it->second;
}

GlTarget* GlesBackend::EnsureTarget(const Surface& s, bool depth) {
    if (!s.header) return nullptr;
    uint32_t gw, gh;
    SurfaceSize(s, gw, gh);
    if (!gw || !gh) return nullptr;
    // Surface::data is the physical address saved in the Xbox resource, while TextureDesc::data and Sync use its
    // contiguous virtual alias. Normalize here so a target is found again when the game samples or locks it.
    const uint32_t data = mem::VirtualFromPhysical(s.data);
    const uint64_t key = uint64_t(data) << 1 | (depth ? 1 : 0);
    auto it = targets_.find(key);
    if (it != targets_.end()) {
        if (it->second.gw == gw && it->second.gh == gh) return &it->second;
        ReleaseTarget(it->second);
        targets_.erase(it);
    }
    GlTarget t;
    t.depth = depth;
    t.gw = gw;
    t.gh = gh;
    t.w = std::max(1u, uint32_t(std::lround(gw * sx_)));
    t.h = std::max(1u, uint32_t(std::lround(gh * sy_)));
    t.data = data;
    t.bytes = depth ? gw * gh * 4 : GuestPitch(gw) * gh;
    // Do not consume the current dirty epoch here. The guest may have populated this surface before GLES first sees
    // it; the first draw/present must upload that CPU content instead of presenting the freshly-cleared black texture.
    t.epoch = 0;
    t.sig = ~0ull;
    LOGI("gles: new %s target %08X %ux%u at %ux%u", depth ? "depth" : "colour", data, gw, gh, t.w, t.h);
    glGenTextures(1, &t.tex);
    glBindTexture(GL_TEXTURE_2D, t.tex);
    glTexStorage2D(GL_TEXTURE_2D, 1, depth ? kDepthFormat : GL_RGBA8, GLsizei(t.w), GLsizei(t.h));
    GL_CHECK("target storage");
    GlTarget* p = &(targets_[key] = t);
    // new targets start cleared, like the console's memory the title has not drawn in yet
    if (BindFramebuffer(depth ? nullptr : p, depth ? p : nullptr)) {
        SetScissor(false);
        if (depth) {
            glDepthMask(GL_TRUE);
            glStencilMask(0xFF);
            glClearBufferfi(GL_DEPTH_STENCIL, 0, kDepthFar, 0);
        } else {
            const GLfloat zero[4] = {};
            glColorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);
            glClearBufferfv(GL_COLOR, 0, zero);
        }
    }
    return p;
}

// the framebuffer of a colour and a depth target, either may be missing
bool GlesBackend::BindFramebuffer(GlTarget* rt, GlTarget* ds) {
    const uint64_t key = uint64_t(rt ? rt->tex : 0) << 32 | (ds ? ds->tex : 0);
    GLuint fbo;
    auto it = framebuffers_.find(key);
    if (it != framebuffers_.end()) {
        fbo = it->second;
    } else {
        glGenFramebuffers(1, &fbo);
        glBindFramebuffer(GL_FRAMEBUFFER, fbo);
        if (rt) glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, rt->tex, 0);
        if (ds) glFramebufferTexture2D(GL_FRAMEBUFFER, GL_DEPTH_STENCIL_ATTACHMENT, GL_TEXTURE_2D, ds->tex, 0);
        const GLenum buf = rt ? GL_COLOR_ATTACHMENT0 : GL_NONE;
        glDrawBuffers(1, &buf);
        glReadBuffer(buf);
        const GLenum status = glCheckFramebufferStatus(GL_FRAMEBUFFER);
        if (status != GL_FRAMEBUFFER_COMPLETE) {
            LOG_FIRST_REPORT(8, "gles: framebuffer incomplete (0x%04X)", status);
            glBindFramebuffer(GL_FRAMEBUFFER, 0);
            glDeleteFramebuffers(1, &fbo);
            bound_fbo_ = ~0u;
            return false;
        }
        framebuffers_[key] = fbo;
        bound_fbo_ = fbo;
        return true;
    }
    if (bound_fbo_ != fbo) {
        glBindFramebuffer(GL_FRAMEBUFFER, fbo);
        bound_fbo_ = fbo;
    }
    return true;
}

// Upload a guest-written colour surface into its GLES target. DecodeLevel supplies packed BGRA rows; GLES targets are
// RGBA, so conversion and scaling happen here rather than relying on an optional BGRA upload extension. The rows are
// deliberately not flipped: clip-y conversion makes GL row zero the guest's top row throughout this backend.
bool GlesBackend::UploadTarget(GlTarget& t, const TextureDesc& d) {
    if (t.depth || !d.width || !d.height) return false;
    std::vector<uint8_t> pixels;
    uint32_t pitch = 0;
    const bool merge = !t.drawn && d.width == t.gw && d.height == t.gh &&
                       t.read.size() == size_t(t.gw) * t.gh * 4;
    TraceMenuOp("UP", t, 0, uint64_t(d.width) << 32 | d.height | (merge ? (uint64_t(1) << 63) : 0));
    if (merge) {
        LatchCpuChanges(t);
        pixels = t.read;
        pitch = t.gw * 4;
    } else {
        DecodeLevel(d, 0, 0, static_cast<const uint8_t*>(kernel::HostPtr(d.data)), nullptr, pixels, pitch);
    }
    if (!pitch || pixels.size() < size_t(pitch) * d.height) return false;

    staging_.resize(size_t(t.w) * t.h * 4);
    for (uint32_t y = 0; y < t.h; y++) {
        const uint32_t sy = std::min(uint32_t((uint64_t(y) * d.height + t.h / 2) / t.h), d.height - 1);
        for (uint32_t x = 0; x < t.w; x++) {
            const uint32_t sx = std::min(uint32_t((uint64_t(x) * d.width + t.w / 2) / t.w), d.width - 1);
            const uint8_t* src = &pixels[size_t(sy) * pitch + sx * 4];
            uint8_t* dst = &staging_[(size_t(y) * t.w + x) * 4];
            dst[0] = src[2];
            dst[1] = src[1];
            dst[2] = src[0];
            dst[3] = src[3];
        }
    }
    glBindTexture(GL_TEXTURE_2D, t.tex);
    glPixelStorei(GL_UNPACK_ALIGNMENT, 1);
    glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, GLsizei(t.w), GLsizei(t.h), GL_RGBA, GL_UNSIGNED_BYTE, staging_.data());
    bool ok = true;
    for (GLenum e; (e = glGetError()) != GL_NO_ERROR;) {
        LOG_FIRST_REPORT(8, "gles: %s at CPU target upload (0x%04X)", GlError(e), e);
        ok = false;
    }
    return ok;
}

// Madagascar also copies a sampled depth target into another depth surface by drawing a colour fullscreen pass. Keep
// it as a depth copy on GLES; treating it as colour creates a separate black target and breaks later depth-tested
// gameplay passes. Equal-size targets use the direct copy path; FBO blit covers differently-sized transient targets.
bool GlesBackend::DepthCopy(const State& s) {
    TextureDesc d;
    if (!s.rt.header || !s.textures[0] || !Describe(s.textures[0], d) || Format(d.format).depth || d.cube ||
        d.depth != 1)
        return false;
    const uint64_t dst_key = uint64_t(mem::VirtualFromPhysical(s.rt.data)) << 1 | 1;
    const uint64_t src_key = uint64_t(d.data) << 1 | 1;
    auto di = targets_.find(dst_key), si = targets_.find(src_key);
    if (di == targets_.end() || si == targets_.end() || di == si) return false;
    GlTarget& dst = di->second;
    GlTarget& src = si->second;
    if (src.w == dst.w && src.h == dst.h) {
        glCopyImageSubData(src.tex, GL_TEXTURE_2D, 0, 0, 0, 0, dst.tex, GL_TEXTURE_2D, 0, 0, 0, 0,
                           GLsizei(src.w), GLsizei(src.h), 1);
    } else {
        if (!BindFramebuffer(nullptr, &src)) return false;
        const GLuint read = bound_fbo_;
        if (!BindFramebuffer(nullptr, &dst)) return false;
        const GLuint draw = bound_fbo_;
        glBindFramebuffer(GL_READ_FRAMEBUFFER, read);
        glBindFramebuffer(GL_DRAW_FRAMEBUFFER, draw);
        glBlitFramebuffer(0, 0, GLsizei(src.w), GLsizei(src.h), 0, 0, GLsizei(dst.w), GLsizei(dst.h),
                          GL_DEPTH_BUFFER_BIT, GL_NEAREST);
        // Read and draw bindings differ after the blit; force the next BindFramebuffer to establish both again.
        bound_fbo_ = ~0u;
    }
    bool ok = true;
    for (GLenum e; (e = glGetError()) != GL_NO_ERROR;) {
        LOG_FIRST_REPORT(8, "gles: %s at depth copy (0x%04X)", GlError(e), e);
        ok = false;
    }
    if (ok) dst.drawn = true;
    return ok;
}

void GlesBackend::SetScissor(bool on) {
    if (on) glEnable(GL_SCISSOR_TEST);
    else glDisable(GL_SCISSOR_TEST);
}

// ---- shaders --------------------------------------------------------------------------------------------------------

// HLSL to a compiled GL shader, once per distinct source
GLuint GlesBackend::Shader(const std::string& hlsl, spirv::Stage stage, uint64_t& hash) {
    hash = Hash(hlsl.data(), hlsl.size(), uint64_t(stage) + 1);
    auto it = shaders_.find(hash);
    if (it != shaders_.end()) return it->second;
    PerfTimer compile_timer(perf_.compile_ms);
    perf_.shaders++;
    gles::TranslateOptions o;
    // Keep generated GLSL on the core ES path for every device; see Init().
    o.clip_control = false;
    o.noperspective = false;
    std::string glsl, err;
    GLuint sh = 0;
    if (!gles::HlslToGlsl(hlsl, stage, o, glsl, err)) {
        LOGE("gles: shader translation failed: %s", err.c_str());
        LOGE("%s", hlsl.c_str());
    } else {
        sh = glCreateShader(stage == spirv::Stage::Vertex ? GL_VERTEX_SHADER : GL_FRAGMENT_SHADER);
        const char* src = glsl.c_str();
        glShaderSource(sh, 1, &src, nullptr);
        glCompileShader(sh);
        GLint ok = 0;
        glGetShaderiv(sh, GL_COMPILE_STATUS, &ok);
        if (!ok) {
            char log[2048] = {};
            glGetShaderInfoLog(sh, sizeof(log), nullptr, log);
            LOGE("gles: shader compile failed: %s", log);
            LOGE("%s", glsl.c_str());
            glDeleteShader(sh);
            sh = 0;
        }
    }
    shaders_[hash] = sh;
    return sh;
}

GLuint GlesBackend::Program(uint64_t vh, uint64_t ph, GLuint vs, GLuint ps) {
    const uint64_t key = Hash(&ph, sizeof(ph), vh);
    auto it = programs_.find(key);
    if (it != programs_.end()) return it->second;
    PerfTimer pso_timer(perf_.pso_ms);
    perf_.psos++;
    GLuint p = glCreateProgram();
    glAttachShader(p, vs);
    glAttachShader(p, ps);
    glLinkProgram(p);
    GLint ok = 0;
    glGetProgramiv(p, GL_LINK_STATUS, &ok);
    if (!ok) {
        char log[2048] = {};
        glGetProgramInfoLog(p, sizeof(log), nullptr, log);
        LOGE("gles: program link failed: %s", log);
        glDeleteProgram(p);
        p = 0;
    }
    programs_[key] = p;
    return p;
}

// ---- textures -------------------------------------------------------------------------------------------------------

void GlesBackend::UploadTexture(GlTex& tx, const TextureDesc& d, const FormatInfo& fi, const uint8_t* guest,
                                const uint32_t* palette) {
    PerfTimer tex_timer(perf_.tex_ms);
    perf_.texups++;
    const uint32_t faces = d.cube ? 6 : 1;
    glBindTexture(tx.target, tx.tex);
    std::vector<uint8_t> px, conv;
    for (uint32_t f = 0; f < faces; f++) {
        for (uint32_t l = 0; l < tx.levels; l++) {
            uint32_t pitch;
            DecodeLevel(d, l, f, guest, palette, px, pitch);
            const uint32_t w = std::max(1u, tx.pad_w >> l), h = std::max(1u, tx.pad_h >> l);
            const uint32_t z = std::max(1u, d.depth >> l);
            const std::vector<uint8_t>* src = &px;
            uint32_t row_bytes, rows;
            if (tx.decode_bc) {
                DecodeBc(fi.host, px, w, h, conv);
                src = &conv;
                row_bytes = ((w + 3) & ~3u) * 4;
                rows = (h + 3) & ~3u;
                pitch = row_bytes;
            } else if (tx.compressed) {
                row_bytes = ((w + 3) / 4) * BlockBytes(fi.host);
                rows = (h + 3) / 4;
            } else {
                row_bytes = w * TexelBytes(fi.host);
                rows = h;
            }
            // rows tightly packed; a short or missing source row reads as zero
            staging_.assign(size_t(row_bytes) * rows * z, 0);
            const size_t src_rows = pitch ? src->size() / pitch / z : 0;
            for (uint32_t zi = 0; zi < z; zi++)
                for (uint32_t y = 0; y < rows && y < src_rows; y++)
                    std::memcpy(&staging_[(size_t(zi) * rows + y) * row_bytes],
                                &(*src)[(size_t(zi) * src_rows + y) * pitch], std::min<size_t>(pitch, row_bytes));
            const void* data = staging_.data();
            std::vector<float> wide;
            if (tx.r16_as_float) {  // R16 without GL_EXT_texture_norm16: as floats
                wide.resize(size_t(w) * h * z);
                for (size_t i = 0; i < wide.size(); i++) {
                    uint16_t v;
                    std::memcpy(&v, &staging_[i * 2], 2);
                    wide[i] = float(v) / 65535.0f;
                }
                data = wide.data();
            }
            const GLenum face = d.cube ? GL_TEXTURE_CUBE_MAP_POSITIVE_X + f : tx.target;
            if (tx.compressed) {
                const GLsizei bytes = GLsizei(size_t(row_bytes) * rows * z);
                if (tx.target == GL_TEXTURE_3D)
                    glCompressedTexSubImage3D(face, GLint(l), 0, 0, 0, GLsizei(w), GLsizei(h), GLsizei(z), tx.internal,
                                              bytes, data);
                else
                    glCompressedTexSubImage2D(face, GLint(l), 0, 0, GLsizei(w), GLsizei(h), tx.internal, bytes, data);
            } else {
                GLenum format = GL_RGBA, type = GL_UNSIGNED_BYTE;
                if (tx.internal == GL_R32F) {
                    format = GL_RED;
                    type = GL_FLOAT;
                } else if (tx.internal == kR16) {
                    format = GL_RED;
                    type = GL_UNSIGNED_SHORT;
                }
                if (tx.target == GL_TEXTURE_3D)
                    glTexSubImage3D(face, GLint(l), 0, 0, 0, GLsizei(w), GLsizei(h), GLsizei(z), format, type, data);
                else
                    glTexSubImage2D(face, GLint(l), 0, 0, GLsizei(w), GLsizei(h), format, type, data);
            }
        }
    }
    GL_CHECK("texture upload");
}

// the stage's texture: a render target the title drew, or guest memory uploaded as is; a dummy when neither
bool GlesBackend::BindTexture(const State& s, int stage, DrawTextures& stages) {
    TexInfo& info = stages.info[stage];
    info = {};
    stages.target[stage] = GL_TEXTURE_2D;
    stages.tex[stage] = dummy_[kTex2D];
    stages.unfilterable[stage] = false;
    stages.feedback[stage] = false;
    stages.gw[stage] = 0;
    TextureDesc d;
    if (!s.textures[size_t(stage)] || !Describe(s.textures[size_t(stage)], d)) return false;
    const FormatInfo& fi = Format(d.format);
    info.kind = TextureKind(d);
    info.rect = d.linear;
    stages.target[stage] = TexTarget(TexKind(info.kind));
    stages.tex[stage] = dummy_[info.kind];

    // rendered by the GPU: sample the target itself
    auto tit = targets_.find(uint64_t(d.data) << 1 | (fi.depth ? 1 : 0));
    if (tit != targets_.end() && !d.cube && d.depth == 1 && !fi.compressed && tit->second.gw == d.width &&
        tit->second.gh == d.height) {
        GlTarget& t = tit->second;
        // A lock can have changed this surface after its last GPU pass. Re-upload before either direct sampling or a
        // feedback snapshot; otherwise title/video/HUD passes sample a stale (often black) target.
        if (!t.depth && LatchCpuWrite(t)) UploadTarget(t, d);
        if (&t == bound_rt_ || &t == bound_ds_) {
            TraceMenuOp("FB", t, bound_rt_ ? bound_rt_->data : 0, uint64_t(stage));
            // OpenGL cannot sample an attachment while it is being rendered to. Snapshot it first, matching Vulkan's
            // feedback image, instead of silently substituting a black dummy and losing glow/water/post-process draws.
            if (!t.feedback) {
                glGenTextures(1, &t.feedback);
                glBindTexture(GL_TEXTURE_2D, t.feedback);
                glTexStorage2D(GL_TEXTURE_2D, 1, t.depth ? kDepthFormat : GL_RGBA8, GLsizei(t.w), GLsizei(t.h));
            }
            glCopyImageSubData(t.tex, GL_TEXTURE_2D, 0, 0, 0, 0, t.feedback, GL_TEXTURE_2D, 0, 0, 0, 0,
                               GLsizei(t.w), GLsizei(t.h), 1);
            if (glGetError() != GL_NO_ERROR) {
                LOG_FIRST_REPORT(8, "gles: feedback copy %ux%u failed; using a dummy", t.w, t.h);
                return false;
            }
            stages.tex[stage] = t.feedback;
            stages.feedback[stage] = true;
        } else {
            stages.tex[stage] = t.tex;
        }
        if (fi.depth) {
            info.shadow = ShadowDepthKind(d.format);
        } else {
            info.flags |= kTexTarget;
            stages.gw[stage] = t.gw;
        }
        return true;
    }
    if (fi.host == Host::None || fi.depth) return false;

    StagePalette palette;
    ReadStagePalette(s, stage, d, palette);
    const uint64_t key = uint64_t(palette.va) << 32 | d.data;
    const uint32_t* colours = palette.va ? palette.colours : nullptr;
    GlTex& tx = textures_[key];
    const bool same = tx.tex && tx.d.width == d.width && tx.d.height == d.height && tx.d.depth == d.depth &&
                      tx.d.levels == d.levels && tx.d.format == d.format && tx.d.cube == d.cube &&
                      tx.d.linear == d.linear && tx.d.pitch == d.pitch;
    if (!same) {
        if (tx.tex) glDeleteTextures(1, &tx.tex);
        tx = GlTex{};
        tx.d = d;
        tx.target = stages.target[stage];
        // Several Android drivers advertise S3TC yet return corrupt/near-black Xbox DXT surfaces through their
        // extension path. Madagascar's title logo is a particularly visible example. Decode BC1/2/3 once on the CPU
        // and upload ordinary RGBA8 everywhere: it is deterministic across Adreno/Mali/PowerVR and cached until the
        // guest actually changes the texture, so it does not add per-frame work.
        tx.decode_bc = IsBc(fi.host);
        tx.compressed = false;
        bool swizzle = false;
        switch (fi.host) {
            case Host::BC1: tx.internal = GL_RGBA8; swizzle = true; break;
            case Host::BC2: tx.internal = GL_RGBA8; swizzle = true; break;
            case Host::BC3: tx.internal = GL_RGBA8; swizzle = true; break;
            case Host::R32F: tx.internal = GL_R32F; tx.unfilterable = !float_linear_; break;
            case Host::R16Unorm:
                tx.internal = norm16_ ? kR16 : GL_R32F;
                tx.r16_as_float = !norm16_;
                tx.unfilterable = !norm16_ && !float_linear_;
                break;
            default: tx.internal = GL_RGBA8; swizzle = true; break;
        }
        tx.pad_w = d.width;
        tx.pad_h = d.height;
        tx.levels = std::max(1u, d.levels);
        // a block compressed level that is not a whole number of blocks is kept as one padded level
        if (IsBc(fi.host) && ((d.width & 3) || (d.height & 3))) {
            tx.pad_w = (d.width + 3) & ~3u;
            tx.pad_h = (d.height + 3) & ~3u;
            tx.levels = 1;
        }
        // GL refuses more levels than the size allows
        const uint32_t largest = std::max({tx.pad_w, tx.pad_h, d.depth});
        uint32_t most = 1;
        while ((largest >> most) > 0) most++;
        tx.levels = std::min(tx.levels, most);
        glGenTextures(1, &tx.tex);
        glBindTexture(tx.target, tx.tex);
        if (tx.target == GL_TEXTURE_3D)
            glTexStorage3D(tx.target, GLsizei(tx.levels), tx.internal, GLsizei(tx.pad_w), GLsizei(tx.pad_h),
                           GLsizei(std::max(1u, d.depth)));
        else
            glTexStorage2D(tx.target, GLsizei(tx.levels), tx.internal, GLsizei(tx.pad_w), GLsizei(tx.pad_h));
        if (swizzle) {
            // the guest's BGRA bytes went in as RGBA: red and blue come back in place when sampled
            glTexParameteri(tx.target, GL_TEXTURE_SWIZZLE_R, GL_BLUE);
            glTexParameteri(tx.target, GL_TEXTURE_SWIZZLE_B, GL_RED);
        }
        if (glGetError() != GL_NO_ERROR) {
            LOG_FIRST_REPORT(8, "gles: texture storage %ux%ux%u, %u levels, format 0x%04X failed", tx.pad_w, tx.pad_h,
                             d.depth, tx.levels, tx.internal);
            glDeleteTextures(1, &tx.tex);
            textures_.erase(key);
            return false;
        }
        tx.sig = ~0ull;
    }
    // Check at least once per presentation, and immediately after a guest lock marks the resource dirty. The latter
    // matters when a movie/HUD texture is updated and consumed again before the next Present.
    const uint64_t epoch = DirtyEpoch(d.data);
    if (tx.frame != presents_ || tx.epoch != epoch) {
        tx.frame = presents_;
        tx.epoch = epoch;
        const uint64_t sig = MemSig(d.data, TotalSize(d));
        if (sig != tx.sig || palette.hash != tx.palette) {
            tx.sig = sig;
            tx.palette = palette.hash;
            UploadTexture(tx, d, fi, static_cast<const uint8_t*>(kernel::HostPtr(d.data)), colours);
        }
    }
    stages.tex[stage] = tx.tex;
    stages.unfilterable[stage] = tx.unfilterable;
    return true;
}

GLuint GlesBackend::Sampler(const State& s, int i, const DrawTextures& stages, bool clamp) {
    const auto& t = s.tss[size_t(i)];
    const uint32_t mag = t[kTssMagFilter], min = t[kTssMinFilter], mip = t[kTssMipFilter];
    auto lin = [](uint32_t f) { return f >= kTexfLinear; };
    const bool shadow = stages.info[i].shadow != 0;
    const bool point = stages.unfilterable[i] && !shadow;  // a float format GL cannot filter here
    struct Key {
        GLint mag, min, wrap[3];
        float min_lod, max_lod, aniso;
        GLint compare, func;
        float border[4];
    } k{};
    k.mag = lin(mag) && !point ? GL_LINEAR : GL_NEAREST;
    const bool lmin = lin(min) && !point;
    const bool lmip = mip == kTexfLinear && !point && !shadow;
    k.min = lmip ? (lmin ? GL_LINEAR_MIPMAP_LINEAR : GL_NEAREST_MIPMAP_LINEAR)
                 : (lmin ? GL_LINEAR_MIPMAP_NEAREST : GL_NEAREST_MIPMAP_NEAREST);
    k.wrap[0] = GLint(Address(clamp && t[kTssAddressU] == kTaddressWrap ? kTaddressClamp : t[kTssAddressU]));
    k.wrap[1] = GLint(Address(clamp && t[kTssAddressV] == kTaddressWrap ? kTaddressClamp : t[kTssAddressV]));
    k.wrap[2] = GLint(Address(t[kTssAddressW]));
    // no mip filter: the level MaxMipLevel names, as on Vulkan
    k.min_lod = float(t[kTssMaxMipLevel]);
    k.max_lod = mip ? 1000.0f : k.min_lod;
    const bool anisotropic = min == kTexfAnisotropic || mag == kTexfAnisotropic;
    k.aniso = anisotropic && anisotropic_ && !shadow && !point
                  ? std::min(float(std::max<uint32_t>(t[kTssMaxAnisotropy], 1)), max_anisotropy_)
                  : 1.0f;
    Color(t[kTssBorderColor], k.border);
    if (shadow) {
        // The console tests texel OP r, while GLES's shadow sampler tests r OP texel. Depth itself is conventional,
        // so swap only the comparison operands (LESS becomes GREATER, etc.), as the Vulkan backend does.
        k.compare = GL_COMPARE_REF_TO_TEXTURE;
        k.func = GLint(ReversedCmp(s.rs[kRsShadowFunc]));
    } else {
        k.compare = GL_NONE;
    }
    const uint64_t key = Hash(&k, sizeof(k));
    auto it = samplers_.find(key);
    if (it != samplers_.end()) return it->second;
    GLuint sm = 0;
    glGenSamplers(1, &sm);
    glSamplerParameteri(sm, GL_TEXTURE_MAG_FILTER, k.mag);
    glSamplerParameteri(sm, GL_TEXTURE_MIN_FILTER, k.min);
    glSamplerParameteri(sm, GL_TEXTURE_WRAP_S, k.wrap[0]);
    glSamplerParameteri(sm, GL_TEXTURE_WRAP_T, k.wrap[1]);
    glSamplerParameteri(sm, GL_TEXTURE_WRAP_R, k.wrap[2]);
    glSamplerParameterf(sm, GL_TEXTURE_MIN_LOD, k.min_lod);
    glSamplerParameterf(sm, GL_TEXTURE_MAX_LOD, k.max_lod);
    glSamplerParameterfv(sm, GL_TEXTURE_BORDER_COLOR, k.border);
    if (anisotropic_) glSamplerParameterf(sm, kMaxAnisotropy, k.aniso);
    glSamplerParameteri(sm, GL_TEXTURE_COMPARE_MODE, k.compare);
    if (shadow) glSamplerParameteri(sm, GL_TEXTURE_COMPARE_FUNC, k.func);
    GL_CHECK("sampler");
    samplers_[key] = sm;
    return sm;
}

// ---- draw -----------------------------------------------------------------------------------------------------------

void GlesBackend::ApplyState(const State& s, const Assembled& a, bool has_rt, bool has_ds) {
    // blending and the colour mask
    if (has_rt && SimpleState(s, kMBlendEnable)) {
        glEnable(GL_BLEND);
        const uint32_t src = SimpleState(s, kMSrcBlend), dst = SimpleState(s, kMDestBlend);
        glBlendFuncSeparate(Blend(src, false), Blend(dst, false), Blend(src, true), Blend(dst, true));
        glBlendEquationSeparate(BlendOp(SimpleState(s, kMBlendOp)), BlendOp(SimpleState(s, kMBlendOp)));
        float bf[4];
        Color(SimpleState(s, kMBlendColor), bf);
        glBlendColor(bf[0], bf[1], bf[2], bf[3]);
    } else {
        glDisable(GL_BLEND);
    }
    const uint32_t cw = SimpleState(s, kMColorWriteEnable);  // console ARGB bytes
    glColorMask((cw >> 16) & 1, (cw >> 8) & 1, cw & 1, (cw >> 24) & 1);

    // depth and stencil
    bool zen = false, sten = false;
    float zslope = 0, zunits = 0;
    if (has_ds) {
        zen = s.rs[kRsZEnable] != 0;
        sten = s.rs[kRsStencilEnable] != 0;
        if (OffsetsPolygons(s, a.topology)) {
            // D3D stores the constant bias in depth-buffer units. GLES accepts a corresponding unit term in addition
            // to the slope term; omitting it causes coplanar decals and character shadows to flicker or disappear.
            constexpr float kDepth24Max = 16777215.0f;
            zslope = Bits(SimpleState(s, kMSlopeScale));
            zunits = Bits(SimpleState(s, kMDepthOffset)) * kDepth24Max / s.zscale;
        }
    }
    if (zen) {
        glEnable(GL_DEPTH_TEST);
        glDepthFunc(Cmp(SimpleState(s, kMZFunc)));
        glDepthMask(SimpleState(s, kMZWriteEnable) ? GL_TRUE : GL_FALSE);
    } else {
        glDisable(GL_DEPTH_TEST);
    }
    if (sten) {
        glEnable(GL_STENCIL_TEST);
        glStencilFunc(Cmp(SimpleState(s, kMStencilFunc)), GLint(SimpleState(s, kMStencilRef) & 0xFF),
                      SimpleState(s, kMStencilMask) & 0xFF);
        glStencilMask(SimpleState(s, kMStencilWriteMask) & 0xFF);
        glStencilOp(StencilOp(s.rs[kRsStencilFail]), StencilOp(SimpleState(s, kMStencilZFail)),
                    StencilOp(SimpleState(s, kMStencilPass)));
    } else {
        glDisable(GL_STENCIL_TEST);
    }
    if (zslope != 0 || zunits != 0) {
        glEnable(GL_POLYGON_OFFSET_FILL);
        glPolygonOffset(zslope, zunits);
    } else {
        glDisable(GL_POLYGON_OFFSET_FILL);
    }

    // Culling is defined after the viewport transform. The vertex shader flips Y so GL's framebuffer coordinates are
    // exactly the console's x-right/y-down coordinates (row zero is the picture's top in this backend). Its winding is
    // therefore NOT mirrored here: D3DCULL_CW discards clockwise polygons and leaves counter-clockwise ones front,
    // exactly like Vulkan's negative-height viewport path. Reversing this culled Madagascar's bright logo faces and
    // one-sided level floors, leaving their dark backs or the clear colour visible.
    const uint32_t cull = s.rs[kRsCullMode];
    if (cull != 0 && a.topology == Topology::Triangles) {
        glEnable(GL_CULL_FACE);
        glCullFace(GL_BACK);
    } else {
        glDisable(GL_CULL_FACE);
    }
    glFrontFace(cull == kCullCw ? GL_CCW : GL_CW);
    if (s.rs[kRsFillMode] == kFillWireframe) LOG_FIRST(1, "gles: wireframe is drawn solid (ES has no polygon mode)");
}

// Temporary capture of the target mutation sequence. The screenshots show selection backgrounds persisting after
// navigation, so record the CPU uploads, clears, copies, feedback snapshots and pretransformed UI writes—not another
// guessed shader change. The address/sequence makes GLES and Vulkan traces directly comparable.
void GlesBackend::TraceMenuOp(const char* op, const GlTarget& target, uint32_t other, uint64_t detail) const {
    if (target.gw != 640 || target.gh != 480 || menu_trace_ >= 768) return;
    LOGR("menu-flow gles: %03u %s dst %08X kind%u src %08X x %llX", menu_trace_++, op, target.data, uint32_t(target.depth), other,
         (unsigned long long)detail);
}

// The green selection source is clipped by a depth/stencil target. Earlier records only covered colour-target draws,
// which hid the mask-writing pass and made the two backends' otherwise equivalent depth clears look different. Record
// either 640x480 attachment and the exact depth/stencil state for the pretransformed menu primitives.
void GlesBackend::TraceMenuDraw(const State& s, const Assembled& a, const DrawShaders&, const DrawTextures& stages,
                                const PixelKey& pk, bool skipped) const {
    const GlTarget* out = bound_rt_ ? bound_rt_ : bound_ds_;
    if (!out || out->gw != 640 || out->gh != 480 || !a.pretransformed || menu_trace_ >= 768) return;
    uint32_t tex[2] = {};
    for (int i = 0; i < 2; i++) {
        TextureDesc d;
        if (s.textures[size_t(i)] && Describe(s.textures[size_t(i)], d)) tex[i] = d.data;
    }
    const uint32_t vertices = a.index_count ? a.index_count : a.draw_count;
    const uint64_t vb = a.buffer_count && a.buffers[0].src ? Hash(a.buffers[0].src, a.buffers[0].bytes) : 0;
    const uint64_t vsc = Hash(s.vsc.data(), sizeof(s.vsc));
    const uint64_t state = Hash(s.simple.data(), sizeof(s.simple));
    LOGR("menu-flow gles: %03u DR dst %08X kind%u rt %08X ds %08X n%u v%llX c%llX q%llX pk%llX skip%u "
         "blend%u %X/%X mask%X alpha%u %X/%u z%u %X/%u st%u %X/%X/%X t0 %08X f%X rt%u fb%u t1 %08X f%X rt%u fb%u "
         "vp %u,%u %u,%u",
         menu_trace_++, out->data, uint32_t(out->depth), bound_rt_ ? bound_rt_->data : 0, bound_ds_ ? bound_ds_->data : 0, vertices,
         (unsigned long long)vb, (unsigned long long)vsc, (unsigned long long)state, (unsigned long long)Hash(&pk, sizeof(pk)), skipped,
         SimpleState(s, kMBlendEnable), SimpleState(s, kMSrcBlend), SimpleState(s, kMDestBlend),
         SimpleState(s, kMColorWriteEnable), SimpleState(s, kMAlphaTestEnable), SimpleState(s, kMAlphaFunc),
         SimpleState(s, kMAlphaRef), s.rs[kRsZEnable], SimpleState(s, kMZFunc), SimpleState(s, kMZWriteEnable),
         s.rs[kRsStencilEnable], SimpleState(s, kMStencilFunc), SimpleState(s, kMStencilMask), SimpleState(s, kMStencilWriteMask),
         tex[0], pk.tex[0].flags, stages.gw[0], stages.feedback[0], tex[1], pk.tex[1].flags, stages.gw[1],
         stages.feedback[1], s.viewport.x, s.viewport.y, s.viewport.w, s.viewport.h);
}

// An undersized colour target additively composited over the full game frame is the unstable Android glow path: on
// affected levels it turns into a soft-focus copy of the whole world. Omit precisely that signature on GLES, matching
// Vulkan. Ordinary smaller targets (minimaps, UI, reflections) do not satisfy the full-frame destination and additive
// blend signature, so they are never filtered out.
bool GlesBackend::GlowComposite(const State& s, const DrawTextures& stages) const {
    constexpr uint32_t kBlendOne = 1;
    if (!bound_rt_ || bound_rt_->gw < guest_w_ || !SimpleState(s, kMBlendEnable) ||
        SimpleState(s, kMDestBlend) != kBlendOne)
        return false;
    for (int i = 0; i < 4; i++) {
        if (!stages.gw[i] || stages.gw[i] * 2 > bound_rt_->gw) continue;
        LOG_FIRST_REPORT(16, "gles: skips undersized additive post-process %u wide onto %u wide, src blend %u",
                         stages.gw[i], bound_rt_->gw, SimpleState(s, kMSrcBlend));
        return true;
    }
    return false;
}

void GlesBackend::Draw(const State& s, uint32_t prim, uint32_t start, uint32_t count, const uint8_t* indices) {
    if (!MakeCurrent()) return;
    PerfTimer draw_timer(perf_.draw_ms);
    perf_.draws++;
    if (DepthCopy(s)) return;
    Assembled& a = asm_;
    if (!Assemble(s, prim, start, count, indices, a)) return;

    GlTarget* rt = EnsureTarget(s.rt, false);
    GlTarget* ds = s.rs[kRsZEnable] || s.rs[kRsStencilEnable] ? EnsureTarget(s.zs, true) : nullptr;
    if (rt && ds && (rt->w != ds->w || rt->h != ds->h)) ds = nullptr;
    if (!rt && !ds) return;
    // CPU writes to a colour target must land before this draw, not after it. This is used by title/menu/video paths
    // and is why a target needs more than a GPU-only texture cache.
    if (rt && LatchCpuWrite(*rt)) {
        TextureDesc d;
        if (DescribeSurface(s.rt, d)) UploadTarget(*rt, d);
    }
    bound_rt_ = rt;
    bound_ds_ = ds;

    // shaders
    DrawShaders sh;
    static_cast<DrawKind&>(sh) = ClassifyDraw(s, a, count);
    sh.vkey = VertexKey(s, a, sh);
    // the HLSL is only written for a shader this key has not made before: it is kilobytes of text per draw otherwise
    auto vit = shader_keys_.find(sh.vkey);
    if (vit != shader_keys_.end()) {
        sh.vs = vit->second.shader;
        sh.vh = vit->second.hash;
    } else {
        sh.vs = Shader(VertexHlsl(s, a, sh), spirv::Stage::Vertex, sh.vh);
        shader_keys_[sh.vkey] = {sh.vs, sh.vh};
    }

    // stage textures, then the pixel shader made for them
    DrawTextures stages;
    {
        PerfTimer bind_timer(perf_.bind_ms);
        for (int i = 0; i < 4; i++) BindTexture(s, i, stages);
    }
    const bool skip_glow = GlowComposite(s, stages);
    PixelKey pk = MakePixelKey(s, stages.info);
    pk.quad = sh.quad;
    TraceMenuDraw(s, a, sh, stages, pk, skip_glow);
    if (skip_glow) return;
    sh.pkey = Hash(&pk, sizeof(pk));
    auto pit = shader_keys_.find(sh.pkey ^ kPixelKeySalt);  // pixel keys share the map, the salt keeps them apart
    if (pit != shader_keys_.end()) {
        sh.ps = pit->second.shader;
        sh.ph = pit->second.hash;
    } else {
        sh.ps = Shader(PixelHlsl(pk), spirv::Stage::Pixel, sh.ph);
        shader_keys_[sh.pkey ^ kPixelKeySalt] = {sh.ps, sh.ph};
    }
    if (!sh.vs || !sh.ps) return;
    const GLuint program = Program(sh.vh, sh.ph, sh.vs, sh.ps);
    if (!program) return;

    // the rings: a frame that filled them waits for the GPU and starts them over
    size_t vertex_bytes = 0;
    for (uint32_t i = 0; i < a.buffer_count; i++) vertex_bytes += a.buffers[i].bytes + 16;
    const size_t index_bytes = a.index_count * (a.index16 ? 2 : 4);
    if (!vertices_.Fits(vertex_bytes) || !indices_.Fits(index_bytes + 4) ||
        !uniforms_.Fits(sizeof(s.vsc) + sizeof(DrawConstants) + 2 * size_t(ubo_align_)))
        WaitAll();

    // constants, each uploaded again only when it changed since the last draw
    GuestExtent size;
    SurfaceSize(rt ? s.rt : s.zs, size.w, size.h);
    DrawConstants c{};
    FillDrawConstants(s, sh, a.topology, size, 0.5f * (sx_ + sy_), c);
    static_assert(sizeof(s.vsc) == sizeof(last_vsc_), "vertex constants: 192 float4");
    if (last_vsc_at_ == ~size_t(0) || std::memcmp(last_vsc_.data(), s.vsc.data(), sizeof(last_vsc_)) != 0) {
        std::memcpy(last_vsc_.data(), s.vsc.data(), sizeof(last_vsc_));
        last_vsc_at_ = uniforms_.Put(s.vsc.data(), sizeof(s.vsc));
    }
    if (last_dc_at_ == ~size_t(0) || std::memcmp(&last_dc_, &c, sizeof(c)) != 0) {
        last_dc_ = c;
        last_dc_at_ = uniforms_.Put(&c, sizeof(c));
    }

    // geometry: a buffer with BGRA colours has their bytes swapped to RGBA (ES has no BGRA vertex format)
    std::array<size_t, 16> vb_at{};
    for (uint32_t i = 0; i < a.buffer_count; i++) {
        const VertexBuffer& b = a.buffers[i];
        const uint8_t* src = b.src;
        bool swap = false;
        for (int r = 0; r < 16; r++)
            if (((a.regs >> r) & 1) && a.elements[size_t(r)].buffer == i && VertexFormat(a.elements[size_t(r)].format).bgra)
                swap = true;
        if (swap && b.stride) {
            staging_.assign(b.src, b.src + b.bytes);
            for (int r = 0; r < 16; r++) {
                const VertexElement& e = a.elements[size_t(r)];
                if (!((a.regs >> r) & 1) || e.buffer != i || !VertexFormat(e.format).bgra) continue;
                for (size_t at = e.offset; at + 4 <= staging_.size(); at += b.stride) std::swap(staging_[at], staging_[at + 2]);
            }
            src = staging_.data();
        }
        vb_at[i] = vertices_.Put(src, b.bytes);
    }
    size_t ib_at = 0;
    if (a.index_count) ib_at = indices_.Put(a.index_src, index_bytes);

    // record
    if (!BindFramebuffer(rt, ds)) return;
    glUseProgram(program);
    const GLsizei W = GLsizei(rt ? rt->w : ds->w), H = GLsizei(rt ? rt->h : ds->h);
    glViewport(0, 0, W, H);  // the guest viewport is in the shader
    int32_t x0 = int32_t(s.viewport.x), y0 = int32_t(s.viewport.y);
    int32_t x1 = int32_t(s.viewport.x + s.viewport.w), y1 = int32_t(s.viewport.y + s.viewport.h);
    if (s.scissor_count) {
        x0 = std::max(x0, int32_t(s.scissors[0]));
        y0 = std::max(y0, int32_t(s.scissors[1]));
        x1 = std::min(x1, int32_t(s.scissors[2]));
        y1 = std::min(y1, int32_t(s.scissors[3]));
    }
    {
        const GlTarget* tg = rt ? rt : ds;  // the rect is in console pixels, the target in host pixels
        const float kx = float(tg->w) / float(tg->gw), ky = float(tg->h) / float(tg->gh);
        x0 = int32_t(x0 * kx);
        y0 = int32_t(y0 * ky);
        x1 = int32_t(std::lround(x1 * kx));
        y1 = int32_t(std::lround(y1 * ky));
    }
    x0 = std::clamp(x0, 0, int32_t(W));
    y0 = std::clamp(y0, 0, int32_t(H));
    x1 = std::clamp(x1, x0, int32_t(W));
    y1 = std::clamp(y1, y0, int32_t(H));
    SetScissor(true);
    glScissor(x0, y0, x1 - x0, y1 - y0);  // rows top first: the console's y is the row
    ApplyState(s, a, rt != nullptr, ds != nullptr);

    glBindBufferRange(GL_UNIFORM_BUFFER, 0, uniforms_.buffer(), GLintptr(last_vsc_at_), sizeof(s.vsc));
    glBindBufferRange(GL_UNIFORM_BUFFER, 1, uniforms_.buffer(), GLintptr(last_dc_at_), sizeof(DrawConstants));
    // Match Vulkan's edge policy for the menu's unit-coordinate depth-mask composite. The sampler itself remains
    // title-controlled for all other geometry, including UVs that intentionally tile.
    const bool clamp_unit_quad = AnyStageWraps(s) && UnitTexcoords(a);
    for (int i = 0; i < 4; i++) {
        glActiveTexture(GL_TEXTURE0 + GLenum(i));
        glBindTexture(stages.target[i], stages.tex[i]);
        glBindSampler(GLuint(i), Sampler(s, i, stages, clamp_unit_quad));
    }

    glBindBuffer(GL_ARRAY_BUFFER, vertices_.buffer());
    uint16_t enabled = 0;
    for (int r = 0; r < 16; r++) {
        if (!((a.regs >> r) & 1)) continue;
        const VertexElement& e = a.elements[size_t(r)];
        const AttribFormat f = VertexFormat(e.format);
        const GLsizei stride = GLsizei(a.buffers[e.buffer].stride);
        const void* at = reinterpret_cast<const void*>(vb_at[e.buffer] + e.offset);
        if (f.integer) glVertexAttribIPointer(GLuint(r), f.size, f.type, stride, at);
        else glVertexAttribPointer(GLuint(r), f.size, f.type, f.normalized ? GL_TRUE : GL_FALSE, stride, at);
        enabled |= uint16_t(1u << r);
    }
    for (int r = 0; r < 16; r++) {
        const uint16_t bit = uint16_t(1u << r);
        if ((enabled & bit) && !(enabled_attribs_ & bit)) glEnableVertexAttribArray(GLuint(r));
        if (!(enabled & bit) && (enabled_attribs_ & bit)) glDisableVertexAttribArray(GLuint(r));
    }
    enabled_attribs_ = enabled;

    const GLenum mode = a.topology == Topology::Points ? GL_POINTS
                        : a.topology == Topology::Lines ? (a.strip ? GL_LINE_STRIP : GL_LINES)
                                                        : (a.strip ? GL_TRIANGLE_STRIP : GL_TRIANGLES);
    // GLES raster points are emitted by the vertex shader's gl_PointSize path. Unlike desktop GL, GLES exposes no
    // glPointSize state setter, so keep the primitive rather than dropping all point-list particles/effects.
    if (a.index_count) {
        glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, indices_.buffer());
        glDrawElementsBaseVertex(mode, GLsizei(a.index_count), a.index16 ? GL_UNSIGNED_SHORT : GL_UNSIGNED_INT,
                                 reinterpret_cast<const void*>(ib_at), a.base_vertex);
    } else {
        glDrawArrays(mode, 0, GLsizei(a.draw_count));
    }
    if (rt) rt->drawn = true;
    if (ds) ds->drawn = true;
    GL_CHECK("draw");
}

// ---- clear, copy, present -------------------------------------------------------------------------------------------

void GlesBackend::Clear(const State& s, uint32_t count, const uint8_t* rects, uint32_t flags, uint32_t color, float z,
                        uint32_t stencil) {
    if (!MakeCurrent()) return;
    GlTarget* rt = (flags & kClearTarget) ? EnsureTarget(s.rt, false) : nullptr;
    GlTarget* ds = (flags & (kClearZ | kClearStencil)) ? EnsureTarget(s.zs, true) : nullptr;
    if (!rt && !ds) return;
    if (rt) TraceMenuOp("CL", *rt, flags, color);
    if (ds) TraceMenuOp("CL", *ds, flags, color);
    if (rt && LatchCpuWrite(*rt)) {
        TextureDesc d;
        if (DescribeSurface(s.rt, d)) UploadTarget(*rt, d);
    }
    const GlTarget* any = rt ? rt : ds;
    const float kx = float(any->w) / float(any->gw), ky = float(any->h) / float(any->gh);  // console pixels to host
    struct Box {
        GLint x, y;
        GLsizei w, h;
    };
    std::vector<Box> boxes;
    auto add = [&](float l, float t, float r, float b) {
        const int32_t x0 = std::clamp(int32_t(l * kx), 0, int32_t(any->w)), y0 = std::clamp(int32_t(t * ky), 0, int32_t(any->h));
        const int32_t x1 = std::clamp(int32_t(std::lround(r * kx)), x0, int32_t(any->w));
        const int32_t y1 = std::clamp(int32_t(std::lround(b * ky)), y0, int32_t(any->h));
        boxes.push_back({x0, y0, x1 - x0, y1 - y0});
    };
    if (count && rects) {
        for (uint32_t i = 0; i < count; i++) {
            int32_t r[4];
            std::memcpy(r, rects + size_t(i) * sizeof(r), sizeof(r));
            add(float(r[0]), float(r[1]), float(r[2]), float(r[3]));
        }
    } else {
        const auto& v = s.viewport;
        add(float(v.x), float(v.y), float(v.x + v.w), float(v.y + v.h));
    }
    float rgba[4];
    Color(color, rgba);
    const float depth = std::clamp(z, 0.0f, 1.0f);
    // D3DCLEAR_TARGET_R/G/B/A are bits 4 to 7
    const GLboolean r = (flags >> 4) & 1, g = (flags >> 5) & 1, b = (flags >> 6) & 1, al = (flags >> 7) & 1;
    auto clear_into = [&](GlTarget* c, GlTarget* d) {
        if (!BindFramebuffer(c, d)) return;
        SetScissor(true);
        if (c) glColorMask(r, g, b, al);
        if (d) {
            glDepthMask(GL_TRUE);
            glStencilMask(0xFF);
        }
        for (const Box& bx : boxes) {
            glScissor(bx.x, bx.y, bx.w, bx.h);
            if (c) glClearBufferfv(GL_COLOR, 0, rgba);
            if (d) {
                if ((flags & kClearZ) && (flags & kClearStencil)) glClearBufferfi(GL_DEPTH_STENCIL, 0, depth, GLint(stencil & 0xFF));
                else if (flags & kClearZ) glClearBufferfv(GL_DEPTH, 0, &depth);
                else {
                    const GLint st = GLint(stencil & 0xFF);
                    glClearBufferiv(GL_STENCIL, 0, &st);
                }
            }
        }
    };
    if (rt && ds && rt->w == ds->w && rt->h == ds->h) {
        clear_into(rt, ds);
    } else {
        if (rt) clear_into(rt, nullptr);
        if (ds) clear_into(nullptr, ds);
    }
    if (rt) rt->drawn = true;
    if (ds) ds->drawn = true;
    GL_CHECK("clear");
}

void GlesBackend::Copy(const Surface& src, const Surface& dst, uint32_t count, uint32_t src_rects, uint32_t dst_points) {
    if (!MakeCurrent()) return;
    const bool depth = Format(src.format).depth;
    // A surface can exist solely in guest memory. Creating an empty GLES target for it turns CopyRects into a black
    // GPU-to-GPU copy; keep the memory path until the source has actually been rendered.
    GlTarget* st = FindTarget(src, depth);
    if (!st || !st->drawn) {
        if (!CopySurfaceMemory(src, dst, count, src_rects, dst_points)) {
            LOG_FIRST(8, "gles: CopyRects %08X to %08X skipped", src.data, dst.data);
            return;
        }
        if (!depth) {
            if (GlTarget* dt = FindTarget(dst, false)) {
                TextureDesc d;
                if (DescribeSurface(dst, d) && LatchCpuWrite(*dt)) UploadTarget(*dt, d);
            }
        }
        return;
    }
    GlTarget* dt = EnsureTarget(dst, depth);
    st = FindTarget(src, depth);  // EnsureTarget may have replaced a same-address target
    if (!st || !dt || st == dt) return;
    TraceMenuOp("CP", *dt, st->data, uint64_t(count) << 32 | uint64_t(src_rects != 0) << 1 | (dst_points != 0));
    const uint32_t n = count ? count : 1;
    for (uint32_t i = 0; i < n; i++) {
        int32_t l = 0, t = 0, r = int32_t(st->gw), b = int32_t(st->gh), dx = 0, dy = 0;  // console pixels
        if (count && src_rects) {
            const uint32_t at = src_rects + i * 16;
            l = int32_t(kernel::R32(at));
            t = int32_t(kernel::R32(at + 4));
            r = int32_t(kernel::R32(at + 8));
            b = int32_t(kernel::R32(at + 12));
            dx = l;
            dy = t;
            if (dst_points) {
                dx = int32_t(kernel::R32(dst_points + i * 8));
                dy = int32_t(kernel::R32(dst_points + i * 8 + 4));
            }
        }
        const float skx = float(st->w) / float(st->gw), sky = float(st->h) / float(st->gh);
        const float dkx = float(dt->w) / float(dt->gw), dky = float(dt->h) / float(dt->gh);
        l = std::clamp(int32_t(l * skx), 0, int32_t(st->w));
        t = std::clamp(int32_t(t * sky), 0, int32_t(st->h));
        r = std::clamp(int32_t(std::lround(r * skx)), l, int32_t(st->w));
        b = std::clamp(int32_t(std::lround(b * sky)), t, int32_t(st->h));
        dx = std::clamp(int32_t(dx * dkx), 0, int32_t(dt->w));
        dy = std::clamp(int32_t(dy * dky), 0, int32_t(dt->h));
        const int32_t cw = std::min(r - l, int32_t(dt->w) - dx), ch = std::min(b - t, int32_t(dt->h) - dy);
        if (cw <= 0 || ch <= 0) continue;
        // Both targets hold their rows top first, so the console's rectangles map without a Y inversion.
        glCopyImageSubData(st->tex, GL_TEXTURE_2D, 0, l, t, 0, dt->tex, GL_TEXTURE_2D, 0, dx, dy, 0, cw, ch, 1);
    }
    dt->drawn = true;
    GL_CHECK("copy");
}

// The render scale: a change remakes the targets at the new size; the title draws them again
void GlesBackend::ApplyScale() {
    float nx, ny;
    const uint32_t w = surf_w_ > 0 ? uint32_t(surf_w_) : guest_w_, h = surf_h_ > 0 ? uint32_t(surf_h_) : guest_h_;
    RenderScale(w, h, guest_w_, guest_h_, nx, ny);
    if (std::fabs(nx - sx_) < 1e-3f && std::fabs(ny - sy_) < 1e-3f) return;
    LOGI("gles: resolution %u%%: %.0fx%.0f for the %ux%u frame", GetResolutionPercent(), nx * guest_w_, ny * guest_h_,
         guest_w_, guest_h_);
    bound_rt_ = bound_ds_ = nullptr;
    for (auto& entry : targets_) ReleaseTarget(entry.second);
    targets_.clear();
    sx_ = nx;
    sy_ = ny;
}

void GlesBackend::Present(const Surface& front) {
    if (!MakeCurrent()) return;
    GlTarget* t = EnsureTarget(front, false);
    if (t && LatchCpuWrite(*t)) {
        TextureDesc d;
        if (DescribeSurface(front, d)) UploadTarget(*t, d);
    }
    if (surface_ == EGL_NO_SURFACE) {
        // the app is in the background: the frame is skipped (at a calm pace, the game is not visible) until the
        // activity has a new window, then a surface is made from it
        std::this_thread::sleep_for(std::chrono::milliseconds(30));
        ANativeWindow* w = CurrentAndroidWindow();
        if (w && CreateWindowSurface(w)) {
            LOGI("gles: surface made again, %dx%d", surf_w_, surf_h_);
            MakeCurrent();
        }
        EndFrame();
        presents_++;
        NextFrame();
        return;
    }
    eglQuerySurface(dpy_, surface_, EGL_WIDTH, &surf_w_);
    eglQuerySurface(dpy_, surface_, EGL_HEIGHT, &surf_h_);
    glBindFramebuffer(GL_DRAW_FRAMEBUFFER, 0);
    bound_fbo_ = ~0u;
    SetScissor(false);
    glColorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);
    glClearColor(0, 0, 0, 1);
    glClear(GL_COLOR_BUFFER_BIT);
    if (t) {
        glBindFramebuffer(GL_READ_FRAMEBUFFER, present_fbo_);
        glFramebufferTexture2D(GL_READ_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, t->tex, 0);
        glReadBuffer(GL_COLOR_ATTACHMENT0);
        // the target's first row is the picture's top, the window's first row its bottom: the blit flips
        const PictureRect pic = PictureOnScreen(uint32_t(surf_w_), uint32_t(surf_h_));
        const GLint top = surf_h_ - pic.y, bottom = surf_h_ - pic.y - pic.h;
        // The original picture is sharp. Nearest avoids turning the final ultrawide enlargement into host-added
        // soft blur, while keeping lower render-resolution settings useful on performance-constrained phones.
        glBlitFramebuffer(0, 0, GLint(t->w), GLint(t->h), pic.x, top, pic.x + pic.w, bottom, GL_COLOR_BUFFER_BIT,
                          GL_NEAREST);
        glFramebufferTexture2D(GL_READ_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, 0, 0);
    }
    RenderUi();
    GL_CHECK("present");
    EndFrame();
    bool lost = false;
    {
        PerfTimer timer(perf_.present_ms);
        if (!eglSwapBuffers(dpy_, surface_)) {
            const EGLint e = eglGetError();
            LOGI("gles: eglSwapBuffers failed (0x%X)", e);
            lost = e == EGL_BAD_SURFACE || e == EGL_BAD_NATIVE_WINDOW || e == EGL_CONTEXT_LOST;
        }
    }
    if (lost) LoseSurface();
    presents_++;
    perf_.frames++;
    pacer_.Pace();
    NextFrame();
    ApplyScale();
    LogPerf(perf_, perf_start_);
}

}  // namespace

std::unique_ptr<Backend> CreateGlesBackend() {
    auto backend = std::make_unique<GlesBackend>();
    g_gles = backend.get();
    return backend;
}

void WaitGlesGpuFrame(uint64_t n) {
    if (g_gles) g_gles->WaitGpuFrame(n);
}

}  // namespace gpu

#endif  // __ANDROID__
