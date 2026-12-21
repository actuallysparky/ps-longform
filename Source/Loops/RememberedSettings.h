// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include "LooperEngine.h"

namespace loops
{
// Shared by editors of one product. JUCE coalesces writes to disk during slider drags.
class RememberedSettings
{
public:
    RememberedSettings() : preferences(options()) {}
    explicit RememberedSettings(const juce::File& file) : preferences(file, options()) {}

    bool enabled() const { return preferences.containsKey(snapshotKey); }

    bool setEnabled(bool remember, LooperEngine& engine)
    {
        if (remember)
            capture(engine);
        else
            preferences.removeValue(snapshotKey);
        return flush() && enabled() == remember;
    }

    void settingsChanged(LooperEngine& engine)
    {
        if (enabled())
            capture(engine);
    }

    void restore(LooperEngine& engine) const
    {
        juce::MemoryBlock snapshot;
        if (snapshot.fromBase64Encoding(preferences.getValue(snapshotKey)) && snapshot.getSize() > 0)
            engine.setHostedState(snapshot.getData(), static_cast<int>(snapshot.getSize()), true);
    }

    bool flush() { return preferences.saveIfNeeded(); }

private:
    static juce::PropertiesFile::Options options()
    {
        juce::PropertiesFile::Options result;
        // Existing storage keys preserve remembered controls across the product rename.
#if defined(PAULXSTRETCH_LOOPS_HOSTED)
        result.applicationName = "PaulXStretch Loops VST3 Controls";
#else
        result.applicationName = "PaulXStretch Loops Controls";
#endif
        result.filenameSuffix = ".settings";
        result.osxLibrarySubFolder = "Application Support";
        result.millisecondsBeforeSaving = 350;
        return result;
    }

    void capture(LooperEngine& engine)
    {
        juce::MemoryBlock snapshot;
        engine.getHostedState(snapshot, true);
        if (snapshot.getSize() > 0)
            preferences.setValue(snapshotKey, snapshot.toBase64Encoding());
    }

    static constexpr auto snapshotKey = "controls";
    juce::PropertiesFile preferences;
};
}
