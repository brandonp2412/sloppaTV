#pragma once

#include "ui_icons.hpp"
#include "player_ambient_bars.hpp"

#include <EGL/egl.h>
#include <GLES3/gl3.h>
#include <android/native_window.h>
#include <jni.h>

#include <array>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

struct Color {
    float r;
    float g;
    float b;
    float a;
};

class Renderer {
public:
    Renderer() = default;
    Renderer(JavaVM* vm, jobject activity);
    ~Renderer();

    bool init(ANativeWindow* window);
    bool detachWindow();
    bool attachWindow(ANativeWindow* window);
    void shutdown();

    [[nodiscard]] bool contextReady() const {
        return display_ != EGL_NO_DISPLAY && context_ != EGL_NO_CONTEXT && config_ != nullptr;
    }

    [[nodiscard]] bool ready() const { return contextReady() && surface_ != EGL_NO_SURFACE; }

    void beginFrame();
    void endFrame();
    void clearScreen(Color color);
    bool queueAmbientSample(float x, float y, float width, float height, AmbientBarColorState::TimePoint captured);

    [[nodiscard]] bool ambientSamplePending() const { return screenSampleFence_ != nullptr; }

    bool pollAmbientSample(AmbientFramePixels& pixels, AmbientBarColorState::TimePoint& captured);
    void setUiTransform(float safeAreaFraction, float textScale);
    void beginClipRect(float x, float y, float w, float h);
    void endClipRect();

    void profileInitial(float x, float y, float width, float height, float scale, std::string_view initial,
                        Color color);
    void icon(ui_icons::Glyph glyph, float x, float y, float size, Color color);
    void rect(float x, float y, float w, float h, Color color);
    void screenRect(float x, float y, float w, float h, Color color);
    void triangle(float x1, float y1, float x2, float y2, float x3, float y3, Color color);
    void roundedRect(float x, float y, float w, float h, float radius, Color color);
    void roundedOutline(float x, float y, float w, float h, float radius, float thickness, Color color);
    void verticalGradient(float x, float y, float w, float h, Color top, Color bottom);
    void horizontalGradient(float x, float y, float w, float h, Color left, Color right);
    void outline(float x, float y, float w, float h, float thickness, Color color);
    void text(float x, float y, float scale, std::string_view value, Color color, float maxWidth = 0.0f);
    void outlinedText(float x, float y, float scale, std::string_view value, Color fill, Color outline,
                      float maxWidth = 0.0f);
    void textCentered(float x, float y, float w, float h, float scale, std::string_view value, Color color);
    void textVerticallyCentered(float x, float y, float h, float scale, std::string_view value, Color color,
                                float maxWidth = 0.0f);
    float textWidth(float scale, std::string_view value) const;
    GLuint createTexture(int width, int height, const uint8_t* rgbaPixels);
    void deleteTexture(GLuint texture);
    void image(GLuint texture, float x, float y, float w, float h, float alpha = 1.0f);
    void imageRegion(GLuint texture, float x, float y, float w, float h, float u0, float v0, float u1, float v1,
                     float alpha = 1.0f);
    void roundedImageRegion(GLuint texture, float x, float y, float w, float h, float radius, float u0, float v0,
                            float u1, float v1, float alpha = 1.0f);
    bool externalImage(GLuint texture, float x, float y, float w, float h, const std::array<float, 16>& transform,
                       float alpha = 1.0f);

    [[nodiscard]] uint64_t generation() const { return generation_; }

    static constexpr float logicalWidth() { return 1920.0f; }

    static constexpr float logicalHeight() { return 1080.0f; }

private:
    struct Vertex {
        float x;
        float y;
        float r;
        float g;
        float b;
        float a;
    };

    struct TextureVertex {
        float x;
        float y;
        float u;
        float v;
        float localX;
        float localY;
    };

    struct PreparedFontAtlas {
        int width = 0;
        int height = 0;
        std::vector<uint8_t> rgba;
        std::array<std::array<int, 4>, 95> inkBounds{};
        std::array<float, 95> advances{};
        bool advancesReady = false;

        [[nodiscard]] bool valid() const {
            return width > 0 && height > 0 &&
                   rgba.size() == static_cast<size_t>(width) * static_cast<size_t>(height) * 4;
        }
    };

    void flush();
    bool ensureExternalProgram();
    bool ensureScreenSampleTarget();
    bool loadFontAtlas();
    bool loadFontOutlineAtlas();
    static PreparedFontAtlas prepareFontAtlas(JavaVM* vm, jobject activity);
    GLuint uploadFontAtlasBitmap(JNIEnv* env, jobject bitmap);
    void imageRegionTint(GLuint texture, float x, float y, float w, float h, float u0, float v0, float u1, float v1,
                         Color tint, float alpha, float radius = 0.0f);
    GLuint compileShader(GLenum type, const char* source);
    void textWithAtlas(GLuint atlasTexture, float x, float y, float scale, std::string_view value, Color color,
                       float maxWidth);
    std::array<uint8_t, 7> glyph(char c) const;

    EGLDisplay display_ = EGL_NO_DISPLAY;
    EGLConfig config_ = nullptr;
    EGLSurface surface_ = EGL_NO_SURFACE;
    EGLContext context_ = EGL_NO_CONTEXT;
    int surfaceWidth_ = 0;
    int surfaceHeight_ = 0;

    GLuint program_ = 0;
    GLuint vao_ = 0;
    GLuint vbo_ = 0;
    GLint resolutionLocation_ = -1;
    GLuint textureProgram_ = 0;
    GLuint textureVao_ = 0;
    GLuint textureVbo_ = 0;
    GLint textureResolutionLocation_ = -1;
    GLint textureAlphaLocation_ = -1;
    GLint textureTintLocation_ = -1;
    GLint textureRectSizeLocation_ = -1;
    GLint textureRadiusLocation_ = -1;
    GLuint externalProgram_ = 0;
    GLuint externalVao_ = 0;
    GLuint externalVbo_ = 0;
    GLint externalResolutionLocation_ = -1;
    GLint externalAlphaLocation_ = -1;
    GLint externalTransformLocation_ = -1;
    bool externalProgramFailed_ = false;
    GLuint screenSampleTexture_ = 0;
    GLuint screenSampleFramebuffer_ = 0;
    GLuint screenSamplePbo_ = 0;
    GLsync screenSampleFence_ = nullptr;
    AmbientBarColorState::TimePoint screenSampleCaptured_{};
    GLuint iconTexture_ = 0;
    GLuint fontTexture_ = 0;
    GLuint fontOutlineTexture_ = 0;
    bool fontAtlasAttempted_ = false;
    bool fontOutlineAtlasAttempted_ = false;
    std::array<std::array<int, 4>, 95> fontInkBounds_{};
    std::array<float, 95> fontAdvances_{};
    bool fontAdvancesReady_ = false;
    JavaVM* vm_ = nullptr;
    jobject activity_ = nullptr;
    uint64_t generation_ = 0;
    float uiOffsetX_ = 0.0f;
    float uiOffsetY_ = 0.0f;
    float uiScale_ = 1.0f;
    float textScale_ = 1.0f;
    std::vector<Vertex> vertices_;
    std::vector<TextureVertex> textVertices_;
};
