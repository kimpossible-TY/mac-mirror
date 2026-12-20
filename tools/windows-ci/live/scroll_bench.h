#pragma once

#include "predictive_scroll.h"
#include "scroll_compositor.h"
#include <mmsystem.h>

// A/B offscreen in one Windows process. Both controllers receive the same
// decoded pixels and arrival timestamp. Only the Mac knows the actual gain.
namespace {
constexpr unsigned kWidth = 640, kHeight = 400, kPitch = kWidth * 4;
constexpr ScrollRegion kFull{0, 0, kWidth, kHeight};
using Pixels = std::vector<uint8_t>;

#ifndef MIRROR_DESKTOP
uint64_t tick() {
    return std::chrono::duration_cast<std::chrono::milliseconds>(
        Clock::now().time_since_epoch()).count();
}

double elapsed(Clock::time_point start) {
    return std::chrono::duration<double,std::milli>(Clock::now()-start).count();
}

#endif

struct Measure {
    double first = 0, settled = 0;
    int draws = 0;
    int errors = 0;
};

// Use GPU readback rather than treating a changed offset as visible motion.
// This includes queueing and readback, excludes monitor scanout and VSync.
struct Surface {
    ID3D11DeviceContext* ctx;
    ID3D11Texture2D* tex;
    ID2D1RenderTarget* rt;
    ComPtr<ID3D11Texture2D> staging;
    ComPtr<ID2D1SolidColorBrush> brush;
    ComPtr<ID2D1Bitmap> latest, prior;
    EdgeBitmap edge;

    Surface(ID3D11Device* device, ID3D11DeviceContext* c, ID3D11Texture2D* t,
            ID2D1RenderTarget* r) : ctx(c), tex(t), rt(r) {
        D3D11_TEXTURE2D_DESC d{};
        tex->GetDesc(&d);
        d.Usage = D3D11_USAGE_STAGING;
        d.BindFlags = 0;
        d.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
        OK(device->CreateTexture2D(&d, nullptr, &staging));
        rt->SetDpi(96,96);
        OK(rt->CreateSolidColorBrush(D2D1::ColorF(0u), &brush));
        const auto fmt = D2D1::BitmapProperties(D2D1::PixelFormat(
            DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_IGNORE));
        for (auto* slot : {latest.GetAddressOf(), prior.GetAddressOf()}) {
            OK(rt->CreateBitmap(D2D1::SizeU(kWidth,kHeight),nullptr,0,&fmt,slot));
        }
    }

    void upload(const Pixels& frame) {
        latest.Swap(prior);
        OK(latest->CopyFromMemory(nullptr,frame.data(),kPitch));
    }

    void draw(ScrollController& controller, Measure& m, Clock::time_point t,
              const Pixels& before, const Pixels* final_frame) {
        auto rect = D2D1::RectF(0,0,kWidth,kHeight);
        auto bitmap = [&](ID2D1Bitmap* bmp, const D2D1_RECT_F& dst, const D2D1_RECT_F& src) {
            rt->DrawBitmap(bmp, dst, 1, D2D1_BITMAP_INTERPOLATION_MODE_LINEAR, src);
        };
        rt->BeginDraw();
        bitmap(latest.Get(), rect, rect);
        const auto& s = controller.state();
        if (s.active) {
            DrawScrollLayers(rt,brush.Get(),latest.Get(),prior.Get(),s,rect,rect,bitmap,
                             controller.edge().rows ? edge.Get() : nullptr);
        }
        OK(rt->EndDraw());
        ctx->CopyResource(staging.Get(),tex);
        D3D11_MAPPED_SUBRESOURCE map{};
        OK(ctx->Map(staging.Get(),0,D3D11_MAP_READ,0,&map));
        const double ready = elapsed(t);
        const auto* pixels = static_cast<const uint8_t*>(map.pData);
        ++m.draws;
        if (!m.first && !before.empty()) {
            // Ignore newly exposed borders and tiny color rounding changes.
            unsigned changes = 0;
            for (unsigned y=104; y<296; y+=2) {
                for (unsigned x=200; x<440; x+=2) {
                    int v = pixels[y*map.RowPitch+x*4+1];
                    if (std::abs(v - before[y*kPitch+x*4+1]) > 24) ++changes;
                }
            }
            if (changes >= 32) m.first = ready;
        }
        if (final_frame) {
            m.settled = ready;
            for (unsigned y=0; y<kHeight; ++y) {
                for (unsigned x=0; x<kWidth; ++x) {
                    if (std::memcmp(pixels+y*map.RowPitch+x*4,final_frame->data()+y*kPitch+x*4,3))
                        ++m.errors;
                }
            }
        }
        ctx->Unmap(staging.Get(),0);
        controller.OnPresented();
    }
};

void run_scroll(RfbSession& session, ID3D11Device* device, ID3D11DeviceContext* ctx,
                ID3D11Texture2D* tex, ID2D1RenderTarget* rt) {
    struct FineTimer {
        FineTimer() { REQUIRE(timeBeginPeriod(1) == TIMERR_NOERROR); }
        ~FineTimer() { timeEndPeriod(1); }
    } timer;
    Surface surface(device,ctx,tex,rt);
    ScrollController controllers[] = {ScrollController(false), ScrollController(true)};
    auto& prediction = controllers[1];
    uint64_t generation = 0;
    Pixels before;
    puts("step,action,rfb_ms,dy,estimate,peak,lead,off_residual,auto_residual,"
         "off_first_ms,auto_first_ms,off_settle_ms,auto_settle_ms,off_draws,auto_draws,off_errors,auto_errors"
#ifdef MIRROR_DESKTOP
         ",crc32,tile_rows,prior_gain,cold_estimate"
#endif
    );
#ifdef MIRROR_DESKTOP
    constexpr int actions=41, interval=21;
    ScrollController cold;
#else
    constexpr int actions=96, interval=6;
#endif
    for (int i=0; i<=actions; ++i) {
        if (i == 49) for (auto& c : controllers) c.Reset(); // cold start in both transport phases
        const bool tab = i%interval == 0;
#ifdef MIRROR_DESKTOP
        const auto& context = desktop_context[i>=21 ? 1 : 0];
        for (auto& c : controllers) c.SetContext(context.scroll_context,false,context.step_gain_milli,
            context.pixel_gain_milli,context.switch_window,context.connection_epoch);
        cold.SetContext(context.scroll_context,false);
#endif
        Measure m[2]{};
        const int order[] = {i%2,1-i%2};
        auto start = Clock::now();
        auto input = tick();
        if (i && tab) {
            for (auto& c : controllers) c.CancelPrediction();
#ifdef MIRROR_DESKTOP
            session.SendKeyEvent(rfb_keysym::kSuperL,true);
            session.SendKeyEvent(rfb_keysym::kTab,true);
            session.SendKeyEvent(rfb_keysym::kTab,false);
            session.SendKeyEvent(rfb_keysym::kSuperL,false);
#else
            session.EnqueueKeyTap(rfb_keysym::kTab);
#endif
        } else if (!tab) {
            const int units = i%6 == 4 ? 1 : -1;
            session.SendWheelEvent(320,200,units);
            for (auto& c : controllers)
                c.NotifyVerticalWheel(input,units,WheelSource::RfbSteps,320,200,before.data(),kWidth,kHeight,kPitch);
#ifdef MIRROR_DESKTOP
            cold.NotifyVerticalWheel(input,units,WheelSource::RfbSteps,320,200,before.data(),kWidth,kHeight,kPitch);
            surface.edge=UploadEdge(rt,prediction.edge());
#endif
        }
        const float estimate = prediction.estimate_pixels();
#ifdef MIRROR_DESKTOP
        const float cold_estimate = cold.estimate_pixels();
        const auto tile_rows = prediction.edge().rows;
        REQUIRE(!tile_rows || surface.edge);
#endif
        int peak = 0;
        uint64_t next = input;
        while (session.GetFrameGeneration() == generation) {
            const auto now = tick();
            REQUIRE(now-input < 20000);
            if (now >= next) {
                for (int j : order) {
                    auto& c = controllers[j];
                    if (c.Advance(now) || (!m[j].draws && c.IsAnimating()))
                        surface.draw(c,m[j],start,before,nullptr);
                }
                peak = std::max(peak,std::abs(prediction.shown_pixels()));
                next = now+8;
            }
            Sleep(1);
        }
        auto fb = session.LockFramebuffer();
        REQUIRE(fb.width == kWidth && fb.height == kHeight && fb.stride_bytes == kPitch && fb.pixels_bgra);
        generation = fb.generation;
        Pixels current(fb.pixels_bgra, fb.pixels_bgra+kPitch*kHeight);
        fb.lock.unlock();
        const double rfb = elapsed(start);
        const auto received = tick();
        surface.upload(current);
        if (!i) {
            surface.draw(controllers[0],m[0],start,before,&current);
            REQUIRE(!m[0].errors);
            before.swap(current);
            continue;
        }
#ifndef MIRROR_DESKTOP
        REQUIRE(current != before);
#endif
        const int lead = prediction.shown_pixels();
#ifdef MIRROR_DESKTOP
        cold.OnFrameUpdated(received,before.data(),current.data(),kWidth,kHeight,kPitch,kFull);
#endif
        float residual[2]{};
        for (int j : order) {
            auto& c = controllers[j];
            c.OnFrameUpdated(received,before.data(),current.data(),kWidth,kHeight,kPitch,kFull);
            residual[j] = c.state().offset_y;
        }
        for (int j : order) {
            auto& c = controllers[j];
            surface.draw(c,m[j],start,before,c.IsAnimating() ? nullptr : &current);
        }
        next = received + 8;
        while (!m[0].settled || !m[1].settled) {
            const auto now = tick();
            REQUIRE(now-received < 2000);
            if (now < next) { Sleep(1); continue; }
#ifdef MIRROR_DESKTOP
            cold.Advance(now);
#endif
            for (int j : order) {
                auto& c = controllers[j];
                if (m[j].settled) continue;
                c.Advance(now);
                surface.draw(c,m[j],start,before,c.IsAnimating() ? nullptr : &current);
            }
            next = now+8;
        }
        const int dy = tab ? 0 : ScrollMotionInterpolator::DetectVerticalTranslation(
            before.data(),current.data(),kWidth,kHeight,kPitch,kFull);
        printf("%d,%s,%.3f,%d,%.3f,%d,%d,%.1f,%.1f,%.3f,%.3f,%.3f,%.3f,%d,%d,%d,%d"
#ifdef MIRROR_DESKTOP
               ",%u,%u,%u,%.3f"
#endif
               "\n",
               i,tab?"switch":"scroll",rfb,dy,estimate,peak,lead,residual[0],residual[1],
               m[0].first,m[1].first,m[0].settled,m[1].settled,
               m[0].draws,m[1].draws,m[0].errors,m[1].errors
#ifdef MIRROR_DESKTOP
               ,static_cast<uint32_t>(mz_crc32(0,current.data(),current.size()))
               ,tile_rows,context.step_gain_milli,cold_estimate
#endif
               );
        fflush(stdout);
        before.swap(current);
        Sleep(65);
    }
}
} // namespace
