#include "LooperEngine.h"
#include "InputPreference.h"
#include <thread>

#include <mach/mach_time.h>
#include <pthread/qos.h>
#include <cmath>
#include <cstring>
#include <limits>
#include <filesystem>
#include <optional>
#include <fcntl.h>
#include <sys/file.h>
#include <unistd.h>

namespace juce { extern thread_local uint64 looperInputHostTime; }

namespace loops
{
using namespace juce;
namespace
{
constexpr int slotCount = 10;
constexpr int historySeconds = 62;
constexpr float silentDb = -72.0f;
constexpr double deviceOpenTimeout = 4.0;
constexpr size_t maxOutstandingDeviceOpens = 3;

struct DeviceAttempt
{
    std::mutex mutex;
    StringArray outputs;
    std::shared_ptr<AudioDeviceManager> manager;
    String error;
    bool finished = false;
};

const double secondsPerMachTick = []
{
    mach_timebase_info_data_t timebase{};
    mach_timebase_info(&timebase);
    return 1.0e-9 * timebase.numer / timebase.denom;
}();

double hostSeconds(uint64 host)
{
    return static_cast<double>(host) * secondsPerMachTick;
}

uint64 pack(float left, float right)
{
    std::array<float, 2> samples{left, right};
    uint64 packed;
    std::memcpy(&packed, samples.data(), sizeof(packed));
    return packed;
}

std::array<float, 2> unpack(uint64 packed)
{
    std::array<float, 2> samples;
    std::memcpy(samples.data(), &packed, sizeof(packed));
    return samples;
}

constexpr size_t dryMemoryBudget = 48 * 1024 * 1024;
constexpr size_t dryMemoryLimitPerSource = 8 * 1024 * 1024;
std::atomic<size_t> reservedDryMemory{};

struct Source
{
    ~Source()
    {
        captured.reset();
        reservedDryMemory.fetch_sub(reservedBytes, std::memory_order_relaxed);
        if (ownsFile && file != File{})
            file.deleteFile();
    }

    bool retainInMemory(AudioBuffer<float>& buffer, double rate)
    {
        const auto bytes = static_cast<size_t>(buffer.getNumSamples()) * buffer.getNumChannels() * sizeof(float);
        if (bytes > dryMemoryLimitPerSource)
            return false;
        auto reserved = reservedDryMemory.load(std::memory_order_relaxed);
        while (reserved + bytes <= dryMemoryBudget)
        {
            if (!reservedDryMemory.compare_exchange_weak(reserved, reserved + bytes, std::memory_order_relaxed))
                continue;
            reservedBytes = bytes;
            captured = std::make_unique<AudioBuffer<float>>(std::move(buffer));
            captureRate = rate;
            return true;
        }
        return false;
    }

    File file;
    std::unique_ptr<AudioBuffer<float>> captured;
    double captureRate{};
    String name;
    bool live{};
    bool ownsFile = true;
    bool bakedOnly{};
    File archiveSource, archivePrefix;
    size_t reservedBytes{};
};

File scratch(const String& extension)
{
    std::error_code error;
    auto path = std::filesystem::temp_directory_path(error);
    auto root = File(error ? "/tmp" : path.string()).getChildFile("PS Longform");
    root.createDirectory();
    return root.getChildFile(Uuid().toString() + extension);
}

Result writeDryStream(std::unique_ptr<OutputStream> stream, const AudioBuffer<float>& samples, double rate)
{
    WavAudioFormat wav;
    if (!stream)
        return Result::fail("Cannot open the retained source WAV");
    std::unique_ptr<AudioFormatWriter> writer(wav.createWriterFor(stream.get(), rate,
        static_cast<unsigned>(samples.getNumChannels()), 32, {}, 0));
    if (writer == nullptr)
        return Result::fail("Cannot create the retained source WAV");
    stream.release();
    if (!writer->writeFromAudioSampleBuffer(samples, 0, samples.getNumSamples()) || !writer->flush())
        return Result::fail("Cannot write the retained source WAV");
    return Result::ok();
}

Result writeDry(const File& path, const AudioBuffer<float>& samples, double rate)
{
    return writeDryStream(path.createOutputStream(), samples, rate);
}

Result publish(const File& output, const std::function<Result(const File&)>& write)
{
    TemporaryFile staged(output);
    auto result = write(staged.getFile());
    if (result.wasOk() && !staged.overwriteTargetFileWithTemporary())
        return Result::fail("Couldn't replace " + output.getFileName());
    return result;
}

Result publishNew(const File& output, const std::function<Result(const File&)>& write)
{
    TemporaryFile staged(output);
    auto result = write(staged.getFile());
    if (result.wasOk() && ::link(staged.getFile().getFullPathName().toRawUTF8(),
                                output.getFullPathName().toRawUTF8()) != 0)
        return Result::fail("Cannot publish " + output.getFileName());
    return result;
}

Result writeOriginal(const Source& source, const File& file)
{
    if (source.captured)
        return writeDry(file, *source.captured, source.captureRate);
    AudioFormatManager formats;
    formats.registerBasicFormats();
    std::unique_ptr<AudioFormatReader> reader(formats.createReaderFor(source.file));
    if (!reader || reader->numChannels < 1 || reader->numChannels > 2)
        return Result::fail("Cannot read retained original");
    WavAudioFormat wav;
    auto stream = file.createOutputStream();
    if (!stream)
        return Result::fail("Cannot open source WAV");
    std::unique_ptr<AudioFormatWriter> writer(wav.createWriterFor(stream.get(), reader->sampleRate,
        reader->numChannels, 32, {}, 0));
    if (!writer)
        return Result::fail("Cannot create source WAV");
    stream.release();
    return writer->writeFromAudioReader(*reader, 0, reader->lengthInSamples) && writer->flush()
        ? Result::ok() : Result::fail("Cannot write source WAV");
}
}

namespace
{
File reserveArchive(const File& prefix, int slot)
{
    const auto parent = prefix.getParentDirectory();
    const auto stem = prefix.getFileName() + " - #" + String((slot + 1) % slotCount) + "-";
    int64 next = 1;
    for (const auto& file : parent.findChildFiles(File::findFiles, false))
    {
        const auto name = file.getFileName();
        if (!name.startsWith(stem))
            continue;
        const auto number = name.substring(stem.length()).upToFirstOccurrenceOf(" - ", false, false);
        if (number.isNotEmpty() && number.containsOnly("0123456789"))
        {
            const auto index = number.getLargeIntValue();
            if (index > 0 && index < std::numeric_limits<int64>::max())
                next = jmax(next, index + 1);
        }
    }
    while (next < std::numeric_limits<int64>::max())
    {
        const auto base = parent.getChildFile(stem + String(next++));
        const auto ledger = File(base.getFullPathName() + " - archive.json");
        const auto fd = ::open(ledger.getFullPathName().toRawUTF8(), O_WRONLY | O_CREAT | O_EXCL, 0600);
        if (fd >= 0)
        {
            ::close(fd);
            return base;
        }
        if (errno != EEXIST)
            return {};
    }
    return {};
}

struct ArchiveLock
{
    explicit ArchiveLock(const File& ledger)
    {
        const auto path = ledger.getSiblingFile("." + ledger.getFileName() + ".lock");
        fd = ::open(path.getFullPathName().toRawUTF8(), O_RDWR | O_CREAT, 0600);
        if (fd >= 0 && ::flock(fd, LOCK_EX | LOCK_NB) != 0)
        {
            ::close(fd);
            fd = -1;
        }
    }
    ~ArchiveLock() { if (fd >= 0) ::close(fd); }
    bool acquired() const { return fd >= 0; }
    int fd = -1;
};
}

struct LooperEngine::Version
{
    explicit Version(double rate) : audio(rate) {}
    std::shared_ptr<Source> source;
    RenderSettings settings;
    RenderAudio audio;
    uint64 generation{}, templateRevision{};
    double requested{};
    bool fast{}, restored = false;
    std::optional<int64> restoredOnset;
    enum class Admission { preparing, ready, started, discarded };
    std::atomic<Admission> admission{Admission::preparing};
    std::atomic<bool> sourceRetained{}, entrancePublished{}, finished{}, abandoned{};
    std::atomic<unsigned> exportPins{};
    std::atomic<unsigned> archiveJobs{};

    void discardBeforeEntrance()
    {
        auto expected = admission.load(std::memory_order_acquire);
        while (expected == Admission::preparing || expected == Admission::ready)
            if (admission.compare_exchange_weak(expected, Admission::discarded, std::memory_order_acq_rel))
                break;
    }
    std::atomic<int> voices{};
    std::atomic<bool> prefetchRequested{};
    std::atomic<double> firstOutput{}, completion{}, workerStarted{}, sourceReady{}, renderReady{};
    uint64 unusedSince{};
    String error;
    File archiveLoop, archivePrefix;
    bool recoveredFromSource{};
};

struct LooperEngine::ExportPin
{
    explicit ExportPin(std::shared_ptr<Version> value) : version(std::move(value))
    {
        version->exportPins.fetch_add(1, std::memory_order_relaxed);
    }

    ~ExportPin() { version->exportPins.fetch_sub(1, std::memory_order_release); }

    std::shared_ptr<Version> version;
};

struct LooperEngine::State
{
    struct Ring
    {
        explicit Ring(double rateToUse)
            : rate(rateToUse), capacity(static_cast<size_t>(std::ceil(rate * historySeconds))),
              data(std::make_unique<std::atomic<uint64>[]>(capacity)) {}
        const double rate;
        const size_t capacity;
        std::unique_ptr<std::atomic<uint64>[]> data;
        // Metadata is limited to contiguous runs, independent of callback size.
        struct Segment
        {
            std::atomic<int64> begin{}, end{};
            std::atomic<double> startTime{}, endTime{};
            std::atomic<int> channels{};
        };
        std::array<Segment, 128> segments;
        std::atomic<uint64> segmentCount{};
        std::atomic<int64> head{}, writingThrough{};
        std::atomic<int> inputBlockFrames{};
        std::atomic<unsigned> sequence{};
        bool hasInput() const { return head.load(std::memory_order_acquire) > 0; }
    };

    struct Voice
    {
        Version* version{};
        double position{};
        float envelope{};
        double step{};
        bool leaving{};
    };

    struct Slot
    {
        RenderSettings settings;
        std::shared_ptr<Version> pending;
        std::atomic<Version*> offer{}, committed{}, fallback{};
        std::atomic<uint64> generation{}, clearRequest{};
        std::atomic<bool> recovery{};
        uint64 cleared{};
        std::atomic<uint64> replaceSessionRequest{};
        uint64 replacedSession{};
        bool prepared{}, live{};
        double liveAt{};
        double archiveAt{};
        std::shared_ptr<Version> archiveEditSource;
        RenderSettings archiveEditSettings;
        double window{5};
        float levelDb{};
        std::atomic<double> fadeIn{2}, fadeOut{4};
        std::atomic<float> gain{1};
        std::array<Voice, 4> voices;
        float smoothed{1};
        std::array<std::atomic<float>, 2> meter{};

        void prepare(const RenderSettings& initial)
        {
            if (!prepared)
            {
                settings = initial;
                prepared = true;
            }
        }
    };

    class ReadAheadWorker final : private Thread
    {
    public:
        ReadAheadWorker() : Thread("Loop playback read-ahead") { startThread(7); }
        ~ReadAheadWorker() override { stopThread(-1); }

        void watch(const std::shared_ptr<Version>& version)
        {
            const std::lock_guard<std::mutex> lock(mutex);
            watched.push_back(version);
            notify();
        }

    private:
        void run() override
        {
            std::vector<std::shared_ptr<Version>> audible;
            while (!threadShouldExit())
            {
                {
                    const std::lock_guard<std::mutex> lock(mutex);
                    watched.erase(std::remove_if(watched.begin(), watched.end(), [&](const auto& entry)
                    {
                        auto version = entry.lock();
                        if (!version)
                            return true;
                        if (version->voices.load(std::memory_order_acquire) > 0
                            || version->prefetchRequested.exchange(false, std::memory_order_acq_rel))
                            audible.push_back(std::move(version));
                        return false;
                    }), watched.end());
                }
                for (const auto& version : audible)
                    version->audio.prefetch();
                audible.clear();
                wait(8);
            }
        }

        std::mutex mutex;
        std::vector<std::weak_ptr<Version>> watched;
    };

    // Hosts may request project state from a thread other than the editor's.
    mutable std::recursive_mutex control;
    std::array<Slot, slotCount> slots;
    RenderSettings defaults;
    uint64 templateRevision{};
    int selected = 0;
    std::vector<std::shared_ptr<Version>> versions;
    std::shared_ptr<Ring> ring;
    std::atomic<double> outputRate{48000};
    std::atomic<float> master{Decibels::decibelsToGain(-6.0f)};
    std::atomic<float> masterDb{-6.0f};
    float smoothMaster{Decibels::decibelsToGain(-6.0f)};
    std::atomic<bool> monitorInput{}, hosted{}, hostedMonitor{true}, installingSession{};
    std::atomic<bool> hostedShortcuts{true}, offlineRendering{};
    std::atomic<int> hostInputs{}, hostOutputs{};
    std::atomic<double> hostRate{}, lastHostedBlockEnd{};
    double hostedAnchor{};
    int64 hostedFrames{};
    float monitorGain{};
    std::array<std::atomic<float>, 2> input{}, output{};
    std::atomic<bool> stopping{};
    std::atomic<uint64> audioEpoch{};
    ThreadPool background{1}, snapshots{2}, captures{2}, exports{1}, archiveExports{1}, archiveRenders{1}, archiveSources{1};
    File archiveDestination;
    bool archiveEnabled{};
    std::atomic<bool> archiveSuspended{};
    std::atomic<unsigned> pendingArchive{};
    std::atomic<unsigned> pendingExports{};
    std::atomic<uint64> exportFailures{};
    std::atomic<bool> deviceRunning{};
    std::shared_ptr<AudioDeviceManager> devices;
    std::shared_ptr<DeviceAttempt> opening;
    std::vector<std::weak_ptr<DeviceAttempt>> attempts;
    StringArray knownOutputs;
    double openDeadline{};
    InputPreference preferredInput;
    String message, hostWarning;
    unsigned omittedSlots{};
    CriticalSection messageLock;
    ReadAheadWorker readAhead;

    void setHostWarning(unsigned omitted, unsigned missingOriginal)
    {
        StringArray warnings;
        for (int i = 0; i < slotCount; ++i)
        {
            const auto label = "Slot " + String((i + 1) % slotCount);
            if (omitted & (1u << i))
                warnings.add(label + " omitted from DAW save");
            else if (missingOriginal & (1u << i))
                warnings.add(label + " saved without original");
        }
        const ScopedLock lock(messageLock);
        hostWarning = warnings.joinIntoString(". ");
    }

    void post(String next)
    {
        const ScopedLock lock(messageLock);
        message = std::move(next);
    }
};

bool LooperEngine::SaveTicket::live() const
{
    return reservation && reservation->version->source->live && !reservation->version->source->bakedOnly;
}

LooperEngine::LooperEngine(bool automaticDevice, const String& deviceSettings,
                           bool enableInputAtLaunch, const String& preferredOutput)
    : state(std::make_unique<State>())
{
    if (automaticDevice)
        startDeviceAsync(deviceSettings, enableInputAtLaunch, preferredOutput);
    startTimerHz(30);
}

LooperEngine::~LooperEngine()
{
    stopTimer();
    flushAutosave();
    // A plugin host cannot offer the standalone's asynchronous quit dialog.
    // Give accepted archives a bounded chance to finish; surviving originals and
    // pending ledger entries can be recovered next time the archive is armed.
    const auto deadline = hostSeconds(mach_absolute_time()) + 2.0;
    while (state->pendingArchive.load(std::memory_order_acquire) > 0
           && hostSeconds(mach_absolute_time()) < deadline)
        Thread::sleep(10);
    state->stopping = true;
    if (state->devices)
        state->devices->removeAudioCallback(this);
    state->snapshots.removeAllJobs(true, -1);
    state->captures.removeAllJobs(true, -1);
    state->background.removeAllJobs(true, -1);
    state->archiveRenders.removeAllJobs(true, -1);
    state->archiveSources.removeAllJobs(true, -1);
    state->archiveExports.removeAllJobs(true, -1);
    state->exports.removeAllJobs(true, -1);
}

void LooperEngine::startDeviceAsync(const String& settings, bool enableInputAtLaunch, const String& preferredOutput)
{
    startDeviceAsyncImpl(settings, enableInputAtLaunch, preferredOutput, deviceOpenTimeout, {});
}

void LooperEngine::startDeviceAsyncImpl(const String& settings, bool enableInputAtLaunch, const String& preferredOutput,
                                       double timeoutSeconds, std::function<String()> simulatedOpen)
{
    auto& s = *state;
    if (s.devices || s.opening)
        return;
    s.attempts.erase(std::remove_if(s.attempts.begin(), s.attempts.end(),
                                  [](const auto& attempt) { return attempt.expired(); }), s.attempts.end());
    if (s.attempts.size() >= maxOutstandingDeviceOpens)
    {
        s.post("Core Audio still has several stalled opens. Restart the app to try again.");
        return;
    }

    if (auto saved = XmlDocument::parse(settings))
        s.preferredInput = InputPreference::fromXml(*saved);
    auto attempt = std::make_shared<DeviceAttempt>();
    s.opening = attempt;
    s.attempts.push_back(attempt);
    s.openDeadline = hostSeconds(mach_absolute_time()) + timeoutSeconds;
    s.post("Opening the audio device...");
    // HAL may never return. The attempt owns its manager and never captures the
    // engine. Only the current successful attempt is adopted on the UI thread.
    try
    {
        std::thread([attempt, settings, enableInputAtLaunch, preferredOutput, simulatedOpen = std::move(simulatedOpen)]
        {
            String error;
            std::shared_ptr<AudioDeviceManager> manager;
            try
            {
                manager = std::make_shared<AudioDeviceManager>();
                if (simulatedOpen)
                    error = simulatedOpen();
                else
                {
                    StringArray outputs;
                    String defaultInput;
                    for (auto* type : manager->getAvailableDeviceTypes())
                    {
                        outputs.addArray(type->getDeviceNames(false));
                        if (defaultInput.isEmpty())
                            defaultInput = type->getDeviceNames(true)[type->getDefaultDeviceIndex(true)];
                    }
                    {
                        std::lock_guard<std::mutex> lock(attempt->mutex);
                        attempt->outputs = std::move(outputs);
                    }
                    auto xml = XmlDocument::parse(settings);
                    if (xml)
                    {
                        const auto sharedName = xml->getStringAttribute("audioDeviceName");
                        if (sharedName.isNotEmpty())
                        {
                            xml->setAttribute("audioOutputDeviceName", sharedName);
                            xml->setAttribute("audioInputDeviceName", sharedName);
                            xml->removeAttribute("audioDeviceName");
                        }
                        if (!enableInputAtLaunch)
                        {
                            xml->removeAttribute("audioInputDeviceName");
                            xml->setAttribute("audioDeviceInChans", "0");
                        }
                        else if (xml->getStringAttribute("audioInputDeviceName").isEmpty())
                        {
                            const auto input = InputPreference::fromXml(*xml);
                            xml->setAttribute("audioInputDeviceName", input.name.isNotEmpty() ? input.name : defaultInput);
                            if (input.name.isEmpty() || input.useDefaultChannels)
                                xml->removeAttribute("audioDeviceInChans");
                            else
                                xml->setAttribute("audioDeviceInChans", input.channels.toString(2));
                        }
                    }
                    error = manager->initialise(enableInputAtLaunch ? 2 : 0, 2, xml.get(), true, preferredOutput);
                    if (error.isEmpty() && (!manager->getCurrentAudioDevice()
                                         || !manager->getCurrentAudioDevice()->isPlaying()))
                        error = "No audio output could be started.";
                }
            }
            catch (const std::exception& exception)
            {
                error = "Could not start audio: " + String(exception.what());
            }

            std::lock_guard<std::mutex> lock(attempt->mutex);
            attempt->error = error;
            attempt->finished = true;
            if (error.isEmpty())
                attempt->manager = std::move(manager);
        }).detach();
    }
    catch (const std::system_error& exception)
    {
        s.opening.reset();
        s.post("Could not start the audio setup worker: " + String(exception.what()));
    }
}

int LooperEngine::captureJobsForTest() const
{
    return state->snapshots.getNumJobs() + state->captures.getNumJobs();
}

bool LooperEngine::deviceReady() const { return state->devices != nullptr; }
bool LooperEngine::deviceStarting() const { return state->opening != nullptr; }
StringArray LooperEngine::startupOutputs() const { return state->knownOutputs; }
AudioDeviceManager& LooperEngine::getDeviceManager() const { return *state->devices; }

void LooperEngine::pollDeviceStartup()
{
    auto& s = *state;
    auto attempt = s.opening;
    if (!attempt)
        return;
    std::shared_ptr<AudioDeviceManager> manager;
    String error;
    bool finished;
    {
        std::lock_guard<std::mutex> lock(attempt->mutex);
        if (!attempt->outputs.isEmpty())
            s.knownOutputs = attempt->outputs;
        finished = attempt->finished;
        if (finished)
        {
            manager = std::move(attempt->manager);
            error = attempt->error;
        }
    }
    if (!finished && hostSeconds(mach_absolute_time()) < s.openDeadline)
        return;

    s.opening.reset();
    if (manager)
    {
        s.devices = std::move(manager);
        s.devices->addAudioCallback(this);
        s.post({});
    }
    else
    {
        s.post(finished ? error : "Core Audio did not respond. Choose another output in Audio setup.");
    }
}

void LooperEngine::setHostedMode() noexcept
{
    state->hosted.store(true, std::memory_order_release);
}

void LooperEngine::prepareHosted(double rate, int, int inputChannels, int outputChannels)
{
    auto& s = *state;
    const auto actualRate = std::isfinite(rate) && rate > 0.0 ? rate : 48000.0;
    s.hosted.store(true, std::memory_order_release);
    s.hostInputs.store(jlimit(0, 2, inputChannels));
    s.hostOutputs.store(jlimit(0, 2, outputChannels));
    s.hostRate.store(actualRate);
    s.outputRate.store(actualRate);
    s.lastHostedBlockEnd.store(0.0);
    s.hostedAnchor = hostSeconds(mach_absolute_time());
    s.hostedFrames = 0;
    s.monitorGain = s.hostedMonitor.load() ? 1.0f : 0.0f;
    s.smoothMaster = s.master.load();
    std::atomic_store(&s.ring, inputChannels > 0 ? std::make_shared<State::Ring>(actualRate) : nullptr);
    s.deviceRunning.store(true, std::memory_order_release);
}

void LooperEngine::setOfflineRendering(bool offline) noexcept
{
    state->offlineRendering.store(offline, std::memory_order_relaxed);
}

void LooperEngine::releaseHosted()
{
    setOfflineRendering(false);
    state->lastHostedBlockEnd.store(0.0, std::memory_order_release);
    state->hostInputs.store(0);
    state->hostOutputs.store(0);
    state->hostRate.store(0);
    audioDeviceStopped();
}

int LooperEngine::hostedInputChannels() const noexcept { return state->hostInputs.load(); }
int LooperEngine::hostedOutputChannels() const noexcept { return state->hostOutputs.load(); }
double LooperEngine::hostedSampleRate() const noexcept { return state->hostRate.load(); }
float LooperEngine::masterDecibels() const noexcept { return state->masterDb.load(); }
bool LooperEngine::hostedShortcutsEnabled() const noexcept { return state->hostedShortcuts.load(); }
void LooperEngine::setHostedShortcutsEnabled(bool enabled) noexcept { state->hostedShortcuts.store(enabled); }

double LooperEngine::hostedCaptureTime() const noexcept
{
    return state->lastHostedBlockEnd.load(std::memory_order_acquire);
}

void LooperEngine::processHosted(const float* const* input, float* const* output, int frames)
{
    auto& s = *state;
    const auto rate = s.hostRate.load(std::memory_order_relaxed);
    if (rate <= 0.0 || frames <= 0)
        return;
    s.hostedFrames += frames;
    const auto end = s.hostedAnchor + s.hostedFrames / rate;
    processAudio(input, s.hostInputs.load(std::memory_order_relaxed),
                 output, s.hostOutputs.load(std::memory_order_relaxed), frames, end, true);
    s.lastHostedBlockEnd.store(end, std::memory_order_release);
}

void LooperEngine::captureHosted(int index, double trigger)
{
    const auto boundary = trigger == 0.0 ? hostedCaptureTime() : trigger;
    if (boundary <= 0.0)
    {
        state->post("No host input history. Start the DAW audio engine to capture.");
        return;
    }
    captureAt(index, boundary, hostSeconds(mach_absolute_time()));
}

void LooperEngine::startSyntheticDevice(double rate, int channels)
{
    state->outputRate.store(rate);
    state->deviceRunning.store(true);
    if (channels > 0)
        std::atomic_store(&state->ring, std::make_shared<State::Ring>(rate));
}

void LooperEngine::pumpSyntheticInput(const AudioBuffer<float>& input, AudioBuffer<float>& output,
                                      double callbackEndUptime)
{
    processAudio(input.getArrayOfReadPointers(), input.getNumChannels(),
                 output.getArrayOfWritePointers(), output.getNumChannels(), output.getNumSamples(),
                 callbackEndUptime, false);
}

void LooperEngine::audioDeviceAboutToStart(AudioIODevice* device)
{
    auto rate = device->getCurrentSampleRate();
    state->outputRate = rate > 0 ? rate : 48000;
    auto activeInputs = device->getActiveInputChannels().countNumberOfSetBits();
    std::atomic_store(&state->ring, std::shared_ptr<State::Ring>{});
    if (activeInputs > 0)
        std::atomic_store(&state->ring, std::make_shared<State::Ring>(state->outputRate.load()));
    state->deviceRunning = true;
}

void LooperEngine::audioDeviceStopped()
{
    state->deviceRunning = false;
    state->monitorInput.store(false, std::memory_order_relaxed);
    state->monitorGain = 0.0f;
    std::atomic_store(&state->ring, std::shared_ptr<State::Ring>{});
    for (auto& meter : state->input)
        meter.store(0);
}

void LooperEngine::audioDeviceIOCallback(const float** input, int inputCount, float** output,
                                         int outputCount, int frames)
{
    processAudio(input, inputCount, output, outputCount, frames, 0.0, false);
}

void LooperEngine::processAudio(const float* const* input, int inputCount, float* const* output,
                               int outputCount, int frames, double forcedInputEnd, bool hosted)
{
    auto& s = *state;
    // Device start/stop serializes this real-time reader with changes to the ring.
    auto* ring = s.ring.get();
    std::array<float, 2> inputPeak{};
    const auto inputTimestamp = looperInputHostTime;
    const bool hasInput = ring != nullptr && input != nullptr && inputCount > 0 && input[0] != nullptr
        && (forcedInputEnd > 0 || inputTimestamp != 0);
    const bool hasRightInput = hasInput && inputCount > 1 && input[1] != nullptr;
    const auto firstFrame = hasInput ? ring->head.load(std::memory_order_relaxed) : int64{};
    if (hasInput)
    {
        ring->inputBlockFrames.store(frames, std::memory_order_relaxed);
        const auto channels = hasRightInput ? 2 : 1;
        const auto endTime = forcedInputEnd > 0 ? forcedInputEnd
                                                : hostSeconds(inputTimestamp) + frames / ring->rate;
        const auto startTime = endTime - frames / ring->rate;
        ring->sequence.fetch_add(1, std::memory_order_acq_rel);
        auto count = ring->segmentCount.load(std::memory_order_relaxed);
        auto* segment = count > 0 ? &ring->segments[(count - 1) % ring->segments.size()] : nullptr;
        if (segment == nullptr || segment->channels.load(std::memory_order_relaxed) != channels
            || std::abs(segment->endTime.load(std::memory_order_relaxed) - startTime) > 2.0 / ring->rate)
        {
            segment = &ring->segments[count % ring->segments.size()];
            segment->begin.store(firstFrame, std::memory_order_relaxed);
            segment->startTime.store(startTime, std::memory_order_relaxed);
            segment->channels.store(channels, std::memory_order_relaxed);
            ring->segmentCount.store(++count, std::memory_order_relaxed);
        }
        ring->writingThrough.store(firstFrame + frames, std::memory_order_release);
        for (int i = 0; i < frames; ++i)
        {
            auto left = input[0][i];
            auto right = hasRightInput ? input[1][i] : left;
            inputPeak[0] = jmax(inputPeak[0], std::abs(left));
            inputPeak[1] = jmax(inputPeak[1], std::abs(right));
            ring->data[static_cast<size_t>(firstFrame + i) % ring->capacity]
                .store(pack(left, right), std::memory_order_release);
        }
        segment->end.store(firstFrame + frames, std::memory_order_relaxed);
        segment->endTime.store(endTime, std::memory_order_relaxed);
        ring->head.store(firstFrame + frames, std::memory_order_release);
        ring->sequence.fetch_add(1, std::memory_order_release);
    }
    for (size_t c = 0; c < inputPeak.size(); ++c)
        s.input[c].store(inputPeak[c], std::memory_order_relaxed);

    for (int c = 0; c < outputCount; ++c)
        if (output[c] != nullptr)
            FloatVectorOperations::clear(output[c], frames);

    auto rate = s.outputRate.load(std::memory_order_relaxed);
    const auto installingSession = s.installingSession.load(std::memory_order_acquire);
    const bool offline = hosted && s.offlineRendering.load(std::memory_order_relaxed);
    auto smoothing = 1.0f - static_cast<float>(std::exp(-1.0 / (0.008 * rate)));
    for (auto& slot : s.slots)
    {
        auto stopVoice = [&](State::Voice& voice)
        {
            if (voice.version != nullptr && !voice.leaving)
            {
                voice.leaving = true;
                auto length = slot.fadeOut.load(std::memory_order_relaxed) * rate;
                voice.step = length > 0 ? -voice.envelope / length : -1.0;
            }
        };
        const auto replaceSession = slot.replaceSessionRequest.load(std::memory_order_acquire);
        if (!installingSession && replaceSession != slot.replacedSession)
        {
            slot.replacedSession = replaceSession;
            slot.committed.store(nullptr, std::memory_order_release);
            slot.fallback.store(nullptr, std::memory_order_release);
            for (auto& voice : slot.voices)
                if (voice.version != nullptr)
                {
                    voice.version->voices.fetch_sub(1, std::memory_order_release);
                    voice = {};
                }
            slot.cleared = slot.clearRequest.load(std::memory_order_acquire);
        }
        auto clear = slot.clearRequest.load(std::memory_order_acquire);
        if (!installingSession && clear != slot.cleared)
        {
            slot.cleared = clear;
            slot.committed.store(nullptr, std::memory_order_release);
            slot.fallback.store(nullptr, std::memory_order_release);
            for (auto& voice : slot.voices)
                stopVoice(voice);
        }

        auto* next = slot.offer.load(std::memory_order_acquire);
        auto* previous = slot.committed.load(std::memory_order_relaxed);
        if (!installingSession && next != nullptr && next != previous && !next->audio.failed.load(std::memory_order_relaxed))
        {
            const auto recovering = slot.recovery.load(std::memory_order_acquire);
            const bool ready = recovering || (next->generation == slot.generation.load(std::memory_order_acquire)
                && next->admission.load(std::memory_order_acquire) == Version::Admission::ready);
            if (ready && std::none_of(slot.voices.begin(), slot.voices.end(),
                                     [](const auto& voice) { return voice.version == nullptr; }))
            {
                // Keep the current loop and make room for the next entrance.
                // A constant slope avoids restarting the short fade every block.
                State::Voice* oldest = nullptr;
                for (auto& voice : slot.voices)
                    if (voice.leaving && (!oldest || voice.version->generation < oldest->version->generation))
                        oldest = &voice;
                if (oldest)
                    oldest->step = std::min(oldest->step, -1.0 / (0.005 * rate));
            }
            for (auto& voice : slot.voices)
            {
                if (voice.version != nullptr)
                    continue;
                auto expected = Version::Admission::ready;
                if (!recovering && (next->generation != slot.generation.load(std::memory_order_acquire)
                    || !next->admission.compare_exchange_strong(expected, Version::Admission::started,
                                                                 std::memory_order_acq_rel)))
                    break;
                if (recovering && !slot.recovery.exchange(false, std::memory_order_acq_rel))
                    break;
                auto& audio = next->audio;
                const auto defaultOnset = audio.earlyEntrance.load(std::memory_order_acquire) ? 0 : audio.cycleStart();
                auto onset = static_cast<double>(recovering ? audio.playhead.load() : next->restoredOnset.value_or(defaultOnset));
                if (previous != nullptr && previous->source == next->source)
                {
                    auto previousLength = static_cast<double>(previous->audio.nominalFrames);
                    auto fraction = previous->audio.playhead.load(std::memory_order_relaxed) / jmax(1.0, previousLength);
                    onset = jlimit(static_cast<double>(audio.cycleStart()),
                                   static_cast<double>(audio.nominalFrames - 1), fraction * audio.nominalFrames);
                }
                for (auto& old : slot.voices)
                    stopVoice(old);
                auto fade = slot.fadeIn.load(std::memory_order_relaxed) * rate;
                next->voices.fetch_add(1, std::memory_order_relaxed);
                voice = {next, onset, fade > 0 ? 0.0f : 1.0f, fade > 0 ? 1.0 / fade : 0.0, false};
                next->firstOutput.store(hostSeconds(mach_absolute_time()), std::memory_order_relaxed);
                slot.fallback.store(next->fast ? previous : nullptr, std::memory_order_release);
                slot.committed.store(next, std::memory_order_release);
                next->entrancePublished.store(true, std::memory_order_release);
                break;
            }
        }

        const float gain = slot.gain.load(std::memory_order_relaxed);
        std::array<float, 2> meter{};
        for (int i = 0; i < frames; ++i)
        {
            slot.smoothed += smoothing * (gain - slot.smoothed);
            float mixedLeft{}, mixedRight{};
            for (auto& voice : slot.voices)
            {
                auto* version = voice.version;
                if (version == nullptr)
                    continue;
                auto& audio = version->audio;
                auto frame = static_cast<int64>(voice.position);
                float left{}, right{};
                const auto readSample = [&](int64 position, float& l, float& r)
                {
                    if (!offline)
                        return audio.sample(position, l, r);
                    // Only a non-realtime bounce may outrun a progressive entrance.
                    // Completed cycles read directly from the pinned mapping.
                    while (position >= audio.available.load(std::memory_order_acquire)
                           && !version->finished.load(std::memory_order_acquire)
                           && !s.stopping.load(std::memory_order_acquire))
                        Thread::sleep(1);
                    return audio.offlineSample(position, l, r);
                };
                const auto hasSample = readSample(frame, left, right);
                if (hasSample)
                {
                    const auto amplitude = voice.envelope * slot.smoothed;
                    const auto increment = audio.rate / rate;
                    if (increment != 1.0)
                    {
                        auto following = frame + 1;
                        if (following >= audio.nominalFrames && audio.cycleFrames() > 0)
                            following = audio.cycleStart();
                        float nextLeft{}, nextRight{};
                        if (readSample(following, nextLeft, nextRight))
                        {
                            const auto fraction = static_cast<float>(voice.position - frame);
                            left += (nextLeft - left) * fraction;
                            right += (nextRight - right) * fraction;
                        }
                    }
                    mixedLeft += left * amplitude;
                    mixedRight += right * amplitude;
                }
                const auto cycleFrames = audio.cycleFrames();
                // A finished loop keeps its phase through a read-ahead miss.
                // An unfinished first pass still waits for unpublished audio.
                if (hasSample || cycleFrames > 0)
                {
                    voice.position += audio.rate / rate;
                    if (voice.position >= audio.nominalFrames && cycleFrames > 0)
                        voice.position = audio.cycleStart() + std::fmod(voice.position - audio.nominalFrames,
                                                                          static_cast<double>(cycleFrames));
                }
                voice.envelope = jlimit(0.0f, 1.0f, voice.envelope + static_cast<float>(voice.step));
                if ((voice.leaving && voice.envelope <= 0) || audio.failed.load(std::memory_order_relaxed))
                {
                    version->voices.fetch_sub(1, std::memory_order_release);
                    voice = {};
                }
            }
            meter[0] = jmax(meter[0], std::abs(mixedLeft));
            meter[1] = jmax(meter[1], std::abs(mixedRight));
            if (outputCount > 0 && output[0] != nullptr)
                output[0][i] += outputCount == 1 ? (mixedLeft + mixedRight) * 0.5f : mixedLeft;
            if (outputCount > 1 && output[1] != nullptr)
                output[1][i] += mixedRight;
        }
        slot.meter[0].store(meter[0], std::memory_order_relaxed);
        slot.meter[1].store(meter[1], std::memory_order_relaxed);
        for (auto& voice : slot.voices)
            if (voice.version != nullptr)
                voice.version->audio.playhead.store(static_cast<int64>(voice.position), std::memory_order_relaxed);
    }
    std::array<float, 2> peaks{};
    auto master = s.master.load(std::memory_order_relaxed);
    const auto monitorTarget = hasInput && (hosted ? s.hostedMonitor : s.monitorInput).load(std::memory_order_relaxed)
        ? (hosted ? 1.0f : Decibels::decibelsToGain(-6.0f)) : 0.0f;
    if (!hasInput)
        s.monitorGain = 0.0f;

    for (int i = 0; i < frames; ++i)
    {
        float dryLeft{}, dryRight{};
        if (monitorTarget > 0.0f || s.monitorGain > 0.00001f)
        {
            s.monitorGain += smoothing * (monitorTarget - s.monitorGain);
            if (hosted)
            {
                // DAW inputs and outputs may alias, so use the captured dry frames.
                const auto dry = unpack(ring->data[static_cast<size_t>(firstFrame + i) % ring->capacity]
                                            .load(std::memory_order_relaxed));
                dryLeft = dry[0];
                dryRight = dry[1];
            }
            else
            {
                dryLeft = input[0][i];
                dryRight = hasRightInput ? input[1][i] : dryLeft;
            }
            dryLeft *= s.monitorGain;
            dryRight *= s.monitorGain;
        }
        else
            s.monitorGain = 0.0f;
        if (outputCount == 1)
            dryLeft = 0.5f * (dryLeft + dryRight);
        const float dry[] = {dryLeft, dryRight};
        s.smoothMaster += smoothing * (master - s.smoothMaster);
        for (int c = 0; c < jmin(outputCount, 2); ++c)
            if (output[c] != nullptr)
            {
                // The plug-in's Monitor is unity dry passthrough, independent of loop Master.
                auto& sample = output[c][i];
                sample = hosted ? sample * s.smoothMaster + dry[c]
                                : (sample + dry[c]) * s.smoothMaster;
                peaks[static_cast<size_t>(c)] = jmax(peaks[static_cast<size_t>(c)], std::abs(sample));
            }
    }
    for (size_t c = 0; c < peaks.size(); ++c)
        s.output[c].store(peaks[c], std::memory_order_relaxed);
    s.audioEpoch.fetch_add(1, std::memory_order_release);
}

void LooperEngine::select(int index)
{
    const std::lock_guard<std::recursive_mutex> controlLock(state->control);
    state->selected = index;
    auto& slot = state->slots.at(static_cast<size_t>(index));
    if (!slot.prepared)
        slot.prepare(state->defaults);
    else
    {
        auto* committed = slot.committed.load(std::memory_order_acquire);
        state->defaults = committed ? committed->settings : slot.settings;
        ++state->templateRevision;
    }
}

RenderSettings LooperEngine::newSettings() const
{
    const std::lock_guard<std::recursive_mutex> lock(state->control);
    return state->defaults;
}

int LooperEngine::selectedSlot() const
{
    const std::lock_guard<std::recursive_mutex> lock(state->control);
    return state->selected;
}

void LooperEngine::edit(int index, RenderSettings settings)
{
    const std::lock_guard<std::recursive_mutex> controlLock(state->control);
    if (index < 0)
    {
        state->defaults = settings;
        ++state->templateRevision;
        return;
    }
    auto& slot = state->slots.at(static_cast<size_t>(index));
    slot.prepare(state->defaults);
    slot.settings = settings;
    if (slot.live)
        scheduleAutosaveEdit(index);
    if (slot.live && (slot.pending || slot.committed.load(std::memory_order_acquire)))
        slot.liveAt = hostSeconds(mach_absolute_time()) + 0.16;
}

void LooperEngine::setLive(int index, bool enabled)
{
    const std::lock_guard<std::recursive_mutex> controlLock(state->control);
    auto& slot = state->slots.at(static_cast<size_t>(index));
    slot.prepare(state->defaults);
    if (!enabled && slot.live)
        flushAutosaveEdit(index);
    slot.live = enabled;
    if (enabled)
        scheduleAutosaveEdit(index);
    slot.liveAt = enabled ? hostSeconds(mach_absolute_time()) : 0;
}

void LooperEngine::setWindow(int index, double seconds)
{
    const std::lock_guard<std::recursive_mutex> controlLock(state->control);
    auto& slot = state->slots.at(static_cast<size_t>(index));
    slot.prepare(state->defaults);
    slot.window = jlimit(0.1, 60.0, seconds);
}

void LooperEngine::setFades(int index, double entrance, double exit)
{
    const std::lock_guard<std::recursive_mutex> controlLock(state->control);
    auto& slot = state->slots.at(static_cast<size_t>(index));
    slot.prepare(state->defaults);
    slot.fadeIn.store(jlimit(0.0, 600.0, entrance));
    slot.fadeOut.store(jlimit(0.0, 600.0, exit));
}

void LooperEngine::setLevel(int index, float decibels)
{
    const std::lock_guard<std::recursive_mutex> controlLock(state->control);
    auto& slot = state->slots.at(static_cast<size_t>(index));
    slot.levelDb = decibels;
    slot.gain.store(Decibels::decibelsToGain(decibels, silentDb));
}

void LooperEngine::setMaster(float decibels)
{
    state->masterDb.store(decibels);
    state->master.store(Decibels::decibelsToGain(decibels, silentDb));
}

void LooperEngine::setInputMonitoring(bool enabled)
{
    (state->hosted.load(std::memory_order_relaxed) ? state->hostedMonitor : state->monitorInput)
        .store(enabled, std::memory_order_relaxed);
}

bool LooperEngine::inputMonitoring() const
{
    return (state->hosted.load(std::memory_order_relaxed) ? state->hostedMonitor : state->monitorInput)
        .load(std::memory_order_relaxed);
}

bool LooperEngine::enableInput(bool enabled)
{
    auto& devices = getDeviceManager();
    const auto previous = devices.getAudioDeviceSetup();
    auto setup = previous;
    if (enabled && setup.inputDeviceName.isEmpty())
    {
        state->preferredInput.restoreTo(setup);
        if (auto* type = devices.getCurrentDeviceTypeObject())
        {
            const auto names = type->getDeviceNames(true);
            if (!names.contains(setup.inputDeviceName))
            {
                setup.inputDeviceName = names[type->getDefaultDeviceIndex(true)];
                setup.inputChannels.clear();
                setup.useDefaultInputChannels = true;
            }
        }
        if (setup.inputDeviceName.isEmpty())
        {
            state->post("No input device is available.");
            return false;
        }
    }
    else if (!enabled)
    {
        if (setup.inputDeviceName.isNotEmpty())
            state->preferredInput = InputPreference::fromSetup(setup);
        setup.inputDeviceName.clear();
        setup.inputChannels.clear();
        setup.useDefaultInputChannels = false;
    }
    auto error = devices.setAudioDeviceSetup(setup, true);
    if (error.isNotEmpty())
    {
        const auto restore = devices.setAudioDeviceSetup(previous, true);
        if (restore.isNotEmpty())
            error += ". Could not reopen the previous audio setup: " + restore;
    }
    state->post(error);
    return error.isEmpty();
}

String LooperEngine::deviceState() const
{
    if (!deviceReady())
        return {};
    const auto& devices = getDeviceManager();
    const auto setup = devices.getAudioDeviceSetup();
    auto xml = devices.createStateXml();
    if (xml == nullptr)
    {
        xml = std::make_unique<XmlElement>("DEVICESETUP");
        xml->setAttribute("audioOutputDeviceName", setup.outputDeviceName);
        xml->setAttribute("audioInputDeviceName", setup.inputDeviceName);
        xml->setAttribute("audioDeviceRate", setup.sampleRate);
        xml->setAttribute("audioDeviceBufferSize", setup.bufferSize);
    }
    const auto remembered = setup.inputDeviceName.isNotEmpty()
        ? InputPreference::fromSetup(setup) : state->preferredInput;
    remembered.saveTo(*xml);
    return xml->toString();
}

void LooperEngine::start(int index, std::shared_ptr<Version> version,
                         std::function<Result()> prepare, bool fast, bool archive)
{
    auto& s = *state;
    auto& slot = s.slots.at(static_cast<size_t>(index));
    s.omittedSlots &= ~(1u << index);
    if (!version->restored)
        version->settings = slot.settings;
    version->templateRevision = version->restored ? 0 : s.templateRevision;
    version->fast = fast;
    if (slot.pending)
        slot.pending->discardBeforeEntrance();
    version->generation = slot.generation.fetch_add(1, std::memory_order_acq_rel) + 1;
    slot.liveAt = 0;
    slot.recovery.store(false, std::memory_order_release);
    slot.offer.store(nullptr, std::memory_order_release);
    slot.pending = version;
    std::shared_ptr<Version> phaseReference;
    auto* active = slot.committed.load(std::memory_order_acquire);
    if (active != nullptr && active->source == version->source)
        for (const auto& candidate : s.versions)
            if (candidate.get() == active)
                phaseReference = candidate;
    s.versions.push_back(version);
    s.readAhead.watch(version);
    if (archive)
        archiveVersion(index, version);
    slot.offer.store(version.get(), std::memory_order_release);
    s.post({});
    auto cancelled = [this, version]
    {
        return state->stopping.load(std::memory_order_acquire)
            || (version->exportPins.load(std::memory_order_acquire) == 0
                && (version->abandoned.load(std::memory_order_acquire)
                    || version->admission.load(std::memory_order_acquire) == Version::Admission::discarded));
    };
    auto finish = [version](const Result& result)
    {
        if (result.failed())
        {
            version->error = result.getErrorMessage();
            version->audio.failed.store(true, std::memory_order_release);
        }
        version->completion.store(hostSeconds(mach_absolute_time()), std::memory_order_relaxed);
        version->finished.store(true, std::memory_order_release);
    };
    auto renderWork = [version, phaseReference = std::move(phaseReference), fast, cancelled, finish]
    {
        if (cancelled())
        {
            finish(Result::fail("Superseded"));
            return;
        }

        if (fast)
            pthread_set_qos_class_self_np(QOS_CLASS_USER_INTERACTIVE, 0);
        auto result = render(version->settings, version->source->file, version->audio, fast, [&]
        {
            if (cancelled())
                return;
            if (phaseReference)
            {
                const auto fraction = phaseReference->audio.playhead.load(std::memory_order_relaxed)
                    / static_cast<double>(jmax<int64>(1, phaseReference->audio.nominalFrames));
                version->audio.playhead.store(static_cast<int64>(fraction * version->audio.nominalFrames));
                version->audio.prefetch();
            }
            version->renderReady.store(hostSeconds(mach_absolute_time()));
            auto expected = Version::Admission::preparing;
            version->admission.compare_exchange_strong(expected, Version::Admission::ready,
                                                       std::memory_order_release, std::memory_order_relaxed);
            if (fast)
                pthread_set_qos_class_self_np(QOS_CLASS_USER_INITIATED, 0);
        }, cancelled, version->source->captured.get(), version->source->captureRate);
        finish(result);
    };

    auto prepareWork = [this, version, prepare = std::move(prepare), renderWork = std::move(renderWork),
                        fast, cancelled, finish]() mutable
    {
        if (cancelled())
        {
            finish(Result::fail("Superseded"));
            return;
        }
        version->workerStarted.store(hostSeconds(mach_absolute_time()));
        auto result = Result::ok();
        try
        {
            result = prepare();
        }
        catch (const std::exception& exception)
        {
            result = Result::fail("Could not retain the source: " + String(exception.what()));
        }
        version->sourceReady.store(hostSeconds(mach_absolute_time()));
        if (result.failed() || cancelled())
        {
            finish(result.failed() ? result : Result::fail("Superseded"));
            return;
        }
        version->sourceRetained.store(true, std::memory_order_release);
        if (fast)
            state->captures.addJob(std::function<void()>(std::move(renderWork)));
        else
            renderWork();
    };
    // Copy the timestamped input before long stretches can occupy both render workers.
    (fast ? s.snapshots : s.background).addJob(std::function<void()>(std::move(prepareWork)));
}

void LooperEngine::capture(int index, double trigger)
{
    captureAt(index, trigger, trigger);
}

void LooperEngine::captureAt(int index, double trigger, double requested)
{
    const std::lock_guard<std::recursive_mutex> lock(state->control);
    auto ring = std::atomic_load(&state->ring);
    if (ring == nullptr || !ring->hasInput())
    {
        state->post("No input history. Use Audio setup to enable live capture.");
        return;
    }
    auto& slot = state->slots.at(static_cast<size_t>(index));
    slot.prepare(state->defaults);
    auto window = slot.window;
    auto version = std::make_shared<Version>(state->outputRate.load());
    version->requested = requested;
    version->source = std::make_shared<Source>();
    version->source->name = "Live capture " + String(index == 9 ? 0 : index + 1).paddedLeft('0', 2);
    version->source->live = true;
    auto source = version->source;
    auto prepare = [ring, trigger, window, source]
    {
        int64 segmentBegin{}, segmentEnd{}, head{};
        int channels{};
        double endTime{};
        // A trigger near the start of a device block may have to wait for
        // the entire block, plus scheduler jitter, before it reaches the ring.
        const auto blockDuration = ring->inputBlockFrames.load(std::memory_order_relaxed) / ring->rate;
        const auto deadline = hostSeconds(mach_absolute_time()) + blockDuration + 0.06;
        do
        {
            const auto sequence = ring->sequence.load(std::memory_order_acquire);
            if ((sequence & 1u) == 0)
            {
                const auto count = ring->segmentCount.load(std::memory_order_relaxed);
                const auto candidateHead = ring->head.load(std::memory_order_relaxed);
                const auto earliest = count > ring->segments.size() ? count - ring->segments.size() : 0;
                double latestTime{};
                int candidateChannels = 0;
                int64 candidateBegin{}, candidateEnd{};
                double candidateEndTime{};
                for (auto index = count; index > earliest; --index)
                {
                    const auto& segment = ring->segments[(index - 1) % ring->segments.size()];
                    if (index == count)
                        latestTime = segment.endTime.load(std::memory_order_relaxed);
                    if (segment.startTime.load(std::memory_order_relaxed) >= trigger)
                        continue;
                    candidateBegin = segment.begin.load(std::memory_order_relaxed);
                    candidateEnd = segment.end.load(std::memory_order_relaxed);
                    candidateEndTime = segment.endTime.load(std::memory_order_relaxed);
                    candidateChannels = segment.channels.load(std::memory_order_relaxed);
                    break;
                }
                if (sequence == ring->sequence.load(std::memory_order_acquire))
                {
                    head = candidateHead;
                    segmentBegin = candidateBegin;
                    segmentEnd = candidateEnd;
                    endTime = candidateEndTime;
                    channels = candidateChannels;
                    if (latestTime >= trigger)
                        break;
                }
            }
            Thread::sleep(1);
        } while (hostSeconds(mach_absolute_time()) < deadline);

        if (channels == 0 || trigger > endTime + 2.0 / ring->rate)
            return Result::fail("Input was unavailable at the capture trigger.");
        const auto oldest = jmax<int64>(segmentBegin, head - static_cast<int64>(ring->capacity));
        if (oldest >= segmentEnd)
            return Result::fail("Input history expired before it could be retained.");
        const auto end = jlimit<int64>(oldest, segmentEnd, segmentEnd
            + static_cast<int64>(std::ceil((trigger - endTime) * ring->rate)));
        const auto begin = jmax(oldest, end - static_cast<int64>(std::llround(window * ring->rate)));
        if (begin == end)
            return Result::fail("No contiguous input frames at the capture trigger.");
        AudioBuffer<float> captured(channels, static_cast<int>(end - begin));
        auto target = captured.getArrayOfWritePointers();
        for (auto i = begin; i < end; ++i)
        {
            auto pair = unpack(ring->data[static_cast<size_t>(i) % ring->capacity].load(std::memory_order_acquire));
            for (int c = 0; c < channels; ++c)
                target[c][i - begin] = pair[static_cast<size_t>(c)];
        }
        if (ring->writingThrough.load(std::memory_order_acquire) - begin > static_cast<int64>(ring->capacity))
            return Result::fail("Input history expired before it could be retained");
        if (source->retainInMemory(captured, ring->rate))
            return Result::ok();
        source->file = scratch(".wav");
        return writeDry(source->file, captured, ring->rate);
    };
    flushAutosaveEdit(index);
    start(index, std::move(version), std::move(prepare), true, true);
}

void LooperEngine::load(int index, File file)
{
    const std::lock_guard<std::recursive_mutex> controlLock(state->control);
    if (!file.existsAsFile())
    {
        state->post("The selected audio file is unavailable.");
        return;
    }
    state->slots.at(static_cast<size_t>(index)).prepare(state->defaults);
    auto version = std::make_shared<Version>(state->outputRate.load());
    version->requested = hostSeconds(mach_absolute_time());
    version->source = std::make_shared<Source>();
    version->source->name = file.getFileName();
    version->source->file = scratch(file.getFileExtension());
    auto source = version->source;
    flushAutosaveEdit(index);
    start(index, std::move(version), [file, source]
    {
        return file.copyFileTo(source->file) ? Result::ok() : Result::fail("Cannot retain the selected audio file");
    }, false, true);
}

void LooperEngine::clear(int index)
{
    const std::lock_guard<std::recursive_mutex> controlLock(state->control);
    flushAutosaveEdit(index);
    state->omittedSlots &= ~(1u << index);
    auto& slot = state->slots.at(static_cast<size_t>(index));
    if (slot.pending)
        slot.pending->discardBeforeEntrance();
    auto generation = slot.generation.fetch_add(1, std::memory_order_acq_rel) + 1;
    slot.pending.reset();
    slot.recovery.store(false, std::memory_order_release);
    slot.offer.store(nullptr, std::memory_order_release);
    slot.liveAt = 0;
    slot.clearRequest.store(generation, std::memory_order_release);
    if (!state->deviceRunning.load())
        slot.committed.store(nullptr, std::memory_order_release);
}

void LooperEngine::clearAll()
{
    const std::lock_guard<std::recursive_mutex> controlLock(state->control);
    for (int index = 0; index < slotCount; ++index)
        clear(index);
}

void LooperEngine::reprocess(int index)
{
    const std::lock_guard<std::recursive_mutex> lock(state->control);
    auto& slot = state->slots.at(static_cast<size_t>(index));
    slot.archiveAt = 0;
    slot.archiveEditSource.reset();
    reprocessImpl(index, true);
}

void LooperEngine::reprocessImpl(int index, bool archive)
{
    const std::lock_guard<std::recursive_mutex> controlLock(state->control);
    auto& slot = state->slots.at(static_cast<size_t>(index));
    auto* active = slot.committed.load(std::memory_order_acquire);
    if (active == nullptr)
        return;
    if (active->source->bakedOnly)
    {
        state->post("Reprocess requires the original audio. Load or capture a new source.");
        return;
    }
    auto version = std::make_shared<Version>(state->outputRate.load());
    version->requested = hostSeconds(mach_absolute_time());
    version->source = active->source;
    start(index, std::move(version), [] { return Result::ok(); }, false, archive);
}

LooperEngine::SaveTicket LooperEngine::pin(int index)
{
    const std::lock_guard<std::recursive_mutex> controlLock(state->control);
    SaveTicket result;
    auto& slot = state->slots.at(static_cast<size_t>(index));
    for (;;)
    {
        auto* version = slot.committed.load(std::memory_order_acquire);
        if (version == nullptr)
            break;
        auto stored = std::find_if(state->versions.begin(), state->versions.end(),
                                    [version](const auto& value) { return value.get() == version; });
        if (stored == state->versions.end() || version->abandoned.load(std::memory_order_acquire))
            break;

        auto reservation = std::make_shared<ExportPin>(*stored);
        if (slot.committed.load(std::memory_order_acquire) == version)
        {
            result.reservation = std::move(reservation);
            break;
        }
    }
    return result;
}

void LooperEngine::save(SaveTicket ticket, File destination, File dry)
{
    if (!ticket || destination == File{})
        return;
    if (destination == dry)
    {
        state->post("The loop and source require separate destinations.");
        return;
    }
    state->post("Saving " + destination.getFileName() + "...");
    queueExport([this, ticket = std::move(ticket), destination, dry]
    {
        StringArray messages, failures;
        int written = 0;
        writeExport(ticket, destination, dry, messages, failures, written);
        if (messages.size() > 0)
            state->post(messages.joinIntoString(". "));
        if (failures.size() > 0)
            state->exportFailures.fetch_add(1, std::memory_order_release);
    });
}

LooperEngine::BankSave LooperEngine::pinAll()
{
    BankSave tickets;
    for (size_t slot = 0; slot < tickets.size(); ++slot)
        tickets[slot] = pin(static_cast<int>(slot));
    return tickets;
}

void LooperEngine::saveAll(BankSave tickets, File parent)
{
    const auto occupied = std::count_if(tickets.begin(), tickets.end(), [](const auto& ticket) { return bool(ticket); });
    if (occupied == 0 || parent == File{})
        return;
    state->post("Saving all loops...");
    queueExport([this, tickets = std::move(tickets), parent]
    {
        const auto folder = parent.getChildFile("PS Longform - " + Time::getCurrentTime().formatted("%Y-%m-%d %H%M%S")
                                                + " - " + Uuid().toString().substring(0, 8));
        std::error_code error;
        if (!std::filesystem::create_directory(folder.getFullPathName().toRawUTF8(), error))
        {
            state->post("Save all could not create an export folder in " + parent.getFullPathName());
            state->exportFailures.fetch_add(1, std::memory_order_release);
            return;
        }

        StringArray messages, failures;
        int written = 0;
        for (size_t slot = 0; slot < tickets.size() && !state->stopping.load(); ++slot)
        {
            const auto& ticket = tickets[slot];
            if (!ticket)
                continue;
            const auto prefix = "Slot " + String(static_cast<int>((slot + 1) % tickets.size()));
            const auto loop = folder.getChildFile(prefix + " - loop.wav");
            const auto dry = ticket.live() ? folder.getChildFile(prefix + " - source.wav") : File{};
            writeExport(ticket, loop, dry, messages, failures, written);
        }
        if (state->stopping.load())
            return;
        auto status = "Saved " + String(written) + (written == 1 ? " WAV in " : " WAVs in ") + folder.getFileName();
        if (failures.size() > 0)
        {
            status += ". Could not save " + failures.joinIntoString(", ");
            state->exportFailures.fetch_add(1, std::memory_order_release);
        }
        state->post(status);
    });
}

void LooperEngine::queueExport(std::function<void()> job)
{
    state->pendingExports.fetch_add(1, std::memory_order_relaxed);
    state->exports.addJob(std::function<void()>([this, job = std::move(job)]
    {
        struct CompleteExport
        {
            State& state;
            ~CompleteExport() { state.pendingExports.fetch_sub(1, std::memory_order_release); }
        } completion{*state};

        if (!state->stopping.load())
            job();
    }));
}

void LooperEngine::writeExport(const SaveTicket& ticket, const File& destination, const File& dry,
                               StringArray& messages, StringArray& failures, int& written)
{
    auto& version = *ticket.reservation->version;
    while (!version.finished.load(std::memory_order_acquire) && !state->stopping.load())
        Thread::sleep(12);
    if (state->stopping.load())
        return;

    const auto report = [&](const Result& result, const File& file, const String& type)
    {
        if (result.wasOk())
        {
            ++written;
            messages.add("Saved " + file.getFileName());
        }
        else
        {
            failures.add(file.getFileName());
            messages.add(type + " not saved. " + result.getErrorMessage());
        }
    };
    report(publish(destination, [&](const File& staged) { return exportCycle(version.audio, staged); }),
           destination, "Loop");
    if (ticket.live() && dry != File{})
        report(publish(dry, [&](const File& staged)
        {
            if (version.source->captured)
                return writeDry(staged, *version.source->captured, version.source->captureRate);
            return version.source->file.copyFileTo(staged) ? Result::ok() : Result::fail("Cannot copy the dry capture");
        }), dry, "Source");
}

namespace
{
constexpr int sessionMagic = 0x534c5850; // PXLS
constexpr int sessionVersion = 4;
constexpr int partialSessionVersion = 5;
constexpr int64 sessionAudioBudget = 1024LL * 1024 * 1024 - 16 * 1024 * slotCount;
constexpr int sessionTail = 0x45584c50;
// Leave room below the signed 32-bit host ABI for hosts that wrap binary state in base64.
constexpr int64 sessionMaximum = 1024LL * 1024 * 1024;
constexpr int audioRecordNone = 0, audioRecordPending = 1, audioRecordBaked = 2;

bool enough(InputStream& stream, int64 bytes)
{
    return bytes >= 0 && bytes <= stream.getTotalLength() - stream.getPosition();
}

bool within(double value, double low, double high)
{
    return std::isfinite(value) && value >= low && value <= high;
}

bool writeSettings(OutputStream& out, const RenderSettings& settings)
{
    return out.writeDouble(settings.stretch) && out.writeDouble(settings.fft)
        && out.writeDouble(settings.filterLowHz) && out.writeDouble(settings.filterHighHz)
        && out.writeDouble(settings.manualSeamSeconds) && out.writeInt(settings.pitchCents)
        && out.writeByte(settings.autoSeam ? 4 : 0);
}

bool readSettings(InputStream& in, RenderSettings& settings, int version)
{
    if (!enough(in, sizeof(double) * 5 + sizeof(int32) + 1))
        return false;
    settings.stretch = in.readDouble();
    settings.fft = in.readDouble();
    const auto low = in.readDouble();
    const auto high = in.readDouble();
    settings.manualSeamSeconds = in.readDouble();
    const auto pitch = in.readInt();
    const auto flags = in.readByte();
    settings.autoSeam = (flags & 4) != 0;

    // v1 and v2 stored the retired harmonics fields in these positions.
    // Their cached audio is still restored verbatim.
    if (version >= 3)
    {
        settings.filterLowHz = low;
        settings.filterHighHz = high;
        settings.pitchCents = pitch;
        if (!within(low, RenderSettings::minimumFilterHz, RenderSettings::maximumFilterHz)
            || !within(high, low, RenderSettings::maximumFilterHz)
            || pitch < -RenderSettings::maximumPitchCents || pitch > RenderSettings::maximumPitchCents)
            return false;
    }
    const auto allowedFlags = version >= 3 ? 4 : 7;
    return (flags & ~allowedFlags) == 0 && within(settings.stretch, 0.1, 1024.0)
        && within(settings.fft, 0, 1) && within(settings.manualSeamSeconds, 0, 60000000.0);
}

bool writeText(OutputStream& out, const String& text)
{
    const auto bytes = text.getNumBytesAsUTF8();
    return bytes <= 4096 && out.writeInt(static_cast<int>(bytes)) && out.write(text.toRawUTF8(), bytes);
}

bool readText(InputStream& in, String& text)
{
    if (!enough(in, sizeof(int32)))
        return false;
    const auto bytes = in.readInt();
    if (bytes < 0 || bytes > 4096 || !enough(in, bytes))
        return false;
    std::array<char, 4096> buffer;
    if (bytes > 0 && in.read(buffer.data(), bytes) != bytes)
        return false;
    text = String::fromUTF8(buffer.data(), bytes);
    return static_cast<int>(text.getNumBytesAsUTF8()) == bytes;
}

bool transfer(InputStream& input, OutputStream& output, int64 size)
{
    std::array<char, 65536> buffer;
    while (size > 0)
    {
        const auto count = static_cast<int>(jmin<int64>(size, buffer.size()));
        if (input.read(buffer.data(), count) != count || !output.write(buffer.data(), static_cast<size_t>(count)))
            return false;
        size -= count;
    }
    return true;
}
}

File LooperEngine::retainedSourceForTest(int index) const
{
    const std::lock_guard<std::recursive_mutex> lock(state->control);
    auto* version = state->slots.at(static_cast<size_t>(index)).committed.load(std::memory_order_acquire);
    return version ? version->source->file : File{};
}

void LooperEngine::getHostedState(MemoryBlock& result, bool settingsOnly)
{
    getHostedStateWithBudget(result, settingsOnly, sessionAudioBudget);
}

void LooperEngine::getHostedStateWithBudget(MemoryBlock& result, bool settingsOnly, int64 audioBudget)
{
    struct SlotSnapshot
    {
        RenderSettings settings;
        double window{}, fadeIn{}, fadeOut{};
        float level{};
        bool prepared{}, live{};
        std::shared_ptr<Version> version;
        String archiveSource, archiveLoop;
    };

    std::array<SlotSnapshot, slotCount> slots;
    RenderSettings defaults;
    int selected;
    bool monitor, shortcuts;
    bool archiveEnabled = false;
    String archivePrefix;
    unsigned omitted = 0, missingOriginal = 0;
    float master;
    {
        const std::lock_guard<std::recursive_mutex> lock(state->control);
        defaults = state->defaults;
        selected = state->selected;
        monitor = state->hostedMonitor.load();
        shortcuts = hostedShortcutsEnabled();
        master = state->masterDb.load();
        if (!settingsOnly)
        {
            omitted = state->omittedSlots;
            archiveEnabled = state->archiveEnabled;
            archivePrefix = state->archiveDestination.getFullPathName();
        }
        const auto find = [&](const Version* pointer)
        {
            return std::find_if(state->versions.begin(), state->versions.end(),
                                [pointer](const auto& version) { return version.get() == pointer; });
        };
        for (size_t i = 0; i < slots.size(); ++i)
        {
            const auto& slot = state->slots[i];
            auto& snapshot = slots[i];
            snapshot = {slot.settings, slot.window, slot.fadeIn.load(), slot.fadeOut.load(),
                        slot.levelDb, slot.prepared, slot.live, {}};
            if (settingsOnly)
                continue;
            // A ready replacement is saveable even while a stopped host hasn't called processBlock.
            auto* version = slot.offer.load(std::memory_order_acquire);
            const auto admission = version ? version->admission.load(std::memory_order_acquire)
                                           : Version::Admission::discarded;
            if (admission != Version::Admission::ready && admission != Version::Admission::started)
            {
                auto* prior = slot.committed.load(std::memory_order_acquire);
                if (prior != nullptr || version == nullptr || admission != Version::Admission::preparing
                    || !version->sourceRetained.load(std::memory_order_acquire))
                    version = prior;
            }
            if (version != nullptr && version->audio.failed.load(std::memory_order_acquire))
                version = slot.fallback.load(std::memory_order_acquire);
            // Clear takes effect on the next audio block. The state represents the cleared slot already.
            if (version == nullptr || version->generation < slot.clearRequest.load(std::memory_order_acquire)
                || version->audio.failed.load(std::memory_order_acquire))
                continue;
            if (auto entry = find(version); entry != state->versions.end())
            {
                snapshot.version = *entry;
                if (version->source->archivePrefix == state->archiveDestination)
                    snapshot.archiveSource = version->source->archiveSource.getFullPathName();
                if (version->archivePrefix == state->archiveDestination)
                    snapshot.archiveLoop = version->archiveLoop.getFullPathName();
            }
        }
    }

    try
    {
        struct SourceSnapshot
        {
            MemoryBlock memory;
            std::unique_ptr<InputStream> input;
            String extension;
            int64 bytes{}, cacheBytes{};
        };
        std::array<SourceSnapshot, slotCount> sources;
        auto remaining = jlimit<int64>(0, sessionAudioBudget, audioBudget);
        bool willRerender = false;
        AudioFormatManager formats;
        formats.registerBasicFormats();

        // Reserve originals first. One unreadable or oversized source must not
        // consume the budget or prevent a later slot from being saved.
        for (size_t i = 0; i < slots.size(); ++i)
        {
            const auto& slot = slots[i];
            if (!slot.version)
                continue;
            const auto& source = *slot.version->source;
            auto& stored = sources[i];
            if (source.bakedOnly || remaining == 0)
                continue;
            if (source.captured)
            {
                // Serialize in-memory captures without relying on free temp disk space.
                auto output = std::make_unique<MemoryOutputStream>(stored.memory, false);
                if (writeDryStream(std::move(output), *source.captured, source.captureRate).failed())
                    continue;
                stored.extension = ".wav";
                stored.bytes = static_cast<int64>(stored.memory.getSize());
                stored.input = std::make_unique<MemoryInputStream>(stored.memory, false);
            }
            else
            {
                stored.bytes = source.file.getSize();
                if (stored.bytes <= 0 || stored.bytes > remaining)
                {
                    stored.bytes = 0;
                    continue;
                }
                std::unique_ptr<AudioFormatReader> reader(formats.createReaderFor(source.file));
                if (!reader || reader->lengthInSamples <= 0 || reader->numChannels < 1 || reader->numChannels > 2
                    || (source.live && !reader->usesFloatingPointData))
                {
                    stored.bytes = 0;
                    continue;
                }
                stored.extension = source.file.getFileExtension();
                stored.input = source.file.createInputStream();
            }
            if (!stored.input || stored.bytes <= 0 || stored.bytes > remaining
                || stored.input->getTotalLength() != stored.bytes)
            {
                stored.bytes = 0;
                continue;
            }
            remaining -= stored.bytes;
        }
        for (size_t i = 0; i < slots.size(); ++i)
        {
            if (!slots[i].version)
                continue;
            const auto bytes = slots[i].version->audio.committedCacheSize();
            if (bytes <= remaining)
            {
                sources[i].cacheBytes = bytes;
                remaining -= bytes;
            }
        }

        MemoryBlock staged;
        size_t encodedBytes{};
        const auto write = [&]
        {
            MemoryOutputStream out(staged, false);
            if (!out.writeInt(sessionMagic) || !out.writeInt(sessionVersion)
                || !out.writeInt(selected) || !out.writeBool(monitor) || !out.writeFloat(master)
                || !writeSettings(out, defaults))
                return false;
            for (size_t i = 0; i < slots.size(); ++i)
            {
                const auto& slot = slots[i];
                if (!writeSettings(out, slot.settings) || !out.writeDouble(slot.window)
                    || !out.writeDouble(slot.fadeIn) || !out.writeDouble(slot.fadeOut)
                    || !out.writeFloat(slot.level) || !out.writeBool(slot.prepared) || !out.writeBool(slot.live))
                    return false;
                if (!slot.version)
                {
                    if (!out.writeByte(audioRecordNone))
                        return false;
                    continue;
                }

                const auto& version = *slot.version;
                auto& stored = sources[i];
                const auto& source = *version.source;
                const auto position = out.getPosition();
                const auto writeAudio = [&]
                {
                    if (!out.writeByte(stored.cacheBytes > 0 ? audioRecordBaked : audioRecordPending)
                        || !out.writeDouble(version.audio.rate) || !writeSettings(out, version.settings)
                        || !out.writeBool(source.live) || !writeText(out, source.name)
                        || !writeText(out, stored.bytes > 0 ? stored.extension : String())
                        || !out.writeInt64(stored.bytes)
                        || (stored.bytes > 0 && !transfer(*stored.input, out, stored.bytes)))
                        return false;
                    return out.writeInt64(stored.cacheBytes)
                        && (stored.cacheBytes == 0 || version.audio.writeCommittedCache(out));
                };

                // If an open source became unreadable during the copy, discard
                // its partial bytes and retry this record with its baked cycle.
                if (stored.bytes > 0 && !writeAudio())
                {
                    if (!out.setPosition(position))
                        return false;
                    remaining += stored.bytes;
                    stored.bytes = 0;
                    const auto cache = version.audio.committedCacheSize();
                    if (stored.cacheBytes == 0 && cache <= remaining)
                    {
                        stored.cacheBytes = cache;
                        remaining -= cache;
                    }
                }
                if (stored.bytes == 0)
                {
                    if (stored.cacheBytes > 0 && writeAudio())
                    {
                        missingOriginal |= 1u << i;
                        continue;
                    }
                    if (!out.setPosition(position) || !out.writeByte(audioRecordNone))
                        return false;
                    omitted |= 1u << i;
                }
                else if (stored.cacheBytes == 0)
                    willRerender = true;
            }
            if (!out.writeBool(shortcuts) || !writeText(out, archivePrefix) || !out.writeBool(archiveEnabled))
                return false;
            for (const auto& slot : slots)
                if (!writeText(out, slot.archiveSource) || !writeText(out, slot.archiveLoop))
                    return false;
            if (omitted || missingOriginal)
            {
                const auto end = out.getPosition();
                if (!out.setPosition(sizeof(int32)) || !out.writeInt(partialSessionVersion)
                    || !out.setPosition(end) || !out.writeInt(static_cast<int>(omitted)))
                    return false;
            }
            if (!out.writeInt(sessionTail))
                return false;
            // setPosition() rewinds after a short read but retains the old high-water mark.
            encodedBytes = static_cast<size_t>(out.getPosition());
            return true;
        };
        if (write())
        {
            staged.setSize(encodedBytes);
            result.swapWith(staged);
            if (!settingsOnly)
                state->setHostWarning(omitted, missingOriginal);
            if (willRerender)
                state->post("DAW state saved. Large loops will be rendered from their retained originals on reopen.");
            return;
        }
    }
    catch (const std::exception&)
    {
        // Leave the host's previous data intact if this snapshot cannot be built.
    }
    if (!settingsOnly && audioBudget > 0)
    {
        // A host may supply a fresh, empty buffer. Preserve its controls even
        // when an unexpected allocation or stream failure prevents audio export.
        getHostedStateWithBudget(result, false, 0);
        return;
    }
    state->post("Couldn't save the DAW state.");
}

void LooperEngine::setHostedState(const void* data, int size, bool settingsOnly)
{
    restoreHostedState(data, size, settingsOnly, {});
}

void LooperEngine::restoreHostedState(const void* data, int size, bool settingsOnly, const File& sourceDirectory)
{
    struct RestoredSlot
    {
        RenderSettings settings;
        double window{}, fadeIn{}, fadeOut{};
        float level{};
        bool prepared{}, live{}, baked{};
        std::shared_ptr<Version> version;
    };
    std::array<RestoredSlot, slotCount> slots;
    RenderSettings defaults;
    int selected{};
    bool monitor = true, shortcuts = true;
    unsigned omitted = 0, missingOriginal = 0;
    bool archiveEnabled = false;
    String archivePrefix;
    float master{};
    const auto invalid = Result::fail("Invalid or unsupported PS Longform DAW state.");

    auto parse = [&]() -> Result
    {
        if (data == nullptr || size <= 0 || size > sessionMaximum)
            return invalid;
        MemoryInputStream in(data, static_cast<size_t>(size), false);
        if (!enough(in, 17) || in.readInt() != sessionMagic)
            return invalid;
        const auto versionNumber = in.readInt();
        if (versionNumber < 1 || versionNumber > partialSessionVersion)
            return invalid;
        selected = in.readInt();
        const auto monitorFlag = in.readByte();
        monitor = monitorFlag != 0;
        master = in.readFloat();
        if (!isPositiveAndBelow(selected, slotCount) || (monitorFlag != 0 && monitorFlag != 1)
            || !within(master, -144, 24) || !readSettings(in, defaults, versionNumber))
            return invalid;

        AudioFormatManager formats;
        formats.registerBasicFormats();
        for (auto& slot : slots)
        {
            if (!readSettings(in, slot.settings, versionNumber) || !enough(in, 31))
                return invalid;
            slot.window = in.readDouble();
            slot.fadeIn = in.readDouble();
            slot.fadeOut = in.readDouble();
            slot.level = in.readFloat();
            const auto preparedFlag = in.readByte();
            const auto liveFlag = in.readByte();
            slot.prepared = preparedFlag != 0;
            slot.live = liveFlag != 0;
            const auto record = in.readByte();
            if (!within(slot.window, 0.1, 60) || !within(slot.fadeIn, 0, 600) || !within(slot.fadeOut, 0, 600)
                || !within(slot.level, -144, 24) || (preparedFlag & ~1) != 0 || (liveFlag & ~1) != 0
                || record < audioRecordNone || record > audioRecordBaked)
                return invalid;
            if (record == audioRecordNone)
                continue;
            if (settingsOnly)
                return invalid;

            if (!enough(in, sizeof(double)) || !slot.prepared)
                return invalid;
            const auto rate = in.readDouble();
            if (!within(rate, 8000, 768000))
                return invalid;
            auto version = std::make_shared<Version>(rate);
            version->requested = hostSeconds(mach_absolute_time());
            version->source = std::make_shared<Source>();
            auto& source = *version->source;
            if (!readSettings(in, version->settings, versionNumber) || !enough(in, 1))
                return invalid;
            const auto sourceKind = in.readByte();
            source.live = sourceKind != 0;
            String extension;
            if ((sourceKind & ~1) != 0 || !readText(in, source.name) || !readText(in, extension)
                || !enough(in, sizeof(int64)))
                return invalid;
            const auto sourceBytes = in.readInt64();
            if (sourceBytes < 0 || sourceBytes > sessionMaximum || !enough(in, sourceBytes + sizeof(int64)))
                return invalid;
            std::unique_ptr<AudioFormatReader> reader;
            if (sourceBytes == 0)
            {
                if (versionNumber < partialSessionVersion || record != audioRecordBaked || extension.isNotEmpty())
                    return invalid;
                source.bakedOnly = true;
                missingOriginal |= 1u << (&slot - slots.data());
            }
            else
            {
                if (!extension.startsWithChar('.') || extension.length() > 16
                    || !extension.substring(1).containsOnly("abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789"))
                    return invalid;
                source.file = sourceDirectory == File{} ? scratch(extension)
                    : sourceDirectory.getChildFile(Uuid().toString() + extension);
                const auto sourceEnd = in.getPosition() + sourceBytes;
                bool retained = false;
                {
                    auto output = source.file.createOutputStream();
                    if (output && !output->failedToOpen() && transfer(in, *output, sourceBytes))
                    {
                        output->flush();
                        retained = output->getStatus().wasOk();
                    }
                }
                if (retained)
                {
                    reader.reset(formats.createReaderFor(source.file));
                    if (!reader || reader->lengthInSamples <= 0 || reader->numChannels < 1 || reader->numChannels > 2
                        || (source.live && (!extension.equalsIgnoreCase(".wav") || !reader->usesFloatingPointData)))
                        return invalid;
                }
                else
                {
                    // The saved record is bounded and its source is separate from the
                    // baked cycle. A full temp disk need not discard the whole bank.
                    if (!in.setPosition(sourceEnd))
                        return invalid;
                    source.bakedOnly = true;
                    if (record == audioRecordBaked)
                        missingOriginal |= 1u << (&slot - slots.data());
                }
            }

            const auto cacheBytes = in.readInt64();
            slot.baked = record == audioRecordBaked;
            if (slot.baked)
            {
                auto loaded = version->audio.readCommittedCache(in, cacheBytes);
                if (loaded.failed())
                    return loaded;
                version->restoredOnset = version->audio.playhead.load();
                if (reader)
                {
                    const auto sourceDuration = reader->lengthInSamples / reader->sampleRate;
                    if (std::abs(sourceDuration - version->audio.sourceDuration) > 1.0 / reader->sampleRate)
                        return invalid;
                }
            }
            else if (cacheBytes != 0)
                return invalid;
            else if (source.bakedOnly)
            {
                omitted |= 1u << (&slot - slots.data());
                continue;
            }
            version->restored = true;
            version->sourceRetained.store(true, std::memory_order_release);
            slot.version = std::move(version);
        }
        if (versionNumber >= 2)
        {
            if (!enough(in, 1))
                return invalid;
            const auto flag = in.readByte();
            if (flag != 0 && flag != 1)
                return invalid;
            shortcuts = flag != 0;
        }
        if (versionNumber >= 4)
        {
            if (!readText(in, archivePrefix) || !enough(in, 1))
                return invalid;
            const auto flag = in.readByte();
            if ((flag != 0 && flag != 1) || (flag && !File::isAbsolutePath(archivePrefix)))
                return invalid;
            archiveEnabled = flag != 0;
            for (auto& slot : slots)
            {
                String source, loop;
                if (!readText(in, source) || !readText(in, loop))
                    return invalid;
                if (!slot.version)
                    continue;
                if (File::isAbsolutePath(archivePrefix))
                {
                    const File prefix(archivePrefix);
                    const auto validPath = [&](const String& path)
                    {
                        return File::isAbsolutePath(path) && File(path).getParentDirectory() == prefix.getParentDirectory()
                            && File(path).getFileName().startsWith(prefix.getFileName() + " - #");
                    };
                    if (validPath(source))
                    {
                        slot.version->source->archivePrefix = prefix;
                        slot.version->source->archiveSource = File(source);
                    }
                    if (validPath(loop))
                    {
                        slot.version->archivePrefix = prefix;
                        slot.version->archiveLoop = File(loop);
                    }
                }
            }
        }
        if (versionNumber >= partialSessionVersion)
        {
            if (settingsOnly || !enough(in, sizeof(int32)))
                return invalid;
            const auto persisted = static_cast<unsigned>(in.readInt());
            if (persisted >= (1u << slotCount))
                return invalid;
            for (size_t i = 0; i < slots.size(); ++i)
                if ((persisted & (1u << i)) && slots[i].version)
                    return invalid;
            omitted |= persisted;
        }
        return enough(in, sizeof(int32)) && in.readInt() == sessionTail && in.isExhausted()
            ? Result::ok() : invalid;
    };

    try
    {
        auto parsed = parse();
        if (parsed.failed())
        {
            state->post(parsed.getErrorMessage());
            return;
        }
    }
    catch (const std::exception&)
    {
        state->post("Couldn't restore the DAW state.");
        return;
    }

    auto& s = *state;
    const std::lock_guard<std::recursive_mutex> lock(s.control);
    if (!settingsOnly)
        disableAutosave();
    s.versions.reserve(s.versions.size() + slotCount);
    s.installingSession.store(true, std::memory_order_release);
    struct FinishInstall
    {
        std::atomic<bool>& active;
        ~FinishInstall() { active.store(false, std::memory_order_release); }
    } finish{s.installingSession};
    if (!settingsOnly)
        s.hosted.store(true, std::memory_order_release);
    s.hostedMonitor.store(monitor);
    setHostedShortcutsEnabled(shortcuts);
    setMaster(master);
    s.defaults = defaults;
    ++s.templateRevision;
    s.selected = selected;
    for (int index = 0; index < slotCount; ++index)
    {
        const auto& incoming = slots[static_cast<size_t>(index)];
        auto& slot = s.slots[static_cast<size_t>(index)];
        clear(index);
        slot.replaceSessionRequest.fetch_add(1, std::memory_order_release);
        slot.settings = incoming.settings;
        slot.window = incoming.window;
        slot.fadeIn.store(incoming.fadeIn);
        slot.fadeOut.store(incoming.fadeOut);
        slot.prepared = incoming.prepared;
        slot.live = incoming.live;
        setLevel(index, incoming.level);
        if (!incoming.version)
            continue;
        auto version = incoming.version;
        if (!incoming.baked)
        {
            start(index, std::move(version), [] { return Result::ok(); }, false);
            continue;
        }

        version->generation = slot.generation.load(std::memory_order_acquire);
        version->workerStarted.store(version->requested);
        version->sourceReady.store(version->requested);
        version->renderReady.store(version->requested);
        version->completion.store(version->requested);
        version->finished.store(true, std::memory_order_release);
        s.versions.push_back(version);
        s.readAhead.watch(version);
        slot.pending = version;
        version->admission.store(Version::Admission::ready, std::memory_order_release);
        slot.offer.store(version.get(), std::memory_order_release);
    }
    if (!settingsOnly)
    {
        s.omittedSlots = omitted;
        s.setHostWarning(omitted, missingOriginal);
        s.archiveDestination = File::isAbsolutePath(archivePrefix) ? File(archivePrefix) : File{};
        s.archiveSuspended = false;
        if (archiveEnabled)
            enableAutosave(s.archiveDestination, false);
    }
    s.post({});
}

bool LooperEngine::hasPendingExports() const
{
    const std::lock_guard<std::recursive_mutex> lock(state->control);
    return state->pendingExports.load(std::memory_order_acquire) > 0
        || state->pendingArchive.load(std::memory_order_acquire) > 0
        || std::any_of(state->slots.begin(), state->slots.end(),
                       [](const auto& slot) { return slot.archiveAt > 0; });
}

bool LooperEngine::autosaveEnabled() const
{
    const std::lock_guard<std::recursive_mutex> lock(state->control);
    return state->archiveEnabled;
}

File LooperEngine::autosaveDestination() const
{
    const std::lock_guard<std::recursive_mutex> lock(state->control);
    return state->archiveDestination;
}

String LooperEngine::autosaveStatus() const
{
    const std::lock_guard<std::recursive_mutex> lock(state->control);
    if (state->archiveSuspended && state->archiveEnabled)
        return "Suspended — check the destination";
    if (state->pendingArchive.load() > 0)
        return state->archiveEnabled ? "Saving…" : "Finishing saves…";
    if (!state->archiveEnabled)
        return "Off";
    return "Armed";
}

void LooperEngine::enableAutosave(File prefix, bool archiveExisting)
{
    const std::lock_guard<std::recursive_mutex> lock(state->control);
    auto& s = *state;
    if (prefix == File{})
        return;
    s.archiveDestination = prefix;
    s.archiveEnabled = true;
    s.archiveSuspended = !prefix.getParentDirectory().isDirectory();
    if (s.archiveSuspended)
    {
        s.post("Autosave destination is unavailable.");
        return;
    }
    for (int i = 0; i < slotCount; ++i)
    {
        auto& slot = s.slots[static_cast<size_t>(i)];
        auto* active = slot.committed.load(std::memory_order_acquire);
        for (const auto& version : s.versions)
            if ((version.get() == active || version == slot.pending)
                && (archiveExisting || version->archivePrefix == prefix))
                archiveVersion(i, version);
    }
    recoverArchives();
}

void LooperEngine::flushAutosave()
{
    const std::lock_guard<std::recursive_mutex> lock(state->control);
    for (int i = 0; i < slotCount; ++i)
        flushAutosaveEdit(i);
}

void LooperEngine::disableAutosave()
{
    const std::lock_guard<std::recursive_mutex> lock(state->control);
    flushAutosave();
    state->archiveEnabled = false;
}

void LooperEngine::archiveVersion(int index, const std::shared_ptr<Version>& version)
{
    auto& s = *state;
    if (!s.archiveEnabled || s.archiveSuspended || !version)
        return;
    if (s.pendingArchive.load(std::memory_order_acquire) >= 256)
    {
        s.archiveSuspended = true;
        s.exportFailures.fetch_add(1, std::memory_order_release);
        s.post("Autosave queue is full. Rearm when pending exports finish.");
        return;
    }
    if (version->archivePrefix == s.archiveDestination && version->archiveLoop != File{}
        && ((version->archiveLoop.existsAsFile()
             && (version->source->bakedOnly || version->source->archiveSource.existsAsFile()))
            || version->archiveJobs.load() > 0))
        return;
    auto base = File{};
    if (version->archivePrefix == s.archiveDestination && version->archiveLoop != File{}
        && version->archiveLoop.getFileName().endsWith(" - loop.wav"))
        base = File(version->archiveLoop.getFullPathName().dropLastCharacters(11));
    const bool recovering = base != File{};
    if (!recovering)
        base = reserveArchive(s.archiveDestination, index);
    if (base == File{})
    {
        s.archiveSuspended = true;
        s.exportFailures.fetch_add(1, std::memory_order_release);
        s.post("Autosave could not reserve an output filename.");
        return;
    }
    const auto loop = File(base.getFullPathName() + " - loop.wav");
    const auto ledger = File(base.getFullPathName() + " - archive.json");
    auto reservation = std::make_shared<ArchiveLock>(ledger);
    if (!reservation->acquired())
    {
        if (!recovering)
        {
            s.archiveSuspended = true;
            s.exportFailures.fetch_add(1, std::memory_order_release);
            s.post("Autosave could not lock its archive record.");
        }
        return;
    }
    const bool loopAlreadyWritten = recovering && loop.existsAsFile();
    auto& source = *version->source;
    const auto newSource = !source.bakedOnly
        && (source.archivePrefix != s.archiveDestination || source.archiveSource == File{});
    if (newSource)
    {
        source.archivePrefix = s.archiveDestination;
        source.archiveSource = File(base.getFullPathName() + " - source.wav");
    }
    const auto dry = source.bakedOnly ? File{} : source.archiveSource;
    version->archivePrefix = s.archiveDestination;
    version->archiveLoop = loop;

    const auto record = [ledger, loop, dry, version, settings = version->settings, rate = version->audio.rate,
                         recovered = version->recoveredFromSource]
        (const String& status, const String& error)
    {
        auto* entry = new DynamicObject();
        entry->setProperty("loop", loop.getFileName());
        entry->setProperty("source", dry.getFileName());
        entry->setProperty("status", status);
        entry->setProperty("error", error);
        entry->setProperty("stretch", settings.stretch);
        entry->setProperty("fft", settings.fft);
        entry->setProperty("pitchCents", settings.pitchCents);
        entry->setProperty("lowHz", settings.filterLowHz);
        entry->setProperty("highHz", settings.filterHighHz);
        entry->setProperty("autoSeam", settings.autoSeam);
        entry->setProperty("seamSeconds", settings.manualSeamSeconds);
        entry->setProperty("renderRate", rate);
        entry->setProperty("recoveredFromSource", recovered);
        entry->setProperty("effectiveOverlapFrames", version->audio.overlapFrames.load(std::memory_order_acquire));
        return ledger.replaceWithText(JSON::toString(var(entry)));
    };
    if (!record("pending", {}))
    {
        s.archiveSuspended = true;
        s.exportFailures.fetch_add(1, std::memory_order_release);
        s.post("Autosave could not write the archive record.");
        return;
    }
    auto pin = std::make_shared<ExportPin>(version);
    struct SourceResult
    {
        Result result = Result::ok();
        std::atomic<bool> finished{};
    };
    auto original = std::make_shared<SourceResult>();
    s.pendingArchive.fetch_add(1, std::memory_order_relaxed);
    version->archiveJobs.fetch_add(1, std::memory_order_relaxed);
    s.archiveSources.addJob(std::function<void()>([this, pin, dry, original, newSource]
    {
        auto& queued = *pin->version;
        while (!queued.sourceRetained.load(std::memory_order_acquire)
               && !queued.finished.load(std::memory_order_acquire) && !state->stopping.load())
            Thread::sleep(5);
        if (dry != File{} && (newSource || !dry.existsAsFile()))
            original->result = queued.sourceRetained.load(std::memory_order_acquire)
                ? publishNew(dry, [&](const File& staged) { return writeOriginal(*queued.source, staged); })
                : Result::fail("Source was not retained");
        original->finished.store(true, std::memory_order_release);
    }));
    s.archiveExports.addJob(std::function<void()>([this, pin, loop, original, record, reservation, loopAlreadyWritten]
    {
        struct Completion
        {
            State& state;
            Version& version;
            ~Completion()
            {
                version.archiveJobs.fetch_sub(1, std::memory_order_release);
                state.pendingArchive.fetch_sub(1, std::memory_order_release);
            }
        } completion{*state, *pin->version};
        auto& queued = *pin->version;
        while (!loopAlreadyWritten && !queued.finished.load(std::memory_order_acquire) && !state->stopping.load())
            Thread::sleep(10);
        while (!original->finished.load(std::memory_order_acquire) && !state->stopping.load())
            Thread::sleep(5);
        const auto sourceResult = original->finished.load(std::memory_order_acquire)
            ? original->result : Result::fail("Source export did not complete");
        if (queued.finished.load(std::memory_order_acquire) && !queued.audio.failed.load())
            record("rendered", {});
        const auto loopResult = loopAlreadyWritten ? Result::ok()
            : state->stopping.load() || queued.audio.failed.load()
            ? Result::fail("Render did not complete")
            : publishNew(loop, [&](const File& staged) { return exportCycle(queued.audio, staged); });
        const auto error = sourceResult.getErrorMessage() + " " + loopResult.getErrorMessage();
        const auto ok = sourceResult.wasOk() && loopResult.wasOk();
        if (!record(ok ? "complete" : "failed", error.trim()) || !ok)
        {
            state->archiveSuspended = true;
            state->exportFailures.fetch_add(1, std::memory_order_release);
            state->post("Autosave: " + loop.getFileName() + " — " + error.trim());
        }
        else
            state->post("Autosaved " + loop.getFileName());
    }));
}

void LooperEngine::scheduleAutosaveEdit(int index)
{
    auto& s = *state;
    if (!s.archiveEnabled || s.archiveSuspended)
        return;
    auto& slot = s.slots.at(static_cast<size_t>(index));
    auto* active = slot.committed.load(std::memory_order_acquire);
    auto candidate = slot.pending;
    if (!candidate)
        for (const auto& version : s.versions)
            if (version.get() == active)
                candidate = version;
    if (!candidate || candidate->source->bakedOnly
        || (!slot.archiveEditSource && candidate->settings == slot.settings))
        return;
    slot.archiveEditSource = candidate;
    slot.archiveEditSettings = slot.settings;
    slot.archiveAt = hostSeconds(mach_absolute_time()) + 5.0;
}

void LooperEngine::recoverArchives()
{
    auto& s = *state;
    const auto prefix = s.archiveDestination;
    const auto parent = prefix.getParentDirectory();
    const auto stem = prefix.getFileName() + " - #";
    for (const auto& ledger : parent.findChildFiles(File::findFiles, false, "*.json"))
    {
        const auto name = ledger.getFileName();
        if (!name.startsWith(stem) || !name.endsWith(" - archive.json") || ledger.getSize() > 16384)
            continue;
        const auto digit = name.substring(stem.length(), stem.length() + 1);
        if (!digit.containsOnly("0123456789"))
            continue;
        const auto base = ledger.getFullPathName().dropLastCharacters(15);
        const auto loop = File(base + " - loop.wav");
        if (loop.existsAsFile())
            continue;
        const auto record = JSON::parse(ledger);
        const auto* entry = record.getDynamicObject();
        if (!entry || !entry->hasProperty("renderRate") || entry->getProperty("status").toString() == "complete")
            continue;
        const auto sourceName = entry->getProperty("source").toString();
        if (!sourceName.startsWith(stem) || sourceName.containsChar('/') || !sourceName.endsWith(" - source.wav"))
            continue;
        const auto source = parent.getChildFile(sourceName);
        if (!source.existsAsFile())
        {
            ArchiveLock lock(ledger);
            if (lock.acquired() && !source.existsAsFile())
            {
                record.getDynamicObject()->setProperty("status", "failed");
                record.getDynamicObject()->setProperty("error", "Original audio unavailable for recovery");
                ledger.replaceWithText(JSON::toString(record));
                s.exportFailures.fetch_add(1, std::memory_order_release);
                s.post("Autosave cannot recover " + loop.getFileName() + ": original audio unavailable.");
            }
            continue;
        }
        RenderSettings settings;
        settings.stretch = static_cast<double>(entry->getProperty("stretch"));
        settings.fft = static_cast<double>(entry->getProperty("fft"));
        settings.pitchCents = static_cast<int>(entry->getProperty("pitchCents"));
        settings.filterLowHz = static_cast<double>(entry->getProperty("lowHz"));
        settings.filterHighHz = static_cast<double>(entry->getProperty("highHz"));
        settings.autoSeam = static_cast<bool>(entry->getProperty("autoSeam"));
        settings.manualSeamSeconds = static_cast<double>(entry->getProperty("seamSeconds"));
        const auto rate = static_cast<double>(entry->getProperty("renderRate"));
        if (!within(rate, 8000, 768000) || !within(settings.stretch, 0.1, 1024.0)
            || !within(settings.fft, 0, 1) || !within(settings.filterLowHz, 20, 20000)
            || !within(settings.filterHighHz, settings.filterLowHz, 20000)
            || !within(settings.pitchCents, -2400, 2400) || !within(settings.manualSeamSeconds, 0, 60000000))
            continue;
        if (entry->hasProperty("effectiveOverlapFrames"))
        {
            const auto overlap = static_cast<int64>(entry->getProperty("effectiveOverlapFrames"));
            if (overlap >= 0)
            {
                settings.autoSeam = false;
                settings.manualSeamSeconds = overlap / rate;
            }
        }
        auto version = std::make_shared<Version>(rate);
        version->settings = settings;
        version->recoveredFromSource = true;
        version->archivePrefix = prefix;
        version->archiveLoop = loop;
        version->source = std::make_shared<Source>();
        version->source->file = source;
        version->source->ownsFile = false;
        version->source->archivePrefix = prefix;
        version->source->archiveSource = source;
        version->sourceRetained = true;
        archiveVersion((digit.getIntValue() + 9) % slotCount, version);
        if (version->exportPins.load(std::memory_order_acquire) == 0)
            continue;
        s.archiveRenders.addJob(std::function<void()>([this, version]
        {
            const auto result = render(version->settings, version->source->file, version->audio, false, [] {},
                                       [this] { return state->stopping.load(); });
            version->audio.failed.store(result.failed(), std::memory_order_release);
            version->finished.store(true, std::memory_order_release);
        }));
    }
}

void LooperEngine::flushAutosaveEdit(int index)
{
    auto& s = *state;
    auto& slot = s.slots.at(static_cast<size_t>(index));
    auto reference = std::move(slot.archiveEditSource);
    slot.archiveAt = 0;
    if (!reference || !s.archiveEnabled || s.archiveSuspended)
        return;
    const auto settings = slot.archiveEditSettings;
    auto* committed = slot.committed.load(std::memory_order_acquire);
    // Prefer the same version that will become audible, including one still rendering.
    for (auto i = s.versions.rbegin(); i != s.versions.rend(); ++i)
    {
        const auto& candidate = *i;
        if ((candidate.get() == committed || candidate == slot.pending || candidate == reference)
            && candidate->source == reference->source && candidate->settings == settings
            && !candidate->audio.failed.load() && !candidate->abandoned.load()
            && (candidate->admission.load() != Version::Admission::discarded
                || candidate->exportPins.load() > 0 || candidate->finished.load()))
        {
            archiveVersion(index, candidate);
            return;
        }
    }
    // Replacement, Clear or a mode change can precede the next live render.
    // Complete that archive independently, with no offer to the audio mixer.
    auto version = std::make_shared<Version>(s.outputRate.load());
    version->source = reference->source;
    version->settings = settings;
    auto sourcePin = std::make_shared<ExportPin>(reference);
    archiveVersion(index, version);
    if (version->archiveLoop == File{} || s.archiveSuspended)
        return;
    s.archiveRenders.addJob(std::function<void()>([this, version, sourcePin]
    {
        const auto& prior = *sourcePin->version;
        while (!prior.sourceRetained.load(std::memory_order_acquire)
               && !prior.finished.load(std::memory_order_acquire) && !state->stopping.load())
            Thread::sleep(5);
        const bool ready = prior.sourceRetained.load(std::memory_order_acquire);
        version->sourceRetained.store(ready, std::memory_order_release);
        const auto result = ready && !state->stopping.load()
            ? render(version->settings, version->source->file, version->audio, false, [] {},
                     [this] { return state->stopping.load(); }, version->source->captured.get(), version->source->captureRate)
            : Result::fail("Source was not retained");
        version->audio.failed.store(result.failed(), std::memory_order_release);
        version->finished.store(true, std::memory_order_release);
    }));
}

uint64 LooperEngine::exportFailureCount() const
{
    return state->exportFailures.load(std::memory_order_acquire);
}

LooperEngine::View LooperEngine::view(int index)
{
    const std::lock_guard<std::recursive_mutex> controlLock(state->control);
    auto& slot = state->slots.at(static_cast<size_t>(index));
    View result;
    result.settings = slot.prepared ? slot.settings : state->defaults;
    result.prepared = slot.prepared;
    result.live = slot.live;
    result.window = slot.window;
    result.fadeIn = slot.fadeIn.load();
    result.fadeOut = slot.fadeOut.load();
    result.levelDb = slot.levelDb;
    result.meter = {slot.meter[0].load(std::memory_order_relaxed), slot.meter[1].load(std::memory_order_relaxed)};
    auto* active = slot.committed.load(std::memory_order_acquire);
    result.playing = active != nullptr;
    result.busy = slot.pending != nullptr;
    result.pending = active != nullptr && active->settings != slot.settings;
    auto* show = active != nullptr ? active : slot.pending.get();
    if (show == nullptr)
        return result;
    result.name = show->source->name;
    result.captured = show->source->live;
    result.sourceAvailable = !show->source->bakedOnly;
    auto& audio = show->audio;
    auto available = audio.available.load(std::memory_order_acquire);
    if (available > 0)
    {
        result.sourceSeconds = audio.sourceDuration;
        result.nominalSeconds = audio.nominalFrames / audio.rate;
        result.progress = jlimit(0.0, 1.0, static_cast<double>(available) / audio.nominalFrames);
        result.playhead = jlimit(0.0, 1.0, static_cast<double>(audio.playhead.load()) / audio.nominalFrames);
        if (auto overlap = audio.overlapFrames.load(std::memory_order_acquire); overlap >= 0)
        {
            result.effectiveSeam = overlap / audio.rate;
            result.loopSeconds = (audio.nominalFrames - overlap) / audio.rate;
        }
        for (size_t i = 0; i < result.peaks.size(); ++i)
            result.peaks[i] = audio.peaks[i].load(std::memory_order_relaxed);
    }
    return result;
}

String LooperEngine::status() const
{
    const ScopedLock lock(state->messageLock);
    if (state->hostWarning.isEmpty())
        return state->message;
    return state->message.isEmpty() ? state->hostWarning : state->hostWarning + ". " + state->message;
}

std::array<float, 2> LooperEngine::inputMeter() const
{
    return {state->input[0].load(), state->input[1].load()};
}

std::array<float, 2> LooperEngine::outputMeter() const
{
    return {state->output[0].load(), state->output[1].load()};
}

void LooperEngine::timerCallback()
{
    const std::lock_guard<std::recursive_mutex> controlLock(state->control);
    pollDeviceStartup();
    auto& s = *state;
    auto time = hostSeconds(mach_absolute_time());
    for (size_t index = 0; index < s.slots.size(); ++index)
    {
        auto& slot = s.slots[index];
        if (slot.liveAt > 0 && slot.liveAt <= time)
        {
            slot.liveAt = 0;
            auto* active = slot.committed.load(std::memory_order_acquire);
            if (slot.pending && (!active || slot.pending.get() != active))
                slot.liveAt = time + 0.16;
            else if (active != nullptr && active->settings != slot.settings)
                reprocessImpl(static_cast<int>(index), false);
        }
        if (slot.archiveAt > 0 && slot.archiveAt <= time && slot.liveAt == 0)
            flushAutosaveEdit(static_cast<int>(index));
        auto pending = slot.pending;
        if (pending && pending->finished.load(std::memory_order_acquire))
        {
            if (pending->admission.load(std::memory_order_acquire) == Version::Admission::started
                && !pending->entrancePublished.load(std::memory_order_acquire))
                continue;
            if (pending->audio.failed.load())
            {
                slot.offer.store(nullptr, std::memory_order_release);
                auto* expected = pending.get();
                if (slot.committed.compare_exchange_strong(expected, nullptr))
                {
                    if (auto* fallback = slot.fallback.exchange(nullptr))
                    {
                        fallback->prefetchRequested.store(true, std::memory_order_release);
                        slot.offer.store(fallback, std::memory_order_release);
                        slot.recovery.store(true, std::memory_order_release);
                    }
                }
                s.post(pending->error);
                slot.pending.reset();
            }
            else if (pending->entrancePublished.load(std::memory_order_acquire))
            {
                slot.offer.store(nullptr, std::memory_order_release);
                slot.fallback.store(nullptr, std::memory_order_release);
                if (!pending->restored && static_cast<int>(index) == s.selected
                    && pending->templateRevision == s.templateRevision)
                {
                    s.defaults = pending->settings;
                    ++s.templateRevision;
                }
                auto first = (pending->firstOutput.load() - pending->requested) * 1000;
                auto total = (pending->completion.load() - pending->requested) * 1000;
                Logger::writeToLog("Slot " + String(index == 9 ? 0 : index + 1)
                    + " first output " + String(first, 1) + " ms, complete " + String(total, 1) + " ms"
                    + " (worker " + String((pending->workerStarted.load() - pending->requested) * 1000, 1)
                    + ", source " + String((pending->sourceReady.load() - pending->requested) * 1000, 1)
                    + ", playable " + String((pending->renderReady.load() - pending->requested) * 1000, 1) + " ms)");
                slot.pending.reset();
            }
        }
    }
    auto epoch = s.audioEpoch.load(std::memory_order_acquire);
    auto inUse = [&](const std::shared_ptr<Version>& version)
    {
        auto* ptr = version.get();
        for (auto& slot : s.slots)
            if (slot.pending.get() == ptr || slot.committed.load(std::memory_order_acquire) == ptr
                || slot.offer.load(std::memory_order_acquire) == ptr
                || slot.fallback.load(std::memory_order_acquire) == ptr)
                return true;
        return ptr->voices.load(std::memory_order_acquire) > 0
            || ptr->exportPins.load(std::memory_order_acquire) > 0;
    };
    for (auto& version : s.versions)
    {
        if (inUse(version))
            version->unusedSince = 0;
        else if (version->unusedSince == 0)
            version->unusedSince = epoch + 1;
        else if (epoch >= version->unusedSince + 1 || !s.deviceRunning.load(std::memory_order_acquire))
            version->abandoned.store(true, std::memory_order_release);
    }
    s.versions.erase(std::remove_if(s.versions.begin(), s.versions.end(), [&](const auto& version)
    {
        return version->abandoned.load(std::memory_order_acquire)
            && version.use_count() == 1 && !inUse(version);
    }), s.versions.end());
}
}
