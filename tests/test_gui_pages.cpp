#include <algorithm>
#include <QAbstractButton>
#include <QApplication>
#include <QComboBox>
#include <QDir>
#include <QEventLoop>
#include <QFile>
#include <QFileInfo>
#include <QFontDatabase>
#include <QFontInfo>
#include <QHeaderView>
#include <QLabel>
#include <QLineEdit>
#include <QSaveFile>
#include <QScopeGuard>
#include <QScrollArea>
#include <QScrollBar>
#include <QStackedWidget>
#include <QStandardPaths>
#include <QTemporaryDir>
#include <QTreeWidget>
#include <QtTest>

#include <functional>
#include <optional>

#include "core/PublicImage.h"
#include "ui/MainWindow.h"
#include "ui/Workers.h"

using namespace remora;

class TestGuiPages : public QObject {
    Q_OBJECT

    static bool actionPage(const QString &title) {
        return title == QStringLiteral("Apps") || title == QStringLiteral("Image");
    }

    // Qt lists Fontconfig's generic names as families even where there is no font behind them.
    static bool fontInstalled() {
        const QStringList generic{QStringLiteral("Serif"), QStringLiteral("Sans Serif"),
                                  QStringLiteral("Monospace")};
        const QStringList families = QFontDatabase::families();
        return std::any_of(families.begin(), families.end(),
                           [&](const QString &family) { return !generic.contains(family); });
    }

    static bool render(MainWindow &window) {
        // Drain layout requests including those posted by earlier requests (in particular,
        // showing a vertical bar resizes the viewport). Render to memory, never to a file.
        QCoreApplication::processEvents(QEventLoop::AllEvents, 100);
        const bool rendered = !window.grab().isNull();
        QCoreApplication::processEvents(QEventLoop::AllEvents, 100);
        return rendered;
    }

    static void checkText(QScrollArea *page) {
        // The style's full size hint includes button padding, icons and menu arrows. Check the
        // actual allocation, not just the minimum the layout was allowed to squeeze it down to.
        int buttons = 0, labels = 0;
        for (auto *w : page->widget()->findChildren<QWidget *>()) {
            if (!w->isVisible()) continue;
            QString text;
            if (auto *b = qobject_cast<QAbstractButton *>(w); b && !b->text().isEmpty()) {
                text = b->text();
                ++buttons;
            } else if (auto *l = qobject_cast<QLabel *>(w);
                       l && !l->wordWrap() && !l->text().isEmpty()) {
                text = l->text();
                ++labels;
            } else if (auto *c = qobject_cast<QComboBox *>(w)) {
                text = c->currentText();
            } else {
                continue;
            }
            const QSize hint = w->sizeHint();
            QVERIFY2(w->width() >= hint.width() && w->height() >= hint.height(),
                     qPrintable(QStringLiteral("'%1' needs %2×%3, got %4×%5")
                                    .arg(text).arg(hint.width()).arg(hint.height())
                                    .arg(w->width()).arg(w->height())));
        }
        QVERIFY(buttons > 0 && labels > 0);
        for (auto *tree : page->widget()->findChildren<QTreeWidget *>()) {
            auto *header = tree->header();
            for (int c = 0; c < tree->columnCount(); ++c)
                QVERIFY2(header->sectionSize(c) >= header->sectionSizeHint(c),
                         qPrintable(tree->headerItem()->text(c)));
        }
    }

    inline static const QString kTransferSource = QStringLiteral("Transfer source");
    inline static const QString kTransferTarget = QStringLiteral("Transfer target");
    inline static const QString kTransferApp = QStringLiteral("org.example.app");

    inline static const QString kUnsetRate = QStringLiteral("(unset)");

    static QByteArray contents(const QString &path) {
        QFile file(path);
        return file.open(QIODevice::ReadOnly) ? file.readAll() : QByteArray();
    }

    static bool writeProgram(const QString &path, const QByteArray &script) {
        QFile file(path);
        return file.open(QIODevice::WriteOnly | QIODevice::NewOnly)
               && file.write(script) == script.size()
               && file.setPermissions(QFile::ReadOwner | QFile::WriteOwner | QFile::ExeOwner);
    }

    // Transfers one app between two saved profiles, with stand-ins for adb, docker and ssh. The
    // stand-in's install waits until `change` has edited the settings file, so the edit always
    // lands after the worker took its copy of the target and before it can save. `check` sees the
    // file as the finished transfer left it.
    static void transferApp(const std::function<void(const QString &path)> &change,
                            const std::function<void(const QString &path,
                                                     const QStringList &log)> &check) {
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        const QString adb = dir.filePath(QStringLiteral("adb"));
        const QString installing = dir.filePath(QStringLiteral("installing"));
        const QString changed = dir.filePath(QStringLiteral("changed"));
        const QString unexpected = dir.filePath(QStringLiteral("unexpected"));
        const QByteArray adbScript =
            "#!/bin/sh\n"
            "dir=${0%/*}\n"
            "case \"$*\" in\n"
            "'connect localhost:47001' | 'connect localhost:47002') ;;\n"
            "'-s localhost:47001 get-state' | '-s localhost:47002 get-state') echo device ;;\n"
            "'-s localhost:47001 shell pm list packages -3') echo package:org.example.app ;;\n"
            "'-s localhost:47001 shell pm path org.example.app')\n"
            "    echo package:/data/app/org.example.app/base.apk ;;\n"
            "'-s localhost:47001 pull /data/app/org.example.app/base.apk '*) echo apk > \"$5\" ;;\n"
            "'-s localhost:47002 install-multiple -r -g '*)\n"
            "    [ -s \"$6\" ] || exit 1\n"
            "    : > \"$dir/installing\"\n"
            "    tries=0\n"
            "    while [ ! -e \"$dir/changed\" ]; do\n"
            "        tries=$((tries + 1))\n"
            "        [ \"$tries\" -le 300 ] || exit 1\n"
            "        sleep 0.1\n"
            "    done ;;\n"
            "*)\n"
            "    echo \"adb $*\" >> \"$dir/unexpected\"\n"
            "    exit 1 ;;\n"
            "esac\n";
        const QByteArray refusal =
            "#!/bin/sh\n"
            "echo \"$0 $*\" >> \"${0%/*}/unexpected\"\n"
            "exit 1\n";
        QVERIFY(writeProgram(adb, adbScript));
        for (const char *name : {"docker", "ssh", "scp"})
            QVERIFY(writeProgram(dir.filePath(QLatin1String(name)), refusal));

        const QByteArray searched = qgetenv("PATH");
        const auto restorePath = qScopeGuard([&] { qputenv("PATH", searched); });
        qputenv("PATH", QFile::encodeName(dir.path()) + ':' + searched);
        QCOMPARE(QStandardPaths::findExecutable(QStringLiteral("adb")), adb);

        const QString path = defaultRemorarcPath();
        const QByteArray before = contents(path);
        QVERIFY(!before.isEmpty());
        const auto restoreSettings = qScopeGuard([&] {
            deleteInstance(path, kTransferSource);
            deleteInstance(path, kTransferTarget);
            QCOMPARE(contents(path), before);
        });
        RemoraConfig source;
        source.backend.hostAdbPort = 47001;
        setAppMode(source, kTransferApp, QStringLiteral("freeform"));
        saveInstance(path, kTransferSource, source);
        RemoraConfig target;
        target.backend.hostAdbPort = 47002;
        target.display.dpi = 320;
        target.display.fps = 30;
        target.display.timezone = QStringLiteral("Etc/UTC");
        saveInstance(path, kTransferTarget, target);

        source = loadInstance(path, kTransferSource);
        target = loadInstance(path, kTransferTarget);
        TransferAppsWorker worker(TransferAppsWorker::Op::Transfer, inferBackend(source), source,
                                  kTransferSource, inferBackend(target), target, kTransferTarget,
                                  {}, {}, false);
        // Both arrive on this thread, through its event loop.
        QStringList log;
        std::optional<bool> done;
        QString detail;
        connect(&worker, &TransferAppsWorker::sigLine, &worker,
                [&](const QString &line) { log << line; });
        connect(&worker, &TransferAppsWorker::sigDone, &worker, [&](bool ok, const QString &text) {
            done = ok;
            detail = text;
        });
        const auto release = [&] { return QFile(changed).open(QIODevice::WriteOnly); };
        // A failed check must not leave the thread running: the install gives up by itself.
        const auto stop = qScopeGuard([&] {
            release();
            worker.wait(60000);
        });
        worker.start();
        QTRY_VERIFY_WITH_TIMEOUT(QFileInfo::exists(installing) || done.has_value(), 20000);
        QVERIFY2(QFileInfo::exists(installing), qPrintable(detail));
        change(path);
        if (QTest::currentTestFailed()) return;
        QVERIFY(!done.has_value());
        QVERIFY(release());
        QTRY_VERIFY_WITH_TIMEOUT(done.has_value(), 20000);
        QVERIFY(worker.wait(20000));
        QVERIFY2(*done, qPrintable(detail + QLatin1Char('\n') + log.join(QLatin1Char('\n'))));
        QVERIFY2(detail.startsWith(QStringLiteral("1 transferred, 0 failed")), qPrintable(detail));
        QCOMPARE(QString::fromUtf8(contents(unexpected)), QString());
        check(path, log);
    }

private slots:
    void initTestCase() {
        QCOMPARE(QGuiApplication::platformName(), QStringLiteral("offscreen"));
        QVERIFY(qEnvironmentVariableIsSet("REMORA_SHOT"));
        QVERIFY(QStandardPaths::isTestModeEnabled());
        const QString path = defaultRemorarcPath();
        QVERIFY(path.startsWith(QDir::homePath() + QLatin1Char('/')));
        QVERIFY(!QFileInfo::exists(path));
        RemoraConfig profile = newProfileConfig(kPublicImageAndroidVersion);
        profile.image.imageTag = kPublicImageTag;
        const QString name = activeInstance(path);
        saveInstance(path, name, profile);
        QVERIFY(QFileInfo(path).isFile());
        QCOMPARE(loadInstance(path, name).image.imageTag.value_or(QString()), kPublicImageTag);
    }

    void fits_data() {
        // Exercise the wider Linux metrics even when the desktop default is narrow.
        const bool haveWideFont = QFontDatabase::families().contains(QStringLiteral("DejaVu Sans"));
        QTest::addColumn<int>("index");
        QTest::addColumn<QString>("title");
        QTest::addColumn<bool>("largerText");
        QTest::addColumn<bool>("diskUsage");
        QTest::addColumn<bool>("wide");
        MainWindow window;
        auto *pages = window.findChild<QStackedWidget *>(QStringLiteral("workspacePages"));
        QVERIFY(pages);
        QVERIFY(pages->count() > 0);
        for (int i = 0; i < pages->count(); ++i) {
            const QString title = pages->widget(i)->objectName();
            QVERIFY(!title.isEmpty());
            QTest::newRow(qPrintable(title)) << i << title << false << false << false;
            // On some systems the offscreen default is too small to expose the old action bars.
            if (actionPage(title))
                QTest::addRow("%s-11pt", qPrintable(title)) << i << title << true << false << false;
            if (title == QStringLiteral("Image"))
                QTest::newRow("Image-11pt-sizes") << i << title << true << true << false;
            if (haveWideFont && actionPage(title)) {
                QTest::addRow("%s-11pt-wide", qPrintable(title)) << i << title << true << false << true;
                if (title == QStringLiteral("Image"))
                    QTest::newRow("Image-11pt-wide-sizes") << i << title << true << true << true;
            }
        }
    }

    void fits() {
        // Without a font Qt measures placeholder boxes, which are wider than the text would be.
        if (!fontInstalled()) QSKIP("no font is installed, so there is no text width to measure");
        QFETCH(int, index);
        QFETCH(QString, title);
        QFETCH(bool, largerText);
        QFETCH(bool, diskUsage);
        QFETCH(bool, wide);
        const QFont original = QApplication::font();
        const auto restore = qScopeGuard([&] {
            if (largerText) QApplication::setFont(original);
        });
        if (largerText) {
            QFont font = original;
            font.setPointSize(11);
            if (wide) {
                font.setFamily(QStringLiteral("DejaVu Sans"));
                font.setStretch(110);  // Expose the old single-row overflow across Qt versions.
            }
            QApplication::setFont(font);
            if (wide) {
                QCOMPARE(QFontInfo(QApplication::font()).family(), font.family());
                QCOMPARE(QApplication::font().pointSize(), 11);
            }
        }
        MainWindow window;
        const QSize defaultSize = window.size();
        window.show();
        QVERIFY(QTest::qWaitForWindowExposed(&window));
        QVERIFY2(window.selectPage(title), qPrintable(title));
        // The library scan isn't run offline. Give the layout its actual end-of-scan labels
        // rather than measuring an empty space where the orphan count should be.
        if (title == QStringLiteral("Image")) {
            // A developer checkout can carry all the payloads. Exercise the public
            // build's path notice even when there are no missing files here.
            auto *note = window.findChild<QLabel *>(QStringLiteral("addonsNote"));
            QVERIFY(note);
            if (note->text().isEmpty()) {
                note->setText(QStringLiteral("ARM app translation needs its payload in %1/"
                                             ".local/share/remora/payloads/ndk_translation")
                                  .arg(QDir::homePath()));
                note->show();
            }
            if (diskUsage)
                window.showArchiveSizes(123LL << 30, 345LL << 30, 127, 103LL << 30);
            else
                window.showArchiveSizes(-1, -1, 0, 0);
        }
        QVERIFY(render(window));
        QCOMPARE(window.size(), defaultSize);
        auto *pages = window.findChild<QStackedWidget *>(QStringLiteral("workspacePages"));
        QVERIFY(pages);
        QCOMPARE(pages->currentIndex(), index);
        auto *page = qobject_cast<QScrollArea *>(pages->currentWidget());
        QVERIFY(page && page->isVisible());
        QCOMPARE(page->objectName(), title);
        if (title == QStringLiteral("Image")) {
            auto *note = page->findChild<QLabel *>(QStringLiteral("addonsNote"));
            QVERIFY(note && note->isVisible() && note->wordWrap());
        }
        const auto widths = window.currentPageWidths();
        QVERIFY(widths);
        QVERIFY(widths->needed > 0 && widths->available > 0);
        const QString message = QStringLiteral("%1: need %2 px, viewport %3 px")
                                    .arg(title).arg(widths->needed).arg(widths->available);
        qInfo().noquote() << message;
        QVERIFY2(!widths->overflows(), qPrintable(message));
        QVERIFY2(!page->horizontalScrollBar()->isVisible(), qPrintable(message));
        if (actionPage(title)) checkText(page);
    }

    void narrowWindowOverflows() {
        MainWindow window;
        window.show();
        QVERIFY(QTest::qWaitForWindowExposed(&window));
        QVERIFY(window.selectPage(QStringLiteral("Apps")));
        window.resize(500, window.height());
        QVERIFY(render(window));
        const auto widths = window.currentPageWidths();
        QVERIFY(widths);
        qInfo("Narrow Apps: need %d px, viewport %d px", widths->needed, widths->available);
        QVERIFY(widths->overflows());
        auto *page = window.findChild<QScrollArea *>(QStringLiteral("Apps"));
        QVERIFY(page && page->horizontalScrollBar()->isVisible());
    }

    void videoBitRate_data() {
        QTest::addColumn<QString>("typed");
        QTest::addColumn<QString>("stored");
        QTest::addColumn<QString>("shown");
        QTest::newRow("decimal") << QStringLiteral("2.5") << QStringLiteral("2.5M")
                                 << QStringLiteral("2.5");
        QTest::newRow("whole") << QStringLiteral("30") << QStringLiteral("30M")
                               << QStringLiteral("30");
        QTest::newRow("other unit") << QStringLiteral("8000K") << QStringLiteral("8000K")
                                    << QStringLiteral("8000K");
        QTest::newRow("unit typed too") << QStringLiteral("2.5M") << QStringLiteral("2.5M")
                                        << QStringLiteral("2.5");
        QTest::newRow("spaces around") << QStringLiteral(" 2.5 ") << QStringLiteral("2.5M")
                                       << QStringLiteral("2.5");
        QTest::newRow("blank") << QString() << kUnsetRate << QString();
    }

    // The number in the field is Mbit/s, as the M beside it says. Stored without a unit it would be
    // read as bits per second.
    void videoBitRate() {
        QFETCH(QString, typed);
        QFETCH(QString, stored);
        QFETCH(QString, shown);
        const QString path = defaultRemorarcPath();
        const QString name = activeInstance(path);
        const auto storedRate = [&] {
            return loadInstance(path, name).mirror.videoBitRate.value_or(kUnsetRate);
        };
        const RemoraConfig before = loadInstance(path, name);
        const auto restore = qScopeGuard([&] {
            saveInstance(path, name, before);
            QCOMPARE(storedRate(), before.mirror.videoBitRate.value_or(kUnsetRate));
        });
        // Every row starts from a rate none of them ends with, so an edit that is not saved shows.
        const QString old = QStringLiteral("12M");
        QVERIFY(stored != old);
        RemoraConfig profile = before;
        profile.mirror.videoBitRate = old;
        saveInstance(path, name, profile);
        QCOMPARE(storedRate(), old);
        {
            MainWindow window;
            window.show();
            QVERIFY(QTest::qWaitForWindowExposed(&window));
            QVERIFY(window.selectPage(QStringLiteral("Viewer")));
            auto *field = window.findChild<QLineEdit *>(QStringLiteral("videoBitRate"));
            QVERIFY(field && field->isVisible());
            QCOMPARE(field->text(), QStringLiteral("12"));
            QTest::keyClick(field, Qt::Key_A, Qt::ControlModifier);
            QTest::keyClick(field, Qt::Key_Delete);
            QTest::keyClicks(field, typed);
            QCOMPARE(field->text(), typed);
            QCOMPARE(storedRate(), old);  // only the Return ends the edit
            QTest::keyClick(field, Qt::Key_Return);
            QCOMPARE(storedRate(), stored);
        }
        MainWindow reopened;
        auto *field = reopened.findChild<QLineEdit *>(QStringLiteral("videoBitRate"));
        QVERIFY(field);
        QCOMPARE(field->text(), shown);
    }

    // Settings stay editable while a transfer runs, and are saved at once.
    void transferKeepsChangedSettings() {
        transferApp(
            [](const QString &path) {
                RemoraConfig target = loadInstance(path, kTransferTarget);
                target.display.dpi = 240;
                target.display.timezone.reset();
                target.mirror.audio = false;
                saveInstance(path, kTransferTarget, target);
            },
            [](const QString &path, const QStringList &) {
                const RemoraConfig target = loadInstance(path, kTransferTarget);
                QCOMPARE(target.display.dpi.value_or(0), 240);
                QVERIFY(!target.display.timezone.has_value());
                QCOMPARE(target.mirror.audio.value_or(true), false);
                QCOMPARE(target.display.fps.value_or(0), 30);  // and what nobody changed
                QCOMPARE(appModeFor(target, kTransferApp), QStringLiteral("freeform"));
            });
    }

    // `remora app` stores its answer from a process of its own.
    void transferKeepsTargetWindowMode() {
        transferApp(
            [](const QString &path) {
                // Replace the file behind this process's QSettings cache, as another one would.
                const QString other = path + QStringLiteral(".other");
                QVERIFY(QFile::copy(path, other));
                const auto remove = qScopeGuard([&] { QFile::remove(other); });
                RemoraConfig target = loadInstance(other, kTransferTarget);
                setAppMode(target, kTransferApp, QStringLiteral("desktop"));
                saveInstance(other, kTransferTarget, target);
                QSaveFile file(path);
                QVERIFY(file.open(QIODevice::WriteOnly));
                file.write(contents(other));
                QVERIFY(file.commit());
            },
            [](const QString &path, const QStringList &log) {
                const RemoraConfig target = loadInstance(path, kTransferTarget);
                QCOMPARE(target.integration.appModes,
                         QStringList{kTransferApp + QStringLiteral("=desktop")});
                QCOMPARE(target.display.dpi.value_or(0), 320);
                QVERIFY(log.filter(QStringLiteral("window-mode")).isEmpty());
            });
    }

    // Profiles can be renamed or deleted meanwhile too, and the old name must not come back.
    void transferLeavesDeletedTargetDeleted() {
        transferApp(
            [](const QString &path) { QVERIFY(deleteInstance(path, kTransferTarget)); },
            [](const QString &path, const QStringList &) {
                QVERIFY(listInstances(path).contains(kTransferSource));
                QVERIFY(!listInstances(path).contains(kTransferTarget));
            });
    }
};

int main(int argc, char **argv) {
    // A private home even for a direct run of the binary: the workspace seeds settings on startup.
    QTemporaryDir home(QStringLiteral(REMORA_TEST_HOME "/gui-XXXXXX"));
    if (!home.isValid()) {
        qCritical("Could not create a private home for gui_pages");
        return 1;
    }
    const QByteArray dir = QFile::encodeName(home.path());
    if (!qputenv("HOME", dir) || !qputenv("TMPDIR", dir) || !qputenv("XDG_RUNTIME_DIR", dir) ||
        !qputenv("XDG_CONFIG_HOME", dir + "/.config") ||
        !qputenv("XDG_CACHE_HOME", dir + "/.cache") ||
        !qputenv("XDG_DATA_HOME", dir + "/.local/share") ||
        !qputenv("XDG_STATE_HOME", dir + "/.local/state") ||
        !qputenv("QT_QPA_PLATFORM", "offscreen") || !qputenv("REMORA_SHOT", "1") ||
        !qunsetenv("REMORA_PAYLOAD_DIR") || !qunsetenv("QT_QPA_PLATFORMTHEME")) {
        qCritical("Could not isolate the offscreen workspace");
        return 1;
    }
    QStandardPaths::setTestModeEnabled(true);
    QCoreApplication::setAttribute(Qt::AA_ShareOpenGLContexts);
    QApplication app(argc, argv);
    configureGuiApplication();
    const QString file = qEnvironmentVariable("REMORA_TEST_DEJAVU_SANS");
    if (!file.isEmpty()) {
        // Populate the system font database first. Registering an application font
        // before this lookup leaks the initial Fontconfig configuration on Qt 6.12.
        (void)QFontDatabase::families();
        const int id = QFontDatabase::addApplicationFont(file);
        const QString family = QStringLiteral("DejaVu Sans");
        if (id < 0 || !QFontDatabase::applicationFontFamilies(id).contains(family)
                || !QFontDatabase::families().contains(family)) {
            qCritical("Could not load DejaVu Sans from %s", qPrintable(file));
            return 1;
        }
    }
    TestGuiPages test;
    return QTest::qExec(&test, argc, argv);
}

#include "test_gui_pages.moc"
