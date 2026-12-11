#include "player_loading_renderer.hpp"

#include <cassert>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace {
struct TestColor {
    int value = 0;
};

struct RectCall {
    float x = 0.0f;
    float y = 0.0f;
    float w = 0.0f;
    float h = 0.0f;
    int color = 0;
};

struct FakeRenderer {
    void roundedRect(float x, float y, float w, float h, float, TestColor color) {
        rects.push_back({x, y, w, h, color.value});
    }

    std::vector<RectCall> rects;
};

struct LineCall {
    float centerY = 0.0f;
    std::string value;
    int color = 0;
};

const PlayerLoadingRenderStyle<TestColor> kStyle{
    .title = {1},
    .subtitle = {2},
    .stage = {3},
    .detail = {4},
    .hint = {5},
    .track = {6},
    .fill = {7},
};
} // namespace

int main() {
    // Determinate progress fills the bar from its left edge.
    {
        const auto [x, width] = playerLoadingBarFill(100.0f, 500.0f, 0.4f, 0.0f);
        assert(x == 100.0f && width == 200.0f);
        const auto [cx, cw] = playerLoadingBarFill(100.0f, 500.0f, 1.7f, 0.0f);
        assert(cx == 100.0f && cw == 500.0f);
    }
    // Without progress a segment sweeps inside the track and never leaves it.
    {
        bool sawMovement = false;
        float lastX = -1.0f;
        for (int i = 0; i < 40; ++i) {
            const auto [x, width] = playerLoadingBarFill(100.0f, 500.0f, std::nullopt, static_cast<float>(i) * 0.05f);
            assert(x >= 100.0f && x + width <= 600.0f + 0.01f);
            assert(width <= 150.0f + 0.01f);
            if (lastX >= 0.0f && x != lastX) sawMovement = true;
            lastX = x;
        }
        assert(sawMovement);
    }
    // Title falls back to text when no logo is available; every line is drawn
    // in its own row and the track sits under the fill.
    {
        FakeRenderer renderer;
        std::vector<LineCall> lines;
        renderPlayerLoading(
            renderer,
            PlayerLoadingRenderState{
                .title = "90210",
                .subtitle = "S1E4  The Bubble",
                .stage = "Trying source 2 of 5",
                .detail = "About 15 seconds left",
                .hint = "Press Back to cancel",
                .progress = 0.5f,
            },
            kStyle, [](float, float, float, float) { return false; },
            [&lines](float centerY, float, std::string_view value, TestColor color, float) {
                lines.push_back({centerY, std::string(value), color.value});
            });
        assert(lines.size() == 5);
        assert(lines[0].value == "90210" && lines[0].color == 1);
        assert(lines[2].value == "Trying source 2 of 5" && lines[2].color == 3);
        assert(lines[4].value == "Press Back to cancel" && lines[4].color == 5);
        for (std::size_t i = 1; i < lines.size(); ++i) assert(lines[i].centerY > lines[i - 1].centerY);
        assert(renderer.rects.size() == 2);
        assert(renderer.rects[0].color == 6 && renderer.rects[1].color == 7);
        assert(renderer.rects[1].w * 2.0f == renderer.rects[0].w);
        // Track is centred on the canvas.
        assert(renderer.rects[0].x * 2.0f + renderer.rects[0].w == 1920.0f);
    }
    // A logo replaces the title text, and empty lines are skipped.
    {
        FakeRenderer renderer;
        std::vector<LineCall> lines;
        renderPlayerLoading(
            renderer, PlayerLoadingRenderState{.title = "Movie", .stage = "Loading"}, kStyle,
            [](float, float, float, float) { return true; },
            [&lines](float centerY, float, std::string_view value, TestColor color, float) {
                lines.push_back({centerY, std::string(value), color.value});
            });
        assert(lines.size() == 1 && lines[0].value == "Loading");
    }
    return 0;
}
