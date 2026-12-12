// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <juce_audio_devices/juce_audio_devices.h>

namespace loops
{
struct InputPreference
{
    juce::String name;
    juce::BigInteger channels;
    bool useDefaultChannels = true;

    static InputPreference fromSetup(const juce::AudioDeviceManager::AudioDeviceSetup& setup)
    {
        return {setup.inputDeviceName, setup.inputChannels, setup.useDefaultInputChannels};
    }

    static InputPreference fromXml(const juce::XmlElement& xml)
    {
        InputPreference result;
        if (xml.hasAttribute("loopsLastInputDevice"))
        {
            result.name = xml.getStringAttribute("loopsLastInputDevice");
            result.channels.parseString(xml.getStringAttribute("loopsLastInputChannels"), 2);
            result.useDefaultChannels = xml.getBoolAttribute("loopsLastInputUsesDefaults", true);
            return result;
        }
        result.name = xml.getStringAttribute("audioInputDeviceName", xml.getStringAttribute("audioDeviceName"));
        result.channels.parseString(xml.getStringAttribute("audioDeviceInChans"), 2);
        result.useDefaultChannels = !xml.hasAttribute("audioDeviceInChans");
        return result;
    }

    void saveTo(juce::XmlElement& xml) const
    {
        xml.setAttribute("loopsLastInputDevice", name);
        xml.setAttribute("loopsLastInputChannels", channels.toString(2));
        xml.setAttribute("loopsLastInputUsesDefaults", useDefaultChannels);
    }

    void restoreTo(juce::AudioDeviceManager::AudioDeviceSetup& setup) const
    {
        setup.inputDeviceName = name;
        setup.inputChannels = channels;
        setup.useDefaultInputChannels = useDefaultChannels;
    }
};
}
