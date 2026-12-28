#include "opengl_glx_renderer.h"

#include "log.h"

#include <atomic>
#include <cerrno>
#include <cstddef>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fcntl.h>
#include <sys/mman.h>
#include <unistd.h>

#include <GL/gl.h>
#include <GL/glx.h>

namespace overlay {

namespace {

// Matches platform_linux's State naming and the managed FrameMappingName, with
// the POSIX shm prefix. Both sides derive it from pid + generation.
void FormatFrameShmName(char (&buffer)[80], uint32_t gamePid, uint32_t generation) {
    std::snprintf(buffer, sizeof(buffer), "/AvaloniaOverlay.Frame.%u.%u", gamePid, generation);
}

uint32_t SeqLoad(const volatile uint32_t* p) {
    return std::atomic_ref<uint32_t>(*const_cast<uint32_t*>(p)).load(std::memory_order_acquire);
}

// --- modern GL entry points (resolved once for the core-profile path) --------
// gl.h only declares GL 1.1; everything below is GL 2.0+/3.0+ resolved through
// glXGetProcAddress. Constants that gl.h lacks are defined here.
using GLchar = char;
using GLsizeiptr = std::ptrdiff_t;

constexpr GLenum GL_VERTEX_SHADER_ = 0x8B31;
constexpr GLenum GL_FRAGMENT_SHADER_ = 0x8B30;
constexpr GLenum GL_COMPILE_STATUS_ = 0x8B81;
constexpr GLenum GL_LINK_STATUS_ = 0x8B82;
constexpr GLenum GL_ARRAY_BUFFER_ = 0x8892;
constexpr GLenum GL_STATIC_DRAW_ = 0x88E4;
constexpr GLenum GL_TEXTURE0_ = 0x84C0;
constexpr GLenum GL_CURRENT_PROGRAM_ = 0x8B8D;
constexpr GLenum GL_VERTEX_ARRAY_BINDING_ = 0x85B5;
constexpr GLenum GL_ARRAY_BUFFER_BINDING_ = 0x8894;
constexpr GLenum GL_ACTIVE_TEXTURE_ = 0x84E0;
constexpr GLenum GL_CONTEXT_PROFILE_MASK_ = 0x9126;
constexpr GLint  GL_CONTEXT_CORE_PROFILE_BIT_ = 0x1;
constexpr GLenum GL_DRAW_FRAMEBUFFER_ = 0x8CA9;
constexpr GLenum GL_DRAW_FRAMEBUFFER_BINDING_ = 0x8CA6;
constexpr GLenum GL_PIXEL_UNPACK_BUFFER_ = 0x88EC;
constexpr GLenum GL_PIXEL_UNPACK_BUFFER_BINDING_ = 0x88EF;
constexpr GLenum GL_BLEND_SRC_RGB_ = 0x80C9;
constexpr GLenum GL_BLEND_DST_RGB_ = 0x80C8;
constexpr GLenum GL_BLEND_SRC_ALPHA_ = 0x80CB;
constexpr GLenum GL_BLEND_DST_ALPHA_ = 0x80CA;
constexpr GLenum GL_FRAMEBUFFER_SRGB_ = 0x8DB9;
constexpr GLenum GL_CLIP_ORIGIN_ = 0x935C;
constexpr GLenum GL_CLIP_DEPTH_MODE_ = 0x935D;
constexpr GLenum GL_LOWER_LEFT_ = 0x8CA1;
constexpr GLenum GL_NEGATIVE_ONE_TO_ONE_ = 0x935E;

struct GLFns {
    GLuint (*CreateShader)(GLenum) = nullptr;
    void (*ShaderSource)(GLuint, GLsizei, const GLchar* const*, const GLint*) = nullptr;
    void (*CompileShader)(GLuint) = nullptr;
    void (*GetShaderiv)(GLuint, GLenum, GLint*) = nullptr;
    void (*GetShaderInfoLog)(GLuint, GLsizei, GLsizei*, GLchar*) = nullptr;
    GLuint (*CreateProgram)() = nullptr;
    void (*AttachShader)(GLuint, GLuint) = nullptr;
    void (*BindAttribLocation)(GLuint, GLuint, const GLchar*) = nullptr;
    void (*LinkProgram)(GLuint) = nullptr;
    void (*GetProgramiv)(GLuint, GLenum, GLint*) = nullptr;
    void (*DeleteShader)(GLuint) = nullptr;
    void (*DeleteProgram)(GLuint) = nullptr;
    void (*UseProgram)(GLuint) = nullptr;
    GLint (*GetUniformLocation)(GLuint, const GLchar*) = nullptr;
    void (*Uniform1i)(GLint, GLint) = nullptr;
    void (*GenVertexArrays)(GLsizei, GLuint*) = nullptr;
    void (*BindVertexArray)(GLuint) = nullptr;
    void (*DeleteVertexArrays)(GLsizei, const GLuint*) = nullptr;
    void (*GenBuffers)(GLsizei, GLuint*) = nullptr;
    void (*BindBuffer)(GLenum, GLuint) = nullptr;
    void (*BufferData)(GLenum, GLsizeiptr, const void*, GLenum) = nullptr;
    void (*DeleteBuffers)(GLsizei, const GLuint*) = nullptr;
    void (*VertexAttribPointer)(GLuint, GLint, GLenum, GLboolean, GLsizei, const void*) = nullptr;
    void (*EnableVertexAttribArray)(GLuint) = nullptr;
    void (*ActiveTexture)(GLenum) = nullptr;
    void (*BindFramebuffer)(GLenum, GLuint) = nullptr;
    void (*BlendFuncSeparate)(GLenum, GLenum, GLenum, GLenum) = nullptr;
    void (*ClipControl)(GLenum, GLenum) = nullptr;   // GL 4.5 / ARB_clip_control
    bool loaded = false;
};

GLFns g_gl;

template <typename T>
void Load(T& fn, const char* name) {
    fn = reinterpret_cast<T>(glXGetProcAddressARB(reinterpret_cast<const GLubyte*>(name)));
}

bool LoadGLFns() {
    if (g_gl.loaded) return g_gl.CreateProgram != nullptr;
    g_gl.loaded = true;
    Load(g_gl.CreateShader, "glCreateShader");
    Load(g_gl.ShaderSource, "glShaderSource");
    Load(g_gl.CompileShader, "glCompileShader");
    Load(g_gl.GetShaderiv, "glGetShaderiv");
    Load(g_gl.GetShaderInfoLog, "glGetShaderInfoLog");
    Load(g_gl.CreateProgram, "glCreateProgram");
    Load(g_gl.AttachShader, "glAttachShader");
    Load(g_gl.BindAttribLocation, "glBindAttribLocation");
    Load(g_gl.LinkProgram, "glLinkProgram");
    Load(g_gl.GetProgramiv, "glGetProgramiv");
    Load(g_gl.DeleteShader, "glDeleteShader");
    Load(g_gl.DeleteProgram, "glDeleteProgram");
    Load(g_gl.UseProgram, "glUseProgram");
    Load(g_gl.GetUniformLocation, "glGetUniformLocation");
    Load(g_gl.Uniform1i, "glUniform1i");
    Load(g_gl.GenVertexArrays, "glGenVertexArrays");
    Load(g_gl.BindVertexArray, "glBindVertexArray");
    Load(g_gl.DeleteVertexArrays, "glDeleteVertexArrays");
    Load(g_gl.GenBuffers, "glGenBuffers");
    Load(g_gl.BindBuffer, "glBindBuffer");
    Load(g_gl.BufferData, "glBufferData");
    Load(g_gl.DeleteBuffers, "glDeleteBuffers");
    Load(g_gl.VertexAttribPointer, "glVertexAttribPointer");
    Load(g_gl.EnableVertexAttribArray, "glEnableVertexAttribArray");
    Load(g_gl.ActiveTexture, "glActiveTexture");
    Load(g_gl.BindFramebuffer, "glBindFramebuffer");
    Load(g_gl.BlendFuncSeparate, "glBlendFuncSeparate");
    Load(g_gl.ClipControl, "glClipControl");

    bool ok = g_gl.CreateShader && g_gl.CreateProgram && g_gl.GenVertexArrays &&
              g_gl.GenBuffers && g_gl.UseProgram && g_gl.VertexAttribPointer;
    if (!ok) OVERLAY_LOG("core GL entry points unavailable; shader path disabled");
    return ok;
}

const char* kVertexShader =
    "#version 150\n"
    "in vec2 aPos;\n"
    "in vec2 aTex;\n"
    "out vec2 vTex;\n"
    "void main() { vTex = aTex; gl_Position = vec4(aPos, 0.0, 1.0); }\n";

const char* kFragmentShader =
    "#version 150\n"
    "in vec2 vTex;\n"
    "out vec4 frag;\n"
    "uniform sampler2D uTex;\n"
    "void main() { frag = texture(uTex, vTex); }\n";

GLuint CompileShader(GLenum type, const char* src) {
    GLuint sh = g_gl.CreateShader(type);
    g_gl.ShaderSource(sh, 1, &src, nullptr);
    g_gl.CompileShader(sh);
    GLint ok = 0;
    g_gl.GetShaderiv(sh, GL_COMPILE_STATUS_, &ok);
    if (!ok) {
        char log[512];
        g_gl.GetShaderInfoLog(sh, sizeof(log), nullptr, log);
        OVERLAY_LOG("shader compile failed: %s", log);
        g_gl.DeleteShader(sh);
        return 0;
    }
    return sh;
}

// Everything Render changes in the game's context, saved before it uploads or
// draws and put back after, so the game's next frame starts exactly as it left
// off. Framebuffer state matters most: WINE (Proton's fullscreen scaling, and
// wined3d) can still have an offscreen framebuffer bound when it presents, and
// the overlay must go into the window's back buffer, not into that.
struct GlStateBackup {
    GLint drawFramebuffer = 0, unpackBuffer = 0, program = 0, vertexArray = 0, arrayBuffer = 0;
    GLint drawBuffer = 0, activeTexture = 0, texture2d = 0, viewport[4] = {0, 0, 0, 0};
    GLint blendSrcRgb = 0, blendDstRgb = 0, blendSrcAlpha = 0, blendDstAlpha = 0;
    GLint unpackAlignment = 4, unpackRowLength = 0, unpackSkipRows = 0, unpackSkipPixels = 0;
    GLint clipOrigin = GL_LOWER_LEFT_, clipDepthMode = GL_NEGATIVE_ONE_TO_ONE_;
    GLint polygonMode[2] = {GL_FILL, GL_FILL};
    GLboolean colorMask[4] = {GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE};
    GLboolean blend = GL_FALSE, depth = GL_FALSE, scissor = GL_FALSE, cull = GL_FALSE,
              stencil = GL_FALSE, srgb = GL_FALSE;
    bool hasFramebuffers = false;

    void Save() {
        hasFramebuffers = g_gl.BindFramebuffer != nullptr;
        if (hasFramebuffers) {
            glGetIntegerv(GL_DRAW_FRAMEBUFFER_BINDING_, &drawFramebuffer);
            glGetIntegerv(GL_PIXEL_UNPACK_BUFFER_BINDING_, &unpackBuffer);
        }
        glGetIntegerv(GL_DRAW_BUFFER, &drawBuffer);
        // Before anything binds its own: wined3d binds one VAO per context once
        // and never again, so losing it breaks every later draw the game makes.
        glGetIntegerv(GL_CURRENT_PROGRAM_, &program);
        glGetIntegerv(GL_VERTEX_ARRAY_BINDING_, &vertexArray);
        glGetIntegerv(GL_ARRAY_BUFFER_BINDING_, &arrayBuffer);
        if (g_gl.ActiveTexture) glGetIntegerv(GL_ACTIVE_TEXTURE_, &activeTexture);
        if (g_gl.ActiveTexture) g_gl.ActiveTexture(GL_TEXTURE0_);
        glGetIntegerv(GL_TEXTURE_BINDING_2D, &texture2d);
        glGetIntegerv(GL_VIEWPORT, viewport);
        glGetIntegerv(GL_BLEND_SRC_RGB_, &blendSrcRgb);
        glGetIntegerv(GL_BLEND_DST_RGB_, &blendDstRgb);
        glGetIntegerv(GL_BLEND_SRC_ALPHA_, &blendSrcAlpha);
        glGetIntegerv(GL_BLEND_DST_ALPHA_, &blendDstAlpha);
        glGetIntegerv(GL_UNPACK_ALIGNMENT, &unpackAlignment);
        glGetIntegerv(GL_UNPACK_ROW_LENGTH, &unpackRowLength);
        glGetIntegerv(GL_UNPACK_SKIP_ROWS, &unpackSkipRows);
        glGetIntegerv(GL_UNPACK_SKIP_PIXELS, &unpackSkipPixels);
        glGetBooleanv(GL_COLOR_WRITEMASK, colorMask);
        // wined3d sets glClipControl(GL_UPPER_LEFT, ...) on its contexts, which
        // flips window-space Y for everything drawn in them, the overlay included.
        if (g_gl.ClipControl) {
            glGetIntegerv(GL_CLIP_ORIGIN_, &clipOrigin);
            glGetIntegerv(GL_CLIP_DEPTH_MODE_, &clipDepthMode);
        }
        glGetIntegerv(GL_POLYGON_MODE, polygonMode);
        blend = glIsEnabled(GL_BLEND);
        depth = glIsEnabled(GL_DEPTH_TEST);
        scissor = glIsEnabled(GL_SCISSOR_TEST);
        cull = glIsEnabled(GL_CULL_FACE);
        stencil = glIsEnabled(GL_STENCIL_TEST);
        srgb = glIsEnabled(GL_FRAMEBUFFER_SRGB_);
    }

    // Puts the window's back buffer and plain pixel/raster state in place.
    void PrepareForOverlay(int width, int height) {
        if (hasFramebuffers) {
            g_gl.BindFramebuffer(GL_DRAW_FRAMEBUFFER_, 0);
            g_gl.BindBuffer(GL_PIXEL_UNPACK_BUFFER_, 0);
        }
        glDrawBuffer(GL_BACK);
        glViewport(0, 0, width, height);
        glPixelStorei(GL_UNPACK_ALIGNMENT, 4);
        glPixelStorei(GL_UNPACK_ROW_LENGTH, 0);
        glPixelStorei(GL_UNPACK_SKIP_ROWS, 0);
        glPixelStorei(GL_UNPACK_SKIP_PIXELS, 0);
        glColorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);
        if (g_gl.ClipControl) g_gl.ClipControl(GL_LOWER_LEFT_, GL_NEGATIVE_ONE_TO_ONE_);
        glPolygonMode(GL_FRONT_AND_BACK, GL_FILL);
        glDisable(GL_DEPTH_TEST);
        glDisable(GL_SCISSOR_TEST);
        glDisable(GL_CULL_FACE);
        glDisable(GL_STENCIL_TEST);
        glDisable(GL_FRAMEBUFFER_SRGB_);
        glEnable(GL_BLEND);
        glBlendFunc(GL_ONE, GL_ONE_MINUS_SRC_ALPHA);   // premultiplied
    }

    void Restore() {
        auto toggle = [](GLenum cap, GLboolean on) { on ? glEnable(cap) : glDisable(cap); };
        toggle(GL_BLEND, blend);
        toggle(GL_DEPTH_TEST, depth);
        toggle(GL_SCISSOR_TEST, scissor);
        toggle(GL_CULL_FACE, cull);
        toggle(GL_STENCIL_TEST, stencil);
        toggle(GL_FRAMEBUFFER_SRGB_, srgb);
        if (g_gl.BlendFuncSeparate)
            g_gl.BlendFuncSeparate(blendSrcRgb, blendDstRgb, blendSrcAlpha, blendDstAlpha);
        else
            glBlendFunc(blendSrcRgb, blendDstRgb);
        glColorMask(colorMask[0], colorMask[1], colorMask[2], colorMask[3]);
        if (g_gl.ClipControl) g_gl.ClipControl(static_cast<GLenum>(clipOrigin), static_cast<GLenum>(clipDepthMode));
        // Core profiles only accept GL_FRONT_AND_BACK, so one mode for both faces.
        glPolygonMode(GL_FRONT_AND_BACK, static_cast<GLenum>(polygonMode[0]));
        glPixelStorei(GL_UNPACK_ALIGNMENT, unpackAlignment);
        glPixelStorei(GL_UNPACK_ROW_LENGTH, unpackRowLength);
        glPixelStorei(GL_UNPACK_SKIP_ROWS, unpackSkipRows);
        glPixelStorei(GL_UNPACK_SKIP_PIXELS, unpackSkipPixels);
        glViewport(viewport[0], viewport[1], viewport[2], viewport[3]);
        if (g_gl.ActiveTexture) g_gl.ActiveTexture(GL_TEXTURE0_);
        glBindTexture(GL_TEXTURE_2D, static_cast<GLuint>(texture2d));
        if (g_gl.ActiveTexture) g_gl.ActiveTexture(static_cast<GLenum>(activeTexture));
        if (g_gl.BindVertexArray) g_gl.BindVertexArray(static_cast<GLuint>(vertexArray));
        if (g_gl.BindBuffer) g_gl.BindBuffer(GL_ARRAY_BUFFER_, static_cast<GLuint>(arrayBuffer));
        if (g_gl.UseProgram) g_gl.UseProgram(static_cast<GLuint>(program));
        if (hasFramebuffers) {
            g_gl.BindBuffer(GL_PIXEL_UNPACK_BUFFER_, static_cast<GLuint>(unpackBuffer));
            g_gl.BindFramebuffer(GL_DRAW_FRAMEBUFFER_, static_cast<GLuint>(drawFramebuffer));
        }
        // Restore the draw buffer after the framebuffer: it is per-framebuffer state.
        glDrawBuffer(static_cast<GLenum>(drawBuffer));
    }
};

}  // namespace

bool OpenGLGlxRenderer::EnsureFrameMapping(SharedState* state) {
    const uint32_t generation = state->cpuFrameGeneration;
    if (framePixels_ && generation == openedGeneration_) return true;

    ReleaseFrameMapping();

    const uint32_t width = state->texWidth;
    const uint32_t height = state->texHeight;
    if (generation == 0 || width == 0 || height == 0) return false;

    char name[80];
    FormatFrameShmName(name, static_cast<uint32_t>(getpid()), generation);

    int fd = shm_open(name, O_RDONLY, 0600);
    if (fd < 0) return false;   // host may not have created it yet; retry next frame

    const std::size_t bytes = static_cast<std::size_t>(width) * height * 4;
    void* p = mmap(nullptr, bytes, PROT_READ, MAP_SHARED, fd, 0);
    if (p == MAP_FAILED) {
        OVERLAY_LOG_ONCE("mmap frame '%s' failed: %s", name, std::strerror(errno));
        close(fd);
        return false;
    }

    frameFd_ = fd;
    framePixels_ = static_cast<const uint8_t*>(p);
    frameBytes_ = bytes;
    openedGeneration_ = generation;
    texWidth_ = width;
    texHeight_ = height;

    if (stagingBytes_ < bytes) {
        std::free(staging_);
        staging_ = static_cast<uint8_t*>(std::malloc(bytes));
        stagingBytes_ = staging_ ? bytes : 0;
    }

    OVERLAY_LOG("opened cpu frame mapping %ux%u gen %u ('%s')", width, height, generation, name);
    return staging_ != nullptr;
}

void OpenGLGlxRenderer::ReleaseFrameMapping() {
    if (framePixels_) {
        munmap(const_cast<uint8_t*>(framePixels_), frameBytes_);
        framePixels_ = nullptr;
    }
    if (frameFd_ >= 0) {
        close(frameFd_);
        frameFd_ = -1;
    }
    frameBytes_ = 0;
}

bool OpenGLGlxRenderer::ReadFrame(SharedState* state) {
    if (!framePixels_ || !staging_) return false;

    uint32_t s1 = SeqLoad(&state->cpuFrameSeq);
    if (s1 & 1u) return false;                 // host is writing
    std::memcpy(staging_, framePixels_, frameBytes_);
    std::atomic_thread_fence(std::memory_order_acquire);
    uint32_t s2 = SeqLoad(&state->cpuFrameSeq);
    return s1 == s2;
}

void OpenGLGlxRenderer::UploadTexture() {
    if (glTexture_ == 0) {
        glGenTextures(1, &glTexture_);
        glBindTexture(GL_TEXTURE_2D, glTexture_);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
    } else {
        glBindTexture(GL_TEXTURE_2D, glTexture_);
    }
    // Host output is premultiplied BGRA8888; upload as-is.
    glPixelStorei(GL_UNPACK_ALIGNMENT, 4);
    glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, static_cast<GLsizei>(texWidth_),
                 static_cast<GLsizei>(texHeight_), 0, GL_BGRA, GL_UNSIGNED_BYTE, staging_);
}

bool OpenGLGlxRenderer::EnsureShaderPipeline() {
    if (shaderReady_) return true;
    if (shaderFailed_) return false;
    if (!LoadGLFns()) { shaderFailed_ = true; return false; }

    GLuint vs = CompileShader(GL_VERTEX_SHADER_, kVertexShader);
    GLuint fs = CompileShader(GL_FRAGMENT_SHADER_, kFragmentShader);
    if (!vs || !fs) { shaderFailed_ = true; return false; }

    program_ = g_gl.CreateProgram();
    g_gl.AttachShader(program_, vs);
    g_gl.AttachShader(program_, fs);
    g_gl.BindAttribLocation(program_, 0, "aPos");
    g_gl.BindAttribLocation(program_, 1, "aTex");
    g_gl.LinkProgram(program_);
    g_gl.DeleteShader(vs);
    g_gl.DeleteShader(fs);

    GLint linked = 0;
    g_gl.GetProgramiv(program_, GL_LINK_STATUS_, &linked);
    if (!linked) {
        OVERLAY_LOG("shader program link failed");
        shaderFailed_ = true;
        return false;
    }
    uTexLocation_ = g_gl.GetUniformLocation(program_, "uTex");

    // Clip-space quad as a triangle strip; texcoord v flipped so the image's top
    // row (BGRA origin top-left) maps to the top of the screen.
    const float quad[] = {
        -1.0f, -1.0f, 0.0f, 1.0f,
         1.0f, -1.0f, 1.0f, 1.0f,
        -1.0f,  1.0f, 0.0f, 0.0f,
         1.0f,  1.0f, 1.0f, 0.0f,
    };
    g_gl.GenVertexArrays(1, &vao_);
    g_gl.BindVertexArray(vao_);
    g_gl.GenBuffers(1, &vbo_);
    g_gl.BindBuffer(GL_ARRAY_BUFFER_, vbo_);
    g_gl.BufferData(GL_ARRAY_BUFFER_, sizeof(quad), quad, GL_STATIC_DRAW_);
    g_gl.EnableVertexAttribArray(0);
    g_gl.VertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, 4 * sizeof(float), reinterpret_cast<void*>(0));
    g_gl.EnableVertexAttribArray(1);
    g_gl.VertexAttribPointer(1, 2, GL_FLOAT, GL_FALSE, 4 * sizeof(float), reinterpret_cast<void*>(2 * sizeof(float)));
    g_gl.BindVertexArray(0);
    g_gl.BindBuffer(GL_ARRAY_BUFFER_, 0);

    shaderReady_ = true;
    OVERLAY_LOG("core-profile shader pipeline ready");
    return true;
}

void OpenGLGlxRenderer::DrawShader(int /*width*/, int /*height*/) {
    // Render's GlStateBackup saves and restores every binding this changes.
    g_gl.UseProgram(program_);
    g_gl.ActiveTexture(GL_TEXTURE0_);
    glBindTexture(GL_TEXTURE_2D, glTexture_);
    if (uTexLocation_ >= 0) g_gl.Uniform1i(uTexLocation_, 0);
    g_gl.BindVertexArray(vao_);
    glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
}

void OpenGLGlxRenderer::DrawFixedFunction(int width, int height) {
    glPushAttrib(GL_ALL_ATTRIB_BITS);
    glMatrixMode(GL_PROJECTION);
    glPushMatrix();
    glLoadIdentity();
    glMatrixMode(GL_MODELVIEW);
    glPushMatrix();
    glLoadIdentity();

    glViewport(0, 0, width, height);
    glDisable(GL_DEPTH_TEST);
    glDisable(GL_CULL_FACE);
    glDisable(GL_LIGHTING);
    glDepthMask(GL_FALSE);
    glEnable(GL_TEXTURE_2D);
    glBindTexture(GL_TEXTURE_2D, glTexture_);
    glEnable(GL_BLEND);
    glBlendFunc(GL_ONE, GL_ONE_MINUS_SRC_ALPHA);
    glColor4f(1.0f, 1.0f, 1.0f, 1.0f);

    glBegin(GL_QUADS);
    glTexCoord2f(0.0f, 0.0f); glVertex2f(-1.0f,  1.0f);
    glTexCoord2f(0.0f, 1.0f); glVertex2f(-1.0f, -1.0f);
    glTexCoord2f(1.0f, 1.0f); glVertex2f( 1.0f, -1.0f);
    glTexCoord2f(1.0f, 0.0f); glVertex2f( 1.0f,  1.0f);
    glEnd();

    glMatrixMode(GL_PROJECTION);
    glPopMatrix();
    glMatrixMode(GL_MODELVIEW);
    glPopMatrix();
    glPopAttrib();
}

void OpenGLGlxRenderer::Render(SharedState* state, int width, int height) {
    if (width <= 0 || height <= 0) return;
    if (!state->visible) return;

    // A different context means the texture, program and VAO names above mean
    // nothing here (and the old context may be gone): start over in this one
    // and upload the last frame again from staging.
    void* context = reinterpret_cast<void*>(glXGetCurrentContext());
    bool reupload = false;
    if (context != context_) {
        if (context_ != nullptr) {
            OVERLAY_LOG("gl context changed (%p -> %p); rebuilding overlay resources", context_, context);
            ForgetContextObjects();
            reupload = hasContent_;
        }
        context_ = context;
    }

    bool newFrame = EnsureFrameMapping(state) && ReadFrame(state);
    if (newFrame) hasContent_ = true;
    if (!hasContent_) {
        OVERLAY_LOG_ONCE("not drawing: visible=%u hasContent=0", state->visible);
        return;
    }

    // Decide the draw path once from the context profile: core profiles have no
    // fixed-function pipeline, so they take the shader path.
    if (!profileChecked_) {
        profileChecked_ = true;
        LoadGLFns();   // also gives the state backup glBindFramebuffer and friends
        while (glGetError() != GL_NO_ERROR) { /* drain */ }
        GLint mask = 0;
        glGetIntegerv(GL_CONTEXT_PROFILE_MASK_, &mask);
        bool core = glGetError() == GL_NO_ERROR && (mask & GL_CONTEXT_CORE_PROFILE_BIT_);
        useShader_ = core;
        OVERLAY_LOG("gl draw path: %s", core ? "core (shader)" : "compatibility (fixed-function)");
    }

    GlStateBackup backup;
    backup.Save();
    backup.PrepareForOverlay(width, height);

    if (newFrame || reupload || glTexture_ == 0) {
        UploadTexture();
    }

    bool drew = false;
    if (useShader_ && !shaderFailed_ && EnsureShaderPipeline()) {
        DrawShader(width, height);
        drew = true;
    }
    if (!drew) {
        DrawFixedFunction(width, height);
    }

    backup.Restore();
    state->drawCount++;
}

void OpenGLGlxRenderer::ForgetContextObjects() {
    // Not deleted: they belong to the previous context, which is not current
    // and may already be destroyed (taking them with it).
    glTexture_ = 0;
    program_ = vao_ = vbo_ = 0;
    uTexLocation_ = -1;
    shaderReady_ = false;
    shaderFailed_ = false;
    profileChecked_ = false;
}

void OpenGLGlxRenderer::Shutdown() {
    ReleaseFrameMapping();
    if (glTexture_ != 0) {
        glDeleteTextures(1, &glTexture_);
        glTexture_ = 0;
    }
    if (shaderReady_) {
        if (g_gl.DeleteProgram && program_) g_gl.DeleteProgram(program_);
        if (g_gl.DeleteVertexArrays && vao_) g_gl.DeleteVertexArrays(1, &vao_);
        if (g_gl.DeleteBuffers && vbo_) g_gl.DeleteBuffers(1, &vbo_);
        program_ = vao_ = vbo_ = 0;
        shaderReady_ = false;
    }
    std::free(staging_);
    staging_ = nullptr;
    stagingBytes_ = 0;
    hasContent_ = false;
}

} // namespace overlay
