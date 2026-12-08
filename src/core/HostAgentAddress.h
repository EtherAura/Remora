#pragma once
#include <QStandardPaths>
#include <QString>

// Where the host agent listens for this user, and where the link and `remora link` reach it
// (docs/PHONE_APP.md §3). On Linux a unix socket in $XDG_RUNTIME_DIR, which only this user can
// enter. On Windows a QLocalServer is a named pipe, and pipe names are machine-wide: the name
// carries the user (who cannot be signed in twice on a desktop Windows), and the agent's pipe
// admits only that user.

namespace remora {

inline QString hostAgentAddress() {
#ifdef Q_OS_WIN
    return QStringLiteral("remora-host-agent-%1").arg(qEnvironmentVariable("USERNAME"));
#else
    return QStandardPaths::writableLocation(QStandardPaths::RuntimeLocation) +
           QStringLiteral("/remora-host-agent/agent.sock");
#endif
}

}  // namespace remora
