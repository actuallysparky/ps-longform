// SPDX-License-Identifier: GPLv3-or-later WITH Appstore-exception
#import <AppKit/AppKit.h>

#include "HostedLooperPanel.h"
#include "LooperEngine.h"
#include "PerformanceShortcuts.h"
#include "RememberedSettings.h"
#include <LoopsArtwork.h>
#include <algorithm>
#include <array>
#include <cmath>
#include <cstdlib>
#include <utility>

namespace loops
{
using namespace juce;
#if ! defined(PAULXSTRETCH_LOOPS_HOSTED)
int runLooperTests();
int runHostedPluginTests(const juce::File&);
#endif

namespace
{
const Colour background { 0xff182225 };
const Colour sidebar { 0xff151f22 };
const Colour panel { 0xff202d30 };
const Colour well { 0xff111d20 };
const Colour outline { 0xff35464a };
const Colour ink { 0xffedf4ee };
const Colour subtle { 0xffa5b7b6 };
const Colour mint { 0xffa9dec9 };
const Colour coral { 0xffffb098 };

String slotNumber (int index) { return String ((index + 1) % 10); }
String levelLabel (double db)
{
    return db <= -72 ? String::fromUTF8 ("−∞ dB") : (db > 0 ? "+" : "") + String (db, 1) + " dB";
}

String timeLabel (double seconds)
{
    auto hundredths = std::llround (seconds * 100);
    auto secondsWithinMinute = hundredths % 6000;
    return String (hundredths / 6000) + ":" + String (secondsWithinMinute / 100).paddedLeft ('0', 2)
         + "." + String (secondsWithinMinute % 100).paddedLeft ('0', 2);
}

bool parseNumber (String text, double& result)
{
    auto bytes = text.trim().toStdString();
    char* end = nullptr;
    result = std::strtod (bytes.c_str(), &end);
    return end != bytes.c_str() && *end == 0 && std::isfinite (result);
}

bool parseTime (String text, double& result)
{
    if (! text.containsChar (':'))
        return parseNumber (text, result);

    double minutes = 0, seconds = 0;
    if (! parseNumber (text.upToFirstOccurrenceOf (":", false, false), minutes)
        || ! parseNumber (text.fromFirstOccurrenceOf (":", false, false), seconds)
        || minutes < 0 || std::floor (minutes) != minutes || seconds < 0 || seconds >= 60)
        return false;

    result = 60 * minutes + seconds;
    return std::isfinite (result);
}

void drawTextFit (Graphics& g, String value, Rectangle<int> area, Colour colour = ink,
           float size = 14, Justification alignment = Justification::centredLeft, bool bold = false)
{
    g.setColour (colour);
    g.setFont (Font (size, bold ? Font::bold : Font::plain));
    g.drawFittedText (value, area, alignment, 1);
}

void label (Label& control, String name, bool canEdit = false)
{
    control.setTitle (name);
    control.setColour (Label::textColourId, ink);
    control.setJustificationType (canEdit ? Justification::centred : Justification::centredLeft);
    if (canEdit)
    {
        control.setEditable (true, true, false);
        control.setColour (Label::backgroundColourId, well);
        control.setColour (Label::outlineColourId, outline);
        control.setColour (Label::outlineWhenEditingColourId, mint);
        control.setColour (TextEditor::backgroundColourId, well);
        control.setColour (TextEditor::textColourId, ink);
        control.setColour (TextEditor::highlightColourId, outline);
    }
}

class LoopsLookAndFeel : public LookAndFeel_V4
{
public:
    LoopsLookAndFeel()
    {
        setColour (ResizableWindow::backgroundColourId, background);
        setColour (TextButton::buttonColourId, panel);
        setColour (TextButton::buttonOnColourId, mint);
        setColour (TextButton::textColourOffId, ink);
        setColour (TextButton::textColourOnId, well);
        setColour (Slider::trackColourId, mint);
        setColour (Slider::backgroundColourId, outline);
        setColour (Slider::thumbColourId, ink);
        setColour (ToggleButton::textColourId, ink);
        setColour (ToggleButton::tickColourId, mint);
        setColour (ToggleButton::tickDisabledColourId, outline);
    }

    void drawLinearSlider (Graphics& g, int x, int y, int width, int height, float pos,
                           float min, float max, Slider::SliderStyle style, Slider& slider) override
    {
        if (style == Slider::LinearVertical)
        {
            const auto mid = x + width / 2.0f;
            const auto bottom = y + height;
            const auto tint = slider.findColour (Slider::trackColourId);
            g.setColour (outline.brighter (0.30f));
            g.fillRoundedRectangle (mid - 1.6f, float (y), 3.2f, float (height), 1.6f);
            g.setColour (tint.withAlpha (0.55f));
            g.fillRoundedRectangle (mid - 1.6f, pos, 3.2f, jmax (0.0f, bottom - pos), 1.6f);
            g.setColour (slider.findColour (Slider::thumbColourId));
            g.fillRoundedRectangle (mid - 10.0f, pos - 3.5f, 20.0f, 7.0f, 3.5f);
            if (slider.hasKeyboardFocus (true))
            {
                g.setColour (mint);
                g.drawRoundedRectangle (mid - 12.5f, pos - 6.0f, 25.0f, 12.0f, 5.0f, 1.0f);
            }
            return;
        }

        if (style != Slider::LinearHorizontal)
            return LookAndFeel_V4::drawLinearSlider (g, x, y, width, height, pos, min, max, style, slider);

        auto mid = y + height / 2.0f;
        g.setColour (outline);
        g.fillRoundedRectangle (float (x), mid - 1.5f, float (width), 3, 1.5f);
        g.setColour (slider.findColour (Slider::trackColourId).withMultipliedAlpha (slider.isEnabled() ? 1.f : 0.45f));
        g.fillRoundedRectangle (float (x), mid - 1.5f, jmax (0.f, pos - x), 3, 1.5f);
        g.setColour (slider.findColour (Slider::thumbColourId).withMultipliedAlpha (slider.isEnabled() ? 1.f : 0.45f));
        g.fillEllipse (pos - 5, mid - 5, 10, 10);
        if (slider.hasKeyboardFocus (true))
        {
            g.setColour (mint);
            g.drawRoundedRectangle (float (x), mid - 8, float (width), 16, 4, 1);
        }
    }
};

class Field : public juce::Component
{
public:
    Field (String title, double low, double high, double step, double skew,
           std::function<String (double)> display = {}, bool hasSlider = true)
        : format (std::move (display)), withSlider (hasSlider)
    {
        label (caption, title);
        caption.setText (title, dontSendNotification);
        caption.setColour (Label::textColourId, subtle);
        addAndMakeVisible (caption);
        label (entry, title, true);
        addAndMakeVisible (entry);

        dial.setTitle (title);
        dial.setSliderStyle (Slider::LinearHorizontal);
        dial.setTextBoxStyle (Slider::NoTextBox, false, 0, 0);
        dial.setRange (low, high, step);
        dial.setSkewFactor (skew);
        if (hasSlider)
            addAndMakeVisible (dial);

        dial.onValueChange = [this]
        {
            updateText();
            if (onChange)
                onChange (dial.getValue());
        };
        entry.onEditorShow = [this]
        {
            if (auto* edit = entry.getCurrentTextEditor())
            {
                edit->setText (editable (dial.getValue()), false);
                edit->selectAll();
            }
        };
        entry.onTextChange = [this]
        {
            double number = 0;
            if ((read ? read (entry.getText(), number) : parseNumber (entry.getText(), number))
                && number >= dial.getMinimum() && number <= dial.getMaximum())
                dial.setValue (number, sendNotificationSync);
            updateText();
        };
    }

    void set (double value)
    {
        if (! dial.isMouseButtonDown() && ! entry.isBeingEdited())
        {
            dial.setValue (value, dontSendNotification);
            updateText();
        }
    }
    double value() const { return dial.getValue(); }

    void resized() override
    {
        auto bounds = getLocalBounds();
        auto row = bounds.removeFromTop (withSlider ? jmin (32, getHeight()) : getHeight());
        entry.setBounds (row.removeFromRight (jmin (100, getWidth() / 2)).reduced (1, 2));
        caption.setBounds (row);
        if (withSlider)
            dial.setBounds (bounds);
    }

    std::function<void (double)> onChange;
    std::function<bool (String, double&)> read;
    std::function<String (double)> editable = [] (double v) { return String (v, 3); };
    Slider dial;

private:
    void updateText()
    {
        if (! entry.isBeingEdited())
            entry.setText (format ? format (dial.getValue()) : String (dial.getValue(), 2), dontSendNotification);
    }
    std::function<String (double)> format;
    bool withSlider;
    Label caption, entry;
};

enum class SlotAction { capture, load, save, clear };

class SlotActionButton : public Button
{
public:
    SlotActionButton (String name, SlotAction choice) : Button (name), action (choice)
    {
        setWantsKeyboardFocus (true);
    }

    void paintButton (Graphics& g, bool over, bool down) override
    {
        auto bounds = getLocalBounds().toFloat().reduced (0.5f);
        const auto colour = isEnabled() ? ink : subtle.withAlpha (0.42f);
        g.setColour (down ? outline : over ? panel.brighter (0.18f) : panel.withAlpha (isEnabled() ? 0.92f : 0.42f));
        g.fillRoundedRectangle (bounds, 4);
        g.setColour (hasKeyboardFocus (true) ? mint : outline);
        g.drawRoundedRectangle (bounds, 4, 1);

        const auto x = bounds.getCentreX();
        const auto y = bounds.getCentreY();
        Path icon;
        g.setColour (colour);
        switch (action)
        {
            case SlotAction::capture:
                g.drawEllipse (x - 5, y - 5, 10, 10, 1.2f);
                g.fillEllipse (x - 1.6f, y - 1.6f, 3.2f, 3.2f);
                return;
            case SlotAction::load:
                icon.startNewSubPath (x - 5.4f, y + 4.0f);
                icon.lineTo (x - 5.4f, y - 4.3f);
                icon.lineTo (x - 1.3f, y - 4.3f);
                icon.lineTo (x, y - 2.6f);
                icon.lineTo (x + 5.4f, y - 2.6f);
                icon.lineTo (x + 5.4f, y + 4.0f);
                icon.closeSubPath();
                break;
            case SlotAction::save:
                icon.startNewSubPath (x, y - 5.3f);
                icon.lineTo (x, y + 1.4f);
                icon.startNewSubPath (x - 2.9f, y - 1.4f);
                icon.lineTo (x, y + 1.4f);
                icon.lineTo (x + 2.9f, y - 1.4f);
                icon.startNewSubPath (x - 5.0f, y + 1.6f);
                icon.lineTo (x - 5.0f, y + 4.9f);
                icon.lineTo (x + 5.0f, y + 4.9f);
                icon.lineTo (x + 5.0f, y + 1.6f);
                break;
            case SlotAction::clear:
                icon.startNewSubPath (x - 5.3f, y - 3.1f);
                icon.lineTo (x + 5.3f, y - 3.1f);
                icon.startNewSubPath (x - 2.2f, y - 5.2f);
                icon.lineTo (x + 2.2f, y - 5.2f);
                icon.startNewSubPath (x - 3.8f, y - 1.7f);
                icon.lineTo (x - 3.1f, y + 4.7f);
                icon.lineTo (x + 3.1f, y + 4.7f);
                icon.lineTo (x + 3.8f, y - 1.7f);
                break;
        }
        g.strokePath (icon, PathStrokeType (1.2f, PathStrokeType::curved, PathStrokeType::rounded));
    }

private:
    SlotAction action;
};

class SlotHeader : public Button
{
public:
    SlotHeader() : Button ("Slot") { setWantsKeyboardFocus (true); }

    void set (int index, const String& source, bool active, bool isPlaying, bool isBusy)
    {
        number = slotNumber (index);
        name = source;
        selected = active;
        playing = isPlaying;
        busy = isBusy;
        auto title = "Edit slot " + number + ": " + name;
        if (getTitle() != title)
        {
            setTitle (title);
            setTooltip (title);
        }
    }

    void paintButton (Graphics& g, bool over, bool down) override
    {
        auto area = getLocalBounds();
        auto id = area.removeFromLeft (22).reduced (1, 2).toFloat();
        g.setColour (down || over ? panel.brighter (0.22f) : selected ? coral.withAlpha (0.10f) : panel);
        g.fillRoundedRectangle (id, 4);
        g.setColour (hasKeyboardFocus (true) ? mint : selected ? coral.withAlpha (0.70f) : outline.brighter (0.34f));
        g.drawRoundedRectangle (id.reduced (0.5f), 4, 1);
        drawTextFit (g, number, id.toNearestInt(), selected ? coral : ink, 13, Justification::centred, true);
        area.removeFromLeft (4);
        if (playing || busy)
        {
            auto indicator = area.removeFromRight (8).toFloat();
            g.setColour (selected ? coral : mint);
            if (playing)
            {
                g.fillRoundedRectangle (indicator.getX(), indicator.getCentreY() - 2.5f, 1.2f, 5, 0.6f);
                g.fillRoundedRectangle (indicator.getX() + 3, indicator.getCentreY() - 5, 1.2f, 10, 0.6f);
                g.fillRoundedRectangle (indicator.getX() + 6, indicator.getCentreY() - 3.5f, 1.2f, 7, 0.6f);
            }
            else
                g.fillEllipse (indicator.getCentreX() - 2, indicator.getCentreY() - 2, 4, 4);
            area.removeFromRight (3);
        }
        drawTextFit (g, name, area, playing || busy || selected ? ink : subtle, 11);
    }

private:
    String number, name;
    bool selected = false, playing = false, busy = false;
};

class SlotStrip : public juce::Component
{
public:
    SlotStrip()
    {
        addAndMakeVisible (select);
        level.setSliderStyle (Slider::LinearVertical);
        level.setTextBoxStyle (Slider::NoTextBox, false, 0, 0);
        level.setNormalisableRange (NormalisableRange<double> (-72.0, 6.0,
            [] (double, double, double position)
            {
                constexpr auto lower = 1.0 / 6.0;
                return position < lower ? jmap (position, 0.0, lower, -72.0, -24.0)
                                        : jmap (position, lower, 1.0, -24.0, 6.0);
            },
            [] (double, double, double dbValue)
            {
                constexpr auto lower = 1.0 / 6.0;
                return dbValue < -24.0 ? jmap (dbValue, -72.0, -24.0, 0.0, lower)
                                       : jmap (dbValue, -24.0, 6.0, lower, 1.0);
            },
            [] (double min, double max, double dbValue)
            {
                return jlimit (min, max, std::round (dbValue * 10.0) / 10.0);
            }));
        level.setDoubleClickReturnValue (true, 0);
        addAndMakeVisible (level);

        label (db, "Level");
        db.setJustificationType (Justification::centred);
        addAndMakeVisible (db);
        for (auto* button : actions())
            addAndMakeVisible (button);
        capture.setTriggeredOnMouseDown (true);
    }

    void bind (int index)
    {
        auto suffix = " slot " + slotNumber (index);
        level.setTitle ("Level for" + suffix);
        level.setTooltip ("Level for" + suffix + ". Double-click to set 0 dB.");
        db.setTitle ("Level for" + suffix);
        for (auto* button : actions())
        {
            auto name = button->getName() + suffix;
            button->setTitle (name);
            button->setTooltip (name);
        }
    }

    void set (int index, const String& title, bool active, const LooperEngine::View& view)
    {
        selected = active;
        peaks = view.meter;
        select.set (index, title, active, view.playing, view.busy);
        if (! level.isMouseButtonDown())
            level.setValue (view.levelDb, dontSendNotification);
        db.setText (levelLabel (level.getValue()), dontSendNotification);

        auto colour = selected ? coral : view.playing ? mint : subtle;
        level.setColour (Slider::trackColourId, colour);
        level.setColour (Slider::thumbColourId, colour);
        save.setEnabled (view.playing);
        clear.setEnabled (view.playing || view.busy);
        repaint();
    }

    void mouseUp (const MouseEvent& event) override
    {
        if (! event.mouseWasDraggedSinceMouseDown())
            select.triggerClick();
    }

    void paint (Graphics& g) override
    {
        auto bounds = getLocalBounds().toFloat().reduced (0.5f);
        g.setColour (selected ? Colour (0xff353532) : background);
        g.fillRoundedRectangle (bounds, 8);
        g.setColour (selected ? coral.withAlpha (0.8f) : outline);
        g.drawRoundedRectangle (bounds, 8, selected ? 1.4f : 1.0f);

        auto ticksX = level.getRight() + 1;
        for (const auto value : { 6, 0, -6, -12, -18, -24, -72 })
        {
            auto y = level.getY() + int (std::lround (level.getPositionOfValue (value)));
            g.setColour (outline.brighter (0.40f));
            g.drawHorizontalLine (y, float (ticksX), float (ticksX + 4));
            auto mark = value == -72 ? String::fromUTF8 ("−∞") : value > 0 ? "+" + String (value) : String (value);
            drawTextFit (g, mark, { ticksX + 6, y - 6, getWidth() - ticksX - 7, 12 }, subtle, 9);
        }

        auto trackTop = level.getY() + int (std::lround (level.getPositionOfValue (6)));
        auto trackBottom = level.getY() + int (std::lround (level.getPositionOfValue (-72)));
        auto meterTop = trackTop + (trackBottom - trackTop) / 4;
        constexpr int ticks = 14;
        for (int channel = 0; channel < 2; ++channel)
        {
            auto dbValue = Decibels::gainToDecibels (peaks[size_t (channel)], -60.0f);
            auto bars = jlimit (0, ticks, int (std::ceil ((dbValue + 60.0f) * ticks / 60.0f)));
            auto x = level.getX() - 5 - 6 * (1 - channel);
            for (int tick = 0; tick < ticks; ++tick)
            {
                auto y = trackBottom - (tick + 1) * (trackBottom - meterTop) / ticks;
                auto nextY = trackBottom - tick * (trackBottom - meterTop) / ticks;
                g.setColour (bars > tick ? (dbValue > 0 && tick > 11 ? coral : mint) : outline.withAlpha (0.56f));
                g.fillRect (x, y, 4, jmax (1, nextY - y - 1));
            }
        }
    }

    void resized() override
    {
        auto area = getLocalBounds().reduced (6, 5);
        select.setBounds (area.removeFromTop (24));
        auto row = area.removeFromBottom (24);
        auto buttons = actions();
        for (int i = 0; i < int (buttons.size()); ++i)
            buttons[size_t (i)]->setBounds (row.removeFromLeft (row.getWidth() / (int (buttons.size()) - i)).reduced (1, 1));
        db.setBounds (area.removeFromBottom (24));
        area.removeFromTop (3);
        area.removeFromLeft (jlimit (13, 29, area.getWidth() / 4));
        level.setBounds (area.removeFromLeft (jlimit (23, 34, area.getWidth() / 2)).reduced (0, 1));
    }

    SlotHeader select;
    Slider level;
    SlotActionButton capture { "Capture", SlotAction::capture }, load { "Load", SlotAction::load },
                     save { "Save", SlotAction::save }, clear { "Clear", SlotAction::clear };

private:
    std::array<SlotActionButton*, 4> actions() { return { &capture, &load, &save, &clear }; }

    Label db;
    bool selected = false;
    std::array<float, 2> peaks{};
};

double eventTime()
{
    if (auto* event = [NSApp currentEvent])
    {
        if (event.type == NSEventTypeLeftMouseDown || event.type == NSEventTypeLeftMouseUp
            || event.type == NSEventTypeKeyDown || event.type == NSEventTypeKeyUp)
            return event.timestamp;
    }
    return [NSProcessInfo processInfo].systemUptime;
}
} // namespace

#if ! defined(PAULXSTRETCH_LOOPS_HOSTED)
static int testHostedEditorShortcuts();
#endif

class LoopsPanel : public juce::Component, private Timer
{
public:
    explicit LoopsPanel (PropertiesFile& preferences)
        : LoopsPanel (&preferences, std::make_unique<LooperEngine> (false), nullptr, {})
    {
    }

    LoopsPanel (LooperEngine& externalEngine, HostedLooperActions actions)
        : LoopsPanel (nullptr, {}, &externalEngine, std::move (actions))
    {
    }

private:
    LoopsPanel (PropertiesFile* preferences, std::unique_ptr<LooperEngine> owned,
                LooperEngine* externalEngine, HostedLooperActions actions)
        : prefs (preferences), standaloneEngine (std::move (owned)),
          engine (standaloneEngine != nullptr ? *standaloneEngine : *externalEngine),
          hostedActions (std::move (actions))
    {
        setLookAndFeel (&look);
        setTitle ("PS Longform");
        for (int i = 0; i < int (rows.size()); ++i)
        {
            auto& row = rows[size_t (i)];
            row.bind (i);
            row.select.onClick = [this, i] { selectSlot (i); };
            row.level.onValueChange = [this, i]
            {
                engine.setLevel (i, float (rows[size_t (i)].level.getValue()));
                rememberChanges();
            };
            row.capture.onClick = [this, i] { captureSlot (i); };
            row.load.onClick = [this, i] { chooseLoad (i); };
            row.save.onClick = [this, i] { chooseSave (i); };
            row.clear.onClick = [this, i] { clearSlot (i); };
            addAndMakeVisible (row);
        }

        for (auto* control : std::array<juce::Component*, 22> {
            &capture, &load, &save, &clear, &settingsNew, &settingsSlot, &hold, &live, &reprocess,
            &seamAuto, &seamManual, &master, &window, &fadeIn, &fadeOut, &seam,
            &stretch, &fft, &pitchShift, &filterLow, &filterHigh, &monitor })
            addAndMakeVisible (control);

        capture.setTriggeredOnMouseDown (true);
        capture.setColour (TextButton::buttonColourId, mint);
        capture.setColour (TextButton::textColourOffId, well);
        clear.setColour (TextButton::textColourOffId, coral);
        reprocess.setColour (TextButton::buttonColourId, Colour (0xff2c453d));

        capture.onClick = [this] { captureSlot (selected); };
        load.onClick = [this] { chooseLoad (selected); };
        save.onClick = [this] { chooseSave (selected); };
        clear.onClick = [this] { clearSlot (selected); };
        addAndMakeVisible (saveBank);
        saveBank.setTitle ("Save all slots");
        saveBank.setTooltip ("Export the loop WAVs and dry captures from all occupied slots.");
        saveBank.onClick = [this] { chooseSaveAll(); };
        addAndMakeVisible (autosave);
        autosave.setTitle ("Autosave session");
        autosave.onClick = [this] { changeAutosave(); };
        addAndMakeVisible (autosaveSummary);
        label (autosaveSummary, "Autosave destination and status");
        autosaveSummary.setFont (Font (12.0f));
        autosaveSummary.setMinimumHorizontalScale (0.85f);
        addAndMakeVisible (clearBank);
        clearBank.setTitle ("Clear all slots");
        clearBank.onClick = [this] { clearAllSlots(); };
        addAndMakeVisible (rememberSettings);
        rememberSettings.setTitle ("Remember settings");
        rememberSettings.setTooltip ("Use these controls as defaults the next time you open this product.");
        rememberSettings.onClick = [this]
        {
            if (! remembered->setEnabled (rememberSettings.getToggleState(), engine))
                setPanelStatus ("Couldn't save the Remember settings preference.");
        };
        if (isHosted())
        {
            editorMark = Drawable::createFromImageData (LoopsArtwork::paulxstretch_loops_editor_mark_svg,
                                                        LoopsArtwork::paulxstretch_loops_editor_mark_svgSize);
            addAndMakeVisible (editorShortcuts);
            editorShortcuts.setTitle ("Editor shortcuts");
            editorShortcuts.setTooltip ("Use the standalone keyboard shortcuts while this editor has focus.");
            editorShortcuts.onClick = [this]
            {
                shortcuts.reset();
                engine.setHostedShortcutsEnabled (editorShortcuts.getToggleState());
                rememberChanges();
            };
            setWantsKeyboardFocus (true);
        }
        else
        {
            addAndMakeVisible (device);
            device.onClick = [this] { showDevices(); };
        }
        monitor.setTitle ("Monitor input");
        monitor.setTooltip (isHosted() ? "Hear the dry host input at its original level."
                                      : "Hear dry input through Master. Turn off direct monitoring on your interface if you hear it twice.");
        monitor.onClick = [this]
        {
            engine.setInputMonitoring (monitor.getToggleState());
            if (isHosted())
                rememberChanges();
        };
        cancelQuit.setVisible (false);
        cancelQuit.onClick = [this]
        {
            quitAfterExports = false;
            cancelQuit.setVisible (false);
            refresh();
        };
        addChildComponent (cancelQuit);
        settingsNew.onClick = [this] { templateMode = true; refresh(); };
        settingsSlot.onClick = [this] { templateMode = false; refresh(); };
        hold.onClick = [this] { engine.setLive (selected, false); rememberChanges(); refresh(); };
        live.onClick = [this] { engine.setLive (selected, true); rememberChanges(); refresh(); };
        reprocess.onClick = [this] { engine.reprocess (selected); };
        seamAuto.onClick = [this] { edit ([] (auto& item) { item.autoSeam = true; }); };
        seamManual.onClick = [this] { edit ([] (auto& item) { item.autoSeam = false; }); };
        stretch.onChange = [this] (double v) { edit ([v] (auto& item) { item.stretch = v; }); };
        fft.onChange = [this] (double v) { edit ([v] (auto& item) { item.fft = v; }); };
        fft.editable = [] (double v) { return String (effectiveFft (v)); };
        fft.read = [] (String chars, double& value)
        {
            double wanted{};
            if (! parseNumber (chars, wanted) || wanted < effectiveFft (0) || wanted > effectiveFft (1))
                return false;

            for (int i = 0; i <= 100; ++i)
            {
                double step = i / 100.0;
                if (i == 0 || std::abs (effectiveFft (step) - wanted) < std::abs (effectiveFft (value) - wanted))
                    value = step;
            }
            return true;
        };
        pitchShift.onChange = [this] (double v) { edit ([v] (auto& item) { item.pitchCents = int (std::lround (v * 100)); }); };
        filterLow.onChange = [this] (double v) { edit ([v] (auto& item) { item.filterLowHz = jmin (v, item.filterHighHz); }); };
        filterHigh.onChange = [this] (double v) { edit ([v] (auto& item) { item.filterHighHz = jmax (v, item.filterLowHz); }); };
        seam.read = parseTime;
        seam.editable = timeLabel;
        seam.onChange = [this] (double v) { edit ([v] (auto& item) { item.autoSeam = false; item.manualSeamSeconds = v; }); };
        window.onChange = [this] (double v) { engine.setWindow (selected, v); rememberChanges(); };
        fadeIn.onChange = [this] (double v) { engine.setFades (selected, v, fadeOut.value()); rememberChanges(); };
        fadeOut.onChange = [this] (double v) { engine.setFades (selected, fadeIn.value(), v); rememberChanges(); };
        master.onChange = [this] (double v) { engine.setMaster (float (v)); rememberChanges(); };

        if (prefs != nullptr)
        {
            inputEnabled = authorisedInput (*prefs);
            engine.select (selected);
            remembered->restore (engine);
            auto storedPrefix = prefs->getValue ("autosavePrefix");
            if (File::isAbsolutePath (storedPrefix))
            {
                autosaveSuggestion = File (storedPrefix);
                if (prefs->getBoolValue ("autosaveEnabled", false))
                    engine.enableAutosave (autosaveSuggestion, false);
            }
        }
        selected = engine.selectedSlot();
        installKeyHandling();
        refresh();
        startTimerHz (30);
    }

    bool isHosted() const { return prefs == nullptr; }

    void installKeyHandling()
    {
        SafePointer<LoopsPanel> safe (this);
        keyMonitor = [NSEvent addLocalMonitorForEventsMatchingMask:
            (NSEventMaskKeyDown | NSEventMaskKeyUp | NSEventMaskLeftMouseDown)
            handler:^NSEvent* (NSEvent* event)
            {
                if (safe != nullptr && safe->handleKey (event, NSApp.keyWindow, juce::Component::getCurrentlyFocusedComponent()))
                    return nil;
                return event;
            }];
        keyWindowObserver = [[NSNotificationCenter defaultCenter]
            addObserverForName:NSWindowDidResignKeyNotification object:nil queue:nil
            usingBlock:^(NSNotification*)
            {
                if (safe != nullptr)
                    safe->shortcuts.reset();
            }];
    }

public:
    ~LoopsPanel() override
    {
        if (keyMonitor != nil)
            [NSEvent removeMonitor:keyMonitor];
        if (keyWindowObserver != nil)
            [[NSNotificationCenter defaultCenter] removeObserver:keyWindowObserver];
        stopTimer();
        remembered->flush();
        chooser.reset();
        if (audioDialog != nullptr)
            delete audioDialog.getComponent();
        if (prefs != nullptr)
        {
            if (engine.deviceReady())
            {
                prefs->setValue ("enableInput", inputEnabled);
                prefs->setValue ("audio", engine.deviceState());
                prefs->setValue ("preferredOutput", preferredStartupOutput);
            }
            prefs->saveIfNeeded();
        }
        setLookAndFeel (nullptr);
    }

    void beginStartup (String overrideOutput)
    {
        MessageManager::callAsync ([safe = SafePointer<LoopsPanel> (this), output = std::move (overrideOutput)]
        {
            if (safe != nullptr && safe->prefs != nullptr)
            {
                safe->startupSettings = output.isEmpty() ? safe->prefs->getValue ("audio") : String{};
                safe->preferredStartupOutput = output.isEmpty() ? safe->prefs->getValue ("preferredOutput") : output;
                safe->startAudio();
            }
        });
    }

    bool canQuitNow()
    {
        if (quitPromptOpen || quitAfterExports)
            return false;
        if (chooser != nullptr)
        {
            setPanelStatus ("Finish or cancel the file dialog before quitting.");
            return false;
        }
        if (! engine.hasPendingExports())
            return true;

        quitPromptOpen = true;
        quitExportFailureCount = engine.exportFailureCount();
        auto callback = ModalCallbackFunction::create ([safe = SafePointer<LoopsPanel> (this)] (int confirmed)
        {
            if (safe != nullptr)
            {
                safe->quitPromptOpen = false;
                if (confirmed != 0)
                {
                    safe->engine.flushAutosave();
                    safe->quitAfterExports = true;
                    safe->cancelQuit.setVisible (true);
                    safe->refresh();
                }
            }
        });
        AlertWindow::showOkCancelBox (MessageBoxIconType::InfoIcon, "An export is still in progress",
            "Wait for the pending WAV files to finish before closing PS Longform.",
            "Wait and quit", "Keep open", this, callback);
        return false;
    }

    void resized() override
    {
        auto all = getLocalBounds();
        top = all.removeFromTop (68);
        footer = all.removeFromBottom (55);
        auto footerContent = footer.reduced (12, 0);
        auto footerStatus = footerContent.removeFromTop (20);
        autosaveSummary.setBounds (footerStatus.removeFromRight (footerStatus.getWidth() / 2));
        auto footerActions = footerContent.reduced (0, 5).withTrimmedRight (232);
        if (! isHosted())
            cancelQuit.setBounds (footerActions.removeFromRight (98));
        clearBank.setBounds (footerActions.removeFromRight (82).withTrimmedRight (4));
        saveBank.setBounds (footerActions.removeFromRight (82).withTrimmedRight (4));
        autosave.setBounds (footerActions.removeFromRight (106).withTrimmedRight (9));
        if (isHosted())
            editorShortcuts.setBounds (footerActions.removeFromRight (137).withTrimmedRight (9));
        rememberSettings.setBounds (footerActions.removeFromRight (148).withTrimmedRight (9));
        mixerDock = all.removeFromBottom (jlimit (164, 285, getHeight() * 28 / 100));
        inspector = all.removeFromRight (jlimit (230, 315, getWidth() * 23 / 100));
        auto main = all.reduced (16, 9);
        auto audio = top.reduced (15, 14);
        if (editorMark != nullptr)
            editorMarkArea = audio.removeFromLeft (43).withTrimmedRight (11);
        if (! isHosted())
        {
            device.setBounds (audio.removeFromRight (111));
            audio.removeFromRight (10);
        }
        auto monitorArea = audio.removeFromRight (122);
        listening = monitorArea.removeFromTop (17).withTrimmedLeft (3);
        monitor.setBounds (monitorArea);
        master.setBounds (audio.removeFromRight (jmin (246, top.getWidth() / 5)));
        audio.removeFromRight (16);
        window.setBounds (audio.removeFromRight (jmin (218, top.getWidth() / 5)));
        inputArea = audio;

        auto strips = mixerDock.reduced (6, 7);
        for (int i = 0; i < int (rows.size()); ++i)
        {
            auto width = strips.getWidth() / (int (rows.size()) - i);
            rows[size_t (i)].setBounds (strips.removeFromLeft (width).reduced (2, 0));
        }

        sourceHeading = main.removeFromTop (22);
        sourceTitle = main.removeFromTop (40);
        auto buttons = main.removeFromTop (36).reduced (0, 2);
        for (auto* button : { &capture, &load, &save })
        {
            button->setBounds (buttons.removeFromLeft (jmin (104, main.getWidth() / 5)));
            buttons.removeFromLeft (7);
        }
        clear.setBounds (buttons.removeFromRight (72));
        main.removeFromTop (10);
        auto lower = main.removeFromBottom (144);
        waveformPanel = main;
        waveform = main.reduced (13, 5).withTrimmedTop (25).withTrimmedBottom (76);
        lower.removeFromTop (9);
        auto seamArea = lower.removeFromTop (67);
        seamPanel = seamArea;
        seamArea.reduce (12, 5);
        auto seamModes = seamArea.removeFromTop (24);
        seamManual.setBounds (seamModes.removeFromRight (62));
        seamAuto.setBounds (seamModes.removeFromRight (58));
        seam.setBounds (seamArea);
        lower.removeFromTop (7);
        auto fades = lower.removeFromTop (32).reduced (12, 0);
        fadeTitle = fades.removeFromLeft (jlimit (90, 165, fades.getWidth() / 4));
        auto fadeWidth = jmin (172, fades.getWidth() / 2 - 8);
        fadeOut.setBounds (fades.removeFromRight (fadeWidth));
        fadeIn.setBounds (fades.withSizeKeepingCentre (fadeWidth, fades.getHeight()));
        retained = lower.reduced (12, 3);

        auto settings = inspector.reduced (12, 9);
        inspectorTitle = settings.removeFromTop (32);
        split (settings.removeFromTop (32), settingsNew, settingsSlot);
        settings.removeFromTop (10);
        int fieldHeight = jlimit (32, 61, (settings.getHeight() - 93) / 5);
        stretch.setBounds (settings.removeFromTop (fieldHeight));
        fft.setBounds (settings.removeFromTop (fieldHeight));
        settings.removeFromTop (5);
        pitchShift.setBounds (settings.removeFromTop (fieldHeight));
        filterLow.setBounds (settings.removeFromTop (fieldHeight));
        filterHigh.setBounds (settings.removeFromTop (fieldHeight));
        settings.removeFromTop (6);
        auto modes = settings.removeFromTop (27);
        modeLabel = modes.removeFromLeft (modes.getWidth() / 3);
        split (modes, hold, live);
        pendingArea = settings.removeFromTop (22);
        reprocess.setBounds (settings.removeFromTop (33));
    }

    void paint (Graphics& g) override
    {
        g.fillAll (background);
        g.setColour (sidebar);
        g.fillRect (mixerDock);
        g.fillRect (inspector);
        g.fillRect (footer);
        g.setColour (panel);
        g.fillRect (top);
        g.fillRoundedRectangle (waveformPanel.toFloat(), 8.0f);
        g.fillRoundedRectangle (seamPanel.toFloat(), 8.0f);
        g.setColour (outline);
        for (auto rect : { waveformPanel, seamPanel })
            g.drawRoundedRectangle (rect.toFloat().reduced (0.5f), 8.0f, 1);
        g.drawHorizontalLine (top.getBottom(), 0, float (getWidth()));
        g.drawVerticalLine (inspector.getX(), float (top.getBottom()), float (mixerDock.getY()));
        g.drawHorizontalLine (mixerDock.getY(), 0, float (getWidth()));
        g.drawHorizontalLine (footer.getY(), 0, float (getWidth()));

        if (editorMark != nullptr)
            editorMark->drawWithin (g, editorMarkArea.toFloat(), RectanglePlacement::centred, 1.0f);
        auto inputText = inputArea.withTrimmedRight (jmin (120, inputArea.getWidth() / 3));
        drawTextFit (g, isHosted() ? "Host input" : "Audio input", inputText.removeFromTop (17), subtle, 12);
        drawTextFit (g, deviceLabel, inputText, ink, 15, Justification::centredLeft, true);
        auto inputBars = inputArea.withTrimmedLeft (inputText.getWidth()).reduced (8, 9);
        meter (g, inputBars, inPeaks);
        if (hasLiveInput)
        {
            auto inputState = listening;
            auto indicator = inputState.removeFromLeft (14).withSizeKeepingCentre (6, 6);
            g.setColour (mint);
            g.fillEllipse (indicator.toFloat());
            drawTextFit (g, "Listening", inputState, subtle, 12);
        }

        auto heading = sourceHeading;
        const auto state = shown.busy ? String ("Preparing") : shown.playing ? String ("Playing") : String();
        if (state.isNotEmpty())
        {
            auto badge = heading.removeFromRight (88).reduced (0, 2);
            g.setColour (Colour (0xff2c453d));
            g.fillRoundedRectangle (badge.toFloat(), 10);
            drawTextFit (g, state, badge, mint, 12, Justification::centred);
        }
        const auto sourceLabel = ! shown.sourceAvailable ? "   ·   LOOP ONLY"
                               : shown.captured ? "   ·   LIVE INPUT" : "   ·   AUDIO FILE";
        drawTextFit (g, "SLOT " + slotNumber (selected)
                 + (shown.sourceSeconds > 0 ? String::fromUTF8 (sourceLabel) : String()),
              heading, subtle, 12, Justification::centredLeft, true);
        drawTextFit (g, shown.name.isNotEmpty() ? shown.name : "Empty", sourceTitle, ink, 32, Justification::centredLeft, true);
        drawTextFit (g, "Audio settings", inspectorTitle, ink, 21, Justification::centredLeft, true);
        drawTextFit (g, "Apply edits", modeLabel, subtle, 12);
        if (! templateMode && shown.playing && ! shown.sourceAvailable)
            drawTextFit (g, "Original unavailable", pendingArea, coral, 12);
        else if (shown.pending && ! templateMode)
            drawTextFit (g, "Pending edits", pendingArea, coral, 12);
        auto seamHeading = seamPanel.reduced (13, 8).removeFromTop (26).withTrimmedRight (125);
        drawTextFit (g, "Loop crossfade", seamHeading.removeFromLeft (132), ink, 15, Justification::centredLeft, true);
        if (shown.loopSeconds > 0 && ! templateMode)
            drawTextFit (g, "Effective " + timeLabel (shown.effectiveSeam), seamHeading, coral, 11, Justification::centredRight);

        drawWaveform (g);
        drawTextFit (g, "Slot fades", fadeTitle, ink, 14, Justification::centredLeft, true);
        drawTextFit (g, shown.sourceSeconds > 0 ? String::fromUTF8 ("Retained source   •   ") + timeLabel (shown.sourceSeconds) : "No retained source",
              retained, subtle, 12);

        auto lower = footer.reduced (12, 0).withTrimmedTop (20).reduced (0, 5);
        auto meterArea = lower.removeFromRight (118);
        meter (g, meterArea.reduced (0, 3), outPeaks);
        auto outputLabel = lower.removeFromRight (114);
        drawTextFit (g, outputDescription, outputLabel, subtle, 11, Justification::centredRight);
        auto defaultHint = ! isHosted() || engine.hostedShortcutsEnabled()
            ? String::fromUTF8 ("0–9  Capture     ⌥ 0–9  Load     ⌘ 0–9  Save     ⌫ 0–9  Clear     ⌘⌫  Clear all") : String{};
        drawTextFit (g, footerMessage.isNotEmpty() ? footerMessage : defaultHint,
              footer.reduced (12, 0).removeFromTop (20).withTrimmedRight (autosaveSummary.getWidth() + 10),
              footerMessage.isNotEmpty() ? mint : subtle, 12);
    }

private:
    static bool authorisedInput (const PropertiesFile& preferences)
    {
        return preferences.getBoolValue ("enableInput", false)
            && RuntimePermissions::isGranted (RuntimePermissions::recordAudio);
    }

    static String seconds (double v) { return String (v, 2) + " s"; }

    static void split (Rectangle<int> bounds, Button& first, Button& second)
    {
        first.setBounds (bounds.removeFromLeft (bounds.getWidth() / 2).withTrimmedRight (2));
        second.setBounds (bounds.withTrimmedLeft (2));
    }

    static void meter (Graphics& g, Rectangle<int> area, std::array<float, 2> peaks)
    {
        if (area.isEmpty())
            return;
        constexpr int segments = 13;
        for (int channel = 0; channel < 2; ++channel)
        {
            auto line = area.removeFromTop (channel == 0 ? area.getHeight() / 2 : area.getHeight());
            drawTextFit (g, channel == 0 ? "L" : "R", line.removeFromLeft (12), subtle, 10);
            line.reduce (0, 2);
            const auto level = jlimit (0.f, 1.f, (Decibels::gainToDecibels (peaks[size_t (channel)], -54.f) + 54.f) / 54.f);
            for (int segment = 0; segment < segments; ++segment)
            {
                auto bar = line.removeFromLeft (line.getWidth() / (segments - segment)).withTrimmedRight (1);
                g.setColour (level * segments > segment ? (segment > 11 ? coral : mint) : outline);
                g.fillRect (bar);
            }
        }
    }

    void drawWaveform (Graphics& g)
    {
        if (waveform.getHeight() < 10)
            return;
        auto header = waveformPanel.reduced (13).removeFromTop (19);
        if (shown.busy)
            drawTextFit (g, String (int (100 * shown.progress)) + "% prepared", header.removeFromRight (126), subtle, 11,
                         Justification::centredRight);
        else if (shown.sourceSeconds > 0 && shown.nominalSeconds > 0)
            drawTextFit (g, String (shown.nominalSeconds / shown.sourceSeconds, 2) + String::fromUTF8 ("×"),
                         header.removeFromRight (80), subtle, 11, Justification::centredRight);
        drawTextFit (g, "STRETCHED WAVEFORM", header, subtle, 12, Justification::centredLeft, true);
        auto area = waveform.toFloat();
        g.setColour (well);
        g.fillRect (area);
        g.setColour (outline);
        for (int step = 1; step < 8; ++step)
        {
            auto x = area.getX() + area.getWidth() * step / 8.0f;
            g.drawLine (x, area.getY(), x, area.getBottom());
        }
        g.drawLine (area.getX(), area.getCentreY(), area.getRight(), area.getCentreY());
        auto fraction = shown.nominalSeconds > 0 ? jlimit (0.f, .5f, float (shown.effectiveSeam / shown.nominalSeconds)) : 0.f;
        auto overlap = area.getWidth() * fraction;
        g.setColour (coral.withAlpha (0.17f));
        g.fillRect (area.withWidth (overlap));
        g.fillRect (area.withX (area.getRight() - overlap).withWidth (overlap));
        for (size_t i = 0; i < shown.peaks.size(); ++i)
        {
            auto phase = (float (i) + .5f) / float (shown.peaks.size());
            auto x = area.getX() + area.getWidth() * phase;
            auto height = jlimit (0.f, 1.f, shown.peaks[i]) * area.getHeight() / 2.f;
            if (height <= 0)
                continue;
            g.setColour ((phase < fraction || phase > 1 - fraction) ? coral : mint);
            g.drawVerticalLine (int (x), area.getCentreY() - height, area.getCentreY() + height);
        }

        auto x = area.getX() + area.getWidth() * jlimit (0.f, 1.f, float (shown.playhead));
        if (shown.playing)
        {
            g.setColour (ink);
            g.drawLine (x, area.getY(), x, area.getBottom());
        }

        if (shown.nominalSeconds > 0)
        {
            auto axis = waveform.withY (waveform.getBottom() + 1).withHeight (14);
            for (int tick = 0; tick <= 4; ++tick)
            {
                auto xAtTick = axis.getX() + axis.getWidth() * tick / 4;
                auto duration = timeLabel (shown.nominalSeconds * tick / 4).upToLastOccurrenceOf (".", false, false);
                auto alignment = tick == 0 ? Justification::centredLeft
                                           : tick == 4 ? Justification::centredRight : Justification::centred;
                auto xStart = jlimit (axis.getX(), axis.getRight() - 54, xAtTick - 27);
                drawTextFit (g, duration, { xStart, axis.getY(), 54, axis.getHeight() }, subtle, 10, alignment);
            }
        }

        auto numbers = waveformPanel.reduced (13).removeFromBottom (50);
        for (int i = 0; i < 3; ++i)
        {
            auto cell = numbers.removeFromLeft (numbers.getWidth() / (3 - i)).withTrimmedLeft (5);
            constexpr const char* titles[] { "Original sample", "Stretched length", "Loop / WAV length" };
            const double duration[] { shown.sourceSeconds, shown.nominalSeconds, shown.loopSeconds };
            drawTextFit (g, titles[i], cell.removeFromTop (19), subtle, 12);
            drawTextFit (g, duration[i] > 0 ? timeLabel (duration[i]) : String::fromUTF8 ("—"), cell, i == 2 ? coral : ink, 22);
        }
    }

    bool ownsShortcutFocus (NSEvent* event, NSWindow* keyWindow) const
    {
        if (! isHosted())
        {
            auto* appWindow = findParentComponentOfClass<TopLevelWindow>();
            return appWindow != nullptr && appWindow->isActiveWindow();
        }

        if (! engine.hostedShortcutsEnabled() || ! isShowing())
            return false;
        auto* peer = getPeer();
        auto* view = peer == nullptr ? nil : static_cast<NSView*> (peer->getNativeHandle());
        auto* window = view.window;
        if (window == nil || keyWindow != window || window.attachedSheet != nil
            || NSApp.modalWindow != nil || (event.window != nil && event.window != window))
            return false;

        // Live can float the editor above a different key window, and a host can embed
        // multiple views in one window. Match the native responder to this exact peer.
        auto* responder = window.firstResponder;
        return responder == view || ([responder isKindOfClass: [NSView class]]
                                    && [(NSView*) responder isDescendantOf: view]);
    }

    bool handleKey (NSEvent* event, NSWindow* keyWindow, juce::Component* focused)
    {
        if (event.type == NSEventTypeKeyUp)
        {
            shortcuts.keyUp (event.keyCode);
            return false;
        }
        if (event.type == NSEventTypeLeftMouseDown)
        {
            shortcuts.reset();
            return false;
        }

        if (chooser != nullptr || audioDialog != nullptr || juce::Component::getCurrentlyModalComponent() != nullptr
            || ! ownsShortcutFocus (event, keyWindow)
            || (focused != nullptr && (! isHosted() || isParentOf (focused))
                && dynamic_cast<TextEditor*> (focused) != nullptr))
        {
            shortcuts.reset();
            return false;
        }

        using Modifier = PerformanceShortcuts::Modifier;
        using Action = PerformanceShortcuts::Action;
        auto flags = event.modifierFlags & (NSEventModifierFlagOption | NSEventModifierFlagCommand
                                            | NSEventModifierFlagShift | NSEventModifierFlagControl);
        auto modifier = Modifier::other;
        if (flags == 0) modifier = Modifier::none;
        else if (flags == NSEventModifierFlagOption) modifier = Modifier::option;
        else if (flags == NSEventModifierFlagCommand) modifier = Modifier::command;

        auto shortcut = shortcuts.keyDown (event.keyCode, modifier, event.isARepeat);
        switch (shortcut.action)
        {
            case Action::ignored: return false;
            case Action::consumed: break;
            case Action::capture:
                if (isHosted())
                    captureSlot (shortcut.slot);
                else
                {
                    engine.capture (shortcut.slot, event.timestamp);
                    templateMode = false;
                    selectSlot (shortcut.slot);
                }
                break;
            case Action::load: chooseLoad (shortcut.slot); break;
            case Action::save: chooseSave (shortcut.slot); break;
            case Action::clearSlot: clearSlot (shortcut.slot); break;
            case Action::clearAll: clearAllSlots(); break;
        }
        return true;
    }

    void captureSlot (int index)
    {
        if (isHosted())
        {
            templateMode = false;
            selectSlot (index);
            if (hostedActions.capture)
                hostedActions.capture (index);
            else
                engine.captureHosted (index);
        }
        else
            engine.capture (index, eventTime());
    }

    void clearSlot (int index)
    {
        if (isHosted() && hostedActions.clear)
            hostedActions.clear (index);
        else
            engine.clear (index);
    }

    void clearAllSlots()
    {
        if (isHosted() && hostedActions.clearAll)
            hostedActions.clearAll();
        else
            engine.clearAll();
    }

    void selectSlot (int index)
    {
        selected = index;
        engine.select (index);
        refresh();
    }

    void rememberChanges() { remembered->settingsChanged (engine); }

    template <typename Edit>
    void edit (Edit change)
    {
        auto value = templateMode ? engine.newSettings() : engine.view (selected).settings;
        change (value);
        engine.edit (templateMode ? -1 : selected, value);
        rememberChanges();
        refresh();
    }

    void chooseLoad (int index)
    {
        if (chooser != nullptr)
            return;
        chooser = std::make_unique<FileChooser> ("Load audio into slot " + slotNumber (index), openDirectory, "*", true, false, this);
        chooser->launchAsync (FileBrowserComponent::openMode | FileBrowserComponent::canSelectFiles,
            [safe = SafePointer<LoopsPanel> (this), index] (const FileChooser& panel)
            {
                if (safe == nullptr)
                    return;
                auto path = panel.getResult();
                safe->chooser.reset();
                if (path != File())
                {
                    safe->openDirectory = path.getParentDirectory();
                    safe->engine.load (index, path);
                }
            });
    }

    void saveDialog (String caption, File path, std::function<void (File)> completion)
    {
        chooser = std::make_unique<FileChooser> (caption, path, "*.wav", true, false, this);
        constexpr auto flags = FileBrowserComponent::saveMode | FileBrowserComponent::canSelectFiles
                             | FileBrowserComponent::warnAboutOverwriting;
        chooser->launchAsync (flags, [safe = SafePointer<LoopsPanel> (this), finish = std::move (completion)] (const FileChooser& panel)
        {
            if (safe == nullptr)
                return;
            auto path = panel.getResult();
            safe->chooser.reset();
            finish (path);
        });
    }

    void chooseSaveAll()
    {
        if (chooser != nullptr)
            return;
        auto tickets = engine.pinAll();
        if (std::none_of (tickets.begin(), tickets.end(), [] (const auto& ticket) { return bool (ticket); }))
            return;

        chooser = std::make_unique<FileChooser> ("Choose a folder for all loop WAVs", saveDirectory, "", true, false, this);
        chooser->launchAsync (FileBrowserComponent::openMode | FileBrowserComponent::canSelectDirectories,
            [safe = SafePointer<LoopsPanel> (this), tickets = std::move (tickets)] (const FileChooser& panel) mutable
            {
                if (safe == nullptr)
                    return;
                auto folder = panel.getResult();
                safe->chooser.reset();
                if (folder == File())
                    return;
                safe->saveDirectory = folder;
                safe->engine.saveAll (std::move (tickets), folder);
            });
    }

    void persistAutosave()
    {
        if (prefs == nullptr)
            return;

        prefs->setValue ("autosaveEnabled", engine.autosaveEnabled());
        auto prefix = engine.autosaveDestination();
        if (prefix == File())
            prefix = autosaveSuggestion;
        if (prefix != File())
            prefs->setValue ("autosavePrefix", prefix.getFullPathName());
        if (! prefs->saveIfNeeded())
            setPanelStatus ("Couldn't remember the Autosave session on disk.");
    }

    void changeAutosave()
    {
        if (engine.autosaveEnabled())
        {
            engine.disableAutosave();
            persistAutosave();
            refresh();
            return;
        }

        if (chooser != nullptr)
        {
            refresh();
            return;
        }

        auto suggested = engine.autosaveDestination();
        if (suggested == File())
            suggested = autosaveSuggestion;
        if (suggested == File())
            suggested = saveDirectory.getChildFile ("PS Longform session");
        chooser = std::make_unique<FileChooser> ("Choose a filename prefix and folder for Autosave", suggested,
                                                "", true, false, this);
        chooser->launchAsync (FileBrowserComponent::saveMode | FileBrowserComponent::canSelectFiles,
            [safe = SafePointer<LoopsPanel> (this)] (const FileChooser& panel)
            {
                if (safe == nullptr)
                    return;
                auto prefix = panel.getResult();
                safe->chooser.reset();
                if (prefix != File())
                {
                    if (prefix.hasFileExtension ("wav"))
                        prefix = prefix.withFileExtension ("");
                    if (! prefix.isDirectory() && prefix.getFileName().trim().isNotEmpty())
                    {
                        safe->autosaveSuggestion = prefix;
                        safe->saveDirectory = prefix.getParentDirectory();
                        safe->engine.enableAutosave (prefix);
                        safe->persistAutosave();
                    }
                    else
                        safe->setPanelStatus ("Choose a filename prefix within the Autosave folder.");
                }
                safe->refresh();
            });
        refresh();
    }

    void chooseSave (int index)
    {
        if (chooser != nullptr)
            return;

        auto ticket = engine.pin (index);
        if (! ticket)
            return;

        auto prefix = "Slot " + slotNumber (index);
        auto suggestedLoop = saveDirectory.getChildFile (prefix + " - loop.wav");
        saveDialog ("Save loop WAV", suggestedLoop, [this, ticket] (File loopPath)
        {
            if (loopPath == File())
                return;
            saveDirectory = loopPath.getParentDirectory();

            if (! ticket.live())
            {
                engine.save (ticket, loopPath, {});
                return;
            }

            auto name = loopPath.getFileNameWithoutExtension();
            if (name.endsWithIgnoreCase (" - loop"))
                name = name.dropLastCharacters (7);
            auto sourcePath = saveDirectory.getChildFile (name + " - source.wav");
            if (! sourcePath.exists())
            {
                engine.save (ticket, loopPath, sourcePath);
                return;
            }

            saveDialog ("Save dry source WAV", sourcePath, [this, ticket, loopPath] (File chosenSource)
            {
                if (chosenSource == loopPath)
                {
                    AlertWindow::showMessageBoxAsync (AlertWindow::WarningIcon, "Choose a different source name",
                                                      "The loop and dry source require separate files.");
                    return;
                }
                engine.save (ticket, loopPath, chosenSource);
                if (chosenSource == File())
                    setPanelStatus ("Dry source export cancelled.");
            });
        });
    }

    class DevicePane : public juce::Component
    {
    public:
        explicit DevicePane (LoopsPanel& panel) : owner (panel)
        {
            enable.setTitle ("Enable live audio input");
            enable.setToggleState (owner.inputEnabled, dontSendNotification);
            enable.onClick = [this]
            {
                if (! enable.getToggleState())
                {
                    enable.setToggleState (owner.setInput (false), dontSendNotification);
                    rebuild();
                    return;
                }

                RuntimePermissions::request (RuntimePermissions::recordAudio,
                    [safe = SafePointer<DevicePane> (this)] (bool granted)
                    {
                        if (safe == nullptr)
                            return;
                        if (granted)
                            safe->owner.setInput (true);
                        else
                            safe->owner.setPanelStatus ("Allow microphone access in System Settings to capture live input.");
                        safe->enable.setToggleState (safe->owner.inputEnabled, dontSendNotification);
                        safe->rebuild();
                    });
            };
            addAndMakeVisible (enable);
            rebuild();
            setSize (570, 500);
        }

        ~DevicePane() override { viewport.setViewedComponent (nullptr, false); }

        void resized() override
        {
            auto area = getLocalBounds().reduced (13, 8);
            enable.setBounds (area.removeFromTop (32));
            viewport.setBounds (area);
            if (selector != nullptr)
                selector->setSize (jmax (1, area.getWidth() - 16), 360);
        }

    private:
        void rebuild()
        {
            viewport.setViewedComponent (nullptr, false);
            selector = std::make_unique<AudioDeviceSelectorComponent> (owner.engine.getDeviceManager(), 0,
                owner.inputEnabled ? 2 : 0, 1, 2, false, false, false, false);
            viewport.setViewedComponent (selector.get(), false);
            addAndMakeVisible (viewport);
            resized();
        }

        LoopsPanel& owner;
        ToggleButton enable { "Enable live audio input" };
        Viewport viewport;
        std::unique_ptr<AudioDeviceSelectorComponent> selector;
    };

    class StartupDevicePane final : public juce::Component, private Timer
    {
    public:
        explicit StartupDevicePane (LoopsPanel& panel) : owner (panel)
        {
            message.setJustificationType (Justification::centredLeft);
            message.setColour (Label::textColourId, ink);
            output.setTitle ("Startup output device");
            output.setDescription ("Startup output device");
            retry.onClick = [this]
            {
                if (output.getSelectedId() > 1)
                    owner.startAudioOnOutput (output.getText());
                else
                    owner.startAudio();
                updateControls();
            };
            addAndMakeVisible (message);
            addAndMakeVisible (output);
            addAndMakeVisible (retry);
            setSize (465, 170);
            updateControls();
            startTimerHz (5);
        }

        void resized() override
        {
            auto area = getLocalBounds().reduced (16);
            message.setBounds (area.removeFromTop (58));
            output.setBounds (area.removeFromTop (30));
            retry.setBounds (area.removeFromBottom (29).removeFromRight (105));
        }

    private:
        void timerCallback() override
        {
            if (owner.engine.deviceReady())
            {
                stopTimer();
                MessageManager::callAsync ([safe = SafePointer<LoopsPanel> (&owner),
                                            recovery = SafePointer<StartupDevicePane> (this)]
                {
                    if (safe != nullptr && recovery != nullptr && safe->audioDialog != nullptr
                        && safe->audioDialog->getContentComponent() == recovery.getComponent()
                        && safe->engine.deviceReady())
                    {
                        auto oldDialog = safe->audioDialog;
                        safe->audioDialog = nullptr;
                        oldDialog->exitModalState (0);
                        if (oldDialog != nullptr)
                            oldDialog->setVisible (false);
                        safe->showDevices();
                    }
                });
                return;
            }
            updateControls();
        }

        void updateControls()
        {
            auto available = owner.engine.startupOutputs();
            if (available != listedOutputs || output.getNumItems() == 0)
            {
                auto chosen = output.getSelectedId() > 1 ? output.getText() : String{};
                listedOutputs = std::move (available);
                output.clear (dontSendNotification);
                output.addItem ("Retry current audio setup", 1);
                output.addItemList (listedOutputs, 2);
                auto index = listedOutputs.indexOf (chosen);
                output.setSelectedId (index < 0 ? 1 : index + 2, dontSendNotification);
            }
            const auto opening = owner.engine.deviceStarting();
            auto status = owner.engine.status();
            message.setText (opening ? String ("Opening the audio device…")
                                     : status.isNotEmpty() ? status : String ("Choose an output or retry the saved audio setup."),
                             dontSendNotification);
            retry.setEnabled (! opening);
        }

        LoopsPanel& owner;
        Label message;
        ComboBox output;
        TextButton retry { "Open audio" };
        StringArray listedOutputs;
    };

    void startAudio()
    {
        engine.startDeviceAsync (startupSettings, inputEnabled, preferredStartupOutput);
        refresh();
    }

    void startAudioOnOutput (const String& output)
    {
        if (auto xml = XmlDocument::parse (startupSettings); xml && xml->hasTagName ("DEVICESETUP"))
        {
            auto sharedName = xml->getStringAttribute ("audioDeviceName");
            if (sharedName.isNotEmpty())
                xml->setAttribute ("audioInputDeviceName", sharedName);
            xml->removeAttribute ("audioDeviceName");
            xml->setAttribute ("audioOutputDeviceName", output);
            xml->removeAttribute ("audioDeviceOutChans");
            xml->removeAttribute ("audioDeviceRate");
            xml->removeAttribute ("audioDeviceBufferSize");
            startupSettings = xml->toString();
        }
        preferredStartupOutput = output;
        startAudio();
    }

    void showDevices()
    {
        if (audioDialog != nullptr)
            return;
        DialogWindow::LaunchOptions options;
        std::unique_ptr<juce::Component> pane;
        if (engine.deviceReady())
            pane = std::make_unique<DevicePane> (*this);
        else
            pane = std::make_unique<StartupDevicePane> (*this);
        pane->setLookAndFeel (&look);
        options.content.setOwned (pane.release());
        options.dialogTitle = "Audio setup";
        options.dialogBackgroundColour = background;
        options.componentToCentreAround = this;
        options.escapeKeyTriggersCloseButton = true;
        options.useNativeTitleBar = true;
        options.resizable = false;
        audioDialog = options.launchAsync();
    }

    bool setInput (bool enabled)
    {
        if (engine.enableInput (enabled))
            inputEnabled = enabled;
        refresh();
        return inputEnabled;
    }

    void setPanelStatus (String message)
    {
        panelMessage = std::move (message);
        panelMessageUntil = Time::getMillisecondCounter() + 5000;
        refresh();
    }

    void timerCallback() override
    {
        if (quitAfterExports && ! engine.hasPendingExports() && chooser == nullptr)
        {
            quitAfterExports = false;
            cancelQuit.setVisible (false);
            if (engine.exportFailureCount() == quitExportFailureCount)
            {
                JUCEApplication::quit();
                return;
            }
            auto status = engine.status();
            setPanelStatus (status.containsIgnoreCase ("not saved") ? status
                : String ("A queued WAV export failed. Check the saved files before quitting."));
        }
        refresh();
    }

    void refresh()
    {
        rememberSettings.setToggleState (remembered->enabled(), dontSendNotification);
        const auto autosaveEnabled = engine.autosaveEnabled();
        const auto autosaveState = engine.autosaveStatus();
        const auto autosavePrefix = engine.autosaveDestination();
        auto autosaveText = "Autosave: " + autosaveState;
        if (autosavePrefix != File())
            autosaveText += " - " + autosavePrefix.getFullPathName();
        autosave.setToggleState (autosaveEnabled, dontSendNotification);
        autosave.setEnabled (chooser == nullptr);
        autosaveSummary.setText (autosaveText, dontSendNotification);
        autosaveSummary.setTooltip (autosaveText);
        const auto autosaveFailed = autosaveState.containsIgnoreCase ("suspended")
            || autosaveState.containsIgnoreCase ("error") || autosaveState.containsIgnoreCase ("failed");
        const auto autosaveFinishing = autosaveState.containsIgnoreCase ("drain")
            || autosaveState.containsIgnoreCase ("saving");
        autosaveSummary.setColour (Label::textColourId, autosaveFailed ? coral
            : autosaveEnabled || autosaveFinishing ? mint : subtle);
        autosave.setTooltip (autosaveEnabled ? autosaveText + "\nSwitch off and finish pending exports."
            : "Archive all slots and future captures in a folder of your choice.");
        master.set (engine.masterDecibels());
        bool occupied = false, busy = false;
        if (isHosted())
            editorShortcuts.setToggleState (engine.hostedShortcutsEnabled(), dontSendNotification);
        for (int i = 0; i < int (rows.size()); ++i)
        {
            auto view = engine.view (i);
            occupied |= view.playing;
            busy |= view.busy;
            if (i == selected)
                shown = view;
            auto name = view.name.isNotEmpty() ? view.name : view.busy ? String::fromUTF8 ("Preparing…") : "Empty";
            rows[size_t (i)].set (i, name, i == selected, view);
        }
        saveBank.setEnabled (occupied);
        clearBank.setEnabled (occupied || busy);

        inPeaks = engine.inputMeter();
        outPeaks = engine.outputMeter();
        hasLiveInput = false;
        deviceLabel = "Input off";
        outputDescription = "No output";
        const auto ready = ! isHosted() && engine.deviceReady();
        const auto opening = ! isHosted() && engine.deviceStarting();
        bool hasOutput = false;
        if (isHosted())
        {
            const auto inputChannels = engine.hostedInputChannels();
            const auto outputChannels = engine.hostedOutputChannels();
            const auto sampleRate = engine.hostedSampleRate();
            hasLiveInput = inputChannels > 0;
            hasOutput = outputChannels > 0;
            if (hasLiveInput)
                deviceLabel = inputChannels == 1 ? "Mono" : "Stereo";
            if (hasOutput && sampleRate > 0)
                outputDescription = String (sampleRate / 1000) + " kHz host";
        }
        else if (ready)
        {
            auto& devices = engine.getDeviceManager();
            auto setup = devices.getAudioDeviceSetup();
            auto inputChannels = setup.inputChannels.countNumberOfSetBits();
            hasLiveInput = inputEnabled && inputChannels > 0 && setup.inputDeviceName.isNotEmpty();
            if (hasLiveInput)
                deviceLabel = setup.inputDeviceName + (inputChannels == 1 ? String::fromUTF8 ("  ·  Mono") : String::fromUTF8 ("  ·  Stereo"));
            if (auto* active = devices.getCurrentAudioDevice())
            {
                outputDescription = String (active->getCurrentSampleRate() / 1000) + " kHz output";
                hasOutput = !active->getActiveOutputChannels().isZero();
            }
        }
        else if (opening)
            outputDescription = "Opening audio…";

        monitor.setEnabled (hasLiveInput && hasOutput);
        monitor.setToggleState (engine.inputMonitoring(), dontSendNotification);
        footerMessage = panelMessage.isNotEmpty() && int32 (panelMessageUntil - Time::getMillisecondCounter()) > 0
            ? panelMessage : engine.status();
        if (quitAfterExports)
            footerMessage = "Waiting for WAV exports to finish before quitting.";
        else if (! isHosted() && ! ready && ! opening && footerMessage.isEmpty())
            footerMessage = "Open Audio setup to retry or choose another output.";

        if (slotModeCaption != "Slot " + slotNumber (selected))
        {
            slotModeCaption = "Slot " + slotNumber (selected);
            settingsSlot.setButtonText (slotModeCaption);
            reprocess.setButtonText ("Reprocess " + slotModeCaption.toLowerCase());
        }
        settingsNew.setToggleState (templateMode, dontSendNotification);
        settingsSlot.setToggleState (! templateMode, dontSendNotification);
        hold.setToggleState (! shown.live, dontSendNotification);
        live.setToggleState (shown.live, dontSendNotification);
        hold.setEnabled (! templateMode);
        live.setEnabled (! templateMode);
        reprocess.setEnabled (! templateMode && shown.sourceAvailable && shown.sourceSeconds > 0);
        save.setEnabled (shown.playing);
        clear.setEnabled (shown.playing || shown.busy);
        window.set (shown.window);
        fadeIn.set (shown.fadeIn);
        fadeOut.set (shown.fadeOut);

        const auto settings = templateMode ? engine.newSettings() : shown.settings;
        stretch.set (settings.stretch);
        fft.set (settings.fft);
        pitchShift.set (settings.pitchCents / 100.0);
        filterLow.set (settings.filterLowHz);
        filterHigh.set (settings.filterHighHz);
        seamAuto.setToggleState (settings.autoSeam, dontSendNotification);
        seamManual.setToggleState (! settings.autoSeam, dontSendNotification);
        seam.setEnabled (! settings.autoSeam);
        seam.set (settings.autoSeam ? shown.effectiveSeam : settings.manualSeamSeconds);
        repaint();
    }

    LoopsLookAndFeel look;
    PropertiesFile* const prefs;
    std::unique_ptr<LooperEngine> standaloneEngine;
    LooperEngine& engine;
    HostedLooperActions hostedActions;
    SharedResourcePointer<RememberedSettings> remembered;
    LooperEngine::View shown;
    std::array<SlotStrip, 10> rows;
    TextButton capture { "Capture" }, load { String::fromUTF8 ("Load…") }, save { String::fromUTF8 ("Save…") }, clear { "Clear" }, device { "Audio setup" };
    TextButton cancelQuit { "Cancel quit" }, saveBank { "Save all" }, clearBank { "Clear all" };
    ToggleButton editorShortcuts { "Editor shortcuts" }, rememberSettings { "Remember settings" }, autosave { "Autosave" };
    Label autosaveSummary;
#if ! defined(PAULXSTRETCH_LOOPS_HOSTED)
    friend int testHostedEditorShortcuts();
#endif
    TextButton settingsNew { "New loops" }, settingsSlot { "Slot 1" }, hold { "Hold" }, live { "Live" }, reprocess { "Reprocess slot 1" };
    TextButton seamAuto { "Auto" }, seamManual { "Manual" };
    ToggleButton monitor { "Monitor input" };
    Field master { "Master", -72, 0, 0.1, 1, levelLabel };
    Field window { "Capture window", .1, 60, .01, 1, seconds, false };
    Field fadeIn { "Fade in", 0, 60, .01, 1, seconds, false };
    Field fadeOut { "Fade out", 0, 60, .01, 1, seconds, false };
    Field seam { "Overlap", 0, 86400, .01, .2, timeLabel };
    Field stretch { "Stretch amount", .1, 1024, .1, .25, [] (double v) { return String (v, 2) + String::fromUTF8 ("×"); } };
    Field fft { "FFT size", 0, 1, .01, 1, [] (double v) { return String (effectiveFft (v)); } };
    Field pitchShift { "Pitch shift", -RenderSettings::maximumPitchCents / 100.0, RenderSettings::maximumPitchCents / 100.0,
        0.1, 1, [] (double v) { return (v > 0 ? "+" : "") + String (v, 1) + " st"; } };
    Field filterLow { "Filter low", RenderSettings::minimumFilterHz, RenderSettings::maximumFilterHz,
        1, 0.24, [] (double v) { return v == RenderSettings::minimumFilterHz ? String ("Off") : String (v, 0) + " Hz"; } };
    Field filterHigh { "Filter high", RenderSettings::minimumFilterHz, RenderSettings::maximumFilterHz,
        1, 0.24, [] (double v) { return v == RenderSettings::maximumFilterHz ? String ("Off") : String (v, 0) + " Hz"; } };
    std::unique_ptr<FileChooser> chooser;
    std::unique_ptr<Drawable> editorMark;
    SafePointer<DialogWindow> audioDialog;
    PerformanceShortcuts shortcuts;
    id keyMonitor = nil, keyWindowObserver = nil;
    File openDirectory = File::getSpecialLocation (File::userMusicDirectory);
    File saveDirectory = File::getSpecialLocation (File::userDocumentsDirectory);
    File autosaveSuggestion;
    int selected = 0;
    bool templateMode = false, inputEnabled = false, hasLiveInput = false;
    bool quitPromptOpen = false, quitAfterExports = false;
    uint64 quitExportFailureCount = 0;
    String startupSettings, preferredStartupOutput;
    String deviceLabel, outputDescription, footerMessage, panelMessage, slotModeCaption;
    uint32 panelMessageUntil = 0;
    std::array<float, 2> inPeaks{}, outPeaks{};
    Rectangle<int> top, footer, mixerDock, inspector, editorMarkArea, inputArea, listening, sourceHeading, sourceTitle,
                   waveformPanel, waveform, seamPanel, fadeTitle, retained, inspectorTitle, modeLabel, pendingArea;
};

std::unique_ptr<juce::Component> createHostedLooperPanel(LooperEngine& engine, HostedLooperActions actions)
{
    auto panel = std::make_unique<LoopsPanel> (engine, std::move (actions));
    panel->setSize (1280, 800);
    return panel;
}

#if ! defined(PAULXSTRETCH_LOOPS_HOSTED)
static int testHostedEditorShortcuts()
{
    LooperEngine engine (false);
    engine.setHostedMode();
    std::vector<int> captured, cleared;
    int clearAllCount = 0;
    auto editor = std::make_unique<LoopsPanel> (engine, HostedLooperActions {
        [&] (int slot) { captured.push_back (slot); },
        [&] (int slot) { cleared.push_back (slot); },
        [&] { ++clearAllCount; }
    });
    editor->setBounds (0, 0, 920, 640);
    const auto mark = editor->createComponentSnapshot (editor->editorMarkArea);
    if (! mark.isValid() || mark.getPixelAt (mark.getWidth() / 2, mark.getHeight() / 2).getGreen() <= 0x90)
    {
        std::fputs ("FAIL hosted editor ribbon did not render\n", stderr);
        return 1;
    }
    std::puts ("PASS hosted editor renders the Loop Ribbon mark");

    auto* host = [[NSWindow alloc] initWithContentRect: NSMakeRect (30, 30, 920, 680)
                                            styleMask: NSWindowStyleMaskTitled
                                              backing: NSBackingStoreBuffered defer: NO];
    host.releasedWhenClosed = NO;
    editor->addToDesktop (0, host.contentView);
    editor->setVisible (true);
    auto* view = static_cast<NSView*> (editor->getPeer()->getNativeHandle());
    auto* hostText = [[NSTextView alloc] initWithFrame: NSMakeRect (0, 650, 200, 25)];
    [host.contentView addSubview: hostText];
    [host makeFirstResponder: view];
    NSWindow* activeWindow = host;
    juce::Component* focus = editor.get();

    const auto send = [&] (NSEventType type, unsigned short key, NSString* text,
                           NSEventModifierFlags modifiers = 0, bool repeat = false)
    {
        auto* event = [NSEvent keyEventWithType: type location: NSZeroPoint modifierFlags: modifiers
                                         timestamp: NSProcessInfo.processInfo.systemUptime windowNumber: host.windowNumber
                                           context: nil characters: text charactersIgnoringModifiers: text
                                         isARepeat: repeat keyCode: key];
        return editor->handleKey (event, activeWindow, focus);
    };
    const auto down = [&] (unsigned short key, NSString* text) { return send (NSEventTypeKeyDown, key, text); };

    down (21, @"4");
    send (NSEventTypeKeyDown, 21, @"4", 0, true);
    send (NSEventTypeKeyUp, 21, @"4");
    const auto captureAndFocus = captured == std::vector<int> { 3 } && engine.selectedSlot() == 3;
    down (51, @"\x7f");
    down (29, @"0");
    send (NSEventTypeKeyUp, 51, @"\x7f");
    send (NSEventTypeKeyDown, 51, @"\x7f", NSEventModifierFlagCommand);
    const auto clearActions = cleared == std::vector<int> { 9 } && clearAllCount == 1 && engine.selectedSlot() == 3;

    // The host has a different first responder in the very same key window.
    [host makeFirstResponder: hostText];
    const auto hostReceivesKey = ! down (19, @"2") && captured.size() == 1;

    [host makeFirstResponder: view];
    activeWindow = nil;
    const auto floating = ! down (19, @"2") && captured.size() == 1;
    activeWindow = host;
    engine.setHostedShortcutsEnabled (false);
    const auto disabled = ! down (20, @"3") && captured.size() == 1;
    engine.setHostedShortcutsEnabled (true);

    TextEditor field;
    field.setBounds (100, 100, 130, 28);
    editor->addAndMakeVisible (field);
    focus = &field;
    const auto textGetsKey = ! down (23, @"5") && captured.size() == 1;
    editor->removeChildComponent (&field);

    editor->removeFromDesktop();
    [hostText removeFromSuperview];
    [hostText release];
    [host close];
    [host release];
    if (! (captureAndFocus && clearActions && hostReceivesKey && floating && disabled && textGetsKey))
    {
        std::fprintf (stderr, "FAIL hosted editor keyboard routing (capture %d, clear %d, host %d, floating %d, disabled %d, text %d)\n",
                      captureAndFocus, clearActions, hostReceivesKey, floating, disabled, textGetsKey);
        return 1;
    }
    std::puts ("PASS native hosted-editor Capture and Clear, key repeat, disabled option, text entry and host focus");
    return 0;
}

class LoopsWindow : public DocumentWindow
{
public:
    LoopsWindow (PropertiesFile& preferences, String overrideOutput)
        : DocumentWindow ("PS Longform", background, DocumentWindow::allButtons)
    {
        setUsingNativeTitleBar (true);
        auto* panel = new LoopsPanel (preferences);
        setContentOwned (panel, false);
        setResizable (true, false);
        setResizeLimits (1000, 720, 2400, 1600);
        centreWithSize (1280, 800);
        setVisible (true);
        panel->beginStartup (std::move (overrideOutput));
    }

    bool canQuitNow() { return static_cast<LoopsPanel*> (getContentComponent())->canQuitNow(); }
    void closeButtonPressed() override { JUCEApplication::getInstance()->systemRequestedQuit(); }
};

class LoopsApplication : public JUCEApplication
{
public:
    const String getApplicationName() override { return "PS Longform"; }
    const String getApplicationVersion() override { return "0.1.1"; }
    bool moreThanOneInstanceAllowed() override { return true; }

    void initialise (const String& commandLine) override
    {
        auto arguments = StringArray::fromTokens (commandLine, true);
        const auto hostedTest = arguments.indexOf ("--vst3-self-test");
        if (arguments.contains ("--self-test") || hostedTest >= 0)
        {
            File testPlugin;
            if (hostedTest >= 0)
            {
                auto path = arguments[hostedTest + 1].unquoted();
                if (! File::isAbsolutePath (path))
                {
                    Logger::writeToLog ("--vst3-self-test requires an absolute VST3 bundle path.");
                    setApplicationReturnValue (2);
                    quit();
                    return;
                }
                testPlugin = File (path);
            }
            MessageManager::callAsync ([this, testPlugin, hostedTest]
            {
                auto* process = [NSProcessInfo processInfo];
                auto* activity = [process beginActivityWithOptions:
                    NSActivityUserInitiatedAllowingIdleSystemSleep | NSActivityLatencyCritical
                    reason: @"Measure the synthetic audio callback without App Nap"];
                if (hostedTest >= 0)
                {
                    const auto hostResult = runHostedPluginTests (testPlugin);
                    const auto shortcutsResult = testHostedEditorShortcuts();
                    setApplicationReturnValue (hostResult != 0 ? hostResult : shortcutsResult);
                }
                else
                    setApplicationReturnValue (runLooperTests());
                [process endActivity: activity];
                quit();
            });
            return;
        }

        PropertiesFile::Options options;
        // Keep the pre-rename storage key so audio-device preferences survive.
        options.applicationName = "PaulXStretch Loops";
        options.filenameSuffix = ".settings";
        options.osxLibrarySubFolder = "Application Support";
        preferences.setStorageParameters (options);
        auto& settings = *preferences.getUserSettings();
        const auto outputOption = arguments.indexOf ("--output-device");
        auto overrideOutput = outputOption >= 0 && outputOption + 1 < arguments.size()
            ? arguments[outputOption + 1].unquoted() : String{};
        window = std::make_unique<LoopsWindow> (settings, std::move (overrideOutput));
    }

    void systemRequestedQuit() override
    {
        if (window == nullptr || window->canQuitNow())
            quit();
    }

    void shutdown() override
    {
        window.reset();
        preferences.saveIfNeeded();
    }

private:
    ApplicationProperties preferences;
    std::unique_ptr<LoopsWindow> window;
};
#endif
} // namespace loops

#if ! defined(PAULXSTRETCH_LOOPS_HOSTED)
START_JUCE_APPLICATION (loops::LoopsApplication)
#endif
