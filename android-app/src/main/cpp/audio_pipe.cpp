#include "audio_pipe.h"

#include <cstdio>
#include <cstring>
#include <algorithm>

namespace androwin {

// ---------------------------------------------------------------------------
// AudioRing
// ---------------------------------------------------------------------------

AudioRing::AudioRing(size_t capacityFrames)
    : capacityFrames_(capacityFrames ? capacityFrames : 1) {
    buf_.assign(capacityFrames_ * 2, 0); // max 2 channels allocated up front
}

void AudioRing::configure(int sampleRate, int channels) {
    std::lock_guard<std::mutex> lock(mutex_);
    sampleRate_ = sampleRate > 0 ? sampleRate : 48000;
    channels_ = (channels == 1) ? 1 : 2;
    buf_.assign(capacityFrames_ * channels_, 0);
    head_ = 0;
    count_ = 0;
}

size_t AudioRing::write(const int16_t* frames, size_t frameCount) {
    std::lock_guard<std::mutex> lock(mutex_);
    if (frameCount == 0) return 0;

    // Overflow policy: keep the newest audio; drop oldest frames.
    if (frameCount >= capacityFrames_) {
        // Only the last capacityFrames_ survive.
        size_t skip = frameCount - capacityFrames_;
        frames += skip * channels_;
        frameCount = capacityFrames_;
        head_ = 0;
        count_ = 0;
    } else if (count_ + frameCount > capacityFrames_) {
        size_t drop = count_ + frameCount - capacityFrames_;
        head_ = (head_ + drop) % capacityFrames_;
        count_ -= drop;
    }

    size_t tail = (head_ + count_) % capacityFrames_;
    for (size_t i = 0; i < frameCount; ++i) {
        size_t pos = (tail + i) % capacityFrames_;
        std::memcpy(&buf_[pos * channels_], frames + i * channels_,
                    sizeof(int16_t) * channels_);
    }
    count_ += frameCount;
    return frameCount;
}

size_t AudioRing::read(int16_t* out, size_t frameCount) {
    std::lock_guard<std::mutex> lock(mutex_);
    size_t n = std::min(frameCount, count_);
    for (size_t i = 0; i < n; ++i) {
        size_t pos = (head_ + i) % capacityFrames_;
        std::memcpy(out + i * channels_, &buf_[pos * channels_],
                    sizeof(int16_t) * channels_);
    }
    head_ = (head_ + n) % capacityFrames_;
    count_ -= n;
    return n;
}

size_t AudioRing::available() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return count_;
}

void AudioRing::clear() {
    std::lock_guard<std::mutex> lock(mutex_);
    head_ = 0;
    count_ = 0;
}

// ---------------------------------------------------------------------------
// WavWriter
// ---------------------------------------------------------------------------

namespace {

void putU32(uint8_t* p, uint32_t v) {
    p[0] = v & 0xFF; p[1] = (v >> 8) & 0xFF; p[2] = (v >> 16) & 0xFF; p[3] = v >> 24;
}
void putU16(uint8_t* p, uint16_t v) {
    p[0] = v & 0xFF; p[1] = v >> 8;
}

} // namespace

bool WavWriter::open(const std::string& path, int sampleRate, int channels) {
    close();
    FILE* f = fopen(path.c_str(), "wb");
    if (!f) return false;

    f_ = f;
    sampleRate_ = sampleRate > 0 ? sampleRate : 48000;
    channels_ = (channels == 1) ? 1 : 2;
    framesWritten_ = 0;

    // Placeholder 44-byte canonical WAV header; sizes patched on close().
    uint8_t hdr[44] = {0};
    std::memcpy(hdr, "RIFF", 4);
    putU32(hdr + 4, 36);              // RIFF size, patched later
    std::memcpy(hdr + 8, "WAVE", 4);
    std::memcpy(hdr + 12, "fmt ", 4);
    putU32(hdr + 16, 16);             // fmt chunk size
    putU16(hdr + 20, 1);              // PCM
    putU16(hdr + 22, (uint16_t)channels_);
    putU32(hdr + 24, (uint32_t)sampleRate_);
    putU32(hdr + 28, (uint32_t)(sampleRate_ * channels_ * 2)); // byte rate
    putU16(hdr + 32, (uint16_t)(channels_ * 2));               // block align
    putU16(hdr + 34, 16);             // bits per sample
    std::memcpy(hdr + 36, "data", 4);
    putU32(hdr + 40, 0);              // data size, patched later
    fwrite(hdr, 1, 44, f);
    return true;
}

void WavWriter::write(const int16_t* frames, size_t frameCount) {
    if (!f_ || !frames) return;
    fwrite(frames, sizeof(int16_t) * channels_, frameCount, (FILE*)f_);
    framesWritten_ += (long)frameCount;
}

bool WavWriter::close() {
    if (!f_) return true;
    FILE* f = (FILE*)f_;
    f_ = nullptr;

    uint32_t dataSize = (uint32_t)(framesWritten_ * channels_ * 2);
    uint32_t riffSize = 36 + dataSize;

    uint8_t patch[4];
    fseek(f, 4, SEEK_SET);
    putU32(patch, riffSize);
    fwrite(patch, 1, 4, f);
    fseek(f, 40, SEEK_SET);
    putU32(patch, dataSize);
    fwrite(patch, 1, 4, f);
    return fclose(f) == 0;
}

} // namespace androwin
