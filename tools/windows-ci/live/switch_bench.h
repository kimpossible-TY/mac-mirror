#pragma once
#include "app_switch.h"
#include "miniz.h"
#include <cstring>
#include <map>

#ifdef _WIN32
#include "app_switch_compositor.h"
#include <mmsystem.h>
#endif

namespace {
#ifdef MIRROR_DESKTOP
static RemoteTextContext desktop_context[2];
#endif
using Pixels = std::vector<uint8_t>;
constexpr unsigned width = 640, height = 400, pitch = width*4;
double elapsed(Clock::time_point t) {
    return std::chrono::duration<double,std::milli>(Clock::now()-t).count();
}
uint64_t tick() { return TextHelperClient::SteadyNowMs(); }

#ifdef _WIN32
// Both arms share a decoder but have independent D2D frame textures.
// Completion is a readable L4 surface, not Present or a physical scanout.
struct SwitchSurface {
    using Image = WindowBitmap;
    ID3D11DeviceContext* ctx;
    ID3D11Texture2D* target;
    ID2D1RenderTarget* rt;
    ComPtr<ID3D11Texture2D> staging;
    ComPtr<ID2D1SolidColorBrush> brush;
    ComPtr<IDWriteFactory> factory;
    ComPtr<IDWriteTextFormat> font;
    WindowBitmap live[2];

    SwitchSurface(ID3D11Device* device, ID3D11DeviceContext* c, ID3D11Texture2D* texture,
                  ID2D1RenderTarget* r) : ctx(c),target(texture),rt(r) {
        D3D11_TEXTURE2D_DESC d{};
        target->GetDesc(&d);
        d.Usage = D3D11_USAGE_STAGING;
        d.BindFlags = 0;
        d.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
        OK(device->CreateTexture2D(&d,nullptr,&staging));
        rt->SetDpi(96,96);
        OK(rt->CreateSolidColorBrush(D2D1::ColorF(0u),&brush));
        OK(DWriteCreateFactory(DWRITE_FACTORY_TYPE_SHARED,__uuidof(IDWriteFactory),
                               reinterpret_cast<IUnknown**>(factory.GetAddressOf())));
        OK(factory->CreateTextFormat(L"Segoe UI",nullptr,DWRITE_FONT_WEIGHT_NORMAL,DWRITE_FONT_STYLE_NORMAL,
                                     DWRITE_FONT_STRETCH_NORMAL,12,L"ko-KR",&font));
        auto fmt = D2D1::BitmapProperties(D2D1::PixelFormat(d.Format,D2D1_ALPHA_MODE_IGNORE));
        for (auto& bmp : live) OK(rt->CreateBitmap(D2D1::SizeU(width,height),nullptr,0,&fmt,&bmp));
    }
    Image copy(Rect rect) { return CopyAppWindow(rt,live[1].Get(),rect); }

    double draw(int arm, const GpuAppSwitch& state, const Pixels* upload, Pixels& result,
                Clock::time_point start) {
        if (upload) OK(live[arm]->CopyFromMemory(nullptr,upload->data(),pitch));
        auto full = D2D1::RectF(0,0,width,height);
        rt->BeginDraw();
        rt->DrawBitmap(live[arm].Get(),full,1,D2D1_BITMAP_INTERPOLATION_MODE_LINEAR,full);
        const bool preview = DrawAppPreview(rt,brush.Get(),font.Get(),state,full,full);
        OK(rt->EndDraw());
        REQUIRE(preview == state.visible());
        ctx->CopyResource(staging.Get(),target);
        D3D11_MAPPED_SUBRESOURCE map{};
        OK(ctx->Map(staging.Get(),0,D3D11_MAP_READ,0,&map));
        const double ms = elapsed(start);
        result.resize(height*pitch);
        for (unsigned y=0;y<height;y++)
            std::memcpy(result.data()+y*pitch,static_cast<uint8_t*>(map.pData)+y*map.RowPitch,pitch);
        ctx->Unmap(staging.Get(),0);
        return ms;
    }
};
#endif

// A readback must match the RGB of the last certified window. The small
// local badge is intentionally different. Check the rest of the desktop too.
int differences(const Pixels& left, const Pixels& right, bool exclude_badge = false) {
    REQUIRE(left.size()==height*pitch && right.size()==left.size());
    int errors=0;
    for (unsigned y=0;y<height;y++) for (unsigned x=0;x<width;x++) {
        if (exclude_badge && x>=width-92 && y<24) continue;
        const unsigned pos=y*pitch+4*x;
        if (std::memcmp(left.data()+pos,right.data()+pos,3)) ++errors;
    }
    return errors;
}

template<class Surface>
void measure_switch(RfbSession& session, Surface& surface, uint16_t helper_port) {
    TextHelperClient helper;
    helper.Start("127.0.0.1",helper_port,"");
    using Cache=AppSwitchCache<typename Surface::Image>;
    Cache off(false), on(true);
    std::map<uint32_t,Pixels> certified; // test oracle only, never passed to the predictor
    uint64_t gen=0;
    puts("step,action,from_app,predicted,actual,window,focus_ms,rfb_ms,copy_ms,preview_ms,expired,preview_errors,changed_pixels,off_ms,auto_ms,off_errors,auto_errors,crc32,cache_bytes,badge_pixels");
#ifdef MIRROR_DESKTOP
    constexpr int steps=16, keyboard=16;
#else
    constexpr int steps=44, keyboard=10;
#endif
    for (int i=0;i<=steps;++i) {
        const bool tab = i<=keyboard;
        const auto intent=tab ? SwitchIntent::CommandTab : SwitchIntent::OutsideClick;
        const auto from=on.current().app;
        const auto start=Clock::now();
        uint32_t predicted=0;
        double copy_ms=0;
        if (i) {
            REQUIRE(from && !on.waiting());
            on.Begin(intent,tick(),gen,[&](Rect r){return surface.copy(r);});
            copy_ms=elapsed(start);
            predicted=on.predicted();
            if (tab) {
                session.SendKeyEvent(rfb_keysym::kSuperL,true);
                session.SendKeyEvent(rfb_keysym::kTab,true);
                session.SendKeyEvent(rfb_keysym::kTab,false);
                on.Commit(tick(),gen);
                session.SendKeyEvent(rfb_keysym::kSuperL,false);
            } else {
                // A-B-A-C-A, then deviate after learning. The model never sees x.
                uint16_t x=i%2==0 ? 100 : i%4==3 && i!=35 ? 320 : 520;
                REQUIRE(!on.current().contains(x,390));
                session.SendPointerEvent(x,390,rfb_button::kLeft);
                session.SendPointerEvent(x,390,0);
            }
        }
        double focus=0,rfb=0,preview=0,final[2]{};
        int expired=0,preview_errors=0,badge=0,changed=0,errors[2]{};
        Pixels cached,frame,result;
        AppWindow actual;
        while (!rfb || !focus) {
            REQUIRE(elapsed(start)<20000);
            auto context=helper.GetSnapshot(1800);
            auto view=FocusedWindow(context,width,height);
            const auto current_gen=session.GetFrameGeneration();
            if (!focus && view.app && view.app!=from) {
#ifdef MIRROR_DESKTOP
                desktop_context[i%2]=context;
#endif
                actual=view;
                focus=elapsed(start);
            }
            const bool was_visible=on.visible();
            on.Observe(view,tick(),current_gen);
            if (current_gen!=gen) {
                REQUIRE(!on.visible() && !rfb);
                auto fb=session.LockFramebuffer();
                REQUIRE(fb.width==width && fb.height==height && fb.stride_bytes==pitch && fb.pixels_bgra);
                gen=fb.generation;
                frame.assign(fb.pixels_bgra,fb.pixels_bgra+height*pitch);
                fb.lock.unlock();
                rfb=elapsed(start);
                // Alternate order and time each arm independently, excluding
                // validation loops and the other arm's draw from its latency.
                for (int n=0;n<2;n++) {
                    int arm=(i+n)%2;
                    auto begin=Clock::now();
                    final[arm]=rfb+surface.draw(arm,arm ? on : off,&frame,result,begin);
                    errors[arm]=differences(result,frame);
                }
            } else if (on.visible() && !preview) {
                REQUIRE(focus && !rfb && predicted==actual.app && certified.count(actual.app));
                preview=surface.draw(1,on,nullptr,cached,start);
                const auto& last=certified.at(actual.app);
                preview_errors=differences(cached,last,true);
                badge=differences(cached,last)-preview_errors;
                REQUIRE(differences(cached,certified.at(from),true)>100);
            } else if (was_visible && !on.visible() && !rfb) {
                expired=1;
                surface.draw(1,on,nullptr,result,start);
                REQUIRE(!differences(result,certified.at(from)));
            }
            if (!rfb || !focus) std::this_thread::sleep_for(std::chrono::milliseconds(5));
        }
        REQUIRE(!on.visible() && !off.visible() && actual==on.current());
        if (preview) changed=differences(cached,frame,true);
        for (size_t p=3;p<frame.size();p+=4) frame[p]=0;
        const auto checksum=static_cast<uint32_t>(mz_crc32(0,frame.data(),frame.size()));
        certified[actual.app]=frame;
        printf("%d,%s,%u,%u,%u,%u,%.3f,%.3f,%.4f,%.3f,%d,%d,%d,%.3f,%.3f,%d,%d,%u,%llu,%d\n",
               i,!i?"start":tab?"tab":"click",from,predicted,actual.app,actual.window,focus,rfb,
               copy_ms,preview,expired,preview_errors,changed,final[0],final[1],errors[0],errors[1],
               checksum,static_cast<unsigned long long>(on.bytes()),badge);
        fflush(stdout);
        std::this_thread::sleep_for(std::chrono::milliseconds(140));
    }
    helper.Stop();
}
#ifdef _WIN32
void run_switch(RfbSession& session, ID3D11Device* device, ID3D11DeviceContext* ctx,
                ID3D11Texture2D* tex, ID2D1RenderTarget* rt) {
    SwitchSurface surface(device,ctx,tex,rt);
    timeBeginPeriod(1);
    measure_switch(session,surface,45902);
    timeEndPeriod(1);
}
#endif
}
