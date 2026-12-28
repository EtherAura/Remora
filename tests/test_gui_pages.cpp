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
#include <QScopeGuard>
#include <QScrollArea>
#include <QScrollBar>
#include <QStackedWidget>
#include <QStandardPaths>
#include <QTemporaryDir>
#include <QTreeWidget>
#include <QtTest>

#include "core/PublicImage.h"
#include "ui/MainWindow.h"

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
