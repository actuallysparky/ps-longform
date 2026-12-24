// SPDX-License-Identifier: GPL-3.0-or-later
#include "LooperEngine.h"
#include "InputPreference.h"
#include "PerformanceShortcuts.h"
#include "RememberedSettings.h"
#include <pthread/qos.h>

#include <mach/mach.h>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <stdexcept>
#include <thread>

namespace loops
{
struct EngineTestAccess
{
    static void startSimulatedDevice(LooperEngine& engine, double deadline, std::function<juce::String()> open)
    {
        engine.startDeviceAsyncImpl({}, false, {}, deadline, std::move(open));
    }

    static void stopDevice(LooperEngine& engine) { engine.audioDeviceStopped(); }

    static int captureJobs(const LooperEngine& engine) { return engine.captureJobsForTest(); }

    static juce::File retainedSource(const LooperEngine& engine, int index)
    {
        return engine.retainedSourceForTest(index);
    }

    static void saveWithBudget(LooperEngine& engine, juce::MemoryBlock& state, juce::int64 bytes)
    {
        engine.getHostedStateWithBudget(state, false, bytes);
    }

    static void restoreWithUnavailableStorage(LooperEngine& engine, const juce::MemoryBlock& state,
                                              const juce::File& nonDirectory)
    {
        engine.restoreHostedState(state.getData(), static_cast<int>(state.getSize()), false, nonDirectory);
    }
};

namespace
{
using namespace juce;
constexpr double rate = 48000.0;

void insist(bool condition, const String& description)
{
    if (!condition)
        throw std::runtime_error(description.toStdString());
}

void insist(const Result& result)
{
    insist(result.wasOk(), result.getErrorMessage());
}

class Fixtures
{
public:
    Fixtures()
    {
        insist(root.createDirectory());
        formats.registerBasicFormats();
    }

    ~Fixtures() { root.deleteRecursively(); }

    File path(const String& name) const { return root.getChildFile(name + ".wav"); }

    File signal(const String& name, int frames, int channels, double sampleRate = rate)
    {
        auto target = path(name);
        WavAudioFormat wav;
        auto stream = target.createOutputStream();
        insist(stream != nullptr, "Create fixture output stream");
        auto writer = std::unique_ptr<AudioFormatWriter>(
            wav.createWriterFor(stream.get(), sampleRate, static_cast<unsigned int>(channels), 32, {}, 0));
        insist(writer != nullptr, "Create fixture writer");
        stream.release();
        AudioBuffer<float> buffer(channels, frames);
        for (int sample = 0; sample < frames; ++sample)
            for (int channel = 0; channel < channels; ++channel)
                buffer.setSample(channel, sample, fixtureValue(channel, sample, sampleRate));
        insist(writer->writeFromAudioSampleBuffer(buffer, 0, frames), "Write fixture samples");
        return target;
    }

    std::unique_ptr<AudioFormatReader> reader(const File& file)
    {
        auto reader = std::unique_ptr<AudioFormatReader>(formats.createReaderFor(file));
        insist(reader != nullptr, "Read " + file.getFileName());
        return reader;
    }

    static float fixtureValue(int channel, int absoluteFrame, double sampleRate = rate)
    {
        const auto seconds = absoluteFrame / sampleRate;
        const auto fundamental = channel == 0 ? 223.5 : 317.0;
        const auto carrier = std::sin(MathConstants<double>::twoPi * fundamental * seconds);
        const auto modulation = 0.5 + 0.35 * std::sin(MathConstants<double>::twoPi * 1.1 * seconds);
        return static_cast<float>(0.2 * carrier * modulation);
    }

private:
    File root = File(SystemStats::getEnvironmentVariable("TMPDIR", "/tmp"))
                    .getNonexistentChildFile("PS Longform self-test", "");
    AudioFormatManager formats;
};

void checkCacheIdentity(RenderAudio& renderAudio, AudioFormatReader& wav, bool everyFrame)
{
    const auto length = renderAudio.cycleFrames();
    insist(wav.numChannels == 2 && wav.sampleRate == rate && wav.usesFloatingPointData
               && wav.lengthInSamples == length, "Loop WAV frame count and format match cache");
    constexpr int blockSize = 4096;
    AudioBuffer<float> decoded(2, blockSize);
    int64 compared = 0;
    float peak = 0;
    const auto stride = everyFrame ? blockSize : (length / 13 / blockSize + 1) * blockSize;
    const auto start = renderAudio.cycleStart();
    for (int64 offset = 0; offset < length; offset += stride)
    {
        const auto count = static_cast<int>(std::min<int64>(blockSize, length - offset));
        auto cursor = start + offset;
        renderAudio.playhead.store(cursor);
        renderAudio.prefetch();
        insist(wav.read(decoded.getArrayOfWritePointers(), 2, offset, count), "Decode loop block");
        for (int frame = 0; frame < count; ++frame)
        {
            float left = 0, right = 0;
            insist(renderAudio.sample(cursor + frame, left, right), "Playback cache supplies each requested frame");
            insist(left == decoded.getSample(0, frame) && right == decoded.getSample(1, frame),
                   "Decoded loop matches pre-gain cache sample for sample");
            insist(std::isfinite(left) && std::isfinite(right), "Rendered samples must be finite");
            peak = std::max({peak, std::abs(left), std::abs(right)});
        }
        compared += count;
    }
    insist(compared > 0 && peak > 0.00001f, "Loop cache contains non-silent stretched audio");
}

void renderPitchAndFilters(Fixtures& fixture)
{
    AudioBuffer<float> source(1, 48000);
    for (int i = 0; i < source.getNumSamples(); ++i)
        source.setSample(0, i, float(0.15 * (std::sin(MathConstants<double>::twoPi * 375 * i / rate)
                                              + std::sin(MathConstants<double>::twoPi * 1500 * i / rate))));
    RenderSettings settings;
    settings.fft = 0.42;
    settings.autoSeam = false;
    settings.manualSeamSeconds = 0;
    const auto spectrum = [&](const RenderSettings& controls, const String& name)
    {
        RenderAudio cycle(rate);
        insist(render(controls, {}, cycle, false, {}, [] { return false; }, &source, rate));
        insist(cycle.cycleFrames() == 96000, "Pitch and filtering preserve the loop period");
        auto path = fixture.path(name);
        insist(exportCycle(cycle, path));
        constexpr int order = 13;
        constexpr int length = 1 << order;
        AudioBuffer<float> block(2, length);
        insist(fixture.reader(path)->read(block.getArrayOfWritePointers(), 2, 48000, length), "Read processed WAV for spectrum check");
        std::vector<float> bins(2 * length);
        for (int i = 0; i < length; ++i)
            bins[static_cast<size_t>(i)] = block.getSample(0, i)
                * float(0.5 - 0.5 * std::cos(MathConstants<double>::twoPi * i / (length - 1)));
        dsp::FFT(order).performFrequencyOnlyForwardTransform(bins.data());
        const auto band = [&](double hz)
        {
            const auto center = static_cast<int>(std::lround(hz * length / rate));
            double power = 0;
            for (int bin = center - 4; bin <= center + 4; ++bin)
            {
                const auto magnitude = bins[static_cast<size_t>(bin)];
                power += magnitude * magnitude;
            }
            return power;
        };
        return std::array<double, 4>{band(375), band(750), band(1500), band(3000)};
    };

    const auto flat = spectrum(settings, "flat filter controls");
    insist(flat[0] > flat[1] * 20 && flat[2] > flat[3] * 20, "Neutral controls retain both input tones");
    settings.pitchCents = 1200;
    const auto up = spectrum(settings, "octave shift");
    insist(up[1] > up[0] * 20 && up[3] > up[2] * 20, "Pitch shift moves both tones up one octave");
    settings.pitchCents = 0;
    settings.filterLowHz = 800;
    const auto lowCut = spectrum(settings, "low cut");
    insist(lowCut[2] > lowCut[0] * 20, "Filter low attenuates the lower tone");
    settings.filterLowHz = RenderSettings::minimumFilterHz;
    settings.filterHighHz = 800;
    const auto highCut = spectrum(settings, "high cut");
    insist(highCut[0] > highCut[2] * 20, "Filter high attenuates the upper tone");
    std::puts("PASS Pitch shift and filter cutoffs affect exported audio and preserve duration");
}

void rendererCases(Fixtures& fixture)
{
    const auto source = fixture.signal("stereo 5 seconds", 240000, 2);
    const auto target = fixture.path("stereo 54-second cycle");
    auto settings = RenderSettings{};
    settings.stretch = 12.0;
    settings.autoSeam = false;
    settings.manualSeamSeconds = 6.0;
    RenderAudio audio(rate);
    const auto began = Time::getMillisecondCounterHiRes();
    auto playable = 0;
    double firstPlayable = 0;
    insist(render(settings, source, audio, true, [&]
    {
        ++playable;
        firstPlayable = Time::getMillisecondCounterHiRes() - began;
    }, [] { return false; }));
    std::printf("Renderer only, 5 s × 12, FFT %d. Playable %.1f ms. Complete %.1f ms.\n",
                effectiveFft(settings.fft), firstPlayable, Time::getMillisecondCounterHiRes() - began);
    insist(playable == 1 && audio.nominalFrames == 2880000 && audio.cycleStart() == 288000
               && audio.cycleFrames() == 2592000, "5 s × 12 − 6 s exact frame contract");
    insist(exportCycle(audio, target));
    auto wav = fixture.reader(target);
    checkCacheIdentity(audio, *wav, true);

    auto mono = fixture.signal("mono 44.1 kHz", 4410, 1, 44100);
    RenderSettings zero;
    zero.autoSeam = false;
    zero.manualSeamSeconds = 0;
    RenderAudio shortAudio(rate);
    insist(render(zero, mono, shortAudio, false, {}, [] { return false; }));
    insist(shortAudio.nominalFrames == 9600 && shortAudio.cycleFrames() == 9600,
           "Short mono source, longer FFT, zero seam and rate conversion");
    auto zeroFile = fixture.path("zero seam");
    insist(exportCycle(shortAudio, zeroFile));
    std::array<float, 2> first{}, last{};
    shortAudio.playhead.store(shortAudio.cycleFrames() - 1);
    shortAudio.prefetch();
    insist(shortAudio.sample(0, first[0], first[1])
               && shortAudio.sample(shortAudio.cycleFrames() - 1, last[0], last[1]),
           "Read both sides of zero seam");
    for (int channel = 0; channel < 2; ++channel)
        insist(std::abs(first[channel] - last[channel]) <= 0.001f, "Zero seam has no sample jump at wrap");

    auto tiny = fixture.signal("tiny one-frame mono", 1, 1);
    RenderAudio tinyAudio(rate);
    insist(render(zero, tiny, tinyAudio, false, {}, [] { return false; }));
    insist(tinyAudio.cycleFrames() == 2, "One-frame input survives an FFT window longer than the source");

    RenderSettings automatic;
    automatic.fft = 0.2;
    automatic.stretch = 2;
    RenderAudio autoAudio(rate);
    insist(render(automatic, source, autoAudio, false, {}, [] { return false; }));
    insist(autoAudio.cycleStart() >= 38400 && autoAudio.cycleStart() <= 57600,
           "Auto scores nearby candidates around its 10 percent estimate");

    RenderSettings longOverlap;
    longOverlap.stretch = 32;
    longOverlap.fft = 0.45;
    longOverlap.autoSeam = false;
    longOverlap.manualSeamSeconds = 61;
    RenderAudio longAudio(rate);
    insist(render(longOverlap, source, longAudio, false, {}, [] { return false; }));
    insist(longAudio.cycleFrames() == 99 * 48000 && longAudio.cycleStart() == 61 * 48000,
           "Manual seam supports overlap above a minute");
    std::puts("PASS renderer frame counts, dry/tiled seam endpoints, and float WAV identity");
}

void dispatchMessages(int millis)
{
#if JUCE_MODAL_LOOPS_PERMITTED
    MessageManager::getInstance()->runDispatchLoopUntil(millis);
#else
    Thread::sleep(millis);
#endif
}

void waitFor(const std::function<bool()>& condition, const std::function<void()>& pump,
             const String& label, int timeout = 15000)
{
    const auto deadline = Time::getMillisecondCounterHiRes() + timeout;
    while (!condition() && Time::getMillisecondCounterHiRes() < deadline)
    {
        pump();
        dispatchMessages(8);
    }
    insist(condition(), label);
}

void deviceStartupTimeout()
{
    struct Latch
    {
        std::atomic<bool> entered{}, released{}, finished{};
    };
    auto firstOpen = std::make_shared<Latch>();
    LooperEngine engine(false);
    struct ReleaseLatch
    {
        Latch& latch;
        ~ReleaseLatch() { latch.released.store(true); }
    } release{*firstOpen};
    EngineTestAccess::startSimulatedDevice(engine, 0.12, [firstOpen]
    {
        firstOpen->entered.store(true);
        const auto safetyTimeout = Time::getMillisecondCounterHiRes() + 2500;
        while (!firstOpen->released.load() && Time::getMillisecondCounterHiRes() < safetyTimeout)
            Thread::sleep(1);
        firstOpen->finished.store(true);
        return String{};
    });
    insist(engine.deviceStarting(), "Starting audio returns while the simulated HAL open is unresolved");
    int messageThreadTicks = 0;
    waitFor([&] { return firstOpen->entered.load() && !engine.deviceStarting(); }, [&] { ++messageThreadTicks; },
            "A stalled HAL open reaches its timeout while the message thread continues", 1500);
    insist(!engine.deviceReady() && !firstOpen->finished.load() && messageThreadTicks > 0,
           "A timed-out open cannot block the UI or publish a device");

    EngineTestAccess::startSimulatedDevice(engine, 1.5, [] { return String{}; });
    waitFor([&] { return engine.deviceReady(); }, [] {}, "Retry can publish a different device manager");
    auto* accepted = &engine.getDeviceManager();
    firstOpen->released.store(true);
    waitFor([&] { return firstOpen->finished.load(); }, [] {}, "Late first HAL open returns");
    dispatchMessages(100);
    insist(engine.deviceReady() && !engine.deviceStarting() && &engine.getDeviceManager() == accepted,
           "A late successful return cannot replace the manager from the accepted retry");
    std::puts("PASS stalled audio startup times out, supports retry, and ignores a late return");
}

bool sameAudio(AudioFormatReader& first, AudioFormatReader& second)
{
    if (first.numChannels != second.numChannels || first.sampleRate != second.sampleRate
        || first.lengthInSamples != second.lengthInSamples)
        return false;
    constexpr auto chunk = 4096;
    auto channels = static_cast<int>(first.numChannels);
    AudioBuffer<float> a(channels, chunk), b(channels, chunk);
    for (int64 offset = 0; offset < first.lengthInSamples; offset += chunk)
    {
        const auto count = static_cast<int>(std::min<int64>(chunk, first.lengthInSamples - offset));
        if (!first.read(a.getArrayOfWritePointers(), channels, offset, count)
            || !second.read(b.getArrayOfWritePointers(), channels, offset, count))
            return false;
        for (int channel = 0; channel < channels; ++channel)
            if (std::memcmp(a.getReadPointer(channel), b.getReadPointer(channel),
                            static_cast<size_t>(count) * sizeof(float)) != 0)
                return false;
    }
    return true;
}

void inputMonitoring()
{
    LooperEngine engine(false);
    engine.startSyntheticDevice(rate, 2);
    constexpr int block = 256;
    AudioBuffer<float> stereo(2, block), mono(1, block), noInput(0, block);
    AudioBuffer<float> stereoOut(2, block), monoOut(1, block);
    for (int i = 0; i < block; ++i)
    {
        stereo.setSample(0, i, 0.4f);
        stereo.setSample(1, i, -0.2f);
        mono.setSample(0, i, 0.4f);
    }
    auto time = Time::getMillisecondCounterHiRes() * 0.001;
    auto pump = [&](const AudioBuffer<float>& input, AudioBuffer<float>& output, int count)
    {
        for (int i = 0; i < count; ++i)
        {
            time += block / rate;
            engine.pumpSyntheticInput(input, output, time);
        }
    };
    const auto gain = Decibels::decibelsToGain(-6.0f);
    const auto monitorMaster = gain * gain;
    auto close = [](float actual, float expected) { return std::abs(actual - expected) < 0.00005f; };

    pump(stereo, stereoOut, 1);
    insist(!engine.inputMonitoring() && stereoOut.getMagnitude(0, block) == 0
        && engine.inputMeter()[0] == 0.4f, "Monitoring defaults off while raw input metering continues");
    engine.setInputMonitoring(true);
    pump(stereo, stereoOut, 1);
    insist(stereoOut.getSample(0, 0) > 0 && stereoOut.getSample(0, 0) < 0.01f,
           "Enabling monitoring ramps in the dry signal");
    pump(stereo, stereoOut, 24);
    insist(close(stereoOut.getSample(0, block - 1), 0.4f * monitorMaster)
        && close(stereoOut.getSample(1, block - 1), -0.2f * monitorMaster),
        "Stereo dry monitoring preserves channels and follows Master");
    pump(stereo, monoOut, 1);
    insist(close(monoOut.getSample(0, block - 1), 0.1f * monitorMaster),
           "Stereo monitoring downmixes to a mono output");
    pump(mono, stereoOut, 1);
    insist(close(stereoOut.getSample(0, block - 1), stereoOut.getSample(1, block - 1)),
           "Mono dry monitoring plays on both outputs");

    engine.setMaster(-72.0f);
    pump(stereo, stereoOut, 24);
    insist(stereoOut.getMagnitude(0, block) < 0.00005f, "Master can silence monitored input");
    engine.setMaster(-6.0f);
    pump(stereo, stereoOut, 24);
    engine.setInputMonitoring(false);
    pump(stereo, stereoOut, 1);
    insist(stereoOut.getSample(0, 0) > stereoOut.getSample(0, block - 1), "Disabling monitoring ramps down");
    pump(stereo, stereoOut, 24);
    insist(stereoOut.getMagnitude(0, block) == 0, "Monitoring fades to silence");
    engine.setInputMonitoring(true);
    pump(noInput, stereoOut, 1);
    insist(stereoOut.getMagnitude(0, block) == 0, "Monitoring emits nothing when input is unavailable");
    EngineTestAccess::stopDevice(engine);
    insist(!engine.inputMonitoring(), "Stopping the audio device disarms monitoring");

    std::puts("PASS opt-in dry input monitoring, stereo and mono routing, fades, Master and device reset");
}

void clearShortcuts()
{
    using Modifier = PerformanceShortcuts::Modifier;
    using Action = PerformanceShortcuts::Action;
    PerformanceShortcuts keys;
    insist(keys.keyDown(51, Modifier::none, false).action == Action::consumed,
           "Delete alone only arms the clear chord");
    auto clear = keys.keyDown(20, Modifier::none, false);
    insist(clear.action == Action::clearSlot && clear.slot == 2, "Delete plus 3 clears slot 3");
    clear = keys.keyDown(29, Modifier::none, false);
    insist(clear.action == Action::clearSlot && clear.slot == 9, "Delete plus 0 clears slot 0");
    insist(keys.keyDown(20, Modifier::none, true).action == Action::consumed, "A held digit does not repeat Clear");
    insist(keys.keyDown(20, Modifier::command, false).action == Action::save
        && keys.keyDown(20, Modifier::option, false).action == Action::load,
        "Modified digits remain Save and Load while Delete is held");
    keys.keyUp(51);
    insist(keys.keyDown(20, Modifier::none, false).action == Action::capture, "Releasing Delete restores Capture");
    keys.keyDown(117, Modifier::none, false);
    insist(keys.keyDown(20, Modifier::none, false).action == Action::clearSlot, "Forward Delete also arms Clear");
    keys.reset();
    insist(keys.keyDown(20, Modifier::none, false).action == Action::capture, "Focus reset disarms Clear");
    insist(keys.keyDown(51, Modifier::command, false).action == Action::clearAll
        && keys.keyDown(117, Modifier::command, false).action == Action::clearAll,
        "Command plus either Delete clears the bank");
    insist(keys.keyDown(51, Modifier::command, true).action == Action::consumed,
        "Command Delete auto-repeat is consumed");
    insist(keys.keyDown(51, Modifier::other, false).action == Action::ignored,
        "Other Delete combinations are not destructive");
    const auto load = keys.keyDown(29, Modifier::option, false);
    const auto save = keys.keyDown(29, Modifier::command, false);
    insist(load.action == Action::load && load.slot == 9 && save.action == Action::save && save.slot == 9,
           "Option and Command digits route Load and Save to slot zero");
    std::puts("PASS Delete slot and Command Delete shortcuts, release and repeat handling");
}

void bankCases(Fixtures& fixture)
{
    LooperEngine engine(false);
    engine.startSyntheticDevice(rate, 0);
    AudioBuffer<float> noInput(0, 256), output(2, 256);
    auto pump = [&] { engine.pumpSyntheticInput(noInput, output, Time::getMillisecondCounterHiRes() * 0.001); };

    for (int slot = 0; slot < 10; ++slot)
        insist(!engine.view(slot).playing && !engine.view(slot).live && engine.view(slot).levelDb == 0.0f,
               "Each slot starts empty, at unity, in Hold");

    auto defaults = engine.newSettings();
    defaults.fft = 0.4;
    defaults.stretch = 3.0;
    defaults.autoSeam = false;
    defaults.manualSeamSeconds = 0.0;
    engine.edit(-1, defaults);
    engine.select(0);
    engine.select(1);
    insist(engine.view(0).settings == defaults && engine.view(1).settings == defaults, "Copy template per slot");
    auto prepared = defaults;
    prepared.stretch = 4.0;
    engine.edit(1, prepared);
    engine.select(1);
    engine.select(2);
    insist(engine.view(2).settings == prepared && engine.view(0).settings == defaults,
           "Fresh slot inherits prepared values without altering other slots");

    const auto source = fixture.signal("bank source", 4800, 2);
    for (int slot = 0; slot < 10; ++slot)
    {
        engine.setFades(slot, 0.0, 0.02);
        engine.load(slot, source);
    }
    const auto allReady = [&] {
        for (int slot = 0; slot < 10; ++slot)
        {
            auto view = engine.view(slot);
            if (!view.playing || view.busy || view.loopSeconds <= 0)
                return false;
        }
        return true;
    };
    waitFor(allReady, pump, "Ten offline file layers committed and playing. " + engine.status());
    pump();
    insist(output.getMagnitude(0, output.getNumSamples()) > 0.00001f, "Ten-layer mix contains audio");
    for (int slot = 0; slot < 10; ++slot)
    {
        const auto meters = engine.view(slot).meter;
        insist(meters[0] > 0 && meters[1] > 0, "A sounding strip reports both meter channels independently");
    }
    std::array<double, 120> callbackTimes{};
    for (auto& elapsed : callbackTimes)
    {
        const auto start = Time::getMillisecondCounterHiRes();
        pump();
        elapsed = Time::getMillisecondCounterHiRes() - start;
    }
    std::sort(callbackTimes.begin(), callbackTimes.end());
    const auto deadline = 1000.0 * output.getNumSamples() / rate;
    auto overruns = std::count_if(callbackTimes.begin(), callbackTimes.end(), [deadline](double duration)
    {
        return duration > deadline;
    });
    std::printf("Ten-layer synthetic mix. Callback p95 %.3f ms. %td/%zu above %.3f ms block deadline.\n",
                callbackTimes[113], overruns, callbackTimes.size(), deadline);
    insist(callbackTimes[113] < deadline, "Sustained ten-layer mixer meets the synthetic block budget");
    mach_task_basic_info memory{};
    mach_msg_type_number_t infoCount = MACH_TASK_BASIC_INFO_COUNT;
    if (task_info(mach_task_self(), MACH_TASK_BASIC_INFO, reinterpret_cast<task_info_t>(&memory), &infoCount)
        == KERN_SUCCESS)
    {
        constexpr auto mib = 1024.0 * 1024.0;
        std::printf("Ten layers resident %.1f MiB. Process high-water mark %.1f MiB.\n",
                    memory.resident_size / mib, memory.resident_size_max / mib);
    }
    insist(source.deleteFile(), "Simulate moving the originally imported source");

    auto holdSettings = defaults;
    holdSettings.stretch = 5.0;
    holdSettings.fft = 0.72;
    engine.edit(0, holdSettings);
    insist(engine.view(0).pending && !engine.view(0).busy, "Hold stages settings without rendering");
    engine.select(0);
    insist(engine.newSettings() == defaults, "Inheritance takes committed settings rather than pending Hold");
    auto committed = engine.pin(0);
    insist(static_cast<bool>(committed), "Pin committed loop during Hold");
    const auto before = fixture.path("held original before gain changes");
    const auto after = fixture.path("held original muted after gain changes");
    engine.save(committed, before, {});
    waitFor([&] { return before.existsAsFile(); }, pump, "Export committed file during Hold");
    const auto position = engine.view(0).playhead;
    engine.setLevel(0, -72.f);
    engine.setMaster(-72.f);
    engine.setFades(0, 0.08, 0.04);
    pump();
    insist(engine.view(0).playhead != position, "Muted slot continues advancing");
    engine.save(engine.pin(0), after, {});
    waitFor([&] { return after.existsAsFile(); }, pump, "Export same committed file at zero level");
    auto firstReader = fixture.reader(before);
    auto secondReader = fixture.reader(after);
    insist(sameAudio(*firstReader, *secondReader), "Faders, fades, and pending edits never alter exported audio");

    engine.setLive(0, true);
    bool verifiedPhase = false;
    auto observeTransition = [&]
    {
        const auto before = engine.view(0);
        pump();
        const auto after = engine.view(0);
        if (before.nominalSeconds < 0.49 && after.nominalSeconds > 0.49)
        {
            const auto expected = std::fmod(before.playhead + output.getNumSamples() / (0.5 * rate), 1.0);
            auto distance = std::abs(expected - after.playhead);
            distance = std::min(distance, 1.0 - distance);
            insist(distance <= 0.015, "Live blend preserves normalized render position after an FFT change");
            verifiedPhase = true;
        }
    };
    waitFor([&] {
        auto state = engine.view(0);
        return state.playing && !state.pending && !state.busy && std::abs(state.nominalSeconds - 0.5) < 1e-9;
    }, observeTransition, "Switch Live reprocesses staged settings from retained source after original moved");
    insist(verifiedPhase, "Observe the replacement block and its relative phase");

    auto liveEdits = holdSettings;
    liveEdits.fft = 0.9;
    engine.edit(0, liveEdits);
    engine.reprocess(0);
    engine.clear(0);
    for (int i = 0; i < 15; ++i)
    {
        pump();
        dispatchMessages(15);
    }
    insist(!engine.view(0).playing && !engine.view(0).busy && !engine.pin(0),
           "Clear invalidates an in-flight reprocess");
    for (int slot = 1; slot < 10; ++slot)
        insist(engine.view(slot).playing, "Independent layers continue after clearing a slot");

    auto prior = engine.pin(3);
    insist(static_cast<bool>(prior), "Pin a slot before Clear all");
    engine.reprocess(4);
    engine.setMaster(-6.0f);
    engine.clearAll();
    pump();
    for (int slot = 0; slot < 10; ++slot)
        insist(!engine.view(slot).playing && !engine.view(slot).busy && !engine.pin(slot),
               "Clear all clears every slot and cancels pending replacements");
    insist(output.getMagnitude(0, output.getNumSamples()) > 0.0f, "Clear all preserves the existing slot exit fades");
    for (int block = 0; block < 8; ++block)
        pump();
    insist(output.getMagnitude(0, output.getNumSamples()) == 0.0f, "Cleared slots are silent after their exit fades");

    const auto queued = fixture.path("save pinned before clear all");
    engine.save(prior, queued, {});
    waitFor([&] { return queued.existsAsFile(); }, pump, "Previously pinned save survives Clear all");
    std::puts("PASS ten-layer offline bank, ownership, retained-source reprocessing, export and Clear");
}

void hostedFileRoundTrip(Fixtures& fixture)
{
    constexpr int slot = 9;
    const auto source = fixture.signal("hosted import to remove", 7200, 1, 44100.0);
    const auto before = fixture.path("hosted committed cycle before reopen");
    const auto after = fixture.path("hosted committed cycle after reopen");
    AudioBuffer<float> audio(2, 256);
    MemoryBlock saved;
    RenderSettings held;
    const auto controlsFile = fixture.path("remembered controls").withFileExtension(".settings");
    {
        LooperEngine engine(false);
        engine.prepareHosted(rate, audio.getNumSamples(), 2, 2);
        auto pump = [&]
        {
            audio.clear();
            engine.processHosted(audio.getArrayOfReadPointers(), audio.getArrayOfWritePointers(), audio.getNumSamples());
        };
        engine.select(slot);
        auto settings = engine.view(slot).settings;
        settings.fft = 0.3;
        settings.stretch = 3;
        engine.edit(slot, settings);
        engine.setFades(slot, 0.04, 0.07);
        engine.setWindow(slot, 11.5);
        engine.setLevel(slot, -10);
        engine.setMaster(-18);
        engine.setInputMonitoring(false);
        insist(engine.hostedShortcutsEnabled(), "New VST3 editors enable keyboard shortcuts");
        engine.setHostedShortcutsEnabled(false);
        engine.load(slot, source);
        waitFor([&] { auto view = engine.view(slot); return view.playing && !view.busy; }, pump, "Hosted file audition");
        held = settings;
        held.stretch = 4;
        held.pitchCents = -700;
        held.filterLowHz = 120;
        held.filterHighHz = 4200;
        engine.edit(slot, held);
        engine.save(engine.pin(slot), before, {});
        waitFor([&] { return before.existsAsFile(); }, pump, "Export the pre-save cycle");
        insist(source.deleteFile(), "Remove the original file before saving the host state");
        engine.getHostedState(saved);
        insist(saved.getSize() > 4096, "Live Set must retain a portable source and cycle");
        RememberedSettings controls(controlsFile);
        insist(!controls.enabled(), "Remember settings starts off");
        insist(controls.setEnabled(true, engine), "Opting in saves configured controls");
        engine.setLevel(slot, -15);
        controls.settingsChanged(engine);
        insist(controls.flush() && controlsFile.getSize() < 4096,
               "Remember settings saves subsequent edits without retaining audio");
    }

    {
        RememberedSettings controls(controlsFile);
        LooperEngine freshPlugin(false);
        freshPlugin.setHostedMode();
        controls.restore(freshPlugin);
        const auto view = freshPlugin.view(slot);
        insist(controls.enabled() && !view.playing && !view.busy && view.settings == held
                   && view.levelDb == -15 && view.window == 11.5 && view.fadeIn == 0.04 && view.fadeOut == 0.07
                   && freshPlugin.masterDecibels() == -18 && !freshPlugin.hostedShortcutsEnabled()
                   && !freshPlugin.inputMonitoring(),
               "A fresh VST3 instance starts with remembered controls and empty audio");
        freshPlugin.setHostedState(saved.getData(), static_cast<int>(saved.getSize()));
        insist(freshPlugin.view(slot).levelDb == -10, "Live Set state wins over remembered defaults");

        LooperEngine freshApp(false);
        controls.restore(freshApp);
        insist(freshApp.view(slot).levelDb == -15 && freshApp.masterDecibels() == -18,
               "The standalone restores the same control format");
        insist(controls.setEnabled(false, freshApp), "Opting out discards remembered settings");
        controls.settingsChanged(freshApp);
        insist(controls.flush(), "Save the opt-out");
    }
    {
        LooperEngine fresh(false);
        RememberedSettings controls(controlsFile);
        controls.restore(fresh);
        insist(!controls.enabled() && fresh.masterDecibels() == -6 && fresh.view(slot).levelDb == 0,
               "A fresh launch gets factory controls after opting out");
    }

    LooperEngine reopened(false);
    reopened.setHostedState(saved.getData(), static_cast<int>(saved.getSize()));
    reopened.prepareHosted(rate, audio.getNumSamples(), 2, 2);
    auto pump = [&]
    {
        audio.clear();
        reopened.processHosted(audio.getArrayOfReadPointers(), audio.getArrayOfWritePointers(), audio.getNumSamples());
    };
    waitFor([&] { auto view = reopened.view(slot); return view.playing && !view.busy; }, pump, "Audition the restored file");
    const auto view = reopened.view(slot);
    insist(view.pending && !view.live && view.settings == held && view.window == 11.5
               && view.fadeIn == 0.04 && view.fadeOut == 0.07 && view.levelDb == -10
               && reopened.selectedSlot() == slot && reopened.masterDecibels() == -18 && !reopened.inputMonitoring()
               && !reopened.hostedShortcutsEnabled(),
           "Set restore preserves selection, Hold edits, fades, capture window, slot and master gain, and dry monitoring");
    reopened.save(reopened.pin(slot), after, {});
    waitFor([&] { return after.existsAsFile(); }, pump, "Export the restored cycle");
    insist(sameAudio(*fixture.reader(before), *fixture.reader(after)), "Reopening the Set must preserve the imported cycle exactly");

    // V4 appends the archive prefix, armed flag and two archive paths per slot.
    // This fixture has never enabled Autosave, so every extension string is empty.
    constexpr size_t emptyArchiveBytes = sizeof(int32) + 1 + 10 * 2 * sizeof(int32);
    auto version3 = saved;
    const auto archiveOffset = version3.getSize() - sizeof(int32) - emptyArchiveBytes;
    const auto* archiveData = static_cast<const char*>(version3.getData()) + archiveOffset;
    insist(std::all_of(archiveData, archiveData + emptyArchiveBytes, [](char byte) { return byte == 0; }),
           "Fixture's v4 archive extension is empty");
    version3.removeSection(archiveOffset, emptyArchiveBytes);
    static_cast<char*>(version3.getData())[sizeof(int32)] = 3;
    {
        LooperEngine oldSet(false);
        oldSet.setHostedState(version3.getData(), static_cast<int>(version3.getSize()));
        insist(oldSet.selectedSlot() == slot && oldSet.view(slot).settings == held && !oldSet.autosaveEnabled(),
               "Version 3 Sets retain their controls without arming a new archive");
    }
    auto legacy = version3;
    legacy.removeSection(legacy.getSize() - sizeof(int32) - 1, 1);
    static_cast<char*>(legacy.getData())[sizeof(int32)] = 1;
    {
        LooperEngine oldSet(false);
        oldSet.setHostedState(legacy.getData(), static_cast<int>(legacy.getSize()));
        const auto migrated = oldSet.view(slot).settings;
        insist(oldSet.selectedSlot() == slot && oldSet.hostedShortcutsEnabled()
                   && migrated.pitchCents == 0 && migrated.filterLowHz == RenderSettings::minimumFilterHz
                   && migrated.filterHighHz == RenderSettings::maximumFilterHz,
               "Version 1 Sets still restore the bank and use the default keyboard setting");
    }

    auto corrupt = saved;
    static_cast<char*>(corrupt.getData())[0] ^= 1;
    reopened.setHostedState(corrupt.getData(), static_cast<int>(corrupt.getSize()));
    insist(reopened.view(slot).playing && reopened.status().contains("Invalid"), "Bad state leaves the current bank intact");

    reopened.reprocess(slot);
    waitFor([&] { auto next = reopened.view(slot); return next.playing && !next.pending && !next.busy; },
            pump, "Reprocess the restored original after the initial file has moved");
    insist(reopened.view(slot).nominalSeconds > view.nominalSeconds, "Reprocessing uses the restored hold settings");
    std::puts("PASS hosted file restore, committed WAV identity, settings, corrupt-state rejection, and retained-source reprocessing");
    std::puts("PASS opt-in settings across launches, opt-out, and Live Set precedence");
}

void partialHostSnapshots(Fixtures& fixture)
{
    LooperEngine engine(false);
    AudioBuffer<float> audio(2, 256);
    const auto prepare = [&](LooperEngine& target)
    {
        target.prepareHosted(rate, audio.getNumSamples(), 2, 2);
    };
    const auto pump = [&](LooperEngine& target)
    {
        audio.clear();
        target.processHosted(audio.getArrayOfReadPointers(), audio.getArrayOfWritePointers(), audio.getNumSamples());
    };
    const auto ready = [](LooperEngine& target, int omitted)
    {
        for (int i = 0; i < 10; ++i)
        {
            const auto view = target.view(i);
            if (view.busy || view.playing != (i != omitted))
                return false;
        }
        return true;
    };
    prepare(engine);
    const auto small = fixture.signal("partial bank small", 720, 1);
    const auto large = fixture.signal("partial bank large", 12000, 2);
    RenderSettings settings;
    settings.fft = 0.3;
    engine.edit(-1, settings);
    engine.setMaster(-15);
    engine.setInputMonitoring(false);
    engine.setHostedShortcutsEnabled(false);
    engine.select(1);
    for (int i = 0; i < 10; ++i)
    {
        engine.setLevel(i, -2.0f * i);
        engine.setFades(i, 0, 0);
        engine.load(i, i == 1 ? large : small);
    }
    waitFor([&] { return ready(engine, -1); }, [&] { pump(engine); }, "Prepare all ten slots for state failure tests");
    auto held = settings;
    held.stretch = 5;
    engine.edit(1, held);
    const auto assertControls = [&](LooperEngine& target)
    {
        insist(target.selectedSlot() == 1 && target.masterDecibels() == -15 && !target.inputMonitoring()
                   && !target.hostedShortcutsEnabled() && target.view(1).settings == held,
               "A partial snapshot preserves global and pending Hold settings");
        for (int i = 0; i < 10; ++i)
            insist(target.view(i).levelDb == -2.0f * i, "A partial snapshot preserves every slot level");
    };
    {
        MemoryBlock limited;
        EngineTestAccess::saveWithBudget(engine, limited, small.getSize() * 9);
        LooperEngine restored(false);
        restored.setHostedState(limited.getData(), static_cast<int>(limited.getSize()));
        assertControls(restored);
        prepare(restored);
        waitFor([&] { return ready(restored, 1); }, [&] { pump(restored); },
                "An oversized slot leaves enough room for smaller later sources");
        insist(restored.status().contains("Slot 2") && restored.status().containsIgnoreCase("omitted"),
               "An omitted slot is identified after restoration");
    }
    {
        MemoryBlock controlsOnly;
        EngineTestAccess::saveWithBudget(engine, controlsOnly, 0);
        LooperEngine restored(false);
        restored.setHostedState(controlsOnly.getData(), static_cast<int>(controlsOnly.getSize()));
        assertControls(restored);
        insist(restored.status().containsIgnoreCase("omitted"), "An exhausted budget reports omitted slots");
        for (int i = 0; i < 10; ++i)
            insist(!restored.view(i).playing && !restored.view(i).busy,
                   "With no audio budget, the controls restore without invalid audio records");
    }
    {
        MemoryBlock saved;
        engine.getHostedState(saved);
        LooperEngine restored(false);
        // A regular file cannot contain the temporary files needed for retained originals.
        EngineTestAccess::restoreWithUnavailableStorage(restored, saved, small);
        assertControls(restored);
        prepare(restored);
        waitFor([&] { return ready(restored, -1); }, [&] { pump(restored); },
                "Restore baked cycles with no writable source directory");
        for (int i = 0; i < 10; ++i)
            insist(!restored.view(i).sourceAvailable, "A failed source write leaves the baked loop playable");
        insist(restored.status().containsIgnoreCase("original"), "Unavailable source storage is reported");
    }
    const auto exportBank = [&](LooperEngine& target, const String& label)
    {
        std::array<File, 10> files;
        for (int i = 0; i < 10; ++i)
        {
            files[i] = fixture.path(label + String(i));
            target.save(target.pin(i), files[i], {});
        }
        waitFor([&] { return !target.hasPendingExports(); }, [&] { pump(target); }, "Export all partial-bank cycles");
        return files;
    };
    const auto before = exportBank(engine, "pre-loss cycle ");
    const auto retained = EngineTestAccess::retainedSource(engine, 1);
    insist(retained != large && retained.existsAsFile() && retained.deleteFile(), "Remove only slot 2's test scratch source");
    MemoryBlock degraded;
    engine.getHostedState(degraded);
    insist(engine.status().contains("Slot 2") && engine.status().containsIgnoreCase("original"),
           "The save warning identifies the missing original");
    LooperEngine restored(false);
    restored.setHostedState(degraded.getData(), static_cast<int>(degraded.getSize()));
    assertControls(restored);
    prepare(restored);
    waitFor([&] { return ready(restored, -1); }, [&] { pump(restored); }, "Reopen the bank with a baked-only slot");
    insist(!restored.view(1).sourceAvailable && restored.view(1).pending, "The recovered cycle retains unapplied edits");
    const auto after = exportBank(restored, "post-loss cycle ");
    for (int i = 0; i < 10; ++i)
        insist(sameAudio(*fixture.reader(before[i]), *fixture.reader(after[i])),
               "A missing original preserves the exact baked audio in slot " + String((i + 1) % 10));
    insist(restored.status().contains("Slot 2") && restored.status().containsIgnoreCase("original"),
           "The degraded-state warning survives later successful exports");
    restored.reprocess(1);
    insist(restored.view(1).playing && !restored.view(1).busy, "Reprocessing without an original preserves playback");
    MemoryBlock again;
    restored.getHostedState(again);
    LooperEngine reopened(false);
    reopened.setHostedState(again.getData(), static_cast<int>(again.getSize()));
    assertControls(reopened);
    prepare(reopened);
    waitFor([&] { return ready(reopened, -1); }, [&] { pump(reopened); }, "Save and reopen a baked-only bank again");
    insist(!reopened.view(1).sourceAvailable, "A second save preserves the baked-only state");
    std::puts("PASS partial host state preserves controls, nine healthy originals and every available baked cycle");
}

File archivedWav(const File& prefix, int slot, int index, const String& kind)
{
    return prefix.getSiblingFile(prefix.getFileName() + " - #" + String(slot) + "-"
                                 + String(index) + " - " + kind + ".wav");
}

void autosaveSession(Fixtures& fixture)
{
    const auto prefix = fixture.path("autosave session").withFileExtension("");
    const auto original = fixture.signal("autosave original", 4410, 1, 44100.0);
    const auto source2 = archivedWav(prefix, 2, 1, "source");
    const auto loop2 = archivedWav(prefix, 2, 1, "loop");
    const auto loop2Revision = archivedWav(prefix, 2, 2, "loop");
    const auto loop7Revision = archivedWav(prefix, 7, 2, "loop");
    const auto loop2Final = archivedWav(prefix, 2, 3, "loop");
    const auto manual = fixture.path("autosave comparison");
    LooperEngine engine(false);
    engine.startSyntheticDevice(rate, 0);
    AudioBuffer<float> noInput(0, 256), output(2, 256);
    const auto pump = [&] { engine.pumpSyntheticInput(noInput, output, Time::getMillisecondCounterHiRes() * 0.001); };
    const auto idle = [&](int slot) { const auto view = engine.view(slot); return view.playing && !view.busy; };
    const auto drain = [&](const String& description)
    {
        waitFor([&] { return !engine.hasPendingExports(); }, pump, description);
    };
    RenderSettings settings;
    settings.fft = 0.3;
    settings.stretch = 2;
    settings.autoSeam = false;
    settings.manualSeamSeconds = 0;
    engine.edit(-1, settings);
    for (int slot = 0; slot < 10; ++slot)
    {
        engine.setFades(slot, 0, 0);
        engine.load(slot, original);
    }
    const auto tenReady = [&]
    {
        for (int slot = 0; slot < 10; ++slot)
            if (!idle(slot))
                return false;
        return true;
    };
    waitFor(tenReady, pump, "Ten existing layers ready before enabling Autosave");
    insist(!engine.autosaveEnabled(), "Fresh engine starts with Autosave disabled");
    engine.enableAutosave(prefix);
    insist(engine.autosaveEnabled() && engine.autosaveDestination() == prefix, "Autosave retains chosen archive prefix");
    std::array<double, 120> callbackTimes{};
    for (auto& elapsed : callbackTimes)
    {
        const auto start = Time::getMillisecondCounterHiRes();
        pump();
        elapsed = Time::getMillisecondCounterHiRes() - start;
    }
    std::sort(callbackTimes.begin(), callbackTimes.end());
    const auto budget = 1000.0 * output.getNumSamples() / rate;
    const auto overruns = std::count_if(callbackTimes.begin(), callbackTimes.end(), [budget](double duration)
    {
        return duration > budget;
    });
    std::printf("Ten-layer mix with Autosave active. Callback p95 %.3f ms. %td/%zu above %.3f ms block deadline.\n",
                callbackTimes[113], overruns, callbackTimes.size(), budget);
    insist(callbackTimes[113] < budget && tenReady(), "Autosave preserves the ten-layer synthetic playback budget");
    const auto tenArchived = [&]
    {
        for (int slot = 0; slot < 10; ++slot)
        {
            const int displayed = (slot + 1) % 10;
            if (!archivedWav(prefix, displayed, 1, "source").existsAsFile()
                || !archivedWav(prefix, displayed, 1, "loop").existsAsFile())
                return false;
        }
        return true;
    };
    waitFor(tenArchived, pump, "Autosave archives all occupied slots when enabled");
    drain("Initial Autosave snapshot drains");
    const auto dry = fixture.reader(source2);
    insist(dry->sampleRate == 44100.0 && dry->numChannels == 1 && dry->usesFloatingPointData
               && sameAudio(*fixture.reader(original), *dry), "Loaded source archive is exact native mono PCM");
    engine.save(engine.pin(1), manual, {});
    drain("Manual comparison export alongside Autosave");
    insist(sameAudio(*fixture.reader(manual), *fixture.reader(loop2)),
           "Initial Autosave loop is exactly the canonical manually exported cycle");
    insist(original.deleteFile(), "Retained source survives moving the original file");

    engine.setLive(1, true);
    engine.setLive(6, true);
    auto revised = settings;
    revised.stretch = 3;
    engine.edit(1, revised);
    const auto began = Time::getMillisecondCounterHiRes();
    // A second edit restarts slot 2's quiet timer. Slot 7 changes later still.
    while (Time::getMillisecondCounterHiRes() - began < 1000)
    {
        pump();
        dispatchMessages(8);
    }
    revised.stretch = 4;
    engine.edit(1, revised);
    const auto lastEdit2 = Time::getMillisecondCounterHiRes();
    while (Time::getMillisecondCounterHiRes() - lastEdit2 < 2000)
    {
        pump();
        dispatchMessages(8);
    }
    auto revised7 = settings;
    revised7.stretch = 5;
    engine.edit(6, revised7);
    insist(!loop2Revision.existsAsFile() && !loop7Revision.existsAsFile(), "No revision before its quiet interval");
    waitFor([&] { return loop2Revision.existsAsFile(); }, pump, "Settled slot 2 Live revision is saved", 12000);
    insist(Time::getMillisecondCounterHiRes() - lastEdit2 >= 4900,
           "Each Live revision observes the five-second quiet interval from its last edit");
    insist(!loop7Revision.existsAsFile(), "Editing slot 7 does not extend slot 2's independent quiet timer");
    waitFor([&] { return loop7Revision.existsAsFile(); }, pump, "Slot 7 independently archives its settled revision");
    drain("Settled Live edits drain");
    insist(fixture.reader(loop2Revision)->lengthInSamples == 19200
               && fixture.reader(loop7Revision)->lengthInSamples == 24000,
           "Only final stretch values from the independent Live edit batches are archived");
    insist(!archivedWav(prefix, 2, 2, "source").existsAsFile()
               && !archivedWav(prefix, 7, 2, "source").existsAsFile(),
           "Reprocessing never duplicates the original source WAV");

    engine.setLive(6, false);
    revised7.stretch = 7;
    engine.edit(6, revised7);
    revised.stretch = 6;
    engine.edit(1, revised);
    // Switching off immediately flushes slot 2's pending Live work but does not apply Hold edits.
    engine.disableAutosave();
    insist(!engine.autosaveEnabled(), "Switching off stops future Autosave admission");
    waitFor([&] { return loop2Final.existsAsFile() && !engine.hasPendingExports(); }, pump,
            "Disabling flushes pending Live edits without waiting for another capture");
    insist(fixture.reader(loop2Final)->lengthInSamples == 28800 && !archivedWav(prefix, 2, 3, "source").existsAsFile(),
           "Final drained revision retains the last applied stretch and original source");
    insist(engine.view(6).pending && engine.view(6).settings.stretch == 7
               && !archivedWav(prefix, 7, 3, "loop").existsAsFile(),
           "Unapplied Hold edits remain pending when Autosave stops");
    engine.reprocess(6);
    waitFor([&] { return idle(6) && !engine.view(6).pending; }, pump, "Explicitly apply Hold edit after disabling");
    insist(!archivedWav(prefix, 7, 3, "loop").existsAsFile(), "No archives are admitted while disabled");
    std::puts("PASS Autosave occupied snapshot, native source and canonical cycle, independent Live debounce, single source and disable drain");
}

void autosaveSupersededCapture(Fixtures& fixture)
{
    LooperEngine engine(false);
    engine.startSyntheticDevice(rate, 2);
    constexpr int block = 256;
    constexpr int preceding = 4800;
    constexpr int firstTrigger = 9301;
    constexpr int secondTrigger = 9941;
    auto epoch = Time::getMillisecondCounterHiRes() * 0.001 - 2.0;
    int nextFrame = 0;
    AudioBuffer<float> input(2, block), output(2, block);
    const auto pump = [&]
    {
        for (int c = 0; c < 2; ++c)
            for (int i = 0; i < block; ++i)
                input.setSample(c, i, Fixtures::fixtureValue(c, nextFrame + i));
        nextFrame += block;
        engine.pumpSyntheticInput(input, output, epoch + nextFrame / rate);
    };
    while (nextFrame < 10240)
        pump();

    RenderSettings settings;
    settings.fft = 0.3;
    settings.stretch = 2;
    settings.autoSeam = false;
    settings.manualSeamSeconds = 0;
    engine.edit(-1, settings);
    engine.setWindow(9, 0.1);
    engine.setFades(9, 0, 0);
    const auto prefix = fixture.path("autosave rapid capture").withFileExtension("");
    engine.enableAutosave(prefix);
    engine.capture(9, epoch + (firstTrigger - 0.25) / rate);
    engine.capture(9, epoch + (secondTrigger - 0.25) / rate);
    engine.clearAll();
    engine.disableAutosave();
    waitFor([&] { return archivedWav(prefix, 0, 1, "loop").existsAsFile()
                           && archivedWav(prefix, 0, 2, "loop").existsAsFile()
                           && !engine.hasPendingExports(); }, pump,
            "Both superseded capture stretches survive immediate Clear all and disabling Autosave");
    insist(!engine.view(9).playing && !engine.view(9).busy && !engine.pin(9),
           "Archive-only captures cannot become audible or resurrect a cleared slot");
    for (int index = 1; index <= 2; ++index)
    {
        const auto source = archivedWav(prefix, 0, index, "source");
        const auto loop = archivedWav(prefix, 0, index, "loop");
        auto dry = fixture.reader(source);
        insist(dry->numChannels == 2 && dry->sampleRate == rate && dry->lengthInSamples == preceding,
               "Rapid capture archives the exact native history length and format");
        AudioBuffer<float> samples(2, preceding);
        insist(dry->read(samples.getArrayOfWritePointers(), 2, 0, preceding), "Read archived raw capture");
        const int end = index == 1 ? firstTrigger : secondTrigger;
        for (int i = 0; i < preceding; ++i)
            for (int c = 0; c < 2; ++c)
                insist(samples.getSample(c, i) == Fixtures::fixtureValue(c, end - preceding + i),
                       "Rapid capture archive uses its original event timestamp");
        auto rendered = fixture.reader(loop);
        insist(rendered->lengthInSamples == 9600 && rendered->usesFloatingPointData,
               "Archive-only render produces its entire canonical cycle");
    }
    const auto firstImport = fixture.signal("first rapid import", 2400, 1);
    const auto secondImport = fixture.signal("second rapid import", 4800, 2);
    engine.enableAutosave(prefix);
    engine.load(9, firstImport);
    engine.load(9, secondImport);
    engine.clear(9);
    engine.disableAutosave();
    waitFor([&] { return archivedWav(prefix, 0, 3, "loop").existsAsFile()
                           && archivedWav(prefix, 0, 4, "loop").existsAsFile()
                           && !engine.hasPendingExports(); }, pump,
            "Both superseded file imports complete after Clear and disabling Autosave");
    insist(sameAudio(*fixture.reader(firstImport), *fixture.reader(archivedWav(prefix, 0, 3, "source")))
               && sameAudio(*fixture.reader(secondImport), *fixture.reader(archivedWav(prefix, 0, 4, "source"))),
           "Each rapid load archives the original file assigned to its index");
    insist(!engine.view(9).playing && !engine.view(9).busy && !engine.pin(9),
           "Archive-only file imports cannot resurrect a cleared slot");
    std::puts("PASS Autosave superseded live captures and file imports survive Clear without playback resurrection");
}

void autosaveHostedStateAndCollisions(Fixtures& fixture)
{
    const auto prefix = fixture.path("autosave host restore").withFileExtension("");
    const auto original = fixture.signal("autosave restore source", 4800, 2);
    const auto existing = archivedWav(prefix, 1, 8, "loop");
    insist(original.copyFileTo(existing), "Reserve an existing archive index from an earlier session");
    const auto preserved = existing.getSize();
    MemoryBlock saved;
    RenderSettings settings;
    settings.fft = 0.3;
    settings.stretch = 2;
    settings.autoSeam = false;
    const auto initial = archivedWav(prefix, 1, 9, "loop");
    const auto revision = archivedWav(prefix, 1, 10, "loop");
    const auto afterRevision = archivedWav(prefix, 1, 11, "loop");
    {
        LooperEngine engine(false);
        engine.setHostedMode();
        AudioBuffer<float> audio(2, 256);
        engine.prepareHosted(rate, audio.getNumSamples(), 2, 2);
        const auto pump = [&]
        {
            audio.clear();
            engine.processHosted(audio.getArrayOfReadPointers(), audio.getArrayOfWritePointers(), audio.getNumSamples());
        };
        engine.edit(-1, settings);
        engine.enableAutosave(prefix);
        engine.load(0, original);
        waitFor([&] { return initial.existsAsFile() && !engine.hasPendingExports() && engine.view(0).playing; }, pump,
                "Host archive starts after the highest occupied index");
        engine.getHostedState(saved);
        MemoryBlock rememberedControls;
        engine.getHostedState(rememberedControls, true);
        LooperEngine freshInstance(false);
        freshInstance.setHostedMode();
        freshInstance.setHostedState(rememberedControls.getData(), static_cast<int>(rememberedControls.getSize()), true);
        insist(!freshInstance.autosaveEnabled(), "Remembered controls do not arm a different VST3 instance's archive");
    }
    {
        LooperEngine reopened(false);
        reopened.setHostedMode();
        reopened.setHostedState(saved.getData(), static_cast<int>(saved.getSize()));
        insist(reopened.autosaveEnabled() && reopened.autosaveDestination() == prefix,
               "Saved host project restores the active Autosave destination");
        AudioBuffer<float> audio(2, 256);
        reopened.prepareHosted(rate, audio.getNumSamples(), 2, 2);
        const auto pump = [&]
        {
            audio.clear();
            reopened.processHosted(audio.getArrayOfReadPointers(), audio.getArrayOfWritePointers(), audio.getNumSamples());
        };
        waitFor([&] { return reopened.view(0).playing && !reopened.view(0).busy && !reopened.hasPendingExports(); }, pump,
                "Restore an already archived slot without a duplicate save");
        insist(!revision.existsAsFile(), "Restoring an already archived loop does not append a duplicate revision");
        settings.stretch = 3;
        reopened.edit(0, settings);
        reopened.reprocess(0);
        waitFor([&] { return revision.existsAsFile() && !reopened.hasPendingExports(); }, pump,
                "Hold Reprocess after host reload appends a revision");
        insist(!archivedWav(prefix, 1, 10, "source").existsAsFile(),
               "Reopened source identity prevents duplicate dry archives");
        reopened.load(0, original);
        waitFor([&] { return afterRevision.existsAsFile() && !reopened.hasPendingExports(); }, pump,
                "A newly loaded source after restore receives the following index");
        insist(archivedWav(prefix, 1, 11, "source").existsAsFile(), "New source has its matching original WAV");
        insist(existing.getSize() == preserved && sameAudio(*fixture.reader(existing), *fixture.reader(original)),
               "A preexisting matching filename remains unchanged");
        reopened.disableAutosave();
    }
    {
        const auto secondSource = fixture.signal("concurrent archive source", 2400, 1);
        LooperEngine first(false), second(false);
        first.startSyntheticDevice(rate, 0);
        second.startSyntheticDevice(rate, 0);
        first.edit(-1, settings);
        second.edit(-1, settings);
        first.enableAutosave(prefix, false);
        second.enableAutosave(prefix, false);
        first.load(0, original);
        second.load(0, secondSource);
        AudioBuffer<float> noInput(0, 256), output(2, 256);
        const auto pump = [&]
        {
            first.pumpSyntheticInput(noInput, output, Time::getMillisecondCounterHiRes() * 0.001);
            second.pumpSyntheticInput(noInput, output, Time::getMillisecondCounterHiRes() * 0.001);
        };
        waitFor([&] { return archivedWav(prefix, 1, 12, "loop").existsAsFile()
                               && archivedWav(prefix, 1, 13, "loop").existsAsFile()
                               && !first.hasPendingExports() && !second.hasPendingExports(); }, pump,
                "Two active engines sharing a prefix reserve different archive indices");
        auto source12 = fixture.reader(archivedWav(prefix, 1, 12, "source"));
        auto source13 = fixture.reader(archivedWav(prefix, 1, 13, "source"));
        std::array<int64, 2> frames{source12->lengthInSamples, source13->lengthInSamples};
        std::sort(frames.begin(), frames.end());
        insist(frames == std::array<int64, 2>{2400, 4800}, "Concurrent archives retain both independent sources");
    }
    std::puts("PASS Autosave resumes host state without duplicate archived loops or overwritten files");
}

void autosaveDestinationRecovery(Fixtures& fixture)
{
    LooperEngine engine(false);
    engine.startSyntheticDevice(rate, 0);
    const auto folder = fixture.path("missing archive folder");
    const auto prefix = folder.getChildFile("session");
    const auto original = fixture.signal("archive destination recovery", 4800, 2);
    AudioBuffer<float> noInput(0, 256), output(2, 256);
    const auto pump = [&] { engine.pumpSyntheticInput(noInput, output, Time::getMillisecondCounterHiRes() * 0.001); };
    RenderSettings settings;
    settings.fft = 0.3;
    settings.stretch = 2;
    engine.edit(-1, settings);
    engine.enableAutosave(prefix);
    insist(engine.autosaveEnabled() && engine.autosaveStatus().containsIgnoreCase("suspended"),
           "An unavailable archive destination suspends disk export visibly");
    engine.load(0, original);
    waitFor([&] { return engine.view(0).playing && !engine.view(0).busy; }, pump,
            "Playback remains available when an enabled Autosave destination is inaccessible");
    insist(folder.createDirectory(), "Restore the requested destination");
    engine.enableAutosave(prefix);
    waitFor([&] { return archivedWav(prefix, 1, 1, "source").existsAsFile()
                           && archivedWav(prefix, 1, 1, "loop").existsAsFile() && !engine.hasPendingExports(); }, pump,
            "Rearming Autosave after restoring its directory writes the occupied layer");
    engine.disableAutosave();
    const auto loop = archivedWav(prefix, 1, 1, "loop");
    const auto previous = fixture.path("interrupted archive reference");
    const auto ledger = folder.getChildFile("session - #1-1 - archive.json");
    auto record = JSON::parse(ledger);
    insist(record.getDynamicObject() != nullptr, "Read durable archive record");
    record.getDynamicObject()->setProperty("status", "pending");
    insist(loop.moveFileTo(previous) && ledger.replaceWithText(JSON::toString(record)),
           "Simulate interruption after writing the retained source");
    {
        LooperEngine reopened(false);
        reopened.enableAutosave(prefix, false);
        waitFor([&] { return loop.existsAsFile() && !reopened.hasPendingExports(); }, [] {},
                "Resume an interrupted archive from the source and ledger");
        insist(fixture.reader(loop)->lengthInSamples == fixture.reader(previous)->lengthInSamples
                   && !archivedWav(prefix, 1, 2, "loop").existsAsFile(),
               "Recovery preserves the existing index and duration without another source copy");
        reopened.disableAutosave();
    }
    std::puts("PASS Autosave unavailable-destination status, unaffected playback and recovery");
}

void independentPlaybackAndTemplate(Fixtures& fixture)
{
    LooperEngine engine(false);
    engine.startSyntheticDevice(rate, 0);
    constexpr auto blockSize = 512;
    constexpr auto loopFrames = 2 * 48000;
    AudioBuffer<float> input(0, blockSize), output(2, blockSize);
    auto pump = [&] {
        engine.pumpSyntheticInput(input, output, Time::getMillisecondCounterHiRes() * 0.001);
    };

    auto renderSettings = engine.newSettings();
    renderSettings.stretch = 2.0;
    renderSettings.fft = 0.4;
    renderSettings.autoSeam = false;
    renderSettings.manualSeamSeconds = 0;
    engine.select(0);
    engine.edit(0, renderSettings);
    engine.setFades(0, 0, 0);
    engine.load(0, fixture.signal("long cached playback", 48000, 2));
    auto desiredTemplate = renderSettings;
    desiredTemplate.stretch = 8.0;
    engine.edit(-1, desiredTemplate);
    waitFor([&] { return engine.view(0).playing && !engine.view(0).busy; }, pump,
            "Selected slot finishes after a New loops edit");
    insist(engine.newSettings() == desiredTemplate && engine.view(0).settings == renderSettings,
           "Completing the selected slot's render preserves a newer New loops template edit");
    engine.select(1);
    insist(engine.view(1).settings == desiredTemplate, "Next fresh slot copies the explicit template");
    const auto referencePath = fixture.path("long playback reference");
    engine.save(engine.pin(0), referencePath, {});
    waitFor([&] { return !engine.hasPendingExports() && referencePath.existsAsFile(); }, pump,
            "Export cached playback reference");
    auto reference = fixture.reader(referencePath);
    AudioBuffer<float> decoded(2, loopFrames);
    insist(reference->lengthInSamples == loopFrames
               && reference->read(decoded.getArrayOfWritePointers(), 2, 0, loopFrames),
           "Read the exact cached cycle used during the read-ahead test");

    // Drive audio past the initial cache pages without dispatching a single UI event.
    using Clock = std::chrono::steady_clock;
    const auto period = std::chrono::duration_cast<Clock::duration>(
        std::chrono::duration<double>(blockSize / rate));
    auto deadline = Clock::now();
    auto frame = [&] { return std::llround(engine.view(0).playhead * loopFrames); };
    auto initialFrame = frame();
    constexpr auto callbacks = 160;
    const auto masterGain = Decibels::decibelsToGain(-6.0f);
    for (int i = 0; i < callbacks; ++i)
    {
        deadline += period;
        std::this_thread::sleep_until(deadline);
        pump();
        for (int channel = 0; channel < 2; ++channel)
            for (int sample = 0; sample < blockSize; ++sample)
            {
                auto source = static_cast<int>((initialFrame + i * blockSize + sample) % loopFrames);
                auto expected = masterGain * decoded.getSample(channel, source);
                insist(std::abs(output.getSample(channel, sample) - expected) < 1e-6f,
                       "Playback samples match the committed WAV without a read-ahead dropout");
            }
    }
    insist(frame() == (initialFrame + blockSize * callbacks) % loopFrames,
           "Playback advances through all disk-backed cache pages while the message thread is busy");
    std::puts("PASS continuous read-ahead without UI service and New loops edit ownership");
}

void inputPreferenceRoundTrip()
{
    AudioDeviceManager::AudioDeviceSetup configured;
    configured.inputDeviceName = "Test interface";
    configured.inputChannels.setBit(2);
    configured.inputChannels.setBit(5);
    configured.useDefaultInputChannels = false;

    XmlElement disabled("DEVICESETUP");
    disabled.setAttribute("audioInputDeviceName", "");
    disabled.setAttribute("audioOutputDeviceName", "Test output");
    InputPreference::fromSetup(configured).saveTo(disabled);
    auto restoredXml = XmlDocument::parse(disabled.toString());
    insist(restoredXml != nullptr && restoredXml->getStringAttribute("audioInputDeviceName").isEmpty(),
           "Persisting the preferred input does not activate a disabled input");
    AudioDeviceManager::AudioDeviceSetup restored;
    restored.outputDeviceName = "Test output";
    restored.sampleRate = 96000;
    InputPreference::fromXml(*restoredXml).restoreTo(restored);
    insist(restored.inputDeviceName == configured.inputDeviceName
               && restored.inputChannels == configured.inputChannels && !restored.useDefaultInputChannels,
           "Re-enabling after relaunch restores the interface and non-adjacent input channel mask");
    insist(restored.outputDeviceName == "Test output" && restored.sampleRate == 96000,
           "Restoring input preferences preserves the output setup");

    XmlElement legacy("DEVICESETUP");
    legacy.setAttribute("audioInputDeviceName", configured.inputDeviceName);
    legacy.setAttribute("audioDeviceInChans", configured.inputChannels.toString(2));
    auto previous = InputPreference::fromXml(legacy);
    insist(previous.name == configured.inputDeviceName
               && previous.channels == configured.inputChannels && !previous.useDefaultChannels,
           "Legacy audio-device XML migrates the selected input and channel mask");
    std::puts("PASS disabled input retains interface and channel preference across serialization");
}

void captureCase(Fixtures& fixture)
{
    LooperEngine engine(false);
    engine.startSyntheticDevice(rate, 2);
    engine.setInputMonitoring(true);
    AudioBuffer<float> input(2, 256), output(2, 256);
    auto epoch = Time::getMillisecondCounterHiRes() * 0.001 - 2.0;
    int nextFrame = 0;
    auto pump = [&]
    {
        for (int channel = 0; channel < 2; ++channel)
            for (int sample = 0; sample < input.getNumSamples(); ++sample)
                input.setSample(channel, sample, Fixtures::fixtureValue(channel, nextFrame + sample));
        nextFrame += input.getNumSamples();
        engine.pumpSyntheticInput(input, output, epoch + nextFrame / rate);
    };
    while (nextFrame < 10000)
        pump();

    RenderSettings settings;
    settings.fft = 0.45;
    engine.edit(-1, settings);
    engine.setWindow(2, 0.1);
    // Trigger falls inside an already delivered block, rather than at its trailing edge.
    constexpr int triggerFrame = 9301;
    constexpr int preceding = 4800;
    const auto background = fixture.signal("background render", 24000, 1);
    auto backgroundSettings = settings;
    backgroundSettings.stretch = 100.0;
    engine.edit(8, backgroundSettings);
    engine.load(8, background);
    engine.capture(2, epoch + (triggerFrame - 640.25) / rate);
    engine.capture(2, epoch + (triggerFrame - 0.25) / rate);
    waitFor([&] { return engine.view(2).playing && !engine.view(2).busy; }, pump,
            "Synthetic capture commits while background render is active. " + engine.status());

    auto ticket = engine.pin(2);
    insist(ticket && ticket.live(), "Live capture owns dry input");
    const auto loop = fixture.path("synthetic capture loop");
    const auto dry = fixture.path("synthetic captured input");
    engine.save(ticket, loop, dry);
    waitFor([&] { return loop.existsAsFile() && dry.existsAsFile(); }, pump, "Save both live WAV files");
    auto raw = fixture.reader(dry);
    insist(raw->sampleRate == rate && raw->numChannels == 2 && raw->lengthInSamples == preceding,
           "Dry capture preserves the requested frame count, rate, and channel count");
    AudioBuffer<float> samples(2, preceding);
    insist(raw->read(samples.getArrayOfWritePointers(), 2, 0, preceding), "Read retained dry capture");
    for (int offset = 0; offset < preceding; ++offset)
        for (int channel = 0; channel < 2; ++channel)
            insist(samples.getSample(channel, offset)
                       == Fixtures::fixtureValue(channel, triggerFrame - preceding + offset),
                   "Dry capture matches timestamped input rather than the latest callback");

    auto unwriteableLoop = dry.getChildFile("invalid output.wav");
    auto dryOnly = fixture.path("source survives a loop export failure");
    auto previousFailures = engine.exportFailureCount();
    engine.save(ticket, unwriteableLoop, dryOnly);
    waitFor([&] { return !engine.hasPendingExports() && dryOnly.existsAsFile(); }, pump,
            "Partial export reports the failed loop and retains successful dry source");
    insist(engine.exportFailureCount() == previousFailures + 1 && engine.status().contains("Loop not saved"),
           "Pending export failure remains observable after its queue drains");
    auto secondDry = fixture.reader(dryOnly);
    insist(sameAudio(*raw, *secondDry), "Partial export preserves exact dry samples");

    engine.clear(8);
    engine.load(9, background);
    waitFor([&] { return engine.view(9).playing; }, pump, "Commit imported Slot 0 for the mixed export");
    auto batch = engine.pinAll();
    engine.clearAll();
    pump();
    auto parent = fixture.path("batch folder");
    insist(parent.createDirectory());
    engine.saveAll(engine.pinAll(), parent);
    insist(!engine.hasPendingExports() && parent.getNumberOfChildFiles(File::findDirectories) == 0,
           "Saving an empty bank does not create a folder or start an export");
    engine.saveAll(batch, dry);
    waitFor([&] { return !engine.hasPendingExports(); }, pump, "Report a failed batch destination");
    insist(engine.exportFailureCount() == previousFailures + 2 && engine.status().contains("could not create"),
           "Batch destination failure increments the export error count");

    engine.saveAll(batch, parent);
    engine.saveAll(std::move(batch), parent);
    waitFor([&] { return !engine.hasPendingExports(); }, pump, "Export two batches pinned before Clear all");
    auto folders = parent.findChildFiles(File::findDirectories, false);
    insist(folders.size() == 2, "Repeat batch exports each create their own folder");
    for (const auto& folder : folders)
    {
        insist(folder.getNumberOfChildFiles(File::findFiles, "*.wav") == 3
                   && folder.getChildFile("Slot 0 - loop.wav").existsAsFile(),
               "Batch skips empty slots and exports imported and captured loops plus captured dry WAV");
        insist(sameAudio(*fixture.reader(loop), *fixture.reader(folder.getChildFile("Slot 3 - loop.wav")))
                   && sameAudio(*raw, *fixture.reader(folder.getChildFile("Slot 3 - source.wav"))),
               "Batch WAV samples match the individual export exactly");
    }
    insist(engine.status().contains("Saved 3 WAVs"), "Batch reports the total files written");
    std::puts("PASS Save all mixed bank, pinned snapshots, unique folders and failure reporting");
    std::puts("PASS dry WAV matches both input channels exactly at the event timestamp under render load");
}

void rapidReplacementWithLongFades()
{
    LooperEngine engine(false);
    engine.startSyntheticDevice(rate, 2);
    AudioBuffer<float> input(2, 256), output(2, 256);
    int frames = 0;
    const auto epoch = Time::getMillisecondCounterHiRes() * 0.001 - 1.0;
    const auto pump = [&]
    {
        for (int channel = 0; channel < 2; ++channel)
            for (int i = 0; i < input.getNumSamples(); ++i)
                input.setSample(channel, i, Fixtures::fixtureValue(channel, frames + i));
        frames += input.getNumSamples();
        engine.pumpSyntheticInput(input, output, epoch + frames / rate);
    };
    while (frames < 4800)
        pump();
    RenderSettings settings;
    settings.fft = 0.3;
    engine.setWindow(0, 0.1);
    engine.setFades(0, 0, 30);
    for (int take = 0; take < 12; ++take)
    {
        settings.stretch = 2 + take;
        if (take == 6)
            engine.setLive(0, true);
        engine.edit(0, settings);
        if (take < 6)
            engine.capture(0, epoch + (frames - 0.25) / rate);
        const auto settled = [&]
        {
            const auto view = engine.view(0);
            return view.playing && !view.pending && !view.busy
                && std::abs(view.nominalSeconds - 0.1 * settings.stretch) < 1.0 / rate;
        };
        waitFor(settled, pump, "Long fades must not stall replacement " + String(take + 1), 2000);
        insist(frames < 30 * rate, "All replacements became audible before the first long fade could finish");
    }
    engine.clear(0);
    pump();
    insist(!engine.view(0).playing, "Clear removes the active voice after repeated replacement");
    std::puts("PASS six captures and six Live renders replace one slot during a 30-second exit fade");
}

void captureAcrossBlockBoundary(Fixtures& fixture)
{
    constexpr double deviceRate = 44100;
    constexpr int preceding = 4410;
    for (const int block : {512, 2048, 4096})
    {
        LooperEngine engine(false);
        engine.startSyntheticDevice(deviceRate, 2);
        RenderSettings settings;
        settings.fft = 0.3;
        engine.edit(0, settings);
        engine.setFades(0, 0, 0);
        engine.setWindow(0, 0.1);
        AudioBuffer<float> input(2, block), output(2, block);
        int frames = 0;
        const auto epoch = Time::getMillisecondCounterHiRes() * 0.001 - 1.0;
        const auto pump = [&]
        {
            for (int channel = 0; channel < 2; ++channel)
                for (int i = 0; i < block; ++i)
                    input.setSample(channel, i, Fixtures::fixtureValue(channel, frames + i, deviceRate));
            frames += block;
            engine.pumpSyntheticInput(input, output, epoch + frames / deviceRate);
        };
        while (frames < preceding)
            pump();
        for (const int position : {1, block / 2, block - 1})
        {
            const int triggerFrame = frames + position;
            engine.capture(0, epoch + (triggerFrame - 0.25) / deviceRate);
            // The block containing the trigger has not reached Core Audio yet.
            // At 4096 frames, early triggers wait longer than the former 60 ms limit.
            Thread::sleep(static_cast<int>((block - position) * 1000 / deviceRate));
            pump();
            waitFor([&] { return engine.view(0).playing && !engine.view(0).busy; }, pump,
                    "Capture inside a delayed " + String(block) + "-frame block", 3000);
            const auto name = "delayed block " + String(block) + "-" + String(position);
            const auto dry = fixture.path(name + " source");
            engine.save(engine.pin(0), fixture.path(name), dry);
            waitFor([&] { return !engine.hasPendingExports(); }, pump, "Export delayed capture");
            auto reader = fixture.reader(dry);
            insist(reader->sampleRate == deviceRate && reader->lengthInSamples == preceding,
                   "Delayed capture retains the native rate and full window");
            AudioBuffer<float> samples(2, preceding);
            insist(reader->read(samples.getArrayOfWritePointers(), 2, 0, preceding), "Read delayed capture");
            for (int channel = 0; channel < 2; ++channel)
                for (int i = 0; i < preceding; ++i)
                    insist(samples.getSample(channel, i)
                               == Fixtures::fixtureValue(channel, triggerFrame - preceding + i, deviceRate),
                           "Delayed capture ends at the trigger frame");
            if (block == 4096 && position == 1)
            {
                insist(EngineTestAccess::retainedSource(engine, 0) == File{}, "The short capture is retained in memory");
                MemoryBlock saved;
                engine.getHostedState(saved);
                insist(EngineTestAccess::retainedSource(engine, 0) == File{}, "Saving does not require a retained scratch WAV");
                LooperEngine restored(false);
                restored.setHostedState(saved.getData(), static_cast<int>(saved.getSize()));
                restored.prepareHosted(deviceRate, block, 2, 2);
                const auto play = [&]
                {
                    output.clear();
                    restored.processHosted(output.getArrayOfReadPointers(), output.getArrayOfWritePointers(), block);
                };
                waitFor([&] { return restored.view(0).playing && !restored.view(0).busy; }, play,
                        "Restore an in-memory dry recording from the host state");
                const auto restoredDry = fixture.path("restored in-memory original");
                restored.save(restored.pin(0), fixture.path("restored in-memory cycle"), restoredDry);
                waitFor([&] { return !restored.hasPendingExports(); }, play, "Export restored dry original");
                insist(sameAudio(*reader, *fixture.reader(restoredDry)), "Host snapshot preserves every dry sample");
            }
            engine.clear(0);
            pump();
        }
    }
    std::puts("PASS delayed 512, 2048 and 4096-frame captures retain exact trigger-aligned stereo WAVs");
}

void captureGap(Fixtures& fixture)
{
    LooperEngine engine(false);
    engine.startSyntheticDevice(rate, 1);
    constexpr auto block = 256;
    constexpr auto prefix = 32 * block;
    constexpr auto gap = 0.25;
    AudioBuffer<float> input(1, block), noInput(0, block), output(2, block);
    const auto epoch = Time::getMillisecondCounterHiRes() * 0.001 - 2;
    auto pump = [&] {
        engine.pumpSyntheticInput(noInput, output, Time::getMillisecondCounterHiRes() * 0.001);
    };
    for (int first = 0; first < prefix + 5 * block; first += block)
    {
        for (int i = 0; i < block; ++i)
            input.setSample(0, i, Fixtures::fixtureValue(0, first + i));
        auto end = epoch + (first + block) / rate + (first < prefix ? 0.0 : gap);
        engine.pumpSyntheticInput(input, output, end);
    }
    auto settings = engine.newSettings();
    settings.fft = 0.3;
    engine.edit(-1, settings);

    auto captureAndVerify = [&](int slot, double trigger, int startFrame, int expectedFrames, const String& label)
    {
        engine.setWindow(slot, 0.1);
        engine.setFades(slot, 0, 0);
        engine.capture(slot, trigger);
        waitFor([&] { return engine.view(slot).playing && !engine.view(slot).busy; }, pump, label);
        const auto dry = fixture.path(label + " source");
        engine.save(engine.pin(slot), fixture.path(label + " loop"), dry);
        waitFor([&] { return !engine.hasPendingExports() && dry.existsAsFile(); }, pump, label + " export");
        auto raw = fixture.reader(dry);
        insist(raw->sampleRate == rate && raw->numChannels == 1 && raw->lengthInSamples == expectedFrames,
               label + " preserves exact mono frame count");
        AudioBuffer<float> decoded(1, expectedFrames);
        insist(raw->read(decoded.getArrayOfWritePointers(), 1, 0, expectedFrames), label + " decode");
        for (int i = 0; i < expectedFrames; ++i)
            insist(decoded.getSample(0, i) == Fixtures::fixtureValue(0, startFrame + i),
                   label + " preserves exact contiguous samples");
    };
    constexpr auto priorEnd = 5301;
    captureAndVerify(0, epoch + (priorEnd - 0.25) / rate, priorEnd - 4800, 4800, "Capture before known gap");
    auto established = engine.view(0).sourceSeconds;
    engine.capture(0, epoch + prefix / rate + gap / 2);
    waitFor([&] { return !engine.view(0).busy; }, pump, "Reject a trigger inside a known input gap");
    insist(engine.view(0).playing && engine.view(0).sourceSeconds == established && engine.status().isNotEmpty(),
           "An unavailable trigger preserves the sounding capture");
    constexpr auto postGapFrames = 2 * block + 113;
    captureAndVerify(1, epoch + gap + (prefix + postGapFrames - 0.25) / rate,
                     prefix, postGapFrames, "Capture truncated at gap");
    std::puts("PASS trigger lookup before, inside and after a timestamped input gap");
}

void progressiveSaveSurvivesClear(Fixtures& fixture)
{
    LooperEngine engine(false);
    engine.startSyntheticDevice(rate, 1);
    constexpr auto block = 256;
    constexpr auto blocks = 188;
    AudioBuffer<float> input(1, block), noInput(0, block), output(2, block);
    const auto epoch = Time::getMillisecondCounterHiRes() * 0.001 - 4;
    for (int n = 0; n < blocks; ++n)
    {
        for (int i = 0; i < block; ++i)
            input.setSample(0, i, Fixtures::fixtureValue(0, n * block + i));
        engine.pumpSyntheticInput(input, output, epoch + (n + 1) * block / rate);
    }
    auto pump = [&] {
        engine.pumpSyntheticInput(noInput, output, Time::getMillisecondCounterHiRes() * 0.001);
    };
    auto settings = engine.newSettings();
    settings.stretch = 30;
    settings.autoSeam = false;
    settings.manualSeamSeconds = 6;
    engine.edit(0, settings);
    engine.setWindow(0, 1);
    engine.setFades(0, 0, 0);
    const auto trigger = epoch + (blocks * block - 0.25) / rate;
    auto unpinned = settings;
    unpinned.stretch = 120;
    engine.edit(1, unpinned);
    engine.setWindow(1, 1);
    engine.setFades(1, 0, 0);
    engine.capture(1, trigger);
    waitFor([&] { return engine.view(1).playing; }, pump, "Unpinned progressive capture starts");
    insist(engine.view(1).loopSeconds == 0 && EngineTestAccess::captureJobs(engine) > 0,
           "Clear exercises a started render that is still using a capture worker");
    engine.clear(1);
    waitFor([&] { return EngineTestAccess::captureJobs(engine) == 0; }, pump,
            "Clear releases the worker from an unfinished, unpinned capture", 350);
    insist(!engine.view(1).playing, "Cancelled capture stays clear");

    engine.capture(0, trigger);
    waitFor([&] { return engine.view(0).playing; }, pump, "Progressive capture starts");
    auto active = engine.view(0);
    insist(active.busy && active.loopSeconds == 0, "Save starts while the committed cycle is still incomplete");
    const auto loop = fixture.path("progressive pinned loop");
    const auto dry = fixture.path("progressive pinned source");
    insist(!engine.hasPendingExports(), "An unsaved render leaves the export queue empty");
    auto ticket = engine.pin(0);
    insist(ticket && ticket.live(), "Pin the currently audible capture");
    engine.save(std::move(ticket), loop, dry);
    insist(engine.hasPendingExports(), "Export queue tracks a save waiting for a progressive render");
    engine.clear(0);
    pump();
    insist(!engine.pin(0) && !engine.view(0).playing, "Clear removes the audible layer while its save keeps the render");
    waitFor([&] { return !engine.hasPendingExports(); }, pump, "Pinned render completes after Clear");
    auto cycle = fixture.reader(loop);
    auto raw = fixture.reader(dry);
    insist(cycle->lengthInSamples == 24 * 48000 && raw->lengthInSamples == 48000,
           "The queued save retains the exact loop and dry source after Clear");
    std::puts("PASS pending progressive save remains tracked and completes after Clear");
}

void capturePerformance()
{
    LooperEngine engine(false);
    RenderSettings settings;
    settings.stretch = 12.0;
    settings.autoSeam = false;
    settings.manualSeamSeconds = 6.0;
    engine.edit(0, settings);
    engine.setFades(0, 0, 0);
    constexpr auto blockSize = 256;
    constexpr auto historyBlocks = 939;
    constexpr auto retainedFrames = 240000;
    constexpr auto repetitions = 20;
    constexpr auto blockSeconds = blockSize / rate;
    using Clock = std::chrono::steady_clock;
    const auto period = std::chrono::duration_cast<Clock::duration>(std::chrono::duration<double>(blockSeconds));

    AudioBuffer<float> signal(2, historyBlocks * blockSize);
    AudioBuffer<float> output(2, blockSize);
    for (int channel = 0; channel < 2; ++channel)
        for (int frame = 0; frame < signal.getNumSamples(); ++frame)
            signal.setSample(channel, frame, Fixtures::fixtureValue(channel, frame));
    auto now = [] { return Time::getMillisecondCounterHiRes() * 0.001; };
    std::array<double, repetitions> firstOutput{}, complete{}, submissionLag{};
    for (int trial = -1; trial < repetitions; ++trial)
    {
        engine.startSyntheticDevice(rate, 2);
        // Stage a single contiguous timeline. The future endpoint gives the
        // synthetic input driver time to prefill history ahead of the trigger.
        const auto historyEnd = now() + 0.2;
        for (int block = 0; block < historyBlocks; ++block)
        {
            auto offset = block * blockSize;
            AudioBuffer<float> input(signal.getArrayOfWritePointers(), 2, offset, blockSize);
            engine.pumpSyntheticInput(input, output, historyEnd - (historyBlocks - block - 1) * blockSeconds);
        }
        AudioBuffer<float> continuousInput(signal.getArrayOfWritePointers(), 2, 0, blockSize);
        const auto trigger = historyEnd - 0.25 / rate;
        if (auto delay = trigger - now() - 0.01; delay > 0)
            std::this_thread::sleep_for(std::chrono::duration<double>(delay));
        std::atomic<double> audioStart{}, firstBlock{};
        std::atomic<bool> driverReady{}, stopDriver{};
        double callbackEnd = 0;
        std::thread driver([&]
        {
            pthread_set_qos_class_self_np(QOS_CLASS_USER_INTERACTIVE, 0);
            driverReady.store(true, std::memory_order_release);
            double triggered{};
            while ((triggered = audioStart.load(std::memory_order_acquire)) == 0)
                std::this_thread::yield();
            callbackEnd = triggered + 0.25 / rate;
            auto nextCallback = Clock::now() + period;
            while (!stopDriver.load(std::memory_order_relaxed))
            {
                std::this_thread::sleep_until(nextCallback);
                callbackEnd += blockSeconds;
                engine.pumpSyntheticInput(continuousInput, output, callbackEnd);
                if (firstBlock.load(std::memory_order_relaxed) == 0
                    && output.getMagnitude(0, blockSize) > 1e-8f)
                    firstBlock.store((now() - triggered) * 1000.0, std::memory_order_release);
                nextCallback += period;
            }
        });
        while (!driverReady.load(std::memory_order_acquire))
            std::this_thread::yield();
        if (auto delay = trigger - now(); delay > 0)
            std::this_thread::sleep_for(std::chrono::duration<double>(delay));
        const auto submitted = now();
        engine.capture(0, trigger);
        audioStart.store(trigger, std::memory_order_release);
        double done = 0;
        bool valid = false;
        const auto testDeadline = now() + 9.0;
        while ((firstBlock.load(std::memory_order_acquire) == 0 || done == 0) && now() < testDeadline)
        {
            const auto view = engine.view(0);
            if (done == 0 && view.loopSeconds > 0)
            {
                valid = std::llround(view.sourceSeconds * rate) == retainedFrames
                    && std::abs(view.loopSeconds - 54.0) < 1e-9;
                done = (now() - trigger) * 1000.0;
            }
            dispatchMessages(3);
        }
        stopDriver.store(true, std::memory_order_relaxed);
        driver.join();
        const auto first = firstBlock.load(std::memory_order_acquire);
        insist(first > 0 && done > 0, "Paced capture produces an audible block and a complete cached cycle");
        insist(valid, "Paced capture retains exactly five seconds and yields the 54-second committed cycle");
        if (first > 250.0)
            std::fprintf(stderr,"Capture trial %d first output %.1f ms, complete %.1f ms\n", trial, first, done);
        if (trial >= 0)
        {
            firstOutput[static_cast<size_t>(trial)] = first;
            complete[static_cast<size_t>(trial)] = done;
            submissionLag[static_cast<size_t>(trial)] = (submitted - trigger) * 1000.0;
        }
        engine.clear(0);
        // Let the control timer retire the previous trial before measuring the
        // next warm capture. Rapid overlapping gestures are covered separately.
        for (int block = 0; block < 12; ++block)
        {
            callbackEnd += blockSeconds;
            engine.pumpSyntheticInput(continuousInput, output, callbackEnd);
            dispatchMessages(8);
        }
    }
    const auto p95 = [](auto samples)
    {
        std::sort(samples.begin(), samples.end());
        return samples[repetitions - 2];
    };
    std::printf("Paced synthetic capture, 20 warm trials, 48 kHz / 256 frames / FFT %d. "
                "Trigger-to-audible-block p95 %.1f ms. Trigger-to-complete p95 %.1f ms. "
                "Synthetic event dispatch lag p95 %.1f ms.\n",
                effectiveFft(settings.fft), p95(firstOutput), p95(complete), p95(submissionLag));
    insist(p95(firstOutput) <= 250.0, "Synthetic 5 s x 12 capture meets the 250 ms first-output target");
}
}

int runLooperTests()
{
    try
    {
        Fixtures fixtures;
        deviceStartupTimeout();
        rendererCases(fixtures);
        renderPitchAndFilters(fixtures);
        inputMonitoring();
        clearShortcuts();
        bankCases(fixtures);
        hostedFileRoundTrip(fixtures);
        partialHostSnapshots(fixtures);
        autosaveSession(fixtures);
        autosaveSupersededCapture(fixtures);
        autosaveHostedStateAndCollisions(fixtures);
        autosaveDestinationRecovery(fixtures);
        independentPlaybackAndTemplate(fixtures);
        inputPreferenceRoundTrip();
        captureCase(fixtures);
        captureAcrossBlockBoundary(fixtures);
        rapidReplacementWithLongFades();
        captureGap(fixtures);
        progressiveSaveSurvivesClear(fixtures);
        capturePerformance();
        std::puts("PASS PS Longform automated integration checks");
        return 0;
    }
    catch (const std::exception& error)
    {
        std::fprintf(stderr, "FAIL PS Longform: %s\n", error.what());
        return 1;
    }
}
}
