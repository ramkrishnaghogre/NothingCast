#include "audio_renderer.hpp"
#include "protocol.hpp"

#include <windows.h>
#include <audioclient.h>
#include <avrt.h>
#include <mfapi.h>
#include <mfidl.h>
#include <mferror.h>
#include <mmdeviceapi.h>

#include <algorithm>
#include <cstring>

namespace nc {

AudioRenderer::AudioRenderer() : ring_(kRingFrames * 2, 0.0f) {}

AudioRenderer::~AudioRenderer() {
    stop();
}

bool AudioRenderer::start(const std::string& codec, int sampleRate, int channels) {
    stop();
    if (codec == "off") return false;
    targetSampleRate_ = (sampleRate > 0) ? sampleRate : 48000;
    targetChannels_ = (channels > 0) ? channels : 2;
    readIdx_.store(0);
    writeIdx_.store(0);
    paused_.store(true); // pre-roll until clock anchor unlocks both audio & video

    if (codec == "opus") {
        initOpusDecoder(targetSampleRate_, targetChannels_);
    }

    running_.store(true);
    thread_ = std::thread(&AudioRenderer::renderLoop, this);
    return true;
}

void AudioRenderer::stop() {
    running_.store(false);
    paused_.store(true);
    if (thread_.joinable()) thread_.join();
    releaseOpusDecoder();
}

void AudioRenderer::clearBuffer() {
    readIdx_.store(writeIdx_.load(std::memory_order_acquire), std::memory_order_release);
}

int AudioRenderer::queuedMs() const {
    size_t w = writeIdx_.load(std::memory_order_acquire);
    size_t r = readIdx_.load(std::memory_order_acquire);
    size_t avail = (w >= r) ? (w - r) : (kRingFrames - r + w);
    return static_cast<int>((avail * 1000ULL) / static_cast<size_t>(targetSampleRate_));
}

void AudioRenderer::pushPacket(uint8_t streamType, const uint8_t* data, size_t len) {
    if (!running_.load() || len == 0) return;
    if (streamType == STREAM_AUDIO_PCM16) {
        size_t frames = len / (2 * sizeof(int16_t));
        pushPcm16(reinterpret_cast<const int16_t*>(data), frames);
    } else if (streamType == STREAM_AUDIO_OPUS) {
        decodeOpusPacket(data, len);
    }
}

void AudioRenderer::pushPcm16(const int16_t* samples, size_t frameCount) {
    size_t w = writeIdx_.load(std::memory_order_relaxed);
    size_t r = readIdx_.load(std::memory_order_acquire);
    size_t avail = (w >= r) ? (w - r) : (kRingFrames - r + w);
    // Allow generous buffering up to targetBuffer + 450 ms before trimming
    // Keep audio queue tightly matched to targetBufferMs (+250 ms cushion for 1.5-2s buffers)
    size_t maxFrames = static_cast<size_t>((targetBufferMs_.load() + 250) * (targetSampleRate_ / 1000));
    if (avail > maxFrames) {
        size_t keep = static_cast<size_t>(targetBufferMs_.load() * (targetSampleRate_ / 1000));
        r = (w + kRingFrames - keep) % kRingFrames;
        readIdx_.store(r, std::memory_order_release);
    }
    for (size_t i = 0; i < frameCount; ++i) {
        size_t next = (w + 1) % kRingFrames;
        if (next == r) break;
        ring_[w * 2]     = samples[i * 2]     / 32768.0f;
        ring_[w * 2 + 1] = samples[i * 2 + 1] / 32768.0f;
        w = next;
    }
    writeIdx_.store(w, std::memory_order_release);
}

void AudioRenderer::pushPcmFloat(const float* samples, size_t frameCount) {
    size_t w = writeIdx_.load(std::memory_order_relaxed);
    size_t r = readIdx_.load(std::memory_order_acquire);
    size_t avail = (w >= r) ? (w - r) : (kRingFrames - r + w);
    // Keep audio queue tightly matched to targetBufferMs (+250 ms cushion for 1.5-2s buffers)
    size_t maxFrames = static_cast<size_t>((targetBufferMs_.load() + 250) * (targetSampleRate_ / 1000));
    if (avail > maxFrames) {
        size_t keep = static_cast<size_t>(targetBufferMs_.load() * (targetSampleRate_ / 1000));
        r = (w + kRingFrames - keep) % kRingFrames;
        readIdx_.store(r, std::memory_order_release);
    }
    for (size_t i = 0; i < frameCount; ++i) {
        size_t next = (w + 1) % kRingFrames;
        if (next == r) break;
        ring_[w * 2]     = samples[i * 2];
        ring_[w * 2 + 1] = samples[i * 2 + 1];
        w = next;
    }
    writeIdx_.store(w, std::memory_order_release);
}

bool AudioRenderer::initOpusDecoder(int sampleRate, int channels) {
    std::lock_guard<std::mutex> lk(opusMutex_);
    releaseOpusDecoder();

    MFT_REGISTER_TYPE_INFO inInfo{ MFMediaType_Audio, MFAudioFormat_Opus };
    IMFActivate** activates = nullptr;
    UINT32 count = 0;
    HRESULT hr = MFTEnumEx(MFT_CATEGORY_AUDIO_DECODER, MFT_ENUM_FLAG_SYNCMFT | MFT_ENUM_FLAG_SORTANDFILTER,
                           &inInfo, nullptr, &activates, &count);
    if (FAILED(hr) || count == 0) return false;

    IMFTransform* mft = nullptr;
    hr = activates[0]->ActivateObject(IID_PPV_ARGS(&mft));
    for (UINT32 i = 0; i < count; ++i) activates[i]->Release();
    CoTaskMemFree(activates);
    if (FAILED(hr) || !mft) return false;

    IMFMediaType* inType = nullptr;
    MFCreateMediaType(&inType);
    inType->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Audio);
    inType->SetGUID(MF_MT_SUBTYPE, MFAudioFormat_Opus);
    inType->SetUINT32(MF_MT_AUDIO_NUM_CHANNELS, static_cast<UINT32>(channels));
    inType->SetUINT32(MF_MT_AUDIO_SAMPLES_PER_SECOND, static_cast<UINT32>(sampleRate));
    inType->SetUINT32(MF_MT_AUDIO_BITS_PER_SAMPLE, 16);
    hr = mft->SetInputType(0, inType, 0);
    inType->Release();
    if (FAILED(hr)) { mft->Release(); return false; }

    IMFMediaType* chosenOut = nullptr;
    bool isFloat = true;
    for (DWORD idx = 0; ; ++idx) {
        IMFMediaType* outType = nullptr;
        if (FAILED(mft->GetOutputAvailableType(0, idx, &outType))) break;
        GUID sub{};
        UINT32 ch = 0, sr = 0;
        outType->GetGUID(MF_MT_SUBTYPE, &sub);
        outType->GetUINT32(MF_MT_AUDIO_NUM_CHANNELS, &ch);
        outType->GetUINT32(MF_MT_AUDIO_SAMPLES_PER_SECOND, &sr);
        if (sub == MFAudioFormat_Float && ch == 2 && sr == static_cast<UINT32>(sampleRate)) {
            chosenOut = outType; isFloat = true; break;
        }
        if (sub == MFAudioFormat_PCM && ch == 2 && sr == static_cast<UINT32>(sampleRate) && !chosenOut) {
            chosenOut = outType; isFloat = false;
        } else {
            outType->Release();
        }
    }
    if (!chosenOut) { mft->Release(); return false; }
    hr = mft->SetOutputType(0, chosenOut, 0);
    chosenOut->Release();
    if (FAILED(hr)) { mft->Release(); return false; }

    mft->ProcessMessage(MFT_MESSAGE_NOTIFY_BEGIN_STREAMING, 0);
    mft->ProcessMessage(MFT_MESSAGE_NOTIFY_START_OF_STREAM, 0);
    opusMft_ = mft;
    opusUsesFloat_ = isFloat;
    return true;
}

void AudioRenderer::releaseOpusDecoder() {
    if (opusMft_) {
        auto* mft = reinterpret_cast<IMFTransform*>(opusMft_);
        mft->ProcessMessage(MFT_MESSAGE_NOTIFY_END_OF_STREAM, 0);
        mft->Release();
        opusMft_ = nullptr;
    }
}

void AudioRenderer::decodeOpusPacket(const uint8_t* data, size_t len) {
    std::lock_guard<std::mutex> lk(opusMutex_);
    if (!opusMft_) return;
    auto* mft = reinterpret_cast<IMFTransform*>(opusMft_);

    IMFMediaBuffer* inBuf = nullptr;
    if (FAILED(MFCreateMemoryBuffer(static_cast<DWORD>(len), &inBuf))) return;
    BYTE* dst = nullptr;
    if (SUCCEEDED(inBuf->Lock(&dst, nullptr, nullptr))) {
        memcpy(dst, data, len);
        inBuf->Unlock();
        inBuf->SetCurrentLength(static_cast<DWORD>(len));
    }
    IMFSample* inSample = nullptr;
    MFCreateSample(&inSample);
    inSample->AddBuffer(inBuf);
    inBuf->Release();
    HRESULT hr = mft->ProcessInput(0, inSample, 0);
    inSample->Release();
    if (FAILED(hr)) return;

    MFT_OUTPUT_STREAM_INFO osi{};
    mft->GetOutputStreamInfo(0, &osi);
    DWORD outSize = std::max<DWORD>(osi.cbSize, 16384);
    for (;;) {
        IMFMediaBuffer* outBuf = nullptr;
        MFCreateMemoryBuffer(outSize, &outBuf);
        IMFSample* outSample = nullptr;
        MFCreateSample(&outSample);
        outSample->AddBuffer(outBuf);
        outBuf->Release();

        MFT_OUTPUT_DATA_BUFFER odb{};
        odb.pSample = outSample;
        DWORD status = 0;
        hr = mft->ProcessOutput(0, 1, &odb, &status);
        if (odb.pEvents) odb.pEvents->Release();
        if (hr == MF_E_TRANSFORM_NEED_MORE_INPUT || FAILED(hr)) {
            outSample->Release();
            break;
        }
        IMFMediaBuffer* cont = nullptr;
        if (SUCCEEDED(outSample->ConvertToContiguousBuffer(&cont))) {
            BYTE* ptr = nullptr;
            DWORD cbLen = 0;
            if (SUCCEEDED(cont->Lock(&ptr, nullptr, &cbLen)) && cbLen > 0) {
                if (opusUsesFloat_) pushPcmFloat(reinterpret_cast<const float*>(ptr), cbLen / (2 * sizeof(float)));
                else pushPcm16(reinterpret_cast<const int16_t*>(ptr), cbLen / (2 * sizeof(int16_t)));
                cont->Unlock();
            }
            cont->Release();
        }
        outSample->Release();
    }
}

void AudioRenderer::renderLoop() {
    CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    DWORD taskIdx = 0;
    HANDLE hMm = AvSetMmThreadCharacteristicsW(L"Pro Audio", &taskIdx);

    IMMDeviceEnumerator* enumerator = nullptr;
    IMMDevice* device = nullptr;
    IAudioClient* client = nullptr;
    IAudioRenderClient* render = nullptr;
    HANDLE ev = CreateEventW(nullptr, FALSE, FALSE, nullptr);

    if (FAILED(CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL, IID_PPV_ARGS(&enumerator))) ||
        FAILED(enumerator->GetDefaultAudioEndpoint(eRender, eConsole, &device)) ||
        FAILED(device->Activate(__uuidof(IAudioClient), CLSCTX_ALL, nullptr, reinterpret_cast<void**>(&client)))) {
        if (ev) CloseHandle(ev);
        if (hMm) AvRevertMmThreadCharacteristics(hMm);
        if (device) device->Release();
        if (enumerator) enumerator->Release();
        CoUninitialize();
        return;
    }

    // 50 ms WASAPI shared buffer for rock-solid zero-underrun playback
    REFERENCE_TIME hnsDur = 500000;
    WAVEFORMATEXTENSIBLE want{};
    want.Format.wFormatTag = WAVE_FORMAT_EXTENSIBLE;
    want.Format.nChannels = 2;
    want.Format.nSamplesPerSec = static_cast<DWORD>(targetSampleRate_);
    want.Format.wBitsPerSample = 32;
    want.Format.nBlockAlign = 8;
    want.Format.nAvgBytesPerSec = want.Format.nSamplesPerSec * 8;
    want.Format.cbSize = sizeof(WAVEFORMATEXTENSIBLE) - sizeof(WAVEFORMATEX);
    want.Samples.wValidBitsPerSample = 32;
    want.dwChannelMask = SPEAKER_FRONT_LEFT | SPEAKER_FRONT_RIGHT;
    want.SubFormat = KSDATAFORMAT_SUBTYPE_IEEE_FLOAT;

    HRESULT hr = client->Initialize(
        AUDCLNT_SHAREMODE_SHARED,
        AUDCLNT_STREAMFLAGS_EVENTCALLBACK | AUDCLNT_STREAMFLAGS_AUTOCONVERTPCM | AUDCLNT_STREAMFLAGS_SRC_DEFAULT_QUALITY,
        hnsDur, 0, &want.Format, nullptr
    );
    if (SUCCEEDED(hr) &&
        SUCCEEDED(client->SetEventHandle(ev)) &&
        SUCCEEDED(client->GetService(IID_PPV_ARGS(&render)))) {
        UINT32 bufFrames = 0;
        client->GetBufferSize(&bufFrames);
        client->Start();

        while (running_.load()) {
            WaitForSingleObject(ev, 25);
            UINT32 pad = 0;
            if (FAILED(client->GetCurrentPadding(&pad))) break;
            UINT32 avail = (bufFrames > pad) ? (bufFrames - pad) : 0;
            if (avail == 0) continue;

            BYTE* out = nullptr;
            if (FAILED(render->GetBuffer(avail, &out))) continue;
            float* fOut = reinterpret_cast<float*>(out);
            bool muted = muted_.load(std::memory_order_relaxed);
            bool paused = paused_.load(std::memory_order_acquire);

            if (paused) {
                memset(fOut, 0, avail * 2 * sizeof(float));
                render->ReleaseBuffer(avail, 0);
                continue;
            }

            size_t r = readIdx_.load(std::memory_order_relaxed);
            size_t w = writeIdx_.load(std::memory_order_acquire);
            for (UINT32 i = 0; i < avail; ++i) {
                if (r != w) {
                    fOut[i * 2]     = muted ? 0.0f : ring_[r * 2];
                    fOut[i * 2 + 1] = muted ? 0.0f : ring_[r * 2 + 1];
                    r = (r + 1) % kRingFrames;
                } else {
                    fOut[i * 2] = 0.0f;
                    fOut[i * 2 + 1] = 0.0f;
                }
            }
            readIdx_.store(r, std::memory_order_release);
            render->ReleaseBuffer(avail, 0);
        }
        client->Stop();
    }

    if (render) render->Release();
    client->Release();
    device->Release();
    enumerator->Release();
    if (ev) CloseHandle(ev);
    if (hMm) AvRevertMmThreadCharacteristics(hMm);
    CoUninitialize();
}

} // namespace nc
