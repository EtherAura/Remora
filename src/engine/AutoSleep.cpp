#include "engine/AutoSleep.h"

namespace remora {

AutoSleepTick runAutoSleepTick(SelfImageWatch &self, AutoSleepState &st, const AutoSleepOps &ops,
                               int pollSec) {
    // A failed exec keeps this process watching and tries the same file again next tick.
    switch (self.check()) {
    case SelfImageWatch::Outcome::Replaced:
        return AutoSleepTick::Restarted;
    case SelfImageWatch::Outcome::ExecFailed:
        if (self.lastErrno() != st.selfExecErr)
            ops.say(QStringLiteral("remora auto-sleep: could not start the replaced %1 (%2) — "
                                   "still watching from the running copy")
                        .arg(self.launchPath(), qt_error_string(self.lastErrno())));
        st.selfExecErr = self.lastErrno();
        break;
    default:
        st.selfExecErr = 0;
        break;
    }

    const std::optional<int> mins = ops.autoSleepMinutes();
    if (!mins || *mins <= 0) {  // disabled — stay resident so enabling applies live
        st.episode.reset();
        return AutoSleepTick::Disabled;
    }
    // Cached once found; macvlan auto-IP re-resolves after a miss.
    if (st.target.isEmpty()) st.target = ops.resolveTarget();
    if (st.target.isEmpty()) return AutoSleepTick::NoTarget;  // container gone; retry next tick
    if (ops.mirrorClients(st.target) > 0) {
        st.episode.reset();
        return AutoSleepTick::ClientAttached;
    }
    if (!st.episode.idle(pollSec, *mins)) return AutoSleepTick::Waiting;
    ops.say(QStringLiteral("no client for %1s — freezing '%2'")
                .arg(QString::number(st.episode.idleSec), ops.instance));
    ops.freeze();
    st.episode.markAttempted();  // even on failure; a client reset re-arms
    return AutoSleepTick::Froze;
}

}  // namespace remora
