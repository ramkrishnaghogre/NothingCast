#pragma once
#include <d3d11.h>
#include <dxgi1_2.h>
#include <mfidl.h>
#include <mfobjects.h>
#include <atomic>
#include <cstdint>
#include <deque>
#include <mutex>
#include <string>
#include <vector>

namespace nc {

struct BufferedVideoFrame {
    ID3D11Texture2D* tex = nullptr; // Owned private GPU NV12 texture copy (never stalls MF DPB!)
    uint64_t ptsUs = 0;
    int width = 0;
    int height = 0;
};

/**
 * Hardware-accelerated H.264 decoder using Media Foundation + D3D11VA on Intel UHD Graphics 620.
 * Zero CPU readback: decoded NV12 surfaces are GPU-copied into a private ring queue so the
 * decoder never stalls, then presented at exact PTS timestamps via ID3D11VideoProcessor.
 */
class VideoDecoder {
public:
    VideoDecoder();
    ~VideoDecoder();

    bool init(ID3D11Device* device, ID3D11DeviceContext* context);
    void reset();
    void shutdown();

    // Decodes an H.264 Annex-B access unit and pushes resulting frame(s) into the GPU ring queue.
    int decodeIntoQueue(const uint8_t* data, size_t len, uint64_t ptsUs);

    // Pops and promotes the latest queued frame whose ptsUs <= targetPtsUs.
    // Returns true if a new frame was promoted for display.
    bool advanceToPts(uint64_t targetPtsUs, int64_t& outSyncDeltaUs);

    // Peeks oldest queued frame PTS (returns false if queue empty).
    bool peekOldestPts(uint64_t& ptsOut) const;
    bool peekNewestPts(uint64_t& ptsOut) const;
    size_t queuedFrameCount() const;
    void clearQueue();

    // Blits the currently promoted frame into `backBuffer` preserving aspect ratio.
    bool renderTo(ID3D11Texture2D* backBuffer, int viewW, int viewH);

    int videoWidth() const { return videoW_.load(); }
    int videoHeight() const { return videoH_.load(); }
    bool hasFrame() const { return hasDisplayFrame_.load(); }
    bool isHardware() const { return hardwareActive_; }
    std::string statusInfo() const;

private:
    bool configureDecoder();
    int drainOutputs();
    ID3D11Texture2D* acquirePoolTexture(UINT w, UINT h, DXGI_FORMAT fmt);
    void recyclePoolTexture(ID3D11Texture2D* tex);
    bool ensureVideoProcessor(int inW, int inH, int outW, int outH);

    ID3D11Device* device_ = nullptr;
    ID3D11DeviceContext* context_ = nullptr;
    IMFDXGIDeviceManager* dxgiMgr_ = nullptr;
    UINT resetToken_ = 0;

    IMFTransform* mft_ = nullptr;
    bool hardwareActive_ = false;
    bool gotGpuOutput_ = false;
    std::string adapterName_;
    std::mutex decMutex_;

    // Thread-safe GPU texture ring queue + free pool (zero per-frame VRAM alloc churn!)
    mutable std::mutex queueMutex_;
    std::deque<BufferedVideoFrame> frameQueue_;
    std::vector<ID3D11Texture2D*> texPool_;
    UINT poolW_ = 0, poolH_ = 0;
    DXGI_FORMAT poolFmt_ = DXGI_FORMAT_UNKNOWN;

    // Currently displayed GPU texture
    std::mutex displayMutex_;
    ID3D11Texture2D* displayTex_ = nullptr;
    int displayW_ = 0, displayH_ = 0;
    std::atomic<int> videoW_{ 0 };
    std::atomic<int> videoH_{ 0 };
    std::atomic<bool> hasDisplayFrame_{ false };

    // Hardware color converter / scaler (NV12 -> BGRA)
    ID3D11VideoDevice* videoDevice_ = nullptr;
    ID3D11VideoContext* videoContext_ = nullptr;
    ID3D11VideoProcessorEnumerator* vpEnum_ = nullptr;
    ID3D11VideoProcessor* vp_ = nullptr;
    int vpInW_ = 0, vpInH_ = 0, vpOutW_ = 0, vpOutH_ = 0;

    // Software NV12 upload staging (used only if hardware D3D11VA output isn't active)
    ID3D11Texture2D* swStaging_ = nullptr;
    int swW_ = 0, swH_ = 0;
};

} // namespace nc
