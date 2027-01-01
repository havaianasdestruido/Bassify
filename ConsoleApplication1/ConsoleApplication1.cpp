// bassshake.cpp - "camera filming a speaker" effect driven by system bass. Windows 10 2004+.
// MSVC:  cl /EHsc /O2 bassshake.cpp
// MinGW: g++ -O2 bassshake.cpp -o bassshake.exe -ld3d11 -ld3dcompiler -ldxgi -lole32 -luser32 -lwinmm -static
// Run:   bassshake [gain] [--potato] [--ghost: 12 blur samples]   (gain default 1.0)   |   bassshake --test
// Quit:  Ctrl+Alt+Q
#define NOMINMAX
#include <windows.h>
#include <mmdeviceapi.h>
#include <audioclient.h>
#include <mmreg.h>
#include <d3d11.h>
#include <dxgi1_2.h>
#include <d3dcompiler.h>
#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#ifdef _MSC_VER
#pragma comment(lib, "d3d11")
#pragma comment(lib, "d3dcompiler")
#pragma comment(lib, "dxgi")
#pragma comment(lib, "ole32")
#pragma comment(lib, "user32")
#pragma comment(lib, "winmm")
#endif
#ifndef WDA_EXCLUDEFROMCAPTURE
#define WDA_EXCLUDEFROMCAPTURE 0x00000011
#endif

static void check(HRESULT hr, const char* what) {
    if (FAILED(hr)) { fprintf(stderr, "%s failed: 0x%08lX\n", what, (unsigned long)hr); exit(1); }
}

// ---------- audio ----------
struct Biquad {
    float b0, b1, b2, a1, a2, z1 = 0, z2 = 0;
    void set(float fc, float fs, bool high) {
        float w = 6.2831853f * fc / fs, c = cosf(w), al = sinf(w) / 1.41421356f, a0 = 1 + al;
        b1 = (high ? -(1 + c) : (1 - c)) / a0;
        b0 = b2 = fabsf(b1) / 2;
        a1 = -2 * c / a0;
        a2 = (1 - al) / a0;
    }
    float run(float x) {
        float y = b0 * x + z1;
        z1 = b1 * x - a1 * y + z2;
        z2 = b2 * x - a2 * y;
        return y;
    }
};

struct Bands {
    Biquad sub, hp, lp;
    void init(float fs) { sub.set(70, fs, false); hp.set(70, fs, true); lp.set(200, fs, false); }
    void run(float x, float& low, float& punch) { low = sub.run(x); punch = lp.run(hp.run(x)); }
};

static int selfTest() {
    for (float hz : {35.f, 130.f}) {
        Bands b; b.init(48000);
        float el = 0, ep = 0, l, p;
        for (int i = 0; i < 48000; i++) {
            b.run(sinf(6.2831853f * hz * i / 48000), l, p);
            if (i > 4800) { el += l * l; ep += p * p; }
        }
        bool ok = hz < 70 ? el > ep : ep > el;
        printf("%.0f Hz: %s\n", hz, ok ? "ok" : "FAIL");
        if (!ok) return 1;
    }
    return 0;
}

struct Loopback {
    IAudioClient* client = nullptr;
    IAudioCaptureClient* cap = nullptr;
    int channels = 0;
    Bands bands;
    float msLow = 0, msPunch = 0, k = 0;   // running mean square, ~20 ms
    ULONGLONG lastData = 0;

    void init() {
        IMMDeviceEnumerator* en; IMMDevice* dev; WAVEFORMATEX* f;
        check(CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL,
            __uuidof(IMMDeviceEnumerator), (void**)&en), "enumerator");
        check(en->GetDefaultAudioEndpoint(eRender, eConsole, &dev), "default output");
        check(dev->Activate(__uuidof(IAudioClient), CLSCTX_ALL, nullptr, (void**)&client), "Activate");
        check(client->GetMixFormat(&f), "GetMixFormat");
        bool isFloat = f->wBitsPerSample == 32 &&
            (f->wFormatTag == WAVE_FORMAT_IEEE_FLOAT || f->wFormatTag == WAVE_FORMAT_EXTENSIBLE);
        if (!isFloat) { fprintf(stderr, "mix format is not float32\n"); exit(1); }
        channels = f->nChannels;
        bands.init((float)f->nSamplesPerSec);
        k = 1.0f / (0.02f * f->nSamplesPerSec);
        check(client->Initialize(AUDCLNT_SHAREMODE_SHARED, AUDCLNT_STREAMFLAGS_LOOPBACK,
            2000000, 0, f, nullptr), "Initialize loopback");
        check(client->GetService(__uuidof(IAudioCaptureClient), (void**)&cap), "GetService");
        check(client->Start(), "Start");
        CoTaskMemFree(f); dev->Release(); en->Release();
    }

    // Smoothed RMS of each band.
    void read(float& low, float& punch) {
        UINT32 pk = 0;
        while (SUCCEEDED(cap->GetNextPacketSize(&pk)) && pk) {
            BYTE* data; UINT32 frames; DWORD flags;
            check(cap->GetBuffer(&data, &frames, &flags, nullptr, nullptr), "GetBuffer");
            const float* s = (const float*)data;
            for (UINT32 i = 0; i < frames; i++) {
                float x = 0, l, p;
                if (!(flags & AUDCLNT_BUFFERFLAGS_SILENT))
                    for (int c = 0; c < channels; c++) x += s[i * channels + c];
                bands.run(x / channels, l, p);
                msLow += k * (l * l - msLow);
                msPunch += k * (p * p - msPunch);
            }
            lastData = GetTickCount64();
            cap->ReleaseBuffer(frames);
        }
        if (GetTickCount64() - lastData > 60) msLow = msPunch = 0;   // stream stopped
        low = sqrtf(msLow);
        punch = sqrtf(msPunch);
    }
};

// ---------- video ----------
static const char* SHADER = R"(
Texture2D tex : register(t0);
SamplerState smp : register(s0);
cbuffer C : register(b0) { float2 offset; float2 blur; float bulge; float roll; float aspect; float pad; };

struct V { float4 pos : SV_Position; float2 uv : TEXCOORD; };
V vs(uint id : SV_VertexID) {
    V o;
    o.uv = float2((id << 1) & 2, id & 2);
    o.pos = float4(o.uv * float2(2, -2) + float2(-1, 1), 0, 1);
    return o;
}
float4 warp(V i, uniform int N) {
    float2 p = i.uv - 0.5;
    p.x *= aspect;
    float r2 = dot(p, p);
    p *= (1 + bulge * r2) / (1 + bulge * 0.35);   // curvature
    p += roll * float2(-p.y, p.x);   // small-angle rotation, no trig
    p.x /= aspect;
    float2 uv = p + 0.5 + offset;
    [branch] if (dot(blur, blur) < 1e-7) return float4(tex.SampleLevel(smp, uv, 0).rgb, 1);
    float3 col = 0;
    for (int k = 0; k < N; k++)
        col += tex.SampleLevel(smp, uv + blur * (k / (N - 1.0) - 0.5), 0).rgb;
    return float4(col / N, 1);
}
float4 ps(V i) : SV_Target { return warp(i, 8); }
float4 ps_ghost(V i) : SV_Target { return warp(i, 12); }
// potato: shake only, one sample, no curve/roll/blur
float4 ps_potato(V i) : SV_Target { return float4(tex.SampleLevel(smp, i.uv + offset, 0).rgb, 1); }
)";

// ---------- lookup tables, filled once at startup ----------
static float SINE[1024];
static float DIRX[256], DIRY[256];   // random unit vectors for jitter
static void initLuts() {
    for (int i = 0; i < 1024; i++) SINE[i] = sinf(i * 6.2831853f / 1024);
    for (int i = 0; i < 256; i++) {
        int a = rand() & 1023;
        DIRX[i] = SINE[(a + 256) & 1023];
        DIRY[i] = SINE[a];
    }
}
// phase: full uint32 range = one turn
static inline float lutSin(UINT32 ph) { return SINE[ph >> 22]; }

struct Params { float ox, oy, bx, by, bulge, roll, aspect, pad; };

static LRESULT CALLBACK wndProc(HWND h, UINT m, WPARAM w, LPARAM l) {
    if (m == WM_DESTROY) { PostQuitMessage(0); return 0; }
    return DefWindowProcW(h, m, w, l);
}

static ID3DBlob* compile(const char* entry, const char* target) {
    ID3DBlob* code = nullptr, * err = nullptr;
    HRESULT hr = D3DCompile(SHADER, strlen(SHADER), nullptr, nullptr, nullptr, entry, target, 0, 0, &code, &err);
    if (FAILED(hr) && err) fprintf(stderr, "%s\n", (char*)err->GetBufferPointer());
    check(hr, "D3DCompile");
    return code;
}

int main(int argc, char** argv) {
    if (argc > 1 && !strcmp(argv[1], "--test")) return selfTest();
    bool potato = false, ghost = false;
    float gain = 1.0f;
    for (int i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "--potato")) potato = true;
        else if (!strcmp(argv[i], "--ghost")) ghost = true;
        else gain = (float)atof(argv[i]);
    }
    if (!(gain > 0)) gain = 1.0f;

    // Per-monitor DPI aware (v2), loaded dynamically for older SDKs.
    typedef BOOL(WINAPI* DpiFn)(HANDLE);
    DpiFn dpi = (DpiFn)(void*)GetProcAddress(GetModuleHandleW(L"user32"), "SetProcessDpiAwarenessContext");
    if (dpi) dpi((HANDLE)-4);

    check(CoInitializeEx(nullptr, COINIT_MULTITHREADED), "CoInitializeEx");
    Loopback audio; audio.init();

    ID3D11Device* dev; ID3D11DeviceContext* ctx;
    check(D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, 0, nullptr, 0,
        D3D11_SDK_VERSION, &dev, nullptr, &ctx), "D3D11CreateDevice");
    IDXGIDevice1* xdev; IDXGIAdapter* ad; IDXGIOutput* out; IDXGIOutput1* out1; IDXGIFactory* fac;
    check(dev->QueryInterface(__uuidof(IDXGIDevice1), (void**)&xdev), "IDXGIDevice1");
    check(xdev->SetMaximumFrameLatency(1), "SetMaximumFrameLatency");
    check(xdev->GetAdapter(&ad), "GetAdapter");
    check(ad->EnumOutputs(0, &out), "EnumOutputs");
    check(out->QueryInterface(__uuidof(IDXGIOutput1), (void**)&out1), "IDXGIOutput1");
    check(ad->GetParent(__uuidof(IDXGIFactory), (void**)&fac), "factory");
    DXGI_OUTPUT_DESC od; out->GetDesc(&od);
    RECT rc = od.DesktopCoordinates;
    int W = rc.right - rc.left, H = rc.bottom - rc.top;

    IDXGIOutputDuplication* dup = nullptr;
    check(out1->DuplicateOutput(dev, &dup), "DuplicateOutput");

    WNDCLASSW wc = {};
    wc.lpfnWndProc = wndProc;
    wc.hInstance = GetModuleHandleW(nullptr);
    wc.lpszClassName = L"bassshake";
    RegisterClassW(&wc);
    HWND hwnd = CreateWindowExW(
        WS_EX_TOPMOST | WS_EX_TRANSPARENT | WS_EX_LAYERED | WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE,
        wc.lpszClassName, L"", WS_POPUP, rc.left, rc.top, W, H, nullptr, nullptr, wc.hInstance, nullptr);
    if (!hwnd) { fprintf(stderr, "CreateWindow failed\n"); return 1; }
    SetLayeredWindowAttributes(hwnd, 0, 255, LWA_ALPHA);
    // Without this the overlay captures itself (infinite feedback), so abort if unsupported.
    if (!SetWindowDisplayAffinity(hwnd, WDA_EXCLUDEFROMCAPTURE)) {
        fprintf(stderr, "Needs Windows 10 2004 or newer.\n"); return 1;
    }

    DXGI_SWAP_CHAIN_DESC sd = {};
    const int div = potato ? 2 : 1;   // potato: half-res backbuffer, DXGI stretches it
    sd.BufferDesc.Width = W / div; sd.BufferDesc.Height = H / div;
    sd.BufferDesc.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
    sd.SampleDesc.Count = 1;
    sd.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
    sd.BufferCount = 1;
    sd.OutputWindow = hwnd;
    sd.Windowed = TRUE;
    sd.SwapEffect = DXGI_SWAP_EFFECT_DISCARD;  // flip model does not work on layered windows
    IDXGISwapChain* sc;
    check(fac->CreateSwapChain(dev, &sd, &sc), "CreateSwapChain");
    ID3D11Texture2D* back; ID3D11RenderTargetView* rtv;
    check(sc->GetBuffer(0, __uuidof(ID3D11Texture2D), (void**)&back), "GetBuffer");
    check(dev->CreateRenderTargetView(back, nullptr, &rtv), "RTV");

    ID3DBlob* vsb = compile("vs", "vs_4_0"), * psb = compile(potato ? "ps_potato" : ghost ? "ps_ghost" : "ps", "ps_4_0");
    ID3D11VertexShader* vs; ID3D11PixelShader* ps;
    check(dev->CreateVertexShader(vsb->GetBufferPointer(), vsb->GetBufferSize(), nullptr, &vs), "VS");
    check(dev->CreatePixelShader(psb->GetBufferPointer(), psb->GetBufferSize(), nullptr, &ps), "PS");

    D3D11_BUFFER_DESC bd = { sizeof(Params), D3D11_USAGE_DEFAULT, D3D11_BIND_CONSTANT_BUFFER, 0, 0, 0 };
    ID3D11Buffer* cb; check(dev->CreateBuffer(&bd, nullptr, &cb), "cbuffer");
    D3D11_SAMPLER_DESC sm = {};
    sm.Filter = potato ? D3D11_FILTER_MIN_MAG_MIP_POINT : D3D11_FILTER_MIN_MAG_MIP_LINEAR;
    sm.AddressU = sm.AddressV = sm.AddressW = D3D11_TEXTURE_ADDRESS_MIRROR;
    sm.MaxLOD = D3D11_FLOAT32_MAX;
    ID3D11SamplerState* samp; check(dev->CreateSamplerState(&sm, &samp), "sampler");

    ID3D11Texture2D* copy = nullptr; ID3D11ShaderResourceView* srv = nullptr;
    initLuts();
    float envLow = 0, envPunch = 0;
    UINT32 phX = 0, phY = 0, phR = 0;
    BYTE j = 0;
    timeBeginPeriod(1);   // otherwise Sleep() rounds up to ~15.6 ms
    LARGE_INTEGER freq, last, now;
    QueryPerformanceFrequency(&freq);
    QueryPerformanceCounter(&last);
    float quiet = 1;      // seconds of silence; starts hidden
    bool shown = false;
    const float invW = 1.0f / W, invH = 1.0f / H, aspect = (float)W / H;
    puts("[i] Running. Ctrl+Alt+Q to quit. WARNING: strong shaking and flicker-like motion.\n");
    puts("[i] You can run Bassify using the following parameters, customize it the way you want:\n");
    puts("[-] bassshake [gain] [--potato] [--ghost: 12 blur samples]   (gain default 1.0)   |   bassshake --test");

    for (;;) {
        MSG msg;
        while (PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE)) DispatchMessageW(&msg);
        if ((GetAsyncKeyState(VK_CONTROL) & 0x8000) && (GetAsyncKeyState(VK_MENU) & 0x8000) &&
            (GetAsyncKeyState('Q') & 0x8000)) break;

        // grab desktop
        if (!dup && FAILED(out1->DuplicateOutput(dev, &dup))) { dup = nullptr; Sleep(200); continue; }
        DXGI_OUTDUPL_FRAME_INFO info; IDXGIResource* res = nullptr;
        HRESULT hr = dup->AcquireNextFrame(0, &info, &res);
        if (SUCCEEDED(hr)) {
            ID3D11Texture2D* frame;
            check(res->QueryInterface(__uuidof(ID3D11Texture2D), (void**)&frame), "frame");
            D3D11_TEXTURE2D_DESC td; frame->GetDesc(&td);
            if (!copy) {
                td.BindFlags = D3D11_BIND_SHADER_RESOURCE; td.MiscFlags = 0;
                td.Usage = D3D11_USAGE_DEFAULT; td.CPUAccessFlags = 0;
                check(dev->CreateTexture2D(&td, nullptr, &copy), "copy texture");
                check(dev->CreateShaderResourceView(copy, nullptr, &srv), "SRV");
            }
            ctx->CopyResource(copy, frame);
            frame->Release(); res->Release();
            dup->ReleaseFrame();
        }
        else if (hr != DXGI_ERROR_WAIT_TIMEOUT) {
            // lock screen, UAC, resolution change: hide and reacquire
            dup->Release(); dup = nullptr;
            if (copy) { srv->Release(); copy->Release(); srv = nullptr; copy = nullptr; }
            ShowWindow(hwnd, SW_HIDE); shown = false;
            continue;
        }

        // audio -> envelopes (instant attack, short release)
        QueryPerformanceCounter(&now);
        float dt = std::min((float)(now.QuadPart - last.QuadPart) / freq.QuadPart, 0.1f);
        last = now;
        float low, punch;
        audio.read(low, punch);
        float decay = std::max(0.0f, 1 - dt * 12);
        envLow = std::max(std::min(low * 3 * gain, 1.0f), envLow * decay);
        envPunch = std::max(std::min(punch * 4 * gain, 1.0f), envPunch * decay);

        // sub bass: slow wobble, small but visible. punch bass: violent jitter + smear.
        // nothing audible: hide overlay, skip all GPU work
        quiet = (envLow < 0.02f && envPunch < 0.05f) ? quiet + dt : 0;
        if (quiet >= 1) {
            if (shown) { ShowWindow(hwnd, SW_HIDE); shown = false; }
            Sleep(1);
            continue;
        }

        UINT32 step = (UINT32)(dt * 7 * 4294967296.0f);   // 7 Hz
        phX += step;
        phY += step + step / 4 + step / 16;               // ~1.3x
        phR += step - step / 4 - step / 16;               // ~0.7x
        j += 97;                                          // odd stride: visits all 256
        float hard = envPunch * envPunch;
        float dx = DIRX[j], dy = DIRY[j];
        float wob = lutSin(phX);
        Params p = {};
        p.ox = (wob * 5 * envLow + dx * 40 * hard) * invW;
        p.oy = (lutSin(phY + 0x40000000u) * 7 * envLow + dy * 40 * hard) * invH;
        p.bx = dx * 70 * hard * invW;
        p.by = dy * 70 * hard * invH;
        p.bulge = wob * 0.05f * envLow + 0.18f * hard;
        p.roll = lutSin(phR) * 0.004f * envLow + ((j & 1) ? 0.015f : -0.015f) * hard;
        p.aspect = aspect;

        if (copy) {
            D3D11_VIEWPORT vp = { 0, 0, (float)(W / div), (float)(H / div), 0, 1 };
            ctx->UpdateSubresource(cb, 0, nullptr, &p, 0, 0);
            ctx->OMSetRenderTargets(1, &rtv, nullptr);
            ctx->RSSetViewports(1, &vp);
            ctx->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
            ctx->VSSetShader(vs, nullptr, 0);
            ctx->PSSetShader(ps, nullptr, 0);
            ctx->PSSetConstantBuffers(0, 1, &cb);
            ctx->PSSetShaderResources(0, 1, &srv);
            ctx->PSSetSamplers(0, 1, &samp);
            ctx->Draw(3, 0);
        }
        check(sc->Present(1, 0), "Present");
        if (copy && !shown) { ShowWindow(hwnd, SW_SHOWNOACTIVATE); shown = true; }
        if (!copy) Sleep(10);
    }
    return 0;  // process exit releases everything
}