#pragma once
#include <atomic>
#include <cstdint>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace nc {

/**
 * Low-jitter WASAPI shared-mode audio renderer with a 2-second float32 ring buffer
 * synchronized with the video presentation clock via pre-roll gating (`setPaused`).
 */
class AudioRenderer {
public:
    AudioRenderer();
    ~AudioRenderer();

    bool start(const std::string& codec, int sampleRate, int channels);
    void stop();
    void clearBuffer();
    void setPaused(bool paused) { paused_.store(paused); }
    bool isPaused() const { return paused_.load(); }

    void pushPacket(uint8_t streamType, const uint8_t* data, size_t len);
    int queuedMs() const;

    void setMuted(bool muted) { muted_.store(muted); }
    bool isMuted() const { return muted_.load(); }
    bool isActive() const { return running_.load(); }

    void setTargetBufferMs(int ms) { targetBufferMs_.store(ms); }

private:
    void renderLoop();
    void pushPcmFloat(const float* samples, size_t frameCount);
    void pushPcm16(const int16_t* samples, size_t frameCount);
    bool initOpusDecoder(int sampleRate, int channels);
    void decodeOpusPacket(const uint8_t* data, size_t len);
    void releaseOpusDecoder();

    std::atomic<bool> running_{ false };
    std::atomic<bool> paused_{ true }; // stay paused during pre-roll so A/V start locked!
    std::atomic<bool> muted_{ false };
    std::atomic<int>  targetBufferMs_{ 750 };
    std::thread thread_;

    // 4.0-second stereo float32 ring buffer (48kHz * 4s = 192000 frames)
    static constexpr size_t kRingFrames = 192000;
    std::vector<float> ring_;
    std::atomic<size_t> readIdx_{ 0 };
    std::atomic<size_t> writeIdx_{ 0 };
    int targetSampleRate_ = 48000;
    int targetChannels_ = 2;

    void* opusMft_ = nullptr;
    std::mutex opusMutex_;
    bool opusUsesFloat_ = true;
};

} // namespace nc
