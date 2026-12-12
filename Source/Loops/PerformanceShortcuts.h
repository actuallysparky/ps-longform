// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <array>
#include <cstddef>

namespace loops
{
struct PerformanceShortcuts
{
    enum class Modifier { none, option, command, other };
    enum class Action { ignored, consumed, capture, load, save, clearSlot, clearAll };

    struct Event
    {
        Action action = Action::ignored;
        int slot = -1;
    };

    Event keyDown(unsigned short key, Modifier modifier, bool repeat)
    {
        if (const auto mask = deleteMask(key); mask != 0)
        {
            if (modifier == Modifier::command)
                return {repeat ? Action::consumed : Action::clearAll};
            if (modifier == Modifier::none)
            {
                if (!repeat)
                    heldDelete |= mask;
                return {Action::consumed};
            }
            return {};
        }

        for (int slot = 0; slot < static_cast<int>(digits.size()); ++slot)
        {
            if (key != digits[static_cast<std::size_t>(slot)] || modifier == Modifier::other)
                continue;
            if (repeat)
                return {Action::consumed};
            if (modifier == Modifier::command)
                return {Action::save, slot};
            if (modifier == Modifier::option)
                return {Action::load, slot};
            return {heldDelete != 0 ? Action::clearSlot : Action::capture, slot};
        }
        return {};
    }

    void keyUp(unsigned short key) { heldDelete &= ~deleteMask(key); }
    void reset() { heldDelete = 0; }

private:
    static int deleteMask(unsigned short key)
    {
        if (key == 51) // kVK_Delete
            return 1;
        if (key == 117) // kVK_ForwardDelete
            return 2;
        return 0;
    }

    static constexpr std::array<unsigned short, 10> digits{18, 19, 20, 21, 23, 22, 26, 28, 25, 29};
    int heldDelete = 0;
};
}
