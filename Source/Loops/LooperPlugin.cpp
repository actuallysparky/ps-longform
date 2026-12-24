// SPDX-License-Identifier: GPL-3.0-or-later
#include "HostedLooperPanel.h"
#include "LooperEngine.h"
#include "RememberedSettings.h"

#include <limits>

namespace loops
{
namespace
{
constexpr int slotCount = 10;
constexpr int clearAllParameter = slotCount * 2;
constexpr int parameterCount = clearAllParameter + 1;
constexpr double ticksPerSecond = 1.0e9;
constexpr juce::uint64 commandBits = 2;
constexpr juce::uint64 commandMask = (1 << commandBits) - 1;
enum class Command : juce::uint64 { capture = 1, clear = 2 };

class LooperPlugin final : public juce::AudioProcessor, private juce::AudioProcessorParameter::Listener, private juce::Timer
{
public:
    LooperPlugin()
        : AudioProcessor(BusesProperties()
              .withInput("Input", juce::AudioChannelSet::stereo(), true)
              .withOutput("Output", juce::AudioChannelSet::stereo(), true))
    {
        engine.setHostedMode();
        remembered->restore(engine);
        for (int index = 0; index < slotCount; ++index)
        {
            const auto digit = juce::String((index + 1) % 10);
            installAction(index, "capture" + digit, "Capture " + digit);
        }
        for (int index = 0; index < slotCount; ++index)
        {
            const auto digit = juce::String((index + 1) % 10);
            installAction(index + slotCount, "clear" + digit, "Clear " + digit);
        }
        installAction(clearAllParameter, "clearAll", "Clear All");
        startTimerHz(120);
    }

    ~LooperPlugin() override
    {
        stopTimer();
        for (auto* action : actions)
            action->removeListener(this);
    }

    const juce::String getName() const override { return "PS Longform"; }
    double getTailLengthSeconds() const override { return std::numeric_limits<double>::infinity(); }
    bool acceptsMidi() const override { return false; }
    bool producesMidi() const override { return false; }
    bool isMidiEffect() const override { return false; }
    int getNumPrograms() override { return 1; }
    int getCurrentProgram() override { return 0; }
    void setCurrentProgram(int) override {}
    const juce::String getProgramName(int) override { return {}; }
    void changeProgramName(int, const juce::String&) override {}
    bool hasEditor() const override { return true; }

    bool isBusesLayoutSupported(const BusesLayout& configuration) const override
    {
        const auto input = configuration.getMainInputChannelSet();
        const auto output = configuration.getMainOutputChannelSet();
        return input == output && (input == juce::AudioChannelSet::mono()
                                || input == juce::AudioChannelSet::stereo());
    }

    void prepareToPlay(double sampleRate, int maximumBlockSize) override
    {
        discardCommands();
        engine.prepareHosted(sampleRate, maximumBlockSize, getTotalNumInputChannels(), getTotalNumOutputChannels());
    }

    void releaseResources() override
    {
        engine.releaseHosted();
        discardCommands();
    }

    void processBlock(juce::AudioBuffer<float>& audio, juce::MidiBuffer&) override
    {
        juce::ScopedNoDenormals avoidDenormals;
        engine.setOfflineRendering(isNonRealtime());
        engine.processHosted(audio.getArrayOfReadPointers(), audio.getArrayOfWritePointers(), audio.getNumSamples());
    }

    void getStateInformation(juce::MemoryBlock& output) override
    {
        if (juce::MessageManager::getInstance()->isThisTheMessageThread())
            dispatchCommands();
        engine.getHostedState(output);
    }

    void setStateInformation(const void* data, int size) override
    {
        discardCommands();
        engine.setHostedState(data, size);
    }

    juce::AudioProcessorEditor* createEditor() override
    {
        class Editor final : public juce::AudioProcessorEditor
        {
        public:
            Editor(LooperPlugin& owner, std::unique_ptr<juce::Component> content)
                : AudioProcessorEditor(owner), panel(std::move(content))
            {
                addAndMakeVisible(*panel);
                setResizable(true, true);
                setResizeLimits(900, 640, 2000, 1400);
                setSize(1150, 760);
            }

            void resized() override { panel->setBounds(getLocalBounds()); }

        private:
            std::unique_ptr<juce::Component> panel;
        };

        HostedLooperActions controls{
            [this](int slot) { pulse(slot); },
            [this](int slot) { pulse(slot + slotCount); },
            [this] { pulse(clearAllParameter); }};
        return new Editor(*this, createHostedLooperPanel(engine, std::move(controls)));
    }

private:
    void installAction(int index, const juce::String& id, const juce::String& name)
    {
        auto* action = new juce::AudioParameterBool(id, name, false);
        addParameter(action);
        action->addListener(this);
        actions[static_cast<size_t>(index)] = action;
    }

    void pulse(int index)
    {
        const auto hasInputHistory = index >= slotCount || engine.hostedCaptureTime() > 0.0;
        auto& action = *actions.at(static_cast<size_t>(index));
        action.beginChangeGesture();
        if (action.get())
            action.setValueNotifyingHost(0.0f);
        action.setValueNotifyingHost(1.0f);
        action.setValueNotifyingHost(0.0f);
        action.endChangeGesture();
        dispatchCommands();
        if (!hasInputHistory && engine.hostedCaptureTime() <= 0.0)
            engine.captureHosted(index);
    }

    void parameterValueChanged(int index, float value) override
    {
        if (index < 0 || index >= parameterCount)
            return;

        const auto isDown = value >= 0.5f;
        const auto wasDown = down[static_cast<size_t>(index)].exchange(isDown, std::memory_order_relaxed);
        if (!isDown || wasDown)
            return;

        if (index < slotCount)
        {
            const auto time = engine.hostedCaptureTime();
            if (time > 0)
            {
                // Round toward the preceding frame and pack the time with its command.
                // One atomic per slot keeps the newest action without involving the UI.
                const auto timestamp = static_cast<juce::uint64>(time * ticksPerSecond);
                enqueue(index, (timestamp << commandBits) | static_cast<juce::uint64>(Command::capture));
            }
        }
        else if (index == clearAllParameter)
        {
            for (int slot = 0; slot < slotCount; ++slot)
                enqueue(slot, static_cast<juce::uint64>(Command::clear));
        }
        else
        {
            enqueue(index - slotCount, static_cast<juce::uint64>(Command::clear));
        }
    }

    void parameterGestureChanged(int, bool) override {}

    void enqueue(int slot, juce::uint64 command) noexcept
    {
        pending[static_cast<size_t>(slot)].store(command, std::memory_order_release);
    }

    void discardCommands() noexcept
    {
        for (auto& command : pending)
            command.store(0, std::memory_order_release);
    }

    void timerCallback() override { dispatchCommands(); }

    void dispatchCommands()
    {
        for (int slot = 0; slot < slotCount; ++slot)
        {
            const auto message = pending[static_cast<size_t>(slot)].exchange(0, std::memory_order_acquire);
            switch (static_cast<Command>(message & commandMask))
            {
                case Command::capture:
                    engine.captureHosted(slot, static_cast<double>(message >> commandBits) / ticksPerSecond);
                    break;
                case Command::clear:
                    engine.clear(slot);
                    break;
                default:
                    break;
            }
        }
    }

    LooperEngine engine{false};
    juce::SharedResourcePointer<RememberedSettings> remembered;
    std::array<juce::AudioParameterBool*, parameterCount> actions{};
    std::array<std::atomic<bool>, parameterCount> down{};
    std::array<std::atomic<juce::uint64>, slotCount> pending{};
};
}
}

juce::AudioProcessor* JUCE_CALLTYPE createPluginFilter()
{
    return new loops::LooperPlugin;
}
