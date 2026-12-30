#include "video_decoder.hpp"

#include <codecapi.h>
#include <mfapi.h>
#include <mferror.h>
#include <mftransform.h>
#include <wmcodecdsp.h>

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>

namespace nc {

static void vdLog(const std::string& msg) {
    wchar_t buf[MAX_PATH]{};
    DWORD n = GetEnvironmentVariableW(L"LOCALAPPDATA", buf, MAX_PATH);
    auto path = (n > 0 ? std::filesystem::path(buf) / L"NothingCast" : std::filesystem::path(L".")) / L"receiver.log";
    std::filesystem::create_directories(path.parent_path());
    std::ofstream f(path, std::ios::app);
    f << "[VD] " << msg << "\n";
}

VideoDecoder::VideoDecoder() = default;

VideoDecoder::~VideoDecoder() {
    shutdown();
}

bool VideoDecoder::init(ID3D11Device* device, ID3D11DeviceContext* context) {
    std::lock_guard<std::mutex> lk(decMutex_);
    device_ = device;
    context_ = context;

    // Identify GPU adapter name for diagnostics
    IDXGIDevice* dxgiDev = nullptr;
    if (SUCCEEDED(device_->QueryInterface(IID_PPV_ARGS(&dxgiDev)))) {
        IDXGIAdapter* ad = nullptr;
        if (SUCCEEDED(dxgiDev->GetAdapter(&ad))) {
            DXGI_ADAPTER_DESC desc{};
            ad->GetDesc(&desc);
            char name[256]{};
            WideCharToMultiByte(CP_UTF8, 0, desc.Description, -1, name, sizeof(name), nullptr, nullptr);
            adapterName_ = name;
            ad->Release();
        }
        dxgiDev->Release();
    }

    ID3D10Multithread* mt = nullptr;
    if (SUCCEEDED(device_->QueryInterface(IID_PPV_ARGS(&mt)))) {
        mt->SetMultithreadProtected(TRUE);
        mt->Release();
    }

    device_->QueryInterface(IID_PPV_ARGS(&videoDevice_));
    context_->QueryInterface(IID_PPV_ARGS(&videoContext_));

    HRESULT hr = MFCreateDXGIDeviceManager(&resetToken_, &dxgiMgr_);
    if (SUCCEEDED(hr) && dxgiMgr_) {
        hr = dxgiMgr_->ResetDevice(device_, resetToken_);
    }
    vdLog("Init adapter='" + adapterName_ + "' dxgiMgrHr=" + std::to_string(hr));
    return configureDecoder();
}

bool VideoDecoder::configureDecoder() {
    if (mft_) {
        mft_->ProcessMessage(MFT_MESSAGE_NOTIFY_END_OF_STREAM, 0);
        mft_->Release();
        mft_ = nullptr;
    }

    // Prefer explicit hardware-capable H.264 decoder via MFTEnumEx first
    hardwareActive_ = false;
    gotGpuOutput_ = false;

    HRESULT hr = CoCreateInstance(CLSID_CMSH264DecoderMFT, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&mft_));
    if (FAILED(hr) || !mft_) {
        vdLog("CoCreateInstance(CMSH264DecoderMFT) failed: " + std::to_string(hr));
        return false;
    }

    IMFAttributes* attrs = nullptr;
    if (SUCCEEDED(mft_->GetAttributes(&attrs))) {
        UINT32 d3dAware = 0;
        attrs->GetUINT32(MF_SA_D3D11_AWARE, &d3dAware);
        attrs->SetUINT32(MF_LOW_LATENCY, TRUE);
        attrs->Release();
        if (d3dAware && dxgiMgr_) {
            HRESULT d3dHr = mft_->ProcessMessage(MFT_MESSAGE_SET_D3D_MANAGER,
                                                 reinterpret_cast<ULONG_PTR>(dxgiMgr_));
            hardwareActive_ = SUCCEEDED(d3dHr);
            vdLog("MF_SA_D3D11_AWARE=1 SET_D3D_MANAGER hr=" + std::to_string(d3dHr));
        } else {
            vdLog("MF_SA_D3D11_AWARE=" + std::to_string(d3dAware));
        }
    }

    ICodecAPI* api = nullptr;
    if (SUCCEEDED(mft_->QueryInterface(IID_PPV_ARGS(&api)))) {
        VARIANT v{};
        v.vt = VT_BOOL;
        v.boolVal = VARIANT_TRUE;
        api->SetValue(&CODECAPI_AVLowLatencyMode, &v);
        api->Release();
    }

    IMFMediaType* inType = nullptr;
    MFCreateMediaType(&inType);
    inType->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Video);
    inType->SetGUID(MF_MT_SUBTYPE, MFVideoFormat_H264);
    hr = mft_->SetInputType(0, inType, 0);
    inType->Release();
    if (FAILED(hr)) {
        vdLog("SetInputType failed: " + std::to_string(hr));
        mft_->Release();
        mft_ = nullptr;
        return false;
    }

    IMFMediaType* outType = nullptr;
    for (DWORD i = 0; ; ++i) {
        if (FAILED(mft_->GetOutputAvailableType(0, i, &outType))) break;
        GUID sub{};
        outType->GetGUID(MF_MT_SUBTYPE, &sub);
        if (sub == MFVideoFormat_NV12) {
            mft_->SetOutputType(0, outType, 0);
            outType->Release();
            break;
        }
        outType->Release();
    }

    mft_->ProcessMessage(MFT_MESSAGE_NOTIFY_BEGIN_STREAMING, 0);
    mft_->ProcessMessage(MFT_MESSAGE_NOTIFY_START_OF_STREAM, 0);
    return true;
}

std::string VideoDecoder::statusInfo() const {
    if (gotGpuOutput_) return "D3D11VA HW (" + adapterName_ + ")";
    if (hardwareActive_) return "D3D11VA Ready (" + adapterName_ + ")";
    return "SW Fallback";
}

ID3D11Texture2D* VideoDecoder::acquirePoolTexture(UINT w, UINT h, DXGI_FORMAT fmt) {
    if (poolW_ != w || poolH_ != h || poolFmt_ != fmt) {
        for (auto* t : texPool_) t->Release();
        texPool_.clear();
        poolW_ = w; poolH_ = h; poolFmt_ = fmt;
    }
    if (!texPool_.empty()) {
        auto* t = texPool_.back();
        texPool_.pop_back();
        return t;
    }
    D3D11_TEXTURE2D_DESC d{};
    d.Width = w;
    d.Height = h;
    d.MipLevels = 1;
    d.ArraySize = 1;
    d.Format = fmt;
    d.SampleDesc.Count = 1;
    d.Usage = D3D11_USAGE_DEFAULT;
    d.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
    ID3D11Texture2D* tex = nullptr;
    if (FAILED(device_->CreateTexture2D(&d, nullptr, &tex))) {
        // Fallback without RT/SR flags if format restricts bind flags
        d.BindFlags = 0;
        device_->CreateTexture2D(&d, nullptr, &tex);
    }
    return tex;
}

void VideoDecoder::recyclePoolTexture(ID3D11Texture2D* tex) {
    if (!tex) return;
    D3D11_TEXTURE2D_DESC d{};
    tex->GetDesc(&d);
    if (d.Width == poolW_ && d.Height == poolH_ && d.Format == poolFmt_ && texPool_.size() < 160) {
        texPool_.push_back(tex);
    } else {
        tex->Release();
    }
}

void VideoDecoder::clearQueue() {
    std::lock_guard<std::mutex> qlk(queueMutex_);
    while (!frameQueue_.empty()) {
        recyclePoolTexture(frameQueue_.front().tex);
        frameQueue_.pop_front();
    }
}

void VideoDecoder::reset() {
    clearQueue();
    {
        std::lock_guard<std::mutex> qlk(queueMutex_);
        while (texPool_.size() > 16) {
            texPool_.back()->Release();
            texPool_.pop_back();
        }
    }
    {
        std::lock_guard<std::mutex> dlk(displayMutex_);
        if (displayTex_) { displayTex_->Release(); displayTex_ = nullptr; }
        hasDisplayFrame_.store(false);
    }
    videoW_.store(0);
    videoH_.store(0);
    std::lock_guard<std::mutex> lk(decMutex_);
    configureDecoder();
}

void VideoDecoder::shutdown() {
    clearQueue();
    {
        std::lock_guard<std::mutex> qlk(queueMutex_);
        for (auto* t : texPool_) t->Release();
        texPool_.clear();
    }
    {
        std::lock_guard<std::mutex> dlk(displayMutex_);
        if (displayTex_) { displayTex_->Release(); displayTex_ = nullptr; }
        hasDisplayFrame_.store(false);
    }
    std::lock_guard<std::mutex> lk(decMutex_);
    if (swStaging_) { swStaging_->Release(); swStaging_ = nullptr; }
    if (vp_) { vp_->Release(); vp_ = nullptr; }
    if (vpEnum_) { vpEnum_->Release(); vpEnum_ = nullptr; }
    if (mft_) {
        mft_->ProcessMessage(MFT_MESSAGE_NOTIFY_END_OF_STREAM, 0);
        mft_->Release();
        mft_ = nullptr;
    }
    if (dxgiMgr_) { dxgiMgr_->Release(); dxgiMgr_ = nullptr; }
    if (videoContext_) { videoContext_->Release(); videoContext_ = nullptr; }
    if (videoDevice_) { videoDevice_->Release(); videoDevice_ = nullptr; }
}

int VideoDecoder::decodeIntoQueue(const uint8_t* data, size_t len, uint64_t ptsUs) {
    std::lock_guard<std::mutex> lk(decMutex_);
    if (!mft_ || len == 0) return 0;

    auto makeSample = [&](IMFSample** out) -> bool {
        IMFMediaBuffer* buf = nullptr;
        if (FAILED(MFCreateMemoryBuffer(static_cast<DWORD>(len), &buf))) return false;
        BYTE* dst = nullptr;
        if (SUCCEEDED(buf->Lock(&dst, nullptr, nullptr))) {
            memcpy(dst, data, len);
            buf->Unlock();
            buf->SetCurrentLength(static_cast<DWORD>(len));
        }
        MFCreateSample(out);
        (*out)->AddBuffer(buf);
        (*out)->SetSampleTime(static_cast<LONGLONG>(ptsUs * 10));
        buf->Release();
        return true;
    };

    IMFSample* sample = nullptr;
    if (!makeSample(&sample)) return 0;
    HRESULT hr = mft_->ProcessInput(0, sample, 0);
    sample->Release();

    int decoded = 0;
    if (hr == MF_E_NOTACCEPTING) {
        decoded += drainOutputs();
        IMFSample* s2 = nullptr;
        if (makeSample(&s2)) {
            mft_->ProcessInput(0, s2, 0);
            s2->Release();
        }
    } else if (FAILED(hr)) {
        return 0;
    }
    decoded += drainOutputs();
    return decoded;
}

int VideoDecoder::drainOutputs() {
    int count = 0;
    for (;;) {
        MFT_OUTPUT_STREAM_INFO osi{};
        mft_->GetOutputStreamInfo(0, &osi);
        bool mftAllocates = (osi.dwFlags & MFT_OUTPUT_STREAM_PROVIDES_SAMPLES) != 0;

        MFT_OUTPUT_DATA_BUFFER odb{};
        IMFSample* outSample = nullptr;
        if (!mftAllocates) {
            MFCreateSample(&outSample);
            IMFMediaBuffer* outBuf = nullptr;
            DWORD sz = std::max<DWORD>(osi.cbSize, 1920 * 1088 * 2);
            MFCreateMemoryBuffer(sz, &outBuf);
            outSample->AddBuffer(outBuf);
            outBuf->Release();
            odb.pSample = outSample;
        }

        DWORD status = 0;
        HRESULT hr = mft_->ProcessOutput(0, 1, &odb, &status);
        if (odb.pEvents) odb.pEvents->Release();

        if (hr == MF_E_TRANSFORM_STREAM_CHANGE) {
            if (outSample) outSample->Release();
            IMFMediaType* newOut = nullptr;
            for (DWORD i = 0; ; ++i) {
                if (FAILED(mft_->GetOutputAvailableType(0, i, &newOut))) break;
                GUID sub{};
                newOut->GetGUID(MF_MT_SUBTYPE, &sub);
                if (sub == MFVideoFormat_NV12) {
                    mft_->SetOutputType(0, newOut, 0);
                    UINT32 w = 0, h = 0;
                    if (SUCCEEDED(MFGetAttributeSize(newOut, MF_MT_FRAME_SIZE, &w, &h))) {
                        videoW_.store(static_cast<int>(w));
                        videoH_.store(static_cast<int>(h));
                        vdLog("Stream format changed: " + std::to_string(w) + "x" + std::to_string(h));
                    }
                    newOut->Release();
                    break;
                }
                newOut->Release();
            }
            continue;
        }

        if (hr == MF_E_TRANSFORM_NEED_MORE_INPUT || FAILED(hr)) {
            if (odb.pSample) odb.pSample->Release();
            break;
        }

        IMFSample* sample = odb.pSample;
        if (sample) {
            LONGLONG sampleTime100ns = 0;
            sample->GetSampleTime(&sampleTime100ns);
            uint64_t ptsUs = (sampleTime100ns > 0) ? static_cast<uint64_t>(sampleTime100ns / 10) : 0;

            IMFMediaBuffer* buf = nullptr;
            if (SUCCEEDED(sample->GetBufferByIndex(0, &buf))) {
                IMFDXGIBuffer* dxgiBuf = nullptr;
                ID3D11Texture2D* privateTex = nullptr;
                int fw = videoW_.load(), fh = videoH_.load();

                if (SUCCEEDED(buf->QueryInterface(IID_PPV_ARGS(&dxgiBuf)))) {
                    if (!gotGpuOutput_) {
                        gotGpuOutput_ = true;
                        vdLog("ZERO-COPY D3D11VA hardware output ACTIVE!");
                    }
                    ID3D11Texture2D* srcTex = nullptr;
                    UINT subIdx = 0;
                    if (SUCCEEDED(dxgiBuf->GetResource(IID_PPV_ARGS(&srcTex))) &&
                        SUCCEEDED(dxgiBuf->GetSubresourceIndex(&subIdx))) {
                        D3D11_TEXTURE2D_DESC td{};
                        srcTex->GetDesc(&td);
                        if (fw == 0) { fw = static_cast<int>(td.Width); fh = static_cast<int>(td.Height); videoW_.store(fw); videoH_.store(fh); }
                        std::lock_guard<std::mutex> qlk(queueMutex_);
                        privateTex = acquirePoolTexture(td.Width, td.Height, td.Format);
                        if (privateTex) {
                            context_->CopySubresourceRegion(privateTex, 0, 0, 0, 0, srcTex, subIdx, nullptr);
                        }
                        srcTex->Release();
                    } else if (srcTex) {
                        srcTex->Release();
                    }
                    dxgiBuf->Release();
                } else if (fw > 0 && fh > 0) {
                    // Software NV12 upload fallback
                    if (!swStaging_ || swW_ != fw || swH_ != fh) {
                        if (swStaging_) swStaging_->Release();
                        D3D11_TEXTURE2D_DESC d{};
                        d.Width = static_cast<UINT>(fw);
                        d.Height = static_cast<UINT>(fh);
                        d.MipLevels = 1;
                        d.ArraySize = 1;
                        d.Format = DXGI_FORMAT_NV12;
                        d.SampleDesc.Count = 1;
                        d.Usage = D3D11_USAGE_DYNAMIC;
                        d.BindFlags = D3D11_BIND_SHADER_RESOURCE;
                        d.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
                        device_->CreateTexture2D(&d, nullptr, &swStaging_);
                        swW_ = fw; swH_ = fh;
                        vdLog("Using SW NV12 fallback upload");
                    }
                    BYTE* src = nullptr;
                    DWORD cbLen = 0;
                    if (swStaging_ && SUCCEEDED(buf->Lock(&src, nullptr, &cbLen))) {
                        D3D11_MAPPED_SUBRESOURCE map{};
                        if (SUCCEEDED(context_->Map(swStaging_, 0, D3D11_MAP_WRITE_DISCARD, 0, &map))) {
                            for (int r = 0; r < fh; ++r) {
                                memcpy(static_cast<uint8_t*>(map.pData) + r * map.RowPitch, src + r * fw, fw);
                            }
                            uint8_t* dstUv = static_cast<uint8_t*>(map.pData) + fh * map.RowPitch;
                            const uint8_t* srcUv = src + fw * fh;
                            for (int r = 0; r < fh / 2; ++r) {
                                memcpy(dstUv + r * map.RowPitch, srcUv + r * fw, fw);
                            }
                            context_->Unmap(swStaging_, 0);
                            std::lock_guard<std::mutex> qlk(queueMutex_);
                            privateTex = acquirePoolTexture(static_cast<UINT>(fw), static_cast<UINT>(fh), DXGI_FORMAT_NV12);
                            if (privateTex) context_->CopyResource(privateTex, swStaging_);
                        }
                        buf->Unlock();
                    }
                }
                buf->Release();

                if (privateTex) {
                    std::lock_guard<std::mutex> qlk(queueMutex_);
                    // Cap queue to 150 frames (~2.5 sec @ 60fps) for ultra-smooth 2000 ms buffer mode
                    while (frameQueue_.size() >= 150) {
                        recyclePoolTexture(frameQueue_.front().tex);
                        frameQueue_.pop_front();
                    }
                    frameQueue_.push_back(BufferedVideoFrame{ privateTex, ptsUs, fw, fh });
                    count++;
                }
            }
            sample->Release();
        }
    }
    return count;
}

bool VideoDecoder::peekOldestPts(uint64_t& ptsOut) const {
    std::lock_guard<std::mutex> qlk(queueMutex_);
    if (frameQueue_.empty()) return false;
    ptsOut = frameQueue_.front().ptsUs;
    return true;
}

bool VideoDecoder::peekNewestPts(uint64_t& ptsOut) const {
    std::lock_guard<std::mutex> qlk(queueMutex_);
    if (frameQueue_.empty()) return false;
    ptsOut = frameQueue_.back().ptsUs;
    return true;
}

size_t VideoDecoder::queuedFrameCount() const {
    std::lock_guard<std::mutex> qlk(queueMutex_);
    return frameQueue_.size();
}

bool VideoDecoder::advanceToPts(uint64_t targetPtsUs, int64_t& outSyncDeltaUs) {
    BufferedVideoFrame picked{};
    bool found = false;
    {
        std::lock_guard<std::mutex> qlk(queueMutex_);
        while (!frameQueue_.empty() && frameQueue_.front().ptsUs <= targetPtsUs) {
            if (found) recyclePoolTexture(picked.tex);
            picked = frameQueue_.front();
            frameQueue_.pop_front();
            found = true;
        }
    }
    if (!found) return false;

    outSyncDeltaUs = static_cast<int64_t>(picked.ptsUs) - static_cast<int64_t>(targetPtsUs);
    ID3D11Texture2D* old = nullptr;
    {
        std::lock_guard<std::mutex> dlk(displayMutex_);
        old = displayTex_;
        displayTex_ = picked.tex;
        displayW_ = picked.width;
        displayH_ = picked.height;
        hasDisplayFrame_.store(true);
    }
    if (old) {
        std::lock_guard<std::mutex> qlk(queueMutex_);
        recyclePoolTexture(old);
    }
    return true;
}

bool VideoDecoder::ensureVideoProcessor(int inW, int inH, int outW, int outH) {
    if (!videoDevice_ || !videoContext_) return false;
    if (vp_ && vpInW_ == inW && vpInH_ == inH && vpOutW_ == outW && vpOutH_ == outH) return true;
    if (vp_) { vp_->Release(); vp_ = nullptr; }
    if (vpEnum_) { vpEnum_->Release(); vpEnum_ = nullptr; }

    D3D11_VIDEO_PROCESSOR_CONTENT_DESC cd{};
    cd.InputFrameFormat = D3D11_VIDEO_FRAME_FORMAT_PROGRESSIVE;
    cd.InputWidth = static_cast<UINT>(inW);
    cd.InputHeight = static_cast<UINT>(inH);
    cd.OutputWidth = static_cast<UINT>(outW);
    cd.OutputHeight = static_cast<UINT>(outH);
    cd.Usage = D3D11_VIDEO_USAGE_OPTIMAL_QUALITY;

    if (FAILED(videoDevice_->CreateVideoProcessorEnumerator(&cd, &vpEnum_))) return false;
    if (FAILED(videoDevice_->CreateVideoProcessor(vpEnum_, 0, &vp_))) return false;
    vpInW_ = inW; vpInH_ = inH; vpOutW_ = outW; vpOutH_ = outH;
    return true;
}

bool VideoDecoder::renderTo(ID3D11Texture2D* backBuffer, int viewW, int viewH) {
    std::lock_guard<std::mutex> dlk(displayMutex_);
    if (!displayTex_ || !backBuffer || viewW <= 0 || viewH <= 0) return false;

    D3D11_TEXTURE2D_DESC td{};
    displayTex_->GetDesc(&td);
    int inW = (displayW_ > 0) ? displayW_ : static_cast<int>(td.Width);
    int inH = (displayH_ > 0) ? displayH_ : static_cast<int>(td.Height);

    if (!ensureVideoProcessor(static_cast<int>(td.Width), static_cast<int>(td.Height), viewW, viewH))
        return false;

    double srcAspect = double(inW) / double(inH);
    double dstAspect = double(viewW) / double(viewH);
    RECT dstRect{};
    if (srcAspect > dstAspect) {
        int fitH = static_cast<int>(viewW / srcAspect);
        int top = (viewH - fitH) / 2;
        dstRect = { 0, top, viewW, top + fitH };
    } else {
        int fitW = static_cast<int>(viewH * srcAspect);
        int left = (viewW - fitW) / 2;
        dstRect = { left, 0, left + fitW, viewH };
    }

    D3D11_VIDEO_PROCESSOR_INPUT_VIEW_DESC ivd{};
    ivd.FourCC = 0;
    ivd.ViewDimension = D3D11_VPIV_DIMENSION_TEXTURE2D;
    ivd.Texture2D.MipSlice = 0;
    ivd.Texture2D.ArraySlice = 0;

    ID3D11VideoProcessorInputView* inView = nullptr;
    if (FAILED(videoDevice_->CreateVideoProcessorInputView(displayTex_, vpEnum_, &ivd, &inView)))
        return false;

    D3D11_VIDEO_PROCESSOR_OUTPUT_VIEW_DESC ovd{};
    ovd.ViewDimension = D3D11_VPOV_DIMENSION_TEXTURE2D;
    ovd.Texture2D.MipSlice = 0;

    ID3D11VideoProcessorOutputView* outView = nullptr;
    if (FAILED(videoDevice_->CreateVideoProcessorOutputView(backBuffer, vpEnum_, &ovd, &outView))) {
        inView->Release();
        return false;
    }

    RECT srcRect{ 0, 0, inW, inH };
    RECT fullRect{ 0, 0, viewW, viewH };
    D3D11_VIDEO_COLOR bg{};
    bg.RGBA = { 0.067f, 0.075f, 0.094f, 1.0f };
    videoContext_->VideoProcessorSetOutputBackgroundColor(vp_, FALSE, &bg);
    videoContext_->VideoProcessorSetOutputTargetRect(vp_, TRUE, &fullRect);
    videoContext_->VideoProcessorSetStreamSourceRect(vp_, 0, TRUE, &srcRect);
    videoContext_->VideoProcessorSetStreamDestRect(vp_, 0, TRUE, &dstRect);
    videoContext_->VideoProcessorSetStreamFrameFormat(vp_, 0, D3D11_VIDEO_FRAME_FORMAT_PROGRESSIVE);

    D3D11_VIDEO_PROCESSOR_STREAM stream{};
    stream.Enable = TRUE;
    stream.pInputSurface = inView;

    HRESULT hr = videoContext_->VideoProcessorBlt(vp_, outView, 0, 1, &stream);
    outView->Release();
    inView->Release();
    return SUCCEEDED(hr);
}

} // namespace nc
