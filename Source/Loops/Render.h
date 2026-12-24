// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <JuceHeader.h>
#include <array>
#include <atomic>
#include <cstdint>
#include <functional>

namespace loops
{
struct RenderSettings
{
    double stretch = 2.0;
    double fft = 0.7;
    static constexpr int maximumPitchCents = 2400;
    static constexpr double minimumFilterHz = 20.0;
    static constexpr double maximumFilterHz = 20000.0;

    double filterLowHz = minimumFilterHz;
    double filterHighHz = maximumFilterHz;
    double manualSeamSeconds = 6.0;
    int pitchCents = 0;
    bool autoSeam = true;

    bool operator==(const RenderSettings& other) const noexcept
    {
        return stretch == other.stretch && fft == other.fft
            && filterLowHz == other.filterLowHz && filterHighHz == other.filterHighHz
            && manualSeamSeconds == other.manualSeamSeconds && pitchCents == other.pitchCents
            && autoSeam == other.autoSeam;
    }
    bool operator!=(const RenderSettings& other) const noexcept { return !(*this == other); }
};

int effectiveFft(double normalized);

class RenderAudio
{
public:
    explicit RenderAudio(double outputRate);
    ~RenderAudio();

    const double rate;
    int64_t nominalFrames = 0;
    double sourceDuration = 0.0;
    std::atomic<int64_t> available{0};
    std::atomic<int64_t> overlapFrames{-1};
    std::atomic<int64_t> playhead{0};
    std::atomic<bool> failed{false}, earlyEntrance{false};
    std::array<std::atomic<float>, 160> peaks{};

    bool sample(int64_t nominalFrame, float& left, float& right) const noexcept;
    bool offlineSample(int64_t nominalFrame, float& left, float& right) const noexcept;
    int64_t cycleFrames() const noexcept;
    int64_t cycleStart() const noexcept;
    void prefetch() const noexcept;

    // Persist the exact baked cycle without the temporary first-pass prefix.
    int64_t committedCacheSize() const noexcept;
    bool writeCommittedCache(juce::OutputStream&) const;
    juce::Result readCommittedCache(juce::InputStream&, int64_t bytes);

private:
    friend juce::Result render(const RenderSettings&, const juce::File&, RenderAudio&, bool,
                               const std::function<void()>&, const std::function<bool()>&,
                               juce::AudioBuffer<float>*, double);
    friend juce::Result exportCycle(const RenderAudio&, const juce::File&);

    juce::Result allocateCache();
    void populateReadAhead(int64_t start, int64_t end) const noexcept;
    bool acquirePage(int64_t frame, float& left, float& right) const noexcept;

    struct ReadAhead;
    std::unique_ptr<ReadAhead> readAhead;
    juce::File cacheFile;
    int fd = -1;
    float* samples = nullptr;
    size_t byteCount = 0;
    bool memoryCache = false;
};

juce::Result render(const RenderSettings&, const juce::File&, RenderAudio&, bool fastEntrance,
                    const std::function<void()>& onPlayable, const std::function<bool()>& cancelled,
                    juce::AudioBuffer<float>* captured = nullptr, double captureRate = 0);
juce::Result exportCycle(const RenderAudio&, const juce::File&);
}
