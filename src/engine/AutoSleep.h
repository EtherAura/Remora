#pragma once

#include "engine/SelfImage.h"

#include <QString>
#include <functional>
#include <optional>

namespace remora {

// The idle episode of `remora auto-sleep`: how long the instance has had no mirror client, and
// whether this episode's one freeze has been attempted. runAutoSleepTick drives it once per poll.
struct AutoSleepEpisode {
    int idleSec = 0;
    bool slept = false;  // one freeze per idle episode — a returning client re-arms

    // Auto-sleep disabled, or a client is attached: the episode starts over.
    void reset() {
        idleSec = 0;
        slept = false;
    }

    // A poll with no client: counts pollSec, and says whether this poll should attempt the freeze.
    bool idle(int pollSec, int minutes) {
        idleSec += pollSec;
        return !slept && idleSec >= minutes * 60;
    }

    // Called after the freeze ran, even on failure: don't hammer a broken freeze.
    void markAttempted() { slept = true; }
};

// One tick of `remora auto-sleep`, with everything it touches injected: main.cpp wires the real
// profile, adb target, client count and freeze, and the tests drive the same tick with recorders.

// What one tick carries to the next. A fresh process (a start, or the successor after a self-
// restart) begins from the default, so its idle count starts over.
struct AutoSleepState {
    AutoSleepEpisode episode;
    QString target;       // the adb target once found; empty = resolve it on the next tick
    int selfExecErr = 0;  // the exec failure last reported, so each one is said once
};

struct AutoSleepOps {
    QString instance;  // the profile's name, for the log
    // The profile's auto_sleep_minutes, re-read every tick; unset or <= 0 is off.
    std::function<std::optional<int>()> autoSleepMinutes;
    std::function<QString()> resolveTarget;  // empty when there is no container
    std::function<int(const QString &target)> mirrorClients;
    std::function<bool()> freeze;              // reports its own failure
    std::function<void(const QString &)> say;  // the watcher's log
};

enum class AutoSleepTick {
    Restarted,       // the replaced program was exec'd (observable only with a test double)
    Disabled,        // auto-sleep is off in the profile
    NoTarget,        // nothing to freeze; looked up again next tick
    ClientAttached,  // in use: the idle count starts over
    Waiting,         // idle, but not long enough yet, or this episode's freeze was already tried
    Froze,           // the freeze was attempted; it may have failed
};

// One poll, pollSec after the one before it. The self-restart check comes first and nowhere else:
// a freeze and its mark finish in the tick that started them, and a replacement that lands
// meanwhile is taken by the next one.
AutoSleepTick runAutoSleepTick(SelfImageWatch &self, AutoSleepState &st, const AutoSleepOps &ops,
                               int pollSec);

}  // namespace remora
