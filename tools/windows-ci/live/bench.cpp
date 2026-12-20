#include <winsock2.h>
#include "d3d_frame_interpolator.h"
#include "scroll_smoother.h"
#include <wrl/client.h>
#include <chrono>
#include <cstdio>
#include <thread>
#include <stdexcept>
#include <string>
using namespace mac_mirror;
using Microsoft::WRL::ComPtr;
using Clock = std::chrono::steady_clock;
#define REQUIRE(x) do { if (!(x)) throw std::runtime_error(#x); } while(false)
#define OK(x) REQUIRE(SUCCEEDED(x))

#ifdef MIRROR_DESKTOP
#define MIRROR_SWITCH_AB
#endif
#ifdef MIRROR_SCROLL_AB
#include "scroll_bench.h"
#elif defined(MIRROR_SWITCH_AB)
#include "switch_bench.h"
#ifdef MIRROR_DESKTOP
#include "scroll_bench.h"
#endif
#endif

static void run() {
    ComPtr<IDXGIFactory1> factory;
    OK(CreateDXGIFactory1(IID_PPV_ARGS(&factory)));
    ComPtr<IDXGIAdapter1> adapter;
    DXGI_ADAPTER_DESC1 desc{};
    for (UINT i=0;;i++) {
        OK(factory->EnumAdapters1(i,adapter.ReleaseAndGetAddressOf()));
        OK(adapter->GetDesc1(&desc));
        if (desc.VendorId==0x10de && wcsstr(desc.Description,L"L4")) break;
    }
    ComPtr<ID3D11Device> device;
    ComPtr<ID3D11DeviceContext> ctx;
    OK(D3D11CreateDevice(adapter.Get(),D3D_DRIVER_TYPE_UNKNOWN,nullptr,D3D11_CREATE_DEVICE_BGRA_SUPPORT,
        nullptr,0,D3D11_SDK_VERSION,&device,nullptr,&ctx));
    ComPtr<ID2D1Factory> d2d;
    OK(D2D1CreateFactory(D2D1_FACTORY_TYPE_SINGLE_THREADED,d2d.GetAddressOf()));
    D3D11_TEXTURE2D_DESC td{};
    td.Width=640; td.Height=400; td.MipLevels=td.ArraySize=td.SampleDesc.Count=1;
    td.Format=DXGI_FORMAT_B8G8R8A8_UNORM; td.BindFlags=D3D11_BIND_RENDER_TARGET;
    ComPtr<ID3D11Texture2D> tex;
    OK(device->CreateTexture2D(&td,nullptr,&tex));
    ComPtr<IDXGISurface> surface;
    OK(tex.As(&surface));
    ComPtr<ID2D1RenderTarget> rt;
    auto props=D2D1::RenderTargetProperties(D2D1_RENDER_TARGET_TYPE_DEFAULT,
        D2D1::PixelFormat(td.Format,D2D1_ALPHA_MODE_IGNORE));
    OK(d2d->CreateDxgiSurfaceRenderTarget(surface.Get(),props,&rt));
    auto session=RfbSession::Create();
    ConnectionConfig cfg;
    cfg.host="127.0.0.1"; cfg.port=45901; cfg.initial_quality=QualityMode::Sharp;
    SessionCallbacks cb;
    cb.on_error=[](const std::string& s,bool){fprintf(stderr,"RFB %s\n",s.c_str());};
    REQUIRE(session->Start(cfg,cb));
#ifdef MIRROR_SCROLL_AB
    run_scroll(*session,device.Get(),ctx.Get(),tex.Get(),rt.Get());
#elif defined(MIRROR_SWITCH_AB)
    run_switch(*session,device.Get(),ctx.Get(),tex.Get(),rt.Get());
#ifdef MIRROR_DESKTOP
    run_scroll(*session,device.Get(),ctx.Get(),tex.Get(),rt.Get());
#endif
#else
    D3DFrameInterpolator neural;
    REQUIRE(neural.Initialize(device.Get(),ctx.Get(),false));
    ComPtr<ID3D11Query> start,end,disjoint;
    D3D11_QUERY_DESC q{D3D11_QUERY_TIMESTAMP,0};
    OK(device->CreateQuery(&q,&start)); OK(device->CreateQuery(&q,&end));
    q.Query=D3D11_QUERY_TIMESTAMP_DISJOINT;
    OK(device->CreateQuery(&q,&disjoint));
    auto read=[&](ID3D11Query* query,auto& value){
        auto until=Clock::now()+std::chrono::seconds(5);
        while(true){
            HRESULT hr=ctx->GetData(query,&value,sizeof(value),0);
            if(hr==S_OK) break;
            REQUIRE(hr==S_FALSE && Clock::now()<until);
            Sleep(1);
        }
    };
    uint64_t gen=0;
    std::vector<uint8_t> prev;
    const Rect full{0,0,640,400};
    puts("step,action,rfb_ms,neural_gpu_ms,scroll_px");
    for(int i=0;i<=30;i++){
        const bool tab=i%5==0;
        auto t=Clock::now();
        if(i && tab) session->EnqueueKeyTap(rfb_keysym::kTab);
        if(!tab) session->SendWheelEvent(320,200,-1);
        while(session->GetFrameGeneration()==gen){
            REQUIRE(Clock::now()-t<std::chrono::seconds(20));
            Sleep(1);
        }
        auto fb=session->LockFramebuffer();
        REQUIRE(fb.width==640 && fb.height==400 && fb.stride_bytes==2560 && fb.pixels_bgra);
        gen=fb.generation;
        std::vector<uint8_t> pixels(fb.pixels_bgra,fb.pixels_bgra+640*400*4);
        fb.lock.unlock();
        double ms=std::chrono::duration<double,std::milli>(Clock::now()-t).count();
        int dy=0;
        if(i){
            REQUIRE(prev!=pixels);
            if(!tab) dy=ScrollMotionInterpolator::DetectVerticalTranslation(prev.data(),pixels.data(),
                640,400,2560,{0,0,640,400});
        }
        // Reproduce a fixed 20 Hz source cadence independently of transport jitter.
        uint64_t tick=1000+50*i;
        REQUIRE(neural.PushFramePair(rt.Get(),pixels.data(),640,400,2560,{full},full,tick));
        prev.swap(pixels);
        if(!i) continue;
        ctx->Begin(disjoint.Get()); ctx->End(start.Get());
        auto frame=neural.SynthesizeBeforeD2D(rt.Get(),FrameGenMode::Neural,tick+23);
        ctx->End(end.Get()); ctx->End(disjoint.Get()); ctx->Flush();
        REQUIRE(frame);
        D3D11_QUERY_DATA_TIMESTAMP_DISJOINT timing{};
        UINT64 a,b;
        read(disjoint.Get(),timing); read(start.Get(),a); read(end.Get(),b);
        REQUIRE(!timing.Disjoint && timing.Frequency && b>a);
        printf("%d,%s,%.3f,%.5f,%d\n",i,tab?"switch":"scroll",ms,
            1000.0*(b-a)/timing.Frequency,dy);
        fflush(stdout);
        Sleep(80);
    }
#endif
    session->Stop();
}
int main(){
    WSADATA data{};
    if(WSAStartup(MAKEWORD(2,2),&data)) return 2;
    CoInitializeEx(nullptr,COINIT_MULTITHREADED);
    try { run(); } catch(const std::exception& e){fprintf(stderr,"%s\n",e.what());return 1;}
    CoUninitialize(); WSACleanup();
}
