// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <juce_gui_basics/juce_gui_basics.h>

#include <functional>
#include <memory>


namespace loops
{
class LooperEngine;

struct HostedLooperActions
{
    std::function<void(int)> capture;
    std::function<void(int)> clear;
    std::function<void()> clearAll;
};

// The host processor owns the engine and keeps it alive for the editor.
std::unique_ptr<juce::Component> createHostedLooperPanel(LooperEngine&, HostedLooperActions);
}
