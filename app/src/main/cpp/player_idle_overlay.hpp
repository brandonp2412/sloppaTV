#pragma once

#include <algorithm>
#include <chrono>
#include <optional>
#include <string_view>

class PlayerIdleOverlay {
public:
    using Clock = std::chrono::steady_clock;
    using TimePoint = Clock::time_point;
    static constexpr auto delay = std::chrono::minutes(1);
    static constexpr auto fadeDuration = std::chrono::seconds(1);

    void reset() { pausedSince_.reset(); }

    float observe(bool eligible, TimePoint lastInteraction, TimePoint now) {
        if (!eligible) {
            reset();
            return 0.0f;
        }
        if (!pausedSince_) pausedSince_ = now;
        const auto idle = now - std::max(*pausedSince_, lastInteraction);
        return std::clamp(std::chrono::duration<float>(idle - delay).count() /
                              std::chrono::duration<float>(fadeDuration).count(),
                          0.0f, 1.0f);
    }

private:
    std::optional<TimePoint> pausedSince_;
};

template <typename RendererLike, typename DrawRightAligned, typename MakeColor>
void renderPlayerIdleOverlay(RendererLike& renderer, float width, float height, float opacity, std::string_view clock,
                             std::string_view date, DrawRightAligned&& drawRightAligned, MakeColor&& color) {
    if (opacity <= 0.0f) return;
    renderer.rect(0.0f, 0.0f, width, height, color(0.0f, 0.0f, 0.0f, 0.22f * opacity));
    renderer.verticalGradient(0.0f, 0.0f, width, 190.0f, color(0.0f, 0.0f, 0.0f, 0.32f * opacity),
                              color(0.0f, 0.0f, 0.0f, 0.0f));
    drawRightAligned(width - 80.0f, 46.0f, 3.5f, clock, color(1.0f, 1.0f, 1.0f, opacity), 600.0f);
    drawRightAligned(width - 80.0f, 101.0f, 1.9f, date, color(1.0f, 1.0f, 1.0f, 0.85f * opacity), 600.0f);
}
