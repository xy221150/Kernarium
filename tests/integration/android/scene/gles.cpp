// SPDX-License-Identifier: Apache-2.0
#include "scene.hpp"
#include "shaders.hpp"

#include <EGL/egl.h>
#include <GLES3/gl3.h>

namespace scene {
namespace {

struct GlScene final : Renderer {
    EGLDisplay display = EGL_NO_DISPLAY;
    EGLContext context = EGL_NO_CONTEXT;
    EGLSurface surface = EGL_NO_SURFACE;
    GLint seconds = -1;

    ~GlScene() override {
        if (display != EGL_NO_DISPLAY) {
            eglMakeCurrent(display, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);
            if (surface != EGL_NO_SURFACE)
                eglDestroySurface(display, surface);
            if (context != EGL_NO_CONTEXT)
                eglDestroyContext(display, context);
            eglTerminate(display);
        }
    }

    void setup(ANativeWindow* window) {
        display = eglGetDisplay(EGL_DEFAULT_DISPLAY);
        require(eglInitialize(display, nullptr, nullptr), "EGL initialize");
        const EGLint attributes[] = {EGL_SURFACE_TYPE, EGL_WINDOW_BIT, EGL_RENDERABLE_TYPE,
            EGL_OPENGL_ES3_BIT, EGL_RED_SIZE, 8, EGL_GREEN_SIZE, 8, EGL_BLUE_SIZE, 8, EGL_NONE};
        EGLConfig config{};
        EGLint count = 0;
        require(
            eglChooseConfig(display, attributes, &config, 1, &count) && count == 1, "EGL config");
        const EGLint version[] = {EGL_CONTEXT_CLIENT_VERSION, 3, EGL_NONE};
        context = eglCreateContext(display, config, EGL_NO_CONTEXT, version);
        surface = eglCreateWindowSurface(display, config, window, nullptr);
        require(context && surface && eglMakeCurrent(display, surface, surface, context),
            "EGL surface");
        require(eglSwapInterval(display, 1), "EGL vsync");
        GLuint program = glCreateProgram();
        auto attach = [&](GLenum kind, const char* source) {
            const GLuint shader = glCreateShader(kind);
            glShaderSource(shader, 1, &source, nullptr);
            glCompileShader(shader);
            GLint ok = 0;
            glGetShaderiv(shader, GL_COMPILE_STATUS, &ok);
            require(ok, "GLES shader");
            glAttachShader(program, shader);
            glDeleteShader(shader);
        };
        attach(GL_VERTEX_SHADER, vert_gl);
        attach(GL_FRAGMENT_SHADER, frag_gl);
        glLinkProgram(program);
        GLint linked = 0;
        glGetProgramiv(program, GL_LINK_STATUS, &linked);
        require(linked, "GLES link");
        glUseProgram(program);
        seconds = glGetUniformLocation(program, "seconds");
        GLuint texture;
        glGenTextures(1, &texture);
        glBindTexture(GL_TEXTURE_2D, texture);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
        glTexStorage2D(GL_TEXTURE_2D, 1, GL_RGBA8, side, side);
        require(seconds >= 0 && glGetError() == GL_NO_ERROR, "GLES setup");
    }

    void draw(float time, const Pixels* upload) override {
        if (upload)
            glTexSubImage2D(
                GL_TEXTURE_2D, 0, 0, 0, side, side, GL_RGBA, GL_UNSIGNED_BYTE, upload->data());
        glUniform1f(seconds, time);
        glDrawArraysInstanced(GL_TRIANGLES, 0, 6, instances);
        require(glGetError() == GL_NO_ERROR && eglSwapBuffers(display, surface),
            "GLES draw or present");
    }
};

} // namespace

std::unique_ptr<Renderer> gles(ANativeWindow* window) {
    auto result = std::make_unique<GlScene>();
    result->setup(window);
    return result;
}

} // namespace scene
