// Native CPU test of the Windows workload protocol. No desktop, GPU or user files.
#include "rfb_session.h"
#include "predictive_scroll.h"
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <stdexcept>
#include <thread>

using namespace mac_mirror;
using Clock = std::chrono::steady_clock;
#define REQUIRE(x) do { if (!(x)) throw std::runtime_error(#x); } while (false)
#define MIRROR_DESKTOP
#include "switch_bench.h"

struct CpuSurface {
    using Image = std::shared_ptr<Pixels>;
    Pixels last[2];
    Image copy(Rect) { return std::make_shared<Pixels>(last[1]); }
    double draw(int arm, const AppSwitchCache<Image>& cache, const Pixels* frame,
                Pixels& out, Clock::time_point start) {
        if (frame) last[arm] = *frame;
        out = cache.visible() ? *cache.image() : last[arm];
        if (cache.visible()) out[(width-1)*4] ^= 255;  // Stand in for the previous-frame badge.
        return elapsed(start);
    }
};

static void measureReading(RfbSession& session, CpuSurface& cpu, bool trained) {
    auto generation = session.GetFrameGeneration();
    ScrollController scroll;
    for (int i = 1; i <= 41; ++i) {
        const auto& ctx = desktop_context[i >= 21 ? 1 : 0];
        REQUIRE((ctx.step_gain_milli > 0) == trained);
        scroll.SetContext(ctx.scroll_context, false, ctx.step_gain_milli, 0,
                          ctx.switch_window, ctx.connection_epoch);
        const int units = i % 6 == 4 ? 1 : -1;
        if (i == 21) {
            session.SendKeyEvent(rfb_keysym::kSuperL, true);
            session.SendKeyEvent(rfb_keysym::kTab, true);
            session.SendKeyEvent(rfb_keysym::kTab, false);
            session.SendKeyEvent(rfb_keysym::kSuperL, false);
        } else {
            scroll.NotifyVerticalWheel(tick(), units, WheelSource::RfbSteps, 320, 200,
                                       cpu.last[1].data(), width, height, pitch);
            session.SendWheelEvent(320, 200, units);
        }
        const auto estimate = scroll.estimate_pixels();
        const auto rows = scroll.edge().rows;
        const auto start = tick();
        while (session.GetFrameGeneration() == generation) {
            REQUIRE(tick() - start < 10000);
            scroll.Advance(tick());
            scroll.OnPresented();
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
        }
        auto fb = session.LockFramebuffer();
        REQUIRE(fb.width == width && fb.height == height && fb.stride_bytes == pitch && fb.pixels_bgra);
        generation = fb.generation;
        Pixels frame(fb.pixels_bgra, fb.pixels_bgra + height*pitch);
        fb.lock.unlock();
        scroll.OnFrameUpdated(tick(), cpu.last[1].data(), frame.data(), width, height, pitch,
                              {0, 0, width, height});
        auto crc = static_cast<unsigned>(mz_crc32(0, frame.data(), frame.size()));
        std::printf("%d %.2f %d %u %u\n", i, estimate, scroll.state().last_dy, crc, unsigned(rows));
        std::fflush(stdout);
        cpu.last[1] = std::move(frame);
        while (scroll.IsAnimating()) {
            REQUIRE(tick() - start < 10000);
            scroll.Advance(tick());
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(65));
    }
}

int main(int argc, char** argv) {
    if (argc != 4) return 2;
    auto session = RfbSession::Create();
    ConnectionConfig cfg;
    cfg.host = "127.0.0.1";
    cfg.port = std::atoi(argv[1]);
    cfg.initial_quality = QualityMode::Sharp;
    SessionCallbacks cb;
    cb.on_error = [](const std::string& s, bool) { std::fprintf(stderr, "RFB: %s\n", s.c_str()); };
    if (!session->Start(cfg, cb)) return 2;
    int result = 0;
    try {
        CpuSurface cpu;
        measure_switch(*session, cpu, std::atoi(argv[2]));
        measureReading(*session, cpu, std::atoi(argv[3]) == 1);
    } catch (const std::exception& error) {
        std::fprintf(stderr, "FAIL %s\n", error.what());
        result = 1;
    }
    session->Stop();
    return result;
}
