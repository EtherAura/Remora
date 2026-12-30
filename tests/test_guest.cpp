// Remora's own Linux guest through its start, wait and stop (bd remora-26w7.1): the runner states
// issue #7 hit on Windows, offline. QEMU's monitor is a real loopback socket served by FakeQmp,
// and everything GuestVm runs (ssh-keygen, qemu-img, QEMU, the SSH/Docker probe) is GuestSpawner.
#include <QtTest>

#include <QDeadlineTimer>
#include <QDir>
#include <QElapsedTimer>
#include <QFile>
#include <QFileInfo>
#include <QJsonDocument>
#include <QJsonObject>
#include <QLockFile>
#include <QMutex>
#include <QRegularExpression>
#include <QScopeGuard>
#include <QSemaphore>
#include <QStandardPaths>
#include <QSysInfo>
#include <QTcpServer>
#include <QTcpSocket>
#include <QTemporaryDir>
#include <QThread>
#include <QTimer>

#include <atomic>
#include <functional>
#include <memory>
#include <vector>

#include "TestPlatform.h"
#include "core/ManagedHost.h"
#include "engine/GuestVm.h"

using namespace remora;

namespace {

const QString kQemu = QStringLiteral("fake-qemu-system-x86_64");
const QString kQemuImg = QStringLiteral("fake-qemu-img");
const ProcResult kDockerUp{0, {}, {}};
const ProcResult kRefused{255, {}, QStringLiteral(
    "ssh: connect to host 127.0.0.1 port 47022: Connection refused")};
const ProcResult kNoDaemon{1, {}, QStringLiteral(
    "Cannot connect to the Docker daemon at unix:///var/run/docker.sock. Is the docker daemon "
    "running?")};
const QString kBootedConsole = QStringLiteral(
    "[    1.204511] Run /sbin/init as init process\n * Starting sshd ... [ ok ]\n"
    " * Starting Docker Daemon ... [ ok ]\n");

// What a start says when another one of the same guest holds the lock.
const QString kUnderWay = QStringLiteral(
    "another start of Remora's Linux guest is under way: waiting for it");

QString fixture(const QString &name) {
    QFile f(sourcePath(QStringLiteral("tests/fixtures/") + name));
    return f.open(QIODevice::ReadOnly) ? QString::fromUtf8(f.readAll()) : QString();
}

int freePort() {
    QTcpServer s;
    return s.listen(QHostAddress::LocalHost, 0) ? s.serverPort() : 0;
}

// QEMU's monitor as GuestVm's qmp() meets it: a greeting, then a reply line per command. Its own
// thread, because qmp() blocks in waitForReadyRead on the test's. A powerdown or quit closes it,
// as the guest's exit closes QEMU's.
class FakeQmp : public QThread {
public:
    explicit FakeQmp(int port) : port_(port) {}
    ~FakeQmp() override {
        shutDown();
        quit();
        wait();
    }
    bool startListening() {
        start();
        QDeadlineTimer d(5000);
        while (state_.load() == Starting && !d.hasExpired()) QThread::msleep(1);
        return state_.load() == Listening;
    }
    // The guest is gone: the monitor closes, and every connection with it.
    void shutDown() {
        if (state_.load() != Listening) return;
        stopRequested_ = true;
        QDeadlineTimer d(5000);
        while (state_.load() == Listening && !d.hasExpired()) QThread::msleep(1);
    }
    std::function<void()> onConnect;  // on its thread, before the greeting; set before it listens
    bool staysUp = false;  // a powerdown or quit is answered and ignored; set before it listens
    bool listening() const { return state_.load() == Listening; }
    QStringList commands() const {
        QMutexLocker l(&mu_);
        return commands_;
    }

protected:
    void run() override {
        QTcpServer server;
        if (!server.listen(QHostAddress::LocalHost, quint16(port_))) {
            state_ = Failed;
            return;
        }
        const auto close = [&server, this] {
            server.close();
            for (QTcpSocket *s : server.findChildren<QTcpSocket *>()) s->disconnectFromHost();
            state_ = Closed;
        };
        connect(&server, &QTcpServer::newConnection, &server, [&server, close, this] {
            while (QTcpSocket *s = server.nextPendingConnection()) {
                if (onConnect) onConnect();
                s->write("{\"QMP\": {\"version\": {}, \"capabilities\": []}}\r\n");
                connect(s, &QTcpSocket::readyRead, s, [s, close, this] {
                    bool off = false;
                    while (s->canReadLine()) {
                        const QString cmd = QJsonDocument::fromJson(s->readLine())
                                                .object()
                                                .value(QStringLiteral("execute"))
                                                .toString();
                        {
                            QMutexLocker l(&mu_);
                            commands_ << cmd;
                        }
                        s->write("{\"return\": {}}\r\n");
                        off = off || (!staysUp && (cmd == QLatin1String("system_powerdown") ||
                                                   cmd == QLatin1String("quit")));
                    }
                    s->flush();
                    if (off) close();
                });
            }
        });
        QTimer poll;
        connect(&poll, &QTimer::timeout, &server, [close, this] {
            if (stopRequested_ && state_.load() == Listening) close();
        });
        poll.start(2);
        state_ = Listening;
        exec();
        if (state_.load() == Listening) close();
    }

private:
    enum { Starting, Listening, Closed, Failed };
    const int port_;
    std::atomic<int> state_{Starting};
    std::atomic<bool> stopRequested_{false};
    mutable QMutex mu_;
    QStringList commands_;
};

bool isDockerProbe(const QStringList &argv) {
    return argv.value(0) == QLatin1String("ssh") && argv.join(QLatin1Char(' ')).contains(
                                                         QLatin1String("docker info"));
}

// Everything GuestVm runs. A started QEMU opens its monitor on the port its argv names.
class GuestSpawner : public Spawner {
public:
    // scripted
    std::function<ProcResult(int timeoutMs)> probe = [](int) { return kDockerUp; };
    QList<bool> alive;          // detachedAlive answers in order, the last repeating (none: alive)
    bool qemuSpawns = true;     // false: the program could not be run at all
    bool qemuOpensMonitor = true;
    QString console = kBootedConsole;
    QString consoleAfterRetry;  // what the console holds once a second QEMU started (null: same)
    QString qemuLogTail;
    LocalOs os = kLocalOs;
    bool hasSsh = true;
    VirtualizationState virt;   // unknown, so a start does not depend on the machine running this
    int untimedHangMs = 1500;   // what an unbounded probe of a hung SSH session costs here

    // observed
    QStringList calls;
    QList<QStringList> qemuStarts;
    QList<int> probeTimeouts;
    int untimedProbes = 0;
    int virtAsked = 0;
    std::vector<std::unique_ptr<FakeQmp>> monitors;
    std::function<void(int probes)> onProbe;  // after each probe, e.g. to let the guest die
    // A provisioning command (ssh-keygen, qemu-img) this answers with provisionRc, by default
    // runTimed's 124: hung past its deadline and killed.
    std::function<bool(const QStringList &argv)> hangsProvision;
    int provisionRc = 124;
    QList<int> provisionTimeouts;  // the deadline each provisioning command was given
    int untimedProvision = 0;      // provisioning commands run with no deadline at all
    QStringList halfMade;          // the half-written files hangsProvision really left

    static bool isProvision(const QStringList &argv) {
        return argv.value(0) == QLatin1String("ssh-keygen") || argv.value(0) == kQemuImg;
    }

    ProcResult run(const QStringList &argv, const QMap<QString, QString> &,
                   const LineSink &) override {
        calls << argv.join(QLatin1Char(' '));
        if (isProvision(argv)) ++untimedProvision;
        if (isDockerProbe(argv)) {
            ++untimedProbes;
            const ProcResult r = probe(-1);
            if (r.rc == 124) QThread::msleep(untimedHangMs);
            return answered(argv, r);
        }
        if (argv.value(0) == QLatin1String("ssh-keygen")) {
            const QString key = QDir::fromNativeSeparators(argv.value(argv.indexOf("-f") + 1));
            write(key, "PRIVATE KEY\n");
            write(key + QStringLiteral(".pub"), "ssh-ed25519 AAAAC3NzaC1lZDI1NTE5 remora\n");
            return {};
        }
        if (argv.value(0) == kQemuImg) {
            const QString state = GuestVm::stateDir();
            for (const QString &a : argv) {
                const QString p = QDir::fromNativeSeparators(a);
                if (p.startsWith(state) && p.endsWith(QLatin1String(".qcow2"))) write(p, "QFI\xfb");
            }
            return {};
        }
        return {};
    }
    ProcResult runTimed(const QStringList &argv, int timeoutMs, const LineSink &onLine) override {
        if (!isDockerProbe(argv)) {
            const bool provision = isProvision(argv);
            if (provision) {
                provisionTimeouts << timeoutMs;
                if (hangsProvision && hangsProvision(argv)) {
                    calls << argv.join(QLatin1Char(' '));
                    // What a tool killed part-way leaves: its output, half written.
                    const QString state = GuestVm::stateDir();
                    const auto leave = [this](const QString &p) {
                        write(p, "partial");
                        if (QFileInfo::exists(p)) halfMade << p;
                    };
                    for (const QString &a : argv) {
                        const QString p = QDir::fromNativeSeparators(a);
                        if (!p.startsWith(state)) continue;
                        leave(p);
                        if (argv.value(0) == QLatin1String("ssh-keygen"))
                            leave(p + QStringLiteral(".pub"));
                    }
                    return ProcResult{provisionRc, {}, QStringLiteral("fake provisioning failure")};
                }
            }
            const int before = untimedProvision;
            const ProcResult r = run(argv, {}, onLine);
            if (provision) untimedProvision = before;  // it came through here, with a deadline
            return r;
        }
        calls << argv.join(QLatin1Char(' '));
        probeTimeouts << timeoutMs;
        const ProcResult r = probe(timeoutMs);
        if (r.rc == 124) QThread::msleep(qMax(0, timeoutMs));  // a hung session spends it all
        return answered(argv, r);
    }
    Detached spawnDetached(const QStringList &argv, const QMap<QString, QString> &) override {
        calls << QStringLiteral("DETACH ") + argv.join(QLatin1Char(' '));
        if (argv.value(0) != kQemu) return Detached{9000 + int(calls.size()), {}};
        if (!qemuSpawns) return {};
        qemuStarts << argv;
        // What QEMU leaves on disk: the guest's serial console, and its own stderr.
        writeConsole();
        write(qemuLog(int(qemuStarts.size())), qemuLogTail.toUtf8());
        if (qemuOpensMonitor) {
            const QRegularExpressionMatch m = QRegularExpression(QStringLiteral(
                "^tcp:127\\.0\\.0\\.1:(\\d+),")).match(argv.value(argv.indexOf("-qmp") + 1));
            monitors.push_back(std::make_unique<FakeQmp>(m.captured(1).toInt()));
            if (!monitors.back()->startListening()) qWarning("the fake monitor could not listen");
        }
        return Detached{4242 + int(qemuStarts.size()) - 1, qemuLog(int(qemuStarts.size()))};
    }
    bool detachedAlive(const Detached &) override {
        return alive.isEmpty() ? true : alive.size() > 1 ? alive.takeFirst() : alive.first();
    }
    std::function<void(int ms)> onWait;  // at each wait, with the time asked for
    void waitMs(int ms) override {
        if (onWait) onWait(ms);
        QThread::msleep(1);
    }
    LocalOs localOs() const override { return os; }
    QString findExecutable(const QString &name) override {
        return name == QLatin1String("ssh") && hasSsh ? QStringLiteral("C:/Windows/System32/OpenSSH/ssh.exe")
                                                       : QString();
    }
    VirtualizationState virtualization() override {
        ++virtAsked;
        return virt;
    }

    int probes() const { return untimedProbes + int(probeTimeouts.size()); }
    QStringList monitorCommands() const {
        QStringList all;
        for (const auto &m : monitors) all += m->commands();
        return all;
    }
    static QString qemuLog(int start) {
        return GuestVm::stateDir() + QStringLiteral("/qemu-%1.log").arg(start);
    }
    void writeConsole() const {
        write(GuestVm::stateDir() + QStringLiteral("/console.log"),
              (qemuStarts.size() >= 2 && !consoleAfterRetry.isNull() ? consoleAfterRetry : console)
                  .toUtf8());
    }

private:
    // A probe that asks for a word back gets it, as from a real shell.
    ProcResult answered(const QStringList &argv, ProcResult r) {
        if (r.rc == 0 && argv.last().contains(QLatin1String("echo ok"))) r.out = QStringLiteral("ok\n");
        if (onProbe) onProbe(probes());
        return r;
    }
    static void write(const QString &path, const QByteArray &body) {
        QFile f(path);
        if (f.open(QIODevice::WriteOnly)) f.write(body);
    }
};

// The whole reason for a Windows Hypervisor Platform that is off, with or without its sentence
// about the PC's firmware.
QString platformOffReason(bool firmware) {
    return QStringLiteral(
               "Remora runs Android in a small Linux virtual machine of its own, and Windows lets it "
               "use the processor's virtualization only through the Windows Hypervisor Platform, "
               "which is not available. Turn it on in Settings > System > Optional features > More "
               "Windows features > Windows Hypervisor Platform (or, as administrator: dism /online "
               "/enable-feature /featurename:HypervisorPlatform /all), then restart Windows. ") +
           (firmware ? QStringLiteral("If it is already on, virtualization (Intel VT-x or AMD-V) is "
                                      "turned off in the PC's firmware settings. ")
                     : QString()) +
           QStringLiteral(
               "guest_accel=tcg runs the guest without it, for testing only: Android boots and its "
               "apps can be listed, but the mirror cannot show the screen.");
}
const QString kCpuOffReason = QStringLiteral(
    "Remora runs Android in a small Linux virtual machine of its own, and the processor's "
    "virtualization, which that needs, is turned off in this PC's firmware. Turn on Intel VT-x or "
    "AMD-V (often called SVM) in the PC's firmware (BIOS/UEFI) settings, then start Remora again.");
const QString kTcgRemark = QStringLiteral(
    "off, but the last start used guest_accel=tcg, which does not need it. ");

ResolvedConfig guestConfig(const QString &accel = QStringLiteral("kvm")) {
    ResolvedConfig rc;
    rc.guestAccel = accel;
    rc.guestMemoryMb = 2048;
    rc.guestCpus = 2;
    return rc;
}

struct Log {
    QStringList lines;
    LineSink sink() {
        return [this](const QString &, const QString &text) { lines << text; };
    }
    bool says(const QString &text) const {
        for (const QString &l : lines)
            if (l.contains(text)) return true;
        return false;
    }
    QStringList steps() const {
        QStringList s;
        for (const QString &l : lines)
            if (l.startsWith(QLatin1String("guest start: "))) s << l;
        return s;
    }
};

QJsonObject stateJson() {
    QFile f(GuestVm::stateDir() + QStringLiteral("/state.json"));
    return f.open(QIODevice::ReadOnly) ? QJsonDocument::fromJson(f.readAll()).object()
                                       : QJsonObject();
}

}  // namespace

class TestGuest : public QObject {
    Q_OBJECT

    QTemporaryDir image_;
    int qmpPort_ = 0, sshPort_ = 0, adbPort_ = 0;

    // A free block for this test, recorded where a previous start would have left it, so no test
    // depends on the default ports being free on the machine running the suite. A QVERIFY that fails
    // in a helper leaves only the helper, so every caller of this and of the seed helpers checks.
    void reserveBlock(qint64 pid = 0, const QString &accel = QString()) {
        qmpPort_ = freePort();
        sshPort_ = freePort();
        adbPort_ = freePort();
        QVERIFY(qmpPort_ && sshPort_ && adbPort_);
        QJsonObject o;
        o.insert(QStringLiteral("pid"), pid);
        o.insert(QStringLiteral("qmpPort"), qmpPort_);
        o.insert(QStringLiteral("sshPort"), sshPort_);
        o.insert(QStringLiteral("adbLocalFirst"), adbPort_);
        o.insert(QStringLiteral("adbCount"), 1);
        o.insert(QStringLiteral("accel"), accel);
        if (pid) {
            o.insert(QStringLiteral("imageSha"), QStringLiteral("5ca1ab1e"));
            o.insert(QStringLiteral("imageDir"), image_.path());
            o.insert(QStringLiteral("qemuLog"), GuestSpawner::qemuLog(1));
        }
        QVERIFY(QDir().mkpath(GuestVm::stateDir()));
        QFile f(GuestVm::stateDir() + QStringLiteral("/state.json"));
        QVERIFY(f.open(QIODevice::WriteOnly));
        f.write(QJsonDocument(o).toJson());
    }

    // A guest some earlier Remora process started and left running: its disks, keys and state,
    // and QEMU's monitor answering on the recorded port.
    void seedRunningGuest(GuestSpawner &sp, qint64 pid, const QString &accel) {
        reserveBlock(pid, accel);
        if (QTest::currentTestFailed()) return;
        for (const char *f : {"data.qcow2", "system-overlay.qcow2", "client", "client.pub"}) {
            QFile file(GuestVm::stateDir() + QLatin1Char('/') + QLatin1String(f));
            QVERIFY(file.open(QIODevice::WriteOnly));
        }
        sp.writeConsole();
        sp.monitors.push_back(std::make_unique<FakeQmp>(qmpPort_));
        QVERIFY(sp.monitors.back()->startListening());
    }

    static void forget() {
        QDir(GuestVm::stateDir()).removeRecursively();
        forgetManagedHost(guestAlias());
    }

private slots:
    void initTestCase() {
        QStandardPaths::setTestModeEnabled(true);
        QVERIFY2(GuestVm::stateDir().contains(QLatin1String("qttest")),
                 "QStandardPaths test mode is not in effect: these tests would replace the real "
                 "guest's state.json");
        QVERIFY(image_.isValid());
        const auto put = [this](const char *name, const QByteArray &body) {
            QFile f(image_.filePath(QLatin1String(name)));
            QVERIFY(f.open(QIODevice::WriteOnly));
            f.write(body);
        };
        put("vmlinuz", "kernel");
        put("system.qcow2", "QFI\xfb");
        put("cmdline", "console=ttyS0 quiet root=/dev/vda rw\n");
        put("manifest.txt", "Alpine 3.22, kernel 6.18.63\n5ca1ab1e  system.qcow2\n");
        qputenv("REMORA_GUEST_IMAGE_DIR", image_.path().toLocal8Bit());
        qputenv("REMORA_GUEST_QEMU", kQemu.toLocal8Bit());
        qputenv("REMORA_GUEST_QEMU_IMG", kQemuImg.toLocal8Bit());
        qunsetenv("REMORA_GUEST_VIDEO_PROTOTYPE");
        QVERIFY(!fixture(QStringLiteral("guest_console_xsave_panic.txt")).isEmpty());
    }
    void init() {
        forget();
        qputenv("REMORA_GUEST_IMAGE_DIR", image_.path().toLocal8Bit());
    }
    void cleanup() { forget(); }

    // Before the first Connect there is an image to start from and nothing else, and the runner
    // must say so rather than call a guest it never asked about running.
    void stoppedGuestReportsStoppedWithoutProbing() {
        GuestSpawner sp;
        reserveBlock();
        if (QTest::currentTestFailed()) return;
        GuestVm vm(sp);
        const GuestVm::Status st = vm.status();
        QVERIFY(st.shipped);
        QVERIFY(!st.provisioned);
        QVERIFY(!st.running);
        QCOMPARE(st.pid, qint64(0));
        QCOMPARE(st.image, QStringLiteral("Alpine 3.22, kernel 6.18.63"));
        QVERIFY(!vm.isReady());
        QCOMPARE(sp.probes(), 0);  // no monitor, no ssh: a stopped guest costs one refused connect
        QVERIFY(sp.qemuStarts.isEmpty());
    }

    // Connect with the guest stopped: provision it, start QEMU once, and wait for SSH and Docker
    // through the refusals of a guest that is still booting.
    void stoppedGuestStartsOnceAndWaitsForDocker() {
        GuestSpawner sp;
        reserveBlock();
        if (QTest::currentTestFailed()) return;
        int asked = 0;
        sp.probe = [&asked](int) { return ++asked <= 2 ? kRefused : kDockerUp; };
        Log log;
        const StepResult r = GuestVm(sp, 30000).ensureRunning(guestConfig(), log.sink());
        QVERIFY2(r.ok, qPrintable(r.detail + QLatin1Char('\n') + r.stderrTail));
        QCOMPARE(r.detail, QStringLiteral("guest running (kvm)"));
        QCOMPARE(sp.qemuStarts.size(), 1);
        QCOMPARE(sp.probes(), 3);
        QCOMPARE(sp.untimedProbes, 0);
        // Both keys and both disks, each under the provisioning deadline and none without one.
        QCOMPARE(sp.provisionTimeouts, (QList<int>{60000, 60000, 60000, 60000}));
        QCOMPARE(sp.untimedProvision, 0);
        QVERIFY(log.says(QStringLiteral("starting Remora's Linux guest (kvm, 2048 MB, 2 CPUs)")));

        const QJsonObject st = stateJson();
        QCOMPARE(st.value(QStringLiteral("pid")).toInteger(), qint64(4242));
        QCOMPARE(st.value(QStringLiteral("qmpPort")).toInt(), qmpPort_);
        QCOMPARE(st.value(QStringLiteral("qemuLog")).toString(), GuestSpawner::qemuLog(1));
        const auto h = managedHost(guestAlias());
        QVERIFY(h.has_value());
        QCOMPARE(h->sshPort, sshPort_);
        QCOMPARE(h->adbLocalFirst, adbPort_);

        const GuestVm::Status status = GuestVm(sp).status();
        QVERIFY(status.provisioned);
        QVERIFY(status.running);
        QCOMPARE(status.pid, qint64(4242));
        QCOMPARE(status.accel, QStringLiteral("kvm"));
    }

    // A healthy guest left running by an earlier process (the GUI reopened, the CLI after the
    // GUI) is used as it is: one monitor probe, one Docker probe, and the same QEMU.
    void reopenedRunnerReusesTheRunningGuest() {
        GuestSpawner sp;
        seedRunningGuest(sp, 7331, QStringLiteral("whpx"));
        if (QTest::currentTestFailed()) return;
        GuestVm::registerFromState();
        const auto h = managedHost(guestAlias());
        QVERIFY(h.has_value());
        QCOMPARE(h->sshPort, sshPort_);
        QCOMPARE(h->accelerator, QStringLiteral("whpx"));

        GuestVm vm(sp);
        const GuestVm::Status st = vm.status();
        QVERIFY(st.running);
        QCOMPARE(st.pid, qint64(7331));
        QVERIFY(vm.isReady());
        const StepResult r = vm.ensureRunning(guestConfig(QStringLiteral("whpx")), {});
        QVERIFY2(r.ok, qPrintable(r.detail));
        QCOMPARE(r.detail, QStringLiteral("guest running (whpx)"));
        QVERIFY(sp.qemuStarts.isEmpty());
        QCOMPARE(sp.probes(), 2);  // isReady's and ensureRunning's
        QCOMPARE(stateJson().value(QStringLiteral("pid")).toInteger(), qint64(7331));
    }

    // Nothing was ever provisioned. A host whose docker is its own daemon gets no alias, or a
    // remote profile's target would be moved onto the guest's loopback ports; a host whose docker
    // is the guest registers it with the default ports, so the alias resolves before the first
    // Connect has written any state.
    void registerFromStateWithoutStateOnlyOnAGuestHost() {
        const QString state = GuestVm::stateDir() + QStringLiteral("/state.json");
        const bool platform = localDockerIsGuest();
        {
            ScopedLocalDockerIsGuest notGuest(false);
            QVERIFY(!QFileInfo::exists(state));
            GuestVm::registerFromState();
            QVERIFY(!managedHost(guestAlias()).has_value());
            QVERIFY(!QFileInfo::exists(state));
        }
        QCOMPARE(localDockerIsGuest(), platform);
        forgetManagedHost(guestAlias());
        {
            ScopedLocalDockerIsGuest guest(true);
            QVERIFY(!QFileInfo::exists(state));
            GuestVm::registerFromState();
            const auto h = managedHost(guestAlias());
            QVERIFY(h.has_value());
            QCOMPARE(h->alias, guestAlias());
            QCOMPARE(h->user, QStringLiteral("remora"));
            QVERIFY(h->sshPort > 0);
            QVERIFY(h->adbLocalFirst > 0);
            QVERIFY(h->adbCount > 0);
            QVERIFY(!QFileInfo::exists(state));  // registering reads the defaults, writes nothing
        }
        QCOMPARE(localDockerIsGuest(), platform);
        forgetManagedHost(guestAlias());
        QVERIFY(!managedHost(guestAlias()).has_value());
    }

    // QEMU answers but Docker in it never does: no second QEMU, a wait that ends on its budget,
    // and Docker's own words in the failure.
    void dockerUnavailableFailsWithinTheBudget() {
        GuestSpawner sp;
        sp.console = kBootedConsole;
        seedRunningGuest(sp, 7331, QStringLiteral("kvm"));
        if (QTest::currentTestFailed()) return;
        sp.probe = [](int) { return kNoDaemon; };
        GuestVm vm(sp, 400);
        QVERIFY(!vm.isReady());
        QVERIFY(vm.status().running);

        QElapsedTimer t;
        t.start();
        const StepResult r = vm.ensureRunning(guestConfig(), {});
        const qint64 took = t.elapsed();
        QVERIFY(!r.ok);
        QVERIFY2(r.detail.startsWith(QLatin1String(
                     "guest start failed at step \"Docker reachable\": "
                     "SSH and Docker did not become ready in the Linux guest within")),
                 qPrintable(r.detail));
        QVERIFY2(r.stderrTail.contains(QLatin1String("SSH/Docker: Cannot connect to the Docker "
                                                     "daemon")),
                 qPrintable(r.stderrTail));
        QVERIFY(r.stderrTail.contains(QLatin1String("Linux console:\n")));
        QVERIFY(r.stderrTail.contains(QLatin1String("Starting Docker Daemon")));
        QVERIFY(sp.qemuStarts.isEmpty());
        // Here and in the other waits below, the clock only shows that the wait ends; the probes'
        // deadlines are the real bound. The room is generous because Windows does not refuse a
        // closed local port at once, so each question to QEMU's monitor can last its whole
        // timeout, and because a test runner may be slow.
        QVERIFY2(took < 400 + 20000, qPrintable(QString::number(took)));
        QCOMPARE(sp.untimedProbes, 0);
    }

    // An SSH session that connects and then never answers (issue #7's "Starting" forever): every
    // probe carries a deadline inside the budget, and the whole wait ends with it.
    void hungSshProbeIsBoundedByTheBudget() {
        GuestSpawner sp;
        reserveBlock();
        if (QTest::currentTestFailed()) return;
        sp.probe = [](int) { return ProcResult{124, {}, {}}; };
        const int budget = 600;
        QElapsedTimer t;
        t.start();
        const StepResult r = GuestVm(sp, budget).ensureRunning(guestConfig(), {});
        const qint64 took = t.elapsed();
        QVERIFY(!r.ok);
        QCOMPARE(sp.untimedProbes, 0);
        QVERIFY(!sp.probeTimeouts.isEmpty());
        int spent = 0;
        for (int ms : sp.probeTimeouts) {
            QVERIFY2(ms >= 1 && ms <= 8000, qPrintable(QString::number(ms)));
            spent += ms;
        }
        QVERIFY2(spent <= budget + 50, qPrintable(QString::number(spent)));
        QVERIFY2(took < budget + 20000, qPrintable(QString::number(took)));
        QVERIFY2(r.detail.startsWith(QLatin1String("guest start failed at step \"SSH reachable\": "
                                                   "SSH and Docker did not become ready")),
                 qPrintable(r.detail));
        QVERIFY2(r.stderrTail.contains(QLatin1String(
                     "The SSH and Docker readiness check timed out.")),
                 qPrintable(r.stderrTail));
        QCOMPARE(sp.qemuStarts.size(), 1);
    }

    // QEMU that exits before the guest exists says why in the user's words where it can.
    void launcherExitIsExplained_data() {
        QTest::addColumn<QString>("accel");
        QTest::addColumn<QString>("qemuLog");
        QTest::addColumn<QString>("expected");
        QTest::newRow("no WHPX") << QStringLiteral("whpx")
            << QStringLiteral("qemu-system-x86_64: -accel whpx: failed to "
                              "initialize whpx: No space left on device\n")
            << QStringLiteral("Windows Hypervisor Platform");
        QTest::newRow("no accelerator") << QStringLiteral("whpx")
            << QStringLiteral("qemu-system-x86_64: No accelerator found!\n")
            << QStringLiteral("Windows Hypervisor Platform");
        QTest::newRow("no KVM") << QStringLiteral("kvm")
            << QStringLiteral("Could not access KVM kernel module: Permission denied\n"
                              "qemu-system-x86_64: failed to initialize kvm: Permission denied\n")
            << QStringLiteral("QEMU cannot use KVM here");
        QTest::newRow("anything else") << QStringLiteral("kvm")
            << QStringLiteral("qemu-system-x86_64: -drive file=data.qcow2: Could not open: "
                              "Permission denied\n")
            << QStringLiteral("the guest's QEMU exited at once");
    }
    void launcherExitIsExplained() {
        QFETCH(QString, accel);
        QFETCH(QString, qemuLog);
        QFETCH(QString, expected);
        GuestSpawner sp;
        reserveBlock();
        if (QTest::currentTestFailed()) return;
        sp.qemuOpensMonitor = false;
        sp.alive = {false};
        sp.qemuLogTail = qemuLog;
        Log log;
        const StepResult r = GuestVm(sp, 5000).ensureRunning(guestConfig(accel), log.sink());
        QVERIFY(!r.ok);
        QVERIFY2(r.detail.startsWith(QLatin1String("guest start failed at step \"QEMU started\": ")),
                 qPrintable(r.detail));
        QVERIFY2(r.detail.contains(expected), qPrintable(r.detail));
        // The steps before it passed and said so; QEMU's own never did.
        QVERIFY(log.says(QStringLiteral("guest start: guest files present: ok")));
        QVERIFY(log.says(QStringLiteral("guest start: guest disks and keys ready: ok")));
        QVERIFY(!log.says(QStringLiteral("guest start: QEMU started: ok")));
        QCOMPARE(r.stderrTail, qemuLog.trimmed());
        QCOMPARE(sp.qemuStarts.size(), 1);
        QCOMPARE(sp.probes(), 0);
        QVERIFY(!GuestVm(sp).status().running);
    }

    // QEMU that starts and then dies while Linux boots ends the wait at once, with what QEMU,
    // SSH and the console last said.
    void guestThatStopsWhileBootingEndsTheWait() {
        GuestSpawner sp;
        reserveBlock();
        if (QTest::currentTestFailed()) return;
        sp.probe = [](int) { return kRefused; };
        sp.qemuLogTail = QStringLiteral("qemu-system-x86_64: terminating on signal 15\n");
        sp.console = QStringLiteral("[    0.912345] EXT4-fs (vda): mounted filesystem\n");
        sp.alive = {true, false};  // alive at the start check, gone at the first probe's
        sp.onProbe = [&sp](int n) {
            if (n == 1) sp.monitors.back()->shutDown();
        };
        QElapsedTimer t;
        t.start();
        const StepResult r = GuestVm(sp, 60000).ensureRunning(guestConfig(), {});
        QVERIFY(!r.ok);
        QCOMPARE(r.detail, QStringLiteral("guest start failed at step \"SSH reachable\": "
                                          "the guest stopped while booting"));
        QVERIFY(t.elapsed() < 10000);
        QCOMPARE(sp.probes(), 1);
        QVERIFY(r.stderrTail.contains(QLatin1String("SSH/Docker: ssh: connect to host")));
        QVERIFY(r.stderrTail.contains(QLatin1String("QEMU:\nqemu-system-x86_64: terminating")));
        QVERIFY(r.stderrTail.contains(QLatin1String("Linux console:\n[    0.912345] EXT4-fs")));
        QCOMPARE(sp.qemuStarts.size(), 1);
    }

    // Issue #7: the WHPX guest's kernel panics in XSAVE setup. Power it off and start it once
    // more with XSAVE disabled, which boots.
    void xsavePanicRetriesOnceWithXsaveDisabled() {
        GuestSpawner sp;
        reserveBlock();
        if (QTest::currentTestFailed()) return;
        sp.console = fixture(QStringLiteral("guest_console_xsave_panic.txt"));
        sp.consoleAfterRetry = kBootedConsole;
        sp.probe = [&sp](int) { return sp.qemuStarts.size() >= 2 ? kDockerUp : kRefused; };
        Log log;
        const StepResult r =
            GuestVm(sp, 30000).ensureRunning(guestConfig(QStringLiteral("whpx")), log.sink());
        QVERIFY2(r.ok, qPrintable(r.detail + QLatin1Char('\n') + r.stderrTail));
        QCOMPARE(sp.qemuStarts.size(), 2);
        const auto append = [&sp](int i) {
            return sp.qemuStarts[i].value(sp.qemuStarts[i].indexOf("-append") + 1);
        };
        QVERIFY(!append(0).contains(QLatin1String("clearcpuid=xsave ")) &&
                !append(0).endsWith(QLatin1String("clearcpuid=xsave")));
        QVERIFY(append(1).endsWith(QLatin1String(" clearcpuid=xsave")));
        // The panic says nothing about the interrupt controller: the retry keeps WHPX's own.
        for (int i = 0; i < 2; ++i)
            QCOMPARE(sp.qemuStarts[i].value(sp.qemuStarts[i].indexOf("-accel") + 1),
                     QStringLiteral("whpx"));
        QVERIFY(sp.monitorCommands().contains(QStringLiteral("system_powerdown")));
        QVERIFY(log.says(QStringLiteral("Retrying WHPX with XSAVE disabled")));
        QVERIFY(!stateJson().contains(QStringLiteral("qemuIrqchipFor")));
        QCOMPARE(stateJson().value(QStringLiteral("pid")).toInteger(), qint64(4243));
        QCOMPARE(stateJson().value(QStringLiteral("qemuLog")).toString(), GuestSpawner::qemuLog(2));
    }

    // The retry is one retry: a guest that panics with XSAVE off too fails, with the console.
    void xsavePanicThatRecursFailsAfterOneRetry() {
        GuestSpawner sp;
        reserveBlock();
        if (QTest::currentTestFailed()) return;
        sp.console = fixture(QStringLiteral("guest_console_xsave_panic.txt"));
        sp.probe = [](int) { return kRefused; };
        const StepResult r =
            GuestVm(sp, 30000).ensureRunning(guestConfig(QStringLiteral("whpx")), {});
        QVERIFY(!r.ok);
        QCOMPARE(r.detail, QStringLiteral("guest start failed at step \"SSH reachable\": "
                                          "the Linux guest still panicked during CPU "
                                          "initialization with XSAVE disabled"));
        QVERIFY(r.stderrTail.contains(QLatin1String("fpu__init_system_xstate+0x1507/0x1630")));
        QCOMPARE(sp.qemuStarts.size(), 2);
    }

    // The same console under KVM is not the WHPX fault the retry is for: no retry, and the wait
    // ends on its budget rather than in a loop of restarts.
    void xsavePanicUnderKvmIsNotRetried() {
        GuestSpawner sp;
        reserveBlock();
        if (QTest::currentTestFailed()) return;
        sp.console = fixture(QStringLiteral("guest_console_xsave_panic.txt"));
        sp.probe = [](int) { return kRefused; };
        const StepResult r = GuestVm(sp, 300).ensureRunning(guestConfig(), {});
        QVERIFY(!r.ok);
        QCOMPARE(sp.qemuStarts.size(), 1);
        QVERIFY(!sp.monitorCommands().contains(QStringLiteral("system_powerdown")));
        QVERIFY(r.stderrTail.contains(QLatin1String("Kernel panic - not syncing")));
    }

    // WHPX starts on its own interrupt controller. A guest that never answers SSH on it within
    // half the budget is powered off and started once more on QEMU's, as every guest was before,
    // and the state remembers which image needed that.
    void whpxGuestThatNeverAnswersRetriesWithQemusInterruptController() {
        GuestSpawner sp;
        reserveBlock();
        if (QTest::currentTestFailed()) return;
        sp.probe = [&sp](int) { return sp.qemuStarts.size() >= 2 ? kDockerUp : kRefused; };
        Log log;
        const StepResult r =
            GuestVm(sp, 400).ensureRunning(guestConfig(QStringLiteral("whpx")), log.sink());
        QVERIFY2(r.ok, qPrintable(r.detail + QLatin1Char('\n') + r.stderrTail));
        QCOMPARE(sp.qemuStarts.size(), 2);
        const auto arg = [&sp](int i, const char *name) {
            return sp.qemuStarts[i].value(sp.qemuStarts[i].indexOf(QLatin1String(name)) + 1);
        };
        QCOMPARE(arg(0, "-accel"), QStringLiteral("whpx"));
        QCOMPARE(arg(0, "-cpu"), QStringLiteral("max,vmx=off,svm=off"));
        QCOMPARE(arg(1, "-accel"), QStringLiteral("whpx,kernel-irqchip=off"));
        QCOMPARE(arg(1, "-cpu"), QStringLiteral("max"));
        QVERIFY(sp.monitorCommands().contains(QStringLiteral("system_powerdown")));
        QVERIFY(log.says(QStringLiteral("starting Remora's Linux guest (whpx, 2048 MB, 2 CPUs)")));
        QVERIFY(log.says(QStringLiteral("Retrying with QEMU's")));
        QVERIFY(log.says(QStringLiteral("starting Remora's Linux guest (whpx with QEMU's interrupt "
                                        "controller, 2048 MB, 2 CPUs)")));
        QCOMPARE(stateJson().value(QStringLiteral("imageSha")).toString(),
                 QStringLiteral("5ca1ab1e"));
        QCOMPARE(stateJson().value(QStringLiteral("qemuIrqchipFor")).toString(),
                 QStringLiteral("5ca1ab1e"));

        // The next start of the same image does not spend that wait again.
        sp.monitors.back()->shutDown();
        GuestSpawner again;
        const StepResult second =
            GuestVm(again, 400).ensureRunning(guestConfig(QStringLiteral("whpx")), {});
        QVERIFY2(second.ok, qPrintable(second.detail));
        QCOMPARE(again.qemuStarts.size(), 1);
        QCOMPARE(again.qemuStarts[0].value(again.qemuStarts[0].indexOf("-accel") + 1),
                 QStringLiteral("whpx,kernel-irqchip=off"));
        again.monitors.back()->shutDown();

        // A system reset forgets it, as an updated image does: the next start tries WHPX's own
        // controller again.
        GuestSpawner reset;
        reset.alive = {false, true};  // the guest was powered off above, and its QEMU went with it
        QVERIFY(GuestVm(reset, 400).resetSystem({}).ok);
        QVERIFY(!stateJson().contains(QStringLiteral("qemuIrqchipFor")));
        const StepResult third =
            GuestVm(reset, 400).ensureRunning(guestConfig(QStringLiteral("whpx")), {});
        QVERIFY2(third.ok, qPrintable(third.detail));
        QCOMPARE(reset.qemuStarts.size(), 1);
        QCOMPARE(reset.qemuStarts[0].value(reset.qemuStarts[0].indexOf("-accel") + 1),
                 QStringLiteral("whpx"));
    }

    // QEMU that stops before Linux answers is the other way that controller fails: the BIOS
    // resets the guest. It is retried the same way, without waiting out half the budget.
    void whpxGuestThatStopsWhileBootingRetriesWithQemusInterruptController() {
        GuestSpawner sp;
        reserveBlock();
        if (QTest::currentTestFailed()) return;
        sp.probe = [&sp](int) { return sp.qemuStarts.size() >= 2 ? kDockerUp : kRefused; };
        sp.alive = {true, false, true};  // the start check, the first probe's, then the retry
        sp.onProbe = [&sp](int n) {
            if (n == 1) sp.monitors.back()->shutDown();
        };
        QElapsedTimer t;
        t.start();
        const StepResult r =
            GuestVm(sp, 60000).ensureRunning(guestConfig(QStringLiteral("whpx")), {});
        QVERIFY2(r.ok, qPrintable(r.detail + QLatin1Char('\n') + r.stderrTail));
        QVERIFY(t.elapsed() < 20000);
        QCOMPARE(sp.qemuStarts.size(), 2);
        QCOMPARE(sp.qemuStarts[1].value(sp.qemuStarts[1].indexOf("-accel") + 1),
                 QStringLiteral("whpx,kernel-irqchip=off"));
    }

    // WHPX that refuses to set that controller up ends QEMU at once, in words that otherwise
    // read as a missing hypervisor. QEMU's controller is tried before anything is said about it.
    void whpxThatRefusesItsInterruptControllerRetriesWithQemus() {
        GuestSpawner sp;
        reserveBlock();
        if (QTest::currentTestFailed()) return;
        sp.qemuLogTail = QStringLiteral(
            "qemu-system-x86_64: WHPX: Failed to enable nested virtualization, hr=80070057\n"
            "qemu-system-x86_64: -accel whpx: failed to initialize whpx: Invalid argument\n");
        sp.qemuOpensMonitor = false;  // a QEMU that exited answers on no port
        sp.alive = {false, true};     // gone at the first start check, alive from the retry's on
        Log log;
        const StepResult r =
            GuestVm(sp, 30000).ensureRunning(guestConfig(QStringLiteral("whpx")), log.sink());
        QVERIFY2(r.ok, qPrintable(r.detail + QLatin1Char('\n') + r.stderrTail));
        QCOMPARE(sp.qemuStarts.size(), 2);
        QCOMPARE(sp.qemuStarts[1].value(sp.qemuStarts[1].indexOf("-accel") + 1),
                 QStringLiteral("whpx,kernel-irqchip=off"));
        QVERIFY(log.says(QStringLiteral("Retrying with QEMU's")));
        QCOMPARE(stateJson().value(QStringLiteral("qemuIrqchipFor")).toString(),
                 QStringLiteral("5ca1ab1e"));
    }

    // One retry: a guest that does not answer on QEMU's controller either fails as it always
    // did, and nothing is remembered about an image that booted on neither.
    void whpxGuestThatAnswersOnNeitherControllerFails() {
        GuestSpawner sp;
        reserveBlock();
        if (QTest::currentTestFailed()) return;
        sp.probe = [](int) { return kRefused; };
        const StepResult r =
            GuestVm(sp, 400).ensureRunning(guestConfig(QStringLiteral("whpx")), {});
        QVERIFY(!r.ok);
        QVERIFY2(r.detail.startsWith(QLatin1String(
                     "guest start failed at step \"SSH reachable\": SSH and Docker did not "
                     "become ready in the Linux guest within")),
                 qPrintable(r.detail));
        QCOMPARE(sp.qemuStarts.size(), 2);
        QVERIFY(!stateJson().contains(QStringLiteral("qemuIrqchipFor")));
    }

    // A guest that answers SSH booted: Docker being slow in it is not the interrupt
    // controller's doing, and restarting the guest would not help.
    void whpxGuestWhoseDockerIsSlowIsNotRestarted() {
        GuestSpawner sp;
        reserveBlock();
        if (QTest::currentTestFailed()) return;
        sp.probe = [](int) { return kNoDaemon; };
        const StepResult r =
            GuestVm(sp, 400).ensureRunning(guestConfig(QStringLiteral("whpx")), {});
        QVERIFY(!r.ok);
        QVERIFY2(r.detail.contains(QLatin1String("\"Docker reachable\"")), qPrintable(r.detail));
        QCOMPARE(sp.qemuStarts.size(), 1);
    }

    // A guest this process did not start is never restarted for it: which controller it runs on
    // is not known, and somebody is using it.
    void runningWhpxGuestIsNotRestartedForItsInterruptController() {
        GuestSpawner sp;
        seedRunningGuest(sp, 7331, QStringLiteral("whpx"));
        if (QTest::currentTestFailed()) return;
        sp.probe = [](int) { return kRefused; };
        const StepResult r =
            GuestVm(sp, 400).ensureRunning(guestConfig(QStringLiteral("whpx")), {});
        QVERIFY(!r.ok);
        QVERIFY(sp.qemuStarts.isEmpty());
        QVERIFY(!sp.monitorCommands().contains(QStringLiteral("system_powerdown")));
    }

    // KVM has one interrupt controller to offer: no retry, as before.
    void kvmGuestThatNeverAnswersIsNotRetried() {
        GuestSpawner sp;
        reserveBlock();
        if (QTest::currentTestFailed()) return;
        sp.probe = [](int) { return kRefused; };
        const StepResult r = GuestVm(sp, 400).ensureRunning(guestConfig(), {});
        QVERIFY(!r.ok);
        QCOMPARE(sp.qemuStarts.size(), 1);
    }

    // Windows without the OpenSSH Client: say what to install before touching anything.
    void windowsWithoutOpenSshRefusesBeforeStarting() {
        GuestSpawner sp;
        sp.os = LocalOs::Windows;
        sp.hasSsh = false;
        const StepResult r = GuestVm(sp).ensureRunning(guestConfig(QStringLiteral("whpx")), {});
        QVERIFY(!r.ok);
        QVERIFY2(r.detail.startsWith(QLatin1String(
                     "guest start failed at step \"OpenSSH Client present\": ")),
                 qPrintable(r.detail));
        QVERIFY2(r.detail.contains(QLatin1String("needs the OpenSSH Client")), qPrintable(r.detail));
        QVERIFY(sp.calls.isEmpty());
        QVERIFY(!QFileInfo::exists(GuestVm::stateDir() + QStringLiteral("/state.json")));
    }

    // A block of ports something else took moves the guest, and a reopened runner finds it where
    // it went: the profile's adb target is derived from these.
    void movedPortsAreWhereAReopenedRunnerLooks() {
        GuestSpawner sp;
        reserveBlock();
        if (QTest::currentTestFailed()) return;
        QTcpServer squatter;  // answers no QMP, so it is not mistaken for the guest
        QVERIFY(squatter.listen(QHostAddress::LocalHost, quint16(qmpPort_)));
        const StepResult r = GuestVm(sp, 30000).ensureRunning(guestConfig(), {});
        QVERIFY2(r.ok, qPrintable(r.detail));
        const QJsonObject st = stateJson();
        const int moved = st.value(QStringLiteral("sshPort")).toInt();
        QVERIFY(st.value(QStringLiteral("qmpPort")).toInt() != qmpPort_);
        QCOMPARE(moved - st.value(QStringLiteral("qmpPort")).toInt(), 1);

        forgetManagedHost(guestAlias());  // a new process starts with an empty registry
        GuestVm::registerFromState();
        const auto h = managedHost(guestAlias());
        QVERIFY(h.has_value());
        QCOMPARE(h->sshPort, moved);
        QVERIFY(GuestVm(sp).status().running);
    }

    // Issue #7: a start reports each step as it passes, in the order it runs them, and on Windows
    // the OpenSSH check comes first under the same scheme.
    void startReportsEachStepInOrder_data() {
        QTest::addColumn<bool>("windows");
        QTest::newRow("linux") << false;
        QTest::newRow("windows") << true;
    }
    void startReportsEachStepInOrder() {
        QFETCH(bool, windows);
        GuestSpawner sp;
        // Each data row models its own platform, independent of the test runner's OS.
        sp.os = windows ? LocalOs::Windows : LocalOs::Unix;
        reserveBlock();
        if (QTest::currentTestFailed()) return;
        int asked = 0;
        sp.probe = [&asked](int) { return ++asked <= 2 ? kRefused : kDockerUp; };
        Log log;
        const StepResult r = GuestVm(sp, 30000).ensureRunning(guestConfig(), log.sink());
        QVERIFY2(r.ok, qPrintable(r.detail + QLatin1Char('\n') + r.stderrTail));
        QCOMPARE(r.detail, QStringLiteral("guest running (kvm)"));  // unchanged on success
        QStringList steps;
        for (const QString &l : log.lines)
            if (l.startsWith(QLatin1String("guest start: "))) steps << l;
        QStringList expected;
        if (windows) expected << QStringLiteral("guest start: OpenSSH Client present: ok");
        expected << QStringLiteral("guest start: guest files present: ok (%1)")
                        .arg(QDir::toNativeSeparators(image_.path()))
                 << QStringLiteral("guest start: guest disks and keys ready: ok")
                 << QStringLiteral("guest start: QEMU started: ok (pid 4242)")
                 << QStringLiteral("guest start: SSH reachable: ok (127.0.0.1:%1)").arg(sshPort_)
                 << QStringLiteral("guest start: Docker reachable: ok");
        QCOMPARE(steps, expected);
        // Each line came as its step passed: SSH only once a probe reached the guest's shell,
        // after the refusals of the booting guest.
        QCOMPARE(sp.probes(), 3);
    }

    // A guest an earlier process left running skips the steps that start one and says so.
    void runningGuestReportsItsStepsToo() {
        GuestSpawner sp;
        sp.os = LocalOs::Unix;
        seedRunningGuest(sp, 7331, QStringLiteral("kvm"));
        if (QTest::currentTestFailed()) return;
        Log log;
        const StepResult r = GuestVm(sp).ensureRunning(guestConfig(), log.sink());
        QVERIFY2(r.ok, qPrintable(r.detail));
        QStringList steps;
        for (const QString &l : log.lines)
            if (l.startsWith(QLatin1String("guest start: "))) steps << l;
        QCOMPARE(steps, (QStringList{
            QStringLiteral("guest start: QEMU started: ok (already running, pid 7331)"),
            QStringLiteral("guest start: SSH reachable: ok (127.0.0.1:%1)").arg(sshPort_),
            QStringLiteral("guest start: Docker reachable: ok")}));
    }

    // Windows that cannot run the guest on its hypervisor is told so before anything is made, by
    // the step a start prints, and the Runners tab says the same. With both off the firmware is
    // named: the Windows feature does nothing until that is changed.
    void hypervisorThatIsOffNamesTheStep_data() {
        QTest::addColumn<QString>("accel");
        QTest::addColumn<int>("platform");
        QTest::addColumn<int>("cpu");
        QTest::addColumn<QString>("step");
        QTest::addColumn<QString>("reason");
        QTest::addColumn<QStringList>("before");  // the lines ahead of the failure
        const int on = int(HostFact::On), off = int(HostFact::Off), unknown = int(HostFact::Unknown);
        const QString whpx = QStringLiteral("whpx");
        const QString platformStep = QStringLiteral("Hypervisor Platform on");
        const QString cpuStep = QStringLiteral("CPU virtualization on");
        const QString feature = QStringLiteral("Windows Hypervisor Platform (or, as administrator");
        const QString firmware = QStringLiteral("Turn on Intel VT-x or AMD-V (often called SVM) in "
                                                "the PC's firmware (BIOS/UEFI) settings");
        const QString ssh = QStringLiteral("guest start: OpenSSH Client present: ok");
        QTest::newRow("platform off") << whpx << off << on << platformStep << feature
                                      << QStringList{ssh};
        QTest::newRow("platform off, CPU unknown") << whpx << off << unknown << platformStep
                                                   << feature << QStringList{ssh};
        QTest::newRow("both off") << whpx << off << off << cpuStep << firmware << QStringList{ssh};
        QTest::newRow("CPU off, platform unknown")
            << whpx << unknown << off << cpuStep << firmware
            << QStringList{ssh, QStringLiteral("guest start: Hypervisor Platform on: could not be "
                                               "checked, going on")};
        // What a profile that never mentions guest_accel resolves to, and an empty one.
        QTest::newRow("auto") << QStringLiteral("auto") << off << on << platformStep << feature
                              << QStringList{ssh};
        QTest::newRow("empty") << QString() << off << off << cpuStep << firmware << QStringList{ssh};
    }
    void hypervisorThatIsOffNamesTheStep() {
        QFETCH(QString, accel);
        QFETCH(int, platform);
        QFETCH(int, cpu);
        QFETCH(QString, step);
        QFETCH(QString, reason);
        QFETCH(QStringList, before);
        GuestSpawner sp;
        sp.os = LocalOs::Windows;
        sp.virt = {HostFact(platform), HostFact(cpu)};
        reserveBlock();
        if (QTest::currentTestFailed()) return;
        Log log;
        const StepResult r = GuestVm(sp, 5000).ensureRunning(guestConfig(accel), log.sink());
        QVERIFY(!r.ok);
        QVERIFY2(r.detail.contains(reason), qPrintable(r.detail));
        QCOMPARE(log.steps(), before);  // no "ok" for the check that failed, nothing after it
        QVERIFY2(sp.calls.isEmpty(), qPrintable(sp.calls.join(QLatin1Char('\n'))));
        QVERIFY(sp.qemuStarts.isEmpty());
        QCOMPARE(QDir(GuestVm::stateDir()).entryList(QDir::Files | QDir::Hidden),
                 QStringList({QStringLiteral("last-start-failure.json"),
                              QStringLiteral("state.json")}));  // state.json is reserveBlock's

        const GuestVm::Status st = GuestVm(sp).status();
        QCOMPARE(st.failedStep, step);
        QCOMPARE(r.detail, QStringLiteral("guest start failed at step \"%1\": %2")
                               .arg(step, st.failureReason));
        const GuestChip chip = guestRunnerChip(st.running, st.failedStep, st.failureReason, {},
                                               GuestVm::stateDir());
        QCOMPARE(chip.text, QStringLiteral("✕ guest start failed: ") + step);
        QVERIFY2(chip.tooltip.contains(QStringLiteral("step \"%1\" failed: %2")
                                           .arg(step, st.failureReason)),
                 qPrintable(chip.tooltip));

        // Turned on, the next start gets through and forgets it.
        sp.virt = {HostFact::On, HostFact::On};
        const StepResult again = GuestVm(sp, 30000).ensureRunning(guestConfig(accel), {});
        QVERIFY2(again.ok, qPrintable(again.detail));
        QCOMPARE(GuestVm(sp).status().failedStep, QString());
    }

    // Both checks between OpenSSH and the guest's files, platform first. One that could not be
    // made says so in its place, never "ok", and the start goes on.
    void hypervisorChecksComeBeforeTheFiles_data() {
        QTest::addColumn<int>("fact");
        QTest::addColumn<QString>("said");
        QTest::newRow("on") << int(HostFact::On) << QStringLiteral("ok");
        QTest::newRow("unknown") << int(HostFact::Unknown)
                                 << QStringLiteral("could not be checked, going on");
    }
    void hypervisorChecksComeBeforeTheFiles() {
        QFETCH(int, fact);
        QFETCH(QString, said);
        GuestSpawner sp;
        sp.os = LocalOs::Windows;
        sp.virt = {HostFact(fact), HostFact(fact)};
        reserveBlock();
        if (QTest::currentTestFailed()) return;
        Log log;
        const StepResult r =
            GuestVm(sp, 30000).ensureRunning(guestConfig(QStringLiteral("whpx")), log.sink());
        QVERIFY2(r.ok, qPrintable(r.detail + QLatin1Char('\n') + r.stderrTail));
        QCOMPARE(r.detail, QStringLiteral("guest running (whpx)"));
        QCOMPARE(log.steps(), (QStringList{
            QStringLiteral("guest start: OpenSSH Client present: ok"),
            QStringLiteral("guest start: Hypervisor Platform on: ") + said,
            QStringLiteral("guest start: CPU virtualization on: ") + said,
            QStringLiteral("guest start: guest files present: ok (%1)")
                .arg(QDir::toNativeSeparators(image_.path())),
            QStringLiteral("guest start: guest disks and keys ready: ok"),
            QStringLiteral("guest start: QEMU started: ok (pid 4242)"),
            QStringLiteral("guest start: SSH reachable: ok (127.0.0.1:%1)").arg(sshPort_),
            QStringLiteral("guest start: Docker reachable: ok")}));
        QCOMPARE(sp.virtAsked, 1);
    }

    // A start that does not use the Windows hypervisor neither asks nor mentions it.
    void hypervisorIsNotAskedWithoutWhpx_data() {
        QTest::addColumn<bool>("windows");
        QTest::addColumn<QString>("accel");
        QTest::addColumn<QString>("runs");
        QTest::newRow("tcg on Windows") << true << QStringLiteral("tcg") << QStringLiteral("tcg");
        QTest::newRow("auto on Linux") << false << QStringLiteral("auto") << QStringLiteral("kvm");
    }
    void hypervisorIsNotAskedWithoutWhpx() {
        QFETCH(bool, windows);
        QFETCH(QString, accel);
        QFETCH(QString, runs);
        GuestSpawner sp;
        sp.os = windows ? LocalOs::Windows : LocalOs::Unix;
        sp.virt = {HostFact::Off, HostFact::Off};
        reserveBlock();
        if (QTest::currentTestFailed()) return;
        Log log;
        const StepResult r = GuestVm(sp, 30000).ensureRunning(guestConfig(accel), log.sink());
        QVERIFY2(r.ok, qPrintable(r.detail + QLatin1Char('\n') + r.stderrTail));
        QCOMPARE(r.detail, QStringLiteral("guest running (%1)").arg(runs));
        QCOMPARE(sp.virtAsked, 0);
        QVERIFY(!log.says(QStringLiteral("Hypervisor Platform")));
        QVERIFY(!log.says(QStringLiteral("CPU virtualization")));
    }

    // A guest that runs already is the proof: it is used as it is, whatever Windows would say.
    void runningGuestIsNotAskedForTheHypervisor() {
        GuestSpawner sp;
        sp.os = LocalOs::Windows;
        sp.virt = {HostFact::Off, HostFact::Off};
        seedRunningGuest(sp, 7331, QStringLiteral("whpx"));
        if (QTest::currentTestFailed()) return;
        Log log;
        const StepResult r = GuestVm(sp).ensureRunning(guestConfig(QStringLiteral("whpx")), log.sink());
        QVERIFY2(r.ok, qPrintable(r.detail));
        QCOMPARE(sp.virtAsked, 0);
        QVERIFY(sp.qemuStarts.isEmpty());
        QCOMPARE(log.steps(), (QStringList{
            QStringLiteral("guest start: OpenSSH Client present: ok"),
            QStringLiteral("guest start: QEMU started: ok (already running, pid 7331)"),
            QStringLiteral("guest start: SSH reachable: ok (127.0.0.1:%1)").arg(sshPort_),
            QStringLiteral("guest start: Docker reachable: ok")}));
    }

    // What the PC's firmware says, read together with what is known of the hypervisor.
    void cpuVirtualizationIsOffOnlyWhenThatIsKnown_data() {
        QTest::addColumn<int>("platform");
        QTest::addColumn<bool>("firmwareFlag");
        QTest::addColumn<bool>("hypervisorRunning");
        QTest::addColumn<int>("expected");
        const int on = int(HostFact::On), off = int(HostFact::Off), unknown = int(HostFact::Unknown);
        QTest::newRow("flag set, platform on") << on << true << true << on;
        QTest::newRow("flag set, platform off") << off << true << false << on;
        QTest::newRow("flag set, platform unknown") << unknown << true << false << on;
        QTest::newRow("flag hidden by the platform") << on << false << true << on;
        QTest::newRow("platform on, no hypervisor seen") << on << false << false << on;
        QTest::newRow("off in the firmware") << off << false << false << off;
        QTest::newRow("flag hidden by another hypervisor") << off << false << true << unknown;
        QTest::newRow("nothing known") << unknown << false << false << unknown;
        QTest::newRow("platform unknown, hypervisor") << unknown << false << true << unknown;
    }
    void cpuVirtualizationIsOffOnlyWhenThatIsKnown() {
        QFETCH(int, platform);
        QFETCH(bool, firmwareFlag);
        QFETCH(bool, hypervisorRunning);
        QFETCH(int, expected);
        QCOMPARE(int(cpuVirtualization(HostFact(platform), firmwareFlag, hypervisorRunning)),
                 expected);
    }

    // The real probe: nothing to say outside Windows, and on Windows, whatever that PC has, an
    // answer that keeps to the rule above.
    void realProbeKeepsToTheRule() {
        RealSpawner real;
        const VirtualizationState v = real.virtualization();
        if (kLocalOs != LocalOs::Windows) {
            QCOMPARE(int(v.platform), int(HostFact::Unknown));
            QCOMPARE(int(v.cpu), int(HostFact::Unknown));
        }
        if (v.platform == HostFact::On) QCOMPARE(int(v.cpu), int(HostFact::On));
        if (v.platform == HostFact::Unknown) QVERIFY(v.cpu != HostFact::Off);
    }

    // `remora guest diagnose` lists both beside the other checks, with a start's own reasons.
    void diagnoseListsTheHypervisorChecks_data() {
        QTest::addColumn<bool>("windows");
        QTest::addColumn<int>("fact");
        QTest::addColumn<QString>("platformSays");
        QTest::addColumn<QString>("cpuSays");
        const QString elsewhere = QStringLiteral("not checked (only Windows needs it)\n");
        const QString unknown = QStringLiteral("could not be checked\n");
        QTest::newRow("on") << true << int(HostFact::On) << QStringLiteral("ok\n")
                            << QStringLiteral("ok\n");
        QTest::newRow("off") << true << int(HostFact::Off)
                             << QStringLiteral("FAILED: Remora runs Android in a small Linux "
                                               "virtual machine of its own, and Windows lets it")
                             << QStringLiteral("FAILED: Remora runs Android in a small Linux "
                                               "virtual machine of its own, and the processor's");
        QTest::newRow("unknown") << true << int(HostFact::Unknown) << unknown << unknown;
        QTest::newRow("not Windows") << false << int(HostFact::Off) << elsewhere << elsewhere;
    }
    void diagnoseListsTheHypervisorChecks() {
        QFETCH(bool, windows);
        QFETCH(int, fact);
        QFETCH(QString, platformSays);
        QFETCH(QString, cpuSays);
        GuestSpawner sp;
        sp.os = windows ? LocalOs::Windows : LocalOs::Unix;
        sp.virt = {HostFact(fact), HostFact(fact)};
        reserveBlock();
        if (QTest::currentTestFailed()) return;
        const StepResult r = GuestVm(sp).writeDiagnostics();
        QVERIFY2(r.ok, qPrintable(r.detail));
        const QString text = diagnoseText();
        QVERIFY2(text.contains(QStringLiteral("\nHypervisor Platform on: ") + platformSays),
                 qPrintable(text));
        QVERIFY2(text.contains(QStringLiteral("\nCPU virtualization on: ") + cpuSays),
                 qPrintable(text));
        QVERIFY(sp.calls.isEmpty());  // asked, and nothing started, stopped or recorded
        QCOMPARE(GuestVm(sp).status().failedStep, QString());
    }

    // The firmware is named beside a platform that is off only while virtualization might be off
    // there too. A start and the report on it give the same reason.
    void platformOffNamesTheFirmwareOnlyInDoubt_data() {
        QTest::addColumn<QString>("accel");
        QTest::addColumn<int>("cpu");
        QTest::addColumn<bool>("firmware");
        const int on = int(HostFact::On), unknown = int(HostFact::Unknown);
        QTest::newRow("CPU on") << QStringLiteral("whpx") << on << false;
        QTest::newRow("CPU on, auto") << QStringLiteral("auto") << on << false;
        QTest::newRow("CPU on, empty") << QString() << on << false;
        QTest::newRow("CPU unknown") << QStringLiteral("whpx") << unknown << true;
        QTest::newRow("CPU unknown, auto") << QStringLiteral("auto") << unknown << true;
    }
    void platformOffNamesTheFirmwareOnlyInDoubt() {
        QFETCH(QString, accel);
        QFETCH(int, cpu);
        QFETCH(bool, firmware);
        GuestSpawner sp;
        sp.os = LocalOs::Windows;
        sp.virt = {HostFact::Off, HostFact(cpu)};
        reserveBlock();
        if (QTest::currentTestFailed()) return;
        const StepResult r = GuestVm(sp, 5000).ensureRunning(guestConfig(accel), {});
        QVERIFY(!r.ok);
        QCOMPARE(r.detail,
                 QStringLiteral("guest start failed at step \"Hypervisor Platform on\": ") +
                     platformOffReason(firmware));
        QCOMPARE(GuestVm(sp).status().failureReason, platformOffReason(firmware));

        const StepResult d = GuestVm(sp).writeDiagnostics();
        QVERIFY2(d.ok, qPrintable(d.detail));
        QCOMPARE(diagnoseLines(QStringLiteral("Hypervisor Platform on")),
                 QStringList{QStringLiteral("FAILED: ") + platformOffReason(firmware)});
        QCOMPARE(diagnoseText().contains(QStringLiteral("firmware")), firmware);
    }

    // QEMU that finds no accelerator says nothing about the firmware, whatever was asked before.
    void qemuWithoutTheHypervisorStillNamesTheFirmware() {
        GuestSpawner sp;
        sp.os = LocalOs::Windows;
        sp.virt = {HostFact::On, HostFact::On};
        reserveBlock();
        if (QTest::currentTestFailed()) return;
        sp.qemuOpensMonitor = false;
        sp.alive = {false};
        sp.qemuLogTail = QStringLiteral("qemu-system-x86_64: No accelerator found!\n");
        const StepResult r =
            GuestVm(sp, 5000).ensureRunning(guestConfig(QStringLiteral("whpx")), {});
        QVERIFY(!r.ok);
        QCOMPARE(r.detail, QStringLiteral("guest start failed at step \"QEMU started\": ") +
                               platformOffReason(true));
    }

    // A check that is off is no failure of a start that ran without the hypervisor: the report
    // says so, and still says what is off and why. Any other accelerator, or none, needs it.
    void diagnoseKnowsWhatATcgStartDidNotNeed_data() {
        QTest::addColumn<QString>("accel");
        QTest::addColumn<int>("platform");
        QTest::addColumn<int>("cpu");
        QTest::addColumn<QString>("platformSays");
        QTest::addColumn<QString>("cpuSays");
        const int on = int(HostFact::On), off = int(HostFact::Off), unknown = int(HostFact::Unknown);
        const QString tcg = QStringLiteral("tcg"), whpx = QStringLiteral("whpx");
        const QString failed = QStringLiteral("FAILED: ");
        const QString ok = QStringLiteral("ok"), unasked = QStringLiteral("could not be checked");
        QTest::newRow("tcg, both off") << tcg << off << off << kTcgRemark + platformOffReason(true)
                                       << kTcgRemark + kCpuOffReason;
        QTest::newRow("tcg, platform off")
            << tcg << off << on << kTcgRemark + platformOffReason(false) << ok;
        QTest::newRow("tcg, platform off, CPU unknown")
            << tcg << off << unknown << kTcgRemark + platformOffReason(true) << unasked;
        QTest::newRow("tcg, CPU off") << tcg << unknown << off << unasked
                                      << kTcgRemark + kCpuOffReason;
        QTest::newRow("tcg, both on") << tcg << on << on << ok << ok;
        QTest::newRow("tcg, both unknown") << tcg << unknown << unknown << unasked << unasked;
        for (const QString &a : {whpx, QString(), QStringLiteral("kvm"), QStringLiteral("tcg-other")})
            QTest::newRow(qPrintable(a.isEmpty() ? QStringLiteral("nothing recorded") : a))
                << a << off << off << failed + platformOffReason(true) << failed + kCpuOffReason;
    }
    void diagnoseKnowsWhatATcgStartDidNotNeed() {
        QFETCH(QString, accel);
        QFETCH(int, platform);
        QFETCH(int, cpu);
        QFETCH(QString, platformSays);
        QFETCH(QString, cpuSays);
        GuestSpawner sp;
        sp.os = LocalOs::Windows;
        sp.virt = {HostFact(platform), HostFact(cpu)};
        reserveBlock(4242, accel);
        if (QTest::currentTestFailed()) return;
        const StepResult r = GuestVm(sp).writeDiagnostics();
        QVERIFY2(r.ok, qPrintable(r.detail));
        QCOMPARE(diagnoseLines(QStringLiteral("Hypervisor Platform on")), QStringList{platformSays});
        QCOMPARE(diagnoseLines(QStringLiteral("CPU virtualization on")), QStringList{cpuSays});
        QCOMPARE(sp.virtAsked, 1);
    }

    // The same through real starts. One that stopped at a hypervisor check never got as far as
    // recording its accelerator, so the tcg start before it must not explain the failure away.
    void diagnoseAfterLeavingTcgReportsTheFailure_data() {
        QTest::addColumn<int>("platform");
        QTest::addColumn<int>("cpu");
        QTest::addColumn<QString>("step");
        QTest::addColumn<QString>("reason");
        QTest::newRow("platform off") << int(HostFact::Off) << int(HostFact::On)
                                      << QStringLiteral("Hypervisor Platform on")
                                      << platformOffReason(false);
        QTest::newRow("CPU off") << int(HostFact::Off) << int(HostFact::Off)
                                 << QStringLiteral("CPU virtualization on") << kCpuOffReason;
    }
    void diagnoseAfterLeavingTcgReportsTheFailure() {
        QFETCH(int, platform);
        QFETCH(int, cpu);
        QFETCH(QString, step);
        QFETCH(QString, reason);
        GuestSpawner sp;
        sp.os = LocalOs::Windows;
        sp.virt = {HostFact(platform), HostFact(cpu)};
        reserveBlock();
        if (QTest::currentTestFailed()) return;
        const auto tcgStart = [&sp] {
            return GuestVm(sp, 30000).ensureRunning(guestConfig(QStringLiteral("tcg")), {});
        };
        const StepResult first = tcgStart();
        QVERIFY2(first.ok, qPrintable(first.detail + QLatin1Char('\n') + first.stderrTail));
        QVERIFY(GuestVm(sp).writeDiagnostics().ok);
        QCOMPARE(diagnoseLines(step), QStringList{kTcgRemark + reason});

        QVERIFY(GuestVm(sp).stop({}).ok);
        QVERIFY(!GuestVm(sp, 5000).ensureRunning(guestConfig(QStringLiteral("auto")), {}).ok);
        QCOMPARE(GuestVm(sp).status().failedStep, step);
        QVERIFY(GuestVm(sp).writeDiagnostics().ok);
        QCOMPARE(diagnoseLines(step), QStringList{QStringLiteral("FAILED: ") + reason});

        const StepResult back = tcgStart();
        QVERIFY2(back.ok, qPrintable(back.detail + QLatin1Char('\n') + back.stderrTail));
        QVERIFY(GuestVm(sp).writeDiagnostics().ok);
        QCOMPARE(diagnoseLines(step), QStringList{kTcgRemark + reason});
    }

    // A tcg start that failed at a later step was still a tcg start.
    void diagnoseAfterAFailedTcgStartStillKnowsIt() {
        GuestSpawner sp;
        sp.os = LocalOs::Windows;
        sp.virt = {HostFact::Off, HostFact::Off};
        reserveBlock();
        if (QTest::currentTestFailed()) return;
        sp.probe = [](int) { return kRefused; };
        QVERIFY(!GuestVm(sp, 300).ensureRunning(guestConfig(QStringLiteral("tcg")), {}).ok);
        QCOMPARE(GuestVm(sp).status().failedStep, QStringLiteral("SSH reachable"));
        QVERIFY(GuestVm(sp).writeDiagnostics().ok);
        QCOMPARE(diagnoseLines(QStringLiteral("Hypervisor Platform on")),
                 QStringList{kTcgRemark + platformOffReason(true)});
        QCOMPARE(diagnoseLines(QStringLiteral("CPU virtualization on")),
                 QStringList{kTcgRemark + kCpuOffReason});
    }

    // A start that stopped before QEMU left the accelerator of the start before it in state.json.
    // The report is about the start that failed, and names that one's.
    void diagnoseAfterAnEarlyStopForgetsTheTcgStartBefore_data() {
        QTest::addColumn<QString>("accel");
        QTest::newRow("auto") << QStringLiteral("auto");
        QTest::newRow("empty") << QString();
        QTest::newRow("whpx") << QStringLiteral("whpx");
    }
    void diagnoseAfterAnEarlyStopForgetsTheTcgStartBefore() {
        QFETCH(QString, accel);
        GuestSpawner sp;
        sp.os = LocalOs::Windows;
        sp.virt = {HostFact::Off, HostFact::Off};
        reserveBlock();
        if (QTest::currentTestFailed()) return;
        const StepResult tcg =
            GuestVm(sp, 30000).ensureRunning(guestConfig(QStringLiteral("tcg")), {});
        QVERIFY2(tcg.ok, qPrintable(tcg.detail + QLatin1Char('\n') + tcg.stderrTail));
        QVERIFY(GuestVm(sp).stop({}).ok);

        sp.hasSsh = false;
        QVERIFY(!GuestVm(sp, 5000).ensureRunning(guestConfig(accel), {}).ok);
        QCOMPARE(GuestVm(sp).status().failedStep, QStringLiteral("OpenSSH Client present"));
        QVERIFY(GuestVm(sp).writeDiagnostics().ok);
        QCOMPARE(hypervisorLines(), bothOff(QStringLiteral("FAILED: ")));
        QCOMPARE(acceleratorLines(), QStringList{QStringLiteral("whpx (last start)")});
        QCOMPARE(GuestVm(sp).status().accel, QStringLiteral("tcg"));  // still state.json's
    }

    // The other way round: the whpx start before it does not make a tcg start need the hypervisor.
    void diagnoseAfterATcgStartWithoutGuestFilesStillKnowsIt() {
        GuestSpawner sp;
        sp.os = LocalOs::Windows;
        sp.virt = {HostFact::On, HostFact::On};
        reserveBlock();
        if (QTest::currentTestFailed()) return;
        const StepResult whpx =
            GuestVm(sp, 30000).ensureRunning(guestConfig(QStringLiteral("whpx")), {});
        QVERIFY2(whpx.ok, qPrintable(whpx.detail + QLatin1Char('\n') + whpx.stderrTail));
        QVERIFY(GuestVm(sp).stop({}).ok);
        QCOMPARE(stateJson().value(QStringLiteral("accel")).toString(), QStringLiteral("whpx"));

        sp.virt = {HostFact::Off, HostFact::Off};
        QTemporaryDir empty;
        QVERIFY(empty.isValid());
        qputenv("REMORA_GUEST_IMAGE_DIR", empty.path().toLocal8Bit());
        QVERIFY(!GuestVm(sp, 5000).ensureRunning(guestConfig(QStringLiteral("tcg")), {}).ok);
        QCOMPARE(GuestVm(sp).status().failedStep, QStringLiteral("guest files present"));
        QVERIFY(GuestVm(sp).writeDiagnostics().ok);
        QCOMPARE(hypervisorLines(), bothOff(kTcgRemark));
        QCOMPARE(acceleratorLines(), QStringList{QStringLiteral("tcg (last start)")});
    }

    // A start that gets through takes the record with it, and state.json speaks again.
    void diagnoseAfterASuccessfulStartReadsTheStateAgain() {
        GuestSpawner sp;
        sp.os = LocalOs::Windows;
        sp.virt = {HostFact::Off, HostFact::Off};
        reserveBlock();
        if (QTest::currentTestFailed()) return;
        sp.hasSsh = false;
        QVERIFY(!GuestVm(sp, 5000).ensureRunning(guestConfig(QStringLiteral("auto")), {}).ok);
        QCOMPARE(failureJson().value(QStringLiteral("accel")).toString(), QStringLiteral("whpx"));

        sp.hasSsh = true;
        const StepResult r =
            GuestVm(sp, 30000).ensureRunning(guestConfig(QStringLiteral("tcg")), {});
        QVERIFY2(r.ok, qPrintable(r.detail + QLatin1Char('\n') + r.stderrTail));
        QVERIFY(failureJson().isEmpty());
        QVERIFY(GuestVm(sp).writeDiagnostics().ok);
        QCOMPARE(hypervisorLines(), bothOff(kTcgRemark));
        QCOMPARE(acceleratorLines(), QStringList{QStringLiteral("tcg (last start)")});
    }

    // The record as something else left it, after a tcg start. Without an accelerator it is an
    // earlier version's, or damaged, and state.json is all there is to go by.
    void diagnoseReadsTheRecordedAccelerator_data() {
        QTest::addColumn<QString>("record");
        QTest::addColumn<QString>("says");
        QTest::addColumn<QString>("accelerator");
        const QString failed = QStringLiteral("FAILED: ");
        const QString tcg = QStringLiteral("tcg (last start)");
        const QString whpx = QStringLiteral("whpx (last start)");
        QTest::newRow("none, at SSH")
            << QStringLiteral("{\"step\": \"SSH reachable\", \"reason\": \"x\"}") << kTcgRemark << tcg;
        QTest::newRow("none, at the platform")
            << QStringLiteral("{\"step\": \"Hypervisor Platform on\", \"reason\": \"x\"}") << failed
            << tcg;
        QTest::newRow("none, at the CPU")
            << QStringLiteral("{\"step\": \"CPU virtualization on\", \"reason\": \"x\"}") << failed
            << tcg;
        QTest::newRow("empty") << QStringLiteral("{\"step\": \"SSH reachable\", \"accel\": \"\"}")
                               << kTcgRemark << tcg;
        QTest::newRow("only a line break")
            << QStringLiteral("{\"step\": \"SSH reachable\", \"accel\": \"\\n\"}") << kTcgRemark << tcg;
        QTest::newRow("not a string") << QStringLiteral("{\"step\": \"SSH reachable\", \"accel\": 7}")
                                      << kTcgRemark << tcg;
        QTest::newRow("without a step") << QStringLiteral("{\"accel\": \"whpx\"}") << kTcgRemark << tcg;
        QTest::newRow("not json") << QStringLiteral("whpx") << kTcgRemark << tcg;
        QTest::newRow("whpx") << QStringLiteral("{\"step\": \"SSH reachable\", \"accel\": \"whpx\"}")
                              << failed << whpx;
        QTest::newRow("a line too many")
            << QStringLiteral("{\"step\": \"SSH reachable\", \"accel\": \"whpx\\nimage: x\"}") << failed
            << whpx;
        QTest::newRow("a longer name")
            << QStringLiteral("{\"step\": \"SSH reachable\", \"accel\": \"tcg-other\"}") << failed
            << QStringLiteral("tcg-other (last start)");
    }
    void diagnoseReadsTheRecordedAccelerator() {
        QFETCH(QString, record);
        QFETCH(QString, says);
        QFETCH(QString, accelerator);
        GuestSpawner sp;
        sp.os = LocalOs::Windows;
        sp.virt = {HostFact::Off, HostFact::Off};
        reserveBlock(4242, QStringLiteral("tcg"));
        if (QTest::currentTestFailed()) return;
        writeFile(GuestVm::stateDir() + QStringLiteral("/last-start-failure.json"), record);
        QVERIFY(GuestVm(sp).writeDiagnostics().ok);
        QCOMPARE(hypervisorLines(), bothOff(says));
        QCOMPARE(acceleratorLines(), QStringList{accelerator});
    }

    // Whichever step an auto start stops at, on whichever attempt, it is recorded as whpx.
    void everyFailedStepRecordsTheAccelerator_data() {
        QTest::addColumn<QString>("step");
        QTest::addColumn<int>("qemuStarts");
        QTest::newRow("OpenSSH") << QStringLiteral("OpenSSH Client present") << 0;
        QTest::newRow("platform") << QStringLiteral("Hypervisor Platform on") << 0;
        QTest::newRow("CPU") << QStringLiteral("CPU virtualization on") << 0;
        QTest::newRow("files") << QStringLiteral("guest files present") << 0;
        QTest::newRow("provision") << QStringLiteral("guest disks and keys ready") << 0;
        QTest::newRow("QEMU not spawned") << QStringLiteral("QEMU started") << 0;
        // These two are tried again with QEMU's own interrupt controller.
        QTest::newRow("QEMU exited") << QStringLiteral("QEMU started") << 2;
        QTest::newRow("SSH") << QStringLiteral("SSH reachable") << 2;
        QTest::newRow("Docker") << QStringLiteral("Docker reachable") << 1;
    }
    void everyFailedStepRecordsTheAccelerator() {
        QFETCH(QString, step);
        QFETCH(int, qemuStarts);
        GuestSpawner sp;
        sp.os = LocalOs::Windows;
        reserveBlock(4242, QStringLiteral("tcg"));
        if (QTest::currentTestFailed()) return;
        QTemporaryDir empty;
        QVERIFY(empty.isValid());
        if (step == QLatin1String("OpenSSH Client present")) sp.hasSsh = false;
        if (step == QLatin1String("Hypervisor Platform on")) sp.virt.platform = HostFact::Off;
        if (step == QLatin1String("CPU virtualization on")) sp.virt.cpu = HostFact::Off;
        if (step == QLatin1String("guest files present"))
            qputenv("REMORA_GUEST_IMAGE_DIR", empty.path().toLocal8Bit());
        if (step == QLatin1String("guest disks and keys ready"))
            sp.hangsProvision = [](const QStringList &) { return true; };
        if (step == QLatin1String("QEMU started")) {
            sp.qemuSpawns = qemuStarts > 0;
            sp.qemuOpensMonitor = false;
            sp.alive = {false};
        }
        if (step == QLatin1String("SSH reachable")) sp.probe = [](int) { return kRefused; };
        if (step == QLatin1String("Docker reachable")) sp.probe = [](int) { return kNoDaemon; };

        QVERIFY(!GuestVm(sp, 300).ensureRunning(guestConfig(QStringLiteral("auto")), {}).ok);
        QCOMPARE(sp.qemuStarts.size(), qemuStarts);
        QCOMPARE(failureJson().value(QStringLiteral("step")).toString(), step);
        QCOMPARE(failureJson().value(QStringLiteral("accel")).toString(), QStringLiteral("whpx"));
        sp.virt = {HostFact::Off, HostFact::Off};
        QVERIFY(GuestVm(sp).writeDiagnostics().ok);
        QCOMPARE(hypervisorLines(), bothOff(QStringLiteral("FAILED: ")));
        QCOMPARE(acceleratorLines(), QStringList{QStringLiteral("whpx (last start)")});
    }
    // auto is KVM anywhere but on Windows.
    void failedStartElsewhereRecordsKvm() {
        GuestSpawner sp;
        sp.os = LocalOs::Unix;
        reserveBlock(4242, QStringLiteral("tcg"));
        if (QTest::currentTestFailed()) return;
        sp.qemuSpawns = false;
        QVERIFY(!GuestVm(sp, 5000).ensureRunning(guestConfig(QStringLiteral("auto")), {}).ok);
        QCOMPARE(failureJson().value(QStringLiteral("accel")).toString(), QStringLiteral("kvm"));
        QVERIFY(GuestVm(sp).writeDiagnostics().ok);
        QCOMPARE(acceleratorLines(), QStringList{QStringLiteral("kvm (last start)")});
    }

    // A guest that runs already keeps the accelerator it was started with, whatever the profile
    // asks for by now.
    void failureInARunningGuestRecordsThatGuestsAccelerator_data() {
        QTest::addColumn<bool>("hasSsh");
        QTest::addColumn<QString>("step");
        QTest::newRow("no answer") << true << QStringLiteral("SSH reachable");
        QTest::newRow("no OpenSSH") << false << QStringLiteral("OpenSSH Client present");
    }
    void failureInARunningGuestRecordsThatGuestsAccelerator() {
        QFETCH(bool, hasSsh);
        QFETCH(QString, step);
        GuestSpawner sp;
        sp.os = LocalOs::Windows;
        sp.virt = {HostFact::Off, HostFact::Off};
        seedRunningGuest(sp, 7331, QStringLiteral("tcg"));
        if (QTest::currentTestFailed()) return;
        sp.hasSsh = hasSsh;
        sp.probe = [](int) { return kRefused; };
        QVERIFY(!GuestVm(sp, 300).ensureRunning(guestConfig(QStringLiteral("auto")), {}).ok);
        QVERIFY(sp.qemuStarts.isEmpty());
        QCOMPARE(failureJson().value(QStringLiteral("step")).toString(), step);
        QCOMPARE(failureJson().value(QStringLiteral("accel")).toString(), QStringLiteral("tcg"));
        QVERIFY(GuestVm(sp).writeDiagnostics().ok);
        QCOMPARE(hypervisorLines(), bothOff(kTcgRemark));
        QCOMPARE(acceleratorLines(), QStringList{QStringLiteral("tcg (last start)")});
    }

    // QEMU's output is from the last start that ran it. What it says of whpx is not said of a
    // later tcg start that never got that far.
    void qemuOutputIsNotHeldAgainstAnotherAccelerator() {
        GuestSpawner sp;
        sp.os = LocalOs::Windows;
        reserveBlock();
        if (QTest::currentTestFailed()) return;
        sp.qemuOpensMonitor = false;
        sp.alive = {false};
        sp.qemuLogTail = QStringLiteral("qemu-system-x86_64: No accelerator found!\n");
        QVERIFY(!GuestVm(sp, 5000).ensureRunning(guestConfig(QStringLiteral("whpx")), {}).ok);
        QVERIFY(GuestVm(sp).writeDiagnostics().ok);
        QCOMPARE(acceleratorLines(),
                 QStringList{QStringLiteral("whpx (last start); QEMU's output says it could not "
                                            "use the accelerator")});

        sp.hasSsh = false;
        QVERIFY(!GuestVm(sp, 5000).ensureRunning(guestConfig(QStringLiteral("tcg")), {}).ok);
        QVERIFY(GuestVm(sp).writeDiagnostics().ok);
        QCOMPARE(acceleratorLines(), QStringList{QStringLiteral("tcg (last start)")});
        QVERIFY(diagnoseText().contains(QStringLiteral("No accelerator found!")));  // still shown
    }

    // An install without the guest's files (or with something else under their names) fails at
    // that step, names the missing file, and starts nothing.
    void missingGuestFilesNameTheStep_data() {
        QTest::addColumn<QString>("missing");
        QTest::addColumn<bool>("asDirectory");
        for (const char *f : {"vmlinuz", "system.qcow2", "cmdline", "manifest.txt"})
            QTest::newRow(f) << QString::fromLatin1(f) << false;
        QTest::newRow("vmlinuz is a directory") << QStringLiteral("vmlinuz") << true;
        QTest::newRow("no image directory at all") << QString() << false;
    }
    void missingGuestFilesNameTheStep() {
        QFETCH(QString, missing);
        QFETCH(bool, asDirectory);
        QTemporaryDir other;
        QVERIFY(other.isValid());
        QString dir = other.path();
        if (missing.isEmpty()) {
            dir += QStringLiteral("/not-there");
        } else {
            for (const char *f : {"vmlinuz", "system.qcow2", "cmdline", "manifest.txt"}) {
                const QString name = QString::fromLatin1(f);
                if (name == missing) {
                    if (asDirectory) QVERIFY(QDir(dir).mkdir(name));
                    continue;
                }
                QVERIFY(QFile::copy(image_.filePath(name), other.filePath(name)));
            }
        }
        qputenv("REMORA_GUEST_IMAGE_DIR", dir.toLocal8Bit());
        GuestSpawner sp;
        reserveBlock();
        if (QTest::currentTestFailed()) return;
        Log log;
        const StepResult r = GuestVm(sp, 5000).ensureRunning(guestConfig(), log.sink());
        QVERIFY(!r.ok);
        QVERIFY2(r.detail.startsWith(QLatin1String(
                     "guest start failed at step \"guest files present\": "
                     "Remora's Linux guest is not installed: ")),
                 qPrintable(r.detail));
        QVERIFY2(r.detail.contains(QStringLiteral(" has no %1.")
                                       .arg(missing.isEmpty() ? QStringLiteral("vmlinuz") : missing)),
                 qPrintable(r.detail));
        QVERIFY(!log.says(QStringLiteral("guest start: guest files present: ok")));
        QVERIFY(sp.qemuStarts.isEmpty());
        QVERIFY(sp.calls.isEmpty());  // no keys made, no disks made
        QCOMPARE(sp.probes(), 0);
    }

    // No shell in the guest before the time limit fails at "SSH reachable", whichever way SSH
    // fails; a guest whose shell answers but whose Docker does not fails at "Docker reachable".
    void waitNamesTheStepItEndedOn_data() {
        QTest::addColumn<int>("rc");
        QTest::addColumn<QString>("err");
        QTest::addColumn<QString>("step");
        QTest::newRow("refused") << 255 << kRefused.stderrTail << QStringLiteral("SSH reachable");
        QTest::newRow("hung") << 124 << QString() << QStringLiteral("SSH reachable");
        QTest::newRow("ssh not runnable") << 127 << QStringLiteral("failed to start ssh")
                                          << QStringLiteral("SSH reachable");
        QTest::newRow("no daemon") << 1 << kNoDaemon.stderrTail << QStringLiteral("Docker reachable");
        QTest::newRow("no docker in the guest") << 127 << QStringLiteral("sh: docker: not found")
                                                << QStringLiteral("Docker reachable");
    }
    void waitNamesTheStepItEndedOn() {
        QFETCH(int, rc);
        QFETCH(QString, err);
        QFETCH(QString, step);
        GuestSpawner sp;
        reserveBlock();
        if (QTest::currentTestFailed()) return;
        sp.probe = [rc, err](int) { return ProcResult{rc, {}, err}; };
        Log log;
        const int budget = 300;
        QElapsedTimer t;
        t.start();
        const StepResult r = GuestVm(sp, budget).ensureRunning(guestConfig(), log.sink());
        QVERIFY(!r.ok);
        QVERIFY2(t.elapsed() < budget + 20000, qPrintable(QString::number(t.elapsed())));
        QVERIFY2(r.detail.startsWith(QStringLiteral("guest start failed at step \"%1\": SSH and "
                                                    "Docker did not become ready").arg(step)),
                 qPrintable(r.detail));
        QVERIFY(log.says(QStringLiteral("guest start: QEMU started: ok (pid 4242)")));
        QCOMPARE(log.says(QStringLiteral("guest start: SSH reachable: ok")),
                 step == QLatin1String("Docker reachable"));
        QVERIFY(!log.says(QStringLiteral("guest start: Docker reachable: ok")));
        QCOMPARE(sp.qemuStarts.size(), 1);
    }

    // `remora guest diagnose` before anything was provisioned, on a Windows PC whose install lost
    // its guest files and has no OpenSSH Client: the file is written all the same, names the
    // failing checks by the steps a start prints, and says the logs are not there yet.
    void diagnoseWithNothingProvisionedWritesTheFile() {
        GuestSpawner sp;
        sp.os = LocalOs::Windows;
        sp.hasSsh = false;
        reserveBlock();
        if (QTest::currentTestFailed()) return;
        QTemporaryDir empty;
        QVERIFY(empty.isValid());
        qputenv("REMORA_GUEST_IMAGE_DIR", empty.path().toLocal8Bit());
        const QString expected =
            QDir::toNativeSeparators(GuestVm::stateDir() + QStringLiteral("/diagnose.txt"));
        for (int run = 0; run < 2; ++run) {  // the second overwrites the first
            const StepResult r = GuestVm(sp).writeDiagnostics();
            QVERIFY2(r.ok, qPrintable(r.detail));
            QCOMPARE(r.detail, expected);
        }
        const QString text = diagnoseText();
        QCOMPARE(text.count(QStringLiteral("Remora guest diagnostics")), 1);
        QVERIFY(text.contains(QStringLiteral("System: ") + QSysInfo::prettyProductName()));
        QVERIFY(text.contains(QStringLiteral("OpenSSH Client present: FAILED")));
        QVERIFY2(text.contains(QStringLiteral("guest files present: FAILED: %1 has no vmlinuz")
                                   .arg(QDir::toNativeSeparators(empty.path()))),
                 qPrintable(text));
        QVERIFY(text.contains(QStringLiteral("guest disks and keys ready: no (nothing provisioned yet)")));
        QVERIFY(text.contains(QStringLiteral("guest running: no")));
        QVERIFY(text.contains(QStringLiteral("SSH reachable: not checked (guest not running)")));
        QVERIFY(text.contains(QStringLiteral("accelerator: none recorded")));
        QVERIFY(text.contains(QStringLiteral("image: not installed")));
        QVERIFY(text.contains(QStringLiteral("QEMU output: not present")));
        QVERIFY(text.contains(QStringLiteral("Linux console: not present")));
        // Nothing was run, started or provisioned, and no temporary file was left behind.
        QVERIFY2(sp.calls.isEmpty(), qPrintable(sp.calls.join(QLatin1Char('\n'))));
        QVERIFY(!QFileInfo::exists(GuestVm::stateDir() + QStringLiteral("/data.qcow2")));
        QCOMPARE(QDir(GuestVm::stateDir()).entryList(QDir::Files | QDir::Hidden),
                 QStringList({QStringLiteral("diagnose.txt"), QStringLiteral("state.json")}));
    }

    // After a start that failed: the tails of QEMU's output and of the Linux console, the last
    // lines and not the first, and the accelerator QEMU could not use named.
    void diagnoseCarriesTheLogTails() {
        GuestSpawner sp;
        sp.os = LocalOs::Windows;
        reserveBlock(4242, QStringLiteral("whpx"));
        if (QTest::currentTestFailed()) return;
        QStringList qemu, console;
        for (int i = 1; i <= 50; ++i) qemu << QStringLiteral("qemu line %1").arg(i);
        qemu << QStringLiteral("qemu-system-x86_64: -accel whpx: No accelerator found");
        for (int i = 1; i <= 100; ++i) console << QStringLiteral("console line %1").arg(i);
        writeFile(GuestSpawner::qemuLog(1), qemu.join(QLatin1Char('\n')) + QLatin1Char('\n'));
        writeFile(GuestVm::stateDir() + QStringLiteral("/console.log"),
                  console.join(QLatin1Char('\n')) + QLatin1Char('\n'));
        const StepResult r = GuestVm(sp).writeDiagnostics();
        QVERIFY2(r.ok, qPrintable(r.detail));
        const QString text = diagnoseText();
        QVERIFY(text.contains(QStringLiteral("OpenSSH Client present: ok")));
        QVERIFY(text.contains(QStringLiteral("guest files present: ok")));
        QVERIFY(text.contains(QStringLiteral("image: Alpine 3.22, kernel 6.18.63")));
        QVERIFY(text.contains(QStringLiteral("image provisioned from: 5ca1ab1e (shipped now: 5ca1ab1e)")));
        QVERIFY(text.contains(QStringLiteral(
            "accelerator: whpx (last start); QEMU's output says it could not use the accelerator")));
        QVERIFY(text.contains(QStringLiteral("SSH 127.0.0.1:%1").arg(sshPort_)));
        QVERIFY(text.contains(QStringLiteral("QEMU output (%1, last 40 lines):")
                                  .arg(QDir::toNativeSeparators(GuestSpawner::qemuLog(1)))));
        QVERIFY(text.contains(QStringLiteral("qemu line 50\nqemu-system-x86_64: -accel whpx: "
                                             "No accelerator found\n")));
        QVERIFY(!text.contains(QStringLiteral("qemu line 11\n")));
        QVERIFY(text.contains(QStringLiteral("qemu line 12\n")));
        QVERIFY(text.contains(QStringLiteral("console line 21\n")));
        QVERIFY(text.contains(QStringLiteral("console line 100\n")));
        QVERIFY(!text.contains(QStringLiteral("console line 20\n")));
        QVERIFY(!text.contains(QStringLiteral("not present")));
        QVERIFY(sp.qemuStarts.isEmpty());
    }

    // A running guest is asked, not touched: one SSH/Docker probe, no power-down, no new QEMU.
    // A QEMU log recorded in state.json but gone from disk is "not present", not an error.
    void diagnoseLeavesARunningGuestRunning() {
        GuestSpawner sp;
        seedRunningGuest(sp, 7331, QStringLiteral("whpx"));
        if (QTest::currentTestFailed()) return;
        const StepResult r = GuestVm(sp).writeDiagnostics();
        QVERIFY2(r.ok, qPrintable(r.detail));
        const QString text = diagnoseText();
        QVERIFY(text.contains(QStringLiteral("guest running: yes (QEMU pid 7331)")));
        QVERIFY(text.contains(QStringLiteral("guest disks and keys ready: yes")));
        QVERIFY(text.contains(QStringLiteral("SSH reachable: ok")));
        QVERIFY(text.contains(QStringLiteral("Docker reachable: ok")));
        QVERIFY(text.contains(QStringLiteral("QEMU output: not present")));
        QVERIFY(text.contains(QStringLiteral("* Starting Docker Daemon ... [ ok ]")));
        QVERIFY(!text.contains(QStringLiteral("PRIVATE KEY")));
        QCOMPARE(sp.probes(), 1);
        QVERIFY(sp.qemuStarts.isEmpty());
        QVERIFY(sp.monitors.front()->listening());
        QVERIFY(!sp.monitorCommands().contains(QStringLiteral("system_powerdown")));
        QVERIFY(!sp.monitorCommands().contains(QStringLiteral("quit")));
    }

    // A guest that answers its monitor but not SSH: the SSH step fails with ssh's own words and
    // Docker is not claimed either way.
    void diagnoseNamesAnSshFailure() {
        GuestSpawner sp;
        seedRunningGuest(sp, 7331, QStringLiteral("kvm"));
        if (QTest::currentTestFailed()) return;
        sp.probe = [](int) { return kRefused; };
        QVERIFY(GuestVm(sp).writeDiagnostics().ok);
        const QString text = diagnoseText();
        QVERIFY(text.contains(QStringLiteral("SSH reachable: FAILED: ") + kRefused.stderrTail));
        QVERIFY(text.contains(QStringLiteral("Docker reachable: not checked (no SSH)")));
    }

    // A file that cannot be written is a failure with the reason, never a path printed as if it
    // had been; a symlink where the file goes is replaced, and what it pointed at is untouched.
    void diagnoseThatCannotWriteFails() {
        GuestSpawner sp;
        reserveBlock();
        if (QTest::currentTestFailed()) return;
        const QString out = GuestVm::stateDir() + QStringLiteral("/diagnose.txt");
        QVERIFY(QDir().mkpath(out));
        const StepResult r = GuestVm(sp).writeDiagnostics();
        QVERIFY(!r.ok);
        QVERIFY2(r.detail.startsWith(QStringLiteral("cannot write ")), qPrintable(r.detail));
    }
    void diagnoseReplacesASymlinkWithoutFollowingIt() {
        GuestSpawner sp;
        reserveBlock();
        if (QTest::currentTestFailed()) return;
        QTemporaryDir elsewhere;
        QVERIFY(elsewhere.isValid());
        const QString target = elsewhere.filePath(QStringLiteral("victim"));
        writeFile(target, QStringLiteral("untouched\n"));
        const QString out = GuestVm::stateDir() + QStringLiteral("/diagnose.txt");
        QVERIFY(QFile::link(target, out));
        QVERIFY(GuestVm(sp).writeDiagnostics().ok);
        QVERIFY(!QFileInfo(out).isSymLink());
        QVERIFY(diagnoseText().startsWith(QStringLiteral("Remora guest diagnostics\n")));
        QFile f(target);
        QVERIFY(f.open(QIODevice::ReadOnly));
        QCOMPARE(f.readAll(), QByteArray("untouched\n"));
    }

    // A failed start is remembered where a later status (the Runners tab, another process) reads
    // it: the step's name and its one-line reason, not the logs that came with it.
    void failedStartIsRecordedForStatus() {
        GuestSpawner sp;
        reserveBlock();
        if (QTest::currentTestFailed()) return;
        QCOMPARE(GuestVm(sp).status().failedStep, QString());
        sp.qemuOpensMonitor = false;
        sp.alive = {false};
        sp.qemuLogTail = QStringLiteral("qemu-system-x86_64: something\nand more\n");
        QVERIFY(!GuestVm(sp, 5000).ensureRunning(guestConfig(), {}).ok);
        const GuestVm::Status st = GuestVm(sp).status();
        QVERIFY(!st.running);
        QCOMPARE(st.failedStep, QStringLiteral("QEMU started"));
        QCOMPARE(st.failureReason, QStringLiteral("the guest's QEMU exited at once (pid 4242)"));
    }
    void sshTimeLimitIsRecordedForStatus() {
        GuestSpawner sp;
        reserveBlock();
        if (QTest::currentTestFailed()) return;
        sp.probe = [](int) { return kRefused; };
        QVERIFY(!GuestVm(sp, 300).ensureRunning(guestConfig(), {}).ok);
        const GuestVm::Status st = GuestVm(sp).status();
        QCOMPARE(st.failedStep, QStringLiteral("SSH reachable"));
        QVERIFY2(st.failureReason.startsWith(QLatin1String(
                     "SSH and Docker did not become ready in the Linux guest within")),
                 qPrintable(st.failureReason));
        QVERIFY(!st.failureReason.contains(QLatin1Char('\n')));
    }
    // A provisioning command that hangs is killed at its deadline (runTimed's 124), and the start
    // names the provision step and the limit rather than waiting on it.
    void hungProvisioningNamesTheStep_data() {
        QTest::addColumn<QString>("tool");
        QTest::addColumn<QString>("argMarker");
        QTest::addColumn<QString>("reason");
        QTest::addColumn<QStringList>("removed");  // the half-written output, not left behind
        QTest::newRow("client key") << QStringLiteral("ssh-keygen") << QStringLiteral("remora-client")
                                    << QStringLiteral("ssh-keygen did not finish making client within 60 s")
                                    << QStringList{QStringLiteral("client"),
                                                   QStringLiteral("client.pub")};
        QTest::newRow("host key") << QStringLiteral("ssh-keygen") << QStringLiteral("remora-guest")
                                  << QStringLiteral("ssh-keygen did not finish making "
                                                    "ssh_host_ed25519_key within 60 s")
                                  << QStringList{QStringLiteral("ssh_host_ed25519_key"),
                                                 QStringLiteral("ssh_host_ed25519_key.pub")};
        QTest::newRow("system overlay") << kQemuImg << QStringLiteral("-b")
                                        << QStringLiteral("qemu-img did not finish creating the "
                                                          "system overlay within 60 s")
                                        << QStringList{QStringLiteral("system-overlay.qcow2")};
        QTest::newRow("data disk") << kQemuImg << QStringLiteral("256G")
                                   << QStringLiteral("qemu-img did not finish creating the data "
                                                     "disk within 60 s")
                                   << QStringList{QStringLiteral("data.qcow2")};
    }
    void hungProvisioningNamesTheStep() {
        QFETCH(QString, tool);
        QFETCH(QString, argMarker);
        QFETCH(QString, reason);
        QFETCH(QStringList, removed);
        GuestSpawner sp;
        reserveBlock();
        if (QTest::currentTestFailed()) return;
        sp.hangsProvision = [&](const QStringList &argv) {
            return argv.value(0) == tool && argv.contains(argMarker);
        };
        Log log;
        const StepResult r = GuestVm(sp, 30000).ensureRunning(guestConfig(), log.sink());
        QVERIFY(!r.ok);
        QCOMPARE(r.detail, QStringLiteral("guest start failed at step \"guest disks and keys "
                                          "ready\": ") + reason);
        QVERIFY(sp.qemuStarts.isEmpty());  // nothing past the step that hung
        QCOMPARE(sp.probes(), 0);
        QCOMPARE(sp.untimedProvision, 0);
        QVERIFY(!sp.provisionTimeouts.isEmpty());
        for (int t : sp.provisionTimeouts) QCOMPARE(t, 60000);
        for (const QString &f : removed)
            QVERIFY2(!QFileInfo::exists(GuestVm::stateDir() + QLatin1Char('/') + f), qPrintable(f));

        const GuestVm::Status st = GuestVm(sp).status();
        QVERIFY(!st.running);
        QCOMPARE(st.failedStep, QStringLiteral("guest disks and keys ready"));
        QCOMPARE(st.failureReason, reason);

        // The next start makes what the killed one did not, and gets through.
        sp.hangsProvision = {};
        const StepResult again = GuestVm(sp, 30000).ensureRunning(guestConfig(), {});
        QVERIFY2(again.ok, qPrintable(again.detail));
        for (const QString &f : removed) {
            QFile made(GuestVm::stateDir() + QLatin1Char('/') + f);
            if (f.endsWith(QLatin1String(".pub")) || !made.open(QIODevice::ReadOnly)) continue;
            QVERIFY2(made.readAll() != "partial", qPrintable(f));
        }
        QCOMPARE(GuestVm(sp).status().failedStep, QString());
    }
    // Any other failure of the same commands keeps its own message: only 124 is a time limit.
    void failedProvisioningIsNotCalledATimeLimit() {
        GuestSpawner sp;
        reserveBlock();
        if (QTest::currentTestFailed()) return;
        sp.hangsProvision = [](const QStringList &argv) {
            return argv.value(0) == kQemuImg && argv.contains(QStringLiteral("256G"));
        };
        sp.provisionRc = 1;
        const StepResult r = GuestVm(sp, 30000).ensureRunning(guestConfig(), {});
        QVERIFY(!r.ok);
        const GuestVm::Status st = GuestVm(sp).status();
        QCOMPARE(st.failedStep, QStringLiteral("guest disks and keys ready"));
        QCOMPARE(st.failureReason, QStringLiteral("qemu-img could not create the data disk"));
    }
    // Whatever the failure (a full disk, a tool that was killed), the half-written output goes, so
    // the next start makes it again rather than taking it as made.
    void failedProvisioningLeavesNothingHalfMade_data() {
        QTest::addColumn<QString>("tool");
        QTest::addColumn<QString>("argMarker");
        QTest::addColumn<int>("rc");
        QTest::addColumn<QString>("reason");
        QTest::addColumn<QStringList>("outputs");
        QTest::newRow("client key") << QStringLiteral("ssh-keygen") << QStringLiteral("remora-client")
                                    << 1 << QStringLiteral("ssh-keygen could not make client")
                                    << QStringList{QStringLiteral("client"),
                                                   QStringLiteral("client.pub")};
        QTest::newRow("host key") << QStringLiteral("ssh-keygen") << QStringLiteral("remora-guest")
                                  << 1
                                  << QStringLiteral("ssh-keygen could not make ssh_host_ed25519_key")
                                  << QStringList{QStringLiteral("ssh_host_ed25519_key"),
                                                 QStringLiteral("ssh_host_ed25519_key.pub")};
        QTest::newRow("system overlay") << kQemuImg << QStringLiteral("-b") << 1
                                        << QStringLiteral("qemu-img could not create the system overlay")
                                        << QStringList{QStringLiteral("system-overlay.qcow2")};
        QTest::newRow("data disk") << kQemuImg << QStringLiteral("256G") << 1
                                   << QStringLiteral("qemu-img could not create the data disk")
                                   << QStringList{QStringLiteral("data.qcow2")};
        QTest::newRow("data disk, killed") << kQemuImg << QStringLiteral("256G") << 9
                                           << QStringLiteral("qemu-img could not create the data disk")
                                           << QStringList{QStringLiteral("data.qcow2")};
    }
    void failedProvisioningLeavesNothingHalfMade() {
        QFETCH(QString, tool);
        QFETCH(QString, argMarker);
        QFETCH(int, rc);
        QFETCH(QString, reason);
        QFETCH(QStringList, outputs);
        GuestSpawner sp;
        reserveBlock();
        if (QTest::currentTestFailed()) return;
        sp.hangsProvision = [&](const QStringList &argv) {
            return argv.value(0) == tool && argv.contains(argMarker);
        };
        sp.provisionRc = rc;
        const StepResult r = GuestVm(sp, 30000).ensureRunning(guestConfig(), {});
        QVERIFY(!r.ok);
        QCOMPARE(r.detail, QStringLiteral("guest start failed at step \"guest disks and keys "
                                          "ready\": ") + reason);
        QVERIFY(sp.qemuStarts.isEmpty());
        QStringList paths;
        for (const QString &f : outputs) paths << GuestVm::stateDir() + QLatin1Char('/') + f;
        QCOMPARE(sp.halfMade, paths);  // they were there to remove
        for (const QString &p : paths) QVERIFY2(!QFileInfo::exists(p), qPrintable(p));

        sp.hangsProvision = {};
        const StepResult again = GuestVm(sp, 30000).ensureRunning(guestConfig(), {});
        QVERIFY2(again.ok, qPrintable(again.detail));
        for (const QString &p : paths) {
            QVERIFY2(QFileInfo::exists(p), qPrintable(p));
            QVERIFY2(readFile(p) != "partial", qPrintable(p));
        }
    }
    // Only what this start tried to make goes: the data disk, which holds the user's Android data,
    // and the keys that were there before stay as they are, through the failure and the next start.
    void failedProvisioningKeepsWhatWasThere() {
        GuestSpawner sp;
        reserveBlock();
        if (QTest::currentTestFailed()) return;
        const QStringList kept{QStringLiteral("data.qcow2"), QStringLiteral("client"),
                               QStringLiteral("client.pub"), QStringLiteral("ssh_host_ed25519_key"),
                               QStringLiteral("ssh_host_ed25519_key.pub")};
        const auto body = [](const QString &f) { return QStringLiteral("ssh-ed25519 kept-") + f; };
        for (const QString &f : kept) writeFile(GuestVm::stateDir() + QLatin1Char('/') + f, body(f));
        sp.hangsProvision = [](const QStringList &) { return true; };
        sp.provisionRc = 1;
        const StepResult r = GuestVm(sp, 30000).ensureRunning(guestConfig(), {});
        QVERIFY(!r.ok);
        QVERIFY2(r.detail.endsWith(QStringLiteral("qemu-img could not create the system overlay")),
                 qPrintable(r.detail));
        const QString overlay = GuestVm::stateDir() + QStringLiteral("/system-overlay.qcow2");
        QCOMPARE(sp.halfMade, QStringList{overlay});
        QVERIFY(!QFileInfo::exists(overlay));
        for (const QString &f : kept)
            QCOMPARE(readFile(GuestVm::stateDir() + QLatin1Char('/') + f), body(f).toUtf8());

        sp.hangsProvision = {};
        const StepResult again = GuestVm(sp, 30000).ensureRunning(guestConfig(), {});
        QVERIFY2(again.ok, qPrintable(again.detail));
        for (const QString &f : kept)
            QCOMPARE(readFile(GuestVm::stateDir() + QLatin1Char('/') + f), body(f).toUtf8());
    }
    // A data disk kept on another drive through a link looks missing while that drive is not
    // mounted. The failure must not cost the user the link, or the next start would make a new,
    // empty data disk in its place.
    void failedProvisioningKeepsALinkToTheDataDisk() {
        SKIP_ON_WINDOWS("QFile::link makes a shortcut file on Windows, not a symbolic link");
        GuestSpawner sp;
        reserveBlock();
        if (QTest::currentTestFailed()) return;
        QTemporaryDir drive;
        QVERIFY(drive.isValid());
        const QString mount = drive.filePath(QStringLiteral("mount"));
        const QString target = mount + QStringLiteral("/data.qcow2");
        const QString link = GuestVm::stateDir() + QStringLiteral("/data.qcow2");
        QVERIFY(QFile::link(target, link));
        sp.hangsProvision = [](const QStringList &argv) {
            return argv.value(0) == kQemuImg && argv.contains(QStringLiteral("256G"));
        };
        sp.provisionRc = 1;
        QVERIFY(!GuestVm(sp, 30000).ensureRunning(guestConfig(), {}).ok);
        QVERIFY(sp.halfMade.isEmpty());  // nowhere to write it
        QVERIFY(QFileInfo(link).isSymLink());

        // The drive is there and has no disk yet: what was half made on it goes, the link stays.
        QVERIFY(QDir().mkpath(mount));
        QVERIFY(!GuestVm(sp, 30000).ensureRunning(guestConfig(), {}).ok);
        QCOMPARE(sp.halfMade, QStringList{link});
        QVERIFY(!QFileInfo::exists(target));
        QVERIFY(QFileInfo(link).isSymLink());

        // The user's disk is back: the start uses it as it is.
        writeFile(target, QStringLiteral("the user's data"));
        const StepResult again = GuestVm(sp, 30000).ensureRunning(guestConfig(), {});
        QVERIFY2(again.ok, qPrintable(again.detail));
        QVERIFY(QFileInfo(link).isSymLink());
        QCOMPARE(readFile(target), QByteArray("the user's data"));
    }
    // A start that gets through forgets the failure before it; one that fails again replaces it.
    void successfulStartClearsTheRecordedFailure() {
        {
            GuestSpawner sp;
            reserveBlock();
            if (QTest::currentTestFailed()) return;
            sp.qemuOpensMonitor = false;
            sp.alive = {false};
            QVERIFY(!GuestVm(sp, 5000).ensureRunning(guestConfig(), {}).ok);
            QCOMPARE(GuestVm(sp).status().failedStep, QStringLiteral("QEMU started"));
        }
        GuestSpawner sp;
        reserveBlock();
        if (QTest::currentTestFailed()) return;
        const StepResult r = GuestVm(sp, 30000).ensureRunning(guestConfig(), {});
        QVERIFY2(r.ok, qPrintable(r.detail));
        const GuestVm::Status st = GuestVm(sp).status();
        QVERIFY(st.running);
        QCOMPARE(st.failedStep, QString());
        QCOMPARE(st.failureReason, QString());
        QVERIFY(!QFileInfo::exists(GuestVm::stateDir() + QStringLiteral("/last-start-failure.json")));
    }
    // What the record really holds when something else wrote it: no step is no failure, a
    // newline inside a value is cut at it, a directory or symlink in its place is never read,
    // and a failure recorded over a symlink replaces the link, never what it points at.
    void recordedFailureReadsOnlyWhatItShould() {
        GuestSpawner sp;
        reserveBlock();
        if (QTest::currentTestFailed()) return;
        const QString rec = GuestVm::stateDir() + QStringLiteral("/last-start-failure.json");
        writeFile(rec, QStringLiteral("{\"step\": \"\", \"reason\": \"x\"}"));
        QCOMPARE(GuestVm(sp).status().failedStep, QString());
        QCOMPARE(GuestVm(sp).status().failureReason, QString());
        writeFile(rec, QStringLiteral("{\"reason\": \"x\"}"));
        QCOMPARE(GuestVm(sp).status().failedStep, QString());
        writeFile(rec, QStringLiteral("not json"));
        QCOMPARE(GuestVm(sp).status().failedStep, QString());
        writeFile(rec, QStringLiteral("{\"step\": \"SSH reachable\\nextra\", "
                                      "\"reason\": \"timed out\\nmore\"}"));
        QCOMPARE(GuestVm(sp).status().failedStep, QStringLiteral("SSH reachable"));
        QCOMPARE(GuestVm(sp).status().failureReason, QStringLiteral("timed out"));
        QVERIFY(QFile::remove(rec));

        QVERIFY(QDir().mkpath(rec));
        QCOMPARE(GuestVm(sp).status().failedStep, QString());
        sp.qemuOpensMonitor = false;
        sp.alive = {false};
        const StepResult blocked = GuestVm(sp, 5000).ensureRunning(guestConfig(), {});
        QVERIFY(!blocked.ok);  // the start's own failure stands even when it cannot be recorded
        QVERIFY(blocked.detail.startsWith(QLatin1String("guest start failed at step \"QEMU started\"")));
        QVERIFY(QDir(rec).removeRecursively());

        QTemporaryDir elsewhere;
        QVERIFY(elsewhere.isValid());
        const QString target = elsewhere.filePath(QStringLiteral("victim"));
        writeFile(target, QStringLiteral("{\"step\": \"planted\"}"));
        QVERIFY(QFile::link(target, rec));
        QCOMPARE(GuestVm(sp).status().failedStep, QString());
        GuestSpawner again;
        reserveBlock();
        if (QTest::currentTestFailed()) return;
        again.qemuOpensMonitor = false;
        again.alive = {false};
        QVERIFY(!GuestVm(again, 5000).ensureRunning(guestConfig(), {}).ok);
        QVERIFY(!QFileInfo(rec).isSymLink());
        QCOMPARE(GuestVm(again).status().failedStep, QStringLiteral("QEMU started"));
        QFile f(target);
        QVERIFY(f.open(QIODevice::ReadOnly));
        QCOMPARE(f.readAll(), QByteArray("{\"step\": \"planted\"}"));
    }

    // Issue #7: Start in the window and `remora guest start` beside it. The second start comes
    // while the first is making the first key, and waits: one set of keys and disks, one QEMU.
    void twoStartsAtOnceMakeOneGuest() {
        reserveBlock();
        if (QTest::currentTestFailed()) return;
        GuestSpawner first, second;
        QSemaphore secondWaitsOrIsDone;
        Log secondLog;
        StepResult r1, r2;
        const std::unique_ptr<QThread> other(QThread::create([&] {
            r2 = GuestVm(second, 30000, 60000)
                     .ensureRunning(guestConfig(), [&](const QString &, const QString &text) {
                         secondLog.lines << text;
                         if (text.contains(kUnderWay)) secondWaitsOrIsDone.release();
                     });
            secondWaitsOrIsDone.release();
        }));
        bool met = false;
        first.hangsProvision = [&](const QStringList &) {
            if (!met) {
                other->start();
                met = secondWaitsOrIsDone.tryAcquire(1, 60000);
            }
            return false;
        };
        const std::unique_ptr<QThread> one(QThread::create(
            [&] { r1 = GuestVm(first, 30000, 60000).ensureRunning(guestConfig(), {}); }));
        one->start();
        QVERIFY(one->wait(120000));
        QVERIFY(other->wait(120000));
        QVERIFY(met);
        QVERIFY2(r1.ok, qPrintable(r1.detail));
        QVERIFY2(r2.ok, qPrintable(r2.detail));
        QCOMPARE(first.provisionTimeouts.size(), 4);
        QCOMPARE(second.provisionTimeouts.size(), 0);
        QCOMPARE(first.qemuStarts.size(), 1);
        QCOMPARE(second.qemuStarts.size(), 0);
        QVERIFY(secondLog.says(QStringLiteral("already running, pid 4242")));
        QCOMPARE(stateJson().value(QStringLiteral("qmpPort")).toInt(), qmpPort_);
        QVERIFY(!QFileInfo::exists(lockPath()));
    }

    // Another start has the lock and brings the guest up, on other ports than were recorded when
    // this one first looked: this one joins it there, and makes, removes and starts nothing.
    void waitingStartJoinsTheGuestTheOtherBroughtUp_data() {
        QTest::addColumn<bool>("monitorAnswers");
        QTest::newRow("its monitor answers") << true;
        QTest::newRow("its monitor is not open yet") << false;
    }
    void waitingStartJoinsTheGuestTheOtherBroughtUp() {
        QFETCH(bool, monitorAnswers);
        GuestSpawner sp;
        reserveBlock();
        if (QTest::currentTestFailed()) return;
        QLockFile holder(lockPath());
        QVERIFY(holder.tryLock(0));
        std::unique_ptr<FakeQmp> monitor;
        Log log;
        int waits = 0;
        const LineSink sink = [&](const QString &, const QString &text) {
            log.lines << text;
            if (!text.contains(kUnderWay) || ++waits != 1) return;
            for (const QString &f : guestFiles()) writeFile(statePath(f), QStringLiteral("first's ") + f);
            reserveBlock(7331, QStringLiteral("tcg"));
            if (QTest::currentTestFailed()) {
                holder.unlock();  // or the start below waits out its whole limit
                return;
            }
            monitor = std::make_unique<FakeQmp>(qmpPort_);
            if (monitorAnswers) QVERIFY(monitor->startListening());
            holder.unlock();
        };
        const StepResult r = GuestVm(sp, 30000, 60000).ensureRunning(guestConfig(), sink);
        if (QTest::currentTestFailed()) return;
        QVERIFY2(r.ok, qPrintable(r.detail));
        QCOMPARE(r.detail, QStringLiteral("guest running (tcg)"));
        QCOMPARE(waits, 1);
        QVERIFY(sp.provisionTimeouts.isEmpty());
        QCOMPARE(sp.untimedProvision, 0);
        QVERIFY(sp.qemuStarts.isEmpty());
        for (const QString &f : guestFiles())
            QCOMPARE(readFile(statePath(f)), (QStringLiteral("first's ") + f).toUtf8());
        QCOMPARE(stateJson().value(QStringLiteral("pid")).toInteger(), qint64(7331));
        const QStringList steps = log.steps();
        QCOMPARE(steps.mid(steps.size() - 3),
                 (QStringList{
                     QStringLiteral("guest start: QEMU started: ok (already running, pid 7331)"),
                     QStringLiteral("guest start: SSH reachable: ok (127.0.0.1:%1)").arg(sshPort_),
                     QStringLiteral("guest start: Docker reachable: ok")}));
        QVERIFY(!QFileInfo::exists(lockPath()));
    }

    // The other start lets go with no guest: this one does the work, and only what is missing now.
    // What the other did make, the data disk above all, stays as it is.
    void waitingStartDoesTheWorkWhenTheOtherFailed_data() {
        QTest::addColumn<QStringList>("made");
        QTest::addColumn<int>("commands");
        QTest::newRow("it made nothing") << QStringList() << 4;
        QTest::newRow("it made a key and the data disk")
            << QStringList{QStringLiteral("client"), QStringLiteral("client.pub"),
                           QStringLiteral("data.qcow2")} << 2;
    }
    void waitingStartDoesTheWorkWhenTheOtherFailed() {
        QFETCH(QStringList, made);
        QFETCH(int, commands);
        GuestSpawner sp;
        reserveBlock();
        if (QTest::currentTestFailed()) return;
        QLockFile holder(lockPath());
        QVERIFY(holder.tryLock(0));
        const LineSink sink = [&](const QString &, const QString &text) {
            if (!text.contains(kUnderWay)) return;
            for (const QString &f : made) writeFile(statePath(f), QStringLiteral("first's ") + f);
            holder.unlock();
        };
        const StepResult r = GuestVm(sp, 30000, 60000).ensureRunning(guestConfig(), sink);
        QVERIFY2(r.ok, qPrintable(r.detail));
        QCOMPARE(sp.provisionTimeouts.size(), commands);
        QCOMPARE(sp.qemuStarts.size(), 1);
        for (const QString &f : guestFiles()) QVERIFY2(QFileInfo::exists(statePath(f)), qPrintable(f));
        for (const QString &f : made)
            QCOMPARE(readFile(statePath(f)), (QStringLiteral("first's ") + f).toUtf8());
        QVERIFY(!QFileInfo::exists(lockPath()));
    }

    // The other start never lets go: the wait ends on its limit, by the step's name, and the guest's
    // files are what they were, there or not.
    void waitForAnotherStartHasALimit_data() {
        QTest::addColumn<bool>("provisioned");
        QTest::newRow("nothing made yet") << false;
        QTest::newRow("everything there") << true;
    }
    void waitForAnotherStartHasALimit() {
        QFETCH(bool, provisioned);
        GuestSpawner sp;
        reserveBlock();
        if (QTest::currentTestFailed()) return;
        if (provisioned)
            for (const QString &f : guestFiles()) writeFile(statePath(f), QStringLiteral("kept ") + f);
        QLockFile holder(lockPath());
        holder.setStaleLockTime(0);
        QVERIFY(holder.tryLock(0));
        const QMap<QString, QByteArray> before = stateFiles();
        Log log;
        const StepResult r = GuestVm(sp, 30000, 300).ensureRunning(guestConfig(), log.sink());
        QVERIFY(!r.ok);
        const QString reason = QStringLiteral("another start of Remora's Linux guest is still running "
                                              "(process %1)").arg(QCoreApplication::applicationPid());
        QCOMPARE(r.detail, QStringLiteral("guest start failed at step \"guest disks and keys "
                                          "ready\": ") + reason);
        QCOMPARE(log.lines.filter(kUnderWay).size(), 1);
        QVERIFY(sp.calls.isEmpty());
        QMap<QString, QByteArray> after = stateFiles();
        QVERIFY(after.remove(QStringLiteral("last-start-failure.json")) == 1);
        QCOMPARE(after, before);
        QLockFile again(lockPath());
        again.setStaleLockTime(0);
        QVERIFY(!again.tryLock(0));  // still the holder's
        const GuestVm::Status st = GuestVm(sp).status();
        QCOMPARE(st.failedStep, QStringLiteral("guest disks and keys ready"));
        QCOMPARE(st.failureReason, reason);
    }

    // The lock is held from the first key until the new QEMU was seen alive, and by then only: the
    // wait for SSH and Docker leaves it free.
    void startHoldsTheLockOnlyWhileItPreparesAndLaunches() {
        GuestSpawner sp;
        reserveBlock();
        if (QTest::currentTestFailed()) return;
        const auto held = [] {
            QLockFile l(lockPath());
            l.setStaleLockTime(0);
            return !l.tryLock(0);
        };
        QList<bool> provisioning, launching, waiting;
        sp.hangsProvision = [&](const QStringList &) {
            provisioning << held();
            return false;
        };
        sp.onWait = [&](int ms) { (ms == 3000 ? launching : waiting) << held(); };
        int asked = 0;
        sp.probe = [&](int) {
            waiting << held();
            return ++asked <= 2 ? kRefused : kDockerUp;
        };
        const StepResult r = GuestVm(sp, 30000).ensureRunning(guestConfig(), {});
        QVERIFY2(r.ok, qPrintable(r.detail));
        QCOMPARE(provisioning, (QList<bool>{true, true, true, true}));
        QCOMPARE(launching, QList<bool>{true});
        QVERIFY(waiting.size() >= 3);
        QVERIFY(!waiting.contains(true));
    }

    // Whatever a start came to, the next one finds the lock free.
    void nextStartDoesNotWait() {
        GuestSpawner sp;
        reserveBlock();
        if (QTest::currentTestFailed()) return;
        sp.hangsProvision = [](const QStringList &argv) {
            return argv.value(0) == kQemuImg && argv.contains(QStringLiteral("256G"));
        };
        QVERIFY(!GuestVm(sp, 30000).ensureRunning(guestConfig(), {}).ok);
        QVERIFY(!QFileInfo::exists(lockPath()));
        sp.hangsProvision = {};
        for (int start = 1; start <= 2; ++start) {
            Log log;
            const StepResult r = GuestVm(sp, 30000, 100).ensureRunning(guestConfig(), log.sink());
            QVERIFY2(r.ok, qPrintable(r.detail));
            QVERIFY(!log.says(kUnderWay));
            QVERIFY(!QFileInfo::exists(lockPath()));
            QCOMPARE(sp.qemuStarts.size(), start);
            sp.monitors.back()->shutDown();  // the guest is powered off before the next start
            sp.alive = {false, true};
        }
    }

    // A start that begins again inside itself takes its lock anew instead of waiting for itself.
    void retryDoesNotWaitForItself_data() {
        QTest::addColumn<bool>("exitsAtOnce");
        QTest::newRow("QEMU refused the controller") << true;
        QTest::newRow("the kernel panicked in XSAVE") << false;
    }
    void retryDoesNotWaitForItself() {
        QFETCH(bool, exitsAtOnce);
        GuestSpawner sp;
        reserveBlock();
        if (QTest::currentTestFailed()) return;
        if (exitsAtOnce) {
            sp.qemuLogTail = QStringLiteral("-accel whpx: failed to initialize whpx: Invalid argument\n");
            sp.qemuOpensMonitor = false;
            sp.alive = {false, true};
        } else {
            sp.console = fixture(QStringLiteral("guest_console_xsave_panic.txt"));
            sp.consoleAfterRetry = kBootedConsole;
        }
        sp.probe = [&sp](int) { return sp.qemuStarts.size() >= 2 ? kDockerUp : kRefused; };
        Log log;
        const StepResult r = GuestVm(sp, 30000, 100)
                                 .ensureRunning(guestConfig(QStringLiteral("whpx")), log.sink());
        QVERIFY2(r.ok, qPrintable(r.detail));
        QCOMPARE(sp.qemuStarts.size(), 2);
        QVERIFY(!log.says(kUnderWay));
        QVERIFY(!QFileInfo::exists(lockPath()));
    }

    // A guest that runs already is used without the lock, whoever has it.
    void runningGuestNeedsNoLock() {
        GuestSpawner sp;
        seedRunningGuest(sp, 7331, QStringLiteral("kvm"));
        if (QTest::currentTestFailed()) return;
        QLockFile holder(lockPath());
        QVERIFY(holder.tryLock(0));
        Log log;
        const StepResult r = GuestVm(sp, 30000, 100).ensureRunning(guestConfig(), log.sink());
        QVERIFY2(r.ok, qPrintable(r.detail));
        QVERIFY(!log.says(kUnderWay));
    }

    // Another start's guest came up between this one's look at state.json and at the monitor: what
    // it is joined as is what that start wrote, not what was there before.
    void joinedGuestIsTheOneThatAnswered() {
        GuestSpawner sp;
        reserveBlock();
        if (QTest::currentTestFailed()) return;
        FakeQmp monitor(qmpPort_);
        monitor.onConnect = [] { recordPid(7331, QStringLiteral("tcg")); };
        QVERIFY(monitor.startListening());
        Log log;
        const StepResult r = GuestVm(sp, 30000).ensureRunning(guestConfig(), log.sink());
        QVERIFY2(r.ok, qPrintable(r.detail));
        QCOMPARE(r.detail, QStringLiteral("guest running (tcg)"));
        QVERIFY(log.says(QStringLiteral("already running, pid 7331")));
        QVERIFY(sp.qemuStarts.isEmpty());
    }

    // The start before this one let go of the lock with its QEMU alive and the monitor not open yet.
    // That guest is joined once it answers. A pid that is dead, or from an older start and by now
    // anybody's, holds nothing up.
    void qemuLaunchedMomentsAgoIsWaitedFor_data() {
        QTest::addColumn<bool>("alive");
        QTest::addColumn<bool>("old");
        QTest::addColumn<int>("started");
        QTest::newRow("opening its monitor") << true << false << 0;
        QTest::newRow("dead") << false << false << 1;
        QTest::newRow("an old pid somebody else has now") << true << true << 1;
    }
    void qemuLaunchedMomentsAgoIsWaitedFor() {
        QFETCH(bool, alive);
        QFETCH(bool, old);
        QFETCH(int, started);
        GuestSpawner sp;
        reserveBlock(7331, QStringLiteral("kvm"));
        if (QTest::currentTestFailed()) return;
        if (old) QVERIFY(age(statePath(QStringLiteral("state.json")), 3600));
        sp.alive = {alive, true};
        std::unique_ptr<FakeQmp> monitor;
        int polls = 0;
        sp.onWait = [&](int ms) {
            if (ms != 500 || ++polls != 3) return;
            monitor = std::make_unique<FakeQmp>(qmpPort_);
            QVERIFY(monitor->startListening());
        };
        const StepResult r = GuestVm(sp, 30000).ensureRunning(guestConfig(), {});
        QVERIFY2(r.ok, qPrintable(r.detail));
        QCOMPARE(polls, started ? 0 : 3);
        QCOMPARE(sp.qemuStarts.size(), started);
        QCOMPARE(sp.provisionTimeouts.isEmpty(), started == 0);
    }

    // Two starts see the same panic. The other one has already put a new guest in its place: that
    // guest is joined, and not powered off under it.
    void retryDoesNotStopTheGuestThatReplacedItsOwn() {
        GuestSpawner sp;
        seedRunningGuest(sp, 7331, QStringLiteral("whpx"));
        if (QTest::currentTestFailed()) return;
        sp.console = fixture(QStringLiteral("guest_console_xsave_panic.txt"));
        sp.writeConsole();
        int asked = 0;
        sp.probe = [&asked](int) { return ++asked == 1 ? kRefused : kDockerUp; };
        sp.onProbe = [&](int n) {
            if (n != 1) return;
            recordPid(8442);
            sp.alive = {false};  // the QEMU this start was waiting for
        };
        Log log;
        const StepResult r =
            GuestVm(sp, 30000).ensureRunning(guestConfig(QStringLiteral("whpx")), log.sink());
        QVERIFY2(r.ok, qPrintable(r.detail));
        QVERIFY(log.says(QStringLiteral("already running, pid 8442")));
        QVERIFY(sp.qemuStarts.isEmpty());
        QVERIFY(!sp.monitorCommands().contains(QStringLiteral("system_powerdown")));
        QVERIFY(!sp.monitorCommands().contains(QStringLiteral("quit")));
    }

    // What a start remembers of its guest at the end goes into that guest's state only.
    void lateStateGoesOnlyToItsOwnGuest() {
        GuestSpawner sp;
        reserveBlock();
        if (QTest::currentTestFailed()) return;
        sp.probe = [&sp](int) { return sp.qemuStarts.size() >= 2 ? kDockerUp : kRefused; };
        sp.onProbe = [&](int) {
            if (sp.qemuStarts.size() == 2) recordPid(8442);
        };
        const StepResult r =
            GuestVm(sp, 400).ensureRunning(guestConfig(QStringLiteral("whpx")), {});
        QVERIFY2(r.ok, qPrintable(r.detail));
        QCOMPARE(stateJson().value(QStringLiteral("pid")).toInteger(), qint64(8442));
        QVERIFY(!stateJson().contains(QStringLiteral("qemuIrqchipFor")));
    }

    // A lock that cannot be made is said at once, with the file's name, and is no reason to wait.
    void lockThatCannotBeMadeFailsAtOnce_data() {
        QTest::addColumn<QString>("inTheWay");
        QTest::newRow("a folder in its place") << QStringLiteral("folder");
#ifndef Q_OS_WIN  // QFile::link makes a shortcut file there, and a folder has no mode bits
        QTest::newRow("a link to nothing") << QStringLiteral("dangling");
        QTest::newRow("a link to a file") << QStringLiteral("link");
        QTest::newRow("a folder nobody may write to") << QStringLiteral("mode");
#endif
    }
    void lockThatCannotBeMadeFailsAtOnce() {
        QFETCH(QString, inTheWay);
        GuestSpawner sp;
        reserveBlock();
        if (QTest::currentTestFailed()) return;
        QTemporaryDir elsewhere;
        QVERIFY(elsewhere.isValid());
        const QString target = elsewhere.filePath(QStringLiteral("victim"));
        // Empty when the folder is not there; setting that would lock one made further down.
        const QFile::Permissions was = QFile::permissions(GuestVm::stateDir());
        const auto restore = qScopeGuard([&] {
            if (was) QFile::setPermissions(GuestVm::stateDir(), was);
        });
        if (inTheWay == QLatin1String("folder")) QVERIFY(QDir().mkpath(lockPath()));
        if (inTheWay == QLatin1String("link")) writeFile(target, QStringLiteral("untouched"));
        if (inTheWay == QLatin1String("link") || inTheWay == QLatin1String("dangling"))
            QVERIFY(QFile::link(target, lockPath()));
        if (inTheWay == QLatin1String("mode")) {
            QVERIFY(QFile::setPermissions(GuestVm::stateDir(), QFile::ReadOwner | QFile::ExeOwner));
            if (QFile f(statePath(QStringLiteral("probe"))); f.open(QIODevice::WriteOnly))
                QSKIP("this user may write anywhere, so no folder refuses the lock");
        }
        const QMap<QString, QByteArray> before = stateFiles();
        Log log;
        const StepResult r = GuestVm(sp, 30000, 60000).ensureRunning(guestConfig(), log.sink());
        QVERIFY(!r.ok);
        QCOMPARE(r.detail,
                 QStringLiteral("guest start failed at step \"guest disks and keys ready\": cannot "
                                "make the lock file %1").arg(QDir::toNativeSeparators(lockPath())) +
                     (inTheWay == QLatin1String("mode")
                          ? QString()
                          : QStringLiteral(": a folder or a link is in its place")));
        QVERIFY(!log.says(kUnderWay));
        QVERIFY(sp.calls.isEmpty());
        QMap<QString, QByteArray> after = stateFiles();
        after.remove(QStringLiteral("last-start-failure.json"));
        QCOMPARE(after, before);
        QCOMPARE(readFile(target), inTheWay == QLatin1String("link") ? QByteArray("untouched")
                                                                    : QByteArray());
        QCOMPARE(QFileInfo::exists(target), inTheWay == QLatin1String("link"));
    }

    // A start that died left its lock behind: its process is gone, or a power cut left the file
    // with no process in it. Neither holds up the next start.
    void lockLeftBehindIsTaken_data() {
        QTest::addColumn<QByteArray>("body");
        // Above any pid the system gives out.
        QTest::newRow("dead process") << QByteArray("2147483000\nremora\n\n");
        QTest::newRow("empty") << QByteArray();
        QTest::newRow("zeroes") << QByteArray(64, '\0');
        QTest::newRow("no number") << QByteArray("remora\nremora\n\n");
    }
    void lockLeftBehindIsTaken() {
        QFETCH(QByteArray, body);
        GuestSpawner sp;
        reserveBlock();
        if (QTest::currentTestFailed()) return;
        {
            QFile f(lockPath());
            QVERIFY(f.open(QIODevice::WriteOnly));
            QCOMPARE(f.write(body), qint64(body.size()));
        }
        QVERIFY(age(lockPath(), 600));
        Log log;
        const StepResult r = GuestVm(sp, 30000, 100).ensureRunning(guestConfig(), log.sink());
        QVERIFY2(r.ok, qPrintable(r.detail));
        QVERIFY(!log.says(kUnderWay));
        QVERIFY(!QFileInfo::exists(lockPath()));
    }
    // Neither age nor a missing name takes the lock from a start that is alive.
    void slowStartKeepsItsLock_data() {
        QTest::addColumn<bool>("old");
        QTest::newRow("held for an hour") << true;
        QTest::newRow("taken just now, no process written yet") << false;
    }
    void slowStartKeepsItsLock() {
        QFETCH(bool, old);
        GuestSpawner sp;
        reserveBlock();
        if (QTest::currentTestFailed()) return;
        QLockFile holder(lockPath());
        holder.setStaleLockTime(0);
        if (old) {
            QVERIFY(holder.tryLock(0));
#ifndef Q_OS_WIN  // the holder shares its file for reading only there
            QVERIFY(age(lockPath(), 3600));
#endif
        } else {
            writeFile(lockPath(), QString());
        }
        const StepResult r = GuestVm(sp, 30000, 200).ensureRunning(guestConfig(), {});
        QVERIFY(!r.ok);
        QVERIFY2(r.detail.contains(QLatin1String(
                     "another start of Remora's Linux guest is still running")),
                 qPrintable(r.detail));
        QVERIFY(sp.calls.isEmpty());
        QVERIFY(QFileInfo::exists(lockPath()));
    }

    // `remora guest reset-system` beside a start that is still preparing the guest: nothing is
    // touched while the start has the lock, and once it let go without a guest the reset does its
    // work.
    void resetWaitsForTheStartUnderWay() {
        GuestSpawner sp;
        seedStoppedGuest();
        if (QTest::currentTestFailed()) return;
        sp.alive = {false};
        QLockFile holder(lockPath());
        QVERIFY(holder.tryLock(0));
        const QMap<QString, QByteArray> before = stateFiles();
        int polls = 0, changed = 0;
        sp.onWait = [&](int) {
            if (!holder.isLocked()) return;
            if (stateFiles() != before) ++changed;
            if (++polls == 3) holder.unlock();
        };
        Log log;
        const StepResult r = GuestVm(sp, 0, 60000).resetSystem(log.sink());
        QVERIFY2(r.ok, qPrintable(r.detail));
        QCOMPARE(polls, 3);
        QCOMPARE(changed, 0);
        QCOMPARE(log.lines.filter(kUnderWay).size(), 1);
        QCOMPARE(resetFault(), QString());
    }

    // The same with a real start, met while it makes the first key: the reset waits, then powers
    // down the guest that start launched before its disk goes.
    void resetBesideAStartStopsTheGuestItLaunched() {
        reserveBlock();
        if (QTest::currentTestFailed()) return;
        GuestSpawner starting, resetting;
        QSemaphore resetWaitsOrIsDone;
        StepResult started, reset;
        const std::unique_ptr<QThread> other(QThread::create([&] {
            reset = GuestVm(resetting, 0, 60000)
                        .resetSystem([&](const QString &, const QString &text) {
                            if (text.contains(kUnderWay)) resetWaitsOrIsDone.release();
                        });
            resetWaitsOrIsDone.release();
        }));
        bool met = false;
        starting.hangsProvision = [&](const QStringList &) {
            if (!met) {
                other->start();
                met = resetWaitsOrIsDone.tryAcquire(1, 60000);
            }
            return false;
        };
        started = GuestVm(starting, 30000, 60000).ensureRunning(guestConfig(), {});
        QVERIFY(other->wait(120000));
        QVERIFY(met);
        QVERIFY2(started.ok, qPrintable(started.detail));
        QVERIFY2(reset.ok, qPrintable(reset.detail));
        QCOMPARE(starting.qemuStarts.size(), 1);
        QVERIFY(starting.monitorCommands().contains(QStringLiteral("system_powerdown")));
        QVERIFY(!starting.monitors.back()->listening());
        QVERIFY(!QFileInfo::exists(statePath(QStringLiteral("system-overlay.qcow2"))));
        QVERIFY(QFileInfo::exists(statePath(QStringLiteral("data.qcow2"))));
        QCOMPARE(stateJson().value(QStringLiteral("imageSha")).toString(), QString());
        QVERIFY(!QFileInfo::exists(lockPath()));
    }

    // The start never lets go: the reset gives up on the same limit as a second start, says whose
    // start it was, and leaves every file and a running guest alone.
    void resetWaitForAStartHasALimit_data() {
        QTest::addColumn<bool>("running");
        QTest::newRow("no guest yet") << false;
        QTest::newRow("its guest answers already") << true;
    }
    void resetWaitForAStartHasALimit() {
        QFETCH(bool, running);
        GuestSpawner sp;
        seedStoppedGuest();
        if (QTest::currentTestFailed()) return;
        FakeQmp monitor(qmpPort_);
        if (running) QVERIFY(monitor.startListening());
        QLockFile holder(lockPath());
        holder.setStaleLockTime(0);
        QVERIFY(holder.tryLock(0));
        const QMap<QString, QByteArray> before = stateFiles();
        Log log;
        const StepResult r = GuestVm(sp, 0, 300).resetSystem(log.sink());
        QVERIFY(!r.ok);
        QCOMPARE(r.detail, QStringLiteral("guest system not reset: another start of Remora's Linux "
                                          "guest is still running (process %1)")
                               .arg(QCoreApplication::applicationPid()));
        QCOMPARE(log.lines.filter(kUnderWay).size(), 1);
        QCOMPARE(stateFiles(), before);
        QCOMPARE(monitor.listening(), running);
        QVERIFY(!monitor.commands().contains(QStringLiteral("system_powerdown")));
        QLockFile again(lockPath());
        again.setStaleLockTime(0);
        QVERIFY(!again.tryLock(0));  // still the holder's
    }

    // A start let go of the lock with its QEMU alive and the monitor not open yet. That is a running
    // guest: it is waited for and told to power down, and its disk goes only after that.
    void resetStopsAGuestWhoseMonitorOpensLate() {
        GuestSpawner sp;
        seedStoppedGuest();
        if (QTest::currentTestFailed()) return;
        FakeQmp monitor(qmpPort_);
        int polls = 0, stopping = 0, diskGone = 0;
        sp.onWait = [&](int ms) {
            if (!QFileInfo::exists(statePath(QStringLiteral("system-overlay.qcow2")))) ++diskGone;
            if (ms == 1000) ++stopping;
            if (ms == 500 && ++polls == 3) QVERIFY(monitor.startListening());
        };
        const StepResult r = GuestVm(sp, 0, 100).resetSystem({});
        QVERIFY2(r.ok, qPrintable(r.detail));
        QCOMPARE(polls, 3);
        QVERIFY(monitor.commands().contains(QStringLiteral("system_powerdown")));
        QVERIFY(!monitor.listening());
        QVERIFY(stopping >= 1);
        QCOMPARE(diskGone, 0);
        QCOMPARE(resetFault(), QString());
    }

    // The same QEMU, and its monitor never opens: nobody can stop it, so its disk stays. That holds
    // too when the wait carries state.json past the age at which its pid is no longer asked about.
    void resetLeavesAQemuThatNeverAnswers_data() {
        QTest::addColumn<bool>("growsOld");
        QTest::newRow("launched just now") << false;
        QTest::newRow("launched almost a minute ago") << true;
    }
    void resetLeavesAQemuThatNeverAnswers() {
        QFETCH(bool, growsOld);
        GuestSpawner sp;
        seedStoppedGuest();
        if (QTest::currentTestFailed()) return;
        const QMap<QString, QByteArray> before = stateFiles();
        int polls = 0;
        sp.onWait = [&](int) {
            if (++polls == 3 && growsOld) QVERIFY(age(statePath(QStringLiteral("state.json")), 3600));
        };
        const StepResult r = GuestVm(sp, 0, 100).resetSystem({});
        QVERIFY(!r.ok);
        QCOMPARE(r.detail, QStringLiteral("guest system not reset: the guest's QEMU (pid 7331) is "
                                          "running but does not answer, so it cannot be stopped"));
        QCOMPARE(polls, 20);
        QCOMPARE(stateFiles(), before);
    }

    // A guest that answers and ignores both the power button and the quit.
    void resetOfAGuestThatWillNotStopChangesNothing() {
        GuestSpawner sp;
        seedStoppedGuest();
        if (QTest::currentTestFailed()) return;
        FakeQmp monitor(qmpPort_);
        monitor.staysUp = true;
        QVERIFY(monitor.startListening());
        const QMap<QString, QByteArray> before = stateFiles();
        const StepResult r = GuestVm(sp, 0, 100).resetSystem({});
        QVERIFY(!r.ok);
        QCOMPARE(r.detail, QStringLiteral("the guest's QEMU (pid 7331) would not stop"));
        QVERIFY(monitor.commands().contains(QStringLiteral("quit")));
        QCOMPARE(stateFiles(), before);
    }

    // What only looks like such a QEMU holds a reset up no longer than it takes to tell.
    void resetDoesNotWaitForAQemuThatIsGone_data() {
        QTest::addColumn<QList<bool>>("alive");
        QTest::addColumn<bool>("old");
        QTest::addColumn<int>("waits");
        QTest::newRow("stopped") << QList<bool>{false} << false << 0;
        QTest::newRow("exits while it is waited for") << QList<bool>{true, true, false} << false << 2;
        QTest::newRow("an old pid somebody else has now") << QList<bool>{true} << true << 0;
    }
    void resetDoesNotWaitForAQemuThatIsGone() {
        QFETCH(QList<bool>, alive);
        QFETCH(bool, old);
        QFETCH(int, waits);
        GuestSpawner sp;
        seedStoppedGuest();
        if (QTest::currentTestFailed()) return;
        if (old) QVERIFY(age(statePath(QStringLiteral("state.json")), 3600));
        sp.alive = alive;
        int polls = 0;
        sp.onWait = [&](int) { ++polls; };
        const StepResult r = GuestVm(sp, 0, 100).resetSystem({});
        QVERIFY2(r.ok, qPrintable(r.detail));
        QCOMPARE(polls, waits);
        QCOMPARE(resetFault(), QString());

        // The reset wrote state.json just now, with that pid in it. A second one is not fooled.
        sp.alive = {true};
        polls = 0;
        const StepResult second = GuestVm(sp, 0, 100).resetSystem({});
        QVERIFY2(second.ok, qPrintable(second.detail));
        QCOMPARE(polls, 0);
        QCOMPARE(resetFault(), QString());
    }

    // No state directory: there is nothing to reset, and none of a guest's files is made up.
    void resetWithoutAStateDirectory() {
        {
            // With no state.json the default port is asked. A guest somebody really runs there is
            // not this test's to stop.
            QTcpServer defaultPort;
            if (!defaultPort.listen(QHostAddress::LocalHost, 47021))
                QSKIP("the guest's default control port is in use on this machine");
        }
        QVERIFY(!QFileInfo::exists(GuestVm::stateDir()));
        GuestSpawner sp;
        Log log;
        const StepResult r = GuestVm(sp, 0, 100).resetSystem(log.sink());
        QVERIFY2(r.ok, qPrintable(r.detail));
        QVERIFY2(stateFiles().isEmpty(), qPrintable(stateFiles().keys().join(QLatin1Char(' '))));
        QVERIFY(log.lines.isEmpty());
        QVERIFY(sp.calls.isEmpty());
    }

    // A file where the state directory belongs is not one that was reset.
    void resetWithAFileForAStateDirectory() {
        const QString dir = GuestVm::stateDir();
        QVERIFY(QDir().mkpath(QFileInfo(dir).path()));
        writeFile(dir, QStringLiteral("not a folder"));
        const auto remove = qScopeGuard([&dir] { QFile::remove(dir); });
        GuestSpawner sp;
        const StepResult r = GuestVm(sp, 0, 100).resetSystem({});
        QVERIFY(!r.ok);
        QCOMPARE(r.detail, QStringLiteral("guest system not reset: cannot create ") + dir);
        QCOMPARE(readFile(dir), QByteArray("not a folder"));
    }

    // A state directory that was moved to another drive, with a link left in its place.
    void resetFollowsALinkedStateDirectory() {
        SKIP_ON_WINDOWS("QFile::link makes a shortcut file on Windows, not a symbolic link");
        GuestSpawner sp;
        seedStoppedGuest();
        if (QTest::currentTestFailed()) return;
        sp.alive = {false};
        const QString moved = GuestVm::stateDir() + QStringLiteral("-moved");
        const auto restore = qScopeGuard([&moved] {
            if (QFileInfo(GuestVm::stateDir()).isSymLink()) QFile::remove(GuestVm::stateDir());
            QDir(moved).removeRecursively();
        });
        QVERIFY(QDir().rename(GuestVm::stateDir(), moved));
        QVERIFY(QFile::link(moved, GuestVm::stateDir()));
        const StepResult r = GuestVm(sp, 0, 100).resetSystem({});
        QVERIFY2(r.ok, qPrintable(r.detail));
        QCOMPARE(resetFault(), QString());
        QVERIFY(QFileInfo(GuestVm::stateDir()).isSymLink());
        QVERIFY(!QFileInfo::exists(moved + QStringLiteral("/system-overlay.qcow2")));
    }

    // The old disk cannot be removed, as on Windows while QEMU still has it open; a folder stands in
    // for that here. The reset tries again for a while, and does not claim what did not happen.
    void resetNeedsTheOldDiskGone_data() {
        QTest::addColumn<bool>("comesFree");
        QTest::newRow("let go of a little later") << true;
        QTest::newRow("never let go of") << false;
    }
    void resetNeedsTheOldDiskGone() {
        QFETCH(bool, comesFree);
        GuestSpawner sp;
        seedStoppedGuest();
        if (QTest::currentTestFailed()) return;
        sp.alive = {false};
        const QString overlay = statePath(QStringLiteral("system-overlay.qcow2"));
        QVERIFY(QFile::remove(overlay));
        QVERIFY(QDir().mkpath(overlay));
        const QMap<QString, QByteArray> before = stateFiles();
        int polls = 0;
        sp.onWait = [&](int) {
            if (++polls != 3 || !comesFree) return;
            QVERIFY(QDir().rmdir(overlay));
            writeFile(overlay, QStringLiteral("free"));
        };
        const StepResult r = GuestVm(sp, 0, 100).resetSystem({});
        QCOMPARE(r.ok, comesFree);
        QCOMPARE(polls, comesFree ? 3 : 20);
        if (comesFree) {
            QCOMPARE(resetFault(), QString());
            return;
        }
        QCOMPARE(r.detail, QStringLiteral("guest system not reset: cannot remove ") +
                               QDir::toNativeSeparators(overlay));
        QCOMPARE(stateFiles(), before);
    }

    // state.json cannot be written, so what it says of the old system disk stands.
    void resetThatCannotSaveTheStateSaysSo() {
        GuestSpawner sp;
        for (const QString &f : guestFiles()) {
            QVERIFY(QDir().mkpath(GuestVm::stateDir()));
            writeFile(statePath(f), QStringLiteral("kept ") + f);
        }
        {
            QTcpServer defaultPort;  // as in resetWithoutAStateDirectory
            if (!defaultPort.listen(QHostAddress::LocalHost, 47021))
                QSKIP("the guest's default control port is in use on this machine");
        }
        QVERIFY(QDir().mkpath(statePath(QStringLiteral("state.json"))));
        const StepResult r = GuestVm(sp, 0, 100).resetSystem({});
        QVERIFY(!r.ok);
        QCOMPARE(r.detail, QStringLiteral("the guest's system disk was removed, but its state could "
                                          "not be saved in %1")
                               .arg(QDir::toNativeSeparators(GuestVm::stateDir())));
        QCOMPARE(readFile(statePath(QStringLiteral("data.qcow2"))), QByteArray("kept data.qcow2"));
        QVERIFY(!QFileInfo::exists(lockPath()));
    }

    // A lock left by a start that died does not hold a reset up, and one that cannot be made is said
    // at once.
    void resetAndALockNoStartHolds_data() {
        QTest::addColumn<bool>("folder");
        QTest::newRow("its process is gone") << false;
        QTest::newRow("a folder in its place") << true;
    }
    void resetAndALockNoStartHolds() {
        QFETCH(bool, folder);
        GuestSpawner sp;
        seedStoppedGuest();
        if (QTest::currentTestFailed()) return;
        sp.alive = {false};
        if (folder) QVERIFY(QDir().mkpath(lockPath()));
        else writeFile(lockPath(), QStringLiteral("2147483000\nremora\n\n"));
        const QMap<QString, QByteArray> before = stateFiles();
        Log log;
        const StepResult r = GuestVm(sp, 0, 60000).resetSystem(log.sink());
        QCOMPARE(r.ok, !folder);
        QVERIFY(!log.says(kUnderWay));
        if (!folder) {
            QCOMPARE(resetFault(), QString());
            return;
        }
        QCOMPARE(r.detail, QStringLiteral("guest system not reset: cannot make the lock file %1: a "
                                          "folder or a link is in its place")
                               .arg(QDir::toNativeSeparators(lockPath())));
        QCOMPARE(stateFiles(), before);
    }

    // The Runners tab's chip for the guest's row.
    void runnerChipForAFailedStart() {
        const QString dir = GuestVm::stateDir();
        const GuestChip c = guestRunnerChip(false, QStringLiteral("SSH reachable"),
                                            QStringLiteral("SSH and Docker did not become ready"),
                                            {}, dir);
        QCOMPARE(c.text, QStringLiteral("✕ guest start failed: SSH reachable"));
        QCOMPARE(c.state, QStringLiteral("down"));
        QVERIFY2(c.tooltip.contains(QStringLiteral("step \"SSH reachable\" failed: SSH and Docker "
                                                   "did not become ready")),
                 qPrintable(c.tooltip));
        QVERIFY2(c.tooltip.contains(QDir::toNativeSeparators(dir + QStringLiteral("/console.log"))),
                 qPrintable(c.tooltip));
        QVERIFY(c.tooltip.contains(QStringLiteral("remora guest diagnose")));
        QVERIFY(c.tooltip.contains(QDir::toNativeSeparators(dir + QStringLiteral("/diagnose.txt"))));
        // A record without a reason still names the step, and no dangling colon.
        const GuestChip bare = guestRunnerChip(false, QStringLiteral("QEMU started"), {}, {}, dir);
        QCOMPARE(bare.text, QStringLiteral("✕ guest start failed: QEMU started"));
        QVERIFY(bare.tooltip.contains(QStringLiteral("step \"QEMU started\" failed\n")));
    }
    void runnerChipForAStoppedGuest() {
        const GuestChip c = guestRunnerChip(false, {}, {}, {}, GuestVm::stateDir());
        QCOMPARE(c.text, QStringLiteral("○ guest stopped"));
        QCOMPARE(c.state, QStringLiteral("down"));
        QVERIFY(c.tooltip.startsWith(QStringLiteral("Connect starts Remora's Linux guest.")));
    }
    void runnerChipForARunningGuest() {
        const QString err = QStringLiteral("Cannot connect to the Docker daemon at "
                                           "unix:///var/run/docker.sock");
        // A failure left from an earlier start does not hide that the guest now runs.
        const GuestChip c = guestRunnerChip(true, QStringLiteral("Docker reachable"),
                                            QStringLiteral("old"), err, GuestVm::stateDir());
        QCOMPARE(c.text, QStringLiteral("? guest unavailable"));
        QCOMPARE(c.state, QStringLiteral("unknown"));
        QVERIFY(c.tooltip.contains(err));
        // Docker answered: the container's own state is the row's.
        QCOMPARE(guestRunnerChip(true, QStringLiteral("Docker reachable"), QStringLiteral("old"),
                                 {}, GuestVm::stateDir()).text,
                 QString());
    }

    // `remora guest status`.
    static GuestVm::Status stoppedStatus() {
        GuestVm::Status st;
        st.shipped = true;
        st.provisioned = true;
        st.image = QStringLiteral("Alpine 3.21, kernel 6.12");
        return st;
    }
    static QString baseStatusText(const QString &dir) {
        return QStringLiteral("guest:   stopped\nimage:   Alpine 3.21, kernel 6.12\nstate:   ") +
               QDir::toNativeSeparators(dir) + QLatin1Char('\n');
    }
    void statusTextForAFailedStart() {
        const QString dir = GuestVm::stateDir();
        GuestVm::Status st = stoppedStatus();
        st.failedStep = QStringLiteral("SSH reachable");
        st.failureReason = QStringLiteral("SSH and Docker did not become ready");
        const QString t = guestStatusText(st, GuestVm::imageDir(), dir);
        QVERIFY2(t.startsWith(baseStatusText(dir)), qPrintable(t));
        QVERIFY2(t.contains(QStringLiteral("\nlast start failed: SSH reachable: SSH and Docker did "
                                           "not become ready\n")),
                 qPrintable(t));
        QVERIFY(t.contains(QDir::toNativeSeparators(dir + QStringLiteral("/console.log"))));
        QVERIFY(t.contains(QStringLiteral("remora guest diagnose")));
        QVERIFY(t.contains(QDir::toNativeSeparators(dir + QStringLiteral("/diagnose.txt"))));
        QVERIFY(t.endsWith(QLatin1Char('\n')));
        // No reason recorded: the step alone, and no dangling colon.
        st.failureReason.clear();
        QVERIFY(guestStatusText(st, GuestVm::imageDir(), dir)
                    .contains(QStringLiteral("\nlast start failed: SSH reachable\n")));
        // A line break inside the record stays on the one line.
        st.failedStep = QStringLiteral("QEMU started\n");
        st.failureReason = QStringLiteral("QEMU exited\nwith code 1");
        const QString nl = guestStatusText(st, GuestVm::imageDir(), dir);
        QVERIFY2(nl.contains(QStringLiteral("\nlast start failed: QEMU started: QEMU exited with "
                                            "code 1\n")),
                 qPrintable(nl));
    }
    void statusTextForAStoppedGuest() {
        const QString dir = GuestVm::stateDir();
        QCOMPARE(guestStatusText(stoppedStatus(), GuestVm::imageDir(), dir), baseStatusText(dir));
        // A step that is only whitespace is no failure either.
        GuestVm::Status st = stoppedStatus();
        st.failedStep = QStringLiteral(" \n");
        st.failureReason = QStringLiteral("stray");
        QCOMPARE(guestStatusText(st, GuestVm::imageDir(), dir), baseStatusText(dir));
    }
    void statusTextForARunningGuest() {
        const QString dir = GuestVm::stateDir();
        GuestVm::Status st = stoppedStatus();
        st.running = true;
        st.pid = 4242;
        st.sshPort = 2222;
        st.accel = QStringLiteral("whpx");
        st.failedStep = QStringLiteral("Docker reachable");
        st.failureReason = QStringLiteral("old");
        QCOMPARE(guestStatusText(st, GuestVm::imageDir(), dir),
                 QStringLiteral("guest:   running (whpx, pid 4242, ssh on 127.0.0.1:2222)\n"
                                "image:   Alpine 3.21, kernel 6.12\nstate:   ") +
                     QDir::toNativeSeparators(dir) + QLatin1Char('\n'));
    }
    void statusTextNotShippedNorProvisioned() {
        const QString img = GuestVm::imageDir();
        const QString dir = GuestVm::stateDir();
        GuestVm::Status st;
        QCOMPARE(guestStatusText(st, img, dir),
                 QStringLiteral("guest:   stopped\nimage:   not installed (expected in ") +
                     QDir::toNativeSeparators(img) + QStringLiteral(")\nstate:   ") +
                     QDir::toNativeSeparators(dir) +
                     QStringLiteral(" (nothing provisioned yet)\n"));
        // The failure line still follows today's lines unchanged.
        st.failedStep = QStringLiteral("disks created");
        const QString t = guestStatusText(st, img, dir);
        QVERIFY(t.contains(QStringLiteral(" (nothing provisioned yet)\nlast start failed: disks "
                                          "created\n")));
    }

private:
    static QString statePath(const QString &file) {
        return GuestVm::stateDir() + QLatin1Char('/') + file;
    }
    static QString lockPath() { return statePath(QStringLiteral("start.lock")); }
    // What a start makes for the guest.
    static QStringList guestFiles() {
        return {QStringLiteral("data.qcow2"),
                QStringLiteral("system-overlay.qcow2"),
                QStringLiteral("client"),
                QStringLiteral("client.pub"),
                QStringLiteral("ssh_host_ed25519_key"),
                QStringLiteral("ssh_host_ed25519_key.pub"),
                QStringLiteral("known_hosts")};
    }
    // A provisioned guest whose monitor does not answer, recorded a moment ago as pid 7331.
    void seedStoppedGuest() {
        reserveBlock(7331, QStringLiteral("kvm"));
        if (QTest::currentTestFailed()) return;
        for (const QString &f : guestFiles()) writeFile(statePath(f), QStringLiteral("kept ") + f);
    }
    // What a reset of that guest left undone or did too much of; empty when it is as it should be.
    QString resetFault() const {
        for (const QString &f : guestFiles()) {
            const bool overlay = f == QLatin1String("system-overlay.qcow2");
            if (overlay && QFileInfo::exists(statePath(f))) return f + QStringLiteral(" is still there");
            if (!overlay && readFile(statePath(f)) != (QStringLiteral("kept ") + f).toUtf8())
                return f + QStringLiteral(" was touched");
        }
        const QJsonObject s = stateJson();
        if (!s.value(QStringLiteral("imageSha")).toString().isEmpty())
            return QStringLiteral("state.json still names the image");
        if (s.value(QStringLiteral("qmpPort")).toInt() != qmpPort_ ||
            s.value(QStringLiteral("sshPort")).toInt() != sshPort_ ||
            s.value(QStringLiteral("adbLocalFirst")).toInt() != adbPort_)
            return QStringLiteral("state.json has other ports");
        return QFileInfo::exists(lockPath()) ? QStringLiteral("start.lock is still there") : QString();
    }
    // Everything in the state directory, by name. A held lock's file has a name and no contents:
    // Windows need not let another handle read it.
    static QMap<QString, QByteArray> stateFiles() {
        QMap<QString, QByteArray> files;
        const QStringList names = QDir(GuestVm::stateDir())
                                      .entryList(QDir::AllEntries | QDir::System | QDir::Hidden |
                                                 QDir::NoDotAndDotDot);
        for (const QString &f : names)
            files.insert(f, f == QLatin1String("start.lock") ? QByteArray() : readFile(statePath(f)));
        return files;
    }
    static bool age(const QString &file, int seconds) {
        QFile f(file);
        return f.open(QIODevice::ReadWrite) &&
               f.setFileTime(QDateTime::currentDateTimeUtc().addSecs(-seconds),
                             QFileDevice::FileModificationTime);
    }
    static void recordPid(qint64 pid, const QString &accel = {}) {
        QJsonObject o = stateJson();
        o.insert(QStringLiteral("pid"), pid);
        if (!accel.isEmpty()) o.insert(QStringLiteral("accel"), accel);
        QFile f(statePath(QStringLiteral("state.json")));
        QVERIFY(f.open(QIODevice::WriteOnly));
        f.write(QJsonDocument(o).toJson());
    }
    static QString diagnoseText() {
        QFile f(GuestVm::stateDir() + QStringLiteral("/diagnose.txt"));
        return f.open(QIODevice::ReadOnly) ? QString::fromUtf8(f.readAll()) : QString();
    }
    // What the report says of one check: every line under its name, without the name.
    static QStringList diagnoseLines(const QString &step) {
        QStringList said;
        for (const QString &l : diagnoseText().split(QLatin1Char('\n')))
            if (l.startsWith(step + QStringLiteral(": "))) said << l.mid(step.size() + 2);
        return said;
    }
    static QStringList acceleratorLines() { return diagnoseLines(QStringLiteral("accelerator")); }
    // What it says of the two hypervisor checks, and what that is when both are off.
    static QStringList hypervisorLines() {
        return diagnoseLines(QStringLiteral("Hypervisor Platform on")) +
               diagnoseLines(QStringLiteral("CPU virtualization on"));
    }
    static QStringList bothOff(const QString &says) {
        return {says + platformOffReason(true), says + kCpuOffReason};
    }
    static QJsonObject failureJson() {
        QFile f(GuestVm::stateDir() + QStringLiteral("/last-start-failure.json"));
        return f.open(QIODevice::ReadOnly) ? QJsonDocument::fromJson(f.readAll()).object()
                                           : QJsonObject();
    }
    static void writeFile(const QString &path, const QString &body) {
        QFile f(path);
        if (f.open(QIODevice::WriteOnly)) f.write(body.toUtf8());
    }
    static QByteArray readFile(const QString &path) {
        QFile f(path);
        return f.open(QIODevice::ReadOnly) ? f.readAll() : QByteArray();
    }
};

QTEST_MAIN(TestGuest)
#include "test_guest.moc"
