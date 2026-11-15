// SVKT viewer: the few OpenGL entry points the viewer needs beyond Dear ImGui's built-in loader
// (offscreen framebuffer for --screenshot, glFinish for honest frame timing). Loaded through glfwGetProcAddress.
#pragma once

#include <cstdint>
#include <vector>

namespace svkt::viewer::gl {

// Must be called with a current context (after ImGui_ImplOpenGL3_Init). Returns false if FBOs are unavailable.
bool load_extra();
void finish();
uint32_t error();  // glGetError

// RGBA8 colour render target.
class Offscreen {
public:
    ~Offscreen();
    bool create(int w, int h);
    void bind();
    void unbind();
    // Reads the target as RGBA rows, bottom row first (OpenGL order).
    bool read_rgba(std::vector<uint8_t>& out);
    void destroy();
    int width() const { return w_; }
    int height() const { return h_; }

private:
    unsigned int fbo_ = 0, tex_ = 0;
    int w_ = 0, h_ = 0;
};

}  // namespace svkt::viewer::gl
