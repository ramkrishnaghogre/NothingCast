#include "audio_renderer.hpp"
#include "network.hpp"
#include "qr.hpp"
#include "video_decoder.hpp"

#include <windows.h>
#include <d2d1_1.h>
#include <d3d11.h>
#include <dwmapi.h>
#include <dwrite.h>
#include <dxgi1_2.h>
#include <mfapi.h>
#include <shellscalingapi.h>

#include <algorithm>
#include <cstdio>
#include <string>

#ifndef DWMWA_USE_IMMERSIVE_DARK_MODE
#define DWMWA_USE_IMMERSIVE_DARK_MODE 20
#endif
#ifndef DWMWA_WINDOW_CORNER_PREFERENCE
#define DWMWA_WINDOW_CORNER_PREFERENCE 33
#endif

static constexpr UINT WM_NC_FRAME = WM_APP + 10;

static std::wstring toWide(const std::string& s) {
    if (s.empty()) return {};
    int n = MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), nullptr, 0);
    std::wstring w(n, L'\0');
    MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), w.data(), n);
    return w;
}

class NothingCastWindow {
public:
    bool init(HINSTANCE hInst) {
        SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
        CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
        MFStartup(MF_VERSION);

        WNDCLASSEXW wc{};
        wc.cbSize = sizeof(wc);
        wc.style = CS_DBLCLKS;
        wc.lpfnWndProc = wndProc;
        wc.hInstance = hInst;
        wc.hIcon = static_cast<HICON>(LoadImageW(hInst, MAKEINTRESOURCEW(101), IMAGE_ICON,
                                                  GetSystemMetrics(SM_CXICON), GetSystemMetrics(SM_CYICON), 0));
        wc.hIconSm = static_cast<HICON>(LoadImageW(hInst, MAKEINTRESOURCEW(101), IMAGE_ICON,
                                                    GetSystemMetrics(SM_CXSMICON), GetSystemMetrics(SM_CYSMICON), 0));
        wc.hCursor = LoadCursor(nullptr, IDC_ARROW);
        wc.lpszClassName = L"NothingCastWindowClass";
        RegisterClassExW(&wc);

        hwnd_ = CreateWindowExW(
            0, wc.lpszClassName, L"NothingCast",
            WS_OVERLAPPEDWINDOW,
            CW_USEDEFAULT, CW_USEDEFAULT, 980, 620,
            nullptr, nullptr, hInst, this
        );
        if (!hwnd_) return false;
        SendMessageW(hwnd_, WM_SETICON, ICON_BIG, reinterpret_cast<LPARAM>(wc.hIcon));
        SendMessageW(hwnd_, WM_SETICON, ICON_SMALL, reinterpret_cast<LPARAM>(wc.hIconSm));

        BOOL dark = TRUE;
        DwmSetWindowAttribute(hwnd_, DWMWA_USE_IMMERSIVE_DARK_MODE, &dark, sizeof(dark));
        int corners = 2; // DWMWCP_ROUND
        DwmSetWindowAttribute(hwnd_, DWMWA_WINDOW_CORNER_PREFERENCE, &corners, sizeof(corners));

        if (!initGraphics()) return false;
        video_.init(d3dDevice_, d3dCtx_);

        server_ = std::make_unique<nc::NetworkServer>(video_, audio_, [this]() {
            PostMessageW(hwnd_, WM_NC_FRAME, 0, 0);
        });
        server_->start();

        ShowWindow(hwnd_, SW_SHOW);
        SetTimer(hwnd_, 1, 500, nullptr); // gentle HUD/PIN refresh (saves CPU!)
        render();
        return true;
    }

    int run() {
        MSG msg{};
        while (GetMessageW(&msg, nullptr, 0, 0)) {
            TranslateMessage(&msg);
            DispatchMessageW(&msg);
        }
        return static_cast<int>(msg.wParam);
    }

    ~NothingCastWindow() {
        server_.reset();
        video_.shutdown();
        audio_.stop();
        releaseD2DTarget();
        if (swapChain_) swapChain_->Release();
        if (d2dCtx_) d2dCtx_->Release();
        if (d2dDevice_) d2dDevice_->Release();
        if (d2dFactory_) d2dFactory_->Release();
        if (dwrite_) dwrite_->Release();
        if (fmtTitle_) fmtTitle_->Release();
        if (fmtHeading_) fmtHeading_->Release();
        if (fmtBody_) fmtBody_->Release();
        if (fmtLabel_) fmtLabel_->Release();
        if (fmtPin_) fmtPin_->Release();
        if (d3dCtx_) d3dCtx_->Release();
        if (d3dDevice_) d3dDevice_->Release();
        MFShutdown();
        CoUninitialize();
    }

private:
    bool initGraphics() {
        // Explicitly select the Intel UHD Graphics 620 adapter (hardware H.264/HEVC D3D11VA decode!)
        IDXGIFactory2* factory = nullptr;
        if (FAILED(CreateDXGIFactory1(IID_PPV_ARGS(&factory)))) return false;

        IDXGIAdapter1* chosen = nullptr;
        for (UINT i = 0; ; ++i) {
            IDXGIAdapter1* ad = nullptr;
            if (factory->EnumAdapters1(i, &ad) == DXGI_ERROR_NOT_FOUND) break;
            DXGI_ADAPTER_DESC1 desc{};
            ad->GetDesc1(&desc);
            if (desc.Flags & DXGI_ADAPTER_FLAG_SOFTWARE) { ad->Release(); continue; }
            if (desc.VendorId == 0x8086) { // Intel Quick Sync / UHD 620
                chosen = ad;
                break;
            }
            if (!chosen) chosen = ad;
            else ad->Release();
        }

        D3D_FEATURE_LEVEL levels[] = { D3D_FEATURE_LEVEL_11_1, D3D_FEATURE_LEVEL_11_0 };
        UINT flags = D3D11_CREATE_DEVICE_BGRA_SUPPORT | D3D11_CREATE_DEVICE_VIDEO_SUPPORT;
        HRESULT hr = D3D11CreateDevice(
            chosen, chosen ? D3D_DRIVER_TYPE_UNKNOWN : D3D_DRIVER_TYPE_HARDWARE,
            nullptr, flags, levels, 2, D3D11_SDK_VERSION,
            &d3dDevice_, nullptr, &d3dCtx_
        );
        if (chosen) chosen->Release();
        if (FAILED(hr)) {
            factory->Release();
            return false;
        }

        RECT rc{};
        GetClientRect(hwnd_, &rc);
        width_ = std::max<int>(1, rc.right - rc.left);
        height_ = std::max<int>(1, rc.bottom - rc.top);

        DXGI_SWAP_CHAIN_DESC1 scd{};
        scd.Width = width_;
        scd.Height = height_;
        scd.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
        scd.SampleDesc.Count = 1;
        scd.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
        scd.BufferCount = 2;
        scd.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD;

        hr = factory->CreateSwapChainForHwnd(d3dDevice_, hwnd_, &scd, nullptr, nullptr, &swapChain_);
        factory->Release();
        if (FAILED(hr)) return false;

        // Direct2D + DirectWrite for crisp Google Material 3 UI & QR code rendering
        D2D1CreateFactory(D2D1_FACTORY_TYPE_SINGLE_THREADED, __uuidof(ID2D1Factory1), nullptr,
                          reinterpret_cast<void**>(&d2dFactory_));
        IDXGIDevice* dxgiDev = nullptr;
        d3dDevice_->QueryInterface(IID_PPV_ARGS(&dxgiDev));
        d2dFactory_->CreateDevice(dxgiDev, &d2dDevice_);
        dxgiDev->Release();
        d2dDevice_->CreateDeviceContext(D2D1_DEVICE_CONTEXT_OPTIONS_NONE, &d2dCtx_);

        DWriteCreateFactory(DWRITE_FACTORY_TYPE_SHARED, __uuidof(IDWriteFactory),
                            reinterpret_cast<IUnknown**>(&dwrite_));
        dwrite_->CreateTextFormat(L"Segoe UI Variable Display", nullptr, DWRITE_FONT_WEIGHT_SEMI_BOLD,
                                  DWRITE_FONT_STYLE_NORMAL, DWRITE_FONT_STRETCH_NORMAL, 28.0f, L"en-US", &fmtTitle_);
        dwrite_->CreateTextFormat(L"Segoe UI Variable Text", nullptr, DWRITE_FONT_WEIGHT_MEDIUM,
                                  DWRITE_FONT_STYLE_NORMAL, DWRITE_FONT_STRETCH_NORMAL, 18.0f, L"en-US", &fmtHeading_);
        dwrite_->CreateTextFormat(L"Segoe UI Variable Text", nullptr, DWRITE_FONT_WEIGHT_NORMAL,
                                  DWRITE_FONT_STYLE_NORMAL, DWRITE_FONT_STRETCH_NORMAL, 14.0f, L"en-US", &fmtBody_);
        dwrite_->CreateTextFormat(L"Segoe UI Variable Text", nullptr, DWRITE_FONT_WEIGHT_MEDIUM,
                                  DWRITE_FONT_STYLE_NORMAL, DWRITE_FONT_STRETCH_NORMAL, 12.0f, L"en-US", &fmtLabel_);
        dwrite_->CreateTextFormat(L"Cascadia Mono", nullptr, DWRITE_FONT_WEIGHT_BOLD,
                                  DWRITE_FONT_STYLE_NORMAL, DWRITE_FONT_STRETCH_NORMAL, 38.0f, L"en-US", &fmtPin_);

        return createD2DTarget();
    }

    bool createD2DTarget() {
        releaseD2DTarget();
        IDXGISurface* surf = nullptr;
        if (FAILED(swapChain_->GetBuffer(0, IID_PPV_ARGS(&surf)))) return false;
        D2D1_BITMAP_PROPERTIES1 bp{};
        bp.pixelFormat = D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED);
        bp.bitmapOptions = D2D1_BITMAP_OPTIONS_TARGET | D2D1_BITMAP_OPTIONS_CANNOT_DRAW;
        bp.dpiX = 96.0f;
        bp.dpiY = 96.0f;
        HRESULT hr = d2dCtx_->CreateBitmapFromDxgiSurface(surf, &bp, &d2dTarget_);
        surf->Release();
        if (SUCCEEDED(hr)) d2dCtx_->SetTarget(d2dTarget_);
        return SUCCEEDED(hr);
    }

    void releaseD2DTarget() {
        if (d2dCtx_) d2dCtx_->SetTarget(nullptr);
        if (d2dTarget_) { d2dTarget_->Release(); d2dTarget_ = nullptr; }
    }

    void resize(int w, int h) {
        if (w <= 0 || h <= 0 || !swapChain_) return;
        width_ = w;
        height_ = h;
        releaseD2DTarget();
        swapChain_->ResizeBuffers(0, w, h, DXGI_FORMAT_UNKNOWN, 0);
        createD2DTarget();
        render();
    }

    void toggleFullscreen() {
        if (!fullscreen_) {
            GetWindowRect(hwnd_, &windowedRect_);
            LONG style = GetWindowLongW(hwnd_, GWL_STYLE);
            SetWindowLongW(hwnd_, GWL_STYLE, style & ~WS_OVERLAPPEDWINDOW);
            MONITORINFO mi{ sizeof(mi) };
            GetMonitorInfoW(MonitorFromWindow(hwnd_, MONITOR_DEFAULTTONEAREST), &mi);
            SetWindowPos(hwnd_, HWND_TOP,
                         mi.rcMonitor.left, mi.rcMonitor.top,
                         mi.rcMonitor.right - mi.rcMonitor.left,
                         mi.rcMonitor.bottom - mi.rcMonitor.top,
                         SWP_FRAMECHANGED | SWP_SHOWWINDOW);
            fullscreen_ = true;
        } else {
            LONG style = GetWindowLongW(hwnd_, GWL_STYLE);
            SetWindowLongW(hwnd_, GWL_STYLE, style | WS_OVERLAPPEDWINDOW);
            SetWindowPos(hwnd_, nullptr,
                         windowedRect_.left, windowedRect_.top,
                         windowedRect_.right - windowedRect_.left,
                         windowedRect_.bottom - windowedRect_.top,
                         SWP_FRAMECHANGED | SWP_SHOWWINDOW);
            fullscreen_ = false;
        }
    }

    void render() {
        if (!swapChain_ || !d2dCtx_) return;
        auto st = server_ ? server_->getStats() : nc::ReceiverStats{};

        ID3D11Texture2D* backBuf = nullptr;
        if (FAILED(swapChain_->GetBuffer(0, IID_PPV_ARGS(&backBuf)))) return;

        bool drewVideo = false;
        if (video_.hasFrame()) {
            drewVideo = video_.renderTo(backBuf, width_, height_);
        }
        backBuf->Release();

        d2dCtx_->BeginDraw();
        if (!drewVideo) {
            d2dCtx_->Clear(D2D1::ColorF(0x111318)); // Material 3 dark surface
            drawPairingScreen(st);
        } else if (showHud_ || GetTickCount64() - lastMouseMove_ < 3000) {
            drawLiveHud(st);
        }
        d2dCtx_->EndDraw();
        swapChain_->Present(1, 0);
    }

    void drawText(const std::wstring& s, IDWriteTextFormat* fmt, const D2D1_RECT_F& r, uint32_t color,
                  DWRITE_TEXT_ALIGNMENT align = DWRITE_TEXT_ALIGNMENT_LEADING) {
        ID2D1SolidColorBrush* br = nullptr;
        d2dCtx_->CreateSolidColorBrush(D2D1::ColorF(color), &br);
        fmt->SetTextAlignment(align);
        d2dCtx_->DrawTextW(s.c_str(), static_cast<UINT32>(s.size()), fmt, r, br);
        br->Release();
    }

    void fillRoundRect(const D2D1_RECT_F& r, float radius, uint32_t color, float alpha = 1.0f) {
        ID2D1SolidColorBrush* br = nullptr;
        d2dCtx_->CreateSolidColorBrush(D2D1::ColorF(color, alpha), &br);
        d2dCtx_->FillRoundedRectangle(D2D1::RoundedRect(r, radius, radius), br);
        br->Release();
    }

    void drawPairingScreen(const nc::ReceiverStats& st) {
        if (st.pairingUri != cachedUri_) {
            cachedUri_ = st.pairingUri;
            cachedQr_ = nc::QrCode::encode(cachedUri_);
        }

        float cx = width_ * 0.5f;
        float cy = height_ * 0.5f;
        // Soft tonal Material 3 elevated card
        float cardW = std::min(700.0f, width_ - 64.0f);
        float cardH = std::min(380.0f, height_ - 96.0f);
        D2D1_RECT_F card = D2D1::RectF(cx - cardW * 0.5f, cy - cardH * 0.5f, cx + cardW * 0.5f, cy + cardH * 0.5f);
        fillRoundRect(card, 28.0f, 0x1A1D24);

        // Left column: Title, compact status, PIN, laptop name/IP
        float lx = card.left + 40;
        float rx = card.right - 290;
        drawText(L"NothingCast", fmtTitle_, D2D1::RectF(lx, card.top + 48, rx, card.top + 90), 0xF1F3F4);
        drawText(st.connected ? L"Connected — starting stream…"
                              : L"Ready to receive from your phone",
                 fmtBody_, D2D1::RectF(lx, card.top + 92, rx, card.top + 122), 0x9AA0A6);

        // Minimal 6-digit PIN card
        D2D1_RECT_F pinBox = D2D1::RectF(lx, card.top + 148, lx + 270, card.top + 242);
        fillRoundRect(pinBox, 20.0f, 0x242934);
        drawText(L"PAIRING PIN", fmtLabel_, D2D1::RectF(pinBox.left + 20, pinBox.top + 14, pinBox.right, pinBox.top + 32), 0x8AB4F8);
        std::wstring pinPretty = toWide(st.pin.size() == 6 ? (st.pin.substr(0, 3) + " " + st.pin.substr(3)) : st.pin);
        drawText(pinPretty, fmtPin_, D2D1::RectF(pinBox.left + 20, pinBox.top + 34, pinBox.right, pinBox.bottom - 8), 0xFFFFFF);

        // Laptop name + IP (clean, no noisy tech jargon)
        std::wstring infoLine = toWide(st.computerName + "  •  " + st.localIp);
        drawText(infoLine, fmtHeading_, D2D1::RectF(lx, card.top + 260, rx, card.top + 288), 0xE8EAED);

        if (st.lockRemainingSec > 0) {
            drawText(L"Too many wrong PINs — retry in " + std::to_wstring(st.lockRemainingSec) + L"s",
                     fmtLabel_, D2D1::RectF(lx, card.top + 292, rx, card.top + 314), 0xFBBC04);
        }

        // Subtle footer shortcuts
        drawText(L"R New PIN   •   B Buffer (" + std::to_wstring(st.targetBufferMs) + L" ms)   •   M Mute   •   F11 Fullscreen",
                 fmtLabel_, D2D1::RectF(lx, card.bottom - 42, card.right - 24, card.bottom - 14), 0x6E7681);

        // Right column: Crisp white rounded QR card
        if (cachedQr_.size > 0) {
            float qrBoxSize = 216.0f;
            float qx = card.right - qrBoxSize - 38.0f;
            float qy = cy - qrBoxSize * 0.5f - 18.0f;
            D2D1_RECT_F qrCard = D2D1::RectF(qx, qy, qx + qrBoxSize, qy + qrBoxSize);
            fillRoundRect(qrCard, 20.0f, 0xFFFFFF);

            int quiet = 3;
            int total = cachedQr_.size + quiet * 2;
            float modSize = (qrBoxSize - 20.0f) / static_cast<float>(total);
            float ox = qx + 10.0f + quiet * modSize;
            float oy = qy + 10.0f + quiet * modSize;

            ID2D1SolidColorBrush* darkBr = nullptr;
            d2dCtx_->CreateSolidColorBrush(D2D1::ColorF(0x111318), &darkBr);
            for (int y = 0; y < cachedQr_.size; ++y) {
                for (int x = 0; x < cachedQr_.size; ++x) {
                    if (cachedQr_.at(x, y)) {
                        d2dCtx_->FillRectangle(
                            D2D1::RectF(ox + x * modSize, oy + y * modSize,
                                        ox + (x + 1) * modSize + 0.4f, oy + (y + 1) * modSize + 0.4f),
                            darkBr
                        );
                    }
                }
            }
            darkBr->Release();

            drawText(L"Scan to pair", fmtLabel_,
                     D2D1::RectF(qx, qy + qrBoxSize + 10, qx + qrBoxSize, qy + qrBoxSize + 34),
                     0x9AA0A6, DWRITE_TEXT_ALIGNMENT_CENTER);
        }
    }

    void drawLiveHud(const nc::ReceiverStats& st) {
        // Single sleek floating pill on hover (or S hotkey)
        char buf[160];
        if (st.buffering) {
            snprintf(buf, sizeof(buf), "Buffering (%d ms)…", st.targetBufferMs);
        } else {
            snprintf(buf, sizeof(buf), "%d×%d  •  %d fps  •  %.1f Mbps  •  %dms buf%s",
                     st.width, st.height, st.fps, st.bitrateKbps / 1000.0,
                     st.targetBufferMs, audio_.isMuted() ? "  •  Muted" : "");
        }
        float pw = 360.0f;
        D2D1_RECT_F pill = D2D1::RectF(18, 18, 18 + pw, 54);
        fillRoundRect(pill, 18.0f, 0x111318, 0.78f);
        ID2D1SolidColorBrush* dotBr = nullptr;
        d2dCtx_->CreateSolidColorBrush(D2D1::ColorF(st.buffering ? 0xFBBC04 : 0x34A853), &dotBr);
        d2dCtx_->FillEllipse(D2D1::Ellipse(D2D1::Point2F(36, 36), 4.5f, 4.5f), dotBr);
        dotBr->Release();
        drawText(toWide(buf), fmtLabel_, D2D1::RectF(50, 27, 18 + pw - 12, 46), 0xE8EAED);
    }

    static LRESULT CALLBACK wndProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
        NothingCastWindow* self = nullptr;
        if (msg == WM_NCCREATE) {
            auto* cs = reinterpret_cast<CREATESTRUCTW*>(lp);
            self = reinterpret_cast<NothingCastWindow*>(cs->lpCreateParams);
            SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(self));
        } else {
            self = reinterpret_cast<NothingCastWindow*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
        }
        if (!self) return DefWindowProcW(hwnd, msg, wp, lp);

        switch (msg) {
            case WM_SIZE:
                self->resize(LOWORD(lp), HIWORD(lp));
                return 0;
            case WM_NC_FRAME:
            case WM_TIMER:
                self->render();
                return 0;
            case WM_MOUSEMOVE:
                self->lastMouseMove_ = GetTickCount64();
                return 0;
            case WM_LBUTTONDBLCLK:
                self->toggleFullscreen();
                return 0;
            case WM_KEYDOWN:
                if (wp == VK_F11) self->toggleFullscreen();
                else if (wp == 'M') { self->audio_.setMuted(!self->audio_.isMuted()); self->render(); }
                else if (wp == 'S') { self->showHud_ = !self->showHud_; self->render(); }
                else if (wp == 'B' && self->server_) { self->server_->cycleBufferMs(); self->render(); }
                else if (wp == 'R' && self->server_) { self->server_->regeneratePin(); self->render(); }
                else if (wp == 'C' && self->server_) { self->server_->clearPairings(); self->render(); }
                else if (wp == VK_ESCAPE) {
                    if (self->fullscreen_) self->toggleFullscreen();
                    else if (self->server_) self->server_->disconnectClient();
                }
                return 0;
            case WM_DESTROY:
                PostQuitMessage(0);
                return 0;
        }
        return DefWindowProcW(hwnd, msg, wp, lp);
    }

    HWND hwnd_ = nullptr;
    int width_ = 1120;
    int height_ = 720;
    bool fullscreen_ = false;
    bool showHud_ = false;
    ULONGLONG lastMouseMove_ = 0;
    RECT windowedRect_{};

    ID3D11Device* d3dDevice_ = nullptr;
    ID3D11DeviceContext* d3dCtx_ = nullptr;
    IDXGISwapChain1* swapChain_ = nullptr;

    ID2D1Factory1* d2dFactory_ = nullptr;
    ID2D1Device* d2dDevice_ = nullptr;
    ID2D1DeviceContext* d2dCtx_ = nullptr;
    ID2D1Bitmap1* d2dTarget_ = nullptr;

    IDWriteFactory* dwrite_ = nullptr;
    IDWriteTextFormat* fmtTitle_ = nullptr;
    IDWriteTextFormat* fmtHeading_ = nullptr;
    IDWriteTextFormat* fmtBody_ = nullptr;
    IDWriteTextFormat* fmtLabel_ = nullptr;
    IDWriteTextFormat* fmtPin_ = nullptr;

    nc::VideoDecoder video_;
    nc::AudioRenderer audio_;
    std::unique_ptr<nc::NetworkServer> server_;

    std::string cachedUri_;
    nc::QrCode cachedQr_;
};

int WINAPI wWinMain(HINSTANCE hInst, HINSTANCE, PWSTR, int) {
    NothingCastWindow app;
    if (!app.init(hInst)) {
        MessageBoxW(nullptr, L"Failed to initialize Direct3D 11 / Media Foundation receiver.",
                    L"NothingCast Receiver", MB_ICONERROR);
        return 1;
    }
    return app.run();
}
