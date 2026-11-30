#pragma once

// Audio pipe: the host-side core of the Android audio playback path.
//
// Data flow (docs/ROADMAP.md M4): QEMU audio backend -> AudioRing ->
// JNI audioPullFrames -> Android AudioTrack. This module owns the ring
// buffer and a WAV writer used both for the verifiable "wav" audio backend
// and for debugging the live path. Sample format: interleaved 16-bit PCM.

#include <cstdint>
#include <mutex>
#include <string>
#include <vector>

namespace androwin {

class AudioRing {
public:
    // capacityFrames: ring capacity in frames (1 frame = channels samples).
    explicit AudioRing(size_t capacityFrames = 8192);

    void configure(int sampleRate, int channels);
    int sampleRate() const { return sampleRate_; }
    int channels() const { return channels_; }

    // Producer: append frames. On overflow the OLDEST frames are dropped
    // (live audio must stay live — a growing backlog is worse than a skip).
    // Returns the number of frames actually kept.
    size_t write(const int16_t* frames, size_t frameCount);

    // Consumer: remove up to [frameCount] frames into [out], oldest first.
    size_t read(int16_t* out, size_t frameCount);

    size_t available() const;  // frames readable now
    size_t capacity() const { return capacityFrames_; }
    void clear();

private:
    mutable std::mutex mutex_;
    std::vector<int16_t> buf_;   // capacityFrames_ * channels_ samples
    size_t capacityFrames_ = 0;
    size_t head_ = 0;   // read position (frames)
    size_t count_ = 0;  // frames currently buffered
    int sampleRate_ = 48000;
    int channels_ = 2;
};

class WavWriter {
public:
    ~WavWriter() { close(); }

    bool open(const std::string& path, int sampleRate, int channels);
    void write(const int16_t* frames, size_t frameCount);
    bool close();   // patches RIFF/data sizes; true on success

    bool isOpen() const { return f_ != nullptr; }
    long framesWritten() const { return framesWritten_; }

private:
    void* f_ = nullptr; // FILE*
    int sampleRate_ = 0;
    int channels_ = 0;
    long framesWritten_ = 0;
};

} // namespace androwin
