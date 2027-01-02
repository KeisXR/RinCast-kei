#include <cstdio>
#include <limits>

#include "app/vr_frame_recovery.h"
#include "media/vr_queue_policy.h"

using rv::VrFrameRecovery;
using Action = VrFrameRecovery::Action;
constexpr int64_t ms = 1'000'000;

#define CHECK(expr) do { if (!(expr)) { std::fprintf(stderr, "Line %d: %s\n", __LINE__, #expr); return 1; } } while (0)

int main() {
    // A high-rate stream may deliver ten frames while the first keyframe
    // configures the decoder. Neither steady state nor desktop gets extra lag.
    CHECK(!rv::InputQueueFull(10, false, 70 * ms, 150 * ms));
    CHECK(rv::InputQueueFull(20, false, 100 * ms, 150 * ms));
    CHECK(rv::InputQueueFull(10, true, 70 * ms, 150 * ms));
    CHECK(rv::InputQueueFull(7, false, 150 * ms, 150 * ms));
    CHECK(rv::InputQueueFull(7, false, 40 * ms, 0));
    CHECK(!rv::InputQueueFull(6, false, 40 * ms, 0));

    // A presence or session change may be delivered in a single poll.
    VrFrameRecovery r;
    CHECK(!r.BeginDisplay(10 * ms, true, 1));
    CHECK(!r.BeginDisplay(20 * ms, false, 1));
    CHECK(!r.BeginDisplay(30 * ms, true, 1));
    CHECK(r.Fresh(15 * ms));
    CHECK(r.BeginDisplay(40 * ms, true, 2));
    CHECK(!r.Fresh(39 * ms));
    CHECK(r.Fresh(40 * ms));
    CHECK(!r.BeginDisplay(50 * ms, true, 2));
    // No session change, but xrWaitFrame stalled or shouldRender stayed false.
    CHECK(!r.BeginDisplay(490 * ms, false, 2));
    CHECK(r.BeginDisplay(500 * ms, true, 2));
    CHECK(!r.Fresh(499 * ms));
    CHECK(r.BeginDisplay(1500 * ms, true, 2));

    // A quiet PC warrants a retry, never a decoder restart. Normal display
    // progress disarms recovery; disabled desktop backgrounds do no work.
    CHECK(r.Check(ms, true, false, false, 0) == Action::None);
    CHECK(r.Check(181 * ms, true, false, false, 0) == Action::RequestFrame);
    CHECK(r.Check(201 * ms, true, false, false, 0) == Action::None);
    CHECK(r.Check(2000 * ms, true, false, false, 0) == Action::RequestFrame);
    CHECK(r.Check(2010 * ms, true, true, false, 0) == Action::None);
    CHECK(r.Check(3000 * ms, true, false, false, 0) == Action::None);
    CHECK(r.Check(4000 * ms, false, false, false, 4000 * ms) == Action::None);

    // One timeout followed by a good frame is harmless. A persistent
    // failure rebuilds only the swapchain, with a cooldown on repeated errors.
    CHECK(r.Check(ms, true, false, true, ms) == Action::None);
    CHECK(r.Check(11 * ms, true, true, false, 11 * ms) == Action::None);
    for (int i = 500; i < 700; i += 10)
        CHECK(r.Check(i * ms, true, false, true, i * ms) == Action::None);
    CHECK(r.Check(700 * ms, true, false, true, 700 * ms) == Action::RecreateSwapchain);
    CHECK(r.Check(710 * ms, true, false, true, 710 * ms) == Action::None);
    CHECK(r.Check(930 * ms, true, false, true, 930 * ms) == Action::None);

    // A timeout must not mask a subsequent decoder stall. Incoming packets
    // with no decoder output eventually trigger a local restart.
    r = {};
    CHECK(r.Check(ms, true, false, true, ms) == Action::None);
    int restarts = 0;
    for (int i = 10; i <= 2500; i += 10) {
        const auto a = r.Check(i * ms, true, false, false, i * ms);
        CHECK(a != Action::RecreateSwapchain);
        if (a == Action::RestartDecoder) ++restarts;
    }
    CHECK(restarts == 1);
    r = {};
    for (int i = 10; i <= 1800; i += 10) {
        r.Decoded();
        CHECK(r.Check(i * ms, true, false, false, i * ms) != Action::RestartDecoder);
    }

    rc::VrFrameMetadata meta{};
    for (auto& eye : meta.fovTan)
        for (float& v : eye) v = 1;
    CHECK(!rv::ValidVrProjection(meta));
    meta.renderPose.orientation[3] = 1;
    CHECK(rv::ValidVrProjection(meta));
    meta.fovTan[0][0] = -1;
    CHECK(!rv::ValidVrProjection(meta));
    meta.fovTan[0][0] = 1;
    meta.renderPose.position[2] = std::numeric_limits<float>::quiet_NaN();
    CHECK(!rv::ValidVrProjection(meta));
    return 0;
}
