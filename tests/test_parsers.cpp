#include <QFile>
#include <QtEndian>
#include <QtTest>

#include <limits>

#include "TestPlatform.h"
#include "core/Backend.h"
#include "core/DesktopEntries.h"
#include "core/GpuMemory.h"
#include "core/LaunchUnit.h"
#include "core/LinkProto.h"
#include "core/ManagedHost.h"
#include "core/OutputLayout.h"
#include "core/Parsers.h"
#include "core/QrCode.h"

using namespace remora;

static QString fx(const QString &name) {
    QFile f(sourcePath(QStringLiteral("tests/fixtures/") + name));
    if (!f.open(QIODevice::ReadOnly)) return QString();
    return QString::fromUtf8(f.readAll());
}

class TestParsers : public QObject {
    Q_OBJECT
private slots:
    void fitScale_data() {
        QTest::addColumn<QSize>("pixels");
        QTest::addColumn<QSize>("minimum");
        QTest::addColumn<double>("expected");

        const QSize minimum(600, 600);
        const double infinity = std::numeric_limits<double>::infinity();
        const int maxDimension = std::numeric_limits<int>::max();
        QTest::newRow("width-below-boundary") << QSize(1229, 1800) << minimum << 245 / 120.0;
        QTest::newRow("width-at-boundary") << QSize(1230, 1800) << minimum << 246 / 120.0;
        QTest::newRow("width-above-boundary") << QSize(1231, 1800) << minimum << 246 / 120.0;
        QTest::newRow("height-at-boundary") << QSize(1800, 1230) << minimum << 246 / 120.0;
        QTest::newRow("half-scale-floor") << QSize(299, 1800) << minimum << 0.5;
        QTest::newRow("empty-pixels") << QSize() << minimum << infinity;
        QTest::newRow("empty-minimum") << QSize(1800, 1800) << QSize() << infinity;
        QTest::newRow("zero-pixel-height") << QSize(1800, 0) << minimum << infinity;
        QTest::newRow("zero-minimum-width") << QSize(1800, 1800) << QSize(0, 600) << infinity;
        QTest::newRow("maximum-dimensions")
            << QSize(maxDimension, maxDimension) << QSize(1, 1) << double(maxDimension);
    }

    void fitScale() {
        QFETCH(QSize, pixels);
        QFETCH(QSize, minimum);
        QFETCH(double, expected);
        QVERIFY(outputs::fitScale(pixels, minimum) == expected);
    }

    void linkPairFieldUtf8Boundary_data() {
        QTest::addColumn<QString>("field");
        QTest::addColumn<QString>("prefix");
        QTest::addColumn<int>("byteCount");

        const QString ascii(65535, QLatin1Char('a'));
        const QString exact = ascii.left(65531) + QStringLiteral("\U0001F600");
        QTest::newRow("exact-fit") << exact << exact << 65535;
        QTest::newRow("exact-fit-with-overflow") << (exact + QStringLiteral("\u00E9"))
                                                << exact << 65535;
        QTest::newRow("straddling-two-byte") << (ascii.left(65534) + QStringLiteral("\u00E9"))
                                             << ascii.left(65534) << 65534;
        QTest::newRow("straddling-three-byte") << (ascii.left(65533) + QStringLiteral("\u20AC"))
                                               << ascii.left(65533) << 65533;
        QTest::newRow("straddling-four-byte") << (ascii.left(65532) + QStringLiteral("\U0001F600"))
                                              << ascii.left(65532) << 65532;
        QTest::newRow("oversized-ascii") << (ascii + QLatin1Char('b')) << ascii << 65535;
        QTest::newRow("empty") << QString() << QString() << 0;
    }

    void linkPairFieldUtf8Boundary() {
        QFETCH(QString, field);
        QFETCH(QString, prefix);
        QFETCH(int, byteCount);

        const QString deviceName = QStringLiteral("Phone\n\u00E9");
        const QByteArray frame = link::pairRequest(field, deviceName);
        constexpr int headerSize = 7;
        QVERIFY(frame.size() >= headerSize + 2);
        QCOMPARE(qFromBigEndian<quint16>(frame.constData() + headerSize), quint16(byteCount));

        int consumed = 0;
        QString error;
        const auto request = link::parseRequest(frame + "tail", &consumed, &error);
        QVERIFY2(request.has_value(), qPrintable(error));
        QCOMPARE(request->token, prefix);
        QCOMPARE(request->deviceName, deviceName);
        QCOMPARE(consumed, frame.size());
    }

    void kscreenEnabledPrecedence_data() {
        QTest::addColumn<QByteArray>("json");
        QTest::addColumn<bool>("expectedEnabled");

        QTest::newRow("disabled-but-connected") << QByteArray(
            R"({"outputs":[{"name":"DP-1","enabled":false,"connected":true}]})") << false;
        QTest::newRow("enabled-but-disconnected") << QByteArray(
            R"({"outputs":[{"name":"DP-1","enabled":true,"connected":false}]})") << true;
        QTest::newRow("connected-only") << QByteArray(
            R"({"outputs":[{"name":"DP-1","connected":true}]})") << true;
        QTest::newRow("disconnected-only") << QByteArray(
            R"({"outputs":[{"name":"DP-1","connected":false}]})") << false;
        QTest::newRow("neither-field") << QByteArray(
            R"({"outputs":[{"name":"DP-1"}]})") << false;
    }

    void kscreenEnabledPrecedence() {
        QFETCH(QByteArray, json);
        QFETCH(bool, expectedEnabled);

        const auto outputs = remora::outputs::parseKScreenJson(json);
        QCOMPARE(outputs.size(), 1);
        QCOMPARE(outputs.front().enabled, expectedEnabled);
    }

    void kscreenSelectsExactModeId_data() {
        QTest::addColumn<QByteArray>("json");
        QTest::addColumn<QSize>("expectedPixelSize");

        QTest::newRow("numeric-current-string-mode") << QByteArray(R"({"outputs":[
          {"name":"DP-1","currentModeId":12,"modes":[
            {"id":"112","size":{"width":1280,"height":720}},
            {"id":"12","size":{"width":1920,"height":1080}}]}
        ]})") << QSize(1920, 1080);
        QTest::newRow("string-current-numeric-mode") << QByteArray(R"({"outputs":[
          {"name":"DP-1","currentModeId":"12","modes":[
            {"id":112,"size":{"width":1280,"height":720}},
            {"id":12,"size":{"width":1920,"height":1080}}]}
        ]})") << QSize(1920, 1080);
        QTest::newRow("unmatched-current") << QByteArray(R"({"outputs":[
          {"name":"DP-1","currentModeId":12,"modes":[
            {"id":"112","size":{"width":1280,"height":720}}]}
        ]})") << QSize();
        QTest::newRow("missing-current") << QByteArray(R"({"outputs":[
          {"name":"DP-1","modes":[
            {"size":{"width":1280,"height":720}},
            {"id":"","size":{"width":1920,"height":1080}}]}
        ]})") << QSize();
        QTest::newRow("null-current") << QByteArray(R"({"outputs":[
          {"name":"DP-1","currentModeId":null,"modes":[
            {"size":{"width":1280,"height":720}},
            {"id":"","size":{"width":1920,"height":1080}}]}
        ]})") << QSize();
        QTest::newRow("empty-current") << QByteArray(R"({"outputs":[
          {"name":"DP-1","currentModeId":"","modes":[
            {"size":{"width":1280,"height":720}},
            {"id":"","size":{"width":1920,"height":1080}}]}
        ]})") << QSize();
        QTest::newRow("missing-candidate") << QByteArray(R"({"outputs":[
          {"name":"DP-1","currentModeId":"0","modes":[
            {"size":{"width":1280,"height":720}}]}
        ]})") << QSize();
        QTest::newRow("empty-candidate") << QByteArray(R"({"outputs":[
          {"name":"DP-1","currentModeId":0,"modes":[
            {"id":"","size":{"width":1280,"height":720}}]}
        ]})") << QSize();
        QTest::newRow("numeric-zero-current") << QByteArray(R"({"outputs":[
          {"name":"DP-1","currentModeId":0,"modes":[
            {"id":"0","size":{"width":1920,"height":1080}}]}
        ]})") << QSize(1920, 1080);
        QTest::newRow("numeric-zero-candidate") << QByteArray(R"({"outputs":[
          {"name":"DP-1","currentModeId":"0","modes":[
            {"id":0,"size":{"width":1920,"height":1080}}]}
        ]})") << QSize(1920, 1080);
        QTest::newRow("newline-in-candidate") << QByteArray(R"({"outputs":[
          {"name":"DP-1","currentModeId":"1","modes":[
            {"id":"1\n0","size":{"width":1280,"height":720}}]}
        ]})") << QSize();
        QTest::newRow("longer-candidate") << QByteArray(R"({"outputs":[
          {"name":"DP-1","currentModeId":"1","modes":[
            {"id":"10","size":{"width":1280,"height":720}}]}
        ]})") << QSize();
        QTest::newRow("trailing-newline-candidate") << QByteArray(R"({"outputs":[
          {"name":"DP-1","currentModeId":"1","modes":[
            {"id":"1\n","size":{"width":1280,"height":720}}]}
        ]})") << QSize();
        QTest::newRow("trailing-newline-current") << QByteArray(R"({"outputs":[
          {"name":"DP-1","currentModeId":"1\n","modes":[
            {"id":"1","size":{"width":1280,"height":720}}]}
        ]})") << QSize();
    }

    void kscreenSelectsExactModeId() {
        QFETCH(QByteArray, json);
        QFETCH(QSize, expectedPixelSize);

        const auto outputs = remora::outputs::parseKScreenJson(json);
        QCOMPARE(outputs.size(), 1);
        QCOMPARE(outputs.front().pixelSize, expectedPixelSize);
    }

    void repairParksBesideNegativeDesk() {
        const outputs::OutputState monitor{QStringLiteral("DP-1"), true, QPoint(-300, -100),
                                           1.0, 1, QSize(200, 80)};
        const outputs::OutputState virtualOutput{QStringLiteral("Virtual-remora-1"), true,
                                                 QPoint(0, 0), 1.0, 2, QSize(100, 80)};

        QCOMPARE(outputs::repairArgs({monitor}, {monitor, virtualOutput}, {{virtualOutput.name}}),
                 QStringList{QStringLiteral("output.Virtual-remora-1.position.-100,-100")});
    }

    void repairParksUsingPositiveModeWidths_data() {
        QTest::addColumn<QString>("modeFields");
        QTest::addColumn<int>("outputX");
        QTest::addColumn<bool>("monitorEnabled");
        QTest::addColumn<int>("expectedRight");

        const auto modes = QStringLiteral(R"("modes":[{"id":"10","size":{"width":1920,"height":1080}}])");
        QTest::newRow("missing-mode-id") << modes << 5000 << true << 1920;
        QTest::newRow("unmatched-mode-id")
            << (QStringLiteral(R"("currentModeId":"1",)") + modes) << 5000 << true << 1920;
        QTest::newRow("empty-mode-id")
            << (QStringLiteral(R"("currentModeId":"",)") + modes) << 5000 << true << 1920;
        QTest::newRow("newline-in-mode-id")
            << (QStringLiteral(R"("currentModeId":"10\n",)") + modes) << 5000 << true << 1920;
        QTest::newRow("zero-width")
            << QStringLiteral(R"("currentModeId":"1","modes":[{"id":"1","size":{"width":0,"height":1080}}])")
            << 5000 << true << 1920;
        QTest::newRow("one-pixel-width")
            << QStringLiteral(R"("currentModeId":"1","modes":[{"id":"1","size":{"width":1,"height":1080}}])")
            << 1920 << true << 1921;
        QTest::newRow("no-positive-width") << modes << 5000 << false << 0;
    }

    void repairParksUsingPositiveModeWidths() {
        QFETCH(QString, modeFields);
        QFETCH(int, outputX);
        QFETCH(bool, monitorEnabled);
        QFETCH(int, expectedRight);

        const auto before = outputs::parseKScreenJson(QStringLiteral(R"({"outputs":[
          {"name":"DP-1","enabled":%1,"pos":{"x":0,"y":0},"priority":1,
           "currentModeId":"1","modes":[{"id":"1","size":{"width":1920,"height":1080}}]},
          {"name":"DP-2","enabled":true,"pos":{"x":%2,"y":-100},"priority":3,%3}
        ]})").arg(monitorEnabled ? QStringLiteral("true") : QStringLiteral("false"))
             .arg(outputX).arg(modeFields).toUtf8());
        QCOMPARE(before.size(), 2);
        auto now = before;
        now[1].pos = QPoint(0, 0);
        now[1].priority = 2;
        const outputs::OutputState virtualOutput{QStringLiteral("Virtual-remora-1"), true,
                                                 QPoint(100, 0), 1.0, 2, QSize(100, 80)};
        now << virtualOutput;

        const QStringList expected{
            QStringLiteral("output.DP-2.position.%1,-100").arg(outputX),
            QStringLiteral("output.DP-2.priority.3"),
            QStringLiteral("output.Virtual-remora-1.position.%1,-100").arg(expectedRight),
            QStringLiteral("output.Virtual-remora-1.priority.4"),
        };
        QCOMPARE(outputs::repairArgs(before, now, {{virtualOutput.name}}), expected);
    }

    void repairLeavesUnavailableSnapshotOutputAlone_data() {
        QTest::addColumn<bool>("present");
        QTest::addColumn<bool>("enabled");
        QTest::addColumn<int>("replicationSource");

        QTest::newRow("absent") << false << true << 0;
        QTest::newRow("disabled") << true << false << 0;
        QTest::newRow("replicated") << true << true << 1;
    }

    void repairLeavesUnavailableSnapshotOutputAlone() {
        QFETCH(bool, present);
        QFETCH(bool, enabled);
        QFETCH(int, replicationSource);

        const outputs::OutputState monitor{QStringLiteral("DP-1"), true, QPoint(0, 0),
                                           1.0, 1, QSize(1920, 1080)};
        const outputs::OutputState snapshot{QStringLiteral("DP-2"), true, QPoint(1920, 0),
                                            1.0, 2, QSize(1920, 1080)};
        QList<outputs::OutputState> current{monitor};
        if (present) {
            auto changed = snapshot;
            changed.enabled = enabled;
            changed.pos = QPoint(0, 1080);
            changed.priority = enabled ? 3 : 0;
            changed.replicationSource = replicationSource;
            current << changed;
        }

        QCOMPARE(outputs::repairArgs({monitor, snapshot}, current, {}), QStringList{});
    }

    void desktopEntryVisibilityFollowsDesktopOrder_data() {
        QTest::addColumn<QString>("desktops");
        QTest::addColumn<QString>("rules");
        QTest::addColumn<bool>("visible");

        const auto rules = QStringLiteral("OnlyShowIn=KDE;\nNotShowIn=GNOME;\n");
        QTest::newRow("kde-first") << QStringLiteral("KDE:GNOME") << rules << true;
        QTest::newRow("gnome-first") << QStringLiteral("GNOME:KDE") << rules << false;
        QTest::newRow("skip-unmatched-desktop") << QStringLiteral("XFCE:KDE:GNOME") << rules << true;
        QTest::newRow("empty-desktops") << QString() << rules << false;
        QTest::newRow("unmatched-desktop") << QStringLiteral("XFCE") << rules << false;
        QTest::newRow("longer-kde-name") << QStringLiteral("KDE2") << rules << false;
        QTest::newRow("longer-gnome-name") << QStringLiteral("GNOME2:KDE") << rules << true;
        QTest::newRow("newline-in-desktop") << QStringLiteral("KDE\nGNOME") << rules << false;
        QTest::newRow("no-rules") << QString() << QString() << true;
        QTest::newRow("empty-only-list") << QStringLiteral("XFCE")
                                        << QStringLiteral("OnlyShowIn=\nNotShowIn=GNOME;\n") << true;
        QTest::newRow("deny-without-only-list") << QStringLiteral("GNOME")
                                               << QStringLiteral("NotShowIn=GNOME;\n") << false;
    }

    void desktopEntryVisibilityFollowsDesktopOrder() {
        QFETCH(QString, desktops);
        QFETCH(QString, rules);
        QFETCH(bool, visible);

        const auto entryText = QStringLiteral("[Desktop Entry]\n"
                                              "Type=Application\n"
                                              "Exec=example\n"
                                              "Name=Example\n") + rules;
        const auto entry = desktop::parseDesktopEntry(
            QStringLiteral("example"), entryText, desktops.split(QLatin1Char(':'), Qt::SkipEmptyParts),
            QString());
        QCOMPARE(entry.has_value(), visible);
    }

    void desktopAppListingFlattensCarriageReturns_data() {
        QTest::addColumn<QString>("escapedName");
        QTest::addColumn<QString>("decodedName");
        QTest::addColumn<QByteArray>("expectedListing");

        QTest::newRow("cr") << QStringLiteral("Foo\\rBar") << QStringLiteral("Foo\rBar")
                            << QByteArray(" - Foo Bar  example.app\n");
        QTest::newRow("crlf") << QStringLiteral("Foo\\r\\nBar") << QStringLiteral("Foo\r\nBar")
                              << QByteArray(" - Foo Bar  example.app\n");
        QTest::newRow("lf") << QStringLiteral("Foo\\nBar") << QStringLiteral("Foo\nBar")
                            << QByteArray(" - Foo Bar  example.app\n");
        QTest::newRow("adjacent-breaks")
            << QStringLiteral("Café\\r\\r\\n\\nBar") << QStringLiteral("Café\r\r\n\nBar")
            << QStringLiteral(" - Café   Bar  example.app\n").toUtf8();
    }

    void desktopAppListingFlattensCarriageReturns() {
        QFETCH(QString, escapedName);
        QFETCH(QString, decodedName);
        QFETCH(QByteArray, expectedListing);

        const auto entryText = QStringLiteral("[Desktop Entry]\n"
                                              "Type=Application\n"
                                              "Name=%1\n"
                                              "Exec=example\n").arg(escapedName);
        const auto entry = desktop::parseDesktopEntry(QStringLiteral("example.app"), entryText,
                                                      {}, {});
        QVERIFY(entry.has_value());
        QCOMPARE(entry->name, decodedName);
        QCOMPARE(desktop::listAppsBlob({*entry}), expectedListing);
    }

    void desktopEntryLocaleFallbackOrder() {
        const QString locale = QStringLiteral("sr_RS.UTF-8@latin");
        const QString countryModifier = QStringLiteral("Name[sr_RS@latin]=Serbian (Serbia, Latin)\n");
        const QString country = QStringLiteral("Name[sr_RS]=Serbian (Serbia)\n");
        const QString modifier = QStringLiteral("Name[sr@latin]=Serbian (Latin)\n");
        const QString language = QStringLiteral("Name[sr]=Serbian\n");
        const QString defaultName = QStringLiteral("Example");
        QString entryText = QStringLiteral("[Desktop Entry]\n"
                                           "Type=Application\n"
                                           "Exec=example\n"
                                           "Name=Example\n")
                            + countryModifier + country + modifier + language;

        const auto nameForLocale = [&](const QString &requestedLocale) {
            const auto entry = desktop::parseDesktopEntry(QStringLiteral("example"), entryText,
                                                          {}, requestedLocale);
            return entry ? entry->name : QString();
        };

        QCOMPARE(nameForLocale(locale), QStringLiteral("Serbian (Serbia, Latin)"));
        QCOMPARE(nameForLocale(QString()), defaultName);
        QCOMPARE(nameForLocale(QStringLiteral("sr_RS.UTF-8@latinextra")),
                 QStringLiteral("Serbian (Serbia)"));

        entryText.remove(countryModifier);
        QCOMPARE(nameForLocale(locale), QStringLiteral("Serbian (Serbia)"));
        entryText.remove(country);
        QCOMPARE(nameForLocale(locale), QStringLiteral("Serbian (Latin)"));
        QCOMPARE(nameForLocale(QStringLiteral("sr_RS.UTF-8@latinextra")),
                 QStringLiteral("Serbian"));
        entryText.remove(modifier);
        QCOMPARE(nameForLocale(locale), QStringLiteral("Serbian"));
        entryText.remove(language);
        QCOMPARE(nameForLocale(locale), defaultName);
    }

    void desktopAppListingOmitsIdsWithLineFeeds() {
        const QString entryText = QStringLiteral("[Desktop Entry]\n"
                                                 "Type=Application\n"
                                                 "Exec=example\n");
        const auto nested = desktop::parseDesktopEntry(
            desktop::desktopFileId(QStringLiteral("kde/foo.desktop")),
            entryText + QStringLiteral("Name=First\\nApp\n"), {}, {});
        const auto malformed = desktop::parseDesktopEntry(
            desktop::desktopFileId(QStringLiteral("bad\nname.desktop")),
            entryText + QStringLiteral("Name=Malformed\n"), {}, {});
        const auto last = desktop::parseDesktopEntry(
            desktop::desktopFileId(QStringLiteral("bad-name.desktop")),
            entryText + QStringLiteral("Name=Last\n"), {}, {});
        QVERIFY(nested.has_value());
        QVERIFY(malformed.has_value());
        QVERIFY(last.has_value());
        QCOMPARE(malformed->id, QStringLiteral("bad\nname"));
        QCOMPARE(desktop::listAppsBlob({*nested, *malformed, *last}),
                 QByteArray(" - First App  kde-foo\n - Last  bad-name\n"));
    }

    void qrByteModeLevelMCapacity() {
        QByteArray payload(2331, 'a');
        const auto matrix = remora::qr::encode(payload);
        QCOMPARE(matrix.size(), 177);
        for (const auto &row : matrix) {
            QCOMPARE(row.size(), 177);
        }

        payload.append('a');
        QVERIFY(remora::qr::encode(payload).isEmpty());
    }

    void qrByteModePreservesBytesAfterNul() {
        const QByteArray payload("ab\0cd", 5);
        QCOMPARE(payload.size(), 5);

        const auto full = remora::qr::encode(payload);
        const auto prefix = remora::qr::encode(payload.left(2));
        const auto variant = remora::qr::encode(QByteArray("ab\0ce", 5));

        QVERIFY(!full.isEmpty());
        QVERIFY(!prefix.isEmpty());
        QVERIFY(!variant.isEmpty());
        QVERIFY(full != prefix);
        QVERIFY(full != variant);
    }

    void terminalQrArtPadsOddFinalRow() {
        const QString art = remora::qr::terminalArt(QList<QList<bool>>{{true}}, 1);
        const QString expected = QStringLiteral("\x1b[40;37m\u2588\u2580\u2588\x1b[0m\n"
                                                "\x1b[40;37m\u2580\u2580\u2580\x1b[0m\n");
        QCOMPARE(art, expected);
    }

    // A unit-name escape is a backslash, x and exactly two hex digits; anything else is literal.
    void launchedAppDecodesOnlyTwoHexDigitEscapes_data() {
        QTest::addColumn<QByteArray>("unit");
        QTest::addColumn<QString>("id");
        QTest::newRow("signed pair") << QByteArray("app-foo\\x+4@1a2b.service")
                                     << QStringLiteral("foo\\x+4");
        QTest::newRow("signed scope") << QByteArray("app-foo\\x+4bar-1234.scope")
                                      << QStringLiteral("foo\\x+4bar");
        QTest::newRow("space pair") << QByteArray("app-foo\\x 4@1a2b.service")
                                    << QStringLiteral("foo\\x 4");
        QTest::newRow("short escape") << QByteArray("app-foo\\x4@1a2b.service")
                                      << QStringLiteral("foo\\x4");
        QTest::newRow("short at end") << QByteArray("app-foo\\x4.service")
                                      << QStringLiteral("foo\\x4");
        QTest::newRow("non-hex pair") << QByteArray("app-foo\\xg1@1a2b.service")
                                      << QStringLiteral("foo\\xg1");
        QTest::newRow("half hex pair") << QByteArray("app-foo\\x4g@1a2b.service")
                                       << QStringLiteral("foo\\x4g");
        QTest::newRow("uppercase pair") << QByteArray("app-wine\\x2Dnotepad@1a2b.service")
                                        << QStringLiteral("wine-notepad");
        QTest::newRow("uppercase at end") << QByteArray("app-foo\\x2D.service")
                                          << QStringLiteral("foo-");
        QTest::newRow("UTF-8 scope with escaped dash")
            << QByteArray("app-launcher-caf\\xc3\\xa9\\x2deditor-1234.scope")
            << QStringLiteral("caf\u00e9-editor");
        QTest::newRow("single-pass service")
            << QByteArray("app-foo\\x5cx2d@1a2b.service") << QStringLiteral("foo\\x2d");
    }

    void launchedAppDecodesOnlyTwoHexDigitEscapes() {
        QFETCH(QByteArray, unit);
        QFETCH(QString, id);
        const QByteArray cgroup = "0::/user.slice/user@1000.service/app.slice/" + unit + "\n";
        QCOMPARE(remora::launchunit::launchedApp(cgroup), id);
    }

    void launchedAppSelectsCgroupRecordAndUnit_data() {
        QTest::addColumn<QByteArray>("cgroup");
        QTest::addColumn<QString>("id");
        QTest::newRow("v2 scope with trailing v1 record")
            << QByteArray("0::/user.slice/user@1000.service/app.slice/"
                          "app-launcher-org.example.Editor-1234.scope\n"
                          "1:name=systemd:/user.slice/app-other-9999.scope\n")
            << QStringLiteral("org.example.Editor");
        QTest::newRow("v1 only")
            << QByteArray("1:name=systemd:/user.slice/app-other-9999.scope\n") << QString{};
        QTest::newRow("empty v2 path") << QByteArray("0::\n") << QString{};
        QTest::newRow("misleading service suffix")
            << QByteArray("0::/user.slice/app-foo.service.bak\n") << QString{};
        QTest::newRow("non-app leaf")
            << QByteArray("0::/user.slice/app-foo-1234.scope/child.scope\n") << QString{};
        QTest::newRow("last v2 record wins")
            << QByteArray("0::/user.slice/app-other-9999.scope\n"
                          "0::/user.slice/app-launcher-org.example.Editor@instance.service \n")
            << QStringLiteral("org.example.Editor");
        QTest::newRow("scope without random part")
            << QByteArray("0::/user.slice/app-foo.scope\n") << QString{};
    }

    void launchedAppSelectsCgroupRecordAndUnit() {
        QFETCH(QByteArray, cgroup);
        QFETCH(QString, id);
        QCOMPARE(remora::launchunit::launchedApp(cgroup), id);
    }

    void monitorReserveSkipsDisabledAndEmptyModes() {
        outputs::OutputState hdr;
        hdr.enabled = true;
        hdr.hdr = true;
        hdr.pixelSize = QSize(4096, 2048);

        // The HDR buffers occupy exactly 192 MiB before doubling.
        const qint64 reserve = gpumem::monitorReserveMiB({hdr});
        QCOMPARE(reserve, qint64(384));
        QVERIFY(reserve > 256);

        outputs::OutputState disabled = hdr;
        disabled.enabled = false;
        QCOMPARE(gpumem::monitorReserveMiB({hdr, disabled}), reserve);

        outputs::OutputState emptyMode = hdr;
        // Default QSize has dimensions (-1, -1). Multiplying them without
        // the empty-mode guard would push the sum past the MiB boundary.
        emptyMode.pixelSize = QSize();
        QCOMPARE(gpumem::monitorReserveMiB({hdr, emptyMode}), reserve);

        emptyMode.pixelSize = QSize(4096, 0);
        QCOMPARE(gpumem::monitorReserveMiB({hdr, emptyMode}), reserve);
    }

    void gpuMemoryRejectsInvalidReadings() {
        using gpumem::fromAmdgpuBytes;
        using gpumem::parseNvidiaSmi;

        QVERIFY(!parseNvidiaSmi("512").has_value());
        QVERIFY(!parseNvidiaSmi(",1024").has_value());
        QVERIFY(!parseNvidiaSmi("512,").has_value());
        QVERIFY(!parseNvidiaSmi("512,1024,2048").has_value());
        QVERIFY(!parseNvidiaSmi("512 MiB,1024").has_value());
        QVERIFY(!parseNvidiaSmi("512,1024 MiB").has_value());
        QVERIFY(!parseNvidiaSmi("512,10\n24").has_value());
        QVERIFY(!parseNvidiaSmi("512,\n1024").has_value());
        QVERIFY(!parseNvidiaSmi("-1,1024").has_value());
        QVERIFY(!parseNvidiaSmi("0,0").has_value());
        QVERIFY(!parseNvidiaSmi("1025,1024").has_value());

        const auto nvidia = parseNvidiaSmi(" \t512 , 1024 \r\n");
        QVERIFY(nvidia.has_value());
        QCOMPARE(nvidia->usedMiB, qint64(512));
        QCOMPARE(nvidia->totalMiB, qint64(1024));

        const QString usedBytes = QStringLiteral("536870913");
        const QString totalBytes = QStringLiteral("1073741824");
        QVERIFY(!fromAmdgpuBytes("", totalBytes).has_value());
        QVERIFY(!fromAmdgpuBytes(usedBytes, "").has_value());
        QVERIFY(!fromAmdgpuBytes("unknown", totalBytes).has_value());
        QVERIFY(!fromAmdgpuBytes(usedBytes, "1073741824 bytes").has_value());
        QVERIFY(!fromAmdgpuBytes("536870\n913", totalBytes).has_value());
        QVERIFY(!fromAmdgpuBytes("-1", totalBytes).has_value());
        QVERIFY(!fromAmdgpuBytes("0", "0").has_value());
        QVERIFY(!fromAmdgpuBytes("0", "-1").has_value());
        QVERIFY(!fromAmdgpuBytes("1073741825", totalBytes).has_value());

        const auto amd = fromAmdgpuBytes("536870913\n", "1073741824\n");
        QVERIFY(amd.has_value());
        QCOMPARE(amd->usedMiB, qint64(512));
        QCOMPARE(amd->totalMiB, qint64(1024));
    }

    void gpuMemoryUsesFirstNvidiaRecord() {
        using gpumem::parseNvidiaSmi;

        const auto first = parseNvidiaSmi("512, 1024\n2048, 4096\n");
        QVERIFY(first.has_value());
        QCOMPARE(first->usedMiB, qint64(512));
        QCOMPARE(first->totalMiB, qint64(1024));

        QVERIFY(!parseNvidiaSmi("512 MiB, 1024\n256, 2048").has_value());
        QVERIFY(!parseNvidiaSmi("oops\n256, 2048").has_value());
        QVERIFY(!parseNvidiaSmi("512,\n256, 2048").has_value());

        const auto beforeMalformed = parseNvidiaSmi("512, 1024\noops");
        QVERIFY(beforeMalformed.has_value());
        QCOMPARE(beforeMalformed->usedMiB, qint64(512));
        QCOMPARE(beforeMalformed->totalMiB, qint64(1024));
    }

    void bootCompleted() {
        QVERIFY(parseBootCompleted(fx("getprop_boot.txt")) == std::optional<bool>(true));
        QVERIFY(parseBootCompleted(QStringLiteral("1\r\n")) == std::optional<bool>(true));
        QVERIFY(parseBootCompleted("0\r\n") == std::optional<bool>(false));
        QVERIFY(!parseBootCompleted("").has_value());
        // A not-yet-set property prints a bare line ending: still unknown, not false.
        QVERIFY(!parseBootCompleted(QStringLiteral("\r\n")).has_value());
        QVERIFY(!parseBootCompleted(QStringLiteral(" \n")).has_value());
    }

    // bd remora-7oih — `docker inspect -f '{{.State.Status}} {{.State.ExitCode}}'`: only a stopped
    // container is an answer; a running, starting or restarting one is "keep waiting".
    void containerExit() {
        const auto e = parseContainerExit(QStringLiteral("exited 129\r\n"));
        QVERIFY(e.has_value());
        QCOMPARE(e->status, QStringLiteral("exited"));
        QCOMPARE(e->code, 129);
        QCOMPARE(parseContainerExit(QStringLiteral("dead 137"))->code, 137);
        QVERIFY(!parseContainerExit(QStringLiteral("running 0")).has_value());
        QVERIFY(!parseContainerExit(QStringLiteral("restarting 129")).has_value());
        QVERIFY(!parseContainerExit(QStringLiteral("created 0")).has_value());
        QVERIFY(!parseContainerExit(QString()).has_value());  // no such container
        QVERIFY(!parseContainerExit(QStringLiteral("exited")).has_value());
        QVERIFY(containerExitMessage(*e, QStringLiteral("remora-x")).contains(
            QStringLiteral("remora-x stopped while Android was booting: Android asked to reboot")));
        QVERIFY(containerExitMessage({QStringLiteral("exited"), 130}, QStringLiteral("c"))
                    .contains(QStringLiteral("asked to power off")));
        QVERIFY(containerExitMessage({QStringLiteral("exited"), 137}, QStringLiteral("c"))
                    .contains(QStringLiteral("it was killed")));
        QVERIFY(containerExitMessage({QStringLiteral("exited"), 1}, QStringLiteral("c"))
                    .contains(QStringLiteral("exited with code 1")));
    }

    void gralloc() {
        QVERIFY(parseGralloc(fx("getprop_gralloc.txt")) == std::optional<QString>("gbm"));
    }

    void gles() {
        auto g = parseSurfaceflingerGles(fx("surfaceflinger.txt"));
        QVERIFY(g.has_value());
        QCOMPARE(*g, QString("GLES: Intel, Mesa Intel(R) UHD Graphics 770 (ADL-S GT1)"));
    }

    // kbdNodeIsEvent5 and hwKbdPresent were deleted with the parsers they tested:
    // parseInputDevicesKbdNode and parseHwKbd located the vm-era persist-kbd device by name, had
    // no production caller left, and a parser kept alive only by its own test is not coverage.
    // Their fixtures went with them.

    // The front-door probe (bd remora-yn4): labeled lines in any order, CRs stripped, unknown
    // labels ignored, and an empty payload — a container that answered nothing — leaves every
    // field unknown rather than down.
    void forwarderProbe() {
        const auto up = parseForwarderProbe(QStringLiteral("fwd_l=1\r\nadbd_l=1\r\nsvc=running\r\n"));
        QVERIFY(up.fwdListening == std::optional<bool>(true));
        QVERIFY(up.adbdListening == std::optional<bool>(true));
        QCOMPARE(up.service.value_or(QString()), QString("running"));

        // The state the bead exists for: adbd healthy, forwarder gone.
        const auto door = parseForwarderProbe(QStringLiteral("fwd_l=0\nadbd_l=1\nsvc=stopped\n"));
        QVERIFY(door.fwdListening == std::optional<bool>(false));
        QVERIFY(door.adbdListening == std::optional<bool>(true));

        // The probe counts LISTEN lines across /proc/net/tcp AND tcp6, so a dual-stack listener
        // reads 2: any count above zero is listening, not just exactly one.
        const auto dual = parseForwarderProbe(QStringLiteral("fwd_l=2\nadbd_l=2\nsvc=running\n"));
        QVERIFY(dual.fwdListening == std::optional<bool>(true));
        QVERIFY(dual.adbdListening == std::optional<bool>(true));

        // Pre-.rc container: the property line is present but empty — service is KNOWN-unset
        // (netfix's shell supervisor owns fwd), which is not the same as never probed.
        const auto shellOwned = parseForwarderProbe(QStringLiteral("fwd_l=1\nadbd_l=1\nsvc=\n"));
        QVERIFY(shellOwned.service.has_value());
        QVERIFY(shellOwned.service->isEmpty());

        const auto unknown = parseForwarderProbe(QString());
        QVERIFY(!unknown.fwdListening.has_value());
        QVERIFY(!unknown.adbdListening.has_value());
        QVERIFY(!unknown.service.has_value());
    }

    void playCertification() {
        const auto uncertified = parsePlayCertification(QStringLiteral("3804052647508877742\n0\n"));
        QVERIFY(uncertified.androidId.has_value());
        QCOMPARE(*uncertified.androidId, QString("3804052647508877742"));
        QVERIFY(uncertified.certified == std::optional<bool>(false));

        const auto certified = parsePlayCertification(QStringLiteral("3804052647508877742\r\n1\r\n"));
        QVERIFY(certified.certified == std::optional<bool>(true));
    }

    // A device that has never checked in has no id, but the scan still emits the (empty) first
    // line — so the verdict must survive, and the id must read as unknown rather than as "".
    void playCertificationNoCheckinYet() {
        const auto c = parsePlayCertification(QStringLiteral("\n1\n"));
        QVERIFY(!c.androidId.has_value());
        QVERIFY(c.certified == std::optional<bool>(true));
        QVERIFY(!parsePlayCertification(QStringLiteral("0\n0\n")).androidId.has_value());
    }

    // Absence of the uncertified notice has TWO causes — GMS passed the device, or GMS has not
    // looked yet — and the probe used to fold them together: a brand-new never-registered identity
    // read "certified" for a continuously-polled five minutes (bd remora-4ei.90). A young identity
    // downgrades certified-by-absence to PENDING; the sticky posted notice stays authoritative at
    // any age; and payloads without the timestamp lines keep the old reading, because age unknown
    // is not age young.
    void playCertificationPendingWhenIdentityYoung() {
        // Young (5 min) + no notice → pending, and explicitly NOT certified.
        const auto young = parsePlayCertification(
            QStringLiteral("4554079615384372578\n1\n2857179371199824165\n1785771497\n1785771797\n"));
        QVERIFY(young.pendingEvaluation);
        QVERIFY(!young.certified.has_value());
        QCOMPARE(young.identityAgeSec.value_or(-1), qint64(300));
        // The identity pair itself is still read — pending must not cost the snapshot.
        QCOMPARE(young.identityPair(),
                 QStringLiteral("4554079615384372578:2857179371199824165"));

        // Older than one verdict cycle + no notice → certified, as before.
        const auto old = parsePlayCertification(
            QStringLiteral("3648232585666691482\n1\n2914131252766307936\n1785700000\n1785771797\n"));
        QVERIFY(!old.pendingEvaluation);
        QVERIFY(old.certified == std::optional<bool>(true));

        // A POSTED notice is positive evidence whatever the age — young must not soften it.
        const auto posted = parsePlayCertification(
            QStringLiteral("4554079615384372578\n0\n2857179371199824165\n1785771497\n1785771797\n"));
        QVERIFY(!posted.pendingEvaluation);
        QVERIFY(posted.certified == std::optional<bool>(false));

        // No timestamp lines (older scan, or the identity file is absent) → the old reading.
        const auto legacy = parsePlayCertification(QStringLiteral("3648232585666691482\n1\n"));
        QVERIFY(!legacy.pendingEvaluation);
        QVERIFY(legacy.certified == std::optional<bool>(true));
        const auto noMtime = parsePlayCertification(
            QStringLiteral("3648232585666691482\n1\n\n\n1785771797\n"));
        QVERIFY(!noMtime.pendingEvaluation);
        QVERIFY(noMtime.certified == std::optional<bool>(true));
    }

    // The pending window is [0, one verdict cycle): exactly one cycle old is certified again, an
    // identity minted this second is pending, and a negative age (mtime ahead of the clock) is not
    // young — it keeps the certified reading and its age is reported as read, sign included.
    void playCertificationPendingBoundaries() {
        const auto edge = parsePlayCertification(
            QStringLiteral("1111111111111111111\n1\n2222222222222222222\n1785728597\n1785771797\n"));
        QVERIFY(edge.certified == std::optional<bool>(true));
        QVERIFY(!edge.pendingEvaluation);
        QCOMPARE(edge.identityAgeSec.value_or(-1), qint64(43200));

        const auto fresh = parsePlayCertification(
            QStringLiteral("1111111111111111111\n1\n2222222222222222222\n1785771797\n1785771797\n"));
        QVERIFY(fresh.pendingEvaluation);
        QVERIFY(!fresh.certified.has_value());

        const auto skewed = parsePlayCertification(
            QStringLiteral("1111111111111111111\n1\n2222222222222222222\n1785771802\n1785771797\n"));
        QVERIFY(skewed.certified == std::optional<bool>(true));
        QVERIFY(!skewed.pendingEvaluation);
        QCOMPARE(skewed.identityAgeSec.value_or(0), qint64(-5));
    }

    // The one sentence both certify surfaces print for a pending identity. An age under a minute
    // (the callers pass 0 when it is unknown) still reads as one minute, minutes run up to 119,
    // and from two hours on the age is whole hours, truncated. The advice to register is always there.
    void pendingEvaluationNoteFormatsAge() {
        const QString zero = pendingEvaluationNote(0);
        const QString underMinute = pendingEvaluationNote(59);
        const QString lastMinute = pendingEvaluationNote(7199);
        const QString twoHours = pendingEvaluationNote(7200);
        const QString lastHour = pendingEvaluationNote(43199);
        QVERIFY2(zero.contains(QLatin1String("1 min old")), qPrintable(zero));
        QVERIFY2(underMinute.contains(QLatin1String("1 min old")), qPrintable(underMinute));
        QVERIFY2(lastMinute.contains(QLatin1String("119 min old")), qPrintable(lastMinute));
        QVERIFY2(twoHours.contains(QLatin1String("2 h old")), qPrintable(twoHours));
        QVERIFY2(lastHour.contains(QLatin1String("11 h old")), qPrintable(lastHour));
        for (const QString &note : {zero, underMinute, lastMinute, twoHours, lastHour})
            QVERIFY2(note.contains(QLatin1String("register it now")), qPrintable(note));
    }

    // Shell noise on line 0 must NOT become an id: it would be shown to the user as the number to
    // paste into Google's registration form. An unreachable container yields no verdict either,
    // which has to stay unknown rather than collapse to "uncertified".
    void playCertificationRejectsNoise() {
        const auto c = parsePlayCertification(
            QStringLiteral("sed: /data/...: No such file or directory\n"));
        QVERIFY(!c.androidId.has_value());
        QVERIFY(!c.certified.has_value());
        QVERIFY(!parsePlayCertification(QString()).certified.has_value());
        QVERIFY(!parsePlayCertification(QStringLiteral("12ab34\n1\n")).androidId.has_value());
    }

    // ONE NAMESPACE (bd remora-28ix.4 step 4): the node is read from remora_gpu_node and nothing
    // else. The fixture is a whole `docker inspect` .Args dump, so the key is found among its
    // neighbours; a container baked under any other spelling reads as having NO baked node, which
    // is the same answer as any container Remora did not bake — the caller probes instead of
    // trusting a stale value.
    void bakedGpuNode() {
        const auto baked = parseBakedGpuNode(fx("docker_inspect_args.txt"));
        QVERIFY(baked.has_value());
        QCOMPARE(*baked, QString("/dev/dri/renderD129"));
        QVERIFY(!parseBakedGpuNode(QStringLiteral("androidboot.legacy_gpu_node=/dev/dri/renderD129\n"
                                                  "androidboot.gpu_node=/dev/dri/renderD129\n"))
                     .has_value());
        auto m = parseBakedGpuNode(
            QStringLiteral("androidboot.remora_gpu_node=/dev/dri/renderD128\n"));
        QVERIFY(m.has_value());
        QCOMPARE(*m, QString("/dev/dri/renderD128"));
    }

    void idGroups() {
        const QString g = fx("id_groups.txt");
        QVERIFY(parseIdGroups(g, "docker"));
        QVERIFY(parseIdGroups(g, "libvirt"));
        QVERIFY(!parseIdGroups(g, "kvm"));
    }

    void lsmodHas() {
        const QString s = "Module Size Used\nashmem_linux 1 0\ntun 1 0\n";
        QVERIFY(parseLsmodHas(s, "ashmem"));
        QVERIFY(parseLsmodHas(s, "tun"));
        QVERIFY(!parseLsmodHas(s, "nonexistent"));
    }

    // remora-dbrv: `docker ps --format '{{.Names}} {{.State}}'` lists a slept device as paused
    void dockerPsState() {
        const QString ps = "remora-phone paused\nremora-android-17 running\njellyfin running\n";
        QCOMPARE(parseDockerPsState(ps, "remora-phone"), PsState::Paused);
        QCOMPARE(parseDockerPsState(ps, "remora-android-17"), PsState::Running);
        QCOMPARE(parseDockerPsState(ps, "remora-bm"), PsState::Absent);
        QCOMPARE(parseDockerPsState(QString(), "remora-phone"), PsState::Absent);
        // a name is matched whole: remora-phone is not remora-phone-2
        QCOMPARE(parseDockerPsState("remora-phone-2 running\n", "remora-phone"), PsState::Absent);
        // an older docker without the State column reads as running, as before
        QCOMPARE(parseDockerPsState("remora-phone\n", "remora-phone"), PsState::Running);
    }

    void dockerPsNames() {
        const auto names = parseDockerPsNames(fx("host_docker_ps.txt"));
        QVERIFY(names.contains("jellyfin"));
        QVERIFY(!names.contains("remora-bm"));
    }

    // bd remora-4u4.1 — the exclusion facts probe. Sample is REAL `docker inspect --format` output
    // captured from a running host, so the shape (leading slash on .Name, trailing '|' from the Go
    // range, ":rw"/":ro" suffixes, multiple ports) is docker's, not an invention of the test.
    void dockerInspectFacts() {
        const QString out =
            "/remora-nvidia\t5555|\t/home/user/.remora-nvidia-data:/data|"
            "/usr/share/remora/vendor/container-scripts/remora-netfix.sh:/remora/netfix.sh:ro|\n"
            "/jellyfin\t7359|8096|\t/srv/docker/compose/jellyfin/cache:/cache:rw|"
            "/mnt/Ark/Multimedia/Videos:/media/videos:ro|\n";
        const auto facts = parseDockerInspectFacts(out);
        QCOMPARE(facts.size(), 2);
        QCOMPARE(facts[0].name, QStringLiteral("remora-nvidia"));  // leading slash stripped
        QVERIFY(facts[0].hostPorts.contains(QStringLiteral("5555")));
        // the bind SOURCE only — matching on the whole "src:dst:opts" would never equal a dataDir
        QVERIFY(facts[0].bindSources.contains(QStringLiteral("/home/user/.remora-nvidia-data")));
        QVERIFY(!facts[0].bindSources.contains(QStringLiteral("/data")));
        QCOMPARE(facts[1].name, QStringLiteral("jellyfin"));
        QCOMPARE(facts[1].hostPorts.size(), 2);  // a container may publish several
        QVERIFY(facts[1].hostPorts.contains(QStringLiteral("8096")));
        QVERIFY(facts[1].bindSources.contains(QStringLiteral("/mnt/Ark/Multimedia/Videos")));
    }

    // A container with no ports and no binds is still a container — it must appear, with empty
    // sets, or a name collision against it goes undetected.
    void dockerInspectFactsKeepsBareContainers() {
        const auto facts = parseDockerInspectFacts(QStringLiteral("/lonely\t\t\n"));
        QCOMPARE(facts.size(), 1);
        QCOMPARE(facts[0].name, QStringLiteral("lonely"));
        QVERIFY(facts[0].hostPorts.isEmpty());
        QVERIFY(facts[0].bindSources.isEmpty());
        QVERIFY(facts[0].devices.isEmpty());  // a 3-field record still parses (bd remora-4u4.6)
    }

    // bd remora-4u4.6 — the devices field. Sample is real output: GPU render nodes and camera
    // nodes arrive in the same list, and only the cameras are treated as exclusive downstream.
    void dockerInspectFactsReadsDevices() {
        const auto facts = parseDockerInspectFacts(QStringLiteral(
            "/remora-nvidia\t5555|\t/home/user/.remora-nvidia-data:/data|"
            "\t/dev/dri/renderD129|/dev/dri/renderD128|/dev/video0|/dev/video1|\n"));
        QCOMPARE(facts.size(), 1);
        QCOMPARE(facts[0].devices.size(), 4);
        QVERIFY(facts[0].devices.contains(QStringLiteral("/dev/video0")));
        QVERIFY(facts[0].devices.contains(QStringLiteral("/dev/dri/renderD129")));
    }

    // Malformed lines are dropped, never turned into a fact-free container that every collision
    // check then passes.
    void dockerInspectFactsDropsMalformed() {
        const auto facts = parseDockerInspectFacts(
            QStringLiteral("garbage-with-no-tabs\n\t\t\n/good\t5555|\t\n"));
        QCOMPARE(facts.size(), 1);
        QCOMPARE(facts[0].name, QStringLiteral("good"));
    }

    void dockerInspectFactsRejectIncompleteBinds_data() {
        QTest::addColumn<QString>("binds");
        QTest::addColumn<QSet<QString>>("sources");

        const QSet<QString> none;
        QTest::newRow("no-colon") << QStringLiteral("/srv/private") << none;
        QTest::newRow("empty-destination") << QStringLiteral("/srv/private:") << none;
        QTest::newRow("empty-source") << QStringLiteral(":/data") << none;
        QTest::newRow("empty-destination-with-options")
            << QStringLiteral("/srv/private::rw") << none;
        QTest::newRow("empty-entries") << QStringLiteral("||") << none;
        const QString incomplete =
            QStringLiteral("/srv/private|/srv/private:|:/data||/srv/private::rw");
        QTest::newRow("all-incomplete") << incomplete << none;
        QTest::newRow("mixed")
            << QStringLiteral("/srv/Phone Data:/data-diff:rw|%1|/srv/base:/data-base:ro|")
                   .arg(incomplete)
            << QSet<QString>{QStringLiteral("/srv/Phone Data"), QStringLiteral("/srv/base")};
        QTest::newRow("no-options") << QStringLiteral("/srv/private-backup:/")
                                    << QSet<QString>{QStringLiteral("/srv/private-backup")};
    }

    void dockerInspectFactsRejectIncompleteBinds() {
        QFETCH(QString, binds);
        QFETCH(QSet<QString>, sources);
        const auto facts = parseDockerInspectFacts(
            QStringLiteral("/phone\t5555|8080|\t%1\t/dev/video0|/dev/dri/renderD128|\n").arg(binds));
        QCOMPARE(facts.size(), 1);
        QCOMPARE(facts[0].name, QStringLiteral("phone"));
        const QSet<QString> ports{QStringLiteral("5555"), QStringLiteral("8080")};
        const QSet<QString> devices{QStringLiteral("/dev/video0"), QStringLiteral("/dev/dri/renderD128")};
        QCOMPARE(facts[0].hostPorts, ports);
        QCOMPARE(facts[0].devices, devices);
        QCOMPARE(facts[0].bindSources, sources);
    }

    void dockerInspectFactsRejectBindSplitAcrossLines() {
        const auto facts = parseDockerInspectFacts(
            QStringLiteral("/phone\t5555|\t/srv/private\n:/data:rw|\n"));
        QCOMPARE(facts.size(), 1);
        QCOMPARE(facts[0].name, QStringLiteral("phone"));
        QCOMPARE(facts[0].hostPorts, QSet<QString>{QStringLiteral("5555")});
        QVERIFY(facts[0].bindSources.isEmpty());
    }

    // Real /proc/bus/input/devices from the host. Every device in this fixture — two Power
    // Buttons, a consumer-control endpoint and a PC Speaker — sets "kbd" in Handlers, so a
    // handler-based or name-based filter would accept all of them. Only the Keychron is a
    // keyboard, and only the KEY bitmap says so (bd remora-a41).
    void inputDevicesKeyboardsPicksOnlyRealKeyboards() {
        const QList<KbdIdentity> ks = parseInputDevicesKeyboards(fx("proc_input_devices.txt"));
        QCOMPARE(ks.size(), 1);
        QCOMPARE(ks.first().name, QStringLiteral("Keychron K8 Pro Keyboard"));
        QCOMPARE(ks.first().bus, 0x0005u);       // Bluetooth, not USB
        QCOMPARE(ks.first().vendor, 0x3434u);
        QCOMPARE(ks.first().product, 0x0280u);
        QCOMPARE(ks.first().version, 0x0129u);
        QVERIFY(!ks.first().phys.isEmpty());
    }

    // Host device sharing lists every device, not just keyboards, and offers a pointer or a pad on
    // its REL/ABS axes — so the unfiltered parser must return all five and flag the axes. Keyed by
    // event node, since the order of the dump is not the contract.
    void inputDevicesReturnsEveryDeviceWithAxes() {
        const QList<KbdIdentity> all = parseInputDevices(fx("proc_input_devices.txt"));
        QCOMPARE(all.size(), 5);
        QHash<QString, KbdIdentity> byNode;
        for (const KbdIdentity &k : all) byNode.insert(k.node, k);
        QCOMPARE(byNode.size(), 5);
        for (const char *node : {"event1", "event2", "event5", "event7", "event22"})
            QVERIFY2(byNode.contains(QLatin1String(node)), node);

        const KbdIdentity cc = byNode.value(QStringLiteral("event5"));
        QCOMPARE(cc.name, QStringLiteral("Logitech USB Receiver Consumer Control"));
        QVERIFY(cc.hasRel);
        QVERIFY(cc.hasAbs);
        QVERIFY(!cc.alphabetic);

        for (const char *node : {"event1", "event2"}) {
            const KbdIdentity pb = byNode.value(QLatin1String(node));
            QCOMPARE(pb.name, QStringLiteral("Power Button"));
            QVERIFY2(!pb.hasRel, node);
            QVERIFY2(!pb.hasAbs, node);
        }

        QCOMPARE(byNode.value(QStringLiteral("event7")).name, QStringLiteral("PC Speaker"));
        QCOMPARE(byNode.value(QStringLiteral("event22")).name,
                 QStringLiteral("Keychron K8 Pro Keyboard"));
        for (const KbdIdentity &k : all)
            QCOMPARE(k.alphabetic, k.node == QStringLiteral("event22"));
    }

    // The keyboard chooser exists to pick between keyboards and labels each row with its name and
    // vendor:product, so two ordinary keyboards in one dump must come back as two entries, each
    // with only its own identity. Synthetic records; the KEY bitmap is the fixture keyboard's.
    void inputDevicesKeyboardsKeepsTwoKeyboardsDistinct() {
        const QString key = QStringLiteral(
            "B: KEY=3f00733fff 0 0 483ffff17aff32d bfd4444600000000 1 130ff38b17d007 "
            "ffff7bfad9415fff ffbeffdfffefffff fffffffffffffffe\n");
        const QString dump =
            QStringLiteral("I: Bus=0003 Vendor=046d Product=c31c Version=0110\n"
                           "N: Name=\"Office USB Keyboard\"\n"
                           "P: Phys=usb-0000:00:14.0-1/input0\n"
                           "S: Sysfs=/devices/pci0000:00/0000:00:14.0/usb1/1-1/input/input3\n"
                           "U: Uniq=\n"
                           "H: Handlers=sysrq kbd leds event3\n"
                           "B: PROP=0\n"
                           "B: EV=120013\n") +
            key +
            QStringLiteral("\n"
                           "I: Bus=0005 Vendor=05ac Product=024f Version=0001\n"
                           "N: Name=\"Travel BT Keyboard\"\n"
                           "P: Phys=00:1a:7d:da:71:10\n"
                           "S: Sysfs=/devices/virtual/misc/uhid/0005:05AC:024F.0007/input/input9\n"
                           "U: Uniq=\n"
                           "H: Handlers=kbd event9\n"
                           "B: PROP=0\n"
                           "B: EV=120013\n") +
            key;

        const QList<KbdIdentity> ks = parseInputDevicesKeyboards(dump);
        QCOMPARE(ks.size(), 2);
        QHash<QString, KbdIdentity> byNode;
        for (const KbdIdentity &k : ks) byNode.insert(k.node, k);
        QVERIFY(byNode.contains(QStringLiteral("event3")));
        QVERIFY(byNode.contains(QStringLiteral("event9")));

        const KbdIdentity a = byNode.value(QStringLiteral("event3"));
        QCOMPARE(a.name, QStringLiteral("Office USB Keyboard"));
        QCOMPARE(a.bus, 0x0003u);
        QCOMPARE(a.vendor, 0x046du);
        QCOMPARE(a.product, 0xc31cu);
        QCOMPARE(a.version, 0x0110u);
        QCOMPARE(a.phys, QStringLiteral("usb-0000:00:14.0-1/input0"));
        QCOMPARE(a.sysfs,
                 QStringLiteral("/devices/pci0000:00/0000:00:14.0/usb1/1-1/input/input3"));
        QVERIFY(a.alphabetic);

        const KbdIdentity b = byNode.value(QStringLiteral("event9"));
        QCOMPARE(b.name, QStringLiteral("Travel BT Keyboard"));
        QCOMPARE(b.bus, 0x0005u);
        QCOMPARE(b.vendor, 0x05acu);
        QCOMPARE(b.product, 0x024fu);
        QCOMPARE(b.version, 0x0001u);
        QCOMPARE(b.phys, QStringLiteral("00:1a:7d:da:71:10"));
        QCOMPARE(b.sysfs,
                 QStringLiteral("/devices/virtual/misc/uhid/0005:05AC:024F.0007/input/input9"));
        QVERIFY(b.alphabetic);
    }

    // The chooser labels a row "virtual" when its phys is empty or its sysfs is under
    // /devices/virtual/input. A virtual keyboard has no P: line at all, so when it follows a real
    // keyboard it must come back with empty phys and its own sysfs, not the previous record's.
    void inputDevicesKeyboardsVirtualBesideRealKeepsOwnPhysAndSysfs() {
        const QString key = QStringLiteral(
            "B: KEY=3f00733fff 0 0 483ffff17aff32d bfd4444600000000 1 130ff38b17d007 "
            "ffff7bfad9415fff ffbeffdfffefffff fffffffffffffffe\n");
        const QString dump =
            QStringLiteral("I: Bus=0003 Vendor=046d Product=c31c Version=0110\n"
                           "N: Name=\"Office USB Keyboard\"\n"
                           "P: Phys=usb-0000:00:14.0-1/input0\n"
                           "S: Sysfs=/devices/pci0000:00/0000:00:14.0/usb1/1-1/input/input3\n"
                           "H: Handlers=kbd event3\n") +
            key +
            QStringLiteral("\n"
                           "I: Bus=0006 Vendor=0001 Product=0001 Version=0001\n"
                           "N: Name=\"Virtual Keyboard\"\n"
                           "S: Sysfs=/devices/virtual/input/input9\n"
                           "H: Handlers=kbd event9\n") +
            key;

        const QList<KbdIdentity> ks = parseInputDevicesKeyboards(dump);
        QCOMPARE(ks.size(), 2);
        QHash<QString, KbdIdentity> byNode;
        for (const KbdIdentity &k : ks) byNode.insert(k.node, k);
        QVERIFY(byNode.contains(QStringLiteral("event3")));
        QVERIFY(byNode.contains(QStringLiteral("event9")));

        const KbdIdentity real = byNode.value(QStringLiteral("event3"));
        QCOMPARE(real.name, QStringLiteral("Office USB Keyboard"));
        QCOMPARE(real.phys, QStringLiteral("usb-0000:00:14.0-1/input0"));
        QCOMPARE(real.sysfs,
                 QStringLiteral("/devices/pci0000:00/0000:00:14.0/usb1/1-1/input/input3"));
        QVERIFY(!real.sysfs.startsWith(QStringLiteral("/devices/virtual/input")));

        const KbdIdentity virt = byNode.value(QStringLiteral("event9"));
        QCOMPARE(virt.name, QStringLiteral("Virtual Keyboard"));
        QCOMPARE(virt.bus, 0x0006u);
        QCOMPARE(virt.vendor, 0x0001u);
        QCOMPARE(virt.product, 0x0001u);
        QCOMPARE(virt.version, 0x0001u);
        QVERIFY(virt.phys.isEmpty());
        QCOMPARE(virt.sysfs, QStringLiteral("/devices/virtual/input/input9"));
    }

    // The name is the chooser's row label. A parenthesised suffix is part of it: a pattern that
    // stopped at "(" would make keyboards that differ only by their suffix look identical.
    void inputDevicesKeyboardsKeepsParenthesisedNameSuffix() {
        const QString dump = QStringLiteral(
            "I: Bus=0003 Vendor=046d Product=c31c Version=0110\n"
            "N: Name=\"Desk Keyboard (USB)\"\n"
            "P: Phys=usb-0000:00:14.0-1/input0\n"
            "S: Sysfs=/devices/pci0000:00/0000:00:14.0/usb1/1-1/input/input3\n"
            "H: Handlers=kbd event3\n"
            "B: KEY=3f00733fff 0 0 483ffff17aff32d bfd4444600000000 1 130ff38b17d007 "
            "ffff7bfad9415fff ffbeffdfffefffff fffffffffffffffe\n");

        const QList<KbdIdentity> ks = parseInputDevicesKeyboards(dump);
        QCOMPARE(ks.size(), 1);
        QCOMPARE(ks.first().name, QStringLiteral("Desk Keyboard (USB)"));
    }

    void inputDevicesKeyboardsHandlesEmptyAndGarbage() {
        QVERIFY(parseInputDevicesKeyboards(QString()).isEmpty());
        QVERIFY(parseInputDevicesKeyboards(QStringLiteral("not a device dump")).isEmpty());
        // an alphabetic KEY bitmap but no identity line must not produce a half-filled entry
        QVERIFY(parseInputDevicesKeyboards(
                    QStringLiteral("N: Name=\"x\"\nH: Handlers=kbd\nB: KEY=1 0 0 ffffffffffffffff"))
                    .isEmpty());
    }

    // Verbatim from this host's journal for the kill that motivated bd remora-4ei.23. systemd-oomd
    // never says "killed", so the original contains("Killed") check could not have fired on a real
    // kill; keep these strings byte-exact against `journalctl -u systemd-oomd`.
    void oomdKilledMatchesRealJournalWording() {
        const QString marked = QStringLiteral(
            "Jul 25 14:31:34 the dev host systemd-oomd[1332]: Marked "
            "/system.slice/docker-85218894dbf37131575eeb1555f137493d396606214aad2b6bead07a3a55c800"
            ".scope for killing due to memory used (60776927232) / total (66940563456) and swap "
            "used (61069553664) / total (67830013952) being more than 90.00%");
        QVERIFY(parseOomdKilled(marked));
    }

    // The survey line is emitted while oomd is merely looking and nothing has died. Counting it
    // would report "killed by systemd-oomd" on every unrelated exit-137.
    void oomdConsideredIsNotAKill() {
        const QString considered = QStringLiteral(
            "Jul 25 14:31:34 the dev host systemd-oomd[1332]: Considered 139 cgroups for killing, "
            "top candidates were:\n"
            "Jul 25 14:31:34 the dev host systemd-oomd[1332]: Swap Usage: 19.7G");
        QVERIFY(!parseOomdKilled(considered));
        QVERIFY(!parseOomdKilled(QStringLiteral("-- No entries --")));
        QVERIFY(!parseOomdKilled(QString()));
    }

    // Verbatim from the A17 build that died at 1% (bd remora-4ei.30). The container
    // survived — ninja failed, so the OUTER code was 1, not 137 — which is why oomdKillNote cannot
    // see this class at all. The line reads exactly like a metalava failure and is not one: the JVM
    // was SIGKILLed by the cgroup OOM killer against the --memory cap.
    void innerOomKillIsRecognisedInABuildLog() {
        const QString log = QStringLiteral(
            "[ 12% 1234/98765] Metalava executing for frameworks/base/api\n"
            "FAILED: out/soong/.intermediates/frameworks/base/api/test-api-stubs-docs-non-updatable/"
            "android_common/everything/test-api-stubs-docs-non-updatable-stubs.srcjar\n"
            "out/soong/.temp/sbox/xyz/sbox_command.0.bash: line 1: 1777 Killed  "
            "prebuilts/jdk/jdk21/linux-x86/bin/java -jar metalava.jar ... : exit status 137\n"
            "ninja: build stopped: subcommand failed.\n");
        QVERIFY(parseInnerOomKill(log));
    }

    // THE SHAPE THE FIRST CUT MISSED. Verbatim from the build: soong_build was killed by
    // the cgroup OOM killer at anon-rss 29.8 GiB against a 30 GiB cap, and this detector returned
    // FALSE on its own log — because siso reports across four lines and says "exit=137", not
    // "exit status 137". It was written against the single sbox sample recorded on the bead and
    // never checked against the other reporter (bd remora-4ei.30).
    void innerOomKillRecognisesSisoFormat() {
        const QString log = QStringLiteral(
            "cd \"$(dirname \"out/host/linux-x86/bin/soong_build\")\" && BUILDER=...\n"
            "stderr:\n"
            "Killed\n"
            "FAILED: ninja: \n"
            "3m47.15s Build Failure: 1 done, 1 failed, 0 remaining - 0.00/s\n"
            " 1 steps failed: exit=137 # signal:killed\n");
        QVERIFY2(parseInnerOomKill(log), "siso's four-line kill report is not recognised");
        // the token alone is sufficient — 137 WITH an explicit signal:killed is the statement
        QVERIFY(parseInnerOomKill(QStringLiteral(" 1 steps failed: exit=137 # signal:killed\n")));
        // a bare exit=137 counts too, deliberately: requiring "# signal:killed" alongside it is
        // the same over-correlation that made this miss two real kills. 137 is 128+SIGKILL.
        QVERIFY(parseInnerOomKill(QStringLiteral(" 1 steps failed: exit=137\n")));
        // …but a killed signal at a NON-137 status is some other tool's business
        QVERIFY(!parseInnerOomKill(QStringLiteral("exit=1 # signal:killed\n")));
    }

    // THE THIRD SHAPE, and the second time this detector returned FALSE on a real kill. Verbatim
    // from the compile-phase failure: a metalava JVM OOM-killed at 4.0 GiB, with the
    // shell's report and ninja's status SIX lines apart. Requiring them adjacent was reading the
    // bead's condensed quote as if it were the format (bd remora-4ei.30).
    void innerOomKillRecognisesSplitSboxReport() {
        const QString log = QStringLiteral(
            "sbox_command.0.bash: line 1:  1890 Killed   ANDROID_PREFS_ROOT=out/soong/... metalava\n"
            "stderr:\n"
            "The failing command was run inside an sbox sandbox in temporary directory\n"
            "out/soong/.temp/sbox/1f32edf1efdd19db0aa05363a7208b9b2e944554\n"
            "The failing command line can be found in\n"
            "out/soong/.temp/sbox/1f32edf1efdd19db0aa05363a7208b9b2e944554/sbox_command.0.bash\n"
            "exit status 137\n"
            "FAILED: ninja: \n"
            " 1 steps failed: exit=1\n");
        QVERIFY2(parseInnerOomKill(log), "the split sbox kill report is not recognised");
        // each reporter's statement stands alone
        QVERIFY(parseInnerOomKill(QStringLiteral("exit status 137\n")));
        QVERIFY(parseInnerOomKill(QStringLiteral("sh: line 1:  1890 Killed  javac ...\n")));
    }

    // A tree whose filesystem latched read-only mid-build (bd remora-4ei.20). btrfs does this by
    // design after a failed write barrier, and the incident was a SINGLE NVMe flush
    // timeout with wr 0, rd 0, corrupt 0 — not a failing drive. The build reports a generic exit 1
    // and the reason sits in out/verbose.log.gz, so it reads as a build error and invites a retry
    // that cannot possibly work.
    void readOnlyTreeIsRecognised() {
        // what the build itself prints
        QVERIFY(parseReadOnlyTree(QStringLiteral(
            "ninja: error: WriteFile(out/soong/build.ninja): Read-only file system\n")));
        // what the kernel prints, verbatim from the incident
        QVERIFY(parseReadOnlyTree(QStringLiteral(
            "BTRFS: error (device nvme2n1p1) in btrfs_commit_transaction:2412: errno=-5 IO failure\n"
            "BTRFS info (device nvme2n1p1): forced readonly\n")));
        QVERIFY(parseReadOnlyTree(QStringLiteral(
            "BTRFS: Transaction aborted (error -5)\n")));
        QVERIFY(!parseReadOnlyTree(QString()));
    }

    // Must NOT fire on ordinary build text. "read-only" is everywhere in compiler diagnostics, and
    // a false positive here sends someone unmounting a perfectly healthy filesystem.
    void readOnlyTreeIgnoresCompilerDiagnostics() {
        QVERIFY(!parseReadOnlyTree(QStringLiteral(
            "error: cannot assign to variable 'x' with const-qualified type; it is read-only\n")));
        QVERIFY(!parseReadOnlyTree(QStringLiteral("  mounting /data read-only for check\n")));
        QVERIFY(!parseReadOnlyTree(QStringLiteral("note: 'foo' declared readonly here\n")));
    }

    // Bare "Killed" must still NOT count on its own: it is ordinary build text — a test name, a
    // killall in a script — and matching it loosely would report an OOM on unrelated failures,
    // which is the same false-positive trap oomdConsideredIsNotAKill guards on the journal side.
    void innerOomKillIgnoresBareKilled() {
        QVERIFY(!parseInnerOomKill(QStringLiteral(
            "  compiling KillSwitchTest.java\n  Killed process list written\n")));
        // "Killed" without a pid+line prefix and without any 137 is prose, not a kill report
        QVERIFY(!parseInnerOomKill(QStringLiteral("Killed the stale daemon before starting\n")));
        QVERIFY(!parseInnerOomKill(QStringLiteral("exit=1 # signal:killed\n")));
        QVERIFY(!parseInnerOomKill(QString()));
        // Split across lines DOES count — that is the real sbox shape, and asserting otherwise
        // here is what let two genuine kills through (see innerOomKillRecognisesSplitSboxReport).
        QVERIFY(parseInnerOomKill(QStringLiteral("1777 Killed\nsomething: exit status 137\n")));
        QVERIFY(parseInnerOomKill(QStringLiteral("cmd: exit status 137 (Killed)\n")));
    }

    // transfer-apps: the package list. -3 already excludes system apps, so this only has to strip
    // the "package:" prefix — but some builds emit the -f form, and a path handed on as a package
    // name would make every later `pm path` miss.
    // bd remora-4ei.79 — the all-nodes GPU scan. Malformed lines (unreadable driver, junk) must
    // DROP, not become nodes with empty drivers that some equality check then matches.
    void renderNodeScanDropsMalformed() {
        const auto n = parseRenderNodes(
            QStringLiteral("/dev/dri/renderD128 nvidia\n"
                           "/dev/dri/renderD129 xe\n"
                           "not-a-node something\n"
                           "/dev/dri/renderD130\n"));
        QCOMPARE(n.size(), 2);
        QCOMPARE(n.at(0).node, QStringLiteral("/dev/dri/renderD128"));
        QCOMPARE(n.at(0).driver, QStringLiteral("nvidia"));
        QCOMPARE(n.at(1).driver, QStringLiteral("xe"));
        QVERIFY(parseRenderNodes(QString()).isEmpty());
        // The card sibling (bd remora-n4qx): third field when the scan paired it, absent on the
        // pre-n4qx two-field form — an older staged scan on a remote must keep parsing.
        const auto c = parseRenderNodes(
            QStringLiteral("/dev/dri/renderD128 amdgpu /dev/dri/card0\n"
                           "/dev/dri/renderD129 radeon\n"));
        QCOMPARE(c.size(), 2);
        QCOMPARE(c.at(0).card, QStringLiteral("/dev/dri/card0"));
        QVERIFY(c.at(1).card.isEmpty());
    }

    void pmPackagesTakesNamesNotPaths() {
        QCOMPARE(parsePmPackages(QStringLiteral(
                     "package:com.reddit.frontpage\npackage:org.fdroid.fdroid\n")),
                 QStringList({"com.reddit.frontpage", "org.fdroid.fdroid"}));
        // the -f shape: "package:<apk path>=<name>" — the NAME is after the last '='
        QCOMPARE(parsePmPackages(QStringLiteral(
                     "package:/data/app/~~aB==/com.foo-x==/base.apk=com.foo\n")),
                 QStringList({"com.foo"}));
        QVERIFY(parsePmPackages(QStringLiteral("Error: no packages\n")).isEmpty());
        QVERIFY(parsePmPackages(QString()).isEmpty());
    }

    // Over a pty every line ends in \r\n: a name keeping its \r would reach pm path and the local
    // directory name. A package listed twice comes back once, first position kept.
    void pmPackagesToleratesCrlfAndDuplicates() {
        QCOMPARE(parsePmPackages(QStringLiteral(
                     "package:com.foo\r\npackage:org.bar\r\npackage:com.foo\r\n")),
                 QStringList({"com.foo", "org.bar"}));
    }

    void pmPackagesPreservesNamesSharingPrefix() {
        const QStringList packages = parsePmPackages(QStringLiteral(
            "package:com.example.notes\npackage:com.example.notes.widget\n"));
        QCOMPARE(packages.size(), 2);
        QVERIFY(packages.contains(QStringLiteral("com.example.notes")));
        QVERIFY(packages.contains(QStringLiteral("com.example.notes.widget")));
    }

    void pmPackagesSkipsEmptyNames() {
        QCOMPARE(parsePmPackages(QStringLiteral(
                     "package:com.example.one\n"
                     "package:\n"
                     "package:   \n"
                     "package:/data/app/x/base.apk=\n"
                     "package:org.example.two\n")),
                 QStringList({"com.example.one", "org.example.two"}));
    }

    // Pin whitespace trimming and exact names for pm path, including an unterminated -f row.
    void pmPackagesTrimsPaddingAndReadsUnterminatedLastRow() {
        QCOMPARE(parsePmPackages(QStringLiteral(
                     "  package:   com.example.first\n"
                     "package:/data/app/~~aB==/com.example.second-x==/base.apk = com.example.second")),
                 QStringList({"com.example.first", "com.example.second"}));
    }

    void pmPathsReturnsBaseOnly() {
        QCOMPARE(parsePmPaths(QStringLiteral(
                     "package:/data/app/~~x/org.example.paperkite-1/base.apk\n")),
                 QStringList({"/data/app/~~x/org.example.paperkite-1/base.apk"}));
    }

    // The one that actually breaks apps if it is wrong. A Play-installed app is usually SPLIT, and
    // installing only base.apk yields an app that launches and then dies on a missing resource —
    // so every path must come back, not just the first.
    void pmPathsReturnsEverySplit() {
        const QStringList p = parsePmPaths(QStringLiteral(
            "package:/data/app/~~x/com.foo-1/base.apk\n"
            "package:/data/app/~~x/com.foo-1/split_config.en.apk\n"
            "package:/data/app/~~x/com.foo-1/split_config.x86_64.apk\n"));
        QCOMPARE(p.size(), 3);
        QVERIFY(p.first().endsWith(QLatin1String("base.apk")));
        QVERIFY(p.contains(QStringLiteral("/data/app/~~x/com.foo-1/split_config.x86_64.apk")));
    }

    // ─────────── arm64 update ownership (bd remora-4ei.91) ───────────

    // The probe's stdout arrives with stderr merged in, so anything that is not "pkg=owner" has
    // to be dropped rather than trusted — an adb banner line becoming a package would badge (and
    // auto-pin) an app that does not exist.
    void armAppOwnersKeepsOnlyAnswerShapedLines() {
        const auto owners = parseArmAppOwners(QStringLiteral(
            "software.sonar.sonar_mobile=com.android.shell\n"
            "com.zhiliaoapp.musically=com.android.vending\n"
            "adb: device offline\n"
            "Error: no package found\n"
            "com.example.noclaim=\n"));
        QCOMPARE(owners.size(), 3);
        QCOMPARE(owners.value(QStringLiteral("software.sonar.sonar_mobile")),
                 QStringLiteral("com.android.shell"));
        QCOMPARE(owners.value(QStringLiteral("com.zhiliaoapp.musically")),
                 QStringLiteral("com.android.vending"));
        QVERIFY(owners.contains(QStringLiteral("com.example.noclaim")));
        QVERIFY(owners.value(QStringLiteral("com.example.noclaim")).isEmpty());
        QVERIFY(parseArmAppOwners(QString()).isEmpty());
    }

    void armAppOwnersHandlesCrlfAndUnterminatedFinalRecord() {
        const auto owners = parseArmAppOwners(QStringLiteral(
            "com.example.first=com.android.shell\r\n"
            "\r\n"
            "com.example.second=com.android.vending"));
        QCOMPARE(owners.size(), 2);
        QCOMPARE(owners.value(QStringLiteral("com.example.first")),
                 QStringLiteral("com.android.shell"));
        QCOMPARE(owners.value(QStringLiteral("com.example.second")),
                 QStringLiteral("com.android.vending"));
    }

    void armAppOwnersRejectsMalformedPackageNames() {
        const auto owners = parseArmAppOwners(QStringLiteral(
            "status=offline\n"
            "com..example=com.android.shell\n"
            "=com.android.shell\n"
            ".com.example=com.android.shell\n"
            "com.example.=com.android.shell\n"
            "2com.example=com.android.shell\n"
            "com.2example=com.android.shell\n"
            "com._example=com.android.shell\n"
            "com.example-app=com.android.shell\n"
            "com.example.badOwner=com.android.shell=extra\n"
            "com.example.missingOwnerSeparator\n"
            "com.broken\nname=com.android.shell\n"
            "  com.example_app2=com.android.shell\r\n"
            "org.example.Valid=\n"));
        QCOMPARE(owners.size(), 2);
        QCOMPARE(owners.value(QStringLiteral("com.example_app2")),
                 QStringLiteral("com.android.shell"));
        QVERIFY(owners.contains(QStringLiteral("org.example.Valid")));
        QVERIFY(owners.value(QStringLiteral("org.example.Valid")).isEmpty());
    }

    // dumpsys prints the literal "null" for an absent owner on some builds; that must read as
    // "no claim", not as an owner named null — the badge for it is "unclaimed", and a literal
    // string would sail past every equality test in the UI.
    void armAppOwnersNormalisesNull() {
        const auto owners =
            parseArmAppOwners(QStringLiteral("com.example.app=null\n"));
        QVERIFY(owners.contains(QStringLiteral("com.example.app")));
        QVERIFY(owners.value(QStringLiteral("com.example.app")).isEmpty());
    }

    // Only the shell's own claim prevents Play from overwriting an arm64 install. Play owning it,
    // nobody owning it, and whatever a future store might claim all leave the app exposed — the
    // guard can then only repair after the strike.
    void armUpdateOwnerOnlyShellProtects() {
        QVERIFY(armUpdateOwnerProtects(QStringLiteral("com.android.shell")));
        QVERIFY(!armUpdateOwnerProtects(QStringLiteral("com.android.vending")));
        QVERIFY(!armUpdateOwnerProtects(QString()));
        QVERIFY(!armUpdateOwnerProtects(QStringLiteral("org.fdroid.fdroid")));
    }

    void armUpdateOwnerClassification() {
        using Kind = ArmUpdateOwnerKind;
        QCOMPARE(classifyArmUpdateOwner(QStringLiteral("com.android.shell")), Kind::Protected);
        QCOMPARE(classifyArmUpdateOwner(QStringLiteral("com.android.vending")), Kind::Play);
        QCOMPARE(classifyArmUpdateOwner(QStringLiteral("")), Kind::Unclaimed);
        QCOMPARE(classifyArmUpdateOwner(QStringLiteral("null")), Kind::Unclaimed);
        QCOMPARE(classifyArmUpdateOwner(QStringLiteral("org.fdroid.fdroid")), Kind::Other);
        QCOMPARE(classifyArmUpdateOwner(QStringLiteral("com.android.shell.extra")), Kind::Other);
        QCOMPARE(classifyArmUpdateOwner(QStringLiteral("com.android.vending.extra")), Kind::Other);
        QCOMPARE(classifyArmUpdateOwner(QStringLiteral("null.store")), Kind::Other);
        QCOMPARE(classifyArmUpdateOwner(QStringLiteral("com.android.shell\n.extra")), Kind::Other);
    }

    void parsedArmUpdateOwnerClassification() {
        using Kind = ArmUpdateOwnerKind;
        const auto owners = parseArmAppOwners(QStringLiteral(
            "com.example.shell=com.android.shell\n"
            "com.example.play=com.android.vending\n"
            "com.example.empty=\n"
            "com.example.null=null\n"
            "com.example.other=org.fdroid.fdroid\n"
            "com.example.shellPrefix=com.android.shell.extra\n"
            "com.example.missing\n"));
        QCOMPARE(owners.size(), 6);
        QCOMPARE(classifyArmUpdateOwner(owners.value(QStringLiteral("com.example.shell"))),
                 Kind::Protected);
        QCOMPARE(classifyArmUpdateOwner(owners.value(QStringLiteral("com.example.play"))),
                 Kind::Play);
        QVERIFY(owners.contains(QStringLiteral("com.example.empty")));
        QCOMPARE(classifyArmUpdateOwner(owners.value(QStringLiteral("com.example.empty"))),
                 Kind::Unclaimed);
        QVERIFY(owners.contains(QStringLiteral("com.example.null")));
        QCOMPARE(classifyArmUpdateOwner(owners.value(QStringLiteral("com.example.null"))),
                 Kind::Unclaimed);
        QCOMPARE(classifyArmUpdateOwner(owners.value(QStringLiteral("com.example.other"))),
                 Kind::Other);
        QCOMPARE(classifyArmUpdateOwner(owners.value(QStringLiteral("com.example.shellPrefix"))),
                 Kind::Other);
        QVERIFY(!owners.contains(QStringLiteral("com.example.missing")));
    }

    // Non-APK noise must be dropped: install-multiple fails the WHOLE transaction on a bad member,
    // so one stray line would take a good app down with it rather than being ignored.
    void pmPathsDropsNonApkLines() {
        QCOMPARE(parsePmPaths(QStringLiteral("package:/data/app/com.foo-1/base.apk\n"
                                             "package:/data/app/com.foo-1/lib\n"
                                             "Failure [NOT_INSTALLED]\n")),
                 QStringList({"/data/app/com.foo-1/base.apk"}));
        QVERIFY(parsePmPaths(QString()).isEmpty());
    }

    void pmPathsRejectsRelativeApkPaths() {
        QCOMPARE(parsePmPaths(QStringLiteral(
                     "package:base.apk\n"
                     "package:relative/split_config.en.apk\n"
                     "package:/data/app/~~x==/com.example.app/base.apk\n"
                     "package:/data/app/~~x==/com.example.app/split_config.en.apk\n")),
                 QStringList({"/data/app/~~x==/com.example.app/base.apk",
                              "/data/app/~~x==/com.example.app/split_config.en.apk"}));
    }

    void pmPathsRejectsMalformedApkRows() {
        QVERIFY(parsePmPaths(QStringLiteral("package:   \n")).isEmpty());
        QVERIFY(parsePmPaths(QStringLiteral("package:/data/app/\nbase.apk\n")).isEmpty());
        QVERIFY(parsePmPaths(QStringLiteral("notpackage:/data/app/base.apk\n")).isEmpty());
        QVERIFY(parsePmPaths(QStringLiteral("package:/data/app/base.apk.bak\n")).isEmpty());
    }

    // A stray non-APK member makes install-multiple fail the whole transaction.
    void pmPathsRejectsApkSuffixLookalikeBeforeFinalSplit() {
        QCOMPARE(parsePmPaths(QStringLiteral(
                     "package:/data/app/~~x/com.example.app-1/base.apk\n"
                     "package:\n"
                     "package:/data/app/~~x/com.example.app-1/base.apk.bak\n"
                     "package:/data/app/~~x/com.example.app-1/split_config.en.apk")),
                 QStringList({"/data/app/~~x/com.example.app-1/base.apk",
                              "/data/app/~~x/com.example.app-1/split_config.en.apk"}));
    }

    void pmPathsKeepsSplitAfterPackagePrefixedNonApk() {
        QCOMPARE(parsePmPaths(QStringLiteral(
                     "package:/data/app/com.example.app-1/base.apk\n"
                     "package:/data/app/com.example.app-1/lib\n"
                     "package:/data/app/com.example.app-1/split_config.en.apk\n")),
                 QStringList({"/data/app/com.example.app-1/base.apk",
                              "/data/app/com.example.app-1/split_config.en.apk"}));
    }

    // adb shell over a pty ends every line with \r\n: untrimmed, no path would pass the .apk
    // filter and every app would read as not installed. A repeated path would be pulled twice into
    // one local file and handed twice to install-multiple, which fails the whole transaction.
    void pmPathsToleratesCrlfAndDuplicates() {
        QCOMPARE(parsePmPaths(QStringLiteral(
                     "package:/data/app/~~x/com.foo-1/base.apk\r\n"
                     "package:/data/app/~~x/com.foo-1/split_config.en.apk\r\n"
                     "package:/data/app/~~x/com.foo-1/base.apk\r\n")),
                 QStringList({"/data/app/~~x/com.foo-1/base.apk",
                              "/data/app/~~x/com.foo-1/split_config.en.apk"}));
    }

    // Each trim guards its own boundary: indentation before the prefix hides the line from the
    // prefix check, and a space after it would ride into the path handed to adb pull.
    void pmPathsTrimsAroundThePrefix() {
        const QStringList expectedBaseApk({"/data/app/com.foo-1/base.apk"});
        QCOMPARE(parsePmPaths(QStringLiteral("  package:/data/app/com.foo-1/base.apk\n")),
                 expectedBaseApk);
        QCOMPARE(parsePmPaths(QStringLiteral("package:  /data/app/com.foo-1/base.apk\n")),
                 expectedBaseApk);
    }

    // The listing is read line by line, not as a block: stopping at the first blank or status
    // line would return base.apk alone, and a split app would be transferred without its splits.
    void pmPathsKeepsSplitsAcrossBlankAndStatusLines() {
        QCOMPARE(parsePmPaths(QStringLiteral("\npackage:/data/app/com.foo-1/base.apk\n\n"
                                             "Failure [NOT_INSTALLED]\n"
                                             "package:/data/app/com.foo-1/split_config.en.apk\n\n")),
                 QStringList({"/data/app/com.foo-1/base.apk",
                              "/data/app/com.foo-1/split_config.en.apk"}));
    }

    // ─────────── host LAN → macvlan parameters (bd remora-400) ───────────

    // docker rejects a --subnet whose host bits are set, so the host's own address must be masked
    // down to its network before it can become one.
    void ipv4NetworkCidrMasksHostBits() {
        QCOMPARE(ipv4NetworkCidr(QStringLiteral("192.168.0.12/24")),
                 QStringLiteral("192.168.0.0/24"));
        QCOMPARE(ipv4NetworkCidr(QStringLiteral("10.4.37.200/16")), QStringLiteral("10.4.0.0/16"));
        // The prefix is READ, never assumed to be /24 — a /22 LAN masked as a /24 would produce a
        // network that silently excludes three quarters of the addresses on it.
        QCOMPARE(ipv4NetworkCidr(QStringLiteral("172.20.5.9/22")), QStringLiteral("172.20.4.0/22"));
        QCOMPARE(ipv4NetworkCidr(QStringLiteral("192.168.0.0/24")),
                 QStringLiteral("192.168.0.0/24"));  // already a network
        for (const char *bad : {"192.168.0.12", "192.168.0.12/33", "192.168.0/24", "not/24",
                                "192.168.0.256/24", "192.168.0.01/24"})
            QVERIFY2(ipv4NetworkCidr(QLatin1String(bad)).isEmpty(), bad);
    }

    void ipv4TopRangeIsTheHighSliceOfTheSubnet() {
        QCOMPARE(ipv4TopRange(QStringLiteral("192.168.0.0/24"), 28),
                 QStringLiteral("192.168.0.240/28"));
        QCOMPARE(ipv4TopRange(QStringLiteral("10.0.0.0/8"), 28), QStringLiteral("10.255.255.240/28"));
        QCOMPARE(ipv4TopRange(QStringLiteral("192.168.0.0/24"), 24),
                 QStringLiteral("192.168.0.0/24"));  // same size = the whole subnet
        // A slice LARGER than the subnet is not a slice; refuse rather than widen the network.
        QVERIFY(ipv4TopRange(QStringLiteral("192.168.0.0/24"), 16).isEmpty());
        QVERIFY(ipv4TopRange(QStringLiteral("nonsense"), 28).isEmpty());
    }

    void ipv4InSubnetChecksMembership() {
        QVERIFY(ipv4InSubnet(QStringLiteral("192.168.0.77"), QStringLiteral("192.168.0.0/24")));
        QVERIFY(ipv4InSubnet(QStringLiteral("192.168.0.240"), QStringLiteral("192.168.0.0/24")));
        QVERIFY(!ipv4InSubnet(QStringLiteral("192.168.1.77"), QStringLiteral("192.168.0.0/24")));
        QVERIFY(!ipv4InSubnet(QStringLiteral("garbage"), QStringLiteral("192.168.0.0/24")));
        QVERIFY(!ipv4InSubnet(QStringLiteral("192.168.0.77"), QStringLiteral("garbage")));
    }

    void ipv4OffsetWalksAddresses() {
        QCOMPARE(ipv4Offset(QStringLiteral("192.168.0.240/28"), -1),
                 QStringLiteral("192.168.0.239"));
        QCOMPARE(ipv4Offset(QStringLiteral("192.168.0.1"), 1), QStringLiteral("192.168.0.2"));
        // Carries across octets rather than wrapping one.
        QCOMPARE(ipv4Offset(QStringLiteral("10.0.1.0/24"), -1), QStringLiteral("10.0.0.255"));
        QVERIFY(ipv4Offset(QStringLiteral("0.0.0.0"), -1).isEmpty());
        QVERIFY(ipv4Offset(QStringLiteral("nonsense"), -1).isEmpty());
    }

    // The real shape of this host's output: two default routes (wired and wifi on one /24) plus
    // docker's own bridges. The metric decides — it is the kernel's own answer to "which of these
    // is primary" — and the address line supplies the prefix the route line does not carry.
    void hostLanPicksLowestMetricDefaultRoute() {
        const QString routes = QStringLiteral(
            "default via 192.168.0.1 dev UMN proto static metric 50 \n"
            "default via 192.168.0.1 dev wlp6s0 proto dhcp src 192.168.0.235 metric 600 \n");
        const QString addrs = QStringLiteral(
            "3: wlp6s0    inet 192.168.0.235/24 brd 192.168.0.255 scope global dynamic wlp6s0\n"
            "6: UMN    inet 192.168.0.12/24 brd 192.168.0.255 scope global noprefixroute UMN\n"
            "10: docker0    inet 172.17.0.1/16 brd 172.17.255.255 scope global docker0\n");
        const auto lan = parseHostLan(routes, addrs);
        QVERIFY(lan.has_value());
        QCOMPARE(lan->parent, QStringLiteral("UMN"));
        QCOMPARE(lan->subnet, QStringLiteral("192.168.0.0/24"));
        QCOMPARE(lan->gateway, QStringLiteral("192.168.0.1"));
        QCOMPARE(lan->hostIp, QStringLiteral("192.168.0.12"));
    }

    void hostLanAcceptsLargeMetrics_data() {
        QTest::addColumn<QString>("metrics");
        QTest::addColumn<QString>("parent");

        QTest::newRow("signed-max-sole") << QStringLiteral("2147483647") << QStringLiteral("eno1");
        QTest::newRow("unsigned-max-sole") << QStringLiteral("4294967295") << QStringLiteral("eno1");
        QTest::newRow("lower-first") << QStringLiteral("2147483647 4294967295") << QStringLiteral("eno1");
        QTest::newRow("lower-last") << QStringLiteral("4294967295 2147483647") << QStringLiteral("eno2");
        QTest::newRow("equal-metrics") << QStringLiteral("4294967295 4294967295") << QStringLiteral("eno1");
    }

    void hostLanAcceptsLargeMetrics() {
        QFETCH(QString, metrics);
        QFETCH(QString, parent);
        const QStringList values = metrics.split(QLatin1Char(' '));
        QString routes = QStringLiteral("default via 10.0.0.1 dev eno1 metric %1\n").arg(values.at(0));
        if (values.size() == 2)
            routes += QStringLiteral("default via 10.0.0.1 dev eno2 metric %1\n").arg(values.at(1));
        const auto lan = parseHostLan(routes,
                                      QStringLiteral("2: eno1 inet 10.0.0.5/24 scope global eno1\n"
                                                     "3: eno2 inet 10.0.0.9/24 scope global eno2\n"));
        QVERIFY(lan.has_value());
        QCOMPARE(lan->parent, parent);
    }

    void hostLanRejectsInvalidMetrics_data() {
        QTest::addColumn<QString>("metricSuffix");

        QTest::newRow("negative") << QStringLiteral("-1");
        QTest::newRow("leading-plus") << QStringLiteral("+1");
        QTest::newRow("nonnumeric") << QStringLiteral("unknown");
        QTest::newRow("numeric-prefix") << QStringLiteral("1ms");
        QTest::newRow("overflow") << QStringLiteral("4294967296");
        QTest::newRow("missing") << QString();
        QTest::newRow("blank") << QStringLiteral("   ");
        QTest::newRow("split-value") << QStringLiteral("\n1");
        QTest::newRow("invalid-then-valid-metric") << QStringLiteral("4294967296 metric 1");
    }

    void hostLanRejectsInvalidMetrics() {
        QFETCH(QString, metricSuffix);
        const QString invalid = QStringLiteral("default via 10.0.0.1 dev eno1 metric %1\n").arg(metricSuffix);
        const QString valid = QStringLiteral("default via 10.0.0.1 dev eno2 metric 100\n");
        const QString addrs = QStringLiteral("2: eno1 inet 10.0.0.5/24 scope global eno1\n"
                                            "3: eno2 inet 10.0.0.9/24 scope global eno2\n");
        QVERIFY(!parseHostLan(invalid, addrs).has_value());
        const auto lan = parseHostLan(invalid + valid, addrs);
        QVERIFY(lan.has_value());
        QCOMPARE(lan->parent, QStringLiteral("eno2"));
    }

    void hostLanAllowsMetricAsInterfaceName() {
        const auto lan = parseHostLan(QStringLiteral("default via 10.0.0.1 dev metric\n"),
                                      QStringLiteral("2: metric inet 10.0.0.5/24 scope global metric\n"));
        QVERIFY(lan.has_value());
        QCOMPARE(lan->parent, QStringLiteral("metric"));
    }

    // A missing metric is metric 0 — the kernel's own default, which correctly beats an explicit
    // one. Reading it as "unknown, skip" would ignore the primary route on a single-NIC host.
    void hostLanTreatsAbsentMetricAsZero() {
        const auto lan = parseHostLan(
            QStringLiteral("default via 10.0.0.1 dev eno1 \n"
                           "default via 10.0.0.1 dev wlan0 metric 100 \n"),
            QStringLiteral("2: eno1    inet 10.0.0.5/22 brd 10.0.3.255 scope global eno1\n"
                           "3: wlan0    inet 10.0.0.9/22 scope global wlan0\n"));
        QVERIFY(lan.has_value());
        QCOMPARE(lan->parent, QStringLiteral("eno1"));
        QCOMPARE(lan->subnet, QStringLiteral("10.0.0.0/22"));
    }

    // A macvlan parented on a docker bridge is a network that reaches nothing — the LAN is on the
    // other side of it. Never a candidate, even when a compose stack puts a default route there.
    void hostLanNeverParentsOnADockerBridge() {
        QVERIFY(!parseHostLan(QStringLiteral("default via 172.17.0.1 dev docker0 metric 0\n"
                                             "default via 172.19.0.1 dev br-52ee7eea5189 metric 1\n"),
                              QStringLiteral("10: docker0    inet 172.17.0.1/16 scope global docker0\n"))
                     .has_value());
    }

    void hostLanEmptyWhenNothingUsable() {
        QVERIFY(!parseHostLan(QString(), QString()).has_value());
        // A default route whose interface has no global address cannot supply a prefix, and a
        // subnet is not something to guess at.
        QVERIFY(!parseHostLan(QStringLiteral("default via 10.0.0.1 dev eno1 metric 100\n"),
                              QStringLiteral("3: wlan0    inet 10.0.0.9/24 scope global wlan0\n"))
                     .has_value());
        // A route with no gateway (a point-to-point link) yields no gateway to hand docker.
        QVERIFY(!parseHostLan(QStringLiteral("default dev tun0 scope link metric 50\n"),
                              QStringLiteral("4: tun0    inet 10.8.0.2/24 scope global tun0\n"))
                     .has_value());
    }

    // Only a global-scope address describes the LAN. A link-local address listed first on the
    // chosen NIC must not become the macvlan subnet, and a NIC with nothing but one has no LAN.
    void hostLanSkipsNonGlobalAddresses() {
        const QString route = QStringLiteral("default via 10.0.0.1 dev eno1 metric 100\n");
        const auto lan = parseHostLan(
            route,
            QStringLiteral(
                "2: eno1    inet 169.254.7.7/16 brd 169.254.255.255 scope link eno1\n"
                "2: eno1    inet 10.0.0.5/24 brd 10.0.0.255 scope global eno1\n"));
        QVERIFY(lan.has_value());
        QCOMPARE(lan->parent, QStringLiteral("eno1"));
        QCOMPARE(lan->subnet, QStringLiteral("10.0.0.0/24"));
        QCOMPARE(lan->hostIp, QStringLiteral("10.0.0.5"));
        QVERIFY(!parseHostLan(route,
                              QStringLiteral("2: eno1    inet 169.254.7.7/16 brd 169.254.255.255 "
                                             "scope link eno1\n"))
                     .has_value());
    }

    void hostLanRejectsMalformedAddressRows_data() {
        QTest::addColumn<QString>("addressRow");
        const QString endsAtInet = QStringLiteral("2: eno1    inet");
        const QString endsAtScope = QStringLiteral("2: eno1    inet 10.0.0.5/24 brd 10.0.0.255 scope");
        const QString badPrefix =
            QStringLiteral("2: eno1    inet 10.0.0.5/33 brd 10.0.0.255 scope global eno1");
        const QString badOctet =
            QStringLiteral("2: eno1    inet 10.0.0.256/24 brd 10.0.0.255 scope global eno1");
        QTest::newRow("ends-at-inet") << endsAtInet;
        QTest::newRow("ends-at-scope") << endsAtScope;
        QTest::newRow("bad-prefix") << badPrefix;
        QTest::newRow("bad-octet") << badOctet;
        QTest::newRow("all-malformed")
            << QStringList{endsAtInet, endsAtScope, badPrefix, badOctet}.join(QLatin1Char('\n'));
    }

    void hostLanRejectsMalformedAddressRows() {
        QFETCH(QString, addressRow);
        const QString route = QStringLiteral("default via 10.0.0.1 dev eno1 metric 100\n");
        QVERIFY(!parseHostLan(route, addressRow).has_value());

        const auto lan = parseHostLan(
            route, addressRow + QStringLiteral("\n2: eno1    inet 10.0.0.5/24 brd 10.0.0.255 "
                                               "scope global eno1\n"));
        QVERIFY(lan.has_value());
        QCOMPARE(lan->parent, QStringLiteral("eno1"));
        QCOMPARE(lan->subnet, QStringLiteral("10.0.0.0/24"));
        QCOMPARE(lan->gateway, QStringLiteral("10.0.0.1"));
        QCOMPARE(lan->hostIp, QStringLiteral("10.0.0.5"));
    }

    void hostLanMatchesInterfaceWithPeerSuffix() {
        const auto lan = parseHostLan(
            QStringLiteral("default via 10.0.0.1 dev eth0\n"),
            QStringLiteral("3: eth0@if7    inet 10.0.0.5/24 scope global\n"));
        QVERIFY(lan.has_value());
        QCOMPARE(lan->parent, QStringLiteral("eth0"));
        QCOMPARE(lan->subnet, QStringLiteral("10.0.0.0/24"));
        QCOMPARE(lan->hostIp, QStringLiteral("10.0.0.5"));
    }

    void hostLanRequiresExactInterfaceName() {
        const auto lan = parseHostLan(
            QStringLiteral("default via 10.0.0.1 dev eth0\n"),
            QStringLiteral("2: eth0extra@if7    inet 10.0.1.5/24 scope global eth0extra\n"
                           "3: eth0    inet 10.0.0.5/24 scope global eth0\n"));
        QVERIFY(lan.has_value());
        QCOMPARE(lan->subnet, QStringLiteral("10.0.0.0/24"));
        QCOMPARE(lan->hostIp, QStringLiteral("10.0.0.5"));
    }

    void hostLanIgnoresOtherInterfacesAddressLabel() {
        const QString route = QStringLiteral("default via 10.0.0.1 dev eth0\n");
        const QString other = QStringLiteral("2: wlan0    inet 10.0.1.5/24 scope global eth0\n");
        QVERIFY(!parseHostLan(route, other).has_value());

        const auto lan = parseHostLan(
            route, other + QStringLiteral("3: eth0@wlan0    inet 10.0.0.5/24 scope global\n"));
        QVERIFY(lan.has_value());
        QCOMPARE(lan->subnet, QStringLiteral("10.0.0.0/24"));
        QCOMPARE(lan->hostIp, QStringLiteral("10.0.0.5"));
    }

    void hostLanSkipsMissingOrSplitInterfaceColumn() {
        const QString route = QStringLiteral("default via 10.0.0.1 dev eth0\n");
        QVERIFY(!parseHostLan(route, QStringLiteral("3:\n")).has_value());
        QVERIFY(!parseHostLan(route,
                              QStringLiteral("3: eth0\n@if7    inet 10.0.0.5/24 scope global\n"))
                     .has_value());
    }

    void hostLanKeepsFirstGlobalAddressBeforeSecondary() {
        const auto lan = parseHostLan(
            QStringLiteral("default via 10.0.0.1 dev eno1 metric 100\n"),
            QStringLiteral("2: eno1    inet 10.0.0.5/24 brd 10.0.0.255 scope global eno1\n"
                           "2: eno1    inet 10.0.0.6/24 brd 10.0.0.255 scope global secondary eno1\n"));
        QVERIFY(lan.has_value());
        QCOMPARE(lan->subnet, QStringLiteral("10.0.0.0/24"));
        QCOMPARE(lan->hostIp, QStringLiteral("10.0.0.5"));
    }

    // bd remora-d5v. An UNSET or unrecognised backend must mean the LOCAL host. It used to fall
    // through to Vm in both directions, so a profile that had never mentioned a backend silently
    // deployed to a KVM guest over ssh and failed at preflight with "no ssh host set" — which reads
    // as a missing setting rather than as the wrong target having been chosen for it. Local needs
    // no configuration to be reachable and is what someone who did not specify meant.
    //
    // Local is this machine's docker; on Windows that is Remora's own guest. effectiveBackend(Bare)
    // is local on both.
    void unsetBackendMeansLocalNotTheVmGuest() {
        const Backend local = effectiveBackend(Backend::Bare);
        QCOMPARE(backendFromString(QString()), local);
        QCOMPARE(backendFromString(QStringLiteral("")), local);
        QCOMPARE(backendFromString(QStringLiteral("nonsense")), local);
        for (Backend b : {Backend::Bare, Backend::Remote})
            QCOMPARE(backendFromString(backendToString(b)), effectiveBackend(b));
    }

    // A padded backend name is the name it pads. Without the trim " remote " was unrecognised and
    // landed on local: the wrong target, chosen without a word, that the local fallback must not
    // become for a value the user did spell right.
    void paddedBackendNameIsTrimmed() {
        QCOMPARE(backendFromString(QStringLiteral("  remote  ")), effectiveBackend(Backend::Remote));
        QCOMPARE(backendFromString(QStringLiteral(" bare ")), effectiveBackend(Backend::Bare));
        QCOMPARE(backendFromString(QStringLiteral("\tremote\n")), effectiveBackend(Backend::Remote));
        QCOMPARE(backendFromString(QStringLiteral(" remotes ")), effectiveBackend(Backend::Bare));
        QCOMPARE(backendFromString(QStringLiteral("re mote")), effectiveBackend(Backend::Bare));
        QCOMPARE(backendFromString(QStringLiteral("   ")), effectiveBackend(Backend::Bare));
    }

    // "vm" is now one of the unrecognised names, so it lands on Bare like the rest — which is why
    // it must ALSO be recognisable as the retired spelling. Without that second signal a profile
    // that still says backend=vm would deploy to the local host without a word, and vm resolved
    // gpu_mode=host, no overlayfs, macvlan and container adb 5555 — the opposite of bare on all
    // four. isRetiredVmBackend is what lets preflight refuse instead (bd remora-d5v).
    void retiredVmBackendIsRecognisedNotSilentlyReinterpreted() {
        QCOMPARE(backendFromString(QStringLiteral("vm")), effectiveBackend(Backend::Bare));
        QVERIFY(isRetiredVmBackend(QStringLiteral("vm")));
        QVERIFY(isRetiredVmBackend(QStringLiteral("  vm  ")));
        QVERIFY(!isRetiredVmBackend(QStringLiteral("bare")));
        QVERIFY(!isRetiredVmBackend(QStringLiteral("remote")));
        QVERIFY(!isRetiredVmBackend(QString()));
    }

    // gpu_mode has exactly two values. "auto" used to parse into a third mode that nothing
    // handled, so it deployed as guest (SwiftShader) without a word; an unrecognised spelling is
    // now nullopt, for the loader to flag and preflight to refuse — never a silent default.
    void gpuModeParsesOnlyHostAndGuest() {
        for (GpuMode m : {GpuMode::Host, GpuMode::Guest})
            QCOMPARE(gpuModeFromString(gpuModeToString(m)), std::optional<GpuMode>(m));
        QCOMPARE(gpuModeFromString(QStringLiteral(" host ")),
                 std::optional<GpuMode>(GpuMode::Host));
        QVERIFY(!gpuModeFromString(QStringLiteral("auto")).has_value());
        QVERIFY(!gpuModeFromString(QStringLiteral("Host")).has_value());
        QVERIFY(!gpuModeFromString(QString()).has_value());
        const QString msg = unrecognisedGpuModeMessage(QStringLiteral("auto"));
        QVERIFY(msg.contains(QStringLiteral("gpu_mode=auto")));
        QVERIFY(msg.contains(QStringLiteral("gpu_mode=host")));
        QVERIFY(msg.contains(QStringLiteral("gpu_mode=guest")));
    }

    // ─────────── mirror flow (bd remora-j4z) ───────────

    void detachedLogPathComesFromTheCgroupScope() {
        // Real cgroup v2 lines, desktop launch and terminal launch — the slices above the scope
        // differ and neither is ours to depend on.
        QCOMPARE(*parseDetachedLogPath(QStringLiteral(
                     "0::/user.slice/user-1000.slice/user@1000.service/app.slice/"
                     "remora-detached-673632-0.scope\n")),
                 QStringLiteral("/tmp/remora-detached-673632-0.log"));
        QCOMPARE(*parseDetachedLogPath(QStringLiteral(
                     "0::/user.slice/user-1000.slice/user@1000.service/"
                     "remora-detached-552879-11.scope")),
                 QStringLiteral("/tmp/remora-detached-552879-11.log"));
        // Anything not in one of our scopes must not be guessed at — reading a log we do not own
        // would put another process's counters into the verdict.
        QVERIFY(!parseDetachedLogPath(QStringLiteral("0::/user.slice/app.slice/firefox.scope")));
        QVERIFY(!parseDetachedLogPath(QString()));
    }

    void countersTakeTheNEWESTValueNotTheFirst() {
        const QString enc = QStringLiteral(
            "[encoder] listening for the video consumer on /tmp/x.sock\n"
            "[encoder] 1832755 ms: 58440 packets encoded\n"
            "[encoder] 1836755 ms: 58500 packets encoded\n");
        QCOMPARE(*parseEncodedPackets(enc), 58500LL);
        const QString srv = QStringLiteral(
            "[server] INFO: Composed 17760 frames\n"
            "[server] INFO: Composed 17880 frames\n");
        QCOMPARE(*parseComposedFrames(srv), 17880LL);
        // A log that has not printed a counter yet is UNKNOWN, never zero: zero composed frames
        // would read as a still screen and quietly disable the check.
        QVERIFY(!parseEncodedPackets(QStringLiteral("[encoder] listening\n")));
        QVERIFY(!parseComposedFrames(QStringLiteral("[server] INFO: Device: Pixel 8 Pro\n")));
    }

    // The numbers are the ones measured live on both sides of the fault: 57% while juddering,
    // ~100% once a container restart cleared it. A verdict that cannot separate those two is
    // worthless, and one that fires on the healthy case is worse than none.
    void starvationIsJudgedOnTheRatioNotTheRate() {
        const MirrorFlow bad = judgeMirrorFlow(/*composed=*/839, /*encoded=*/479, 15000);
        QVERIFY(bad.starved);
        QCOMPARE(qRound(bad.composedFps), 56L);
        QCOMPARE(qRound(bad.encodedFps), 32L);

        const MirrorFlow good = judgeMirrorFlow(719, 779, 15000);
        QVERIFY(!good.starved);
    }

    void aSlowSourceIsNeverCalledStarved() {
        // THE case this must not get wrong: Pluto's own 30 fps stream, carried perfectly. Same
        // low rate as a starved mirror, ratio 1.0 — the distinction a rate-only check cannot make
        // and the reason this function takes two counters instead of one.
        const MirrorFlow slowButHonest = judgeMirrorFlow(450, 450, 15000);
        QVERIFY(!slowButHonest.starved);
        QCOMPARE(qRound(slowButHonest.composedFps), 30L);

        // A still screen composes nothing; the encoder's keepalive still emits. Ratio is
        // meaningless there, so it must not be judged at all.
        const MirrorFlow still = judgeMirrorFlow(0, 50, 15000);
        QVERIFY(!still.starved);

        // Too short a window and too few frames both quantise badly — the counters print in
        // batches of 60 and 120 — so neither may reach a verdict however bad the ratio looks.
        QVERIFY(!judgeMirrorFlow(200, 20, 1000).starved);
        QVERIFY(!judgeMirrorFlow(20, 2, 15000).starved);
        QVERIFY(!judgeMirrorFlow(500, 100, 0).starved);
        // Right at the granularity boundary: 120 composed is ONE printed line landing inside the
        // window, so the true count could be almost anything up to it. A ratio of 0.17 looks
        // damning and still must not be believed on that little evidence.
        QVERIFY(!judgeMirrorFlow(120, 20, 15000).starved);
        QVERIFY(!judgeMirrorFlow(239, 40, 15000).starved);
        QVERIFY(judgeMirrorFlow(240, 40, 15000).starved);  // two lines' worth: now it counts
    }

    // bd remora-yxy, from a live fault: the mirror flickered because the encoder ran at 18 fps
    // against ~30 composed, and the self-heal never fired. judgeMirrorFlow was never wrong about
    // it — 18/30 = 0.60 is comfortably starved — but the fast-path gate returned "healthy" on the
    // rate alone before the ratio was ever computed, so the verdict was never asked for. THE gate
    // case: it must refuse to answer early here.
    void theGateWillNotWaveThroughAMirrorThatIsMerelyBusy() {
        // 4s gate: 120 encoded = 30 fps, 72 = 18 fps. Both clear the 8 fps floor by miles.
        QVERIFY(!mirrorGateIsClearlyHealthy(/*composed=*/120, /*encoded=*/72, 4000));  // 0.60
        QVERIFY(mirrorGateIsClearlyHealthy(120, 120, 4000));                           // 1.00
        // The boundary is the SAME number the verdict uses; if these two ever drift apart the gate
        // can clear a mirror judgeMirrorFlow would condemn, which is exactly what went wrong.
        QVERIFY(mirrorGateIsClearlyHealthy(120, 90, 4000));   // 0.75, right on it
        QVERIFY(!mirrorGateIsClearlyHealthy(120, 89, 4000));  // a hair under
    }

    void theGateStillFiresWhenItShould() {
        // A still screen composes nothing and the keepalive still emits — no ratio to speak of, and
        // dragging an idle mirror through the full window was the cost the gate exists to avoid.
        QVERIFY(mirrorGateIsClearlyHealthy(0, 60, 4000));
        // Genuine starvation is BELOW the rate floor (3.33 fps keepalive = ~13 packets in 4s), so
        // it never reaches the ratio test — the gate declines and the full window condemns it.
        QVERIFY(!mirrorGateIsClearlyHealthy(120, 13, 4000));
        // A slow SOURCE carried perfectly: 30 fps content, ratio 1.0. Must not be held up.
        QVERIFY(mirrorGateIsClearlyHealthy(120, 120, 4000));
        QVERIFY(!mirrorGateIsClearlyHealthy(120, 120, 0));  // no window, no answer
    }

    // bd remora-c7y, from a live false success: 'Session terminated, killing shell... ...killed.'
    // followed by 'source build OK'. A killed `script` exits 0, so the wrapper's exit code alone
    // cannot judge the run — the chain's own sentinel is the verdict, and its absence means no
    // verdict exists at all.
    void ptyVerdictBelievesTheSentinelNotTheWrapper() {
        // The honest paths are untouched: the chain reported, the sentinel is the answer.
        const PtyExit ok = judgePtyExit(0, QStringLiteral("ninja: done\nREMORA-PTY-RC:0\n"));
        QCOMPARE(ok.rc, 0);
        QVERIFY(!ok.interrupted);
        // pty output ends lines \r\n; the exact code must survive — oomdKillNote keys on 137.
        const PtyExit oom = judgePtyExit(137, QStringLiteral("x\r\nREMORA-PTY-RC:137\r\n"));
        QCOMPARE(oom.rc, 137);
        QVERIFY(!oom.interrupted);
        // Wrapper died AFTER the chain reported — teardown noise, not a failed build.
        const PtyExit late = judgePtyExit(128, QStringLiteral("REMORA-PTY-RC:0\n"));
        QCOMPARE(late.rc, 0);
        QVERIFY(!late.interrupted);

        // THE BUG: the wrapper was killed mid-build, exited 0, and no sentinel ever printed.
        // That must never read as success — and it is "interrupted", not "failed", because the
        // detached builder may well still be compiling.
        const PtyExit killed = judgePtyExit(
            0, QStringLiteral("[ 45% 12000/27000] compile x\n"
                              "Session terminated, killing shell... ...killed.\n"));
        QVERIFY(killed.interrupted);
        QVERIFY(killed.rc != 0);
        // A wrapper that did say nonzero keeps its code — 255 is ssh saying the link dropped.
        const PtyExit dropped = judgePtyExit(255, QStringLiteral("half a build\n"));
        QCOMPARE(dropped.rc, 255);
        QVERIFY(dropped.interrupted);
        // Replayed noise (a catted old log, a shell trace of the echo): the LAST sentinel is by
        // construction the chain's own, and a date is not an exit code.
        const PtyExit replay = judgePtyExit(
            0, QStringLiteral("REMORA-PTY-RC:1\nsecond attempt\nREMORA-PTY-RC:0\n"));
        QCOMPARE(replay.rc, 0);
        QVERIFY(!replay.interrupted);
        // A sentinel-shaped line that is not a sentinel (mid-line, trailing text) must not match
        // AT ALL — a partial read would be a verdict from garbage. No match → interrupted.
        const PtyExit noise = judgePtyExit(7, QStringLiteral("saw REMORA-PTY-RC:2026-08-04 once"));
        QCOMPARE(noise.rc, 7);
        QVERIFY(noise.interrupted);
    }

    // bd remora-4ei.84. The scan now carries the token on line 2, because the identity Google
    // authenticates is the PAIR — an android_id on its own cannot be restored onto a device.
    void playCertificationCarriesTheIdentityPair() {
        const auto full = parsePlayCertification(
            QStringLiteral("3648232585666691482\n1\n2914131252766307936\n"));
        QCOMPARE(*full.androidId, QStringLiteral("3648232585666691482"));
        QCOMPARE(*full.certified, true);
        QCOMPARE(*full.securityToken, QStringLiteral("2914131252766307936"));
        QCOMPARE(full.identityPair(), QStringLiteral("3648232585666691482:2914131252766307936"));

        // The Checkin.xml fallback answers two lines: id known, token not. identityPair() must stay
        // EMPTY there — half a pair written onto a device is the failure this guards.
        const auto idOnly = parsePlayCertification(QStringLiteral("3648232585666691482\n0\n"));
        QCOMPARE(*idOnly.androidId, QStringLiteral("3648232585666691482"));
        QVERIFY(!idOnly.securityToken.has_value());
        QVERIFY(idOnly.identityPair().isEmpty());

        // A malformed or zero token is not a token.
        QVERIFY(!parsePlayCertification(QStringLiteral("123\n1\nnot-a-number\n"))
                     .securityToken.has_value());
        QVERIFY(!parsePlayCertification(QStringLiteral("123\n1\n0\n")).securityToken.has_value());
        // …and a token with no id still yields no pair.
        QVERIFY(parsePlayCertification(QStringLiteral("\n1\n2914131252766307936\n"))
                    .identityPair()
                    .isEmpty());
    }

    // bd remora-4ei.89. The shape word comes back on its own line from the host-side probe.
    void dataDirShapes() {
        QCOMPARE(parseDataDirShape(QStringLiteral("missing\n")), DataDirShape::Missing);
        QCOMPARE(parseDataDirShape(QStringLiteral("empty\n")), DataDirShape::Empty);
        QCOMPARE(parseDataDirShape(QStringLiteral("layered\r\n")), DataDirShape::Layered);
        QCOMPARE(parseDataDirShape(QStringLiteral("flat\n")), DataDirShape::Flat);
        // Silence, noise and an ssh error must all read as Missing. Inferring a shape from a probe
        // that did not answer would turn an unreachable host into a refused deploy, which is a
        // worse failure than the one this check exists to prevent.
        QCOMPARE(parseDataDirShape(QString()), DataDirShape::Missing);
        QCOMPARE(parseDataDirShape(QStringLiteral("ssh: connect to host x port 22: No route\n")),
                 DataDirShape::Missing);
    }

    // The refusal matrix. Both mismatches must fire and BOTH matches must stay silent — a check
    // that refused a legitimate deploy would be worse than the bug it guards.
    void dataShapeRefusals() {
        const QString dir = QStringLiteral("/home/u/.remora-a17");
        const QString base = QStringLiteral("/home/u/.remora-data-base");

        // The failure itself: a flat /data about to be mounted as an overlay diff.
        const QString flatUnderOverlay = dataShapeRefusal(true, DataDirShape::Flat, dir, base);
        QVERIFY(!flatUnderOverlay.isEmpty());
        // The message has to carry the dir, or the user cannot act on it.
        QVERIFY(flatUnderOverlay.contains(dir));
        QVERIFY(flatUnderOverlay.contains(base));
        // …and both ways out, since which one is right depends on what they want to keep.
        QVERIFY(flatUnderOverlay.contains(QStringLiteral("upper")));
        QVERIFY(flatUnderOverlay.contains(QStringLiteral("use_overlayfs=false")));

        // The mirror case: a layered dir about to be bound in flat.
        const QString layeredUnderPlain = dataShapeRefusal(false, DataDirShape::Layered, dir, base);
        QVERIFY(!layeredUnderPlain.isEmpty());
        QVERIFY(layeredUnderPlain.contains(QStringLiteral("use_overlayfs=true")));

        // Matching shapes: silence.
        QVERIFY(dataShapeRefusal(true, DataDirShape::Layered, dir, base).isEmpty());
        QVERIFY(dataShapeRefusal(false, DataDirShape::Flat, dir, base).isEmpty());
        // A first deploy has nothing to protect, under either delivery.
        for (bool overlay : {true, false}) {
            QVERIFY(dataShapeRefusal(overlay, DataDirShape::Missing, dir, base).isEmpty());
            QVERIFY(dataShapeRefusal(overlay, DataDirShape::Empty, dir, base).isEmpty());
        }
        // An unset base still yields an actionable sentence rather than a dangling "over ."
        QVERIFY(!dataShapeRefusal(true, DataDirShape::Flat, dir, QString())
                     .contains(QStringLiteral("over ,")));
    }

    // The arch-variant probe's two lines (bd remora-bm7.13). Order-independent and either-absent,
    // because the two commands are independent and either can produce nothing.
    void archVariantProbeParses() {
        const QString both = QStringLiteral(
            "arch_variant=alderlake\n"
            "flags\t: fpu vme de pse tsc msr sse sse2 avx2 avx_vnni serialize\n");
        QCOMPARE(parseArchVariantProbe(both).variant, QStringLiteral("alderlake"));
        QVERIFY(parseArchVariantProbe(both).flagsLine.contains(QStringLiteral("avx_vnni")));

        // A HOST WITH NO `flags` LINE AT ALL. Not hypothetical: /proc/cpuinfo on ARM has no such
        // line, and an ssh that failed prints nothing. The variant still parses, and the empty
        // flags line is what makes missingArchVariantFlags() decline to judge.
        const ArchVariantProbe noCpu = parseArchVariantProbe(QStringLiteral("arch_variant=x86_64\n"));
        QCOMPARE(noCpu.variant, QStringLiteral("x86_64"));
        QVERIFY(noCpu.flagsLine.isEmpty());

        // An image predating the stamp: `docker image inspect` succeeded and the label is absent.
        // TWO SPELLINGS, and the second is the one that matters — Go's template prints the literal
        // "<no value>" when .Config.Labels is nil (an image with NO labels at all), and taken as a
        // variant NAME it would reach the flag table as an unknown, passing by accident. Normalised
        // to empty here so it passes by rule.
        QVERIFY(parseArchVariantProbe(QStringLiteral("arch_variant=\nflags\t: avx2\n"))
                    .variant.isEmpty());
        const ArchVariantProbe nil =
            parseArchVariantProbe(QStringLiteral("arch_variant=<no value>\nflags\t: avx2\n"));
        QVERIFY(nil.variant.isEmpty());
        QVERIFY(!nil.flagsLine.isEmpty());  // the CPU half still read fine

        // An inspect that failed outright prints no arch_variant line, so the cpuinfo line must not
        // slide into the variant slot — the failure mode a positional section() parse would have.
        const ArchVariantProbe noImage =
            parseArchVariantProbe(QStringLiteral("flags\t: fpu sse2 avx2\n"));
        QVERIFY(noImage.variant.isEmpty());
        QVERIFY(noImage.flagsLine.contains(QStringLiteral("avx2")));

        QVERIFY(parseArchVariantProbe(QString()).variant.isEmpty());
        QVERIFY(parseArchVariantProbe(QString()).flagsLine.isEmpty());
        // CRLF, since the same probe runs over ssh.
        QCOMPARE(parseArchVariantProbe(QStringLiteral("arch_variant=broadwell\r\n")).variant,
                 QStringLiteral("broadwell"));
    }

    void archVariantProbeRequiresExactFlagsField_data() {
        QTest::addColumn<QString>("output");
        QTest::addColumn<QString>("expectedFlags");

        const QString image = QStringLiteral("arch_variant=sandybridge\r\n");
        const QString spaces = QStringLiteral("flags  : fpu  avx");
        const QString tabs = QStringLiteral("flags\t\t: fpu avx");
        const QString crlf = QStringLiteral("\r\n");
        QTest::newRow("longer-key") << image + QStringLiteral("flags_extra: fpu") << QString();
        QTest::newRow("truncated") << image + QStringLiteral("flags") << QString();
        QTest::newRow("missing-colon") << image + QStringLiteral("flags fpu") << QString();
        QTest::newRow("equals") << image + QStringLiteral("flags=avx") << QString();
        QTest::newRow("extra-word") << image + QStringLiteral("flags extra: fpu") << QString();
        QTest::newRow("vertical-tab") << image + QStringLiteral("flags\v: fpu") << QString();
        QTest::newRow("embedded-cr") << image + QStringLiteral("flags\r: fpu") << QString();
        QTest::newRow("split-field") << image + QStringLiteral("flags\n: fpu") << QString();
        QTest::newRow("malformed-after-valid")
            << image + tabs + QStringLiteral("\r\nflags_extra: fpu\r\nflags\r\nflags=avx\r\n")
            << tabs;
        QTest::newRow("spaces") << image + spaces + crlf << spaces;
        QTest::newRow("spaces-first") << spaces + crlf + image << spaces;
        QTest::newRow("tabs") << image + tabs + crlf << tabs;
        QTest::newRow("tabs-first") << tabs + crlf + image << tabs;
        QTest::newRow("no-padding")
            << image + QStringLiteral("flags: avx") << QStringLiteral("flags: avx");
        QTest::newRow("empty-body") << image + QStringLiteral("flags:") << QStringLiteral("flags:");
    }

    void archVariantProbeRequiresExactFlagsField() {
        QFETCH(QString, output);
        QFETCH(QString, expectedFlags);
        const ArchVariantProbe probe = parseArchVariantProbe(output);
        QCOMPARE(probe.variant, QStringLiteral("sandybridge"));
        QCOMPARE(probe.flagsLine, expectedFlags);
    }

    // The docker host's vm.watermark_scale_factor (remora-ydf7). Anything but the whole two-line
    // reply is unknown: a value misread as low would call an affected host fine.
    void watermarkProbeParsesOnlyAWholeReply() {
        const auto p = parseWatermarkProbe(
            QStringLiteral("motd\nvm.watermark_scale_factor=961\r\nset_by_file=no\r\n"));
        QVERIFY(p.has_value());
        QCOMPARE(p->value, 961);
        QCOMPARE(p->setByFile, std::optional(false));
        const QString value = QStringLiteral("vm.watermark_scale_factor=10\n");
        QCOMPARE(parseWatermarkProbe(value + "set_by_file=yes")->setByFile, std::optional(true));
        QVERIFY(!parseWatermarkProbe(value + "set_by_file=unknown\n")->setByFile.has_value());

        for (const QString &bad :
             {QString(), QStringLiteral("961\n"), value, value + "set_by_file=\n",
              value + "set_by_file=nope\n", value + "61\nset_by_file=no\n",
              QStringLiteral("set_by_file=no\n"),
              QStringLiteral("vm.watermark_scale_factor=\nset_by_file=no\n"),
              QStringLiteral("vm.watermark_scale_factor=-1\nset_by_file=no\n"),
              QStringLiteral("vm.watermark_scale_factor=99999999999\nset_by_file=no\n"),
              QStringLiteral("xvm.watermark_scale_factor=961\nset_by_file=no\n")})
            QVERIFY2(!parseWatermarkProbe(bad).has_value(), qPrintable(bad));
    }

    void watermarkAdviceNeedsAHighValueNoFileSets() {
        QVERIFY(watermarkAdvice(10, false).isEmpty());
        QVERIFY(watermarkAdvice(100, false).isEmpty());
        QVERIFY(!watermarkAdvice(101, false).isEmpty());
        QVERIFY(watermarkAdvice(961, true).isEmpty());
        QVERIFY(watermarkAdvice(961, std::nullopt).isEmpty());
        const QString advice = watermarkAdvice(961, false);
        QVERIFY(advice.contains(QLatin1String("sudo sysctl vm.watermark_scale_factor=10")));
        QVERIFY(advice.contains(QLatin1String("reboot")));
        QVERIFY(advice.contains(QLatin1String("can raise it again")));
    }

    // What the files set is a number, or a bare yes when it is not known.
    void watermarkProbeParsesTheFilesValue() {
        const QString value = QStringLiteral("vm.watermark_scale_factor=961\n");
        for (const char *whole : {"set_by_file=125\n", "set_by_file=125\r\n",
                                  "set_by_file=125\nbye\n"}) {
            const auto p = parseWatermarkProbe(value + QLatin1String(whole));
            QVERIFY2(p.has_value(), whole);
            QCOMPARE(p->value, 961);
            QCOMPARE(p->setByFile, std::optional(true));
            QCOMPARE(p->fileValue, std::optional(125));
        }
        for (const char *none : {"set_by_file=yes\n", "set_by_file=no\n", "set_by_file=unknown\n"})
            QVERIFY2(!parseWatermarkProbe(value + QLatin1String(none))->fileValue, none);

        // Too long for an int: a file sets the key, to what is not known.
        for (const QString &digits : {QStringLiteral("2147483648"), QStringLiteral("4294967421"),
                                      QStringLiteral("18446744073709551741"),
                                      QString(5000, QLatin1Char('9'))}) {
            const auto p = parseWatermarkProbe(value + "set_by_file=" + digits + '\n');
            QVERIFY2(p.has_value(), qPrintable(digits.left(30)));
            QCOMPARE(p->setByFile, std::optional(true));
            QVERIFY(!p->fileValue.has_value());
        }

        // Without its newline a number may have lost digits: 12 is not what the files set.
        for (const char *bad :
             {"set_by_file=12", "set_by_file=125\r", "set_by_file=125 \n", "set_by_file=125x\n",
              "set_by_file=-125\n", "set_by_file=yes125\n", "set_by_file=\n125\n"})
            QVERIFY2(!parseWatermarkProbe(value + QLatin1String(bad)).has_value(), bad);
    }

    // A value above what the files set is not theirs, and the way back leads to theirs.
    void watermarkAdviceAboveTheFilesValue() {
        QVERIFY(watermarkAdvice(124, true, 125).isEmpty());
        QVERIFY(watermarkAdvice(125, true, 125).isEmpty());
        QVERIFY(!watermarkAdvice(126, true, 125).isEmpty());
        QVERIFY(watermarkAdvice(100, true, 10).isEmpty());
        QVERIFY(!watermarkAdvice(101, true, 10).isEmpty());
        QVERIFY(!watermarkAdvice(101, true, 100).isEmpty());
        QVERIFY(watermarkAdvice(961, true, std::nullopt).isEmpty());
        QVERIFY(watermarkAdvice(961, std::nullopt, 125).isEmpty());

        const QString advice = watermarkAdvice(961, true, 125);
        for (const char *part :
             {"Starting Android containers may have raised this", "too much memory free",
              "configured value", "`sudo sysctl --system` on the docker host, or reboot it",
              "A later container start can raise it again"})
            QVERIFY2(advice.contains(QLatin1String(part)), qPrintable(advice));
        QVERIFY(!advice.contains(QLatin1String("vm.watermark_scale_factor=")));
        QVERIFY(!advice.contains(QLatin1String("default")));

        // Where no file sets the key, the advice is this, word for word.
        QCOMPARE(watermarkAdvice(961, false),
                 QStringLiteral(
                     "Starting Android containers may have raised this setting of the docker host, "
                     "and it stays raised after they stop.\n"
                     "At this value the host keeps too much memory free: it can swap and report "
                     "little available memory.\n"
                     "To restore the Linux default, 10, run `sudo sysctl "
                     "vm.watermark_scale_factor=10` on the docker host, or reboot it.\n"
                     "A later container start can raise it again."));
    }

    // The host encoder's published shape (bd remora-e5x.18.3): the line the encoder writes at
    // <frame socket>.status must round-trip, and the note must speak only when something is
    // actually reduced — a false "degraded" would send the user chasing the note instead of
    // the mirror.
    void encoderStatusParsesAndSpeaksOnlyWhenReduced() {
        // The measured incident, as the encoder now reports it: two halvings of a 4K-ish display.
        const auto degraded = parseEncoderStatus(QStringLiteral(
            "state=degraded native=3760x1992 encode=944x504 bitrate=7500000 degrade=2 pid=42\n"));
        QVERIFY(degraded.has_value());
        QCOMPARE(degraded->state, QStringLiteral("degraded"));
        QCOMPARE(degraded->nativeW, 3760);
        QCOMPARE(degraded->nativeH, 1992);
        QCOMPARE(degraded->encodeW, 944);
        QCOMPARE(degraded->encodeH, 504);
        QCOMPARE(degraded->bitrate, Q_INT64_C(7500000));
        QCOMPARE(degraded->degrade, 2);
        const QString note = encoderDegradationNote(*degraded);
        // Both sizes and the count, or the user cannot judge how bad it is; and the remedy.
        QVERIFY(note.contains(QStringLiteral("944x504")));
        QVERIFY(note.contains(QStringLiteral("3760x1992")));
        QVERIFY(note.contains(QStringLiteral("2 halvings")));
        QVERIFY(note.contains(QStringLiteral("VRAM")));

        // Full size: silence. This is every healthy connect, so a word here is noise.
        const auto ok = parseEncoderStatus(QStringLiteral(
            "state=ok native=3760x1992 encode=3760x1992 bitrate=30000000 degrade=0 pid=42\n"));
        QVERIFY(ok.has_value());
        QVERIFY(encoderDegradationNote(*ok).isEmpty());
        // A line WITHOUT the attach counts is an encoder that predates them: -1 (unknown), which
        // the publisher gate must read as "cannot tell", never as "nobody attached"
        // (bd remora-r6au — the distinction is the whole gate).
        QCOMPARE(ok->publishers, -1);
        QCOMPARE(ok->consumers, -1);
        QCOMPARE(ok->pauseEpoch, 0u);
        const auto paused = parseEncoderStatus(QStringLiteral(
            "state=paused publishers=1 consumers=2 pause_epoch=42\n"));
        QVERIFY(paused.has_value());
        QCOMPARE(paused->state, QStringLiteral("paused"));
        QCOMPARE(paused->pauseEpoch, 42u);
        QVERIFY(encoderDegradationNote(*paused).isEmpty());

        // The r6au shape itself: up, fresh, bound — and publishing for NOBODY. publishers=0 must
        // round-trip as a real zero so the connect step can refuse to hand a mirror a socket that
        // will never carry a frame.
        const auto orphaned = parseEncoderStatus(QStringLiteral(
            "state=ok native=3760x1992 encode=3760x1992 bitrate=30000000 degrade=0 pid=42 "
            "publishers=0 consumers=1\n"));
        QVERIFY(orphaned.has_value());
        QCOMPARE(orphaned->publishers, 0);
        QCOMPARE(orphaned->consumers, 1);
        QVERIFY(encoderDegradationNote(*orphaned).isEmpty());  // counts are not a degradation

        // black_stream (bd remora-pobz). Absent = -1, the same "cannot tell" the attach counts
        // use: an older encoder must never read as "the stream is fine", because the whole point
        // of the flag is that every OTHER field reads fine while the picture is black.
        QCOMPARE(ok->blackStream, -1);
        const auto black = parseEncoderStatus(QStringLiteral(
            "state=ok native=3760x1992 encode=3760x1992 bitrate=30000000 degrade=0 pid=42 "
            "publishers=1 consumers=1 black_stream=1\n"));
        QVERIFY(black.has_value());
        QCOMPARE(black->blackStream, 1);
        QCOMPARE(black->publishers, 1);  // healthy on every other axis — that IS the shape
        QCOMPARE(black->consumers, 1);
        // Not a degradation: the encoder is doing exactly what it was asked to, at full size.
        // Surfaced by the connect step as its own note instead (Chain.cpp), so this must stay
        // silent here or a black stream would be reported as a resolution problem.
        QVERIFY(encoderDegradationNote(*black).isEmpty());
        const auto notBlack = parseEncoderStatus(QStringLiteral(
            "state=ok native=3760x1992 encode=3760x1992 bitrate=30000000 degrade=0 pid=42 "
            "publishers=1 consumers=1 black_stream=0\n"));
        QCOMPARE(notBlack->blackStream, 0);

        // The two transitional states each carry their own sentence.
        const auto rebuilding = parseEncoderStatus(QStringLiteral(
            "state=rebuilding native=3760x1992 encode=1880x996 bitrate=15000000 degrade=2\n"));
        QVERIFY(encoderDegradationNote(*rebuilding).contains(QStringLiteral("rebuilding")));
        const auto failed = parseEncoderStatus(QStringLiteral(
            "state=failed native=3760x1992 encode=470x248 bitrate=1875000 degrade=3\n"));
        QVERIFY(encoderDegradationNote(*failed).contains(QStringLiteral("GAVE UP")));

        // No file (empty read), noise, and a missing state= are all "no status", never a note.
        QVERIFY(!parseEncoderStatus(QString()).has_value());
        QVERIFY(!parseEncoderStatus(QStringLiteral("cat: no such file\n")).has_value());
        QVERIFY(!parseEncoderStatus(QStringLiteral("native=1x1 encode=1x1\n")).has_value());
        // A state this Remora does not know (a newer encoder): parsed, but no claimed trouble.
        const auto future = parseEncoderStatus(QStringLiteral("state=resizing encode=10x10\n"));
        QVERIFY(future.has_value());
        QVERIFY(encoderDegradationNote(*future).isEmpty());
    }

    // bd remora-81cp. The kernel version comes off the NVRM line ALONE — the file's other lines
    // carry compiler banners with their own dotted numbers (the second line here is verbatim from
    // the host that motivated this, including the linker error). Userspace collects every
    // distinct libnvidia-glcore suffix: a matched multilib pair collapses to one entry, and a
    // HALF-updated multilib must read as a mismatch, not as "first found looks fine".
    void nvidiaVersionScan() {
        const QString scan = QStringLiteral(
            "NVRM version: NVIDIA UNIX Open Kernel Module for x86_64  610.43.03  Release Build  "
            "(portage@localhost)  Mon Aug 10 04:31:19 PM EDT 2026\n"
            "GCC version:  x86_64-pc-linux-gnu-clang-21: error: linker command failed with exit "
            "code 1 (use -v to see invocation)\n"
            "/usr/lib64/libnvidia-glcore.so.610.57.04\n"
            "/usr/lib/libnvidia-glcore.so.610.57.04\n");
        const NvidiaVersions v = parseNvidiaVersionScan(scan);
        QCOMPARE(v.kernel, std::optional<QString>(QStringLiteral("610.43.03")));
        QCOMPARE(v.userspace, QStringList{QStringLiteral("610.57.04")});
        QVERIFY(nvidiaAbiMismatch(v));

        // Matched pair: no mismatch.
        NvidiaVersions ok = v;
        ok.kernel = QStringLiteral("610.57.04");
        QVERIFY(!nvidiaAbiMismatch(ok));

        // Half-updated multilib: lib64 matches the module, lib32 lags — still a mismatch.
        NvidiaVersions half = ok;
        half.userspace << QStringLiteral("610.43.03");
        QVERIFY(nvidiaAbiMismatch(half));

        // Either side unknown declines to judge: no module loaded (non-NVIDIA host, or the scan
        // ran where /proc has no nvidia dir), or no glcore found at the known install locations.
        QVERIFY(!nvidiaAbiMismatch(parseNvidiaVersionScan(QString())));
        QVERIFY(!nvidiaAbiMismatch(
            parseNvidiaVersionScan(QStringLiteral("/usr/lib64/libnvidia-glcore.so.610.57.04\n"))));
        QVERIFY(!nvidiaAbiMismatch(parseNvidiaVersionScan(
            QStringLiteral("NVRM version: NVIDIA UNIX Open Kernel Module for x86_64  610.57.04  "
                           "Release Build\n"))));
    }

};

QTEST_MAIN(TestParsers)
#include "test_parsers.moc"
