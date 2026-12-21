// SPDX-License-Identifier: BSD-2-Clause-Patent
// Host ASan+UBSan unit tests for runtime 60Hz/120Hz VSync pacing policy (NativeVsyncPolicy.h).
#include <cstdio>
#include <cstdlib>
#include <cstdint>

#include "../../UniXNU/drivers/GopFramebuffer/NativeVsyncPolicy.h"

namespace {

static unsigned gChecks = 0;
#define CHECK(expr)                                                                 \
    do {                                                                            \
        if (!(expr)) {                                                              \
            std::fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #expr);    \
            std::exit(1);                                                           \
        }                                                                           \
        ++gChecks;                                                                  \
    } while (0)

static void testAllowedRatesAndDefaults() {
    CHECK(native_vsync::isAllowedRuntimeHz(60u));
    CHECK(native_vsync::isAllowedRuntimeHz(120u));
    CHECK(!native_vsync::isAllowedRuntimeHz(0u));
    CHECK(!native_vsync::isAllowedRuntimeHz(30u));
    CHECK(!native_vsync::isAllowedRuntimeHz(59u));
    CHECK(!native_vsync::isAllowedRuntimeHz(61u));
    CHECK(!native_vsync::isAllowedRuntimeHz(90u));
    CHECK(!native_vsync::isAllowedRuntimeHz(119u));
    CHECK(!native_vsync::isAllowedRuntimeHz(144u));
    CHECK(!native_vsync::isAllowedRuntimeHz(240u));
    CHECK(!native_vsync::isAllowedRuntimeHz(0xffffffffu));

    CHECK(native_vsync::initialRuntimeHz(60u) == 60u);
    CHECK(native_vsync::initialRuntimeHz(120u) == 120u);
    CHECK(native_vsync::initialRuntimeHz(0u) == 120u);
    CHECK(native_vsync::initialRuntimeHz(90u) == 120u);
    CHECK(native_vsync::initialRuntimeHz(144u) == 120u);
}

static void testIntervalCalculations() {
    CHECK(native_vsync::intervalNs(60u) == 16666666ull);
    CHECK(native_vsync::intervalNs(120u) == 8333333ull);
    CHECK(native_vsync::intervalNs(0u) == 0ull);
    CHECK(native_vsync::intervalNs(241u) == 0ull);

    const uint64_t q60 = native_vsync::intervalQ32(60u);
    const uint64_t q120 = native_vsync::intervalQ32(120u);
    CHECK(q60 == (1ull << 32) / 60u);
    CHECK(q120 == (1ull << 32) / 120u);
    // Converting 32.32 back to ns matches within 1 ns
    CHECK(((q60 * 1000000000ull) >> 32) == 16666666ull);
    CHECK(((q120 * 1000000000ull) >> 32) == 8333333ull);
    CHECK(native_vsync::intervalQ32(0u) == 0ull);
    CHECK(native_vsync::intervalQ32(241u) == 0ull);
}

static void testHwVblankDecimation() {
    // Simulated 24 MHz timebase: 120 Hz = 200,000 ticks (~8.333 ms), 60 Hz = 400,000 ticks (~16.667 ms)
    const uint64_t step120 = 200000ull;
    const uint64_t step60  = 400000ull;

    // At 120 Hz target: every 120 Hz HW VBlank delivers
    uint64_t last = 0;
    unsigned delivered120 = 0;
    for (unsigned i = 1; i <= 20; ++i) {
        const uint64_t now = i * step120;
        if (native_vsync::shouldDeliverHwVblank(now, last, step120)) {
            last = now;
            ++delivered120;
        }
    }
    CHECK(delivered120 == 20u);

    // At 60 Hz target on 120 Hz panel: exactly half (10 of 20) HW VBlanks deliver
    last = 0;
    unsigned delivered60 = 0;
    for (unsigned i = 1; i <= 20; ++i) {
        const uint64_t now = i * step120;
        if (native_vsync::shouldDeliverHwVblank(now, last, step60)) {
            last = now;
            ++delivered60;
        }
    }
    CHECK(delivered60 == 10u);

    // Non-monotonic / backwards timestamp rejected
    CHECK(!native_vsync::shouldDeliverHwVblank(1000ull, 1000ull, step60));
    CHECK(!native_vsync::shouldDeliverHwVblank(999ull, 1000ull, step60));
}

static void testSwapCadencePacing() {
    const uint64_t step120 = 200000ull;
    const uint64_t step60  = 400000ull;

    // At 120 Hz (currentHz == bootHz): never throttles
    CHECK(native_vsync::swapPaceDeadline(1050000ull, 1000000ull, step120, 120u, 120u) == 0ull);
    // First frame (lastPresentAbs == 0): never throttles
    CHECK(native_vsync::swapPaceDeadline(1050000ull, 0ull, step60, 60u, 120u) == 0ull);
    // At 60 Hz on 120 Hz boot panel: swap arriving 8.33 ms after previous defers to +16.67 ms
    CHECK(native_vsync::swapPaceDeadline(1000000ull + step120, 1000000ull, step60, 60u, 120u) == 1000000ull + step60);
    // Just under 12.5% jitter boundary (14.58 ms = 350,000 ticks) still defers
    CHECK(native_vsync::swapPaceDeadline(1000000ull + (step60 - (step60 >> 3)) - 1ull, 1000000ull, step60, 60u, 120u) == 1000000ull + step60);
    // Slightly early 60 Hz HW VBlank within 12.5% jitter margin (e.g. 15.0 ms = 360,000 ticks) proceeds immediately (no 30 FPS drop)
    CHECK(native_vsync::swapPaceDeadline(1000000ull + (step60 - (step60 >> 3)), 1000000ull, step60, 60u, 120u) == 0ull);
    CHECK(native_vsync::swapPaceDeadline(1000000ull + 360000ull, 1000000ull, step60, 60u, 120u) == 0ull);
    // Once full 16.67 ms has elapsed: proceeds immediately
    CHECK(native_vsync::swapPaceDeadline(1000000ull + step60, 1000000ull, step60, 60u, 120u) == 0ull);
    CHECK(native_vsync::swapPaceDeadline(1000000ull + step60 + 5000ull, 1000000ull, step60, 60u, 120u) == 0ull);
    // Clock wrap/backwards guard: never stalls
    CHECK(native_vsync::swapPaceDeadline(999999ull, 1000000ull, step60, 60u, 120u) == 0ull);
}

static void testDirectPipelineAndTimingIds() {
    // Direct back-to-back staging enabled at full 120 Hz, disabled when decimating to 60 Hz on 120 Hz boot panel
    CHECK(native_vsync::shouldPipelineDirect(120u, 120u));
    CHECK(native_vsync::shouldPipelineDirect(60u, 60u));
    CHECK(!native_vsync::shouldPipelineDirect(60u, 120u));
    CHECK(native_vsync::shouldPipelineDirect(0u, 120u));
    CHECK(native_vsync::shouldPipelineDirect(60u, 0u));

    // Dual-mode TimingElements ID -> Hz mapping (inner 1000/1002, outer 1001/1002)
    CHECK(native_vsync::timingIdToHz(1000u, 1000u, 1001u, 1002u, 120u) == 120u);
    CHECK(native_vsync::timingIdToHz(1001u, 1000u, 1001u, 1002u, 120u) == 120u);
    CHECK(native_vsync::timingIdToHz(1002u, 1000u, 1001u, 1002u, 120u) == 60u);
    CHECK(native_vsync::timingIdToHz(1000u, 1000u, 1001u, 1002u, 60u) == 60u);
    CHECK(native_vsync::timingIdToHz(1000u, 1000u, 1001u, 1002u, 0u) == 120u);
    CHECK(native_vsync::timingIdToHz(999u, 1000u, 1001u, 1002u, 120u) == 0u);
    CHECK(native_vsync::timingIdToHz(1003u, 1000u, 1001u, 1002u, 120u) == 0u);
}

}  // namespace

int main() {
    testAllowedRatesAndDefaults();
    testIntervalCalculations();
    testHwVblankDecimation();
    testSwapCadencePacing();
    testDirectPipelineAndTimingIds();
    std::printf("babylon_vsync_host_test: ALL 5 SUITES PASS (%u checks)\n", gChecks);
    return 0;
}
