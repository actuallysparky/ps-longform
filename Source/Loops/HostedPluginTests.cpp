// SPDX-License-Identifier: GPL-3.0-or-later
#include <JuceHeader.h>
#include "LooperEngine.h"
#include <cmath>
#include <cstdio>
#include <stdexcept>

namespace loops
{
namespace
{
using namespace juce;
constexpr int maxBlock = 512;
constexpr double rate = 48000.0;
constexpr int sessionMagic = 0x534c5850;

void check(bool passed, const String& message)
{
    if (!passed)
        throw std::runtime_error(message.toStdString());
}

AudioProcessorParameter& parameter(AudioPluginInstance& plugin, const String& name)
{
    for (auto* candidate : plugin.getParameters())
        if (candidate->getName(64) == name)
        {
            check(candidate->isAutomatable(), name + " must be automatable");
            return *candidate;
        }
    throw std::runtime_error(("Missing host parameter " + name).toStdString());
}

String firstSlotCycleDigest(const MemoryBlock& hostState)
{
    const auto xml = AudioProcessor::getXmlFromBinary(hostState.getData(), static_cast<int>(hostState.getSize()));
    auto* component = xml != nullptr ? xml->getChildByName("IComponent") : nullptr;
    MemoryBlock state;
    check(component != nullptr && state.fromBase64Encoding(component->getAllSubText()),
          "VST3 host state must contain the component payload");
    MemoryInputStream input(state, false);
    check(input.readInt() == sessionMagic && input.readInt() == 4, "Unexpected looper state format");
    constexpr int renderSettingsBytes = 5 * sizeof(double) + sizeof(int32) + 1;
    constexpr int headerAfterVersion = sizeof(int32) + 1 + sizeof(float) + renderSettingsBytes;
    constexpr int slotBeforeKind = renderSettingsBytes + 3 * sizeof(double) + sizeof(float) + 2;
    input.skipNextBytes(headerAfterVersion + slotBeforeKind);
    if (input.readByte() != 2)
        return {};

    input.skipNextBytes(sizeof(double) + renderSettingsBytes + 1);
    input.skipNextBytes(input.readInt()); // Source display name.
    input.skipNextBytes(input.readInt()); // Source filename extension.
    input.skipNextBytes(input.readInt64()); // Embedded source file.
    const auto cacheBytes = input.readInt64();
    constexpr int cacheMetadataBytes = 3 * sizeof(int64) + sizeof(double) + 160 * sizeof(float);
    check(cacheBytes > cacheMetadataBytes && cacheBytes <= input.getNumBytesRemaining(),
          "The baked slot must contain a complete canonical PCM cycle");
    input.skipNextBytes(cacheMetadataBytes);
    auto* pcm = static_cast<const char*>(state.getData()) + input.getPosition();
    return SHA256(pcm, static_cast<size_t>(cacheBytes - cacheMetadataBytes)).toHexString();
}

class HostAudio
{
public:
    explicit HostAudio(AudioPluginInstance& instance, double sampleRate = rate)
        : plugin(instance), sampleRate(sampleRate)
    {
        plugin.setRateAndBufferSizeDetails(sampleRate, maxBlock);
        plugin.prepareToPlay(sampleRate, maxBlock);
    }

    ~HostAudio() { plugin.releaseResources(); }

    float pump(int frames = 256, bool signal = false, bool checkDry = false)
    {
        // The guard sits immediately after each channel's active range, including
        // at the maximum host block size. It must stay outside the peak measurement.
        constexpr float guard = 64.0f;
        AudioBuffer<float> audio(storage.getArrayOfWritePointers(), 2, frames);
        for (int channel = 0; channel < 2; ++channel)
        {
            storage.setSample(channel, frames, guard);
            for (int i = 0; i < frames; ++i)
                audio.setSample(channel, i, signal ? sample(channel, i) : 0.0f);
        }
        plugin.processBlock(audio, midi);
        for (int channel = 0; channel < 2; ++channel)
        {
            check(storage.getSample(channel, frames) == guard, "VST3 wrote past the requested block");
            if (checkDry)
                for (int i = 0; i < frames; ++i)
                    check(std::abs(audio.getSample(channel, i) - sample(channel, i)) < 1.0e-6f,
                          "Hosted dry signal must pass at unity with independent L/R");
        }
        cursor += frames;
        return audio.getMagnitude(0, audio.getNumSamples());
    }

    void feedHistory()
    {
        for (int i = 0; i < 300; ++i)
            pump(i % 2 == 0 ? 113 : maxBlock, true);
    }

    MemoryBlock readState()
    {
        MemoryBlock result;
        plugin.getStateInformation(result);
        return result;
    }

    MemoryBlock waitForBakedFirstSlot(const String& label)
    {
        bool audible = false;
        MemoryBlock state;
        String digest;
        int blocks = 0;
        const auto deadline = Time::getMillisecondCounterHiRes() + 20000;
        while ((!audible || digest.isEmpty()) && Time::getMillisecondCounterHiRes() < deadline)
        {
            const auto peak = pump(maxBlock);
            audible |= peak > 0.001f;
            if (++blocks % 24 == 0 && digest.isEmpty())
            {
                state = readState();
                digest = firstSlotCycleDigest(state);
            }
            MessageManager::getInstance()->runDispatchLoopUntil(5);
        }
        check(audible, label + " produced no loop output on silent track input");
        check(digest.isNotEmpty(), label + " produced no baked loop in self-contained state");
        return state;
    }

    void waitForSilence(const String& label)
    {
        for (int block = 0; block < 600; ++block)
        {
            pump(maxBlock);
            if (block % 12 == 0)
                MessageManager::getInstance()->runDispatchLoopUntil(5);
        }
        for (int block = 0; block < 20; ++block)
        {
            const auto peak = pump(maxBlock);
            check(peak < 1.0e-6f, label + " (peak " + String(peak, 8) + ")");
        }
    }

private:
    float sample(int channel, int index) const
    {
        const auto frequency = channel == 0 ? 179.0 : 313.0;
        return static_cast<float>(0.16 * std::sin(MathConstants<double>::twoPi * frequency
                                                 * (cursor + index) / sampleRate));
    }

    AudioPluginInstance& plugin;
    double sampleRate;
    AudioBuffer<float> storage{2, maxBlock + 1};
    MidiBuffer midi;
    int64 cursor{};
};

void pulse(AudioProcessorParameter& action, HostAudio& audio)
{
    action.beginChangeGesture();
    action.setValueNotifyingHost(1.0f);
    audio.pump();
    MessageManager::getInstance()->runDispatchLoopUntil(10);
    action.setValueNotifyingHost(0.0f);
    action.endChangeGesture();
    audio.pump();
}

void offlineBounce(AudioPluginInstance& plugin,
                   const std::function<void(AudioPluginInstance&, const MemoryBlock&)>& installEngineState)
{
    LooperEngine source(false);
    source.prepareHosted(rate, maxBlock, 2, 2);
    source.setInputMonitoring(false);
    source.setMaster(0);
    source.setFades(0, 0, 0);
    source.setWindow(0, 1);
    RenderSettings settings;
    settings.fft = 0.3;
    settings.stretch = 8;
    settings.autoSeam = false;
    settings.manualSeamSeconds = 0;
    source.edit(0, settings);
    AudioBuffer<float> block(2, maxBlock);
    const auto pump = [&](LooperEngine& engine)
    {
        engine.processHosted(block.getArrayOfReadPointers(), block.getArrayOfWritePointers(), maxBlock);
    };
    for (int frame = 0; frame < rate; frame += maxBlock)
    {
        for (int channel = 0; channel < 2; ++channel)
            for (int i = 0; i < maxBlock; ++i)
                block.setSample(channel, i, 0.1f * std::sin(0.02f * (channel + 1) * (frame + i)));
        pump(source);
    }
    source.captureHosted(0);
    const auto deadline = Time::getMillisecondCounterHiRes() + 15000;
    while ((!source.view(0).playing || source.view(0).busy) && Time::getMillisecondCounterHiRes() < deadline)
    {
        block.clear();
        pump(source);
        MessageManager::getInstance()->runDispatchLoopUntil(5);
    }
    const auto view = source.view(0);
    check(view.playing && !view.busy && view.loopSeconds == 8, "Prepare a cycle longer than the read-ahead cache");
    const auto start = std::llround(view.playhead * view.nominalSeconds * rate);
    MemoryBlock saved;
    source.getHostedState(saved);
    TemporaryFile reference(String(".wav"));
    source.save(source.pin(0), reference.getFile(), {});
    while (source.hasPendingExports() && Time::getMillisecondCounterHiRes() < deadline)
        Thread::sleep(5);
    check(!source.hasPendingExports(), "Finish the offline bounce reference export");
    AudioFormatManager formats;
    formats.registerBasicFormats();
    std::unique_ptr<AudioFormatReader> reader(formats.createReaderFor(reference.getFile()));
    check(reader && reader->lengthInSamples == 8 * rate, "Read the complete exported reference cycle");
    const auto frames = static_cast<int>(reader->lengthInSamples);
    AudioBuffer<float> canonical(2, frames);
    check(reader->read(canonical.getArrayOfWritePointers(), 2, 0, frames), "Decode the reference cycle");

    const auto compare = [&](const std::function<void()>& process, const String& label)
    {
        // No pacing, message dispatch or sleeps. Cross the wrap twice and
        // outrun the background reader by more than a full cache.
        for (int frame = 0; frame < frames * 2; frame += maxBlock)
        {
            block.clear();
            process();
            for (int channel = 0; channel < 2; ++channel)
                for (int i = 0; i < maxBlock; ++i)
                    if (block.getSample(channel, i) != canonical.getSample(channel, (start + frame + i) % frames))
                        throw std::runtime_error((label + " differs from the canonical WAV at frame "
                                                 + String(frame + i)).toStdString());
        }
    };
    LooperEngine restored(false);
    restored.setHostedState(saved.getData(), static_cast<int>(saved.getSize()));
    restored.prepareHosted(rate, maxBlock, 2, 2);
    restored.setOfflineRendering(true);
    compare([&] { pump(restored); }, "Offline engine");

    installEngineState(plugin, saved);
    plugin.setNonRealtime(true);
    HostAudio audio(plugin);
    MidiBuffer midi;
    compare([&] { plugin.processBlock(block, midi); }, "Offline VST3");
    std::puts("PASS unpaced engine and VST3 offline bounce matches two complete stereo WAV cycles sample for sample");
}
}

int runHostedPluginTests(const juce::File& bundle)
{
    try
    {
        check(bundle.isDirectory(), "Missing VST3 bundle " + bundle.getFullPathName());
        AudioPluginFormatManager manager;
        auto* vst3 = new VST3PluginFormat;
        manager.addFormat(vst3);
        OwnedArray<PluginDescription> types;
        vst3->findAllTypesForFile(types, bundle.getFullPathName());
        check(types.size() == 1 && types[0]->name == "PS Longform" && !types[0]->isInstrument,
              "Bundle must scan as one PS Longform audio effect");

        const auto instantiate = [&](double sampleRate)
        {
            String error;
            auto instance = manager.createPluginInstance(*types[0], sampleRate, maxBlock, error);
            check(instance != nullptr, "VST3 instantiation failed " + error);
            check(instance->getTotalNumInputChannels() == 2 && instance->getTotalNumOutputChannels() == 2,
                  "Hosted audio effect must have a stereo track input and output");
            return instance;
        };

        const auto installEngineState = [](AudioPluginInstance& plugin, const MemoryBlock& state)
        {
            MemoryBlock hostState;
            plugin.getStateInformation(hostState);
            auto xml = AudioProcessor::getXmlFromBinary(hostState.getData(), static_cast<int>(hostState.getSize()));
            auto* component = xml != nullptr ? xml->getChildByName("IComponent") : nullptr;
            check(component != nullptr, "VST3 state includes IComponent");
            component->deleteAllChildElements();
            component->addTextElement(state.toBase64Encoding());
            AudioProcessor::copyXmlToBinary(*xml, hostState);
            plugin.setStateInformation(hostState.getData(), static_cast<int>(hostState.getSize()));
        };

        MemoryBlock saved;
        {
            auto plugin = instantiate(rate);
            // Remembered user controls may disable monitoring. Exercise fresh defaults
            // explicitly without modifying the user's settings file.
            LooperEngine defaults(false);
            defaults.setHostedMode();
            MemoryBlock fresh;
            defaults.getHostedState(fresh);
            installEngineState(*plugin, fresh);
            check(plugin->hasEditor(), "The VST3 should provide its own editor");
            std::unique_ptr<AudioProcessorEditor> editor(plugin->createEditorIfNeeded());
            check(editor != nullptr && editor->getWidth() > 0 && editor->getHeight() > 0,
                  "The hosted mixer editor must be constructible");
            for (int slot = 0; slot < 10; ++slot)
            {
                parameter(*plugin, "Capture " + String(slot));
                parameter(*plugin, "Clear " + String(slot));
            }

            HostAudio audio(*plugin);
            check(audio.pump(maxBlock) == 0.0f, "Empty VST3 must be silent for a full block of silent input");
            audio.pump(113, true, true);
            audio.pump(maxBlock, true, true);
            audio.feedHistory();
            auto& capture = parameter(*plugin, "Capture 1");
            capture.setValueNotifyingHost(1.0f);
            saved = audio.waitForBakedFirstSlot("Mapped Capture 1");
            capture.setValueNotifyingHost(0.0f);
            audio.pump();
            saved = audio.readState();

            pulse(parameter(*plugin, "Clear 1"), audio);
            audio.waitForSilence("Mapped Clear 1 must stop the addressed loop after its fade");
            check(audio.readState().getSize() < saved.getSize(), "Cleared slot must be absent from host state");

            audio.feedHistory();
            capture.setValueNotifyingHost(1.0f);
            audio.waitForBakedFirstSlot("Rearmed Capture 1");
            capture.setValueNotifyingHost(0.0f);
            pulse(parameter(*plugin, "Clear All"), audio);
            audio.waitForSilence("Mapped Clear All must empty the bank");
        }

        {
            constexpr auto otherRate = 44100.0;
            auto reopened = instantiate(otherRate);
            reopened->setStateInformation(saved.getData(), static_cast<int>(saved.getSize()));
            HostAudio audio(*reopened, otherRate);
            const auto nextState = audio.waitForBakedFirstSlot("Reopened Set state at 44.1 kHz");
            check(firstSlotCycleDigest(nextState) == firstSlotCycleDigest(saved),
                  "Set restore must preserve every canonical cycle sample at a different host rate");
            pulse(parameter(*reopened, "Clear 1"), audio);
            check(firstSlotCycleDigest(audio.readState()).isEmpty(), "Mapped Clear 1 must remove the restored slot from saved state");
            audio.waitForSilence("Restored loop must retain its original address");
        }

        {
            struct TemporaryArchive
            {
                File folder = File(SystemStats::getEnvironmentVariable("TMPDIR", "/tmp"))
                                  .getNonexistentChildFile("PS Longform hosted autosave", "");
                ~TemporaryArchive() { folder.deleteRecursively(); }
            } archive;
            check(archive.folder.createDirectory().wasOk(), "Create isolated hosted Autosave test directory");
            const auto prefix = archive.folder.getChildFile("host session");
            const auto file = [&](int index, const String& kind)
            {
                return archive.folder.getChildFile("host session - #1-" + String(index) + " - " + kind + ".wav");
            };
            const auto waitForArchive = [&](HostAudio& audio, int index)
            {
                const auto deadline = Time::getMillisecondCounterHiRes() + 20000;
                while ((!file(index, "source").existsAsFile() || !file(index, "loop").existsAsFile())
                       && Time::getMillisecondCounterHiRes() < deadline)
                {
                    audio.pump(maxBlock);
                    MessageManager::getInstance()->runDispatchLoopUntil(5);
                }
                check(file(index, "source").existsAsFile() && file(index, "loop").existsAsFile(),
                      "Mapped capture must archive both WAVs with the plugin editor closed");
            };

            // Generate the same processor state that a user creates by engaging Autosave in the editor.
            // Use the actual engine serializer so the host roundtrip exercises the deployed state format.
            MemoryBlock processorSettings;
            {
                LooperEngine settings(false);
                settings.setHostedMode();
                auto controls = settings.newSettings();
                controls.fft = 0.3;
                controls.stretch = 2;
                settings.edit(-1, controls);
                settings.setWindow(0, 0.1);
                settings.enableAutosave(prefix, false);
                settings.getHostedState(processorSettings);
            }
            MemoryBlock archivedSet;
            {
                auto plugin = instantiate(rate);
                // The VST3 host wraps the processor's opaque state in the IComponent element.
                installEngineState(*plugin, processorSettings);
                HostAudio audio(*plugin);
                {
                    std::unique_ptr<AudioProcessorEditor> editor(plugin->createEditorIfNeeded());
                    check(editor != nullptr, "Open the editor with Autosave already armed");
                }
                audio.feedHistory();
                pulse(parameter(*plugin, "Capture 1"), audio);
                audio.waitForBakedFirstSlot("Mapped capture with armed Autosave after editor closes");
                waitForArchive(audio, 1);
                archivedSet = audio.readState();
            }
            {
                auto plugin = instantiate(rate);
                plugin->setStateInformation(archivedSet.getData(), static_cast<int>(archivedSet.getSize()));
                HostAudio audio(*plugin);
                audio.waitForBakedFirstSlot("Restored active archive and original layer");
                check(!file(2, "source").existsAsFile() && !file(2, "loop").existsAsFile(),
                      "Restoring an already archived layer does not append files");
                audio.feedHistory();
                pulse(parameter(*plugin, "Capture 1"), audio);
                waitForArchive(audio, 2);
            }
            std::puts("PASS hosted Autosave survives editor closure, mapped Capture and Live Set restore");
        }

        auto offline = instantiate(rate);
        offlineBounce(*offline, installEngineState);
        std::puts("PASS VST3 scan, stereo track-chain input/output, editor construction, mappable actions, and portable host-state reopen");
        return 0;
    }
    catch (const std::exception& failure)
    {
        std::fprintf(stderr, "FAIL VST3 host test: %s\n", failure.what());
        return 1;
    }
}
}
