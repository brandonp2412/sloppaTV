#pragma once

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cstddef>
#include <cstdint>

struct AmbientBarColor {
    float r = 0.0f;
    float g = 0.0f;
    float b = 0.0f;
};

inline AmbientBarColor normalizedAmbientBarColor(AmbientBarColor color) {
    color.r = std::clamp(color.r, 0.0f, 1.0f);
    color.g = std::clamp(color.g, 0.0f, 1.0f);
    color.b = std::clamp(color.b, 0.0f, 1.0f);
    const float luminance = color.r * 0.2126f + color.g * 0.7152f + color.b * 0.0722f;
    constexpr float maxLuminance = 0.28f;
    if (luminance > maxLuminance && luminance > 0.0f) {
        const float scale = maxLuminance / luminance;
        color.r *= scale;
        color.g *= scale;
        color.b *= scale;
    }
    return color;
}

// A low-resolution copy of the rendered video, with pixels ordered bottom-to-top.
inline constexpr int kAmbientSampleWidth = 16;
inline constexpr int kAmbientSampleHeight = 108;
using AmbientFramePixels = std::array<uint8_t, kAmbientSampleWidth * kAmbientSampleHeight * 4>;

inline constexpr auto kAmbientFrameInterval = std::chrono::milliseconds(100);
inline constexpr auto kAmbientMaxSampleAge = std::chrono::milliseconds(350);

// Compare the same central region used for tinting. A large spatial difference
// AND a changed color distribution reject most pans and ordinary movement.
inline bool ambientSceneCut(const AmbientFramePixels& previous, const AmbientFramePixels& current) {
    constexpr int bins = 16;
    constexpr int count = kAmbientSampleWidth * (kAmbientSampleHeight / 2);
    std::array<std::array<int, bins>, 3> histogramDelta{};
    int pixelDifference = 0;
    for (int row = kAmbientSampleHeight / 4; row < kAmbientSampleHeight * 3 / 4; ++row) {
        for (int col = 0; col < kAmbientSampleWidth; ++col) {
            const auto offset = static_cast<std::size_t>(row * kAmbientSampleWidth + col) * 4;
            for (std::size_t channel = 0; channel < 3; ++channel) {
                const int before = previous[offset + channel];
                const int after = current[offset + channel];
                pixelDifference += std::abs(before - after);
                ++histogramDelta[channel][before / bins];
                --histogramDelta[channel][after / bins];
            }
        }
    }
    int distributionDifference = 0;
    for (const auto& channel : histogramDelta) {
        for (int bin : channel) distributionDifference += std::abs(bin);
    }
    return pixelDifference * 5 > count * 3 * 255 && distributionDifference * 20 > count * 3 * 2 * 9;
}

inline AmbientBarColor ambientFrameColor(const AmbientFramePixels& pixels) {
    std::array<uint32_t, 3> sum{};
    for (int row = kAmbientSampleHeight / 4; row < kAmbientSampleHeight * 3 / 4; ++row) {
        for (int col = 0; col < kAmbientSampleWidth; ++col) {
            const auto offset = static_cast<std::size_t>(row * kAmbientSampleWidth + col) * 4;
            for (std::size_t channel = 0; channel < 3; ++channel) sum[channel] += pixels[offset + channel];
        }
    }
    constexpr float scale = 1.0f / (255.0f * kAmbientSampleWidth * (kAmbientSampleHeight / 2));
    return {static_cast<float>(sum[0]) * scale, static_cast<float>(sum[1]) * scale, static_cast<float>(sum[2]) * scale};
}

class AmbientBarColorState {
public:
    using Clock = std::chrono::steady_clock;
    using TimePoint = Clock::time_point;

    [[nodiscard]] bool sampleDue(TimePoint now) const {
        return lastSample_ == TimePoint{} || now - lastSample_ >= kAmbientFrameInterval;
    }

    void noteSampleAttempt(TimePoint now) { lastSample_ = now; }

    // A completed GPU readback belongs to the current session only if its
    // capture timestamp matches the latest submitted request.
    bool addFrame(const AmbientFramePixels& pixels, TimePoint captured, TimePoint now) {
        if (captured == TimePoint{} || captured != lastSample_ || now - captured > kAmbientMaxSampleAge) return false;
        const bool cut = previousFrameTime_ != TimePoint{} && captured - previousFrameTime_ <= kAmbientMaxSampleAge &&
                         ambientSceneCut(previousFrame_, pixels);
        previousFrame_ = pixels;
        previousFrameTime_ = captured;
        if (cut) {
            samples_.fill({});
            nextSample_ = 1;
            sampleCount_ = 1;
            target_ = normalizedAmbientBarColor(ambientFrameColor(pixels));
            samples_[0] = target_;
            transitionStart_ = target_;
            display_ = target_;
            transitionStarted_ = {};
            lastColorSample_ = now;
        } else if (lastColorSample_ == TimePoint{} || now - lastColorSample_ >= std::chrono::seconds(1)) {
            addSample(ambientFrameColor(pixels), now);
            lastSample_ = captured;
        }
        return cut;
    }

    void invalidateFrameHistory() {
        lastSample_ = {};
        previousFrameTime_ = {};
    }

    void addSample(AmbientBarColor sample, TimePoint now) {
        transitionStart_ = displayColor(now);
        transitionStarted_ = now;
        samples_[nextSample_] = normalizedAmbientBarColor(sample);
        nextSample_ = (nextSample_ + 1) % samples_.size();
        sampleCount_ = std::min(sampleCount_ + 1, samples_.size());
        lastSample_ = now;
        lastColorSample_ = now;

        target_ = {};
        for (std::size_t i = 0; i < sampleCount_; ++i) {
            target_.r += samples_[i].r;
            target_.g += samples_[i].g;
            target_.b += samples_[i].b;
        }
        const float divisor = static_cast<float>(sampleCount_);
        target_.r /= divisor;
        target_.g /= divisor;
        target_.b /= divisor;
    }

    [[nodiscard]] AmbientBarColor displayColor(TimePoint now) {
        if (transitionStarted_ == TimePoint{}) return display_;
        const float elapsedSeconds =
            std::chrono::duration_cast<std::chrono::duration<float>>(now - transitionStarted_).count();
        const float progress = std::clamp(elapsedSeconds, 0.0f, 1.0f);
        const float blend = progress * progress * (3.0f - 2.0f * progress);
        display_.r = transitionStart_.r + (target_.r - transitionStart_.r) * blend;
        display_.g = transitionStart_.g + (target_.g - transitionStart_.g) * blend;
        display_.b = transitionStart_.b + (target_.b - transitionStart_.b) * blend;
        return display_;
    }

    void reset() {
        samples_.fill({});
        nextSample_ = 0;
        sampleCount_ = 0;
        invalidateFrameHistory();
        lastColorSample_ = {};
        transitionStarted_ = {};
        transitionStart_ = {};
        target_ = {};
        display_ = {};
    }

    [[nodiscard]] std::size_t sampleCount() const { return sampleCount_; }

    [[nodiscard]] AmbientBarColor targetColor() const { return target_; }

private:
    std::array<AmbientBarColor, 6> samples_{};
    std::size_t nextSample_ = 0;
    std::size_t sampleCount_ = 0;
    TimePoint lastSample_{};
    TimePoint lastColorSample_{};
    TimePoint previousFrameTime_{};
    AmbientFramePixels previousFrame_{};
    TimePoint transitionStarted_{};
    AmbientBarColor transitionStart_{};
    AmbientBarColor target_{};
    AmbientBarColor display_{};
};
