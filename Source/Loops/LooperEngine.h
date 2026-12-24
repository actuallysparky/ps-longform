#pragma once

#include "Render.h"
#include <juce_audio_utils/juce_audio_utils.h>

namespace loops
{
class LooperEngine final : private juce::AudioIODeviceCallback, private juce::Timer
{
    struct Version;
    struct ExportPin;
public:
    struct View
    {
        RenderSettings settings;
        bool prepared{}, live{}, pending{}, playing{}, busy{}, captured{}, sourceAvailable{};
        juce::String name;
        double window{5}, fadeIn{2}, fadeOut{4}, sourceSeconds{}, nominalSeconds{}, loopSeconds{},
               effectiveSeam{}, progress{}, playhead{};
        float levelDb{};
        std::array<float, 160> peaks{};
        std::array<float, 2> meter{};
    };

    struct SaveTicket
    {
        explicit operator bool() const { return static_cast<bool>(reservation); }
        bool live() const;
    private:
        friend class LooperEngine;
        std::shared_ptr<ExportPin> reservation;
    };

    explicit LooperEngine(bool automaticDevice = true, const juce::String& deviceSettings = {},
                          bool enableInput = false, const juce::String& preferredOutput = {});
    // Audio host lifecycle methods are serialized by the host with its process callback.
    void setHostedMode() noexcept;
    void prepareHosted(double rate, int maximumBlockSize, int inputChannels, int outputChannels);
    void releaseHosted();
    void setOfflineRendering(bool offline) noexcept;
    void processHosted(const float* const* input, float* const* output, int frames);
    int hostedInputChannels() const noexcept;
    int hostedOutputChannels() const noexcept;
    double hostedSampleRate() const noexcept;
    float masterDecibels() const noexcept;
    bool hostedShortcutsEnabled() const noexcept;
    void setHostedShortcutsEnabled(bool enabled) noexcept;
    double hostedCaptureTime() const noexcept;
    void captureHosted(int index, double timelineEnd = 0.0);
    void getHostedState(juce::MemoryBlock&, bool settingsOnly = false);
    void setHostedState(const void*, int, bool settingsOnly = false);

    void startSyntheticDevice(double rate, int channels);
    void pumpSyntheticInput(const juce::AudioBuffer<float>&, juce::AudioBuffer<float>&, double callbackEndUptime);
    ~LooperEngine() override;
    void startDeviceAsync(const juce::String& settings, bool enableInput, const juce::String& preferredOutput);
    bool deviceReady() const;
    bool deviceStarting() const;
    juce::StringArray startupOutputs() const;
    juce::AudioDeviceManager& getDeviceManager() const;
    View view(int);
    RenderSettings newSettings() const;
    int selectedSlot() const;
    void select(int);
    void edit(int, RenderSettings);
    void setLive(int, bool);
    void setWindow(int, double);
    void setFades(int, double, double);
    void setLevel(int, float);
    void setMaster(float);
    void setInputMonitoring(bool enabled);
    bool inputMonitoring() const;
    bool enableInput(bool);
    void capture(int, double uptimeSeconds);
    void load(int, juce::File);
    void clear(int);
    void clearAll();
    void reprocess(int);
    SaveTicket pin(int);
    using BankSave = std::array<SaveTicket, 10>;
    BankSave pinAll();
    void save(SaveTicket, juce::File loop, juce::File dry);
    void saveAll(BankSave, juce::File parent);
    bool autosaveEnabled() const;
    juce::File autosaveDestination() const;
    juce::String autosaveStatus() const;
    void enableAutosave(juce::File prefix, bool archiveExisting = true);
    void disableAutosave();
    void flushAutosave();
    bool hasPendingExports() const;
    juce::uint64 exportFailureCount() const;
    juce::String status() const;
    std::array<float, 2> inputMeter() const;
    std::array<float, 2> outputMeter() const;
    juce::String deviceState() const;

private:
    void queueExport(std::function<void()>);
    void writeExport(const SaveTicket&, const juce::File& loop, const juce::File& dry,
                     juce::StringArray& messages, juce::StringArray& failures, int& written);
    friend struct EngineTestAccess;
    void startDeviceAsyncImpl(const juce::String& settings, bool enableInput, const juce::String& preferredOutput,
                              double timeoutSeconds, std::function<juce::String()> simulatedOpen);
    int captureJobsForTest() const;
    juce::File retainedSourceForTest(int index) const;
    void getHostedStateWithBudget(juce::MemoryBlock&, bool settingsOnly, juce::int64 audioBudget);
    void restoreHostedState(const void*, int, bool settingsOnly, const juce::File& sourceDirectory);
    struct State;
    std::unique_ptr<State> state;
    void start(int, std::shared_ptr<Version>, std::function<juce::Result()> prepare, bool fast, bool archive = false);
    void archiveVersion(int, const std::shared_ptr<Version>&);
    void recoverArchives();
    void scheduleAutosaveEdit(int);
    void flushAutosaveEdit(int);
    void reprocessImpl(int, bool archive);
    void captureAt(int index, double trigger, double requested);
    void processAudio(const float* const*, int, float* const*, int, int, double forcedInputEnd, bool hosted);
    void pollDeviceStartup();
    void audioDeviceAboutToStart(juce::AudioIODevice*) override;
    void audioDeviceStopped() override;
    void audioDeviceIOCallback(const float**, int, float**, int, int) override;
    void timerCallback() override;
};
}
