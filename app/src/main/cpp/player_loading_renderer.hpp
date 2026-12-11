#pragma once

#include <algorithm>
#include <cmath>
#include <optional>
#include <string_view>
#include <utility>

// Full-screen view shown while a stream is being found and opened, before the
// first frame plays. It replaces the playback timeline and transport controls,
// which mean nothing until there is video.
template <typename ColorLike> struct PlayerLoadingRenderStyle {
    ColorLike title{};
    ColorLike subtitle{};
    ColorLike stage{};
    ColorLike detail{};
    ColorLike hint{};
    ColorLike track{};
    ColorLike fill{};
};

struct PlayerLoadingRenderState {
    std::string_view title{};
    std::string_view subtitle{};
    std::string_view stage{};
    std::string_view detail{};
    std::string_view hint{};
    std::optional<float> progress = std::nullopt;
    float animationSeconds = 0.0f;
    float logicalWidth = 1920.0f;
    float logicalHeight = 1080.0f;
};

struct PlayerLoadingLayout {
    static constexpr float barWidth = 560.0f;
    static constexpr float barHeight = 6.0f;
    static constexpr float barY = 590.0f;
    static constexpr float logoY = 330.0f;
    static constexpr float logoMaxWidth = 620.0f;
    static constexpr float logoMaxHeight = 150.0f;
    static constexpr float titleCenterY = 420.0f;
    static constexpr float subtitleCenterY = 512.0f;
    static constexpr float stageCenterY = 642.0f;
    static constexpr float detailCenterY = 692.0f;
    static constexpr float hintCenterY = 990.0f;
    static constexpr float textMaxWidth = 1400.0f;
};

// Returns the filled span of the bar as {x, width}. Without real progress a
// short segment sweeps across the track so the screen never looks frozen.
inline std::pair<float, float> playerLoadingBarFill(float barX, float barWidth, std::optional<float> progress,
                                                    float animationSeconds) {
    if (progress) return {barX, barWidth * std::clamp(*progress, 0.0f, 1.0f)};
    constexpr float period = 1.8f;
    const float segment = barWidth * 0.3f;
    float t = std::fmod(std::max(0.0f, animationSeconds), period) / period;
    t = t * t * (3.0f - 2.0f * t);
    const float start = barX - segment + (barWidth + segment) * t;
    const float left = std::max(barX, start);
    const float right = std::min(barX + barWidth, start + segment);
    return {left, std::max(0.0f, right - left)};
}

template <typename RendererLike, typename ColorLike, typename DrawLogo, typename DrawCentered>
void renderPlayerLoading(RendererLike& renderer, const PlayerLoadingRenderState& state,
                         const PlayerLoadingRenderStyle<ColorLike>& style, DrawLogo&& drawLogo,
                         DrawCentered&& drawCentered) {
    using L = PlayerLoadingLayout;
    const float centerX = state.logicalWidth * 0.5f;

    const bool logo = drawLogo(centerX - L::logoMaxWidth * 0.5f, L::logoY, L::logoMaxWidth, L::logoMaxHeight);
    if (!logo && !state.title.empty()) drawCentered(L::titleCenterY, 3.8f, state.title, style.title, L::textMaxWidth);
    if (!state.subtitle.empty())
        drawCentered(L::subtitleCenterY, 2.15f, state.subtitle, style.subtitle, L::textMaxWidth);

    const float barX = centerX - L::barWidth * 0.5f;
    const float radius = L::barHeight * 0.5f;
    renderer.roundedRect(barX, L::barY, L::barWidth, L::barHeight, radius, style.track);
    const auto [fillX, fillWidth] = playerLoadingBarFill(barX, L::barWidth, state.progress, state.animationSeconds);
    if (fillWidth > 0.5f)
        renderer.roundedRect(fillX, L::barY, fillWidth, L::barHeight, std::min(radius, fillWidth * 0.5f), style.fill);

    if (!state.stage.empty()) drawCentered(L::stageCenterY, 2.0f, state.stage, style.stage, L::textMaxWidth);
    if (!state.detail.empty()) drawCentered(L::detailCenterY, 1.6f, state.detail, style.detail, L::textMaxWidth);
    if (!state.hint.empty()) drawCentered(L::hintCenterY, 1.5f, state.hint, style.hint, L::textMaxWidth);
}
