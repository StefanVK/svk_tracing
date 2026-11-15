#include "gl_util.hpp"

// Dear ImGui's minimal GL loader (functions are resolved by ImGui_ImplOpenGL3_Init).
#include "imgui_impl_opengl3_loader.h"

#define GLFW_INCLUDE_NONE
#include <GLFW/glfw3.h>

#ifndef GL_FRAMEBUFFER
#define GL_FRAMEBUFFER 0x8D40
#endif
#ifndef GL_COLOR_ATTACHMENT0
#define GL_COLOR_ATTACHMENT0 0x8CE0
#endif
#ifndef GL_FRAMEBUFFER_COMPLETE
#define GL_FRAMEBUFFER_COMPLETE 0x8CD5
#endif
#ifndef GL_PACK_ALIGNMENT
#define GL_PACK_ALIGNMENT 0x0D05
#endif
#ifndef GL_NO_ERROR
#define GL_NO_ERROR 0
#endif
#ifndef GL_RGBA8
#define GL_RGBA8 0x8058
#endif

#if defined(_WIN32)
#define SVKT_GLAPI __stdcall
#else
#define SVKT_GLAPI
#endif

namespace svkt::viewer::gl {

namespace {
using PFN_GenFramebuffers = void(SVKT_GLAPI*)(int, unsigned int*);
using PFN_DeleteFramebuffers = void(SVKT_GLAPI*)(int, const unsigned int*);
using PFN_BindFramebuffer = void(SVKT_GLAPI*)(unsigned int, unsigned int);
using PFN_FramebufferTexture2D = void(SVKT_GLAPI*)(unsigned int, unsigned int, unsigned int, unsigned int, int);
using PFN_CheckFramebufferStatus = unsigned int(SVKT_GLAPI*)(unsigned int);
using PFN_Finish = void(SVKT_GLAPI*)();

PFN_GenFramebuffers p_gen = nullptr;
PFN_DeleteFramebuffers p_del = nullptr;
PFN_BindFramebuffer p_bind = nullptr;
PFN_FramebufferTexture2D p_tex2d = nullptr;
PFN_CheckFramebufferStatus p_check = nullptr;
PFN_Finish p_finish = nullptr;

template <class T>
T load(const char* name) {
    return reinterpret_cast<T>(glfwGetProcAddress(name));
}
}  // namespace

bool load_extra() {
    p_gen = load<PFN_GenFramebuffers>("glGenFramebuffers");
    p_del = load<PFN_DeleteFramebuffers>("glDeleteFramebuffers");
    p_bind = load<PFN_BindFramebuffer>("glBindFramebuffer");
    p_tex2d = load<PFN_FramebufferTexture2D>("glFramebufferTexture2D");
    p_check = load<PFN_CheckFramebufferStatus>("glCheckFramebufferStatus");
    p_finish = load<PFN_Finish>("glFinish");
    return p_gen && p_del && p_bind && p_tex2d && p_check;
}

void finish() {
    if (p_finish) p_finish();
    else glFlush();
}

uint32_t error() { return static_cast<uint32_t>(glGetError()); }

Offscreen::~Offscreen() { destroy(); }

bool Offscreen::create(int w, int h) {
    destroy();
    if (!p_gen || w <= 0 || h <= 0) return false;
    w_ = w;
    h_ = h;
    glGenTextures(1, &tex_);
    glBindTexture(GL_TEXTURE_2D, tex_);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
    glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, w, h, 0, GL_RGBA, GL_UNSIGNED_BYTE, nullptr);
    glBindTexture(GL_TEXTURE_2D, 0);
    p_gen(1, &fbo_);
    p_bind(GL_FRAMEBUFFER, fbo_);
    p_tex2d(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, tex_, 0);
    const bool ok = p_check(GL_FRAMEBUFFER) == GL_FRAMEBUFFER_COMPLETE;
    p_bind(GL_FRAMEBUFFER, 0);
    if (!ok) destroy();
    return ok;
}

void Offscreen::bind() {
    if (fbo_ && p_bind) p_bind(GL_FRAMEBUFFER, fbo_);
}

void Offscreen::unbind() {
    if (p_bind) p_bind(GL_FRAMEBUFFER, 0);
}

bool Offscreen::read_rgba(std::vector<uint8_t>& out) {
    if (!fbo_) return false;
    out.assign(size_t(w_) * size_t(h_) * 4, 0);
    bind();
    glPixelStorei(GL_PACK_ALIGNMENT, 1);
    glReadPixels(0, 0, w_, h_, GL_RGBA, GL_UNSIGNED_BYTE, out.data());
    unbind();
    return glGetError() == GL_NO_ERROR;
}

void Offscreen::destroy() {
    if (fbo_ && p_del) p_del(1, &fbo_);
    if (tex_) glDeleteTextures(1, &tex_);
    fbo_ = tex_ = 0;
}

}  // namespace svkt::viewer::gl
