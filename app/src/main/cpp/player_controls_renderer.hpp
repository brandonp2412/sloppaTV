#pragma once

#include "player_screen.hpp"
#include "ui_icons.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <numeric>
#include <string>
#include <string_view>

template <typename ColorLike> struct PlayerControlsRenderStyle {
    ColorLike text{};
    ColorLike muted{};
    ColorLike focused{};
};

struct PlayerControlsRenderState {
    bool paused = false;
    PlayerControl selection = PlayerControl::PlayPause;
    float logicalWidth = 1920.0f;
    std::string audioTrackLabel;
    std::string subtitleTrackLabel;
    bool subtitleOffsetAvailable = false;
    bool nextEpisodeAvailable = true;
};

template <typename RendererLike, typename ColorLike, typename DrawButton, typename FitScale, typename MaterialLabel>
void renderPlayerControls(RendererLike& renderer, const PlayerControlsRenderState& state,
                          const PlayerControlsRenderStyle<ColorLike>& style, DrawButton&& drawButton,
                          FitScale&& fitScale, MaterialLabel&& materialLabel) {
    constexpr std::array<float, 6> controlWidths{94.0f, 94.0f, 94.0f, 298.0f, 340.0f, 178.0f};
    constexpr float controlHeight = 66.0f;
    constexpr float controlGap = 20.0f;
    constexpr float controlY = 925.0f;
    // Slots follow PlayerControl order; unavailable controls are left out and the rest re-centre.
    std::array<std::size_t, 6> slots{};
    std::size_t controlCount = 0;
    for (std::size_t slot = 0; slot < controlWidths.size(); ++slot) {
        if (slot == static_cast<std::size_t>(PlayerControl::NextEpisode) && !state.nextEpisodeAvailable) continue;
        if (slot == static_cast<std::size_t>(PlayerControl::SubtitleOffset) && !state.subtitleOffsetAvailable) continue;
        slots[controlCount++] = slot;
    }
    float controlGroupWidth = controlGap * static_cast<float>(controlCount - 1);
    for (std::size_t n = 0; n < controlCount; ++n) controlGroupWidth += controlWidths[slots[n]];
    float x = (state.logicalWidth - controlGroupWidth) * 0.5f;

    for (std::size_t n = 0; n < controlCount; ++n) {
        const std::size_t i = slots[n];
        const bool selected = i == static_cast<std::size_t>(state.selection);
        const auto tint = selected ? style.focused : style.muted;
        const auto bounds = drawButton(x, controlY, controlWidths[i], controlHeight, selected, i == 1);
        const float iconCenterX = std::round(bounds[0] + bounds[2] * 0.5f);
        const float iconCenterY = std::round(bounds[1] + bounds[3] * 0.5f);

        if (i == 0 || i == 2) {
            ui_icons::skip(renderer, iconCenterX - 20.0f, iconCenterY - 20.0f, 40.0f, i == 2, tint);
        } else if (i == 1) {
            renderer.icon(state.paused ? ui_icons::Glyph::Play : ui_icons::Glyph::Pause, iconCenterX - 20.0f,
                          iconCenterY - 20.0f, 40.0f, tint);
        } else if (i == 3) {
            constexpr float iconWidth = 36.0f;
            constexpr float gap = 14.0f;
            const std::string label = "Audio  " + std::string(materialLabel(state.audioTrackLabel));
            const float textAvailableWidth = std::max(1.0f, bounds[2] - 78.0f);
            const float labelScale = fitScale(1.45f, label, textAvailableWidth, bounds[3] - 8.0f);
            const float textWidth = renderer.textWidth(labelScale, label);
            const float groupWidth = iconWidth + gap + textWidth;
            const float iconX = bounds[0] + (bounds[2] - groupWidth) * 0.5f;
            ui_icons::audio(renderer, iconX, iconCenterY - 18.0f, iconWidth, tint);
            renderer.textVerticallyCentered(iconX + iconWidth + gap, bounds[1], bounds[3], labelScale, label, tint);
        } else if (i == 4) {
            constexpr float iconWidth = 36.0f;
            constexpr float gap = 14.0f;
            const std::string label = "Subtitles  " + std::string(materialLabel(state.subtitleTrackLabel));
            const float textAvailableWidth = std::max(1.0f, bounds[2] - 86.0f);
            const float labelScale = fitScale(1.45f, label, textAvailableWidth, bounds[3] - 8.0f);
            const float textWidth = renderer.textWidth(labelScale, label);
            const float groupWidth = iconWidth + gap + textWidth;
            const float iconX = bounds[0] + (bounds[2] - groupWidth) * 0.5f;
            ui_icons::subtitles(renderer, iconX, iconCenterY - 18.0f, iconWidth, tint);
            renderer.textVerticallyCentered(iconX + iconWidth + gap, bounds[1], bounds[3], labelScale, label, tint);
        } else {
            constexpr float iconWidth = 30.0f;
            constexpr float gap = 10.0f;
            const std::string label = "Offset";
            const float textWidth = renderer.textWidth(1.45f, label);
            const float iconX = bounds[0] + (bounds[2] - iconWidth - gap - textWidth) * 0.5f;
            renderer.icon(ui_icons::Glyph::Clock, iconX, iconCenterY - iconWidth * 0.5f, iconWidth, tint);
            renderer.textVerticallyCentered(iconX + iconWidth + gap, bounds[1], bounds[3], 1.45f, label, tint);
        }

        x += controlWidths[i] + controlGap;
    }
}
