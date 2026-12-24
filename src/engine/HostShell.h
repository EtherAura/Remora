#pragma once
#include <QString>
#include <QStringList>

class QProcess;

namespace remora {

// Blocking shell helpers for the workspace's image side: the library scan, prune, push and fetch.
// Each runs on a named host over ssh, or on this machine when the host is blank. Kept out of the
// GUI so their failure modes can be pinned offline (bd remora-7oih.3).

struct ShellResult {
    int rc;
    QString out;
    QString err = {};  // runShellRc's stderr; the two below keep theirs in `out`, which is a log
};

// Why a blank host cannot run anything on Windows: every caller's payload is a POSIX sh snippet,
// usually around docker, and Windows has neither — its docker host is always reached over ssh.
QString noLocalShellMessage();

// Wait for a started QProcess WITHOUT wedging the GUI when called on the main thread: off it,
// block plainly; on it, run a nested event loop that excludes user input (see the .cpp).
bool waitForProcess(QProcess &p, int timeoutMs);

// `cmd` under sh on `host` (ssh, the command fed over stdin so the login shell never parses it)
// or here. runShell returns stdout, empty on ANY failure; runShellRc returns the exit code and the
// two channels apart: `out` is stdout alone, which is what a caller may parse, and `err` is stderr,
// for diagnostics. ssh writes its own words there, and not only when it fails: from OpenSSH 10.1 on
// a connection that works can carry a warning (remora-uguj). The rc is 127 when nothing could be
// started, with the reason in `out`, 124 on a timeout and 128 on a crash.
QString runShell(const QString &host, const QString &cmd, int timeoutMs = 120000);
ShellResult runShellRc(const QString &host, const QString &cmd, int timeoutMs = 120000);

// ssh's stderr without its warning that the key exchange is not post-quantum: lines that start with
// "** ", advice about a connection that works and never the reason a command failed.
QString withoutSshWarning(const QString &err);

// The one line to show for a runShellRc that failed: ssh's own words when ssh is what failed (exit
// 255), else the command's, which its 2>&1 puts on stdout; the other channel when that one is
// silent, and "<what> exited <rc>" when both are. The lines of that channel are joined rather than
// one picked, because the reason can be any of them: a login banner comes before "Permission
// denied", and a jump host's "Could not resolve hostname" before "Connection closed".
QString failureLine(const ShellResult &r, const QString &what);

// One program run on `host` over ssh, or here when the host is blank — an ARGV, not a shell line,
// so the local side needs no sh at all. The far side runs it under /bin/sh -c (Spawner::sshArgv),
// which is what lets a pipeline stage keep its stdin for data.
struct HostCommand {
    QString host;
    QStringList argv;
};
// The argv actually started for `c`.
QStringList hostCommandArgv(const HostCommand &c);

// producer | consumer, piped by Qt (QProcess::setStandardOutputProcess) — what a local
// `sh -c "a | b"` did, without a local sh. The rc follows pipefail: the consumer's when it failed,
// else the producer's, so a producer that died half way never reads as a load of what it sent.
// `out` is the producer's stderr, then the consumer's merged output.
ShellResult runHostPipe(const HostCommand &producer, const HostCommand &consumer, int timeoutMs);

// GET `url` and stream the body into `consumer`'s stdin, never holding more than a few MiB of it:
// the http(s) half of a fetch, done with Qt rather than a local curl. Fails on any HTTP error
// status, so a 404 page is never handed to `docker load`.
ShellResult runHttpToHost(const QString &url, const HostCommand &consumer, int timeoutMs);

// GET `url` into memory, for small documents (a mirror's index.txt). Empty with *error set on any
// failure, including an HTTP error status.
QByteArray httpGetSmall(const QString &url, int timeoutMs, QString *error = nullptr);

}  // namespace remora
