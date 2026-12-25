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
    // A redeploy can change the address or port. A missed lookup says nothing about the
    // last target's idle stretch, so leave it intact.
    const QString target = ops.resolveTarget();
    if (target.isEmpty()) return AutoSleepTick::NoTarget;
    if (target != st.target) {
        st.target = target;
        st.episode.reset();
    }
    if (ops.mirrorClients(target) > 0) {
        st.episode.reset();
        return AutoSleepTick::ClientAttached;
    }
    if (!st.episode.idle(pollSec, *mins)) return AutoSleepTick::Waiting;
    ops.say(QStringLiteral("no client for %1s — freezing '%2'")
                .arg(QString::number(st.episode.idleSec), ops.instance));
    ops.freeze();
    st.episode.markAttempted();  // even on failure
    return AutoSleepTick::Froze;
}

}  // namespace remora
