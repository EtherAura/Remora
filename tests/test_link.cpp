// The link's wire format and records (core/LinkProto, docs/LINK_PROTOCOL.md): what a phone sends
// and receives before a connection becomes a source's.
#include <QHostAddress>
#include <QLocalServer>
#include <QLocalSocket>
#include <QProcess>
#include <QSslKey>
#include <QSslSocket>
#include <QTemporaryDir>
#include <QtTest>

#include "TestPlatform.h"
#include "core/LinkProto.h"
#include "core/QrCode.h"
#include "engine/Link.h"

using namespace remora;

class TestLink : public QObject {
    Q_OBJECT
private slots:
    // The server makes its identity, pairs and records phones in linkDir(): test data, never the
    // real one, where a phone this machine has paired would be forgotten and its pairing replaced.
    void initTestCase() {
        QStandardPaths::setTestModeEnabled(true);
        QVERIFY2(link::linkDir().contains(QLatin1String("qttest")), qPrintable(link::linkDir()));
        QVERIFY(QDir(link::linkDir()).removeRecursively());
    }
    void cleanupTestCase() { QDir(link::linkDir()).removeRecursively(); }

    void requestsRoundTrip() {
        int consumed = 0;
        QString error;
        const QByteArray pair = link::pairRequest(QStringLiteral("a1b2c3"), QStringLiteral("Pixel 9"));
        // Incremental: nothing until the last field is in.
        QVERIFY(!link::parseRequest(pair.left(pair.size() - 1), &consumed, &error));
        QVERIFY(error.isEmpty());
        auto r = link::parseRequest(pair + "rest", &consumed, &error);
        QVERIFY(r);
        QCOMPARE(consumed, pair.size());
        QCOMPARE(r->kind, link::RequestKind::Pair);
        QCOMPARE(r->token, QStringLiteral("a1b2c3"));
        QCOMPARE(r->deviceName, QStringLiteral("Pixel 9"));

        r = link::parseRequest(link::sourcesRequest(), &consumed, &error);
        QCOMPARE(r->kind, link::RequestKind::Sources);
        r = link::parseRequest(link::connectRequest(QStringLiteral("android:Android 17")), &consumed,
                               &error);
        QCOMPARE(r->kind, link::RequestKind::Connect);
        QCOMPARE(r->sourceId, QStringLiteral("android:Android 17"));
    }

    void requestFieldLengthLimit() {
        constexpr int tokenLength = 65535;
        const QByteArray tokenBytes(tokenLength, 'a');
        const QString token = QString::fromLatin1(tokenBytes);
        const QString deviceName = QStringLiteral("Phone");
        const QByteArray frame = link::pairRequest(token, deviceName);
        const QByteArray oversizedFrame = link::pairRequest(token + QLatin1Char('b'), deviceName);

        for (const QByteArray &encoded : {frame, oversizedFrame}) {
            QCOMPARE(encoded.size(), 7 + 2 + tokenLength + 2 + deviceName.size());
            QCOMPARE(encoded.mid(7, 2), QByteArray("\xff\xff", 2));
            QCOMPARE(encoded.mid(9, tokenLength), tokenBytes);
        }
        QCOMPARE(oversizedFrame, frame);

        int consumed = 0;
        QString error;
        const auto request = link::parseRequest(frame + "trailing", &consumed, &error);
        QVERIFY2(request, qPrintable(error));
        QCOMPARE(request->kind, link::RequestKind::Pair);
        QCOMPARE(request->token.size(), tokenLength);
        QCOMPARE(request->token, token);
        QCOMPARE(request->deviceName, deviceName);
        QCOMPARE(consumed, frame.size());
    }

    void requestFramePrefixes() {
        const QString deviceName = QStringLiteral("Phone\nCafé");
        const QString sourceId = QStringLiteral("android:Android 17");
        const struct {
            const char *name;
            QByteArray frame;
            link::Request expected;
        } cases[] = {
            {"Pair", link::pairRequest({}, deviceName),
             {link::RequestKind::Pair, {}, deviceName, {}}},
            {"Sources", link::sourcesRequest(), {link::RequestKind::Sources, {}, {}, {}}},
            {"Connect", link::connectRequest(sourceId),
             {link::RequestKind::Connect, {}, {}, sourceId}},
        };

        constexpr int sentinel = -12345;
        for (const auto &test : cases) {
            for (qsizetype length = 0; length < test.frame.size(); ++length) {
                const QString context = QStringLiteral("%1 prefix length %2")
                                            .arg(QString::fromLatin1(test.name)).arg(length);
                int consumed = sentinel;
                QString error;
                const auto request = link::parseRequest(test.frame.left(length), &consumed, &error);
                QVERIFY2(!request, qPrintable(context));
                QVERIFY2(error.isEmpty(), qPrintable(context + QStringLiteral(": ") + error));
                QVERIFY2(consumed == sentinel, qPrintable(context + QStringLiteral(": consumed %1")
                                                                        .arg(consumed)));
            }

            for (const QByteArray &buffer : {test.frame, test.frame + "trailing"}) {
                int consumed = sentinel;
                QString error;
                const auto request = link::parseRequest(buffer, &consumed, &error);
                const QString context = QStringLiteral("%1 complete frame, buffer length %2")
                                            .arg(QString::fromLatin1(test.name)).arg(buffer.size());
                QVERIFY2(request, qPrintable(context));
                QVERIFY2(error.isEmpty(), qPrintable(context + QStringLiteral(": ") + error));
                QCOMPARE(consumed, test.frame.size());
                QCOMPARE(request->kind, test.expected.kind);
                QCOMPARE(request->token, test.expected.token);
                QCOMPARE(request->deviceName, test.expected.deviceName);
                QCOMPARE(request->sourceId, test.expected.sourceId);
            }
        }
    }

    void refusesWhatIsNotALinkRequest() {
        int consumed = 0;
        QString error;
        // Protocol v3's hello sent straight at the link: refused on its first bytes.
        QVERIFY(!link::parseRequest("RMRA", &consumed, &error));
        QVERIFY(!error.isEmpty());
        error.clear();
        QByteArray future = link::sourcesRequest();
        future[5] = 9;  // version 9
        QVERIFY(!link::parseRequest(future, &consumed, &error));
        QVERIFY(error.contains(QStringLiteral("v9")));
        error.clear();
        QByteArray unknown = link::sourcesRequest();
        unknown[6] = 42;
        QVERIFY(!link::parseRequest(unknown, &consumed, &error));
        QVERIFY(error.contains(QStringLiteral("42")));
    }

    void replies() {
        int consumed = 0;
        const QByteArray ok = link::okReply("payload");
        QVERIFY(!link::parseReply(ok.left(ok.size() - 1), &consumed));
        auto r = link::parseReply(ok + "x", &consumed);
        QVERIFY(r && r->ok);
        QCOMPARE(r->payload, QByteArray("payload"));
        QCOMPARE(consumed, ok.size());
        r = link::parseReply(link::refusedReply(QStringLiteral("not paired")), &consumed);
        QVERIFY(r && !r->ok);
        QCOMPARE(QString::fromUtf8(r->payload), QStringLiteral("not paired"));
        QCOMPARE(link::parseReply(link::okReply(), &consumed)->payload, QByteArray());
    }

    void replyFramePrefixesAndStatus() {
        const QByteArray frame("\xff\x00\x00\x00\x03" "A\0\n", 8);
        const QByteArray payload("A\0\n", 3);
        constexpr int sentinel = -7;

        for (qsizetype length = 0; length < frame.size(); ++length) {
            const QString context = QStringLiteral("Reply prefix length %1").arg(length);
            int consumed = sentinel;
            QVERIFY2(!link::parseReply(frame.left(length), &consumed), qPrintable(context));
            QVERIFY2(consumed == sentinel, qPrintable(context));
        }

        int consumed = sentinel;
        const auto reply = link::parseReply(frame + "trailing", &consumed);
        QVERIFY(reply.has_value());
        QVERIFY(!reply->ok);
        QCOMPARE(reply->payload, payload);
        QCOMPARE(consumed, frame.size());
    }

    void replySizeLimit() {
        const QByteArray payload(8 * 1024 * 1024, 'x');
        const QByteArray frame = link::okReply(payload);
        constexpr int sentinel = -1;
        int consumed = sentinel;

        const auto reply = link::parseReply(frame + "trailing", &consumed);
        QVERIFY(reply && reply->ok);
        QCOMPARE(reply->payload, payload);
        QCOMPARE(consumed, frame.size());

        consumed = sentinel;
        QVERIFY(!link::parseReply(frame.chopped(1), &consumed));
        QCOMPARE(consumed, sentinel);

        consumed = sentinel;
        QVERIFY(!link::parseReply(link::okReply(payload + 'x'), &consumed));
        QCOMPARE(consumed, sentinel);
    }

    void sources() {
        const QList<link::Source> s{
            {link::kComputerSourceId, QStringLiteral("This computer"), QStringLiteral("computer")},
            {link::androidSourceId(QStringLiteral("Android 17")), QStringLiteral("Android 17"),
             QStringLiteral("android")}};
        QCOMPARE(link::parseSourcesJson(link::sourcesJson(s)), s);
        QCOMPARE(link::profileFromSourceId(QStringLiteral("android:Android 17")),
                 std::optional<QString>(QStringLiteral("Android 17")));
        QVERIFY(!link::profileFromSourceId(QStringLiteral("android:")));
        QVERIFY(!link::profileFromSourceId(link::kComputerSourceId));
    }

    void pairingUriRoundTrips() {
        link::PairingInfo info;
        info.addresses = {QStringLiteral("192.168.0.10:27200"), QStringLiteral("[fd00::1]:27200")};
        info.fingerprint = QString(64, QLatin1Char('a'));
        info.token = QStringLiteral("0f1e2d3c");
        info.hostName = QStringLiteral("Desk & Den");
        const QString uri = link::pairingUri(info);
        QVERIFY(uri.startsWith(QStringLiteral("remora-link://pair?")));
        const auto back = link::parsePairingUri(uri);
        QVERIFY(back);
        QCOMPARE(back->addresses, info.addresses);
        QCOMPARE(back->fingerprint, info.fingerprint);
        QCOMPARE(back->token, info.token);
        QCOMPARE(back->hostName, info.hostName);
        QVERIFY(!link::parsePairingUri(QStringLiteral("https://pair?h=x&fp=aa&t=1")));
        QVERIFY(!link::parsePairingUri(QStringLiteral("remora-link://pair?h=x:1&fp=short&t=1")));
    }

    void fingerprints() {
        QCOMPARE(link::fingerprintOf("abc"),
                 QStringLiteral("ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad"));
    }

    // A phone's session request on an Android source gets the codec and encoder the computer
    // chose for that profile, unless it named an encoder; every other connection passes as it came.
    void amendsSessionRequest() {
        auto request = [](quint8 role, quint8 kind, const QByteArray &opts) {
            QByteArray b;
            b.append(char(role));
            b.append(char(kind));
            b.append(char(opts.size() >> 8));
            b.append(char(opts.size() & 0xff));
            return b + opts;
        };
        QStringList asked;
        const link::VideoChooser choose = [&](const QString &codec) {
            asked << codec;
            return std::optional(link::SessionVideo{QStringLiteral("h264"),
                                                    QStringLiteral("c2.android.avc.encoder")});
        };
        // What SessionActivity sends: new-display, its size and app, and h265 when it can decode it.
        const QByteArray phone = request(0, 3, "new_display=1080x2340/420\nstart_app=org.x\n"
                                               "close_on_app_exit=true\nvideo_codec=h265\n");
        const QByteArray want = request(0, 3, "new_display=1080x2340/420\nstart_app=org.x\n"
                                              "close_on_app_exit=true\nvideo_codec=h264\n"
                                              "video_encoder=c2.android.avc.encoder\n");
        // Undecided at every shorter length, then amended, with what followed it kept.
        for (qsizetype n = 0; n < phone.size(); ++n)
            QVERIFY2(!link::amendSessionRequest(phone.left(n), choose), qPrintable(QString::number(n)));
        QCOMPARE(link::amendSessionRequest(phone + "next", choose), want + "next");
        QCOMPARE(asked.value(0), QStringLiteral("h265"));
        // No video_codec: the agent's default, h264, is what was asked.
        asked.clear();
        QVERIFY(link::amendSessionRequest(request(0, 1, "max_size=1920\n"), choose));
        QCOMPARE(asked, QStringList{QStringLiteral("h264")});

        const QByteArray pinned = request(0, 3, "video_codec=h265\nvideo_encoder=c2.x\n");
        QCOMPARE(link::amendSessionRequest(pinned, choose), pinned);
        // An empty video_encoder names no encoder to the agent: it is amended like no option,
        // the appended pin winning under the agent's last-wins options.
        asked.clear();
        QCOMPARE(link::amendSessionRequest(request(0, 3, "video_codec=h265\nvideo_encoder=\n"), choose),
                 request(0, 3, "video_encoder=\nvideo_codec=h264\nvideo_encoder=c2.android.avc.encoder\n"));
        QCOMPARE(asked, QStringList{QStringLiteral("h265")});
        // Last wins there too: a name the client cleared again is no choice, one it set last is.
        asked.clear();
        QVERIFY(link::amendSessionRequest(
                    request(0, 3, "video_encoder=c2.x\nvideo_encoder=\n"), choose)
                    ->endsWith("video_codec=h264\nvideo_encoder=c2.android.avc.encoder\n"));
        QCOMPARE(asked, QStringList{QStringLiteral("h264")});
        const QByteArray repinned = request(0, 3, "video_encoder=\nvideo_encoder=c2.x\n");
        QCOMPARE(link::amendSessionRequest(repinned, choose), repinned);
        const QByteArray listApps = request(0, 4, "");
        QCOMPARE(link::amendSessionRequest(listApps, choose), listApps);
        QCOMPARE(link::amendSessionRequest(QByteArray("\x01\x00\x00\x00\x07", 5), choose),
                 QByteArray("\x01\x00\x00\x00\x07", 5));  // a video attach
        const link::VideoChooser none = [](const QString &) { return std::optional<link::SessionVideo>(); };
        QCOMPARE(link::amendSessionRequest(phone, none), phone);
        QCOMPARE(link::amendSessionRequest(phone, {}), phone);

        // Options that would amend past what the u16 length can say pass as they came, with what
        // followed them: a wrapped length would hand the agent a corrupt request.
        const QByteArray codec = "video_codec=h265\n";
        const QByteArray chosen = "video_codec=h264\nvideo_encoder=c2.android.avc.encoder\n";
        auto padLine = [&](qsizetype optsSize) {  // the pad= line that makes codec + it optsSize
            return "pad=" + QByteArray(optsSize - codec.size() - 5, 'x') + '\n';
        };
        const QByteArray full = codec + padLine(0xffff);
        QCOMPARE(full.size(), qsizetype(0xffff));
        const QByteArray fullRequest = request(0, 3, full);
        QCOMPARE(fullRequest.size(), qsizetype(4 + 0xffff));
        QCOMPARE(fullRequest.mid(2, 2), QByteArray("\xff\xff", 2));
        QCOMPARE(link::amendSessionRequest(fullRequest + "next", choose), fullRequest + "next");
        // The guard is `> 0xffff`: options amending to exactly 0xffff bytes are still amended, and
        // one byte more is not.
        const qsizetype grows = chosen.size() - codec.size();
        const QByteArray edge = codec + padLine(0xffff - grows);
        const QByteArray edgeWant = request(0, 3, padLine(0xffff - grows) + chosen);
        QCOMPARE(edgeWant.mid(2, 2), QByteArray("\xff\xff", 2));
        QCOMPARE(link::amendSessionRequest(request(0, 3, edge) + "next", choose), edgeWant + "next");
        const QByteArray over = request(0, 3, codec + padLine(0xffff - grows + 1));
        QCOMPARE(link::amendSessionRequest(over + "next", choose), over + "next");
        // A small pad is still amended.
        QCOMPARE(link::amendSessionRequest(request(0, 3, codec + padLine(64)) + "next", choose),
                 request(0, 3, padLine(64) + chosen) + "next");

        QVERIFY(link::isV3Hello(QByteArray("RMRA\x00\x03\x00\x00", 8)));
        QVERIFY(!link::isV3Hello(QByteArray("RMRA\x00\x04\x00\x00", 8)));
        QVERIFY(!link::isV3Hello(QByteArray("GET / HT", 8)));
        QVERIFY(!link::isV3Hello(QByteArray("RMRA\x00\x03", 6)));
    }

    // A display the encoder cannot take whole is made smaller with its density, so the app lays
    // out the same and nothing is cut off (remora-zdpt): in the request, and in every RESIZE.
    void fitsDisplayToEncoder() {
        using link::DisplaySize;
        QCOMPARE(link::fitDisplay({1080, 2404, 390}, 2048), (DisplaySize{920, 2048, 332}));
        QCOMPARE(link::fitDisplay({2404, 1080, 390}, 2048), (DisplaySize{2048, 920, 332}));
        QCOMPARE(link::fitDisplay({1080, 1920, 420}, 2048), (DisplaySize{1080, 1920, 420}));
        QCOMPARE(link::fitDisplay({1080, 2404, 0}, 2048), (DisplaySize{920, 2048, 0}));
        QCOMPARE(link::fitDisplay({1080, 2404, 390}, 0), (DisplaySize{1080, 2404, 390}));

        const link::VideoChooser soft = [](const QString &) {
            return std::optional(link::SessionVideo{QStringLiteral("h264"),
                                                    QStringLiteral("c2.android.avc.encoder"), 2048});
        };
        auto request = [](const QByteArray &opts) {
            QByteArray b("\x00\x03", 2);
            b.append(char(opts.size() >> 8));
            b.append(char(opts.size() & 0xff));
            return b + opts;
        };
        const auto out = link::amendSessionRequest(
            request("new_display=1080x2404/390\nstart_app=org.x\nvideo_codec=h265\n"), soft);
        QVERIFY(out);
        QVERIFY2(out->contains("new_display=920x2048/332\n"), out->constData());
        QVERIFY(out->contains("video_encoder=c2.android.avc.encoder\n"));
        // An empty new_display follows the main display: nothing to size.
        QVERIFY(link::amendSessionRequest(request("new_display=\n"), soft)->contains("new_display=\n"));
        // No density asked, none added; one that fits stays as asked.
        const auto noDensity = link::amendSessionRequest(request("new_display=1080x2404\n"), soft);
        QVERIFY(noDensity);
        QVERIFY2(noDensity->contains("new_display=920x2048\n"), noDensity->constData());
        const auto fits = link::amendSessionRequest(request("new_display=1080x1920/420\n"), soft);
        QVERIFY(fits);
        QVERIFY2(fits->contains("new_display=1080x1920/420\n"), fits->constData());

        // RESIZE: u32 size, 0x08, u16 width, u16 height[, u16 dpi]; the others pass.
        const QByteArray resize = QByteArray::fromHex("0000000708" "0438" "0964" "0186");
        QCOMPARE(link::fitResizeRecord(resize, 2048),
                 QByteArray::fromHex("0000000708" "0398" "0800" "014c"));
        const QByteArray noDpi = QByteArray::fromHex("0000000508" "0964" "0438");
        QCOMPARE(link::fitResizeRecord(noDpi, 2048), QByteArray::fromHex("0000000508" "0800" "0398"));
        QCOMPARE(link::fitResizeRecord(resize, 0), resize);
        const QByteArray key = QByteArray::fromHex("0000000e01" "00" "00000020" "00000000" "00000000");
        QCOMPARE(link::fitResizeRecord(key, 2048), key);
        // One that fits passes byte for byte, a density of 0 stays 0, bytes after it are kept,
        // and a RESIZE too short for a size passes.
        const auto fromHex = &QByteArray::fromHex;
        const QByteArray fitting = fromHex("0000000708" "0438" "0780" "01a4");
        QCOMPARE(link::fitResizeRecord(fitting, 2048), fitting);
        QCOMPARE(link::fitResizeRecord(fromHex("0000000708" "0438" "0964" "0000"), 2048),
                 fromHex("0000000708" "0398" "0800" "0000"));
        QCOMPARE(link::fitResizeRecord(fromHex("0000000908" "0438" "0964" "0186" "abcd"), 2048),
                 fromHex("0000000908" "0398" "0800" "014c" "abcd"));
        const QByteArray tooShort = fromHex("0000000308" "0438");
        QCOMPARE(link::fitResizeRecord(tooShort, 2048), tooShort);
    }

    // The same, between sockets: the hello reaches the agent before the request is complete (the
    // phone waits for the agent's answer to it), the request arrives amended, and afterwards bytes
    // pass both ways untouched.
    void splicesAmendedRequest() {
        QTemporaryDir dir;
        QLocalServer agentServer, phoneServer;
        QVERIFY(agentServer.listen(dir.filePath(QStringLiteral("agent"))));
        QVERIFY(phoneServer.listen(dir.filePath(QStringLiteral("phone"))));
        QByteArray atAgent;
        QLocalSocket *agentEnd = nullptr;
        connect(&agentServer, &QLocalServer::newConnection, this, [&] {
            agentEnd = agentServer.nextPendingConnection();
            connect(agentEnd, &QLocalSocket::readyRead, agentEnd, [&] {
                atAgent += agentEnd->readAll();
                if (atAgent.size() == 8) agentEnd->write(QByteArray("RMRA\x00\x03\x00\x00", 8));
            });
        });
        QLocalSocket toAgent, phone;
        toAgent.connectToServer(agentServer.fullServerName());
        phone.connectToServer(phoneServer.fullServerName());
        QVERIFY(toAgent.waitForConnected(2000) && phone.waitForConnected(2000));
        QTRY_VERIFY(phoneServer.hasPendingConnections());
        QLocalSocket *linkSide = phoneServer.nextPendingConnection();
        QObject owner;
        link::spliceAmendingRequest(linkSide, &toAgent, &owner, QByteArray("RMRA", 4),
                                    [](const QString &) {
                                        return std::optional(link::SessionVideo{
                                            QStringLiteral("h264"), QStringLiteral("enc")});
                                    });
        phone.write(QByteArray("\x00\x03\x00\x00", 4));  // the rest of the hello
        QByteArray atPhone;
        QTRY_COMPARE((atPhone += phone.readAll()), QByteArray("RMRA\x00\x03\x00\x00", 8));
        phone.write(QByteArray("\x00\x03\x00\x11", 4));  // control, new-display, 17 bytes of options
        phone.write("video_codec=");
        phone.flush();
        QTest::qWait(100);
        QCOMPARE(atAgent.size(), 8);  // held: the request is not complete
        phone.write("h265\n" "after");
        QTRY_COMPARE(atAgent, QByteArray("RMRA\x00\x03\x00\x00", 8) +
                                  QByteArray("\x00\x03\x00\x23", 4) +
                                  "video_codec=h264\nvideo_encoder=enc\nafter");
        agentEnd->write("reply");
        atPhone.clear();
        QTRY_COMPARE((atPhone += phone.readAll()), QByteArray("reply"));
        phone.write("more");
        QTRY_VERIFY(atAgent.endsWith("aftermore"));
    }

    // With an encoder that has a longest side, the control records after the request are fitted
    // too: a RESIZE split across reads is held until whole and arrives fitted, other records pass
    // as they are, and once a size is not a control record's everything after it passes untouched.
    void splicesFittedResizes() {
        QTemporaryDir dir;
        QLocalServer agentServer, phoneServer;
        QVERIFY(agentServer.listen(dir.filePath(QStringLiteral("agent"))));
        QVERIFY(phoneServer.listen(dir.filePath(QStringLiteral("phone"))));
        QByteArray atAgent;
        QLocalSocket *agentEnd = nullptr;
        connect(&agentServer, &QLocalServer::newConnection, this, [&] {
            agentEnd = agentServer.nextPendingConnection();
            connect(agentEnd, &QLocalSocket::readyRead, agentEnd, [&] {
                atAgent += agentEnd->readAll();
                if (atAgent.size() == 8) agentEnd->write(QByteArray("RMRA\x00\x03\x00\x00", 8));
            });
        });
        QLocalSocket toAgent, phone;
        toAgent.connectToServer(agentServer.fullServerName());
        phone.connectToServer(phoneServer.fullServerName());
        QVERIFY(toAgent.waitForConnected(2000) && phone.waitForConnected(2000));
        QTRY_VERIFY(phoneServer.hasPendingConnections());
        QLocalSocket *linkSide = phoneServer.nextPendingConnection();
        QObject owner;
        link::spliceAmendingRequest(linkSide, &toAgent, &owner, QByteArray("RMRA", 4),
                                    [](const QString &) {
                                        return std::optional(link::SessionVideo{
                                            QStringLiteral("h264"), QStringLiteral("enc"), 2048});
                                    });
        phone.write(QByteArray("\x00\x03\x00\x00", 4));  // the rest of the hello
        QByteArray atPhone;
        QTRY_COMPARE((atPhone += phone.readAll()), QByteArray("RMRA\x00\x03\x00\x00", 8));
        const QByteArray hello("RMRA\x00\x03\x00\x00", 8);
        // control, new-display, 26 bytes of options
        phone.write(QByteArray("\x00\x03\x00\x1a", 4) + "new_display=1080x2404/390\n");
        const QByteArray amended = hello + QByteArray("\x00\x03\x00\x3c", 4) +
                                   "new_display=920x2048/332\nvideo_codec=h264\nvideo_encoder=enc\n";
        QTRY_COMPARE(atAgent, amended);

        // A RESIZE in two writes, split inside its body: nothing of it passes until it is whole.
        const QByteArray resize = QByteArray::fromHex("0000000708" "0438" "0964" "0186");
        phone.write(resize.left(7));
        phone.flush();
        QTest::qWait(100);
        QCOMPARE(atAgent, amended);
        phone.write(resize.mid(7));
        const QByteArray fitted = QByteArray::fromHex("0000000708" "0398" "0800" "014c");
        QTRY_COMPARE(atAgent, amended + fitted);

        // A key record is not ours to change.
        const QByteArray key = QByteArray::fromHex("0000000e01" "00" "00000020" "00000000" "00000000");
        phone.write(key);
        QTRY_COMPARE(atAgent, amended + fitted + key);

        // A size of 0 is no control record: it and everything after it pass as they came, a
        // RESIZE-shaped tail included.
        const QByteArray untouched = QByteArray::fromHex("00000000" "ff" "0000000708" "0438" "0964" "0186");
        phone.write(untouched);
        QTRY_COMPARE(atAgent, amended + fitted + key + untouched);
    }

    // What a pairing link offers a phone: addresses it can route to, with no zone.
    void pairingAddresses() {
        QCOMPARE(link::pairingAddress(QHostAddress(QStringLiteral("192.168.0.10")), 27200),
                 QStringLiteral("192.168.0.10:27200"));
        QCOMPARE(link::pairingAddress(QHostAddress(QStringLiteral("2001:db8::1")), 27200),
                 QStringLiteral("[2001:db8::1]:27200"));
        QHostAddress ula(QStringLiteral("fd00::1"));
        ula.setScopeId(QStringLiteral("loopback_0"));
        QCOMPARE(link::pairingAddress(ula, 27200), QStringLiteral("[fd00::1]:27200"));
        // What Windows reported in a QEMU guest: slirp's site-local address, zoned to loopback.
        QHostAddress siteLocal(QStringLiteral("fec0::f356:4b0d:563:fd40"));
        siteLocal.setScopeId(QStringLiteral("loopback_0"));
        QVERIFY(link::pairingAddress(siteLocal, 27200).isEmpty());
        QVERIFY(link::pairingAddress(QHostAddress(QStringLiteral("fe80::1%eth0")), 27200).isEmpty());
        QVERIFY(link::pairingAddress(QHostAddress::LocalHost, 27200).isEmpty());
        QVERIFY(link::pairingAddress(QHostAddress::LocalHostIPv6, 27200).isEmpty());
    }

    // This computer's agent, reached by the link: started when it is not answering and there is
    // a way to, so one that exited is back for the phone's next request, and left alone otherwise.
    void connectsHostAgent() {
        const QString name =
            QStringLiteral("remora-test-host-agent-%1").arg(QCoreApplication::applicationPid());
        QLocalServer::removeServer(name);
        QLocalSocket none;
        QVERIFY(!link::connectHostAgent(&none, name, {}));

        QLocalServer agent;
        int starts = 0;
        QLocalSocket started;
        QVERIFY(link::connectHostAgent(&started, name, [&] {
            ++starts;
            agent.listen(name);
        }));
        QCOMPARE(starts, 1);
        QVERIFY(agent.isListening());

        QLocalSocket answering;
        QVERIFY(link::connectHostAgent(&answering, name, [&] { ++starts; }));
        QCOMPARE(starts, 1);
    }

    // The identity a phone pins, made in process: a P-256 key Qt reads as EC, the certificate
    // for it, self-signed under the name it was given, cut to the 64 characters X.520 allows.
    void identity() {
        QString why;
        const auto id = link::makeIdentity(QStringLiteral("Remora link on desk"), 3650, &why);
        QVERIFY2(id, qPrintable(why));
        QVERIFY(id->keyPem.startsWith("-----BEGIN PRIVATE KEY-----"));
        const QSslCertificate cert(id->certPem);
        QVERIFY(!cert.isNull());
        QCOMPARE(cert.subjectInfo(QSslCertificate::CommonName).value(0),
                 QStringLiteral("Remora link on desk"));
        QCOMPARE(cert.issuerInfo(QSslCertificate::CommonName), cert.subjectInfo(QSslCertificate::CommonName));
        QVERIFY(cert.expiryDate() > QDateTime::currentDateTimeUtc().addDays(3649));
        // That the key is the certificate's is what serverEndToEnd's handshakes prove, both ways.
        if (QSslSocket::supportsSsl()) {
            QVERIFY(!QSslKey(id->keyPem, QSsl::Ec).isNull());
            QCOMPARE(cert.publicKey().algorithm(), QSsl::Ec);
        }
        const auto other = link::makeIdentity(QStringLiteral("Remora link on desk"), 1, &why);
        QVERIFY(other && other->keyPem != id->keyPem);
        QVERIFY(QSslCertificate(other->certPem).serialNumber() != cert.serialNumber());

        const auto longName = link::makeIdentity(QString(100, QLatin1Char('n')), 1, &why);
        QVERIFY2(longName, qPrintable(why));
        QCOMPARE(QSslCertificate(longName->certPem).subjectInfo(QSslCertificate::CommonName).value(0),
                 QString(64, QLatin1Char('n')));

        // What the server makes on first use, and keeps.
        QVERIFY2(link::ensureHostIdentity(&why), qPrintable(why));
        const QString fp = link::hostFingerprint(&why);
        QCOMPARE(fp.size(), 64);
        QVERIFY(link::ensureHostIdentity(&why));
        QCOMPARE(link::hostFingerprint(&why), fp);
    }

    // The pairing code Remora draws for a pairing link, module for module. The fixture is also
    // what phone/test decodes with the phone app's own decoder, so the two ends are pinned to the
    // same code: a change of encoder or level that the phone could not read fails one of them.
    void pairingQrCode() {
        QFile f(sourcePath(QStringLiteral("tests/fixtures/link-qr.txt")));
        QVERIFY2(f.open(QIODevice::ReadOnly | QIODevice::Text), qPrintable(f.fileName()));
        const QStringList lines = QString::fromUtf8(f.readAll()).split(QLatin1Char('\n'), Qt::SkipEmptyParts);
        QVERIFY(lines.size() > 21 && lines[0].startsWith(QLatin1String("text: ")));

        link::PairingInfo info;
        info.addresses = {QStringLiteral("192.168.0.10:27200"), QStringLiteral("[fd00::1]:27200")};
        info.fingerprint = link::fingerprintOf("remora");
        info.token = QStringLiteral("0123456789abcdef0123456789abcdef");
        info.hostName = QStringLiteral("desk");
        const QString uri = link::pairingUri(info);
        QCOMPARE(lines[0].mid(6), uri);

        const QList<QList<bool>> modules = qr::encode(uri.toUtf8());
        QStringList drawn;
        for (const auto &row : modules) {
            QString r;
            for (bool dark : row) r += dark ? QLatin1Char('#') : QLatin1Char('.');
            drawn << r;
        }
        QCOMPARE(drawn, lines.mid(1));
        QVERIFY(qr::encode(QByteArray(3000, 'x')).isEmpty());  // past version 40 at level M
    }

    // Two module rows a line, a light module lit, inside the quiet zone, white on black forced.
    void qrTerminalArt() {
        const QList<QList<bool>> modules{{true, false}, {false, true}};
        const QString art = qr::terminalArt(modules, 1);
        const QStringList lines = art.split(QLatin1Char('\n'), Qt::SkipEmptyParts);
        QCOMPARE(lines.size(), 2);
        const QString on = QStringLiteral("\x1b[40;37m"), off = QStringLiteral("\x1b[0m");
        // Rows 0 (margin) and 1 (dark, light) then rows 2 (light, dark) and 3 (margin).
        const QChar full(0x2588), upper(0x2580), lower(0x2584);
        QCOMPARE(lines[0], on + full + upper + full + full + off);
        QCOMPARE(lines[1], on + full + full + lower + full + off);
    }

    // The whole link in one process: real TLS, a phone certificate, and a stand-in agent behind
    // the "computer" source that echoes what reaches it. Pins what a phone sees before and after
    // pairing, that a pairing code works once, and that a connected connection is the source's.
    void serverEndToEnd() {
        if (!QSslSocket::supportsSsl()) QSKIP("no TLS backend");
        QTemporaryDir dir;
        QString why;
        const auto phone = link::makeIdentity(QStringLiteral("test phone"), 1, &why);
        QVERIFY2(phone, qPrintable(why));

        QLocalServer agent;
        const QString agentPath = dir.filePath(QStringLiteral("agent.sock"));
        QVERIFY(agent.listen(agentPath));
        connect(&agent, &QLocalServer::newConnection, this, [&agent] {
            QLocalSocket *s = agent.nextPendingConnection();
            connect(s, &QLocalSocket::readyRead, s, [s] { s->write("ECHO:" + s->readAll()); });
        });

        link::SourceProvider sources;
        sources.hostAgentSocket = agentPath;
        sources.list = [] {
            return QList<link::Source>{{link::kComputerSourceId, QStringLiteral("desk"),
                                        QStringLiteral("computer")}};
        };
        sources.adbTarget = [](const QString &, QString *e) {
            *e = QStringLiteral("no devices in a test");
            return QString();
        };
        link::LinkServer server(sources);
        QVERIFY2(server.listen(0, &why), qPrintable(why));
        // The suites run offline (no address but loopback), and the phone below dials 127.0.0.1.
        const auto uri = link::beginPairing(
            server.port(), &why, {QStringLiteral("127.0.0.1:%1").arg(server.port())});
        QVERIFY2(uri, qPrintable(why));
        const auto info = link::parsePairingUri(*uri);
        QVERIFY(info);

        const QSslCertificate phoneCert(phone->certPem);
        const QSslKey phoneKey(phone->keyPem, QSsl::Ec);
        QVERIFY(!phoneCert.isNull() && !phoneKey.isNull());
        // One request on its own connection, as a phone makes them; the reply, and whatever the
        // connection carries after it.
        auto ask = [&](const QByteArray &request, const QByteArray &after = {}) {
            QSslSocket phone;
            phone.setLocalCertificate(phoneCert);
            phone.setPrivateKey(phoneKey);
            phone.setPeerVerifyMode(QSslSocket::VerifyNone);  // pinned below instead
            phone.connectToHostEncrypted(QStringLiteral("127.0.0.1"), server.port());
            [&] { QTRY_VERIFY(phone.isEncrypted()); }();
            [&] { QCOMPARE(link::fingerprintOf(phone.peerCertificate().toDer()), info->fingerprint); }();
            phone.write(request + after);
            QByteArray buf;
            std::optional<link::Reply> reply;
            int consumed = 0;
            [&] {
                QTRY_VERIFY((buf += phone.readAll(), reply = link::parseReply(buf, &consumed)).has_value());
            }();
            if (!after.isEmpty())
                [&] { QTRY_VERIFY((buf += phone.readAll()).size() >= consumed + 5 + after.size()); }();
            return std::make_pair(*reply, buf.mid(consumed));
        };

        auto [unpaired, _1] = ask(link::sourcesRequest());
        QVERIFY(!unpaired.ok);
        QVERIFY(unpaired.payload.contains("not paired"));
        auto [paired, _2] = ask(link::pairRequest(info->token, QStringLiteral("Test phone")));
        QVERIFY2(paired.ok, paired.payload.constData());
        QCOMPARE(paired.payload, QByteArray("Test phone"));
        auto [again, _3] = ask(link::pairRequest(info->token, QStringLiteral("Test phone")));
        QVERIFY(!again.ok);
        auto [list, _4] = ask(link::sourcesRequest());
        QVERIFY(list.ok);
        QCOMPARE(link::parseSourcesJson(list.payload).value(0).id, link::kComputerSourceId);
        // Connected, and the hello sent behind the request reaches the agent untouched.
        auto [connected, carried] = ask(link::connectRequest(link::kComputerSourceId), "RMRA-hello");
        QVERIFY(connected.ok);
        QCOMPARE(carried, QByteArray("ECHO:RMRA-hello"));
        auto [unknown, _5] = ask(link::connectRequest(QStringLiteral("android:nope")));
        QVERIFY(!unknown.ok);
        QCOMPARE(link::pairedDevices().size(), 1);
        QVERIFY(link::forgetDevice(QStringLiteral("Test phone")));
    }

    void devices() {
        const QList<link::Device> d{{QStringLiteral("Pixel"), QString(64, QLatin1Char('b')), 1700000000000}};
        QCOMPARE(link::parseDevicesJson(link::devicesJson(d)), d);
        QVERIFY(link::parseDevicesJson(R"([{"name":"x","fingerprint":"short"}])").isEmpty());
    }
};

QTEST_GUILESS_MAIN(TestLink)
#include "test_link.moc"
