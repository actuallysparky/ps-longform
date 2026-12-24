// SPDX-License-Identifier: GPL-3.0-or-later
#include "Render.h"
#include "../PS_Source/StretchSource.h"

#include <fcntl.h>
#include <sys/mman.h>
#include <unistd.h>

#include <chrono>
#include <cmath>
#include <cstring>
#include <cstdlib>
#include <limits>
#include <mutex>

namespace loops
{
namespace
{
constexpr int blockSize = 4096;
constexpr int channelCount = 2;
constexpr size_t memoryCacheBudget = 128 * 1024 * 1024;
constexpr size_t largestMemoryCache = 24 * 1024 * 1024;
std::atomic<size_t> usedMemoryCache{};

// Matches the upstream standalone's default prebuffer mode.
int nearestFastSize(int size)
{
    const auto fast = [](int value)
    {
        if (value < 2)
            return false;
        for (int factor : { 2, 3, 5, 7, 11 })
            while (value % factor == 0)
                value /= factor;
        return value == 1;
    };
    for (int delta = 0; ; ++delta)
    {
        if (fast(size + delta))
            return size + delta;
        if (fast(size - delta))
            return size - delta;
    }
}

using Power = std::array<double, 8>;

Power spectrum(const float* samples, int64_t start, int64_t length, int channel)
{
    constexpr int order = 9;
    constexpr int size = 1 << order;
    juce::dsp::FFT fft(order);
    Power bands{};
    for (int window = 0; window != 3; ++window)
    {
        std::array<float, size * 2> input{};
        const auto span = std::min<int64_t>(length, size);
        const auto offset = (length - span) * window / 2;
        for (int i = 0; i < span; ++i)
        {
            const auto weight = span > 1
                ? 0.5 - 0.5 * std::cos(juce::MathConstants<double>::twoPi * i / (span - 1)) : 1.0;
            input[size / 2 - span / 2 + i] = static_cast<float>(weight) * samples[(start + offset + i) * 2 + channel];
        }
        fft.performFrequencyOnlyForwardTransform(input.data());
        for (int b = 0; b < static_cast<int>(bands.size()); ++b)
            for (int bin = 1 << b; bin < (2 << b); ++bin)
                bands[b] += static_cast<double>(input[bin]) * input[bin];
    }
    return bands;
}

struct Join
{
    double score = 0.0;
    double correlation = 0.0;
};

Join inspectJoin(const float* samples, int64_t frames, int64_t overlap)
{
    Join result;
    if (overlap <= 0)
        return result;
    const auto tail = frames - overlap;
    for (int channel = 0; channel < channelCount; ++channel)
    {
        double headEnergy = 0.0;
        double tailEnergy = 0.0;
        double covariance = 0.0;
        const auto stride = std::max<int64_t>(1, overlap / 8192);
        for (int64_t i = 0; i < overlap; i += stride)
        {
            const double head = samples[2 * i + channel];
            const double end = samples[2 * (tail + i) + channel];
            headEnergy += head * head;
            tailEnergy += end * end;
            covariance += head * end;
        }
        constexpr double noiseFloor = 1.0e-10;
        const double correlation = std::clamp(covariance / std::sqrt((headEnergy + noiseFloor) * (tailEnergy + noiseFloor)), -1.0, 1.0);
        const auto headSpectrum = spectrum(samples, 0, overlap, channel);
        const auto tailSpectrum = spectrum(samples, tail, overlap, channel);
        double difference = 0.0;
        double energy = noiseFloor;
        for (size_t i = 0; i < headSpectrum.size(); ++i)
        {
            difference += std::abs(std::sqrt(headSpectrum[i]) - std::sqrt(tailSpectrum[i]));
            energy += std::sqrt(headSpectrum[i]) + std::sqrt(tailSpectrum[i]);
        }
        const auto levelDifference = std::abs(std::sqrt(headEnergy) - std::sqrt(tailEnergy))
                                     / (std::sqrt(headEnergy) + std::sqrt(tailEnergy) + noiseFloor);
        result.score += levelDifference + difference / energy + (1.0 - correlation) * 0.5;
        result.correlation += correlation * 0.5;
    }
    return result;
}

int64_t chooseOverlap(const RenderSettings& settings, const float* samples, int64_t frames, double sourceDuration, double rate)
{
    const auto maximum = frames / 2;
    if (!settings.autoSeam)
        return std::llround(std::clamp(settings.manualSeamSeconds * rate, 0.0, static_cast<double>(maximum)));
    const auto estimate = std::min(frames * 0.1, 2.0 * sourceDuration * rate);
    auto best = std::clamp<int64_t>(std::llround(estimate), 0, maximum);
    auto bestScore = inspectJoin(samples, frames, best).score;
    for (double multiplier : { 0.9, 1.1, 0.8, 1.2 })
    {
        const auto overlap = std::clamp<int64_t>(std::llround(estimate * multiplier), best == 0 ? 0 : 1, maximum);
        if (overlap == best || overlap == 0)
            continue;
        const auto score = inspectJoin(samples, frames, overlap).score;
        if (score < bestScore)
        {
            best = overlap;
            bestScore = score;
        }
    }
    return best;
}

void bakeSeam(float* samples, int64_t frames, int64_t overlap, double rate)
{
    if (overlap <= 1)
    {
        // Match the two endpoints without changing the duration.
        const auto edge = std::min<int64_t>(frames / 2, std::max<int64_t>(1, std::llround(rate * 0.002)));
        for (int channel = 0; channel < channelCount && edge > 0; ++channel)
        {
            const auto first = 2 * overlap + channel;
            const auto last = 2 * (frames - 1) + channel;
            const auto a = samples[first];
            const auto b = samples[last];
            for (int64_t i = 0; i < edge && first + i * 2 < last - i * 2; ++i)
            {
                const auto weight = static_cast<float>((1.0 + std::cos(juce::MathConstants<double>::pi * i / edge)) * 0.25);
                samples[first + i * 2] += (b - a) * weight;
                samples[last - i * 2] += (a - b) * weight;
            }
        }
        return;
    }

    const auto correlation = std::max(0.0, inspectJoin(samples, frames, overlap).correlation);
    for (int64_t i = 0; i < overlap; ++i)
    {
        const auto phase = juce::MathConstants<double>::halfPi * i / (overlap - 1);
        const auto tailGain = std::cos(phase);
        const auto headGain = std::sin(phase);
        const auto normalize = 1.0 / std::sqrt(1.0 + 2.0 * correlation * tailGain * headGain);
        for (int channel = 0; channel < channelCount; ++channel)
        {
            auto& tail = samples[2 * (frames - overlap + i) + channel];
            const auto head = samples[2 * i + channel];
            tail = static_cast<float>((tailGain * tail + headGain * head) * normalize);
        }
    }
}

std::mutex fftPlannerMutex;
struct DestroyStretcher
{
    void operator()(StretchAudioSource* source) const
    {
        const std::lock_guard<std::mutex> lock(fftPlannerMutex);
        delete source;
    }
};
}

int effectiveFft(double normalized)
{
    return nearestFastSize(static_cast<int>(std::pow(2.0, 7.0 + std::clamp(normalized, 0.0, 1.0) * 10.0)));
}

struct RenderAudio::ReadAhead
{
    static constexpr int pageFrames = 16384;
    static constexpr int pageCount = 16;

    struct Page
    {
        // A negative reader count means the non-realtime writer is using this page.
        mutable std::atomic<int> readers{0};
        int64_t start = -1;
        std::atomic<int> length{0};
        std::array<float, pageFrames * channelCount> data;
    };

    std::mutex writer;
    std::array<Page, pageCount> pages;
    std::array<Page, 3> wrapPages;
};

RenderAudio::RenderAudio(double outputRate) : rate(outputRate) {}

RenderAudio::~RenderAudio()
{
    if (samples != nullptr)
        munmap(samples, byteCount);
    if (memoryCache)
        usedMemoryCache.fetch_sub(byteCount, std::memory_order_relaxed);
    if (fd >= 0)
        close(fd);
    if (cacheFile != juce::File{})
        cacheFile.deleteFile();
}

juce::Result RenderAudio::allocateCache()
{
    constexpr int64_t bytesPerFrame = sizeof(float) * channelCount;
    if (nominalFrames <= 0 || nominalFrames > std::numeric_limits<int64_t>::max() / bytesPerFrame)
        return juce::Result::fail("The stretched audio exceeds the cache size limit");
    byteCount = static_cast<size_t>(nominalFrames * bytesPerFrame);

    if (byteCount <= largestMemoryCache)
    {
        auto used = usedMemoryCache.load(std::memory_order_relaxed);
        while (used + byteCount <= memoryCacheBudget)
        {
            if (!usedMemoryCache.compare_exchange_weak(used, used + byteCount, std::memory_order_relaxed))
                continue;
            auto* mapping = mmap(nullptr, byteCount, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANON, -1, 0);
            if (mapping != MAP_FAILED)
            {
                memoryCache = true;
                samples = static_cast<float*>(mapping);
                readAhead = std::make_unique<ReadAhead>();
                return juce::Result::ok();
            }
            usedMemoryCache.fetch_sub(byteCount, std::memory_order_relaxed);
            break;
        }
    }

    const auto* temporaryPath = std::getenv("TMPDIR");
    const auto directory = juce::File(temporaryPath && temporaryPath[0] == '/' ? temporaryPath : "/tmp")
                               .getChildFile("PS Longform");
    const auto created = directory.createDirectory();
    if (created.failed())
        return created;
    constexpr int64_t reserve = 64 * 1024 * 1024;
    if (directory.getBytesFreeOnVolume() - reserve < static_cast<int64_t>(byteCount))
        return juce::Result::fail("There is not enough disk space to cache the stretched audio");

    auto path = directory.getChildFile("loop-XXXXXX").getFullPathName().toStdString();
    fd = mkstemp(path.data());
    if (fd < 0)
        return juce::Result::fail("Could not open the loop cache");
    cacheFile = juce::File(path);
    // Reserve real blocks up front so concurrent disk use cannot SIGBUS the renderer.
    fstore_t reservation{ F_ALLOCATEALL, F_PEOFPOSMODE, 0, static_cast<off_t>(byteCount), 0 };
    if (fcntl(fd, F_PREALLOCATE, &reservation) != 0 || ftruncate(fd, static_cast<off_t>(byteCount)) != 0)
        return juce::Result::fail("Could not reserve disk space for the loop cache");
    auto* mapping = mmap(nullptr, byteCount, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    if (mapping == MAP_FAILED)
        return juce::Result::fail("Could not map the loop cache");
    samples = static_cast<float*>(mapping);
    readAhead = std::make_unique<ReadAhead>();
    // Only the mapping and descriptor need to live for this session.
    if (cacheFile.deleteFile())
        cacheFile = juce::File{};
    return juce::Result::ok();
}

void RenderAudio::populateReadAhead(int64_t start, int64_t end) const noexcept
{
    start = std::max<int64_t>(0, start);
    const auto limit = available.load(std::memory_order_acquire);
    end = std::min(end, limit);
    if (start >= end || readAhead == nullptr)
        return;

    const std::lock_guard<std::mutex> lock(readAhead->writer);
    constexpr auto pageFrames = ReadAhead::pageFrames;
    constexpr auto pageCount = ReadAhead::pageCount;
    const auto copyPage = [&](ReadAhead::Page& page, int64_t offset)
    {
        const auto length = static_cast<int>(std::min<int64_t>(pageFrames, limit - offset));
        const auto append = [&](int from)
        {
            if (length <= from)
                return;
            std::memcpy(page.data.data() + from * channelCount, samples + (offset + from) * channelCount,
                        static_cast<size_t>(length - from) * channelCount * sizeof(float));
            page.length.store(length, std::memory_order_release);
        };

        if (page.start == offset)
        {
            append(page.length.load(std::memory_order_relaxed));
            return;
        }
        int idle = 0;
        if (!page.readers.compare_exchange_strong(idle, -1, std::memory_order_acq_rel))
            return;
        page.start = offset;
        append(0);
        page.readers.store(0, std::memory_order_release);
    };

    for (auto offset = start - start % pageFrames; offset < end; offset += pageFrames)
        copyPage(readAhead->pages[static_cast<size_t>((offset / pageFrames) % pageCount)], offset);

    if (cycleFrames() > 0)
    {
        auto offset = cycleStart() / pageFrames * pageFrames;
        for (auto& page : readAhead->wrapPages)
        {
            if (offset >= limit)
                break;
            copyPage(page, offset);
            offset += pageFrames;
        }
    }
}

bool RenderAudio::acquirePage(int64_t frame, float& left, float& right) const noexcept
{
    constexpr auto pageFrames = ReadAhead::pageFrames;
    constexpr auto pageCount = ReadAhead::pageCount;
    const auto block = frame / pageFrames;
    const auto offset = static_cast<int>(frame % pageFrames);
    const auto read = [&](const ReadAhead::Page& page)
    {
        int readers = page.readers.load(std::memory_order_relaxed);
        if (readers < 0 || !page.readers.compare_exchange_strong(readers, readers + 1, std::memory_order_acquire))
            return false;
        const auto found = page.start == block * pageFrames && offset < page.length.load(std::memory_order_acquire);
        if (found)
        {
            left = page.data[2 * offset];
            right = page.data[2 * offset + 1];
        }
        page.readers.fetch_sub(1, std::memory_order_release);
        return found;
    };

    if (read(readAhead->pages[static_cast<size_t>(block % pageCount)]))
        return true;
    const auto wrapBlock = block - cycleStart() / pageFrames;
    return wrapBlock >= 0 && wrapBlock < static_cast<int64_t>(readAhead->wrapPages.size())
        && read(readAhead->wrapPages[static_cast<size_t>(wrapBlock)]);
}

bool RenderAudio::sample(int64_t frame, float& left, float& right) const noexcept
{
    return frame >= 0 && frame < available.load(std::memory_order_acquire) && acquirePage(frame, left, right);
}

// Offline hosts can process faster than the read-ahead worker. The mapping stays
// alive for the voice, and only the published prefix is safe to read.
bool RenderAudio::offlineSample(int64_t frame, float& left, float& right) const noexcept
{
    if (frame < 0 || frame >= available.load(std::memory_order_acquire))
        return false;
    left = samples[2 * frame];
    right = samples[2 * frame + 1];
    return true;
}

int64_t RenderAudio::cycleFrames() const noexcept
{
    const auto overlap = overlapFrames.load(std::memory_order_acquire);
    return overlap < 0 ? 0 : nominalFrames - overlap;
}

int64_t RenderAudio::cycleStart() const noexcept
{
    return std::max<int64_t>(0, overlapFrames.load(std::memory_order_acquire));
}

void RenderAudio::prefetch() const noexcept
{
    const auto cursor = playhead.load(std::memory_order_relaxed);
    constexpr auto page = ReadAhead::pageFrames;
    populateReadAhead(cursor, cursor + page * 4);
}

juce::Result render(const RenderSettings& settings, const juce::File& input, RenderAudio& audio,
                    bool fastEntrance, const std::function<void()>& onPlayable,
                    const std::function<bool()>& cancelled, juce::AudioBuffer<float>* captured, double captureRate)
{
    try
    {
        const auto cancellation = [&] { return cancelled && cancelled(); };
        juce::AudioFormatManager formats;
        formats.registerBasicFormats();
        std::unique_ptr<juce::AudioFormatReader> reader;
        if (captured == nullptr)
        {
            reader.reset(formats.createReaderFor(input));
            if (reader == nullptr)
                return juce::Result::fail("Could not read the retained source");
        }
        const auto frames = captured != nullptr ? captured->getNumSamples() : reader->lengthInSamples;
        const auto sampleRate = captured != nullptr ? captureRate : reader->sampleRate;
        const auto channels = captured != nullptr ? static_cast<unsigned>(captured->getNumChannels())
                                                : reader->numChannels;
        if (frames <= 0 || sampleRate <= 0)
            return juce::Result::fail("Could not read the retained source");
        if (channels == 0 || channels > channelCount)
            return juce::Result::fail("Choose a mono or stereo audio source");

        audio.sourceDuration = static_cast<double>(frames) / sampleRate;
        const auto stretch = std::clamp(settings.stretch, 0.1, 1024.0);
        const auto plannedFrames = static_cast<long double>(audio.sourceDuration) * stretch * audio.rate;
        constexpr long double maxFrames = static_cast<long double>(std::numeric_limits<int64_t>::max())
            / (sizeof(float) * channelCount) - 4096.0L;
        if (!std::isfinite(plannedFrames) || plannedFrames < 0.0 || plannedFrames >= maxFrames)
            return juce::Result::fail("Invalid stretched length");
        audio.nominalFrames = std::max<int64_t>(1, std::llround(plannedFrames));
        const auto allocated = audio.allocateCache();
        if (allocated.failed())
            return allocated;

        const bool filterEnabled = settings.filterLowHz != RenderSettings::minimumFilterHz
            || settings.filterHighHz != RenderSettings::maximumFilterHz;
        std::array<std::unique_ptr<juce::AudioParameterBool>, 9> parameters;
        std::array<juce::AudioParameterBool*, 9> enabled{};
        for (size_t i = 0; i < enabled.size(); ++i)
        {
            const auto name = juce::String("spectrum") + juce::String(static_cast<int>(i));
            const bool state = i == SPT_FreqShift || i == SPT_PitchShift || (i == SPT_Filter && filterEnabled);
            parameters[i] = std::make_unique<juce::AudioParameterBool>(name, name, state);
            enabled[i] = parameters[i].get();
        }

        const auto fft = effectiveFft(settings.fft);
        std::unique_ptr<StretchAudioSource, DestroyStretcher> source;
        {
            const std::lock_guard<std::mutex> lock(fftPlannerMutex);
            source.reset(new StretchAudioSource(channelCount, &formats, enabled));
            if (captured != nullptr)
                source->setAudioBufferAsInputSource(captured, static_cast<int>(sampleRate), captured->getNumSamples());
            else if (auto error = source->setAudioFile(juce::URL(input)); error.isNotEmpty())
                return juce::Result::fail(error);

            auto envelope = std::make_shared<breakpoint_envelope>();
            envelope->SetName("Free filter");
            envelope->AddNode({ 0.0, 0.75 });
            envelope->AddNode({ 1.0, 0.75 });
            source->setFreeFilterEnvelope(std::move(envelope));
            ProcessParameters process;
            process.ratiomix.ratiolevels = { 0, 0, 1, 0, 0, 0, 0, 0 };
            process.pitch_shift.cents = settings.pitchCents;
            process.filter.low = static_cast<REALTYPE>(settings.filterLowHz == RenderSettings::minimumFilterHz
                                                       ? 0.0 : settings.filterLowHz);
            process.filter.high = static_cast<REALTYPE>(settings.filterHighHz == RenderSettings::maximumFilterHz
                                                        ? sampleRate / 2.0 : settings.filterHighHz);
            source->setProcessParameters(&process);
            source->setLoopingEnabled(false);
            source->setLoopXFadeLength(0.0);
            source->setFFTWindowingType(1);
            source->setClippingEnabled(false);
            source->setRate(stretch);
            source->setFFTSize(fft, true);
            source->prepareToPlay(blockSize, audio.rate);
            source->setPaused(false);
        }

        juce::AudioBuffer<float> block(channelCount, blockSize);
        if (frames < fft)
        {
            // The upstream first overlap/add frame begins on an empty preceding hop.
            // Advance into its overlap before taking a cycle shorter than that hop.
            auto warmup = std::llround((fft - frames) * audio.rate
                                       / (2.0 * sampleRate));
            while (warmup > 0)
            {
                if (cancellation())
                    return juce::Result::fail("Render cancelled");
                const auto step = static_cast<int>(std::min<int64_t>(blockSize, warmup));
                source->getNextAudioBlock({ &block, 0, step });
                warmup -= step;
            }
        }
        using Clock = std::chrono::steady_clock;
        const auto renderStarted = Clock::now();
        const auto nominal = audio.nominalFrames;
        const auto maximumOverlap = settings.autoSeam
            ? std::min<int64_t>(nominal / 2, std::llround(std::min(nominal * 0.1, audio.sourceDuration * audio.rate * 2.0) * 1.2))
            : std::llround(std::clamp(settings.manualSeamSeconds * audio.rate, 0.0, static_cast<double>(nominal / 2)));
        const auto rawPrefix = nominal - maximumOverlap;
        const auto canStartEarly = fastEntrance && maximumOverlap > 1 && rawPrefix > audio.rate * 0.5;
        bool started = false;
        bool observedSignal = false;
        int64_t offset = 0;
        while (offset < nominal)
        {
            if (cancellation())
                return juce::Result::fail("Render cancelled");
            const auto count = static_cast<int>(std::min<int64_t>(blockSize, nominal - offset));
            block.clear();
            source->getNextAudioBlock({ &block, 0, count });
            auto* destination = audio.samples + offset * channelCount;
            float binPeak = 0.0f;
            const auto binScale = static_cast<double>(audio.peaks.size()) / nominal;
            auto bin = static_cast<size_t>(offset * binScale);
            const auto publishPeak = [&](size_t index)
            {
                auto& peak = audio.peaks[std::min(index, audio.peaks.size() - 1)];
                peak.store(std::max(peak.load(std::memory_order_relaxed), binPeak), std::memory_order_relaxed);
                observedSignal = observedSignal || binPeak > 1.0e-6f;
            };
            for (int i = 0; i < count; ++i)
            {
                const auto nextBin = static_cast<size_t>((offset + i) * binScale);
                if (nextBin != bin)
                {
                    publishPeak(bin);
                    bin = nextBin;
                    binPeak = 0.0f;
                }
                for (int channel = 0; channel < channelCount; ++channel)
                {
                    const auto value = block.getSample(channel, i);
                    const auto sample = std::isfinite(value) ? value : 0.0f;
                    destination[i * channelCount + channel] = sample;
                    binPeak = std::max(binPeak, std::abs(sample));
                }
            }
            publishPeak(bin);
            offset += count;
            if (!canStartEarly)
                continue;

            const auto exposed = std::min(offset, rawPrefix);
            audio.available.store(exposed, std::memory_order_release);
            const auto lead = exposed / audio.rate;
            const auto elapsed = std::chrono::duration<double>(Clock::now() - renderStarted).count();
            const auto finishEstimate = elapsed * (nominal - offset) / std::max<int64_t>(1, offset);
            if (!started && observedSignal && lead >= 0.064 && offset < nominal
                && (offset >= rawPrefix ? finishEstimate + 0.1 < lead : lead > elapsed * 1.8))
            {
                audio.prefetch();
                started = true;
                audio.earlyEntrance.store(true, std::memory_order_release);
                if (onPlayable)
                    onPlayable();
            }
        }

        const auto overlap = chooseOverlap(settings, audio.samples, nominal, audio.sourceDuration, audio.rate);
        bakeSeam(audio.samples, nominal, overlap, audio.rate);
        audio.overlapFrames.store(overlap, std::memory_order_release);
        audio.available.store(nominal, std::memory_order_release);
        if (!started)
            audio.playhead.store(overlap, std::memory_order_relaxed);
        audio.prefetch();
        if (!started && onPlayable)
            onPlayable();
        return juce::Result::ok();
    }
    catch (const std::bad_alloc&)
    {
        return juce::Result::fail("There is not enough memory to render this source");
    }
}

namespace
{
constexpr int cacheHeaderBytes = 4 * sizeof(int64_t) + 160 * sizeof(float);
constexpr int64_t stereoFrameBytes = channelCount * sizeof(float);
}

int64_t RenderAudio::committedCacheSize() const noexcept
{
    const auto count = cycleFrames();
    if (count <= 0 || available.load(std::memory_order_acquire) != nominalFrames
        || count > (std::numeric_limits<int64_t>::max() - cacheHeaderBytes) / stereoFrameBytes)
        return 0;
    return cacheHeaderBytes + count * stereoFrameBytes;
}

bool RenderAudio::writeCommittedCache(juce::OutputStream& stream) const
{
    const auto bytes = committedCacheSize();
    if (bytes == 0)
        return false;
    const auto overlap = cycleStart();
    if (!stream.writeInt64(nominalFrames) || !stream.writeInt64(overlap)
        || !stream.writeDouble(sourceDuration) || !stream.writeInt64(playhead.load(std::memory_order_relaxed)))
        return false;
    for (const auto& peak : peaks)
        if (!stream.writeFloat(peak.load(std::memory_order_relaxed)))
            return false;

    // macOS hosts are little-endian IEEE-754, as is the session format.
    static_assert(JUCE_LITTLE_ENDIAN && sizeof(float) == 4 && std::numeric_limits<float>::is_iec559);
    return stream.write(samples + overlap * channelCount, static_cast<size_t>(bytes - cacheHeaderBytes));
}

juce::Result RenderAudio::readCommittedCache(juce::InputStream& stream, int64_t bytes)
{
    const auto invalid = juce::Result::fail("Invalid committed loop data");
    const auto remaining = stream.getTotalLength() - stream.getPosition();
    if (bytes < cacheHeaderBytes + stereoFrameBytes || bytes > remaining)
        return invalid;
    const auto nominal = stream.readInt64();
    const auto overlap = stream.readInt64();
    const auto originalSeconds = stream.readDouble();
    const auto savedFrame = stream.readInt64();
    if (nominal <= 0 || overlap < 0 || overlap > nominal / 2
        || !std::isfinite(originalSeconds) || originalSeconds <= 0.0
        || (bytes - cacheHeaderBytes) % stereoFrameBytes != 0
        || (bytes - cacheHeaderBytes) / stereoFrameBytes != nominal - overlap)
        return invalid;
    for (auto& peak : peaks)
    {
        const auto value = stream.readFloat();
        if (!std::isfinite(value) || value < 0.0f)
            return invalid;
        peak.store(value, std::memory_order_relaxed);
    }
    nominalFrames = nominal;
    sourceDuration = originalSeconds;
    auto allocated = allocateCache();
    if (allocated.failed())
        return allocated;

    constexpr int chunkBytes = 1024 * 1024;
    auto* cursor = samples + overlap * channelCount;
    for (auto left = bytes - cacheHeaderBytes; left > 0;)
    {
        const auto chunk = static_cast<int>(std::min<int64_t>(chunkBytes, left));
        if (stream.read(cursor, chunk) != chunk)
            return invalid;
        const auto count = chunk / static_cast<int>(sizeof(float));
        if (std::any_of(cursor, cursor + count, [](float sample) { return !std::isfinite(sample); }))
            return invalid;
        cursor += count;
        left -= chunk;
    }

    overlapFrames.store(overlap, std::memory_order_release);
    available.store(nominal, std::memory_order_release);
    playhead.store(juce::jlimit<int64_t>(overlap, nominal - 1, savedFrame), std::memory_order_relaxed);
    prefetch();
    return juce::Result::ok();
}

juce::Result exportCycle(const RenderAudio& audio, const juce::File& output)
{
    const auto count = audio.cycleFrames();
    if (count <= 0 || audio.available.load(std::memory_order_acquire) != audio.nominalFrames)
        return juce::Result::fail("The loop render is incomplete");

    auto stream = output.createOutputStream();
    if (stream == nullptr || stream->failedToOpen())
        return juce::Result::fail("Could not open the loop WAV");
    if (!stream->setPosition(0) || stream->truncate().failed())
        return juce::Result::fail("Could not prepare the loop WAV");
    juce::WavAudioFormat format;
    std::unique_ptr<juce::AudioFormatWriter> writer(
        format.createWriterFor(stream.get(), audio.rate, channelCount, 32, {}, 0));
    if (writer == nullptr)
        return juce::Result::fail("Could not create the 32-bit float loop WAV");
    stream.release();

    juce::AudioBuffer<float> block(channelCount, blockSize);
    const auto* samples = audio.samples + channelCount * audio.cycleStart();
    for (int64_t offset = 0; offset < count; offset += blockSize)
    {
        const auto frames = static_cast<int>(std::min<int64_t>(blockSize, count - offset));
        for (int channel = 0; channel < channelCount; ++channel)
            for (int i = 0; i < frames; ++i)
                block.setSample(channel, i, samples[(offset + i) * channelCount + channel]);

        if (!writer->writeFromAudioSampleBuffer(block, 0, frames))
            return juce::Result::fail("Could not write the complete loop WAV");
    }
    writer.reset();

    std::unique_ptr<juce::AudioFormatReader> check(format.createReaderFor(output.createInputStream().release(), true));
    if (check == nullptr || check->lengthInSamples != count || check->numChannels != channelCount
        || check->sampleRate != audio.rate || !check->usesFloatingPointData)
        return juce::Result::fail("The written loop WAV failed validation");
    return juce::Result::ok();
}
}
