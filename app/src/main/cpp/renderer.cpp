#include "renderer.hpp"
#include "player_ambient_bars.hpp"
#include "font_ink_bounds.hpp"
#include "ui_icon_atlas.hpp"
#include "renderer_shaders.hpp"
#include "jni_env.hpp"
#include "ui_theme.hpp"
#include "unicode_text.hpp"

#include <android/bitmap.h>
#include <android/log.h>
#include <GLES2/gl2ext.h>

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstring>
#include <future>
#include <limits>
#include <new>
#include <string_view>
#include <vector>

namespace {
constexpr const char* kTag = "sloppaTV/render";

using ScopedEnv = ScopedJniEnv;

bool clearPendingException(JNIEnv* env) {
    if (!env || !env->ExceptionCheck()) return false;
    env->ExceptionClear();
    return true;
}

jclass objectClassChecked(JNIEnv* env, jobject object) {
    if (!env || !object) return nullptr;
    jclass value = env->GetObjectClass(object);
    if (!clearPendingException(env)) return value;
    if (value) env->DeleteLocalRef(value);
    return nullptr;
}

jmethodID methodChecked(JNIEnv* env, jclass clazz, const char* name, const char* signature) {
    if (!env || !clazz || !name || !signature) return nullptr;
    jmethodID value = env->GetMethodID(clazz, name, signature);
    return clearPendingException(env) ? nullptr : value;
}

} // namespace

Renderer::Renderer(JavaVM* vm, jobject activity) : vm_(vm) {
    ScopedEnv scoped(vm_);
    JNIEnv* env = scoped.get();
    if (!env || !activity) return;
    activity_ = env->NewGlobalRef(activity);
    if (clearPendingException(env) || !activity_) {
        if (activity_) env->DeleteGlobalRef(activity_);
        activity_ = nullptr;
    }
}

Renderer::~Renderer() {
    shutdown();
    if (!activity_) return;

    ScopedEnv scoped(vm_);
    JNIEnv* env = scoped.get();
    if (env) env->DeleteGlobalRef(activity_);
    activity_ = nullptr;
}

Renderer::PreparedFontAtlas Renderer::prepareFontAtlas(JavaVM* vm, jobject activity) {
    PreparedFontAtlas prepared;
    if (!vm || !activity) return prepared;
    ScopedEnv scoped(vm);
    JNIEnv* env = scoped.get();
    if (!env) return prepared;

    jclass activityClass = objectClassChecked(env, activity);
    jmethodID createAtlas = methodChecked(env, activityClass, "createFontAtlas", "()Landroid/graphics/Bitmap;");
    jmethodID createAdvances = methodChecked(env, activityClass, "createFontAdvances", "()[F");

    jobject bitmap = createAtlas ? env->CallObjectMethod(activity, createAtlas) : nullptr;
    if (clearPendingException(env)) {
        if (bitmap) env->DeleteLocalRef(bitmap);
        bitmap = nullptr;
    }

    jfloatArray advances =
        createAdvances ? static_cast<jfloatArray>(env->CallObjectMethod(activity, createAdvances)) : nullptr;
    if (clearPendingException(env)) {
        if (advances) env->DeleteLocalRef(advances);
        advances = nullptr;
    }
    if (advances) {
        const jsize length = env->GetArrayLength(advances);
        if (!clearPendingException(env) && length >= static_cast<jsize>(prepared.advances.size())) {
            env->GetFloatArrayRegion(advances, 0, static_cast<jsize>(prepared.advances.size()),
                                     prepared.advances.data());
            prepared.advancesReady = !clearPendingException(env);
        }
    }
    if (advances) env->DeleteLocalRef(advances);

    if (bitmap) {
        AndroidBitmapInfo info{};
        void* pixels = nullptr;
        const bool locked = AndroidBitmap_getInfo(env, bitmap, &info) == ANDROID_BITMAP_RESULT_SUCCESS &&
                            info.width > 0 && info.height > 0 && info.format == ANDROID_BITMAP_FORMAT_RGBA_8888 &&
                            AndroidBitmap_lockPixels(env, bitmap, &pixels) == ANDROID_BITMAP_RESULT_SUCCESS && pixels;
        if (locked) {
            const size_t width = static_cast<size_t>(info.width);
            const size_t height = static_cast<size_t>(info.height);
            const bool widthFits = info.width <= static_cast<uint32_t>(std::numeric_limits<int>::max()) &&
                                   width <= std::numeric_limits<size_t>::max() / 4;
            const size_t rowBytes = widthFits ? width * 4 : 0;
            const bool layoutFits =
                widthFits && info.height <= static_cast<uint32_t>(std::numeric_limits<int>::max()) &&
                rowBytes <= static_cast<size_t>(info.stride) && height <= std::numeric_limits<size_t>::max() / rowBytes;
            if (layoutFits) {
                const size_t rgbaBytes = rowBytes * height;
                try {
                    if (rgbaBytes <= prepared.rgba.max_size()) prepared.rgba.resize(rgbaBytes);
                } catch (const std::bad_alloc&) {
                    prepared.rgba.clear();
                }
                if (prepared.rgba.size() == rgbaBytes) {
                    prepared.width = static_cast<int>(info.width);
                    prepared.height = static_cast<int>(info.height);
                    for (uint32_t row = 0; row < info.height; ++row) {
                        std::memcpy(prepared.rgba.data() + static_cast<size_t>(row) * rowBytes,
                                    static_cast<const uint8_t*>(pixels) + static_cast<size_t>(row) * info.stride,
                                    rowBytes);
                    }
                }
            }
            AndroidBitmap_unlockPixels(env, bitmap);
            for (size_t pixel = 0; pixel + 3 < prepared.rgba.size(); pixel += 4) {
                if (prepared.rgba[pixel + 3] != 0) {
                    prepared.rgba[pixel] = 255;
                    prepared.rgba[pixel + 1] = 255;
                    prepared.rgba[pixel + 2] = 255;
                }
            }
        }
        env->DeleteLocalRef(bitmap);
    }
    if (activityClass) env->DeleteLocalRef(activityClass);
    prepared.inkBounds = fontInkBounds(prepared.rgba, prepared.width, prepared.height);
    return prepared;
}

GLuint Renderer::compileShader(GLenum type, const char* source) {
    GLuint shader = glCreateShader(type);
    glShaderSource(shader, 1, &source, nullptr);
    glCompileShader(shader);
    GLint ok = GL_FALSE;
    glGetShaderiv(shader, GL_COMPILE_STATUS, &ok);
    if (ok != GL_TRUE) {
        char buffer[1024]{};
        glGetShaderInfoLog(shader, sizeof(buffer), nullptr, buffer);
        __android_log_print(ANDROID_LOG_ERROR, kTag, "Shader compile failed: %s", buffer);
        glDeleteShader(shader);
        return 0;
    }
    return shader;
}

bool Renderer::init(ANativeWindow* window) {
    shutdown();
    if (!window) return false;
    JavaVM* const fontVm = vm_;
    jobject const fontActivity = activity_;
    auto fontAtlasFuture =
        std::async(std::launch::async, [fontVm, fontActivity] { return prepareFontAtlas(fontVm, fontActivity); });

    display_ = eglGetDisplay(EGL_DEFAULT_DISPLAY);
    if (display_ == EGL_NO_DISPLAY || !eglInitialize(display_, nullptr, nullptr)) {
        __android_log_print(ANDROID_LOG_ERROR, kTag, "eglInitialize failed");
        shutdown();
        return false;
    }

    constexpr EGLint configAttribs[] = {EGL_SURFACE_TYPE,
                                        EGL_WINDOW_BIT,
                                        EGL_RENDERABLE_TYPE,
                                        EGL_OPENGL_ES3_BIT,
                                        EGL_RED_SIZE,
                                        8,
                                        EGL_GREEN_SIZE,
                                        8,
                                        EGL_BLUE_SIZE,
                                        8,
                                        EGL_ALPHA_SIZE,
                                        8,
                                        EGL_NONE};
    EGLint configCount = 0;
    if (!eglChooseConfig(display_, configAttribs, &config_, 1, &configCount) || configCount < 1) {
        __android_log_print(ANDROID_LOG_ERROR, kTag, "eglChooseConfig failed");
        shutdown();
        return false;
    }

    EGLint format = 0;
    eglGetConfigAttrib(display_, config_, EGL_NATIVE_VISUAL_ID, &format);
    ANativeWindow_setBuffersGeometry(window, 0, 0, format);

    surface_ = eglCreateWindowSurface(display_, config_, window, nullptr);
    constexpr EGLint contextAttribs[] = {EGL_CONTEXT_CLIENT_VERSION, 3, EGL_NONE};
    context_ = eglCreateContext(display_, config_, EGL_NO_CONTEXT, contextAttribs);
    if (surface_ == EGL_NO_SURFACE || context_ == EGL_NO_CONTEXT ||
        !eglMakeCurrent(display_, surface_, surface_, context_)) {
        __android_log_print(ANDROID_LOG_ERROR, kTag, "Unable to create EGL surface/context");
        shutdown();
        return false;
    }
    eglSwapInterval(display_, 1);

    eglQuerySurface(display_, surface_, EGL_WIDTH, &surfaceWidth_);
    eglQuerySurface(display_, surface_, EGL_HEIGHT, &surfaceHeight_);
    glViewport(0, 0, surfaceWidth_, surfaceHeight_);

    const GLuint vertex = compileShader(GL_VERTEX_SHADER, renderer_shaders::kVertexShader);
    const GLuint fragment = compileShader(GL_FRAGMENT_SHADER, renderer_shaders::kFragmentShader);
    if (!vertex || !fragment) {
        if (vertex) glDeleteShader(vertex);
        if (fragment) glDeleteShader(fragment);
        shutdown();
        return false;
    }

    program_ = glCreateProgram();
    glAttachShader(program_, vertex);
    glAttachShader(program_, fragment);
    glLinkProgram(program_);
    glDeleteShader(vertex);
    glDeleteShader(fragment);

    GLint linked = GL_FALSE;
    glGetProgramiv(program_, GL_LINK_STATUS, &linked);
    if (linked != GL_TRUE) {
        char buffer[1024]{};
        glGetProgramInfoLog(program_, sizeof(buffer), nullptr, buffer);
        __android_log_print(ANDROID_LOG_ERROR, kTag, "Program link failed: %s", buffer);
        shutdown();
        return false;
    }

    resolutionLocation_ = glGetUniformLocation(program_, "uResolution");
    glGenVertexArrays(1, &vao_);
    glGenBuffers(1, &vbo_);
    glBindVertexArray(vao_);
    glBindBuffer(GL_ARRAY_BUFFER, vbo_);
    glVertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, sizeof(Vertex), reinterpret_cast<void*>(offsetof(Vertex, x)));
    glEnableVertexAttribArray(0);
    glVertexAttribPointer(1, 4, GL_FLOAT, GL_FALSE, sizeof(Vertex), reinterpret_cast<void*>(offsetof(Vertex, r)));
    glEnableVertexAttribArray(1);
    glBindVertexArray(0);

    const GLuint textureVertex = compileShader(GL_VERTEX_SHADER, renderer_shaders::kTextureVertexShader);
    const GLuint textureFragment = compileShader(GL_FRAGMENT_SHADER, renderer_shaders::kTextureFragmentShader);
    if (!textureVertex || !textureFragment) {
        if (textureVertex) glDeleteShader(textureVertex);
        if (textureFragment) glDeleteShader(textureFragment);
        shutdown();
        return false;
    }
    textureProgram_ = glCreateProgram();
    glAttachShader(textureProgram_, textureVertex);
    glAttachShader(textureProgram_, textureFragment);
    glLinkProgram(textureProgram_);
    glDeleteShader(textureVertex);
    glDeleteShader(textureFragment);
    GLint textureLinked = GL_FALSE;
    glGetProgramiv(textureProgram_, GL_LINK_STATUS, &textureLinked);
    if (textureLinked != GL_TRUE) {
        char buffer[1024]{};
        glGetProgramInfoLog(textureProgram_, sizeof(buffer), nullptr, buffer);
        __android_log_print(ANDROID_LOG_ERROR, kTag, "Texture program link failed: %s", buffer);
        shutdown();
        return false;
    }

    textureResolutionLocation_ = glGetUniformLocation(textureProgram_, "uResolution");
    textureAlphaLocation_ = glGetUniformLocation(textureProgram_, "uAlpha");
    textureTintLocation_ = glGetUniformLocation(textureProgram_, "uTint");
    textureRectSizeLocation_ = glGetUniformLocation(textureProgram_, "uRectSize");
    textureRadiusLocation_ = glGetUniformLocation(textureProgram_, "uRadius");
    glGenVertexArrays(1, &textureVao_);
    glGenBuffers(1, &textureVbo_);
    glBindVertexArray(textureVao_);
    glBindBuffer(GL_ARRAY_BUFFER, textureVbo_);
    glVertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, sizeof(TextureVertex),
                          reinterpret_cast<void*>(offsetof(TextureVertex, x)));
    glEnableVertexAttribArray(0);
    glVertexAttribPointer(1, 2, GL_FLOAT, GL_FALSE, sizeof(TextureVertex),
                          reinterpret_cast<void*>(offsetof(TextureVertex, u)));
    glEnableVertexAttribArray(1);
    glVertexAttribPointer(2, 2, GL_FLOAT, GL_FALSE, sizeof(TextureVertex),
                          reinterpret_cast<void*>(offsetof(TextureVertex, localX)));
    glEnableVertexAttribArray(2);
    glBindVertexArray(0);

    glDisable(GL_DEPTH_TEST);
    glEnable(GL_BLEND);
    glBlendFunc(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA);
    vertices_.reserve(32768);
    ++generation_;
    fontAtlasAttempted_ = true;
    PreparedFontAtlas preparedFont = fontAtlasFuture.get();
    if (preparedFont.valid()) {
        fontInkBounds_ = preparedFont.inkBounds;
        fontAdvances_ = preparedFont.advances;
        fontAdvancesReady_ = preparedFont.advancesReady;
        fontTexture_ = createTexture(preparedFont.width, preparedFont.height, preparedFont.rgba.data());
    }
    if (!fontTexture_) {
        fontAtlasAttempted_ = false;
        loadFontAtlas();
    }
    __android_log_print(ANDROID_LOG_INFO, kTag, "Renderer initialized at %dx%d (generation %llu)", surfaceWidth_,
                        surfaceHeight_, static_cast<unsigned long long>(generation_));
    return true;
}

bool Renderer::detachWindow() {
    if (!contextReady()) return false;
    if (surface_ == EGL_NO_SURFACE) return true;
    eglMakeCurrent(display_, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);
    if (!eglDestroySurface(display_, surface_)) {
        __android_log_print(ANDROID_LOG_WARN, kTag, "Unable to destroy EGL window surface during detach");
        return false;
    }
    surface_ = EGL_NO_SURFACE;
    surfaceWidth_ = 0;
    surfaceHeight_ = 0;
    __android_log_print(ANDROID_LOG_INFO, kTag, "Detached EGL window surface while preserving context");
    return true;
}

bool Renderer::attachWindow(ANativeWindow* window) {
    if (!contextReady() || !window) return false;
    if (surface_ != EGL_NO_SURFACE) {
        eglMakeCurrent(display_, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);
        eglDestroySurface(display_, surface_);
        surface_ = EGL_NO_SURFACE;
    }

    EGLint format = 0;
    eglGetConfigAttrib(display_, config_, EGL_NATIVE_VISUAL_ID, &format);
    ANativeWindow_setBuffersGeometry(window, 0, 0, format);
    surface_ = eglCreateWindowSurface(display_, config_, window, nullptr);
    if (surface_ == EGL_NO_SURFACE || !eglMakeCurrent(display_, surface_, surface_, context_)) {
        __android_log_print(ANDROID_LOG_ERROR, kTag, "Unable to reattach EGL window surface");
        if (surface_ != EGL_NO_SURFACE) eglDestroySurface(display_, surface_);
        surface_ = EGL_NO_SURFACE;
        return false;
    }
    eglSwapInterval(display_, 1);
    eglQuerySurface(display_, surface_, EGL_WIDTH, &surfaceWidth_);
    eglQuerySurface(display_, surface_, EGL_HEIGHT, &surfaceHeight_);
    glViewport(0, 0, surfaceWidth_, surfaceHeight_);
    __android_log_print(ANDROID_LOG_INFO, kTag, "Reattached EGL window surface at %dx%d", surfaceWidth_,
                        surfaceHeight_);
    return true;
}

void Renderer::shutdown() {
    if (display_ != EGL_NO_DISPLAY) {
        if (context_ != EGL_NO_CONTEXT && eglGetCurrentContext() == context_) {
            if (vbo_) glDeleteBuffers(1, &vbo_);
            if (vao_) glDeleteVertexArrays(1, &vao_);
            if (program_) glDeleteProgram(program_);
            if (iconTexture_) glDeleteTextures(1, &iconTexture_);
            if (fontTexture_) glDeleteTextures(1, &fontTexture_);
            if (fontOutlineTexture_) glDeleteTextures(1, &fontOutlineTexture_);
            if (textureVbo_) glDeleteBuffers(1, &textureVbo_);
            if (textureVao_) glDeleteVertexArrays(1, &textureVao_);
            if (textureProgram_) glDeleteProgram(textureProgram_);
            if (externalVbo_) glDeleteBuffers(1, &externalVbo_);
            if (externalVao_) glDeleteVertexArrays(1, &externalVao_);
            if (externalProgram_) glDeleteProgram(externalProgram_);
            if (screenSampleFence_) glDeleteSync(screenSampleFence_);
            if (screenSamplePbo_) glDeleteBuffers(1, &screenSamplePbo_);
            if (screenSampleFramebuffer_) glDeleteFramebuffers(1, &screenSampleFramebuffer_);
            if (screenSampleTexture_) glDeleteTextures(1, &screenSampleTexture_);
        }
        eglMakeCurrent(display_, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);
        if (context_ != EGL_NO_CONTEXT) eglDestroyContext(display_, context_);
        if (surface_ != EGL_NO_SURFACE) eglDestroySurface(display_, surface_);
        eglTerminate(display_);
    }
    display_ = EGL_NO_DISPLAY;
    config_ = nullptr;
    surface_ = EGL_NO_SURFACE;
    context_ = EGL_NO_CONTEXT;
    program_ = 0;
    vao_ = 0;
    vbo_ = 0;
    resolutionLocation_ = -1;
    textureProgram_ = 0;
    textureVao_ = 0;
    textureVbo_ = 0;
    textureResolutionLocation_ = -1;
    textureAlphaLocation_ = -1;
    textureTintLocation_ = -1;
    textureRectSizeLocation_ = -1;
    textureRadiusLocation_ = -1;
    externalProgram_ = 0;
    externalVao_ = 0;
    externalVbo_ = 0;
    externalResolutionLocation_ = -1;
    externalAlphaLocation_ = -1;
    externalTransformLocation_ = -1;
    externalProgramFailed_ = false;
    screenSampleTexture_ = 0;
    screenSampleFramebuffer_ = 0;
    screenSamplePbo_ = 0;
    screenSampleFence_ = nullptr;
    screenSampleCaptured_ = {};
    iconTexture_ = 0;
    fontTexture_ = 0;
    fontOutlineTexture_ = 0;
    fontAtlasAttempted_ = false;
    fontOutlineAtlasAttempted_ = false;
    fontInkBounds_ = {};
    fontAdvances_.fill(0.0f);
    fontAdvancesReady_ = false;
    surfaceWidth_ = 0;
    surfaceHeight_ = 0;
    vertices_.clear();
}

void Renderer::beginFrame() {
    if (!ready()) return;
    glViewport(0, 0, surfaceWidth_, surfaceHeight_);
    glDisable(GL_SCISSOR_TEST);
    glClearColor(material_tv::background.r, material_tv::background.g, material_tv::background.b,
                 material_tv::background.a);
    glClear(GL_COLOR_BUFFER_BIT);
    vertices_.clear();
}

void Renderer::setUiTransform(float safeAreaFraction, float textScale) {
    const float inset = std::clamp(safeAreaFraction, 0.0f, 0.10f);
    uiScale_ = 1.0f - inset * 2.0f;
    uiOffsetX_ = logicalWidth() * inset;
    uiOffsetY_ = logicalHeight() * inset;
    textScale_ = std::clamp(textScale, 0.8f, 2.5f);
}

void Renderer::endFrame() {
    if (!ready()) return;
    flush();
    glDisable(GL_SCISSOR_TEST);
    eglSwapBuffers(display_, surface_);
}

void Renderer::clearScreen(Color color) {
    if (!ready()) return;
    flush();
    glDisable(GL_SCISSOR_TEST);
    glClearColor(color.r, color.g, color.b, color.a);
    glClear(GL_COLOR_BUFFER_BIT);
}

void Renderer::beginClipRect(float x, float y, float w, float h) {
    if (!ready() || w <= 0.0f || h <= 0.0f) return;
    flush();
    const float logicalX = uiOffsetX_ + x * uiScale_;
    const float logicalY = uiOffsetY_ + y * uiScale_;
    const float logicalW = w * uiScale_;
    const float logicalH = h * uiScale_;
    const float sx = static_cast<float>(surfaceWidth_) / logicalWidth();
    const float sy = static_cast<float>(surfaceHeight_) / logicalHeight();
    const GLint clipX = static_cast<GLint>(std::floor(logicalX * sx));
    const GLint clipY = static_cast<GLint>(std::floor((logicalHeight() - logicalY - logicalH) * sy));
    const GLsizei clipW = static_cast<GLsizei>(std::ceil(logicalW * sx));
    const GLsizei clipH = static_cast<GLsizei>(std::ceil(logicalH * sy));
    glEnable(GL_SCISSOR_TEST);
    glScissor(clipX, clipY, std::max<GLsizei>(0, clipW), std::max<GLsizei>(0, clipH));
}

void Renderer::endClipRect() {
    if (!ready()) return;
    flush();
    glDisable(GL_SCISSOR_TEST);
}

void Renderer::flush() {
    if (vertices_.empty()) return;
    glUseProgram(program_);
    glUniform2f(resolutionLocation_, logicalWidth(), logicalHeight());
    glBindVertexArray(vao_);
    glBindBuffer(GL_ARRAY_BUFFER, vbo_);
    glBufferData(GL_ARRAY_BUFFER, static_cast<GLsizeiptr>(vertices_.size() * sizeof(Vertex)), vertices_.data(),
                 GL_STREAM_DRAW);
    glDrawArrays(GL_TRIANGLES, 0, static_cast<GLsizei>(vertices_.size()));
    glBindVertexArray(0);
    vertices_.clear();
}

void Renderer::rect(float x, float y, float w, float h, Color c) {
    x = uiOffsetX_ + x * uiScale_;
    y = uiOffsetY_ + y * uiScale_;
    w *= uiScale_;
    h *= uiScale_;
    screenRect(x, y, w, h, c);
}

void Renderer::screenRect(float x, float y, float w, float h, Color c) {
    const Vertex v0{x, y, c.r, c.g, c.b, c.a};
    const Vertex v1{x + w, y, c.r, c.g, c.b, c.a};
    const Vertex v2{x + w, y + h, c.r, c.g, c.b, c.a};
    const Vertex v3{x, y + h, c.r, c.g, c.b, c.a};
    vertices_.insert(vertices_.end(), {v0, v1, v2, v0, v2, v3});
}

void Renderer::triangle(float x1, float y1, float x2, float y2, float x3, float y3, Color c) {
    const Vertex v0{uiOffsetX_ + x1 * uiScale_, uiOffsetY_ + y1 * uiScale_, c.r, c.g, c.b, c.a};
    const Vertex v1{uiOffsetX_ + x2 * uiScale_, uiOffsetY_ + y2 * uiScale_, c.r, c.g, c.b, c.a};
    const Vertex v2{uiOffsetX_ + x3 * uiScale_, uiOffsetY_ + y3 * uiScale_, c.r, c.g, c.b, c.a};
    vertices_.insert(vertices_.end(), {v0, v1, v2});
}

void Renderer::roundedRect(float x, float y, float w, float h, float radius, Color c) {
    if (w <= 0.0f || h <= 0.0f) return;
    x = uiOffsetX_ + x * uiScale_;
    y = uiOffsetY_ + y * uiScale_;
    w *= uiScale_;
    h *= uiScale_;
    radius = std::clamp(radius * uiScale_, 0.0f, std::min(w, h) * 0.5f);
    if (radius <= 0.5f) {
        const Vertex v0{x, y, c.r, c.g, c.b, c.a};
        const Vertex v1{x + w, y, c.r, c.g, c.b, c.a};
        const Vertex v2{x + w, y + h, c.r, c.g, c.b, c.a};
        const Vertex v3{x, y + h, c.r, c.g, c.b, c.a};
        vertices_.insert(vertices_.end(), {v0, v1, v2, v0, v2, v3});
        return;
    }

    constexpr int segmentsPerCorner = 12;
    constexpr int pointsPerCorner = segmentsPerCorner + 1;
    constexpr int pointCount = pointsPerCorner * 4;
    constexpr float pi = 3.14159265358979323846f;
    const float feather = std::min({1.0f, radius * 0.4f, w * 0.2f, h * 0.2f});

    auto perimeter = [&](float inset, float alpha) {
        std::array<Vertex, pointCount> points{};
        const float px = x + inset;
        const float py = y + inset;
        const float pw = std::max(0.0f, w - inset * 2.0f);
        const float ph = std::max(0.0f, h - inset * 2.0f);
        const float pr = std::clamp(radius - inset, 0.0f, std::min(pw, ph) * 0.5f);
        const std::array<std::array<float, 3>, 4> corners{{
            {{px + pw - pr, py + pr, -pi * 0.5f}},
            {{px + pw - pr, py + ph - pr, 0.0f}},
            {{px + pr, py + ph - pr, pi * 0.5f}},
            {{px + pr, py + pr, pi}},
        }};
        int point = 0;
        for (const auto& corner : corners) {
            for (int i = 0; i <= segmentsPerCorner; ++i) {
                const float angle =
                    corner[2] + (pi * 0.5f * static_cast<float>(i) / static_cast<float>(segmentsPerCorner));
                points[static_cast<size_t>(point++)] = Vertex{
                    corner[0] + std::cos(angle) * pr, corner[1] + std::sin(angle) * pr, c.r, c.g, c.b, alpha,
                };
            }
        }
        return points;
    };

    const auto edge = perimeter(0.0f, 0.0f);
    const auto opaque = perimeter(feather, c.a);
    const Vertex center{x + w * 0.5f, y + h * 0.5f, c.r, c.g, c.b, c.a};
    for (int i = 0; i < pointCount; ++i) {
        const int next = (i + 1) % pointCount;
        vertices_.insert(vertices_.end(), {
                                              center,
                                              opaque[static_cast<size_t>(i)],
                                              opaque[static_cast<size_t>(next)],
                                              opaque[static_cast<size_t>(i)],
                                              edge[static_cast<size_t>(i)],
                                              edge[static_cast<size_t>(next)],
                                              opaque[static_cast<size_t>(i)],
                                              edge[static_cast<size_t>(next)],
                                              opaque[static_cast<size_t>(next)],
                                          });
    }
}

void Renderer::roundedOutline(float x, float y, float w, float h, float radius, float thickness, Color c) {
    if (w <= 0.0f || h <= 0.0f || thickness <= 0.0f) return;
    x = uiOffsetX_ + x * uiScale_;
    y = uiOffsetY_ + y * uiScale_;
    w *= uiScale_;
    h *= uiScale_;
    radius = std::clamp(radius * uiScale_, 0.0f, std::min(w, h) * 0.5f);
    // One-pixel TV outlines alias badly around pill-shaped controls, but a
    // global minimum also makes dialog, card and panel borders look heavy.
    // Strengthen only genuinely pill-like outlines; preserve the requested
    // hierarchy everywhere else.
    const bool pillLike = radius >= std::min(w, h) * 0.33f;
    const float logicalThickness = pillLike ? std::max(thickness, 3.0f) : thickness;
    const float maxThickness = std::min(w, h) * 0.45f;
    thickness = std::clamp(logicalThickness * uiScale_, std::min(0.5f, maxThickness), maxThickness);
    const float innerW = std::max(0.0f, w - thickness * 2.0f);
    const float innerH = std::max(0.0f, h - thickness * 2.0f);
    if (innerW <= 0.0f || innerH <= 0.0f) {
        const Vertex v0{x, y, c.r, c.g, c.b, c.a};
        const Vertex v1{x + w, y, c.r, c.g, c.b, c.a};
        const Vertex v2{x + w, y + h, c.r, c.g, c.b, c.a};
        const Vertex v3{x, y + h, c.r, c.g, c.b, c.a};
        vertices_.insert(vertices_.end(), {v0, v1, v2, v0, v2, v3});
        return;
    }

    constexpr int segmentsPerCorner = 64;
    constexpr int pointsPerCorner = segmentsPerCorner + 1;
    constexpr int pointCount = pointsPerCorner * 4;
    constexpr float pi = 3.14159265358979323846f;
    // Thin pill outlines expose polygon facets much more than filled surfaces.
    // Keep arc chords comfortably sub-pixel at the largest TV pill radii.
    // A 1-1.5 px idle outline used to spend most of its width fading in/out,
    // which made rounded pill corners look visibly soft on a 1080p TV. Keep
    // thick focus rings unchanged, but give thin strokes a substantially
    // narrower antialias fringe and a solid center.
    const float feather = thickness <= 2.0f ? std::min({0.35f, thickness * 0.20f, std::max(0.15f, radius * 0.10f)})
                                            : std::min({1.0f, thickness * 0.35f, std::max(0.25f, radius * 0.25f)});

    auto perimeter = [&](float inset, float alpha) {
        std::array<Vertex, pointCount> points{};
        const float px = x + inset;
        const float py = y + inset;
        const float pw = std::max(0.0f, w - inset * 2.0f);
        const float ph = std::max(0.0f, h - inset * 2.0f);
        const float pr = std::clamp(radius - inset, 0.0f, std::min(pw, ph) * 0.5f);
        const std::array<std::array<float, 3>, 4> corners{{
            {{px + pw - pr, py + pr, -pi * 0.5f}},
            {{px + pw - pr, py + ph - pr, 0.0f}},
            {{px + pr, py + ph - pr, pi * 0.5f}},
            {{px + pr, py + pr, pi}},
        }};
        int point = 0;
        for (const auto& corner : corners) {
            for (int i = 0; i <= segmentsPerCorner; ++i) {
                const float angle =
                    corner[2] + (pi * 0.5f * static_cast<float>(i) / static_cast<float>(segmentsPerCorner));
                points[static_cast<size_t>(point++)] = Vertex{
                    corner[0] + std::cos(angle) * pr, corner[1] + std::sin(angle) * pr, c.r, c.g, c.b, alpha,
                };
            }
        }
        return points;
    };

    const auto outerEdge = perimeter(0.0f, 0.0f);
    const auto outerOpaque = perimeter(feather, c.a);
    const auto innerOpaque = perimeter(thickness - feather, c.a);
    const auto innerEdge = perimeter(thickness, 0.0f);
    auto appendRing = [&](const auto& outer, const auto& inner) {
        for (int i = 0; i < pointCount; ++i) {
            const int next = (i + 1) % pointCount;
            vertices_.insert(vertices_.end(), {
                                                  outer[static_cast<size_t>(i)],
                                                  outer[static_cast<size_t>(next)],
                                                  inner[static_cast<size_t>(next)],
                                                  outer[static_cast<size_t>(i)],
                                                  inner[static_cast<size_t>(next)],
                                                  inner[static_cast<size_t>(i)],
                                              });
        }
    };
    appendRing(outerEdge, outerOpaque);
    appendRing(outerOpaque, innerOpaque);
    appendRing(innerOpaque, innerEdge);
}

void Renderer::verticalGradient(float x, float y, float w, float h, Color top, Color bottom) {
    x = uiOffsetX_ + x * uiScale_;
    y = uiOffsetY_ + y * uiScale_;
    w *= uiScale_;
    h *= uiScale_;
    const Vertex v0{x, y, top.r, top.g, top.b, top.a};
    const Vertex v1{x + w, y, top.r, top.g, top.b, top.a};
    const Vertex v2{x + w, y + h, bottom.r, bottom.g, bottom.b, bottom.a};
    const Vertex v3{x, y + h, bottom.r, bottom.g, bottom.b, bottom.a};
    vertices_.insert(vertices_.end(), {v0, v1, v2, v0, v2, v3});
}

void Renderer::horizontalGradient(float x, float y, float w, float h, Color left, Color right) {
    x = uiOffsetX_ + x * uiScale_;
    y = uiOffsetY_ + y * uiScale_;
    w *= uiScale_;
    h *= uiScale_;
    const Vertex v0{x, y, left.r, left.g, left.b, left.a};
    const Vertex v1{x + w, y, right.r, right.g, right.b, right.a};
    const Vertex v2{x + w, y + h, right.r, right.g, right.b, right.a};
    const Vertex v3{x, y + h, left.r, left.g, left.b, left.a};
    vertices_.insert(vertices_.end(), {v0, v1, v2, v0, v2, v3});
}

void Renderer::outline(float x, float y, float w, float h, float thickness, Color c) {
    rect(x, y, w, thickness, c);
    rect(x, y + h - thickness, w, thickness, c);
    rect(x, y, thickness, h, c);
    rect(x + w - thickness, y, thickness, h, c);
}

GLuint Renderer::createTexture(int width, int height, const uint8_t* rgbaPixels) {
    if (!ready() || width <= 0 || height <= 0 || !rgbaPixels) return 0;
    flush();
    GLuint texture = 0;
    glGenTextures(1, &texture);
    glBindTexture(GL_TEXTURE_2D, texture);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
    glPixelStorei(GL_UNPACK_ALIGNMENT, 1);
    glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, width, height, 0, GL_RGBA, GL_UNSIGNED_BYTE, rgbaPixels);
    glBindTexture(GL_TEXTURE_2D, 0);
    return texture;
}

void Renderer::deleteTexture(GLuint texture) {
    if (!ready() || texture == 0) return;
    flush();
    glDeleteTextures(1, &texture);
}

void Renderer::image(GLuint texture, float x, float y, float w, float h, float alpha) {
    imageRegion(texture, x, y, w, h, 0.0f, 0.0f, 1.0f, 1.0f, alpha);
}

void Renderer::imageRegion(GLuint texture, float x, float y, float w, float h, float u0, float v0, float u1, float v1,
                           float alpha) {
    imageRegionTint(texture, x, y, w, h, u0, v0, u1, v1, Color{1.0f, 1.0f, 1.0f, 1.0f}, alpha);
}

void Renderer::roundedImageRegion(GLuint texture, float x, float y, float w, float h, float radius, float u0, float v0,
                                  float u1, float v1, float alpha) {
    imageRegionTint(texture, x, y, w, h, u0, v0, u1, v1, Color{1.0f, 1.0f, 1.0f, 1.0f}, alpha, radius);
}

void Renderer::profileInitial(float x, float y, float width, float height, float scale, std::string_view initial,
                              Color color) {
    const std::string display = displayText(initial);
    const unsigned char letter = display.empty() ? '?' : static_cast<unsigned char>(display.front());
    if (!fontTexture_ || letter < 32 || letter > 126) {
        textCentered(x, y, width, height, scale, "?", color);
        return;
    }
    const int index = letter - 32;
    const auto& bounds = fontInkBounds_[index];
    if (bounds[2] == 0 || bounds[3] == 0) return;
    const float unit = std::min({10.0f / 64.0f * scale * textScale_, width / static_cast<float>(bounds[2]),
                                 height / static_cast<float>(bounds[3])});
    const float inkWidth = static_cast<float>(bounds[2]) * unit;
    const float inkHeight = static_cast<float>(bounds[3]) * unit;
    const float u = static_cast<float>(index % 16 * 64 + bounds[0]) / 1024.0f;
    const float v = static_cast<float>(index / 16 * 64 + bounds[1]) / 384.0f;
    imageRegionTint(fontTexture_, x + (width - inkWidth) * 0.5f, y + (height - inkHeight) * 0.5f, inkWidth, inkHeight,
                    u, v, u + static_cast<float>(bounds[2]) / 1024.0f, v + static_cast<float>(bounds[3]) / 384.0f,
                    color, 1.0f, 0.0f);
}

void Renderer::icon(ui_icons::Glyph glyph, float x, float y, float size, Color color) {
    if (!ready() || size <= 0.0f) return;
    if (!iconTexture_) {
        // White RGB avoids dark fringes when filtering transparent edge texels.
        std::vector<uint8_t> pixels(ui_icons::atlasWidth * ui_icons::atlasHeight * 4, 255);
        size_t pixel = 0;
        for (size_t i = 0; i < sizeof(ui_icons::atlasRuns); i += 2) {
            for (int n = 0; n < ui_icons::atlasRuns[i]; ++n) pixels[(pixel++) * 4 + 3] = ui_icons::atlasRuns[i + 1];
        }
        iconTexture_ = createTexture(ui_icons::atlasWidth, ui_icons::atlasHeight, pixels.data());
        if (!iconTexture_) return;
        glBindTexture(GL_TEXTURE_2D, iconTexture_);
        glGenerateMipmap(GL_TEXTURE_2D);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR_MIPMAP_LINEAR);
    }
    const int index = static_cast<int>(glyph);
    const float u = static_cast<float>(index % 4) / 4.0f;
    const float v = static_cast<float>(index / 4) * 96.0f / ui_icons::atlasHeight;
    imageRegionTint(iconTexture_, x, y, size, size, u, v, u + 0.25f, v + 96.0f / ui_icons::atlasHeight, color, 1.0f,
                    0.0f);
}

void Renderer::imageRegionTint(GLuint texture, float x, float y, float w, float h, float u0, float v0, float u1,
                               float v1, Color tint, float alpha, float radius) {
    if (!ready() || texture == 0 || w <= 0.0f || h <= 0.0f) return;
    flush();
    x = uiOffsetX_ + x * uiScale_;
    y = uiOffsetY_ + y * uiScale_;
    w *= uiScale_;
    h *= uiScale_;
    const TextureVertex vertices[] = {
        {x, y, u0, v0, 0.0f, 0.0f}, {x + w, y, u1, v0, w, 0.0f},  {x + w, y + h, u1, v1, w, h},
        {x, y, u0, v0, 0.0f, 0.0f}, {x + w, y + h, u1, v1, w, h}, {x, y + h, u0, v1, 0.0f, h},
    };
    glUseProgram(textureProgram_);
    glUniform2f(textureResolutionLocation_, logicalWidth(), logicalHeight());
    glUniform1f(textureAlphaLocation_, std::clamp(alpha, 0.0f, 1.0f));
    glUniform4f(textureTintLocation_, tint.r, tint.g, tint.b, tint.a);
    glUniform2f(textureRectSizeLocation_, w, h);
    glUniform1f(textureRadiusLocation_, std::clamp(radius * uiScale_, 0.0f, std::min(w, h) * 0.5f));
    glActiveTexture(GL_TEXTURE0);
    glBindTexture(GL_TEXTURE_2D, texture);
    glBindVertexArray(textureVao_);
    glBindBuffer(GL_ARRAY_BUFFER, textureVbo_);
    glBufferData(GL_ARRAY_BUFFER, sizeof(vertices), vertices, GL_STREAM_DRAW);
    glDrawArrays(GL_TRIANGLES, 0, 6);
    glBindVertexArray(0);
    glBindTexture(GL_TEXTURE_2D, 0);
}

bool Renderer::ensureExternalProgram() {
    if (externalProgram_ != 0) return true;
    if (externalProgramFailed_ || !ready()) return false;

    const GLuint vertex = compileShader(GL_VERTEX_SHADER, renderer_shaders::kExternalVertexShader);
    const GLuint fragment = compileShader(GL_FRAGMENT_SHADER, renderer_shaders::kExternalFragmentShader);
    if (!vertex || !fragment) {
        if (vertex) glDeleteShader(vertex);
        if (fragment) glDeleteShader(fragment);
        externalProgramFailed_ = true;
        __android_log_print(ANDROID_LOG_ERROR, kTag, "External video shader unavailable");
        return false;
    }

    externalProgram_ = glCreateProgram();
    glAttachShader(externalProgram_, vertex);
    glAttachShader(externalProgram_, fragment);
    glLinkProgram(externalProgram_);
    glDeleteShader(vertex);
    glDeleteShader(fragment);
    GLint linked = GL_FALSE;
    glGetProgramiv(externalProgram_, GL_LINK_STATUS, &linked);
    if (linked != GL_TRUE) {
        char buffer[1024]{};
        glGetProgramInfoLog(externalProgram_, sizeof(buffer), nullptr, buffer);
        __android_log_print(ANDROID_LOG_ERROR, kTag, "External video program link failed: %s", buffer);
        glDeleteProgram(externalProgram_);
        externalProgram_ = 0;
        externalProgramFailed_ = true;
        return false;
    }

    externalResolutionLocation_ = glGetUniformLocation(externalProgram_, "uResolution");
    externalAlphaLocation_ = glGetUniformLocation(externalProgram_, "uAlpha");
    externalTransformLocation_ = glGetUniformLocation(externalProgram_, "uTransform");
    glGenVertexArrays(1, &externalVao_);
    glGenBuffers(1, &externalVbo_);
    glBindVertexArray(externalVao_);
    glBindBuffer(GL_ARRAY_BUFFER, externalVbo_);
    glVertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, sizeof(TextureVertex),
                          reinterpret_cast<void*>(offsetof(TextureVertex, x)));
    glEnableVertexAttribArray(0);
    glVertexAttribPointer(1, 2, GL_FLOAT, GL_FALSE, sizeof(TextureVertex),
                          reinterpret_cast<void*>(offsetof(TextureVertex, u)));
    glEnableVertexAttribArray(1);
    glBindVertexArray(0);
    return true;
}

bool Renderer::ensureScreenSampleTarget() {
    if (screenSampleTexture_ != 0 && screenSampleFramebuffer_ != 0) return true;
    if (!ready()) return false;

    constexpr int kSampleWidth = kAmbientSampleWidth;
    constexpr int kSampleHeight = kAmbientSampleHeight;
    GLint previousFramebuffer = 0;
    glGetIntegerv(GL_FRAMEBUFFER_BINDING, &previousFramebuffer);

    glGenTextures(1, &screenSampleTexture_);
    glBindTexture(GL_TEXTURE_2D, screenSampleTexture_);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
    glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, kSampleWidth, kSampleHeight, 0, GL_RGBA, GL_UNSIGNED_BYTE, nullptr);

    glGenFramebuffers(1, &screenSampleFramebuffer_);
    glBindFramebuffer(GL_FRAMEBUFFER, screenSampleFramebuffer_);
    glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, screenSampleTexture_, 0);
    const bool complete = glCheckFramebufferStatus(GL_FRAMEBUFFER) == GL_FRAMEBUFFER_COMPLETE;
    glBindFramebuffer(GL_FRAMEBUFFER, static_cast<GLuint>(previousFramebuffer));
    glBindTexture(GL_TEXTURE_2D, 0);

    if (!complete) {
        __android_log_print(ANDROID_LOG_WARN, kTag, "Ambient video sample framebuffer unavailable");
        if (screenSampleFramebuffer_) glDeleteFramebuffers(1, &screenSampleFramebuffer_);
        if (screenSampleTexture_) glDeleteTextures(1, &screenSampleTexture_);
        screenSampleFramebuffer_ = 0;
        screenSampleTexture_ = 0;
    }
    return complete;
}

bool Renderer::queueAmbientSample(float x, float y, float width, float height,
                                  AmbientBarColorState::TimePoint captured) {
    constexpr int kSampleWidth = kAmbientSampleWidth;
    constexpr int kSampleHeight = kAmbientSampleHeight;
    if (screenSampleFence_ || !ready() || width <= 0.0f || height <= 0.0f || !ensureScreenSampleTarget()) return false;

    // The video is already drawn to the window. Sample those exact pixels instead of
    // rendering the external decoder texture a second time (unreliable on some TV GPUs).
    flush();
    const float pixelScaleX = static_cast<float>(surfaceWidth_) / logicalWidth();
    const float pixelScaleY = static_cast<float>(surfaceHeight_) / logicalHeight();
    const float insetX = width * 0.10f;
    const GLint left = std::clamp(static_cast<GLint>((x + insetX) * pixelScaleX), 0, surfaceWidth_ - 1);
    const GLint right = std::clamp(static_cast<GLint>((x + width - insetX) * pixelScaleX), left + 1, surfaceWidth_);
    const GLint bottom =
        std::clamp(static_cast<GLint>((logicalHeight() - y - height) * pixelScaleY), 0, surfaceHeight_ - 1);
    const GLint top = std::clamp(static_cast<GLint>((logicalHeight() - y) * pixelScaleY), bottom + 1, surfaceHeight_);

    GLint previousReadFramebuffer = 0;
    GLint previousDrawFramebuffer = 0;
    glGetIntegerv(GL_READ_FRAMEBUFFER_BINDING, &previousReadFramebuffer);
    glGetIntegerv(GL_DRAW_FRAMEBUFFER_BINDING, &previousDrawFramebuffer);
    while (glGetError() != GL_NO_ERROR) {}

    GLint previousPackBuffer = 0;
    glGetIntegerv(GL_PIXEL_PACK_BUFFER_BINDING, &previousPackBuffer);
    if (!screenSamplePbo_) {
        glGenBuffers(1, &screenSamplePbo_);
        glBindBuffer(GL_PIXEL_PACK_BUFFER, screenSamplePbo_);
        glBufferData(GL_PIXEL_PACK_BUFFER, sizeof(AmbientFramePixels), nullptr, GL_STREAM_READ);
        if (!screenSamplePbo_ || glGetError() != GL_NO_ERROR) {
            if (screenSamplePbo_) glDeleteBuffers(1, &screenSamplePbo_);
            screenSamplePbo_ = 0;
            glBindBuffer(GL_PIXEL_PACK_BUFFER, static_cast<GLuint>(previousPackBuffer));
            return false;
        }
    } else {
        glBindBuffer(GL_PIXEL_PACK_BUFFER, screenSamplePbo_);
    }

    glBindFramebuffer(GL_READ_FRAMEBUFFER, 0);
    glBindFramebuffer(GL_DRAW_FRAMEBUFFER, screenSampleFramebuffer_);
    glBlitFramebuffer(left, bottom, right, top, 0, 0, kSampleWidth, kSampleHeight, GL_COLOR_BUFFER_BIT, GL_LINEAR);
    glBindFramebuffer(GL_READ_FRAMEBUFFER, screenSampleFramebuffer_);

    // Read into GPU-managed storage. Never map until the fence has signaled;
    // EGL's normal frame swap submits the command stream.
    glReadPixels(0, 0, kSampleWidth, kSampleHeight, GL_RGBA, GL_UNSIGNED_BYTE, nullptr);
    const GLenum error = glGetError();
    if (error == GL_NO_ERROR) screenSampleFence_ = glFenceSync(GL_SYNC_GPU_COMMANDS_COMPLETE, 0);
    glBindBuffer(GL_PIXEL_PACK_BUFFER, static_cast<GLuint>(previousPackBuffer));
    glBindFramebuffer(GL_READ_FRAMEBUFFER, static_cast<GLuint>(previousReadFramebuffer));
    glBindFramebuffer(GL_DRAW_FRAMEBUFFER, static_cast<GLuint>(previousDrawFramebuffer));
    if (!screenSampleFence_) {
        // Do not reuse storage for an unfenced command; deletion is deferred by GL.
        glDeleteBuffers(1, &screenSamplePbo_);
        screenSamplePbo_ = 0;
        __android_log_print(ANDROID_LOG_WARN, kTag, "Adaptive bars async sample failed: 0x%x", error);
        return false;
    }
    screenSampleCaptured_ = captured;
    return true;
}

bool Renderer::pollAmbientSample(AmbientFramePixels& pixels, AmbientBarColorState::TimePoint& captured) {
    if (!ready() || !screenSampleFence_) return false;
    const GLenum status = glClientWaitSync(screenSampleFence_, 0, 0);
    if (status == GL_TIMEOUT_EXPIRED) return false;
    glDeleteSync(screenSampleFence_);
    screenSampleFence_ = nullptr;
    if (status != GL_ALREADY_SIGNALED && status != GL_CONDITION_SATISFIED) {
        glDeleteBuffers(1, &screenSamplePbo_);
        screenSamplePbo_ = 0;
        return false;
    }

    GLint previousPackBuffer = 0;
    glGetIntegerv(GL_PIXEL_PACK_BUFFER_BINDING, &previousPackBuffer);
    glBindBuffer(GL_PIXEL_PACK_BUFFER, screenSamplePbo_);
    const auto* mapped = static_cast<const uint8_t*>(
        glMapBufferRange(GL_PIXEL_PACK_BUFFER, 0, sizeof(AmbientFramePixels), GL_MAP_READ_BIT));
    bool valid = false;
    if (mapped) {
        std::copy_n(mapped, pixels.size(), pixels.begin());
        valid = glUnmapBuffer(GL_PIXEL_PACK_BUFFER) == GL_TRUE;
    }
    glBindBuffer(GL_PIXEL_PACK_BUFFER, static_cast<GLuint>(previousPackBuffer));
    captured = screenSampleCaptured_;
    return valid;
}

bool Renderer::externalImage(GLuint texture, float x, float y, float w, float h, const std::array<float, 16>& transform,
                             float alpha) {
    if (!ready() || texture == 0 || w <= 0.0f || h <= 0.0f || !ensureExternalProgram()) return false;
    flush();
    const TextureVertex vertices[] = {
        {x, y, 0.0f, 0.0f, 0.0f, 0.0f}, {x + w, y, 1.0f, 0.0f, 0.0f, 0.0f},     {x + w, y + h, 1.0f, 1.0f, 0.0f, 0.0f},
        {x, y, 0.0f, 0.0f, 0.0f, 0.0f}, {x + w, y + h, 1.0f, 1.0f, 0.0f, 0.0f}, {x, y + h, 0.0f, 1.0f, 0.0f, 0.0f},
    };
    glUseProgram(externalProgram_);
    glUniform2f(externalResolutionLocation_, logicalWidth(), logicalHeight());
    glUniform1f(externalAlphaLocation_, std::clamp(alpha, 0.0f, 1.0f));
    glUniformMatrix4fv(externalTransformLocation_, 1, GL_FALSE, transform.data());
    glActiveTexture(GL_TEXTURE0);
    glBindTexture(GL_TEXTURE_EXTERNAL_OES, texture);
    glBindVertexArray(externalVao_);
    glBindBuffer(GL_ARRAY_BUFFER, externalVbo_);
    glBufferData(GL_ARRAY_BUFFER, sizeof(vertices), vertices, GL_STREAM_DRAW);
    glDrawArrays(GL_TRIANGLES, 0, 6);
    glBindVertexArray(0);
    glBindTexture(GL_TEXTURE_EXTERNAL_OES, 0);
    return true;
}

GLuint Renderer::uploadFontAtlasBitmap(JNIEnv* env, jobject bitmap) {
    if (!env || !bitmap) return 0;
    AndroidBitmapInfo info{};
    if (AndroidBitmap_getInfo(env, bitmap, &info) != ANDROID_BITMAP_RESULT_SUCCESS || info.width == 0 ||
        info.height == 0 || info.format != ANDROID_BITMAP_FORMAT_RGBA_8888 ||
        info.width > static_cast<uint32_t>(std::numeric_limits<int>::max()) ||
        info.height > static_cast<uint32_t>(std::numeric_limits<int>::max())) {
        return 0;
    }

    const size_t width = static_cast<size_t>(info.width);
    const size_t height = static_cast<size_t>(info.height);
    if (width > std::numeric_limits<size_t>::max() / 4) return 0;
    const size_t rowBytes = width * 4;
    if (static_cast<size_t>(info.stride) < rowBytes || height > std::numeric_limits<size_t>::max() / rowBytes) return 0;
    const size_t rgbaBytes = rowBytes * height;
    if (rgbaBytes > std::vector<uint8_t>{}.max_size()) return 0;

    void* pixels = nullptr;
    if (AndroidBitmap_lockPixels(env, bitmap, &pixels) != ANDROID_BITMAP_RESULT_SUCCESS || !pixels) return 0;

    const size_t pixelCount = rgbaBytes / 4;
    GLuint texture = 0;
    if (info.stride == rowBytes) {
        auto* rgba = static_cast<uint8_t*>(pixels);
        for (size_t pixel = 0; pixel < pixelCount; ++pixel) {
            const size_t offset = pixel * 4;
            if (rgba[offset + 3] != 0) {
                rgba[offset] = 255;
                rgba[offset + 1] = 255;
                rgba[offset + 2] = 255;
            }
        }
        texture = createTexture(static_cast<int>(info.width), static_cast<int>(info.height), rgba);
    } else {
        std::vector<uint8_t> packed(rgbaBytes);
        for (uint32_t row = 0; row < info.height; ++row) {
            std::memcpy(packed.data() + static_cast<size_t>(row) * rowBytes,
                        static_cast<const uint8_t*>(pixels) + static_cast<size_t>(row) * info.stride, rowBytes);
        }
        for (size_t pixel = 0; pixel < pixelCount; ++pixel) {
            const size_t offset = pixel * 4;
            if (packed[offset + 3] != 0) {
                packed[offset] = 255;
                packed[offset + 1] = 255;
                packed[offset + 2] = 255;
            }
        }
        texture = createTexture(static_cast<int>(info.width), static_cast<int>(info.height), packed.data());
    }
    AndroidBitmap_unlockPixels(env, bitmap);
    return texture;
}

bool Renderer::loadFontAtlas() {
    if (fontTexture_ != 0) return true;
    if (fontAtlasAttempted_ || !ready() || !activity_) return false;
    fontAtlasAttempted_ = true;
    PreparedFontAtlas prepared = prepareFontAtlas(vm_, activity_);
    if (prepared.valid()) {
        fontInkBounds_ = prepared.inkBounds;
        fontAdvances_ = prepared.advances;
        fontAdvancesReady_ = prepared.advancesReady;
        fontTexture_ = createTexture(prepared.width, prepared.height, prepared.rgba.data());
    }
    if (!fontTexture_) {
        __android_log_print(ANDROID_LOG_WARN, kTag, "System font atlas unavailable; using pixel fallback");
        return false;
    }
    __android_log_print(ANDROID_LOG_INFO, kTag,
                        "Loaded proportional antialiased Android system font atlas (metrics=%d)", fontAdvancesReady_);
    return true;
}

bool Renderer::loadFontOutlineAtlas() {
    if (fontOutlineTexture_ != 0) return true;
    if (fontOutlineAtlasAttempted_ || !ready() || !activity_) return false;
    fontOutlineAtlasAttempted_ = true;
    ScopedEnv scoped(vm_);
    JNIEnv* env = scoped.get();
    if (!env) return false;
    jclass activityClass = objectClassChecked(env, activity_);
    jmethodID createOutlineAtlas =
        methodChecked(env, activityClass, "createFontOutlineAtlas", "()Landroid/graphics/Bitmap;");
    jobject bitmap = createOutlineAtlas ? env->CallObjectMethod(activity_, createOutlineAtlas) : nullptr;
    if (clearPendingException(env)) {
        if (bitmap) env->DeleteLocalRef(bitmap);
        bitmap = nullptr;
    }
    fontOutlineTexture_ = uploadFontAtlasBitmap(env, bitmap);
    if (bitmap) env->DeleteLocalRef(bitmap);
    if (activityClass) env->DeleteLocalRef(activityClass);
    if (!fontOutlineTexture_) {
        __android_log_print(ANDROID_LOG_WARN, kTag, "System font outline atlas unavailable; using shadow fallback");
        return false;
    }
    __android_log_print(ANDROID_LOG_INFO, kTag, "Loaded system font outline atlas on demand");
    return true;
}

float Renderer::textWidth(float scale, std::string_view value) const {
    std::string transformed;
    std::string_view display = value;
    if (std::any_of(value.begin(), value.end(), [](unsigned char byte) { return byte >= 0x80; })) {
        transformed = displayText(value);
        display = transformed;
    }
    scale *= textScale_;
    auto advanceFor = [&](unsigned char byte) {
        if (fontTexture_ && fontAdvancesReady_ && byte >= 32 && byte <= 126) {
            constexpr float atlasCellToUi = 10.0f / 64.0f;
            return std::max(1.0f, fontAdvances_[static_cast<size_t>(byte - 32)] * atlasCellToUi) * scale;
        }
        return (fontTexture_ ? 5.6f : 6.0f) * scale;
    };

    float longest = 0.0f;
    float current = 0.0f;
    for (const char c : display) {
        if (c == '\n') {
            longest = std::max(longest, current);
            current = 0.0f;
        } else if (c != '\r') {
            current += advanceFor(static_cast<unsigned char>(c));
        }
    }
    return std::max(longest, current);
}

void Renderer::textCentered(float x, float y, float w, float h, float scale, std::string_view value, Color color) {
    const int lineCount = 1 + static_cast<int>(std::count(value.begin(), value.end(), '\n'));
    if (lineCount <= 1) {
        const float width = textWidth(scale, value);
        const float textX = x + std::max(0.0f, (w - width) * 0.5f);
        textVerticallyCentered(textX, y, h, scale, value, color, std::max(0.0f, w));
        return;
    }

    const float effectiveScale = scale * textScale_;
    const float visualHeight = (fontTexture_ ? 10.0f : 7.0f) * effectiveScale;
    const float lineHeight = (fontTexture_ ? 11.0f : 9.0f) * effectiveScale;
    const float blockHeight = visualHeight + lineHeight * static_cast<float>(lineCount - 1);
    const float firstLineY = y + std::max(0.0f, (h - blockHeight) * 0.5f);

    size_t lineStart = 0;
    int lineIndex = 0;
    while (lineStart <= value.size()) {
        const size_t lineEnd = value.find('\n', lineStart);
        const std::string_view line =
            lineEnd == std::string_view::npos ? value.substr(lineStart) : value.substr(lineStart, lineEnd - lineStart);
        const float width = textWidth(scale, line);
        const float textX = x + std::max(0.0f, (w - width) * 0.5f);
        textVerticallyCentered(textX, firstLineY + static_cast<float>(lineIndex) * lineHeight, visualHeight, scale,
                               line, color, std::max(0.0f, w));
        if (lineEnd == std::string_view::npos) break;
        lineStart = lineEnd + 1;
        ++lineIndex;
    }
}

void Renderer::textVerticallyCentered(float x, float y, float h, float scale, std::string_view value, Color color,
                                      float maxWidth) {
    const float effectiveScale = scale * textScale_;
    const float visualHeight = (fontTexture_ ? 10.0f : 7.0f) * effectiveScale;
    const float atlasOffset = fontTexture_ ? 0.45f * effectiveScale : 0.0f;
    const float textY = y + (h - visualHeight) * 0.5f + atlasOffset;
    text(x, textY, scale, value, color, maxWidth);
}

void Renderer::textWithAtlas(GLuint atlasTexture, float x, float y, float scale, std::string_view value, Color color,
                             float maxWidth) {
    std::string transformed;
    std::string_view display = value;
    if (std::any_of(value.begin(), value.end(), [](unsigned char byte) { return byte >= 0x80; })) {
        transformed = displayText(value);
        display = transformed;
    }
    scale *= textScale_;
    const float originX = x;
    const float lineHeight = (atlasTexture ? 11.0f : 9.0f) * scale;
    auto advanceFor = [&](unsigned char byte) {
        if (atlasTexture && fontAdvancesReady_ && byte >= 32 && byte <= 126) {
            constexpr float atlasCellToUi = 10.0f / 64.0f;
            return std::max(1.0f, fontAdvances_[static_cast<size_t>(byte - 32)] * atlasCellToUi) * scale;
        }
        return (atlasTexture ? 5.6f : 6.0f) * scale;
    };

    if (atlasTexture) {
        constexpr float atlasColumns = 16.0f;
        constexpr float atlasRows = 6.0f;
        constexpr float atlasCellWidthUi = 10.0f;
        constexpr float atlasCellHeightUi = 10.0f;
        textVertices_.clear();
        textVertices_.reserve(display.size() * 6);

        for (char raw : display) {
            if (raw == '\r') continue;
            if (raw == '\n') {
                x = originX;
                y += lineHeight;
                continue;
            }

            const unsigned char rawByte = static_cast<unsigned char>(raw);
            const float advance = advanceFor(rawByte);
            if (maxWidth > 0.0f && x + advance > originX + maxWidth) {
                x = originX;
                y += lineHeight;
            }

            if (rawByte >= 32 && rawByte <= 126 && rawByte != ' ') {
                const int index = static_cast<int>(rawByte) - 32;
                const int column = index % 16;
                const int row = index / 16;
                const float px = uiOffsetX_ + x * uiScale_;
                const float py = uiOffsetY_ + (y - 0.45f * scale) * uiScale_;
                const float pw = atlasCellWidthUi * scale * uiScale_;
                const float ph = atlasCellHeightUi * scale * uiScale_;
                const float u0 = static_cast<float>(column) / atlasColumns;
                const float v0 = static_cast<float>(row) / atlasRows;
                const float u1 = static_cast<float>(column + 1) / atlasColumns;
                const float v1 = static_cast<float>(row + 1) / atlasRows;
                textVertices_.insert(textVertices_.end(), {
                                                              {px, py, u0, v0, 0.0f, 0.0f},
                                                              {px + pw, py, u1, v0, pw, 0.0f},
                                                              {px + pw, py + ph, u1, v1, pw, ph},
                                                              {px, py, u0, v0, 0.0f, 0.0f},
                                                              {px + pw, py + ph, u1, v1, pw, ph},
                                                              {px, py + ph, u0, v1, 0.0f, ph},
                                                          });
            }
            x += advance;
        }

        if (!textVertices_.empty()) {
            flush();
            glUseProgram(textureProgram_);
            glUniform2f(textureResolutionLocation_, logicalWidth(), logicalHeight());
            glUniform1f(textureAlphaLocation_, 1.0f);
            glUniform4f(textureTintLocation_, color.r, color.g, color.b, color.a);
            glUniform2f(textureRectSizeLocation_, atlasCellWidthUi * scale * uiScale_,
                        atlasCellHeightUi * scale * uiScale_);
            glUniform1f(textureRadiusLocation_, 0.0f);
            glActiveTexture(GL_TEXTURE0);
            glBindTexture(GL_TEXTURE_2D, atlasTexture);
            glBindVertexArray(textureVao_);
            glBindBuffer(GL_ARRAY_BUFFER, textureVbo_);
            glBufferData(GL_ARRAY_BUFFER, static_cast<GLsizeiptr>(textVertices_.size() * sizeof(TextureVertex)),
                         textVertices_.data(), GL_STREAM_DRAW);
            glDrawArrays(GL_TRIANGLES, 0, static_cast<GLsizei>(textVertices_.size()));
            glBindVertexArray(0);
            glBindTexture(GL_TEXTURE_2D, 0);
        }
        return;
    }

    for (char raw : display) {
        if (raw == '\r') continue;
        if (raw == '\n') {
            x = originX;
            y += lineHeight;
            continue;
        }

        const unsigned char rawByte = static_cast<unsigned char>(raw);
        const float advance = advanceFor(rawByte);
        if (maxWidth > 0.0f && x + advance > originX + maxWidth) {
            x = originX;
            y += lineHeight;
        }
        const char c = static_cast<char>(std::toupper(rawByte));
        const auto rows = glyph(c);
        for (int row = 0; row < 7; ++row) {
            for (int col = 0; col < 5; ++col) {
                if ((rows[static_cast<size_t>(row)] & (1u << (4 - col))) != 0) {
                    rect(x + static_cast<float>(col) * scale, y + static_cast<float>(row) * scale, scale, scale, color);
                }
            }
        }
        x += advance;
    }
}

void Renderer::text(float x, float y, float scale, std::string_view value, Color color, float maxWidth) {
    textWithAtlas(fontTexture_, x, y, scale, value, color, maxWidth);
}

void Renderer::outlinedText(float x, float y, float scale, std::string_view value, Color fill, Color outline,
                            float maxWidth) {
    if (!fontOutlineTexture_) loadFontOutlineAtlas();
    if (fontOutlineTexture_)
        textWithAtlas(fontOutlineTexture_, x, y, scale, value, outline, maxWidth);
    else
        textWithAtlas(fontTexture_, x + 2.0f, y + 2.0f, scale, value, outline, maxWidth);
    textWithAtlas(fontTexture_, x, y, scale, value, fill, maxWidth);
}

std::array<uint8_t, 7> Renderer::glyph(char c) const {
    switch (c) {
    case 'A':
        return {14, 17, 17, 31, 17, 17, 17};
    case 'B':
        return {30, 17, 17, 30, 17, 17, 30};
    case 'C':
        return {14, 17, 16, 16, 16, 17, 14};
    case 'D':
        return {30, 17, 17, 17, 17, 17, 30};
    case 'E':
        return {31, 16, 16, 30, 16, 16, 31};
    case 'F':
        return {31, 16, 16, 30, 16, 16, 16};
    case 'G':
        return {14, 17, 16, 23, 17, 17, 15};
    case 'H':
        return {17, 17, 17, 31, 17, 17, 17};
    case 'I':
        return {31, 4, 4, 4, 4, 4, 31};
    case 'J':
        return {7, 2, 2, 2, 18, 18, 12};
    case 'K':
        return {17, 18, 20, 24, 20, 18, 17};
    case 'L':
        return {16, 16, 16, 16, 16, 16, 31};
    case 'M':
        return {17, 27, 21, 21, 17, 17, 17};
    case 'N':
        return {17, 25, 21, 19, 17, 17, 17};
    case 'O':
        return {14, 17, 17, 17, 17, 17, 14};
    case 'P':
        return {30, 17, 17, 30, 16, 16, 16};
    case 'Q':
        return {14, 17, 17, 17, 21, 18, 13};
    case 'R':
        return {30, 17, 17, 30, 20, 18, 17};
    case 'S':
        return {15, 16, 16, 14, 1, 1, 30};
    case 'T':
        return {31, 4, 4, 4, 4, 4, 4};
    case 'U':
        return {17, 17, 17, 17, 17, 17, 14};
    case 'V':
        return {17, 17, 17, 17, 17, 10, 4};
    case 'W':
        return {17, 17, 17, 21, 21, 21, 10};
    case 'X':
        return {17, 17, 10, 4, 10, 17, 17};
    case 'Y':
        return {17, 17, 10, 4, 4, 4, 4};
    case 'Z':
        return {31, 1, 2, 4, 8, 16, 31};
    case '0':
        return {14, 17, 19, 21, 25, 17, 14};
    case '1':
        return {4, 12, 4, 4, 4, 4, 14};
    case '2':
        return {14, 17, 1, 2, 4, 8, 31};
    case '3':
        return {30, 1, 1, 14, 1, 1, 30};
    case '4':
        return {2, 6, 10, 18, 31, 2, 2};
    case '5':
        return {31, 16, 16, 30, 1, 1, 30};
    case '6':
        return {14, 16, 16, 30, 17, 17, 14};
    case '7':
        return {31, 1, 2, 4, 8, 8, 8};
    case '8':
        return {14, 17, 17, 14, 17, 17, 14};
    case '9':
        return {14, 17, 17, 15, 1, 1, 14};
    case '.':
        return {0, 0, 0, 0, 0, 12, 12};
    case ',':
        return {0, 0, 0, 0, 0, 12, 8};
    case ':':
        return {0, 12, 12, 0, 12, 12, 0};
    case ';':
        return {0, 12, 12, 0, 12, 8, 0};
    case '!':
        return {4, 4, 4, 4, 4, 0, 4};
    case '?':
        return {14, 17, 1, 2, 4, 0, 4};
    case '-':
        return {0, 0, 0, 31, 0, 0, 0};
    case '_':
        return {0, 0, 0, 0, 0, 0, 31};
    case '/':
        return {1, 2, 2, 4, 8, 8, 16};
    case '\\':
        return {16, 8, 8, 4, 2, 2, 1};
    case '@':
        return {14, 17, 23, 21, 23, 16, 14};
    case '(':
        return {2, 4, 8, 8, 8, 4, 2};
    case ')':
        return {8, 4, 2, 2, 2, 4, 8};
    case '[':
        return {14, 8, 8, 8, 8, 8, 14};
    case ']':
        return {14, 2, 2, 2, 2, 2, 14};
    case '+':
        return {0, 4, 4, 31, 4, 4, 0};
    case '=':
        return {0, 0, 31, 0, 31, 0, 0};
    case '%':
        return {17, 2, 4, 8, 16, 17, 0};
    case '#':
        return {10, 31, 10, 10, 31, 10, 0};
    case '*':
        return {0, 21, 14, 31, 14, 21, 0};
    case '\'':
        return {4, 4, 2, 0, 0, 0, 0};
    case '"':
        return {10, 10, 0, 0, 0, 0, 0};
    case '<':
        return {1, 2, 4, 8, 4, 2, 1};
    case '>':
        return {16, 8, 4, 2, 4, 8, 16};
    case '|':
        return {4, 4, 4, 4, 4, 4, 4};
    case ' ':
        return {0, 0, 0, 0, 0, 0, 0};
    default:
        return {31, 17, 1, 2, 4, 0, 4};
    }
}
