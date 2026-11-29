#include "player_idle_overlay.hpp"

#include <cassert>
#include <vector>

using namespace std::chrono_literals;

struct FakeRenderer {
    float dim = 0.0f;
    int gradients = 0;

    void rect(float, float, float w, float h, float alpha) {
        assert(w == 1920 && h == 1080);
        dim = alpha;
    }

    void verticalGradient(float, float, float, float, float, float) { ++gradients; }
};

int main() {
    PlayerIdleOverlay idle;
    const auto start = PlayerIdleOverlay::TimePoint{} + 1s;
    assert(idle.observe(false, start, start + 2h) == 0.0f);
    assert(idle.observe(true, start, start + 2h) == 0.0f);
    const auto paused = start + 2h;
    assert(idle.observe(true, start, paused + 59s) == 0.0f);
    assert(idle.observe(true, start, paused + 60s + 500ms) == 0.5f);
    assert(idle.observe(true, start, paused + 61s) == 1.0f);
    assert(idle.observe(true, paused + 62s, paused + 62s) == 0.0f);
    assert(idle.observe(false, start, paused + 3min) == 0.0f);
    assert(idle.observe(true, start, paused + 3min) == 0.0f);
    idle.reset();
    assert(idle.observe(true, start, paused + 4min) == 0.0f);

    FakeRenderer renderer;
    std::vector<std::string_view> labels;
    auto draw = [&](float right, float, float, std::string_view text, float, float) {
        assert(right == 1840);
        labels.push_back(text);
    };
    auto color = [](float, float, float, float alpha) { return alpha; };
    renderPlayerIdleOverlay(renderer, 1920, 1080, 0.0f, "9:37 PM", "Tue 24 Nov 2026", draw, color);
    assert(labels.empty());
    renderPlayerIdleOverlay(renderer, 1920, 1080, 1.0f, "9:37 PM", "Tue 24 Nov 2026", draw, color);
    assert(renderer.dim == 0.22f && renderer.gradients == 1);
    assert((labels == std::vector<std::string_view>{"9:37 PM", "Tue 24 Nov 2026"}));
}
