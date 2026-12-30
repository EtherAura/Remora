#include <QtTest>

#include "TestPlatform.h"
#include "core/Backend.h"
#include "core/Builders.h"
#include "core/Config.h"
#include "core/Resolved.h"
#include "core/Resolver.h"
#include <QDeadlineTimer>
#include <QDir>
#include <QDirIterator>
#include <QFile>
#include <QStandardPaths>
#include <QProcess>
#include <QProcessEnvironment>
#include <QRegularExpression>
#include <QScopeGuard>
#include <QTemporaryDir>
#include <QtEndian>
#include "core/Features.h"
#include "core/Gating.h"
#include "core/Guest.h"
#include "core/ImageBuild.h"
#include "core/ImageLineage.h"
#include "core/ManagedHost.h"
#include "core/SourcePatches.h"
#include "core/StartMenu.h"

using namespace remora;

// A fake vendor tree for the patch fingerprints: vendor-relative path → content, honouring
// readVendorPath's contract (a directory yields every file under it, sorted; a miss yields nothing).
// QMap iterates in key order, which is the sort.
struct FakeVendor {
    QMap<QString, QByteArray> files;
    QList<QPair<QString, QByteArray>> operator()(const QString &rel) const {
        QList<QPair<QString, QByteArray>> out;
        for (auto it = files.cbegin(); it != files.cend(); ++it)
            if (it.key() == rel || it.key().startsWith(rel + QLatin1Char('/')))
                out << qMakePair(it.key(), it.value());
        return out;
    }
};

// Names Remora does not describe itself by. Spelled from parts so that this file — which the
// source-tree guard scans along with everything else — does not carry them itself.
static const QStringList &forbiddenNames() {
    static const QStringList names{QStringLiteral("red") + QStringLiteral("roid"),
                                   QStringLiteral("way") + QStringLiteral("droid"),
                                   QStringLiteral("scr") + QStringLiteral("cpy")};
    return names;
}

// The mark file a guarded command tests, or empty when the command carries no guard.
static QString guardOf(const QString &cmd) {
    static const QRegularExpression re(QStringLiteral("^\\[ -f (\\S+) \\] \\|\\| \\{ "));
    const QRegularExpressionMatch m = re.match(cmd);
    return m.hasMatch() ? m.captured(1) : QString();
}

// A concrete bare ResolvedConfig with literal paths (deterministic on any machine).
static ResolvedConfig bareCfg() {
    ResolvedConfig r;
    r.backend = Backend::Bare;
    r.imageTag = "remora23:x86_64-gapps";
    r.containerName = "remora-bm";
    r.dataDir = "/home/user/.remora-bm-data";
    r.width = 3760;
    r.height = 1992;
    r.dpi = 320;
    r.useMemfd = true;
    r.gpuMode = GpuMode::Guest;
    r.hostAdbPort = 5555;
    r.containerAdbPort = 5556;
    r.mouseBind = "bhsn:++++";
    r.hwDecode = true;  // what the resolver bakes — client-side GPU decode has no off switch in the UI
    r.videoBitRate = "30M";
    r.maxSize = 0;
    r.target = "localhost:5555";
    return r;
}

// A macvlan, host-GPU deployment on an ssh docker host — the shape the old vm profile had,
// which several argv vectors below are written against.
static ResolvedConfig macvlanCfg() {
    ResolvedConfig r = bareCfg();
    r.backend = Backend::Remote;
    r.imageTag = "remora23:x86_64-gapps-wv";
    r.containerName = "remora-lineage";
    r.dataDir = "/home/user/remora-lineage-data";
    r.rezmodsDir = QString("/home/user/rezmods");
    r.gpuMode = GpuMode::Host;
    r.networkMode = "macvlan";
    r.dockerNetwork = QString("lan");
    r.macvlanIp = QString("192.168.0.77");
    r.containerAdbPort = 5555;
    r.target = "192.168.0.77:5555";
    return r;
}

class TestBuilders : public QObject {
    Q_OBJECT

    static QByteArray iconPng() {
        // A solid black 192 × 192 grayscale PNG with one bit per pixel.
        return QByteArray::fromHex(
            "89504e470d0a1a0a0000000d49484452000000c0000000c001000000007aa751"
            "aa0000001c49444154789cedc13101000000c2a0f54f6d0d0fa000000000e0d7"
            "0012c00001d2c1acbe0000000049454e44ae426082");
    }

    static QByteArray pngWithDimensions(quint32 width, quint32 height) {
        // Change only the dimensions to exercise the ICO directory fields.
        QByteArray png = iconPng();
        qToBigEndian(width, png.data() + 16);
        qToBigEndian(height, png.data() + 20);
        return png;
    }

private slots:
    void sourceBuildHintQuotesCheckout_data() {
        QTest::addColumn<QString>("sourceTree");
        QTest::addColumn<QString>("expectedOperand");

        QTest::newRow("spaces")
            << QStringLiteral("/checkout/source tree") << QStringLiteral("'/checkout/source tree'");
        QTest::newRow("apostrophe")
            << QStringLiteral("/checkout/tree's") << QStringLiteral("'/checkout/tree'\\''s'");
        QTest::newRow("dollar")
            << QStringLiteral("/checkout/$HOME") << QStringLiteral("'/checkout/$HOME'");
        QTest::newRow("newline")
            << QStringLiteral("/checkout/source\ntree") << QStringLiteral("'/checkout/source\ntree'");
        QTest::newRow("omitted") << QString() << QStringLiteral("<source dir>");
    }

    void sourceBuildHintQuotesCheckout() {
        QFETCH(QString, sourceTree);
        QFETCH(QString, expectedOperand);

        const ImageRecipe aosp = buildRecipe({"microg"}, 17, {}, sourceTree, QStringLiteral("aosp"));
        QVERIFY(aosp.needsSourceBuild);
        QCOMPARE(aosp.sourceBuildHint.section(QLatin1String(": cd "), 1)
                     .section(QLatin1String(" && source build/envsetup.sh"), 0, 0),
                 expectedOperand);

        const ImageRecipe lineage =
            buildRecipe({"microg"}, 17, {}, sourceTree, QStringLiteral("lineage"));
        QVERIFY(lineage.needsSourceBuild);
        QCOMPARE(lineage.sourceBuildHint.section(QLatin1String(": cd "), 1)
                     .section(QLatin1String(" && ./do-build.sh"), 0, 0),
                 expectedOperand);
    }

    void overlayImageTag_data() {
        QTest::addColumn<QString>("base");
        QTest::addColumn<QString>("outputTag");
        QTest::addColumn<QString>("expectedTag");

        QTest::newRow("tagged-registry-port")
            << QStringLiteral("registry.example:5000/team/base:a17") << QString()
            << QStringLiteral("registry.example:5000/team/base:custom");
        QTest::newRow("tagged-local")
            << QStringLiteral("remora-local:a17") << QStringLiteral("")
            << QStringLiteral("remora-local:custom");
        QTest::newRow("untagged-registry-port")
            << QStringLiteral("registry.example:5000/team/base") << QString()
            << QStringLiteral("registry.example:5000/team/base:custom");
        QTest::newRow("untagged-local")
            << QStringLiteral("remora-local") << QString() << QStringLiteral("remora-local:custom");
        QTest::newRow("explicit-output-tag")
            << QStringLiteral("registry.example:5000/team/base:a17")
            << QStringLiteral("registry.example:5000/team/overlay:custom-a17")
            << QStringLiteral("registry.example:5000/team/overlay:custom-a17");

        const QString digest = QStringLiteral("@sha256:") + QString(64, QLatin1Char('a'));
        QTest::newRow("digest")
            << (QStringLiteral("team/base") + digest) << QString()
            << QStringLiteral("team/base:custom");
        QTest::newRow("tagged-registry-port-with-digest")
            << (QStringLiteral("registry.example:5000/team/base:a17") + digest) << QString()
            << QStringLiteral("registry.example:5000/team/base:custom");
        QTest::newRow("untagged-registry-port-with-digest")
            << (QStringLiteral("registry.example:5000/team/base") + digest) << QString()
            << QStringLiteral("registry.example:5000/team/base:custom");
        QTest::newRow("digest-with-explicit-output-tag")
            << (QStringLiteral("team/base") + digest)
            << QStringLiteral("registry.example:5000/team/overlay:Custom-A17")
            << QStringLiteral("registry.example:5000/team/overlay:Custom-A17");
    }

    void overlayImageTag() {
        QFETCH(QString, base);
        QFETCH(QString, outputTag);
        QFETCH(QString, expectedTag);

        const ImageRecipe recipe = buildRecipe({"magisk_root"}, 17, outputTag, {}, {}, base);
        QVERIFY(recipe.needsBuild);
        QCOMPARE(recipe.tag, expectedTag);
        QCOMPARE(recipe.baseTag, base);
        QCOMPARE(recipe.dockerfile.section(QLatin1Char('\n'), 0, 0),
                 QStringLiteral("FROM %1").arg(base));
    }

    void addonLayerDockerfileFiltersAndDeduplicatesNames() {
        const QString arm = QStringLiteral("arm_translate");
        const QString root = QStringLiteral("magisk_root");
        const auto dockerfileFor = [](const QStringList &addons) {
            return addonLayerDockerfile(addons, QStringLiteral("remora-local:play-base"), 17,
                                       QStringLiteral("sha256:base"), QStringLiteral("sha256:root"),
                                       QStringLiteral("cafe"));
        };

        const QString canonical = dockerfileFor({arm, root});
        const QString mixed = dockerfileFor({root, QStringLiteral(""), QStringLiteral("gapps"),
                                             arm, root, QStringLiteral("magisk_root_extra"),
                                             QStringLiteral("magisk_root\n")});
        QCOMPARE(mixed, canonical);

        const QStringList lines = mixed.split(QLatin1Char('\n'));
        QCOMPARE(lines.count(QStringLiteral("COPY ndkguest/system/ /system/")), 1);
        QCOMPARE(lines.count(QStringLiteral("COPY magisk/magisk.rc /system/etc/init/magisk.rc")), 1);
        QCOMPARE(lines.filter(QStringLiteral("LABEL org.remora.addons.list=")),
                 QStringList{QStringLiteral("LABEL org.remora.addons.list=\"arm_translate magisk_root\"")});
    }

    // The Alt+D LaunchSpec round-trips any argv byte-for-byte (bd remora-7oih.2): it replaced a
    // shell line, and the whole point is that nothing re-parses an argument on the way. Anything
    // that is not a spec — the shell line a mirror from an older Remora carries, an empty argv,
    // garbage — decodes to nullopt, so the caller can tell the two apart.
    void launchSpecRoundTrips() {
        const LaunchSpec in{{QStringLiteral("C:/Program Files/Remora/remora.exe"),
                             QStringLiteral("mirror"), QStringLiteral("--window-title"),
                             QStringLiteral("it's \"$HOME\" & ü\\n")},
                            {{QStringLiteral("REMORA_IS_DESKTOP"), QStringLiteral("1")}},
                            {QStringLiteral("REMORA_X")}};
        const QString wire = encodeLaunchSpec(in);
        QVERIFY(!wire.contains(QLatin1Char('\n')));  // one line: it rides an env var
        const std::optional<LaunchSpec> out = decodeLaunchSpec(wire);
        QVERIFY(out.has_value());
        QCOMPARE(out->argv, in.argv);
        QCOMPARE(out->set, in.set);
        QCOMPARE(out->unset, in.unset);
        QVERIFY(!decodeLaunchSpec(QStringLiteral("env -u REMORA_IS_DESKTOP 'remora' 'mirror' &")));
        QVERIFY(!decodeLaunchSpec(QStringLiteral("{\"argv\":[]}")));
        QVERIFY(!decodeLaunchSpec(QStringLiteral("{\"argv\":[1,2]}")));
        QVERIFY(!decodeLaunchSpec(QString()));
    }

    void bareDefaultDockerVector() {
        const QStringList expected{
            "docker", "run", "-d", "--privileged", "--name", "remora-bm",
            "-p", "5555:5556", "-v", "/home/user/.remora-bm-data:/data",
            "remora23:x86_64-gapps",
            "androidboot.remora_gpu_mode=guest", "androidboot.use_memfd=true",
            "androidboot.remora_width=3760", "androidboot.remora_height=1992",
            "androidboot.remora_dpi=320"};
        QCOMPARE(buildDockerRunArgv(bareCfg()), expected);
    }

    // The image build pipeline's argv and archive name, pinned whole: swapping the tag and the
    // archive path in the save argv, or sanitising only one of ':' and '/', must fail here.
    void imagePipelineArgvGoldens() {
        QCOMPARE(buildImageBuildArgv(QStringLiteral("remora:a17"), QStringLiteral("/b")),
                 (QStringList{"docker", "build", "-t", "remora:a17", "/b"}));
        QCOMPARE(buildImageSaveArgv(QStringLiteral("remora:a17"), QStringLiteral("/o/x.tar")),
                 (QStringList{"docker", "save", "-o", "/o/x.tar", "remora:a17"}));
        QCOMPARE(imageArchivePath(QStringLiteral("/o"), QStringLiteral("ghcr.io/x/remora:a17")),
                 QStringLiteral("/o/ghcr.io-x-remora-a17.tar"));
    }

    // A folder with a space in it stays ONE argument, and only the tag is sanitised: an argv
    // formatted then split on spaces would hand docker '/My' 'Builds', and sanitising the whole
    // path would write the archive outside the chosen folder.
    void imagePipelineKeepsSpacedFoldersWhole() {
        const QString tag = QStringLiteral("remora:a17");
        const QStringList build = buildImageBuildArgv(tag, QStringLiteral("/My Builds"));
        const QStringList expectedBuild{"docker", "build", "-t", "remora:a17", "/My Builds"};
        QCOMPARE(build.size(), 5);
        QCOMPARE(build, expectedBuild);

        const QString archive = imageArchivePath(QStringLiteral("/My Builds/out"), tag);
        QCOMPARE(archive, QStringLiteral("/My Builds/out/remora-a17.tar"));

        const QStringList save = buildImageSaveArgv(tag, archive);
        const QStringList expectedSave{"docker", "save", "-o", "/My Builds/out/remora-a17.tar",
                                       "remora:a17"};
        QCOMPARE(save.size(), 5);
        QCOMPARE(save, expectedSave);
    }

    // With the host encoder driving the mirror, the mirror reads the stream from a socket and the
    // device-encoder options must NOT be emitted — they would configure a codec2 encoder this
    // session never starts.
    void hostEncodeMirrorTakesTheSocket() {
        ResolvedConfig c = bareCfg();
        c.videoCodec = QStringLiteral("h265");
        c.imageTag = QStringLiteral("remora24:x86_64-gapps-wv-hwc2");
        c.hostEncode = true;
        c.hostEncodeDrivesMirror = true;
        c.hostEncodeVideoSocket = QStringLiteral("/tmp/remora-video-remora-bm.sock");
        auto [env, argv] = buildMirrorArgv(c, QStringLiteral("localhost:5555"), false);
        QVERIFY(argv.contains(QStringLiteral("--external-video-socket=/tmp/remora-video-remora-bm.sock")));
        for (const QString &a : argv) {
            QVERIFY2(!a.startsWith(QStringLiteral("--video-codec")), qPrintable(a));
            QVERIFY2(!a.startsWith(QStringLiteral("--video-encoder")), qPrintable(a));
        }
        QVERIFY(env.isEmpty());
    }

    // mouse_bind reaches the client, which is the whole point of the knob: the UI writes a vector
    // and the mirror runs it. Emitted only when it differs from the client's built-in default, so
    // the argv every other profile produces is unchanged (bd remora-28ix.3.3).
    void mouseBindReachesTheMirror() {
        ResolvedConfig c = bareCfg();
        c.mouseBind = QStringLiteral("shbn:++++");
        QVERIFY(buildMirrorArgv(c, QStringLiteral("localhost:5555"), false)
                    .second.contains(QStringLiteral("--mouse-bind=shbn:++++")));

        // The default is what the client already does — saying it again would only add noise to
        // every argv golden.
        ResolvedConfig d = bareCfg();
        d.mouseBind = QStringLiteral("bhsn:++++");
        for (const QString &a : buildMirrorArgv(d, QStringLiteral("localhost:5555"), false).second)
            QVERIFY2(!a.startsWith(QStringLiteral("--mouse-bind")), qPrintable(a));

        ResolvedConfig e = bareCfg();
        e.mouseBind.clear();
        for (const QString &a : buildMirrorArgv(e, QStringLiteral("localhost:5555"), false).second)
            QVERIFY2(!a.startsWith(QStringLiteral("--mouse-bind")), qPrintable(a));
    }

    // The keyboard half of the Navigation card reaches the client too — key_bind was as inert as
    // mouse_bind was (bd remora-28ix.2.6).
    void keyBindingsReachTheMirror() {
        ResolvedConfig c = bareCfg();
        c.keyBind = QStringLiteral("Escape:b");
        c.shortcutMod = QStringLiteral("lctrl+lalt");
        const auto argv = buildMirrorArgv(c, QStringLiteral("localhost:5555"), false).second;
        QVERIFY(argv.contains(QStringLiteral("--key-bind=Escape:b")));
        QVERIFY(argv.contains(QStringLiteral("--shortcut-mod=lctrl+lalt")));

        // Unset stays unset: an empty shortcut_mod means the default (lalt,lsuper), which the
        // client already runs, so saying it would only add noise to every argv golden.
        ResolvedConfig d = bareCfg();
        d.keyBind.clear();
        d.shortcutMod.clear();
        for (const QString &a : buildMirrorArgv(d, QStringLiteral("localhost:5555"), false).second) {
            QVERIFY2(!a.startsWith(QStringLiteral("--key-bind")), qPrintable(a));
            QVERIFY2(!a.startsWith(QStringLiteral("--shortcut-mod")), qPrintable(a));
        }
    }

    // host_encode alone must NOT change the mirror: without a server that can compose, pointing
    // the mirror at the encoder yields a black window. The device path stays exactly as it was.
    void hostEncodeWithoutComposeLeavesTheMirrorAlone() {
        ResolvedConfig c = bareCfg();
        c.videoCodec = QStringLiteral("h265");
        c.imageTag = QStringLiteral("remora24:x86_64-gapps-wv-hwc2");
        c.hostEncode = true;
        c.hostEncodeDrivesMirror = false;
        auto [env, argv] = buildMirrorArgv(c, QStringLiteral("localhost:5555"), false);
        QVERIFY(!argv.join(QLatin1Char(' ')).contains(QStringLiteral("--external-video-socket")));
        QVERIFY(argv.contains(QStringLiteral("--video-codec=h265")));
        QVERIFY(argv.contains(QStringLiteral("--video-encoder=c2.remora.vaapi.hevc.encoder")));
        // pinned gone-for-good: the v1 purge (bd remora-28ix.5) deleted --server-path entirely
        for (const QString &t : argv) QVERIFY(!t.startsWith(QStringLiteral("--server-path")));
        Q_UNUSED(env);
    }

    // A --new-display window is not the mirror. The host encoder publishes the MAIN display and
    // serves one consumer, so handing that socket to an app/desktop window showed the launcher at
    // the main display's size, unable to reflow, and killed it shortly after (bd remora-0xh).
    void hostEncodeNeverFeedsANewDisplayWindow() {
        ResolvedConfig c = bareCfg();
        c.videoCodec = QStringLiteral("h265");
        c.imageTag = QStringLiteral("remora24:x86_64-gapps-wv-hwc2");
        c.hostEncode = true;
        c.hostEncodeDrivesMirror = true;
        c.hostEncodeVideoSocket = QStringLiteral("/tmp/remora-video-remora-bm.sock");
        c.fullscreenSeparateDisplay = true;
        c.fullscreenDisplay = QStringLiteral("369x800/143");
        c.fullscreenApp = QStringLiteral("com.anthropic.claude");
        auto [env, argv] = buildMirrorArgv(c, QStringLiteral("localhost:5555"), true);
        QVERIFY(!argv.join(QLatin1Char(' ')).contains(QStringLiteral("--external-video-socket")));
        QVERIFY(argv.contains(QStringLiteral("--new-display=369x800/143")));
        QVERIFY(argv.contains(QStringLiteral("--start-app=com.anthropic.claude")));
        // dropping the socket restores the device-encoder options the host path deliberately omits
        QVERIFY(argv.contains(QStringLiteral("--video-codec=h265")));
        QVERIFY(argv.contains(QStringLiteral("--video-encoder=c2.remora.vaapi.hevc.encoder")));
        Q_UNUSED(env);
        // ...and the same profile's MIRROR is untouched
        auto [menv, margv] = buildMirrorArgv(c, QStringLiteral("localhost:5555"), false);
        QVERIFY(margv.contains(
            QStringLiteral("--external-video-socket=/tmp/remora-video-remora-bm.sock")));
        for (const QString &a : margv)
            QVERIFY2(!a.startsWith(QStringLiteral("--video-codec")), qPrintable(a));
    }

    void appWindowUsesSoftwareAvcWhenHostMirrorUsesHevcWithoutVaapi() {
        SKIP_ON_WINDOWS("venus and host encode are bare only, and Windows has no bare");
        RemoraConfig cfg;
        cfg.gpu.mode = GpuMode::Host;
        cfg.gpu.venus = true;
        cfg.mirror.hostEncode = true;
        cfg.mirror.videoCodec = QStringLiteral("h265");
        cfg.mirror.fullscreenSeparateDisplay = true;
        cfg.mirror.fullscreenApp = QStringLiteral("software.sonar.sonar_mobile");
        HostCapabilities caps;
        caps.hostRenderNode = QStringLiteral("/dev/dri/renderD128");
        caps.hostRenderDriver = QStringLiteral("nvidia");
        caps.hostNvidiaRenderNode = caps.hostRenderNode;
        for (const QString &tag : {QStringLiteral("remora24:x86_64-public"),
                                   QStringLiteral("remora-local:private-agent")}) {
            cfg.image.imageTag = tag;
            const auto r = resolve(cfg, Backend::Bare, caps);
            QVERIFY(r.hostEncodeDrivesMirror);
            QVERIFY(r.vaEncodeUnusable);
            const auto app = buildMirrorArgv(r, QStringLiteral("localhost:5555"), true).second;
            QVERIFY(!app.contains(QStringLiteral("--video-codec=h265")));
            QVERIFY(app.contains(QStringLiteral("--video-encoder=c2.android.avc.encoder")));
            QVERIFY(app.filter(QStringLiteral("--external-video-socket=")).isEmpty());
            const auto main = buildMirrorArgv(r, QStringLiteral("localhost:5555"), false).second;
            QVERIFY(!main.filter(QStringLiteral("--external-video-socket=")).isEmpty());
            QVERIFY(main.filter(QStringLiteral("--video-encoder=")).isEmpty());
        }
        // A hybrid Venus profile may name Intel VA explicitly, and app launches
        // can resolve without a fresh host probe. Its app window still needs AVC.
        cfg.gpu.vaDriver = QStringLiteral("iHD");
        const auto hybrid = resolve(cfg, Backend::Bare);
        QVERIFY(hybrid.hostEncodeDrivesMirror);
        QVERIFY(!hybrid.vaEncodeUnusable);
        const auto app = buildMirrorArgv(hybrid, QStringLiteral("localhost:5555"), true).second;
        QVERIFY(!app.contains(QStringLiteral("--video-codec=h265")));
        QVERIFY(app.contains(QStringLiteral("--video-encoder=c2.android.avc.encoder")));
    }

    // The cap is an escape hatch for a GPU that cannot fit the full pipeline, so it must be
    // absent unless asked for — a silently downscaled mirror would be worse than a clear failure.
    void hostEncoderSizeCapIsOptOut() {
        ResolvedConfig c;
        c.hostEncodeFrameSocket = QStringLiteral("/f.sock");
        c.hostEncodeVideoSocket = QStringLiteral("/v.sock");
        c.videoCodec = QStringLiteral("h265");
        QVERIFY(!buildHostEncoderArgv(c).contains(QStringLiteral("--max-size")));
        c.hostEncodeMaxSize = 1280;
        const QStringList a = buildHostEncoderArgv(c);
        QCOMPARE(a.mid(a.indexOf(QStringLiteral("--max-size"))),
                 (QStringList{"--max-size", "1280"}));
    }

    void hostEncoderVector() {
        ResolvedConfig c;
        c.hostEncode = true;
        c.hostEncodeFrameSocket = QStringLiteral("/tmp/remora-frames-remora-bm.sock");
        c.hostEncodeVideoSocket = QStringLiteral("/tmp/remora-video-remora-bm.sock");
        c.videoCodec = QStringLiteral("h265");
        c.videoBitRate = QStringLiteral("30M");
        c.fps = 60;
        const QStringList expected{"remora-frame-encoder",
                                   "--frame-socket", "/tmp/remora-frames-remora-bm.sock",
                                   "--video-socket", "/tmp/remora-video-remora-bm.sock",
                                   "--codec", "hevc",
                                   "--idle-timeout", "600",
                                   "--bit-rate", "30000000",
                                   "--fps", "60"};
        QCOMPARE(buildHostEncoderArgv(c), expected);
    }

    // --fps is passed only for a positive rate: unset, zero and negative all leave the encoder to
    // its own pacing rather than handing ffmpeg a rate it would reject or misread.
    void hostEncoderFpsIsOptional() {
        ResolvedConfig c;
        c.hostEncodeFrameSocket = QStringLiteral("/f.sock");
        c.hostEncodeVideoSocket = QStringLiteral("/v.sock");
        QVERIFY(!c.fps.has_value());
        QVERIFY(!buildHostEncoderArgv(c).contains(QStringLiteral("--fps")));
        c.fps = 0;
        QVERIFY(!buildHostEncoderArgv(c).contains(QStringLiteral("--fps")));
        c.fps = -1;
        QVERIFY(!buildHostEncoderArgv(c).contains(QStringLiteral("--fps")));
        c.fps = 90;
        const QStringList a = buildHostEncoderArgv(c);
        QCOMPARE(a.count(QStringLiteral("--fps")), 1);
        const int i = a.indexOf(QStringLiteral("--fps"));
        QVERIFY(i >= 0);
        QVERIFY(i + 1 < a.size());
        QCOMPARE(a.at(i + 1), QStringLiteral("90"));
    }

    // The encoder must import on the GPU that RENDERED the frames, so the node is always named
    // rather than left to its renderD128 default. That default held only while NVIDIA probed
    // first; a boot that enumerated xe first put it on the Intel GPU, the CUDA derive matched
    // nothing, and NVENC died — reported as a mirror failure with VRAM half free.
    void hostEncoderNamesTheRenderingNode() {
        ResolvedConfig c;
        c.hostEncodeFrameSocket = QStringLiteral("/f.sock");
        c.hostEncodeVideoSocket = QStringLiteral("/v.sock");
        const auto nodeOf = [](const QStringList &a) {
            const int i = a.indexOf(QStringLiteral("--drm-node"));
            return i >= 0 && i + 1 < a.size() ? a.at(i + 1) : QString();
        };
        QVERIFY(!buildHostEncoderArgv(c).contains(QStringLiteral("--drm-node")));
        c.gpuNode = QString("/dev/dri/renderD128");
        QCOMPARE(nodeOf(buildHostEncoderArgv(c)), QString("/dev/dri/renderD128"));
        // Venus renders on NVIDIA while gpuNode stays the xe node gralloc opens: the NVIDIA one
        // wins, whichever number the kernel handed it this boot.
        c.venusNode = QString("/dev/dri/renderD129");
        QCOMPARE(nodeOf(buildHostEncoderArgv(c)), QString("/dev/dri/renderD129"));
    }

    // The idle timeout is not decoration: without it an abandoned encoder held ~2.9 GB of VRAM for
    // seven hours and starved every later one (bd remora-e5x.13). Pinned separately so a future
    // argv edit cannot quietly drop it, and pinned as >= the 240s cold-boot wait because the
    // encoder starts BEFORE that gate — a shorter window would reap healthy encoders mid-boot.
    void hostEncoderAlwaysCarriesIdleTimeout() {
        ResolvedConfig c;
        c.hostEncodeFrameSocket = QStringLiteral("/f.sock");
        c.hostEncodeVideoSocket = QStringLiteral("/v.sock");
        const QStringList a = buildHostEncoderArgv(c);
        const int i = a.indexOf(QStringLiteral("--idle-timeout"));
        QVERIFY(i >= 0);
        QVERIFY(i + 1 < a.size());
        QVERIFY(a.at(i + 1).toInt() >= 240);
    }

    // video_bit_rate is spelled "30M"; ffmpeg wants an integer, so the conversion is part of the
    // contract rather than something the caller is expected to do.
    void hostEncoderBitRateSuffixes() {
        ResolvedConfig c;
        c.hostEncodeFrameSocket = QStringLiteral("/f.sock");
        c.hostEncodeVideoSocket = QStringLiteral("/v.sock");
        c.videoCodec = QStringLiteral("h264");
        c.videoBitRate = QStringLiteral("800K");
        // Read RELATIVE to --bit-rate rather than at a fixed offset. These were .mid(6)/.mid(7)
        // until --idle-timeout was inserted ahead of them, at which point a positional assertion
        // does not fail loudly so much as start checking a different element.
        const auto rateAfter = [](const QStringList &a) {
            const int i = a.indexOf(QStringLiteral("--bit-rate"));
            return i >= 0 && i + 1 < a.size() ? a.at(i + 1) : QString();
        };
        QCOMPARE(buildHostEncoderArgv(c).at(6), QStringLiteral("h264"));
        QCOMPARE(rateAfter(buildHostEncoderArgv(c)), QStringLiteral("800000"));
        c.videoBitRate = QStringLiteral("2500000");
        QCOMPARE(rateAfter(buildHostEncoderArgv(c)), QStringLiteral("2500000"));
        // Unparseable rates are DROPPED rather than passed through: ffmpeg would reject the
        // argument and the encoder would not start at all.
        c.videoBitRate = QStringLiteral("fast");
        QVERIFY(!buildHostEncoderArgv(c).contains(QStringLiteral("--bit-rate")));
    }

    // macvlan is not a vm feature — it is a networking MODE, and bare has to build the same argv
    // for it. The resolver used to overwrite the mode with "bridge" on this backend and the
    // builder had no macvlan branch outside the vm arm, so a bare profile asking for a LAN address
    // silently got a port-mapped bridge container (bd remora-400).
    void bareMacvlanReplacesPortPublish() {
        ResolvedConfig c = bareCfg();
        c.networkMode = "macvlan";
        c.dockerNetwork = QString("lan");
        c.macvlanIp = QString("192.168.0.77");
        const QStringList argv = buildDockerRunArgv(c);
        QCOMPARE(argv[argv.indexOf("--network") + 1], QString("lan"));
        QCOMPARE(argv[argv.indexOf("--ip") + 1], QString("192.168.0.77"));
        // There is no published port in macvlan mode: the container is addressed directly, and a
        // -p here would bind a host port that nothing ever connects to.
        QVERIFY(!argv.contains("-p"));
        QVERIFY(!argv.contains("5555:5556"));
        // …and everything else about the bare argv is untouched by the networking choice.
        QVERIFY(argv.contains("-v"));
        QCOMPARE(argv.last(), QString("androidboot.remora_dpi=320"));
    }

    // bd remora-e5x.37. The mount and the property MOVE TOGETHER — that pairing is the contract,
    // not a coincidence of ordering. A container that mounted the socket without being told its
    // path is indistinguishable from one with no helper at all, and a container told a path it has
    // not mounted fails every connect; both states are unreachable only while one resolved flag
    // emits both.
    void hostDecodeEmitsTheMountAndThePropertyTogether() {
        ResolvedConfig c = bareCfg();
        c.hostDecode = true;
        c.hostDecodeSocket = hostDecodeSocketFor(c.containerName);
        const QStringList argv = buildDockerRunArgv(c);
        const int mount = argv.indexOf(QStringLiteral("/tmp/remora-decode-%1:/dev/remora-decode")
                                               .arg(c.containerName));
        QVERIFY(mount > 0);
        QCOMPARE(argv[mount - 1], QString("-v"));  // it really is a bind mount, not a stray token
        QVERIFY(argv.contains("androidboot.remora_decoder_socket=/dev/remora-decode/decode.sock"));
        // The DIRECTORY is mounted, never the socket file: the helper recreates that inode on every
        // restart, so a file mount would leave the container holding a deleted one.
        QVERIFY(!argv.contains(QStringLiteral("%1:/dev/remora-decode/decode.sock")
                                       .arg(c.hostDecodeSocket)));
    }

    // Off by default, and that is what keeps the guest decoder inert: with no property emitted,
    // RemoteVideoDecoder::configured() is false and every stream uses the local Intel VA decoder.
    // Host decode is also INDEPENDENT of host encode — they are opposite directions through
    // different helpers, and decode going remote is exactly what frees the local VADisplay for
    // encode, so enabling one must never imply the other.
    void hostDecodeIsOffByDefaultAndIndependentOfHostEncode() {
        const QStringList plain = buildDockerRunArgv(bareCfg());
        QVERIFY(!plain.contains("androidboot.remora_decoder_socket=/dev/remora-decode/decode.sock"));
        QVERIFY(!plain.contains("-v") || !plain.join(' ').contains("/dev/remora-decode"));

        ResolvedConfig enc = bareCfg();
        enc.hostEncode = true;
        enc.hostEncodeFrameSocket = QStringLiteral("/tmp/remora-frames-x/frame.sock");
        const QStringList encArgv = buildDockerRunArgv(enc);
        QVERIFY(encArgv.contains("androidboot.remora_frame_socket=/dev/remora-frames/frame.sock"));
        QVERIFY(!encArgv.join(' ').contains("/dev/remora-decode"));
    }

    // bd remora-e5x.37. THE PROBE AND THE SESSION MUST NAME THE SAME DEVICE. Measured on the
    // NVIDIA host: `--probe --drm-node renderD128` alone exits 1, because libva defaults to iHD
    // and iHD cannot drive that node, while the same probe WITH `--driver nvidia` exits 0. A probe
    // that answered for a different device than the session opens would have gated host decode OFF
    // on precisely the hardware the feature exists for — which is what the first version of this
    // did. One shared rule, pinned here.
    void hostDecoderProbeAndSessionNameTheSameDevice() {
        ResolvedConfig c = bareCfg();
        c.hostDecode = true;
        c.hostDecodeSocket = hostDecodeSocketFor(c.containerName);
        c.venusNode = QString("/dev/dri/renderD128");
        c.vaDriver = QString("nvidia");

        const QStringList session = buildHostDecoderArgv(c);
        const QStringList probe = buildHostDecoderProbeArgv(c);
        for (const QString &flag : {QStringLiteral("--drm-node"), QStringLiteral("--driver")}) {
            const int si = session.indexOf(flag), pi = probe.indexOf(flag);
            QVERIFY2(si > 0 && pi > 0, qPrintable(flag));
            QCOMPARE(probe[pi + 1], session[si + 1]);
        }
        QVERIFY(probe.contains("--probe"));
        QVERIFY(!probe.contains("--decode-socket"));  // a probe binds nothing

        // The NVIDIA node is chosen over the xe one: decode on the Intel node would forfeit the
        // same-GPU win this whole feature exists for.
        QCOMPARE(session[session.indexOf("--drm-node") + 1], QString("/dev/dri/renderD128"));
    }

    // No driver named => none passed, which is what lets the Intel node probe clean with libva's
    // own default and the AMD hosts run through the same helper with no second code path.
    void hostDecoderOmitsTheDriverWhenUnset() {
        ResolvedConfig c = bareCfg();
        c.hostDecode = true;
        c.hostDecodeSocket = hostDecodeSocketFor(c.containerName);
        c.gpuNode = QString("/dev/dri/renderD129");
        QVERIFY(!buildHostDecoderProbeArgv(c).contains("--driver"));
        QCOMPARE(buildHostDecoderArgv(c)[buildHostDecoderArgv(c).indexOf("--drm-node") + 1],
                 QString("/dev/dri/renderD129"));
    }

    void bareMacvlanNoIpOmitsIpFlag() {
        ResolvedConfig c = bareCfg();
        c.networkMode = "macvlan";
        c.dockerNetwork = QString("lan");
        const QStringList argv = buildDockerRunArgv(c);
        QCOMPARE(argv[argv.indexOf("--network") + 1], QString("lan"));
        QVERIFY(!argv.contains("--ip"));
    }

    void macvlanCreateArgvGolden() {
        ResolvedConfig c = bareCfg();
        c.networkMode = "macvlan";
        c.dockerNetwork = QString("lan");
        c.macvlanParent = QString("UMN");
        c.macvlanSubnet = QString("192.168.0.0/24");
        c.macvlanGateway = QString("192.168.0.1");
        c.macvlanRange = QString("192.168.0.240/28");
        const QStringList expected{"docker", "network", "create", "-d", "macvlan",
                                   "--subnet", "192.168.0.0/24", "--gateway", "192.168.0.1",
                                   "--ip-range", "192.168.0.240/28", "-o", "parent=UMN", "lan"};
        QCOMPARE(buildMacvlanCreateArgv(c), expected);
        // No range resolved -> docker IPAM gets the whole subnet, and --ip-range is absent
        // entirely rather than emitted empty.
        c.macvlanRange = std::nullopt;
        QVERIFY(!buildMacvlanCreateArgv(c).contains("--ip-range"));
    }

    // An incomplete shape yields NO command at all. The alternative — creating the network on a
    // partially guessed subnet — produces a container that boots, gets an address, and is routable
    // from nowhere, which is far harder to diagnose than a refusal.
    void macvlanCreateArgvEmptyWhenShapeIncomplete() {
        ResolvedConfig c = bareCfg();
        c.networkMode = "macvlan";
        c.dockerNetwork = QString("lan");
        c.macvlanParent = QString("UMN");
        c.macvlanGateway = QString("192.168.0.1");
        QVERIFY(buildMacvlanCreateArgv(c).isEmpty());  // no subnet
        c.macvlanSubnet = QString("192.168.0.0/24");
        c.macvlanParent = std::nullopt;
        QVERIFY(buildMacvlanCreateArgv(c).isEmpty());  // no parent
        c.macvlanParent = QString("UMN");
        c.dockerNetwork = std::nullopt;
        QVERIFY(buildMacvlanCreateArgv(c).isEmpty());  // no name
        // …and bridge mode never builds one, however complete the shape is.
        c.dockerNetwork = QString("lan");
        c.networkMode = "bridge";
        QVERIFY(buildMacvlanCreateArgv(c).isEmpty());
    }

    // The host shim: one privileged container in the host netns, no sudo anywhere. Golden because
    // it is a command that reconfigures the OPERATOR'S machine — every token in it should have to
    // be changed on purpose.
    void macvlanShimArgvGolden() {
        ResolvedConfig c = bareCfg();
        c.networkMode = "macvlan";
        c.dockerNetwork = QString("lan");
        c.macvlanIp = QString("192.168.0.78");
        c.macvlanParent = QString("UMN");
        c.macvlanSubnet = QString("192.168.0.0/24");
        c.macvlanRange = QString("192.168.0.240/28");
        c.macvlanHostRoute = true;
        c.macvlanShimIp = QString("192.168.0.239");
        const QStringList argv = buildMacvlanShimArgv(c);
        // The chroot is NOT decoration. busybox's own `ip` accepts "mode bridge" and silently
        // builds a VEPA interface, where sibling macvlan devices cannot reach each other — the
        // shim comes up looking perfect and routes nothing. Only real iproute2, reached through
        // the host filesystem, honours the mode. Asserted token-for-token so it cannot be
        // "simplified" back into a plain busybox call.
        QCOMPARE(argv.mid(0, 11),
                 QStringList({"docker", "run", "--rm", "--privileged", "--network", "host", "-v",
                              "/:/host:ro", "busybox", "chroot", "/host"}));
        QCOMPARE(argv.at(11), QString("/bin/sh"));
        QCOMPARE(argv.at(12), QString("-c"));
        const QString script = argv.last();
        // Remora OWNS this interface, so the script reconciles rather than creates. The two
        // structural properties cannot be changed on a live device and are what force a rebuild:
        // the parent it hangs off, and the mode that decides whether siblings can talk at all.
        QVERIFY(script.contains(QStringLiteral("case \"$cur\" in *remora-shim0@UMN:*)")));
        QVERIFY(script.contains(QStringLiteral("case \"$cur\" in *'macvlan mode bridge'*)")));
        QVERIFY(script.contains(QStringLiteral("ip link del remora-shim0")));
        QVERIFY(script.contains(
            QStringLiteral("ip link add remora-shim0 link UMN type macvlan mode bridge")));
        QVERIFY(script.contains(QStringLiteral("ip addr replace 192.168.0.239/32")));
        // Wanted routes asserted…
        QVERIFY(script.contains(QStringLiteral("want='192.168.0.240/28 192.168.0.78'")));
        QVERIFY(script.contains(
            QStringLiteral("for w in $want; do ip route replace $w dev remora-shim0")));
        // …and unwanted ones withdrawn, or a re-pinned container leaves its old /32 routed.
        QVERIFY(script.contains(QStringLiteral("ip route del")));
    }

    // The wanted-route list is compared against `ip route show` output, which prints a host route
    // BARE. Spelling it "/32" here would match nothing, and every connect would delete the route it
    // had just installed — a shim that flaps once per deploy.
    void macvlanShimRoutesUseThePrintedFormOfAHostRoute() {
        ResolvedConfig c = bareCfg();
        c.networkMode = "macvlan";
        c.macvlanRange = QString("192.168.0.240/28");
        c.macvlanIp = QString("192.168.0.78");
        QCOMPARE(macvlanShimRoutes(c), QStringList({"192.168.0.240/28", "192.168.0.78"}));
    }

    // A pin INSIDE the pool needs no extra /32 — the range already covers it. A pin outside does,
    // and that is the case a shim built from the range alone would leave stranded.
    void macvlanShimRoutesCoverPinnedAddressesOutsideThePool() {
        ResolvedConfig c = bareCfg();
        c.networkMode = "macvlan";
        c.macvlanRange = QString("192.168.0.240/28");
        QCOMPARE(macvlanShimRoutes(c), QStringList({"192.168.0.240/28"}));
        c.macvlanIp = QString("192.168.0.245");  // inside the pool
        QCOMPARE(macvlanShimRoutes(c), QStringList({"192.168.0.240/28"}));
        c.macvlanIp = QString("192.168.0.78");   // outside it
        QCOMPARE(macvlanShimRoutes(c), QStringList({"192.168.0.240/28", "192.168.0.78"}));
    }

    void macvlanShimArgvEmptyWhenOptedOutOrUnresolvable() {
        ResolvedConfig c = bareCfg();
        c.networkMode = "macvlan";
        c.macvlanParent = QString("UMN");
        c.macvlanRange = QString("192.168.0.240/28");
        c.macvlanShimIp = QString("192.168.0.239");
        c.macvlanHostRoute = false;
        QVERIFY(buildMacvlanShimArgv(c).isEmpty());  // opted out
        c.macvlanHostRoute = true;
        c.macvlanShimIp = std::nullopt;
        QVERIFY(buildMacvlanShimArgv(c).isEmpty());  // no address to give the shim
        c.macvlanShimIp = QString("192.168.0.239");
        c.macvlanParent = std::nullopt;
        QVERIFY(buildMacvlanShimArgv(c).isEmpty());  // no parent to hang it off
        c.macvlanParent = QString("UMN");
        c.macvlanRange = std::nullopt;
        QVERIFY(buildMacvlanShimArgv(c).isEmpty());  // nothing to route
        // …and bridge mode never builds one.
        c.macvlanRange = QString("192.168.0.240/28");
        c.networkMode = "bridge";
        QVERIFY(buildMacvlanShimArgv(c).isEmpty());
    }

    void vmNoCapsOmitsGpuNode() {
        const QStringList argv = buildDockerRunArgv(macvlanCfg());
        QVERIFY(argv.contains("androidboot.remora_gpu_mode=host"));
        for (const QString &a : argv)
            QVERIFY(!a.startsWith("androidboot.remora_gpu_node="));
        QCOMPARE(argv[argv.indexOf("--network") + 1], QString("lan"));
        QCOMPARE(argv[argv.indexOf("--ip") + 1], QString("192.168.0.77"));
    }

    void vmMacvlanNoIpOmitsIpFlag() {
        // optional macvlan IP: unset -> docker IPAM assigns; --ip must be absent entirely
        ResolvedConfig c = macvlanCfg();
        c.macvlanIp = std::nullopt;
        const QStringList argv = buildDockerRunArgv(c);
        QCOMPARE(argv[argv.indexOf("--network") + 1], QString("lan"));
        QVERIFY(!argv.contains("--ip"));
    }

    void resolvedMacvlanIp_data() {
        QTest::addColumn<Backend>("backend");
        QTest::addColumn<QString>("configuredIp");
        QTest::addColumn<bool>("hasStaticIp");

        for (const Backend backend : {Backend::Bare, Backend::Remote}) {
            const QByteArray prefix = backend == Backend::Bare ? "bare-" : "remote-";
            QTest::newRow(prefix + "unset") << backend << QString() << false;
            QTest::newRow(prefix + "empty") << backend << QStringLiteral("") << false;
            QTest::newRow(prefix + "whitespace") << backend << QStringLiteral(" \t\n ") << false;
            QTest::newRow(prefix + "static") << backend << QStringLiteral("192.168.0.77") << true;
            QTest::newRow(prefix + "padded-static")
                << backend << QStringLiteral(" 192.168.0.77 ") << true;
        }
    }

    void resolvedMacvlanIp() {
        QFETCH(Backend, backend);
        QFETCH(QString, configuredIp);
        QFETCH(bool, hasStaticIp);

        RemoraConfig cfg;
        cfg.network.networkMode = QStringLiteral("macvlan");
        if (!configuredIp.isNull()) cfg.network.macvlanIp = configuredIp;

        const ResolvedConfig resolved = resolve(cfg, backend);
        const QStringList argv = buildDockerRunArgv(resolved);
        const auto networkFlag = argv.indexOf(QStringLiteral("--network"));
        QVERIFY(networkFlag >= 0);
        QCOMPARE(argv.value(networkFlag + 1), QStringLiteral("lan"));

        QCOMPARE(resolved.macvlanIp.has_value(), hasStaticIp);
        const auto ipFlag = argv.indexOf(QStringLiteral("--ip"));
        if (hasStaticIp) {
            const QString expectedIp = configuredIp.trimmed();
            QCOMPARE(*resolved.macvlanIp, expectedIp);
            QCOMPARE(resolved.target, expectedIp + QStringLiteral(":5556"));
            QVERIFY(ipFlag >= 0);
            QCOMPARE(argv.value(ipFlag + 1), expectedIp);
        } else {
            QVERIFY(resolved.target.isEmpty());
            QCOMPARE(ipFlag, -1);
        }
    }

    // bd remora-4ei.57 — bare host GPU mode: the resolved node must reach the container both as a
    // --device and as the boot arg, and the gralloc override must be emitted alongside it.
    void bareHostGpuPassesNodeAndGralloc() {
        ResolvedConfig c = bareCfg();
        c.gpuMode = GpuMode::Host;
        c.gpuNode = QString("/dev/dri/renderD129");
        c.gralloc = QString("minigbm_intel");
        const QStringList argv = buildDockerRunArgv(c);
        QCOMPARE(argv[argv.indexOf("--device") + 1],
                 QString("/dev/dri/renderD129:/dev/dri/renderD129"));
        QVERIFY(argv.contains("androidboot.remora_gpu_mode=host"));
        QVERIFY(argv.contains("androidboot.remora_gpu_node=/dev/dri/renderD129"));
        QVERIFY(argv.contains("androidboot.remora_gralloc=minigbm_intel"));
        // the vm path's whole-directory passthrough must NOT leak into bare
        QVERIFY(!argv.contains("/dev/dri"));
    }

    // bd remora-4ei.80 — VA driver selection rides the probe. amdgpu maps to radeonsi and emits
    // the boot arg; Intel (xe) maps to NOTHING because iHD is the c2-va .rc's own default; an
    // unmapped driver also emits nothing, so `check` reports the software fallback instead of a
    // wrong driver name hiding it; an explicit va_driver= wins over every mapping.
    // Since the v1 purge (bd remora-28ix.5) host encode DRIVES the mirror by itself: the agent
    // composes natively, so there is no compose-capable jar to gate on. PIP still opts out on
    // its own ResolvedConfig copy (buildPipMirrorArgv clears the flag).
    void hostEncodeDrivesTheMirrorByItself() {
        SKIP_ON_WINDOWS("venus and host encode are bare only, and Windows has no bare");
        RemoraConfig c;
        c.gpu.mode = GpuMode::Host;
        HostCapabilities caps;
        caps.hostRenderNode = QStringLiteral("/dev/dri/renderD129");
        c.mirror.hostEncode = false;
        QVERIFY(!resolve(c, Backend::Bare, caps).hostEncodeDrivesMirror);
        c.mirror.hostEncode = true;
        const auto composed = resolve(c, Backend::Bare, caps);
        QVERIFY(composed.hostEncode);
        QVERIFY(composed.hostEncodeDrivesMirror);
    }

    // bd remora-28ix.2.2 — opt-in audio reaches the mirror argv, and ONLY the main mirror argv:
    // a PIP with its own audio stream would double-play everything the main window plays.
    void mirrorAudioIsOptInAndMainWindowOnly() {
        RemoraConfig c;
        c.gpu.mode = GpuMode::Host;
        HostCapabilities caps;
        caps.hostRenderNode = QStringLiteral("/dev/dri/renderD129");

        QVERIFY(!resolve(c, Backend::Bare, caps).mirrorAudio);  // off unless asked

        c.mirror.audio = true;
        ResolvedConfig rc = resolve(c, Backend::Bare, caps);
        QVERIFY(rc.mirrorAudio);
        QVERIFY(buildMirrorArgv(rc, QStringLiteral("t"), false).second.contains("--audio"));
        QVERIFY(!buildPipMirrorArgv(rc, QStringLiteral("t")).second.contains("--audio"));
    }

    void resolverVaDriverFollowsProbedDriver() {
        RemoraConfig c;
        c.gpu.mode = GpuMode::Host;
        HostCapabilities caps;
        caps.hostRenderNode = QStringLiteral("/dev/dri/renderD129");
        caps.hostRenderDriver = QStringLiteral("amdgpu");
        QCOMPARE(*resolve(c, Backend::Bare, caps).vaDriver, QStringLiteral("radeonsi"));
        caps.hostRenderDriver = QStringLiteral("xe");
        QVERIFY(!resolve(c, Backend::Bare, caps).vaDriver.has_value());
        caps.hostRenderDriver = QStringLiteral("nouveau");
        QVERIFY(!resolve(c, Backend::Bare, caps).vaDriver.has_value());
        c.gpu.vaDriver = QStringLiteral("radeonsi");
        QCOMPARE(*resolve(c, Backend::Bare, caps).vaDriver, QStringLiteral("radeonsi"));
        // guest mode is SwiftShader: nothing GPU-shaped resolves, the VA override included
        RemoraConfig guest;
        QVERIFY(!resolve(guest, Backend::Bare, caps).vaDriver.has_value());
    }

    // bd remora-ggzt — an unset A16 tag that resolves to the gapps or gapps-wv image is bumped to
    // the -hwc2 image (the one carrying the VAAPI HEVC encoder) when the mirror codec is not h264.
    // It decides which image a default A16 profile pulls, so every arm is pinned: the default
    // codec, a gated widevine tag, h264, an explicit tag, and an A17 profile.
    void resolverBumpsUnsetA16TagToHwc2ForHevc() {
        const QString hwc2 = QStringLiteral("remora23:x86_64-gapps-wv-hwc2");
        RemoraConfig c;
        c.gpu.mode = GpuMode::Host;
        HostCapabilities caps;
        caps.hostRenderNode = QStringLiteral("/dev/dri/renderD129");
        caps.hostRenderDriver = QStringLiteral("xe");  // has a VA-API encode entrypoint

        // (a) unset features, unset codec (the h265 default) and explicit h265 alike
        {
            const auto r = resolve(c, Backend::Bare, caps);
            QCOMPARE(r.videoCodec, QStringLiteral("h265"));  // the capability gate kept h265
            QCOMPARE(r.imageTag, hwc2);
        }
        c.mirror.videoCodec = QStringLiteral("h265");
        {
            const auto r = resolve(c, Backend::Bare, caps);
            QCOMPARE(r.videoCodec, QStringLiteral("h265"));
            QCOMPARE(r.imageTag, hwc2);
        }

        // (b) features={widevine_l3} gates to gapps-wv, which the bump then moves to -hwc2
        RemoraConfig wv = c;
        wv.image.features = {QStringLiteral("widevine_l3")};
        QCOMPARE(resolve(wv, Backend::Bare, caps).imageTag, hwc2);
        wv.mirror.videoCodec = QStringLiteral("h264");
        QCOMPARE(resolve(wv, Backend::Bare, caps).imageTag,
                 QStringLiteral("remora23:x86_64-gapps-wv"));

        // (c) h264 needs no HEVC encoder: the default A16 tag stays as resolved
        RemoraConfig avc = c;
        avc.mirror.videoCodec = QStringLiteral("h264");
        {
            const auto r = resolve(avc, Backend::Bare, caps);
            QCOMPARE(r.videoCodec, QStringLiteral("h264"));
            QCOMPARE(r.imageTag, QStringLiteral("remora23:x86_64-gapps"));
        }

        // (d) an explicit tag is a literal the user typed: never bumped, even with h265
        RemoraConfig pinned = c;
        pinned.image.imageTag = QStringLiteral("remora23:x86_64-gapps");
        {
            const auto r = resolve(pinned, Backend::Bare, caps);
            QCOMPARE(r.videoCodec, QStringLiteral("h265"));
            QCOMPARE(r.imageTag, QStringLiteral("remora23:x86_64-gapps"));
        }
        pinned.image.imageTag = QStringLiteral("remora23:x86_64-gapps-wv");
        QCOMPARE(resolve(pinned, Backend::Bare, caps).imageTag,
                 QStringLiteral("remora23:x86_64-gapps-wv"));

        // (e) an unset A17 profile keeps its own family's tag: the bump is A16 only
        RemoraConfig a17 = c;
        a17.image.androidVersion = 17;
        {
            const auto r = resolve(a17, Backend::Bare, caps);
            QCOMPARE(r.videoCodec, QStringLiteral("h265"));
            QVERIFY2(!r.imageTag.isEmpty(), "an A17 profile resolves a tag");
            QVERIFY2(!r.imageTag.startsWith(QStringLiteral("remora23:")), qPrintable(r.imageTag));
        }
        a17.mirror.videoCodec.reset();  // and with the codec left at its default
        QVERIFY2(!resolve(a17, Backend::Bare, caps).imageTag.startsWith(QStringLiteral("remora23:")),
                 qPrintable(resolve(a17, Backend::Bare, caps).imageTag));
    }

    // bd remora-g9wp — an A16 profile that requests no features gets the tag its default build set
    // selects, on both backends, and arch_variant suffixes that tag. h264, because any other codec
    // moves the tag on to the -hwc2 image.
    void resolverDefaultA16TagComesFromDefaultBuildSet() {
        const QString selected = selectImage(defaultBuildSet(16), 16).tag;
        for (const Backend backend : {Backend::Bare, Backend::Remote}) {
            RemoraConfig c;
            c.mirror.videoCodec = QStringLiteral("h264");
            const auto r = resolve(c, backend);
            QCOMPARE(r.androidVersion, 16);
            QCOMPARE(r.imageTag, QStringLiteral("remora23:x86_64-gapps"));
            QCOMPARE(r.imageTag, selected);

            c.image.androidVersion = 16;  // named, not just left unset
            QCOMPARE(resolve(c, backend).imageTag, selected);

            c.image.archVariant = QStringLiteral("broadwell");
            QCOMPARE(resolve(c, backend).imageTag,
                     QStringLiteral("remora23:x86_64-gapps-broadwell"));
            c.image.androidVersion.reset();
            QCOMPARE(resolve(c, backend).imageTag,
                     QStringLiteral("remora23:x86_64-gapps-broadwell"));
        }
    }

    // bd remora-gpdb — a version with no registered image resolves to selectImage's "(no pre-built
    // image for A<N>)" sentinel. It is a message `plan` and the ensure-image refusal print as it
    // stands, not a tag, so arch_variant must not suffix it, whichever arm selected it. 99 is
    // outside supportedAndroidVersions(), so no tag can ever be registered for it.
    void resolverKeepsArchVariantOffThePlaceholderTag() {
        for (const Backend backend : {Backend::Bare, Backend::Remote}) {
            RemoraConfig c;
            c.image.androidVersion = 99;
            c.image.archVariant = QStringLiteral("broadwell");
            QString tag = resolve(c, backend).imageTag;  // features unset: the default build set
            QCOMPARE(tag, QStringLiteral("(no pre-built image for A99)"));
            QVERIFY(isPlaceholderImageTag(tag));

            c.image.features = {QStringLiteral("gapps")};
            tag = resolve(c, backend).imageTag;
            QCOMPARE(tag, QStringLiteral("(no pre-built image for A99)"));
            QVERIFY(isPlaceholderImageTag(tag));

            // a version that has an image still follows the tuned build to its suffixed tag
            RemoraConfig real;
            real.image.androidVersion = 17;
            const QString portable = resolve(real, backend).imageTag;
            real.image.archVariant = QStringLiteral("broadwell");
            tag = resolve(real, backend).imageTag;
            QCOMPARE(tag, portable + QStringLiteral("-broadwell"));
            QVERIFY(!isPlaceholderImageTag(tag));
            real.image.archVariant = QString();  // a blank arch_variant= is no variant
            QCOMPARE(resolve(real, backend).imageTag, portable);
        }
    }

    // bd remora-e5x.1 — the multi-GPU selector. gpu_driver= picks the LIVE node with that driver
    // (node numbers rotate across boots, drivers do not), and every per-driver rule follows the
    // SELECTION: picking amdgpu on a mixed box gets amdgpu's node, the cros gralloc (the image
    // default renders but SIGFPEs on the encoder's YUV allocations, bd remora-4ei.69), and the
    // radeonsi VA driver — picking xe gets minigbm_intel. gpu_node= exact path still wins.
    // bd remora-wlun — the namespace fold behind the smart-connect drift compare. androidboot.
    // strips, remora_ folds INSIDE the key (use_remora_c2 folds to use_c2), values stay untouched,
    // and non-androidboot tokens drop — the container's .Args section arrives interleaved with
    // binds/devs lines the caller never has to strip.
    // ONE NAMESPACE (bd remora-28ix.4 step 4): remora_ is stripped, a key in any other namespace
    // is left ALONE (so it compares different and triggers the recreate — this builder did not
    // bake it), and the namespace-neutral keys are untouched either way.
    void foldBootArgsNormalizesTheCurrentNamespaceOnly() {
        const QStringList folded = foldBootArgs(
            QStringList{QStringLiteral("androidboot.remora_gpu_mode=host"),
                        QStringLiteral("androidboot.legacy_gpu_mode=host"),
                        QStringLiteral("androidboot.use_remora_c2=1"),
                        QStringLiteral("androidboot.va_driver=radeonsi"),
                        QStringLiteral("androidboot.use_memfd=true"),
                        QStringLiteral("binds=/x:/y"), QStringLiteral("devs=/dev/foo")});
        QCOMPARE(folded,
                 (QStringList{QStringLiteral("gpu_mode=host"),
                              QStringLiteral("legacy_gpu_mode=host"),
                              QStringLiteral("use_c2=1"),
                              QStringLiteral("va_driver=radeonsi"),
                              QStringLiteral("use_memfd=true")}));
        // the load-bearing consequence, spelled out: the two spellings no longer compare equal
        QVERIFY(foldBootArgs({QStringLiteral("androidboot.remora_gpu_mode=host")})
                != foldBootArgs({QStringLiteral("androidboot.legacy_gpu_mode=host")}));
        // …and buildBootArgs is the docker argv's own tail, verbatim: the gate compares exactly
        // what a deploy would emit.
        RemoraConfig c;
        const ResolvedConfig r = resolve(c, Backend::Remote);
        const QStringList argv = buildDockerRunArgv(r);
        const QStringList boot = buildBootArgs(r);
        QVERIFY(!boot.isEmpty());
        QCOMPARE(argv.mid(argv.size() - boot.size()), boot);
    }

    // bd remora-7oih.3 — venus, host_encode and host_decode are BARE ONLY: each runs a helper on
    // the machine running Remora, and a remote deploy has nothing that starts one on the docker
    // host. On remote they resolve OFF even with the whole stack probed there; an explicit request
    // is recorded so preflight, check and plan can refuse it by name. Bare is unchanged.
    void bareOnlyHostGpuHelpersNeverResolveOnRemote() {
        HostCapabilities caps;
        caps.renderNodes = {RenderNode{QStringLiteral("/dev/dri/renderD129"),
                                       QStringLiteral("xe"), QStringLiteral("/dev/dri/card0")},
                            RenderNode{QStringLiteral("/dev/dri/renderD128"),
                                       QStringLiteral("nvidia"), QStringLiteral("/dev/dri/card1")}};
        caps.hostRenderNode = QStringLiteral("/dev/dri/renderD129");
        caps.hostRenderDriver = QStringLiteral("xe");
        caps.hostNvidiaRenderNode = QStringLiteral("/dev/dri/renderD128");
        caps.venusServerPath = QStringLiteral("/opt/venus/bin/virgl_test_server");
        caps.venusLibDir = QStringLiteral("/opt/venus/guest-libs");
        RemoraConfig c;
        c.gpu.mode = GpuMode::Host;
        // AUTO: off for remote (on for bare, below) — and nothing to refuse, because nothing was
        // asked.
        const ResolvedConfig autoRemote = resolve(c, Backend::Remote, caps);
        QVERIFY(!autoRemote.venus);
        QVERIFY(!autoRemote.venusSocketDir.has_value());
        QVERIFY(autoRemote.bareOnlyRequested.isEmpty());
        QCOMPARE(*autoRemote.gpuNode, QStringLiteral("/dev/dri/renderD129"));  // host mode stays
        // EXPLICIT: still off on remote, and recorded in remorarc's spelling.
        c.gpu.venus = true;
        c.mirror.hostEncode = true;
        c.mirror.hostDecode = true;
        const ResolvedConfig r = resolve(c, Backend::Remote, caps);
        QVERIFY(!r.venus);
        QVERIFY(!r.hostEncode);
        QVERIFY(!r.hostEncodeDrivesMirror);
        QVERIFY(!r.hostDecode);
        QCOMPARE(r.bareOnlyRequested,
                 (QStringList{QStringLiteral("venus=true"), QStringLiteral("host_encode=true"),
                              QStringLiteral("host_decode=true")}));
        const QString argv = buildDockerRunArgv(r).join(QLatin1Char(' '));
        QVERIFY(!argv.contains(QStringLiteral("/dev/venus")));
        QVERIFY(!argv.contains(QStringLiteral("/dev/remora-frames")));
        QVERIFY(!argv.contains(QStringLiteral("/dev/remora-decode")));
        QVERIFY(!buildMirrorArgv(r, r.target).second.join(QLatin1Char(' '))
                     .contains(QStringLiteral("--external-video-socket")));
        const QString refusal = bareOnlyFeaturesRefusal(r.bareOnlyRequested);
        QVERIFY(refusal.contains(QStringLiteral("venus=true, host_encode=true, host_decode=true")));
        QVERIFY(refusal.contains(QStringLiteral("delete venus=, host_encode=, host_decode=")));
        QVERIFY(refusal.contains(QStringLiteral("backend=bare")));
        QVERIFY(bareOnlyFeaturesRefusal({}).isEmpty());
        // Guest mode resolves all three off on every backend already, so there is nothing to
        // refuse: a setting that never did anything is no reason to stop a deploy.
        c.gpu.mode = GpuMode::Guest;
        QVERIFY(resolve(c, Backend::Remote, caps).bareOnlyRequested.isEmpty());
    }

    // …and bare honours the same profiles exactly as before: Venus on by itself when the stack is
    // probed, all three when asked, and nothing recorded to refuse.
    void bareKeepsTheHostGpuHelpers() {
        SKIP_ON_WINDOWS("venus and host encode are bare only, and Windows has no bare");
        HostCapabilities caps;
        caps.renderNodes = {RenderNode{QStringLiteral("/dev/dri/renderD129"),
                                       QStringLiteral("xe"), QStringLiteral("/dev/dri/card0")},
                            RenderNode{QStringLiteral("/dev/dri/renderD128"),
                                       QStringLiteral("nvidia"), QStringLiteral("/dev/dri/card1")}};
        caps.hostRenderNode = QStringLiteral("/dev/dri/renderD129");
        caps.hostRenderDriver = QStringLiteral("xe");
        caps.hostNvidiaRenderNode = QStringLiteral("/dev/dri/renderD128");
        caps.venusServerPath = QStringLiteral("/opt/venus/bin/virgl_test_server");
        caps.venusLibDir = QStringLiteral("/opt/venus/guest-libs");
        RemoraConfig c;
        c.gpu.mode = GpuMode::Host;
        QVERIFY(resolve(c, Backend::Bare, caps).venus);
        c.gpu.venus = true;
        c.mirror.hostEncode = true;
        c.mirror.hostDecode = true;
        const ResolvedConfig bare = resolve(c, Backend::Bare, caps);
        QVERIFY(bare.venus && bare.hostEncode && bare.hostDecode);
        QVERIFY(bare.bareOnlyRequested.isEmpty());
    }

    void explicitBuildHostDirectories_data() {
        QTest::addColumn<QString>("buildDir");
        QTest::addColumn<QString>("outputDir");

        QTest::newRow("both-defaulted") << QString() << QString();
        QTest::newRow("build-dir-pinned") << QStringLiteral("/srv/build") << QString();
        QTest::newRow("output-dir-pinned") << QString() << QStringLiteral("/srv/images");
        QTest::newRow("both-pinned-verbatim") << QStringLiteral("") << QStringLiteral("~/images\narchive");
    }

    void explicitBuildHostDirectories() {
        QFETCH(QString, buildDir);
        QFETCH(QString, outputDir);
        RemoraConfig c;
        c.backend.sshHost = QStringLiteral("deploy.example");
        c.image.buildHost = QStringLiteral("deploy.example-build");
        if (!buildDir.isNull()) c.image.buildDir = buildDir;
        if (!outputDir.isNull()) c.image.outputDir = outputDir;

        const ResolvedConfig r = resolve(c, Backend::Remote);
        QCOMPARE(r.sshHost, c.backend.sshHost);
        QCOMPARE(r.buildHost, c.image.buildHost);
        QCOMPARE(r.buildDir, buildDir.isNull() ? QStringLiteral("~/.cache/remora/image-build")
                                               : buildDir);
        QCOMPARE(r.outputDir, outputDir.isNull() ? QStringLiteral("~/.local/share/remora/images")
                                                 : outputDir);
    }

    void localBuildHostDirectories_data() {
        QTest::addColumn<bool>("emptyHost");
        QTest::newRow("unset-host") << false;
        QTest::newRow("empty-host") << true;
    }

    void localBuildHostDirectories() {
        QFETCH(bool, emptyHost);
        const ScopedLocalDockerIsGuest daemon(false);
        RemoraConfig c;
        if (emptyHost) c.image.buildHost = QStringLiteral("");

        const ResolvedConfig r = resolve(c, Backend::Bare);
        QCOMPARE(r.buildHost, c.image.buildHost);
        QCOMPARE(r.buildDir, QDir::homePath() + QStringLiteral("/.cache/remora/image-build"));
        QCOMPARE(r.outputDir, QDir::homePath() + QStringLiteral("/.local/share/remora/images"));
    }

    // bd remora-7oih.3 — a Windows client has no local docker, so resolve() there moves an unset
    // build_host to the profile's docker host. The defaults that named THIS machine's home move
    // with it, to ~ paths the remote shell expands; anything the profile set stays as written.
    void buildOnTheDockerHostMovesOnlyWhatWasDefaulted() {
        RemoraConfig c;
        c.backend.sshHost = QStringLiteral("me@vm");
        ResolvedConfig r = resolve(c, Backend::Remote);
        buildOnTheDockerHost(r, c);
        QCOMPARE(r.buildHost, std::optional<QString>(QStringLiteral("me@vm")));
        QCOMPARE(r.buildDir, QStringLiteral("~/.cache/remora/image-build"));
        QCOMPARE(r.outputDir, QStringLiteral("~/.local/share/remora/images"));
        // A named build host, or set dirs, are the profile's word.
        c.image.outputDir = QStringLiteral("/srv/images");
        r = resolve(c, Backend::Remote);
        buildOnTheDockerHost(r, c);
        QCOMPARE(r.outputDir, QStringLiteral("/srv/images"));
        c.image.buildHost = QStringLiteral("builder@big");
        r = resolve(c, Backend::Remote);
        const QString dir = r.buildDir;
        buildOnTheDockerHost(r, c);
        QCOMPARE(r.buildHost, std::optional<QString>(QStringLiteral("builder@big")));
        QCOMPARE(r.buildDir, dir);
        // No docker host to move to: nothing moves — where this machine's docker is a local
        // daemon. Where it is Remora's own guest, a blank host is the guest, and the build goes
        // there.
        RemoraConfig blank;
        {
            const ScopedLocalDockerIsGuest daemon(false);
            r = resolve(blank, Backend::Bare);
            buildOnTheDockerHost(r, blank);
            QVERIFY(!r.buildHost.has_value());
        }
        const ScopedLocalDockerIsGuest guest(true);
        r = resolve(blank, Backend::Bare);
        buildOnTheDockerHost(r, blank);
        QCOMPARE(r.buildHost, std::optional<QString>(guestAlias()));
    }

    // …and the mirror argv keeps the local socket out of a REMOTE vector even when a hand-built
    // config sets the flag: the encoder that would serve it does not exist beside that container.
    void remoteMirrorNeverTakesTheLocalVideoSocket() {
        ResolvedConfig c = macvlanCfg();
        c.hostEncode = true;
        c.hostEncodeDrivesMirror = true;
        c.hostEncodeVideoSocket = QStringLiteral("/tmp/remora-video-remora-lineage.sock");
        const QStringList argv = buildMirrorArgv(c, c.target, false).second;
        for (const QString &a : argv)
            QVERIFY2(!a.startsWith(QStringLiteral("--external-video-socket")), qPrintable(a));
        c.backend = Backend::Bare;  // the same config on bare still takes it
        QVERIFY(buildMirrorArgv(c, c.target, false).second.contains(
            QStringLiteral("--external-video-socket=/tmp/remora-video-remora-lineage.sock")));
    }

    // bd remora-n4qx — on a multi-GPU host, every NON-selected GPU's nodes are masked with
    // /dev/null binds: --device only states the selection, the privileged container sees all of
    // /dev/dri, and the in-container stack discovers devices itself (amd-host-b rendered on a
    // TeraScale relic while everything Remora controls named the RX 550). Single-GPU hosts must
    // produce an empty list and a byte-identical argv.
    void resolverMasksNonSelectedGpuNodes() {
        HostCapabilities caps;
        caps.renderNodes = {RenderNode{QStringLiteral("/dev/dri/renderD128"),
                                       QStringLiteral("amdgpu"), QStringLiteral("/dev/dri/card0")},
                            RenderNode{QStringLiteral("/dev/dri/renderD129"),
                                       QStringLiteral("radeon"), QStringLiteral("/dev/dri/card1")}};
        caps.hostRenderNode = QStringLiteral("/dev/dri/renderD128");
        caps.hostRenderDriver = QStringLiteral("amdgpu");
        RemoraConfig c;
        c.gpu.mode = GpuMode::Host;
        const ResolvedConfig r = resolve(c, Backend::Remote, caps);
        QCOMPARE(r.maskedGpuNodes,
                 (QStringList{QStringLiteral("/dev/dri/renderD129"),
                              QStringLiteral("/dev/dri/card1")}));
        // …and the argv carries the binds, after the --device statement of intent.
        const QStringList argv = buildDockerRunArgv(r);
        QVERIFY(argv.contains(QStringLiteral("/dev/null:/dev/dri/renderD129")));
        QVERIFY(argv.contains(QStringLiteral("/dev/null:/dev/dri/card1")));
        QVERIFY(!argv.contains(QStringLiteral("/dev/null:/dev/dri/renderD128")));
        // A card sibling the scan could not pair masks the render node alone.
        caps.renderNodes[1].card.clear();
        QCOMPARE(resolve(c, Backend::Remote, caps).maskedGpuNodes,
                 QStringList{QStringLiteral("/dev/dri/renderD129")});
        // Single GPU: nothing masked, argv untouched.
        caps.renderNodes = {RenderNode{QStringLiteral("/dev/dri/renderD128"),
                                       QStringLiteral("amdgpu"), QStringLiteral("/dev/dri/card0")}};
        const ResolvedConfig one = resolve(c, Backend::Remote, caps);
        QVERIFY(one.maskedGpuNodes.isEmpty());
        QVERIFY(buildDockerRunArgv(one).filter(QStringLiteral("/dev/null:")).isEmpty());
    }

    // Venus: the NVIDIA node is deliberately a second GPU — exempt from masking; a THIRD GPU still
    // masks.
    void venusLeavesItsNvidiaNodeUnmasked() {
        SKIP_ON_WINDOWS("venus is bare only, and Windows has no bare");
        HostCapabilities caps;
        caps.renderNodes = {RenderNode{QStringLiteral("/dev/dri/renderD129"),
                                       QStringLiteral("xe"), QStringLiteral("/dev/dri/card0")},
                            RenderNode{QStringLiteral("/dev/dri/renderD128"),
                                       QStringLiteral("nvidia"), QStringLiteral("/dev/dri/card1")},
                            RenderNode{QStringLiteral("/dev/dri/renderD130"),
                                       QStringLiteral("radeon"), QStringLiteral("/dev/dri/card2")}};
        caps.hostRenderNode = QStringLiteral("/dev/dri/renderD129");
        caps.hostRenderDriver = QStringLiteral("xe");
        caps.hostNvidiaRenderNode = QStringLiteral("/dev/dri/renderD128");
        RemoraConfig v;
        v.gpu.mode = GpuMode::Host;
        v.gpu.venus = true;
        const ResolvedConfig rv = resolve(v, Backend::Bare, caps);
        QVERIFY(!rv.maskedGpuNodes.contains(QStringLiteral("/dev/dri/renderD128")));
        QVERIFY(rv.maskedGpuNodes.contains(QStringLiteral("/dev/dri/renderD130")));
        QVERIFY(rv.maskedGpuNodes.contains(QStringLiteral("/dev/dri/card2")));
    }

    void resolverVaEncodeFollowsSelectedGpu() {
        const RenderNode encode{QStringLiteral("/dev/dri/renderD128"), QStringLiteral("amdgpu")};
        const RenderNode decode{QStringLiteral("/dev/dri/renderD129"), QStringLiteral("nvidia")};
        for (const Backend backend : {Backend::Bare, Backend::Remote}) {
            HostCapabilities caps;
            caps.renderNodes = {encode, decode};
            caps.hostRenderNode = encode.node;
            caps.hostRenderDriver = encode.driver;
            RemoraConfig c;
            c.gpu.mode = GpuMode::Host;
            c.mirror.videoCodec = QStringLiteral("h265");
            c.gpu.gpuNode = decode.node;
            c.gpu.gpuDriver = encode.driver;
            const auto byNode = resolve(c, backend, caps);
            QVERIFY(byNode.gpuNode == c.gpu.gpuNode);
            QCOMPARE(byNode.videoCodec, QStringLiteral("h264"));
            QVERIFY(byNode.videoCodecFallback.value_or(QString())
                        .contains(QStringLiteral("'nvidia'")));
            QVERIFY(byNode.vaEncodeUnusable);

            c.gpu.vaDriver = QStringLiteral("iHD");
            const auto overridden = resolve(c, backend, caps);
            QCOMPARE(overridden.videoCodec, QStringLiteral("h265"));
            QVERIFY(!overridden.videoCodecFallback.has_value());
            QVERIFY(!overridden.vaEncodeUnusable);

            caps.renderNodes = {decode, encode};
            caps.hostRenderNode = decode.node;
            caps.hostRenderDriver = decode.driver;
            c.gpu.gpuNode.reset();
            c.gpu.vaDriver.reset();
            const auto byDriver = resolve(c, backend, caps);
            QVERIFY(byDriver.gpuNode == std::optional<QString>(encode.node));
            QCOMPARE(byDriver.videoCodec, QStringLiteral("h265"));
            QVERIFY(!byDriver.videoCodecFallback.has_value());
            QVERIFY(!byDriver.vaEncodeUnusable);

            c.gpu.gpuDriver.reset();
            const auto automatic = resolve(c, backend, caps);
            QCOMPARE(automatic.videoCodec, QStringLiteral("h264"));
            QVERIFY(automatic.videoCodecFallback == byNode.videoCodecFallback);
            QVERIFY(automatic.vaEncodeUnusable);
        }
    }

    void resolverVaEncodeHandlesUnmatchedGpuSelections() {
        const RenderNode decode{QStringLiteral("/dev/dri/renderD129"), QStringLiteral("nvidia")};
        HostCapabilities caps;
        caps.hostRenderNode = decode.node;
        caps.hostRenderDriver = decode.driver;
        caps.renderNodes = {decode};
        RemoraConfig c;
        c.gpu.mode = GpuMode::Host;
        c.mirror.videoCodec = QStringLiteral("h265");

        for (const QString &node : {QStringLiteral(""), decode.node + QStringLiteral("0"),
                                    decode.node + QStringLiteral("\n")}) {
            c.gpu.gpuNode = node;
            const auto unmatched = resolve(c, Backend::Remote, caps);
            QCOMPARE(unmatched.videoCodec, QStringLiteral("h265"));
            QVERIFY(!unmatched.videoCodecFallback.has_value());
            QVERIFY(!unmatched.vaEncodeUnusable);
        }
        c.gpu.gpuNode = decode.node;
        caps.renderNodes.clear();
        const auto firstPick = resolve(c, Backend::Remote, caps);
        QCOMPARE(firstPick.videoCodec, QStringLiteral("h264"));
        QVERIFY(firstPick.vaEncodeUnusable);

        c.gpu.gpuNode.reset();
        caps.hostRenderDriver.reset();
        const auto unknown = resolve(c, Backend::Remote, caps);
        QCOMPARE(unknown.videoCodec, QStringLiteral("h265"));
        QVERIFY(!unknown.videoCodecFallback.has_value());
        QVERIFY(!unknown.vaEncodeUnusable);

        c.gpu.gpuDriver = QStringLiteral("amdgpu-extra");
        const auto unrecognized = resolve(c, Backend::Remote, caps);
        QVERIFY(!unrecognized.gpuNode.has_value());
        QCOMPARE(unrecognized.videoCodec, QStringLiteral("h264"));
        QVERIFY(unrecognized.videoCodecFallback.value_or(QString())
                    .contains(QStringLiteral("'amdgpu-extra'")));
        QVERIFY(unrecognized.vaEncodeUnusable);

        const auto unprobed = resolve(c, Backend::Remote);
        QCOMPARE(unprobed.videoCodec, QStringLiteral("h265"));
        QVERIFY(!unprobed.videoCodecFallback.has_value());
        QVERIFY(!unprobed.vaEncodeUnusable);
    }

    void resolverGpuDriverSelectsAmongNodes() {
        HostCapabilities caps;
        caps.renderNodes = {RenderNode{QStringLiteral("/dev/dri/renderD129"), QStringLiteral("xe")},
                            RenderNode{QStringLiteral("/dev/dri/renderD130"),
                                       QStringLiteral("amdgpu")}};
        caps.hostRenderNode = QStringLiteral("/dev/dri/renderD129");  // the probe's first pick
        caps.hostRenderDriver = QStringLiteral("xe");
        RemoraConfig c;
        c.gpu.mode = GpuMode::Host;
        // auto: first pick, xe rules
        QCOMPARE(*resolve(c, Backend::Bare, caps).gpuNode, QStringLiteral("/dev/dri/renderD129"));
        QCOMPARE(*resolve(c, Backend::Bare, caps).gralloc, QStringLiteral("minigbm_intel"));
        // select amdgpu: its node, the cros gralloc, radeonsi VA — the rules follow the pick
        c.gpu.gpuDriver = QStringLiteral("amdgpu");
        const ResolvedConfig amd = resolve(c, Backend::Bare, caps);
        QCOMPARE(*amd.gpuNode, QStringLiteral("/dev/dri/renderD130"));
        QCOMPARE(*amd.gralloc, QStringLiteral("cros"));
        QCOMPARE(*amd.vaDriver, QStringLiteral("radeonsi"));
        // exact node still beats the driver pick — and gets ITS driver's rules via the node list
        c.gpu.gpuNode = QStringLiteral("/dev/dri/renderD129");
        const ResolvedConfig exact = resolve(c, Backend::Bare, caps);
        QCOMPARE(*exact.gpuNode, QStringLiteral("/dev/dri/renderD129"));
        QCOMPARE(*exact.gralloc, QStringLiteral("minigbm_intel"));
        QVERIFY(!exact.vaDriver.has_value());  // xe = iHD = the image default, nothing emitted
        // a requested driver with no live node: node stays unset (preflight names it), and the
        // rules still follow the REQUEST rather than silently reverting to another GPU's
        RemoraConfig gone;
        gone.gpu.mode = GpuMode::Host;
        gone.gpu.gpuDriver = QStringLiteral("amdgpu");
        HostCapabilities xeOnly;
        xeOnly.renderNodes = {
            RenderNode{QStringLiteral("/dev/dri/renderD129"), QStringLiteral("xe")}};
        xeOnly.hostRenderNode = QStringLiteral("/dev/dri/renderD129");
        xeOnly.hostRenderDriver = QStringLiteral("xe");
        const ResolvedConfig g = resolve(gone, Backend::Bare, xeOnly);
        QVERIFY(!g.gpuNode.has_value());
        QVERIFY(!g.gralloc.has_value());
        QCOMPARE(*g.vaDriver, QStringLiteral("radeonsi"));
    }

    // bd remora-4ei.9 — host cameras into the bare container. The PRIVACY GATE is the point
    // under test: auto passes the live-probed nodes ONLY when the profile opted into the
    // camera_v4l2 feature; no feature = no camera reaches a container nobody asked to have one.
    // An explicit list is exact, and an explicitly EMPTY list is "off", not "auto".
    void resolverCameraDevicesAreFeatureGated() {
        HostCapabilities caps;
        caps.videoNodes = {QStringLiteral("/dev/video0"), QStringLiteral("/dev/video1")};
        RemoraConfig c;
        QVERIFY(resolve(c, Backend::Bare, caps).cameraDevices.isEmpty());  // no feature
        c.image.features = QStringList{QStringLiteral("camera_v4l2")};
        QCOMPARE(resolve(c, Backend::Bare, caps).cameraDevices, caps.videoNodes);  // auto
        c.input.cameraDevices = QStringList{QStringLiteral("/dev/video1")};  // exact
        QCOMPARE(resolve(c, Backend::Bare, caps).cameraDevices,
                 QStringList{QStringLiteral("/dev/video1")});
        c.input.cameraDevices = QStringList{};  // explicitly OFF beats the feature's auto
        QVERIFY(resolve(c, Backend::Bare, caps).cameraDevices.isEmpty());
    }

    void bareCameraDevicesReachDockerArgv() {
        ResolvedConfig c = bareCfg();
        c.cameraDevices = {QStringLiteral("/dev/video0"), QStringLiteral("/dev/video2")};
        const QStringList argv = buildDockerRunArgv(c);
        QVERIFY(argv.contains(QStringLiteral("/dev/video0:/dev/video0")));
        QVERIFY(argv.contains(QStringLiteral("/dev/video2:/dev/video2")));
        // absent = absent: no camera token of any kind without a resolved device
        c.cameraDevices.clear();
        for (const QString &a : buildDockerRunArgv(c))
            QVERIFY(!a.contains(QLatin1String("/dev/video")));
    }

    // bd remora-6279 — the trimmed cpufreq view. ON by default, because a desktop's topology is
    // not a neutral truth to pass through: 24 policies overran TikTok's 16-slot per-cluster table
    // by 640 bytes (bd remora-e5x.28), and fixed tables sized for phones are ordinary in native
    // Android code. Off is expressible for measuring the host's own cpufreq from the guest.
    void resolverCpufreqTopologyDefaultsOn() {
        RemoraConfig c;
        QVERIFY(resolve(c, Backend::Bare).cpufreqTopology);   // unset ⇒ on
        QVERIFY(resolve(c, Backend::Remote).cpufreqTopology);  // …on both backends
        c.input.cpufreqTopology = false;
        QVERIFY(!resolve(c, Backend::Bare).cpufreqTopology);
        c.input.cpufreqTopology = true;
        QVERIFY(resolve(c, Backend::Bare).cpufreqTopology);
    }

    void bareCpufreqTopologyReachesDockerArgv() {
        ResolvedConfig c = bareCfg();
        c.cpufreqDir = QStringLiteral("/home/u/.cache/remora/cpufreq-remora-x");
        const QStringList argv = buildDockerRunArgv(c);
        QVERIFY(argv.contains(QStringLiteral(
            "/home/u/.cache/remora/cpufreq-remora-x:/sys/devices/system/cpu/cpufreq:ro")));
        // ABSENT IS ABSENT, and this is the case that matters most: the flag alone must never
        // emit a bind, because the directory is generated by the deploy chain and a bind to a
        // path nothing generated is answered by docker with an EMPTY directory — a container
        // seeing zero cpu clusters, which is worse than the 24 this feature exists to trim.
        c.cpufreqDir.clear();
        for (const QString &a : buildDockerRunArgv(c))
            QVERIFY2(!a.contains(QLatin1String("cpu/cpufreq")), qPrintable(a));
    }

    // The generator is shell that runs on the DOCKER host, so it is golden-tested like every
    // other command this file builds. Pins the contract rather than the text: cluster by max
    // frequency, name by lowest CPU, stage both paths before touching the bound policies.
    void cpufreqTopologyCommandIsSafeToRerun() {
        const QString cmd = buildCpufreqTopologyCmd(QStringLiteral("/c/cpufreq-x"));
        QVERIFY(cmd.contains(QStringLiteral("/sys/devices/system/cpu/cpufreq")));  // the source
        QVERIFY(cmd.contains(QStringLiteral("out=/c/cpufreq-x")));                 // the target
        QVERIFY(buildCpufreqTopologyCmd(QStringLiteral("~/.cache/cpufreq-x"))
                    .contains(QStringLiteral("out=~/.cache/cpufreq-x")));  // remote sh expands ~
        // clustered by max frequency, deduplicated and ordered fastest-first
        QVERIFY(cmd.contains(QStringLiteral("cpuinfo_max_freq")));
        QVERIFY(cmd.contains(QStringLiteral("sort -run")));
        QVERIFY(cmd.contains(QStringLiteral("sort -nu \"$tmp/$f.cpus\"")));
        QVERIFY(cmd.contains(QStringLiteral("lo=$1")));
        QVERIFY(cmd.contains(QStringLiteral("d=\"$tmp/policy$lo\"")));
        // THE DIRECTORY'S INODE MUST SURVIVE. A bind mount resolves to the inode, not the path,
        // so replacing the directory (sibling + mv) leaves a RUNNING container bound to the one
        // moved aside — and removing that empties its view to zero policies mid-session. Found on
        // the first live deploy, where host-prereqs regenerates while the old container is up.
        QVERIFY2(!cmd.contains(QStringLiteral("mv \"$tmp\" \"$out\"")),
                 "regeneration replaces the directory — a live mount would be left behind");
        QVERIFY2(!cmd.contains(QStringLiteral("$out.new")), qPrintable(cmd));
        QVERIFY(!cmd.contains(QStringLiteral("rm -rf \"$out\"")));
        QVERIFY(cmd.contains(QStringLiteral("mktemp -d \"$out/.cpufreq.")));
        QVERIFY(cmd.contains(QStringLiteral("trap 'rm -rf \"$tmp\"")));
        // Copy every readable attribute, checking the copy and the staged membership before
        // counting the policy as kept. A blind cp -a fails on root-only attributes in sysfs.
        QVERIFY(cmd.contains(QStringLiteral("for p in \"$src\"/policy*")));
        QVERIFY(cmd.contains(QStringLiteral("for b in $policies")));
        QVERIFY(cmd.contains(QStringLiteral("for file in \"$1\"/*")));
        QVERIFY(cmd.contains(QStringLiteral("[ -r \"$file\" ] || continue")));
        QVERIFY(cmd.contains(QStringLiteral("cp -f \"$file\" \"$dest\" || fail")));
        const auto copy = cmd.indexOf(QStringLiteral("copy_policy \"$src/$b\" \"$tmp/$b\""));
        const auto checked = cmd.indexOf(QStringLiteral("members \"$tmp/$b\""));
        const auto copied = cmd.indexOf(QStringLiteral("keep=\"$keep $b\""));
        QVERIFY(copy >= 0 && copy < checked && checked < copied);
        // …and stale policies are removed only AFTER the wanted ones exist, so a reader caught
        // mid-regeneration sees a superset, never an empty directory.
        const auto clustered = cmd.indexOf(QStringLiteral("keep=\"$keep policy$lo\""));
        const auto guard = cmd.indexOf(QStringLiteral("[ -n \"$keep\" ] || fail"));
        const auto publish = cmd.indexOf(QStringLiteral("publish \"$tmp/$b\" \"$out/$b\""));
        const auto prune = cmd.indexOf(QStringLiteral("rm -rf \"$d\""));
        QVERIFY(clustered >= 0 && clustered < guard && copied < guard);
        QVERIFY(guard < publish && publish < prune);
        QVERIFY(cmd.contains(QStringLiteral("[ -n \"$found\" ] || rm -rf \"$d\"")));
        // membership comes from related_cpus, which unlike affected_cpus includes offline CPUs
        QVERIFY(cmd.contains(QStringLiteral("cat \"$1/related_cpus\"")));
        // CPU COUNT IS NOT TOUCHED: nothing here may write to the cpu[0-9]* enumeration, which
        // stays honest so nproc and every scheduler decision keep seeing the real machine.
        QVERIFY2(!cmd.contains(QStringLiteral("/sys/devices/system/cpu/cpu0")), qPrintable(cmd));
        QCOMPARE(cmd.count(QStringLiteral("/sys/devices/system/cpu/")), 1);
    }

    void virglMirrorOnlyPrimaryRequiresGuestEncoding() {
        ResolvedConfig c = bareCfg();
        c.gpuMode = GpuMode::Host;
        c.useCodec2 = true;
        c.vaDriver = QStringLiteral("virtio_gpu");
        c.venus = false;
        c.hostEncode = false;
        const auto mirrorOnly = QStringLiteral("androidboot.remora_mirror_only=1");
        QVERIFY(buildBootArgs(c).contains(mirrorOnly));
        c.hostEncode = true;
        QVERIFY(!buildBootArgs(c).contains(mirrorOnly));
        c.hostEncode = false;
        c.venus = true;
        QVERIFY(!buildBootArgs(c).contains(mirrorOnly));
        c.venus = false;
        c.vaDriver = QStringLiteral("radeonsi");
        QVERIFY(!buildBootArgs(c).contains(mirrorOnly));
    }

    // The Codec2 pipeline allocates from the host's DMA-BUF system heap (/dev/dma_heap/system).
    // The deploy argv names no mapping for it: the heap reaches the container ONLY because the
    // container runs --privileged, which exposes the host's /dev. Pinned so that dropping the
    // privileged flag cannot pass unnoticed: it would take the heap with it, and an explicit
    // --device for the heap would have to arrive in the same change. Local and remote run the
    // same argv (the remote arm only joins it into the ssh command line), so both are pinned here.
    void codec2DmaHeapReachesContainerThroughPrivilegedOnly() {
        ResolvedConfig c = bareCfg();
        c.gpuMode = GpuMode::Host;
        c.gpuNode = QString("/dev/dri/renderD128");
        c.vaDriver = QString("iHD");
        c.useCodec2 = true;
        const QStringList local = buildDockerRunArgv(c);

        // the mechanism: --privileged, in the run prefix, ahead of the image and its boot args
        QCOMPARE(local.mid(0, 4), (QStringList{"docker", "run", "-d", "--privileged"}));
        QCOMPARE(local.count(QStringLiteral("--privileged")), 1);
        QVERIFY(local.indexOf(QStringLiteral("--privileged")) < local.indexOf(c.imageTag));
        QVERIFY(local.contains(QStringLiteral("androidboot.use_remora_c2=1")));

        // …and no explicit mapping: no argument mentions the heap, and the only --device is the
        // resolved GPU node.
        for (const QString &a : local)
            QVERIFY2(!a.contains(QStringLiteral("dma_heap")), qPrintable(a));
        QStringList devices;
        for (int i = 0; i + 1 < local.size(); ++i)
            if (local.at(i) == QLatin1String("--device")) devices << local.at(i + 1);
        QCOMPARE(devices, (QStringList{"/dev/dri/renderD128:/dev/dri/renderD128"}));

        // remote: the very same argv, so the same privileged route on the docker host
        ResolvedConfig r = c;
        r.backend = Backend::Remote;
        QCOMPARE(buildDockerRunArgv(r), local);
        QVERIFY(buildDockerRunArgv(r).join(QLatin1Char(' '))
                    .startsWith(QStringLiteral("docker run -d --privileged ")));
    }

    void bareVaDriverReachesBootArgs() {
        ResolvedConfig c = bareCfg();
        c.gpuMode = GpuMode::Host;
        c.gpuNode = QString("/dev/dri/renderD129");
        c.vaDriver = QString("radeonsi");
        QVERIFY(buildDockerRunArgv(c)
                    .contains("androidboot.va_driver=radeonsi"));
        // absent = absent, the anti-stale-bake shape: the .rc default (iHD) must apply untouched
        c.vaDriver.reset();
        for (const QString &a : buildDockerRunArgv(c))
            QVERIFY(!a.startsWith("androidboot.va_driver="));
    }

    // bd remora-4ei.56 — the NVIDIA Venus stack. Every piece below is load-bearing: the guest
    // reaches NVIDIA ONLY through the socket, so a missing mount is a silently SwiftShader'd
    // container rather than a loud failure.
    void bareVenusEmitsSocketLibsAndBuildProp() {
        ResolvedConfig c = bareCfg();
        c.gpuMode = GpuMode::Host;
        c.gpuNode = QString("/dev/dri/renderD129");   // xe — gbm + the VAAPI encoder open this
        c.gralloc = QString("minigbm_gbm_mesa");
        c.venus = true;
        c.venusNode = QString("/dev/dri/renderD128");  // nvidia
        c.venusSocketDir = QString("/home/u/.cache/remora/venus");
        c.venusLibDir = QString("/home/u/.local/share/remora/venus/guest-libs");
        c.buildPropOverlay = QString("/home/u/.cache/remora/venus-build.prop-img");
        const QStringList argv = buildDockerRunArgv(c);
        // BOTH nodes: NVIDIA renders, but the Intel node is what gbm and the encoder open.
        QVERIFY(argv.contains("/dev/dri/renderD129:/dev/dri/renderD129"));
        QVERIFY(argv.contains("/dev/dri/renderD128:/dev/dri/renderD128"));
        // The socket DIRECTORY, not the socket file — the server recreates that inode on restart.
        QVERIFY(argv.contains("/home/u/.cache/remora/venus:/dev/venus"));
        // The container-side path is pinned by mesa.vtest.socket.name in the generated build.prop,
        // so /dev/venus here and that prop must move together or Vulkan finds nothing.
        for (const auto &lib : venusGuestLibs())
            QVERIFY(argv.contains(QStringLiteral("/home/u/.local/share/remora/venus/guest-libs/%1:%2:ro")
                                      .arg(lib.first, lib.second)));
        QVERIFY(argv.contains(
            "/home/u/.cache/remora/venus-build.prop-img:/vendor/build.prop:ro"));
        QVERIFY(argv.contains("androidboot.remora_gralloc=minigbm_gbm_mesa"));
    }

    // venus=false must leave the vector byte-identical to a box where the feature does not exist.
    void bareVenusOffEmitsNothing() {
        ResolvedConfig c = bareCfg();
        c.gpuMode = GpuMode::Host;
        c.gpuNode = QString("/dev/dri/renderD129");
        c.gralloc = QString("minigbm_intel");
        // Populated but disabled: a stale profile must not leak mounts just because paths resolved.
        c.venus = false;
        c.venusNode = QString("/dev/dri/renderD128");
        c.venusSocketDir = QString("/home/u/.cache/remora/venus");
        c.venusLibDir = QString("/home/u/.local/share/remora/venus/guest-libs");
        c.buildPropOverlay = QString("/home/u/.cache/remora/venus-build.prop-img");
        const QStringList argv = buildDockerRunArgv(c);
        for (const QString &a : argv) {
            QVERIFY(!a.contains("/dev/venus"));
            QVERIFY(!a.contains("guest-libs"));
            QVERIFY(!a.contains("venus-build.prop"));
            QVERIFY(!a.contains("renderD128"));
        }
    }

    // bd remora-e5x.33 — gpu_mode=guest carries the build.prop overlay bind WITHOUT any of the
    // venus mounts: the image bakes ro.hardware.vulkan=intel, ro.* is first-wins over
    // gpu_setup_guest's setprop, and a host with no Intel GPU then loops SurfaceFlinger in
    // chooseEglConfig. The overlay is the only extra mount software rendering needs.
    void guestModeEmitsBuildPropOverlayAlone() {
        ResolvedConfig c = bareCfg();
        c.gpuMode = GpuMode::Guest;
        c.venus = false;
        c.buildPropOverlay = QString("/home/u/.cache/remora/guest-build.prop-img");
        const QStringList argv = buildDockerRunArgv(c);
        QVERIFY(argv.contains(
            "/home/u/.cache/remora/guest-build.prop-img:/vendor/build.prop:ro"));
        for (const QString &a : argv) {
            QVERIFY(!a.contains("/dev/venus"));
            QVERIFY(!a.contains("guest-libs"));
        }
        // …and host mode with no venus must not emit a bind even if the path is populated —
        // the same no-leak rule bareVenusOffEmitsNothing pins for the venus mounts.
        ResolvedConfig h = bareCfg();
        h.gpuMode = GpuMode::Host;
        h.venus = false;
        h.buildPropOverlay = QString("/home/u/.cache/remora/guest-build.prop-img");
        for (const QString &a : buildDockerRunArgv(h))
            QVERIFY(!a.contains("build.prop"));
    }

    // bd remora-4ei.59 — the netfix pair must ride in as read-only bind mounts. A post-boot
    // `docker cp` cannot work: init remounts the container rootfs read-only, and cp has to create
    // a .pivot_root dir at the rootfs root, so it fails for every destination path.
    // bd remora-4u4.3 — the destination is /remora, and must stay OUTSIDE /data: init's
    // use_overlayfs overlay covers /data and overlay layers do not traverse mounts, so a
    // destination beneath /data is shadowed and adb can never be wired.
    void bareNetfixPairBindMountedReadOnly() {
        ResolvedConfig c = bareCfg();
        c.netfixFwdPath = QString("/opt/remora/vendor/native/fwd");
        c.netfixScriptPath = QString("/opt/remora/vendor/container-scripts/remora-netfix.sh");
        const QStringList argv = buildDockerRunArgv(c);
        QVERIFY(argv.contains("/opt/remora/vendor/native/fwd:/remora/fwd:ro"));
        QVERIFY(argv.contains(
            "/opt/remora/vendor/container-scripts/remora-netfix.sh:/remora/netfix.sh:ro"));
        // the invariant that replaced "must be a sub-bind of /data": no netfix destination may
        // live under /data, with or without overlayfs.
        for (const QString &a : argv) QVERIFY(!a.contains(":/data/local/tmp/"));
    }

    // bd remora-yn4 — the forwarder's init service. Its destination is the ONE netfix-related
    // bind that may NOT be /remora: Android init only parses .rc files from the partitions' own
    // init directories, so anywhere else and it is simply never read. Mounting it is what makes a
    // container restarted OUTSIDE Remora come back with a working forwarder — previously such a
    // container came back with Android healthy, no fwd, and adb dead until the next deploy, which
    // nothing in Remora could notice because Remora was not running.
    void bareForwarderInitServiceBindMountedIntoVendorInit() {
        ResolvedConfig c = bareCfg();
        c.netfixInitRcPath = QString("/opt/remora/vendor/container-scripts/remora-fwd.rc");
        const QStringList argv = buildDockerRunArgv(c);
        QVERIFY(argv.contains("/opt/remora/vendor/container-scripts/remora-fwd.rc"
                              ":/vendor/etc/init/remora-fwd.rc:ro"));
        // Read-only like every other helper bind, and NOT under /data — the overlayfs overlay
        // would shadow it there exactly as it would the netfix pair.
        for (const QString &a : argv)
            if (a.contains("remora-fwd.rc")) {
                QVERIFY(a.endsWith(":ro"));
                QVERIFY(!a.contains(":/data/"));
            }
        // Unset stays unset: a profile with no init .rc resolved must emit no such bind, or docker
        // would create an empty DIRECTORY at the source path and init would parse nothing.
        ResolvedConfig none = bareCfg();
        for (const QString &a : buildDockerRunArgv(none)) QVERIFY(!a.contains("remora-fwd.rc"));
    }

    // bd remora-emoe phase 2 — the composer publishes composed frames to the host encoder, and BOTH
    // halves must ride the same argv or the feature is silently half-present: the container needs
    // the socket's DIRECTORY bound (a file bind cannot survive the encoder recreating the inode,
    // the same trap the venus bind's comment records) and the HAL needs to be told where it landed.
    // The two are separate lines in separate blocks, which is exactly how one gets dropped.
    void hostEncodeBindsTheFrameSocketDirAndTellsTheComposer() {
        ResolvedConfig c = bareCfg();
        c.hostEncode = true;
        c.containerName = QString("remora-a17");
        c.hostEncodeFrameSocket = QString("/tmp/remora-frames-remora-a17/frame.sock");
        const QStringList argv = buildDockerRunArgv(c);
        QVERIFY(argv.contains("/tmp/remora-frames-remora-a17:/dev/remora-frames"));
        QVERIFY(argv.contains("androidboot.remora_frame_socket=/dev/remora-frames/frame.sock"));
        // The container-side path the HAL is told must be INSIDE the directory the argv bound, or
        // the composer connects to nothing and the failure is a silently black compose mode.
        QVERIFY(argv.contains("androidboot.remora_frame_socket=/dev/remora-frames/frame.sock")
                && argv.contains("/tmp/remora-frames-remora-a17:/dev/remora-frames"));
        // …and neither appears when host encode is off, so an ordinary profile's argv is untouched.
        ResolvedConfig off = bareCfg();
        for (const QString &a : buildDockerRunArgv(off)) {
            QVERIFY(!a.contains("remora-frames"));
            QVERIFY(!a.contains("remora_frame_socket"));
        }
    }

    // bd remora-28ix.4 — the androidboot.remora_* namespace adapter rides the forwarder's road:
    // bound into /vendor/etc/init by the SAME argv that emits the remora_* boot args, so no
    // reachable deploy pairs the new names with an image that cannot read them.
    void bootPropsShimBindMountedIntoVendorInit() {
        ResolvedConfig c = bareCfg();
        c.propsInitRcPath = QString("/opt/remora/vendor/container-scripts/remora.props.rc");
        const QStringList argv = buildDockerRunArgv(c);
        QVERIFY(argv.contains("/opt/remora/vendor/container-scripts/remora.props.rc"
                              ":/vendor/etc/init/remora.props.rc:ro"));
        for (const QString &a : argv)
            if (a.contains("remora.props.rc")) {
                QVERIFY(a.endsWith(":ro"));
                QVERIFY(!a.contains(":/data/"));
            }
        ResolvedConfig none = bareCfg();
        for (const QString &a : buildDockerRunArgv(none)) QVERIFY(!a.contains("remora.props.rc"));
    }

    // REPLACED (bd remora-28ix.4 step 4). This used to require a stanza in
    // remora.props.rc for EVERY emitted androidboot.remora_* key, because the file was an ADAPTER:
    // it mapped the new namespace onto the inherited names that in-image consumers still read, and
    // a key emitted with no stanza would have been silently dropped on the way in. That file is no
    // longer an adapter — its consumers left the image — and what survives in it are two stanzas
    // that set a DIFFERENT property from the one they match on, which no key-coverage rule can
    // describe. Requiring coverage now would demand inventing a name nothing reads for every key.
    //
    // The replacement contract is narrower and still catches the failure that mattered: the file
    // must do exactly its two derivations and must NOT have quietly regrown into a mapper.
    void bootPropsRcDerivesOnlyWhatCannotBeDeferred() {
        QFile rc(sourcePath(QStringLiteral("vendor"))
                 + QStringLiteral("/container-scripts/remora.props.rc"));
        QVERIFY(rc.open(QIODevice::ReadOnly));
        const QString shim = QString::fromUtf8(rc.readAll());

        // lcd_density cannot be deferred to another early-init action: init matches all early-init
        // property actions when the event is dequeued, before any of their commands run, so a
        // setprop here cannot arm one elsewhere. It has to be derived in the same action.
        QVERIFY(shim.contains(QStringLiteral("property:ro.boot.remora_dpi=*")));
        QVERIFY(shim.contains(QStringLiteral("setprop ro.sf.lcd_density ${ro.boot.remora_dpi}")));
        // the ICD is a per-deploy fact, so it arrives as a boot arg and lands here (bd remora-xqt1)
        QVERIFY(shim.contains(QStringLiteral("property:ro.boot.remora_vulkan=*")));
        QVERIFY(shim.contains(QStringLiteral("setprop ro.hardware.vulkan ${ro.boot.remora_vulkan}")));

        // NOT A MAPPER ANY MORE: no stanza may set a pre-migration name. This is the regression
        // guard — reintroducing one revives two properties for every one, and a second name that
        // nothing reads is exactly what step 4 removed.
        for (const QString &line : shim.split(QLatin1Char('\n'))) {
            if (line.trimmed().startsWith(QLatin1Char('#'))) continue;
            for (const QString &name : forbiddenNames())
                QVERIFY2(!line.contains(name, Qt::CaseInsensitive), qPrintable(line));
        }
        // and it stays byte-identical on both delivery roads (bake + bind-mount)
        QFile baked(sourcePath(QStringLiteral("vendor"))
                    + QStringLiteral("/source-build/vendor-remora/remora.props.rc"));
        QVERIFY(baked.open(QIODevice::ReadOnly));
        QCOMPARE(QString::fromUtf8(baked.readAll()), shim);
    }

    // bd remora-yr31 — the in-container adb forwarder is wired up from four places that nothing
    // tied together: the host publishes containerAdbPort, buildDockerRunArgv mounts the binary,
    // remora-fwd.rc and remora-netfix.sh each run it with a listen port, and the probe reads the
    // init service's state by name. A drift on any side publishes a port nothing listens on, or
    // starts and probes a service that does not exist. Expected values come from resolve() and
    // the argv, never from literals, so a change on either side fails here.
    void fwdRcAndNetfixMatchResolverAndMount() {
        const auto readSource = [](const QString &rel) {
            QFile f(sourcePath(rel));
            if (!f.open(QIODevice::ReadOnly)) return QString();
            return QString::fromUtf8(f.readAll());
        };
        const QString rc = readSource(QStringLiteral("vendor/container-scripts/remora-fwd.rc"));
        const QString netfix =
            readSource(QStringLiteral("vendor/container-scripts/remora-netfix.sh"));
        const QString probe = readSource(QStringLiteral("src/engine/Probe.cpp"));
        QVERIFY2(!rc.isEmpty(), "remora-fwd.rc is missing or empty");
        QVERIFY2(!netfix.isEmpty(), "remora-netfix.sh is missing or empty");
        QVERIFY2(!probe.isEmpty(), "Probe.cpp is missing or empty");

        const auto codeLines = [](const QString &text) {
            QStringList out;
            for (const QString &line : text.split(QLatin1Char('\n')))
                if (!line.trimmed().isEmpty() && !line.trimmed().startsWith(QLatin1Char('#')))
                    out << line;
            return out;
        };

        // The container port the host publishes to must be the one fwd listens on, on both
        // backends (the container argv does not depend on which one it is).
        const int port = resolve(RemoraConfig{}, Backend::Bare).containerAdbPort;
        QCOMPARE(resolve(RemoraConfig{}, Backend::Remote).containerAdbPort, port);

        // Where the binary lands in the container, read off the argv's own -v for it.
        ResolvedConfig mounted = resolve(RemoraConfig{}, Backend::Bare);
        const QString hostFwd = QStringLiteral("/opt/remora/vendor/native/fwd");
        mounted.netfixFwdPath = hostFwd;
        const QStringList argv = buildDockerRunArgv(mounted);
        QString fwdDest;
        for (qsizetype i = 0; i + 1 < argv.size(); ++i) {
            if (argv[i] != QStringLiteral("-v")) continue;
            const QStringList parts = argv[i + 1].split(QLatin1Char(':'));
            if (parts.size() >= 2 && parts[0] == hostFwd) {
                QVERIFY2(fwdDest.isEmpty(), "fwd is mounted twice");
                fwdDest = parts[1];
            }
        }
        QVERIFY2(!fwdDest.isEmpty(), qPrintable(argv.join(QLatin1Char(' '))));

        // remora-fwd.rc: every line that runs fwd runs the mounted path, listening on `port`.
        // A run line is a path ending in /fwd followed by two numeric arguments.
        static const QRegularExpression rcRun(
            QStringLiteral("exec\\s+(\\S+/fwd)\\s+(\\d+)\\s+(\\d+)(?:\\s|\"|$)"));
        static const QRegularExpression svcDecl(QStringLiteral("^service\\s+(\\S+)\\s"));
        QString svc;
        int rcRuns = 0;
        for (const QString &line : codeLines(rc)) {
            const auto m = rcRun.match(line);
            if (!m.hasMatch()) continue;
            ++rcRuns;
            QCOMPARE(m.captured(1), fwdDest);
            QCOMPARE(m.captured(2).toInt(), port);
            const auto s = svcDecl.match(line);
            QVERIFY2(s.hasMatch(), qPrintable(QStringLiteral("fwd runs outside a service: ") + line));
            QVERIFY2(svc.isEmpty() || svc == s.captured(1), qPrintable(line));
            svc = s.captured(1);
        }
        QCOMPARE(rcRuns, 1);

        // The service is `disabled` (no start with its class) and started on boot completion.
        // Sections are the unindented lines; their options and commands are indented beneath.
        QString section;
        bool disabled = false, bootStart = false;
        for (const QString &line : codeLines(rc)) {
            if (!line.front().isSpace()) {
                section = line.trimmed();
                continue;
            }
            const QStringList words = line.trimmed().split(QLatin1Char(' '), Qt::SkipEmptyParts);
            if (section.startsWith(QStringLiteral("service ") + svc + QLatin1Char(' '))
                && words == QStringList{QStringLiteral("disabled")})
                disabled = true;
            if (section.startsWith(QStringLiteral("on "))
                && section.split(QLatin1Char(' '), Qt::SkipEmptyParts)
                       .contains(QStringLiteral("property:sys.boot_completed=1"))
                && words == QStringList{QStringLiteral("start"), svc})
                bootStart = true;
        }
        QVERIFY2(disabled, qPrintable(QStringLiteral("service %1 is not disabled").arg(svc)));
        QVERIFY2(bootStart,
                 qPrintable(QStringLiteral("nothing starts %1 on sys.boot_completed").arg(svc)));

        // remora-netfix.sh: its fallback supervisor runs fwd on the same port, and the init path
        // starts the same service the rc declares.
        static const QRegularExpression shRun(QStringLiteral("/fwd\\\\?\"?\\s+(\\d+)\\s+(\\d+)\\b"));
        static const QRegularExpression ctlStart(
            QStringLiteral("setprop\\s+ctl\\.start\\s+([^\\s;&|]+)"));
        int shRuns = 0, shStarts = 0;
        for (const QString &line : codeLines(netfix)) {
            const auto m = shRun.match(line);
            if (m.hasMatch()) {
                ++shRuns;
                QCOMPARE(m.captured(1).toInt(), port);
            }
            for (auto it = ctlStart.globalMatch(line); it.hasNext();) {
                ++shStarts;
                QCOMPARE(it.next().captured(1), svc);
            }
        }
        QVERIFY2(shRuns >= 1, "remora-netfix.sh no longer runs fwd with a port");
        QVERIFY2(shStarts >= 1, "remora-netfix.sh no longer starts the fwd init service");

        // and the probe reads that service's state under the same name (a read, not a mention)
        const QRegularExpression svcProp(QStringLiteral("getprop\\s+init\\.svc\\.%1\\b")
                                             .arg(QRegularExpression::escape(svc)));
        QVERIFY2(svcProp.match(probe).hasMatch(),
                 qPrintable(QStringLiteral("Probe.cpp does not read init.svc.") + svc));
    }

    // The two halves of the boot-key contract: every ro.boot.<key> the image's own rc and sh files
    // read must be one buildBootArgs can emit as androidboot.<key>=. A key renamed on either side
    // otherwise turns its feature off at boot with nothing failing. Only the top-level rc/sh files
    // are read; the native modules in the subdirectories are out of scope.
    void bootKeysReadByVendorRemoraAreEmitted() {
        const QDir dir(sourcePath(QStringLiteral("vendor/source-build/vendor-remora")));
        QVERIFY2(dir.exists(), qPrintable(dir.path() + QStringLiteral(" does not exist")));
        const QFileInfoList files =
            dir.entryInfoList({QStringLiteral("*.rc"), QStringLiteral("*.sh")}, QDir::Files,
                              QDir::Name);
        QVERIFY2(!files.isEmpty(), qPrintable(dir.path() + QStringLiteral(" has no .rc/.sh files")));

        // key → the files that read it. '-' and '@' are legal in a property name, so they belong to
        // the key: cut there, a longer key would pass as the emitted one it starts with. ':' is
        // legal too but opens a default (${ro.boot.x:-y}). A match followed by '*' is a wildcard
        // (ro.boot.remora_*), not a key.
        static const QRegularExpression keyRe(QStringLiteral("ro\\.boot\\.([A-Za-z0-9_.@-]+)"));
        QMap<QString, QStringList> readers;
        for (const QFileInfo &fi : files) {
            QFile f(fi.filePath());
            QVERIFY2(f.open(QIODevice::ReadOnly), qPrintable(fi.filePath()));
            const QStringList lines = QString::fromUtf8(f.readAll()).split(QLatin1Char('\n'));
            for (const QString &line : lines) {
                if (line.trimmed().startsWith(QLatin1Char('#'))) continue;
                auto it = keyRe.globalMatch(line);
                while (it.hasNext()) {
                    const QRegularExpressionMatch m = it.next();
                    if (m.capturedEnd(0) < line.size() && line.at(m.capturedEnd(0)) == QLatin1Char('*'))
                        continue;
                    QString key = m.captured(1);
                    while (key.endsWith(QLatin1Char('.'))) key.chop(1);
                    if (key.isEmpty()) continue;
                    if (!readers[key].contains(fi.fileName())) readers[key] << fi.fileName();
                }
            }
        }
        QVERIFY2(!readers.isEmpty(),
                 qPrintable(dir.path() + QStringLiteral(": no ro.boot.<key> read by any .rc/.sh file")));

        // Every optional boot-arg field set, so every conditional key is on the list.
        ResolvedConfig c = bareCfg();
        c.gpuMode = GpuMode::Host;
        c.gpuNode = QStringLiteral("/dev/dri/renderD128");
        c.gralloc = QStringLiteral("minigbm_intel");
        c.hwcomposer = QStringLiteral("remora");
        c.vulkan = QStringLiteral("intel");
        c.fps = 60;
        c.useOverlayfs = true;
        c.useCodec2 = true;
        c.useMemfd = true;
        const QStringList args = buildBootArgs(c);

        QStringList missing;
        for (auto it = readers.cbegin(); it != readers.cend(); ++it) {
            const QString prefix = QStringLiteral("androidboot.") + it.key() + QLatin1Char('=');
            bool emitted = false;
            for (const QString &a : args) emitted = emitted || a.startsWith(prefix);
            if (!emitted)
                missing << QStringLiteral("ro.boot.%1 (read by %2)")
                               .arg(it.key(), it.value().join(QStringLiteral(", ")));
        }
        QVERIFY2(missing.isEmpty(),
                 qPrintable(QStringLiteral("the image reads boot keys buildBootArgs never emits: ")
                            + missing.join(QStringLiteral("; "))));
    }

    // bd remora-a766 — Android's init writes the HOST kernel's sysrq trigger when a shutdown goes
    // wrong (SIGTERM or SIGKILL to every process, read-only remount, a kernel crash). The props rc
    // is the file every deploy mounts, so it carries the mask: unconditional, at early-init, before
    // anything can fail. A property condition here would leave whatever image lacks the property
    // exposed.
    void containerMasksTheHostSysrqTrigger() {
        QFile rc(sourcePath(QStringLiteral("vendor"))
                 + QStringLiteral("/container-scripts/remora.props.rc"));
        QVERIFY(rc.open(QIODevice::ReadOnly));
        const QStringList lines = QString::fromUtf8(rc.readAll()).split(QLatin1Char('\n'));
        const qsizetype mount = lines.indexOf(
            QStringLiteral("    mount none /dev/.remora-sysrq /proc/sysrq-trigger bind"));
        QVERIFY2(mount > 1, "remora.props.rc no longer masks /proc/sysrq-trigger");
        // over a file init makes for it, in the same action — never /dev/null. A bind shares the
        // inode, and init.rc's post-fs chmod 0220 of the trigger then lands on /dev/null and
        // shuts every app and adb shell out of it.
        QCOMPARE(lines.at(mount - 1), QStringLiteral("    write /dev/.remora-sysrq 0"));
        QCOMPARE(lines.at(mount - 2), QStringLiteral("on early-init"));
        for (const QString &line : lines)
            if (!line.trimmed().startsWith(QLatin1Char('#')))
                QVERIFY2(!(line.contains(QStringLiteral("mount"))
                           && line.contains(QStringLiteral("/dev/null"))),
                         qPrintable(line));
        // and the mount that delivers it is in every deploy's argv (both backends set the path)
        RemoraConfig c;
        ResolvedConfig r = resolve(c, Backend::Bare);
        r.propsInitRcPath = QStringLiteral("/v/remora.props.rc");
        QVERIFY(buildDockerRunArgv(r).contains(
            QStringLiteral("/v/remora.props.rc:/vendor/etc/init/remora.props.rc:ro")));
    }

    // Remora is its own project and does not describe itself relative to another one: no source,
    // test, fixture or build file — the device agent's included — may carry forbiddenNames(), in
    // code, data or comments alike.
    void sourceTreeCarriesNoForbiddenNames() {
        const QString root = sourcePath(QString());
        QStringList files{root + QStringLiteral("/CMakeLists.txt")};
        for (const QString &sub :
             {QStringLiteral("src"), QStringLiteral("tests"), QStringLiteral("agent/src")}) {
            QDirIterator it(root + QLatin1Char('/') + sub, QDir::Files,
                            QDirIterator::Subdirectories);
            while (it.hasNext()) files << it.next();
        }
        QVERIFY2(files.size() > 20, "the walk did not find the source tree");
        for (const QString &path : files) {
            QFile f(path);
            QVERIFY2(f.open(QIODevice::ReadOnly), qPrintable(path));
            const QString text = QString::fromUtf8(f.readAll());
            for (const QString &name : forbiddenNames())
                QVERIFY2(!text.contains(name, Qt::CaseInsensitive),
                         qPrintable(path + QStringLiteral(" carries ") + name));
        }
    }

    // One shim, two delivery roads — the bind mount above, and the copy vendor/remora bakes into
    // the image (bd remora-28ix.4 R2).
    // They must stay BYTE-IDENTICAL: the mount SHADOWS the bake, so a divergence would ship
    // different behaviour depending on which image is underneath, invisibly — and the baked copy
    // is the one an image uses when something other than Remora starts it.
    void bootPropsShimBakeAndMountAreIdentical() {
        QFile mount(sourcePath(QStringLiteral("vendor"))
                    + QStringLiteral("/container-scripts/remora.props.rc"));
        QVERIFY(mount.open(QIODevice::ReadOnly));
        QFile baked(sourcePath(QStringLiteral("vendor"))
                    + QStringLiteral("/source-build/vendor-remora/remora.props.rc"));
        QVERIFY2(baked.open(QIODevice::ReadOnly),
                 "vendor/remora has no remora.props.rc — the image would boot with no boot-property "
                 "adapter at all whenever it is started outside Remora");
        QCOMPARE(QString::fromUtf8(mount.readAll()), QString::fromUtf8(baked.readAll()));
    }

    // bd remora-28ix.3 — the mirror agent rides both roads: the dex to /remora beside the netfix
    // pair, its init service to /vendor/etc/init beside the forwarder's. Same read-only mounts,
    // same not-under-/data rule, and the same all-or-nothing gate: an rc whose class path is
    // missing is a service init retries every 5s forever.
    void bareAgentDexAndInitServiceBindMounted() {
        ResolvedConfig c = bareCfg();
        c.agentDexPath = QString("/opt/remora/vendor/agent/agent.dex");
        c.agentInitRcPath = QString("/opt/remora/vendor/container-scripts/remora-agent.rc");
        const QStringList argv = buildDockerRunArgv(c);
        QVERIFY(argv.contains("/opt/remora/vendor/agent/agent.dex:/remora/agent.dex:ro"));
        QVERIFY(argv.contains("/opt/remora/vendor/container-scripts/remora-agent.rc"
                              ":/vendor/etc/init/remora-agent.rc:ro"));
        for (const QString &a : argv)
            if (a.contains("agent.dex") || a.contains("remora-agent.rc")) {
                QVERIFY(a.endsWith(":ro"));
                QVERIFY(!a.contains(":/data/"));
            }
        // Unbuilt agent: no binds at all, so docker cannot turn a missing source into an empty
        // directory mounted over the dex.
        ResolvedConfig none = bareCfg();
        for (const QString &a : buildDockerRunArgv(none)) {
            QVERIFY(!a.contains("agent.dex"));
            QVERIFY(!a.contains("remora-agent.rc"));
        }
    }

    // bd remora-28ix.3.4 — a baked-agent image rides with NO agent mounts, even though the host
    // paths resolved (the dex exists for the dev loop and for other, unbaked containers). The
    // baked rc already defines `service remora_agent`; init discards a second definition as a
    // duplicate, and which of the two it read first is a parse-order accident — so the dev dex
    // could silently shadow the jar the image shipped. The drop is keyed on the IMAGE, not on
    // what the host happens to have built.
    void bareAgentMountsDroppedWhenImageBakesAgent() {
        ResolvedConfig c = bareCfg();
        c.agentDexPath = QString("/opt/remora/vendor/agent/agent.dex");
        c.agentInitRcPath = QString("/opt/remora/vendor/container-scripts/remora-agent.rc");
        c.agentBaked = true;
        for (const QString &a : buildDockerRunArgv(c)) {
            QVERIFY(!a.contains("agent.dex"));
            QVERIFY(!a.contains("remora-agent.rc"));
        }
    }

    // The agent's init rc comes in a pair, one per delivery road: the bind-mounted rc beside the
    // dev dex, and the rc the image bakes beside the jar it built. The baked one says it is the
    // mounted one with only the class path changed; this holds it to that, and holds each class
    // path to what its road really puts there. A drift in any of them stops the agent starting on
    // one road while everything else stays green.
    static QStringList agentRcStanza(const QString &rel) {
        QFile f(sourcePath(rel));
        if (!f.open(QIODevice::ReadOnly)) return {};
        // init reads `#` at the start of a token as a comment to the end of the line.
        static const QRegularExpression comment(QStringLiteral("(^|\\s)#.*$"));
        QStringList lines;
        for (QString l : QString::fromUtf8(f.readAll()).split(QLatin1Char('\n'))) {
            l.remove(comment);
            l = l.trimmed();
            if (!l.isEmpty()) lines << l;
        }
        return lines;
    }
    static QStringList classPaths(const QStringList &lines) {
        static const QRegularExpression cp(QStringLiteral("(?:^|\\s)-Djava\\.class\\.path=(\\S*)"));
        QStringList out;
        for (const QString &l : lines)
            for (auto it = cp.globalMatch(l); it.hasNext();) out << it.next().captured(1);
        return out;
    }
    static QString bpModule(const QString &bp, const QString &type) {
        const QRegularExpression re(QStringLiteral("(?:^|\\n)\\s*%1\\s*\\{([^}]*)\\}")
                                        .arg(QRegularExpression::escape(type)));
        QStringList blocks;
        for (auto it = re.globalMatch(bp); it.hasNext();) blocks << it.next().captured(1);
        return blocks.size() == 1 ? blocks.first() : QString();
    }
    static QString bpField(const QString &block, const QString &key) {
        const QRegularExpression re(QStringLiteral("(?:^|\\n)\\s*%1\\s*:\\s*([^,\\n]+),?")
                                        .arg(QRegularExpression::escape(key)));
        const auto m = re.match(block);
        return m.hasMatch() ? m.captured(1).trimmed() : QString();
    }

    void agentInitRcPairMatchesBothRoads() {
        const QString mountRel = QStringLiteral("vendor/container-scripts/remora-agent.rc");
        const QString bakeDir = QStringLiteral("vendor/source-build/features/remora_agent");
        const QStringList mount = agentRcStanza(mountRel);
        const QStringList baked = agentRcStanza(bakeDir + QStringLiteral("/remora-agent.rc"));
        QVERIFY2(!mount.isEmpty(), "the bind-mount agent rc is missing or empty");
        QVERIFY2(!baked.isEmpty(), "the baked agent rc is missing or empty");

        // One service stanza each, and that one is remora_agent. init splits words on tabs too.
        static const QRegularExpression serviceLine(QStringLiteral("^service\\s"));
        static const QRegularExpression blank(QStringLiteral("\\s+"));
        for (const QStringList *rc : {&mount, &baked}) {
            const QStringList services = rc->filter(serviceLine);
            QCOMPARE(services.size(), 1);
            QCOMPARE(services.first().split(blank).at(1), QStringLiteral("remora_agent"));
        }

        // (a) Identical once comments are gone, except for the one class path value.
        const QStringList mountCp = classPaths(mount);
        const QStringList bakedCp = classPaths(baked);
        QCOMPARE(mountCp.size(), 1);
        QCOMPARE(bakedCp.size(), 1);
        QVERIFY(!mountCp.first().isEmpty());
        QVERIFY(!bakedCp.first().isEmpty());
        const auto neutral = [](QStringList rc, const QString &cp) {
            const QString from = QStringLiteral("-Djava.class.path=") + cp;
            for (QString &l : rc)
                if (l.contains(from)) l.replace(from, QStringLiteral("-Djava.class.path=<cp>"));
            return rc;
        };
        QCOMPARE(neutral(baked, bakedCp.first()), neutral(mount, mountCp.first()));

        // (b) The mounted rc loads the dex exactly where buildDockerRunArgv mounts it.
        ResolvedConfig c = bareCfg();
        c.agentDexPath = QString("/opt/remora/vendor/agent/agent.dex");
        c.agentInitRcPath = QString("/opt/remora/vendor/container-scripts/remora-agent.rc");
        const QString prefix = *c.agentDexPath + QLatin1Char(':');
        QStringList dexDest;
        for (const QString &a : buildDockerRunArgv(c))
            if (a.startsWith(prefix) && a.endsWith(QStringLiteral(":ro")))
                dexDest << a.mid(prefix.size(), a.size() - prefix.size() - 3);
        QCOMPARE(dexDest.size(), 1);
        QCOMPARE(mountCp.first(), dexDest.first());

        // (c) The baked rc loads the jar Android.bp builds, from where it installs it, and
        // Android.bp installs that rc where init reads it.
        QFile bpFile(sourcePath(bakeDir + QStringLiteral("/Android.bp")));
        QVERIFY(bpFile.open(QIODevice::ReadOnly));
        // Without its comments. Strings match first and stay: "src/**/*.java" opens no comment.
        static const QRegularExpression bpComment(
            QStringLiteral("(\"(?:[^\"\\\\\\n]|\\\\.)*\"|`[^`]*`)|//[^\\n]*|/\\*.*?(?:\\*/|\\z)"),
            QRegularExpression::DotMatchesEverythingOption);
        const QString bp =
            QString::fromUtf8(bpFile.readAll()).replace(bpComment, QStringLiteral("\\1 "));
        const QString lib = bpModule(bp, QStringLiteral("java_library"));
        QVERIFY2(!lib.isEmpty(), "Android.bp has no single java_library");
        const QRegularExpression quoted(QStringLiteral("^\"([^\"]+)\"$"));
        const auto libName = quoted.match(bpField(lib, QStringLiteral("name")));
        QVERIFY(libName.hasMatch());
        QCOMPARE(bpField(lib, QStringLiteral("system_ext_specific")), QStringLiteral("true"));
        QCOMPARE(bpField(lib, QStringLiteral("installable")), QStringLiteral("true"));
        QCOMPARE(bakedCp.first(),
                 QStringLiteral("/system_ext/framework/%1.jar").arg(libName.captured(1)));
        const QString etc = bpModule(bp, QStringLiteral("prebuilt_etc"));
        QVERIFY2(!etc.isEmpty(), "Android.bp has no single prebuilt_etc for the rc");
        QCOMPARE(bpField(etc, QStringLiteral("src")), QStringLiteral("\"remora-agent.rc\""));
        QCOMPARE(bpField(etc, QStringLiteral("sub_dir")), QStringLiteral("\"init\""));
        QCOMPARE(bpField(etc, QStringLiteral("system_ext_specific")), QStringLiteral("true"));

        // (d) The main class the service line names is one the agent's sources define.
        const QStringList tok = baked.filter(serviceLine).first().split(blank);
        QVERIFY(tok.size() >= 6);
        QCOMPARE(tok.at(2), QStringLiteral("/system/bin/app_process"));
        const QString mainClass = tok.last();
        QVERIFY(QRegularExpression(QStringLiteral("^[A-Za-z_][\\w]*(\\.[A-Za-z_][\\w]*)+$"))
                    .match(mainClass)
                    .hasMatch());
        const QString mainSrc = sourcePath(QStringLiteral("agent/src/")
                                           + QString(mainClass).replace(QLatin1Char('.'), QLatin1Char('/'))
                                           + QStringLiteral(".java"));
        QVERIFY2(QFileInfo(mainSrc).isFile(), qPrintable(mainSrc + QStringLiteral(" is missing")));

        // (e) The start menu's icon dump loads the same jar the baked service does.
        QFile appMenu(sourcePath(QStringLiteral("src/engine/AppMenu.cpp")));
        QVERIFY(appMenu.open(QIODevice::ReadOnly));
        const QString menu = QString::fromUtf8(appMenu.readAll());
        static const QRegularExpression classpath(QStringLiteral("CLASSPATH=([^\\s\"]+)"));
        QStringList menuCp;
        for (auto it = classpath.globalMatch(menu); it.hasNext();) menuCp << it.next().captured(1);
        QVERIFY2(!menuCp.isEmpty(), "AppMenu.cpp no longer names a CLASSPATH");
        for (const QString &cp : menuCp) QCOMPARE(cp, bakedCp.first());
    }

    // bd remora-28ix.3.4 — where agentBaked comes from: the profile requesting the mirror_agent
    // build feature (a source build stages it whether or not any tag advertises it), or the
    // resolved tag being registered as providing it. Since the flip, the A17 tags advertise the
    // capability and the A17 default set carries the feature — so an unset A17 profile is baked
    // by DEFAULT, while A16 (out of plan, golden images without the agent) stays unbaked.
    void agentBakedFollowsMirrorAgentFeature() {
        RemoraConfig c;  // A16 default profile: no agent anywhere
        QVERIFY(!resolve(c, Backend::Bare).agentBaked);
        QVERIFY(!resolve(c, Backend::Remote).agentBaked);
        c.image.features = QStringList{QStringLiteral("mirror_agent")};
        QVERIFY(resolve(c, Backend::Bare).agentBaked);
        QVERIFY(resolve(c, Backend::Remote).agentBaked);
        // An explicit image_tag does not clear it: the feature list is the build request, and the
        // pinned tag is just the name that build was promoted under — here one whose registry
        // entry does not advertise the agent, so the feature list alone is what marks it baked.
        c.image.imageTag = QString("remora23:x86_64-gapps");
        QVERIFY(resolve(c, Backend::Bare).agentBaked);
        // The post-flip shape: an UNSET A17 profile selects a tag that advertises the agent, and
        // the registry arm marks it baked with no feature pin anywhere in the config.
        RemoraConfig a17;
        a17.image.androidVersion = 17;
        QVERIFY(resolve(a17, Backend::Bare).agentBaked);
    }

    // bd remora-gf7 — the phantom keyboard rides in beside the netfix pair, and for the same
    // reasons: read-only, and OUTSIDE /data so the overlayfs overlay cannot shadow it. Without a
    // keyboard device Android reports Configuration `nokeys` and draws the on-screen IME over
    // every text field.
    void barePhantomKeyboardBindMountedReadOnly() {
        ResolvedConfig c = bareCfg();
        c.uinputKbdPath = QString("/opt/remora/vendor/native/uinput-kbd");
        const QStringList argv = buildDockerRunArgv(c);
        QVERIFY(argv.contains("/opt/remora/vendor/native/uinput-kbd:/remora/uinput-kbd:ro"));
        for (const QString &a : argv) QVERIFY(!a.contains(":/data/local/tmp/"));
    }

    // Unset means no mount at all — an empty ResolvedConfig must still resolve to a bootable
    // instance, and the helper is engine-supplied (applyVendorPaths), never baked into core.
    void bareNoPhantomKeyboardMountWhenUnset() {
        const QStringList argv = buildDockerRunArgv(bareCfg());
        for (const QString &a : argv) QVERIFY(!a.contains("uinput-kbd"));
    }

    // bd remora-4u4.3 — the whole point: under overlayfs the pair still rides, unchanged. Before
    // the /remora move this combination was unusable (netfix shadowed -> no adb -> no mirror).
    void bareNetfixPairSurvivesOverlayfs() {
        ResolvedConfig c = bareCfg();
        c.useOverlayfs = true;
        c.dataBaseDir = "/home/user/.remora-data-base";
        c.netfixFwdPath = QString("/opt/remora/vendor/native/fwd");
        c.netfixScriptPath = QString("/opt/remora/vendor/container-scripts/remora-netfix.sh");
        const QStringList argv = buildDockerRunArgv(c);
        QVERIFY(argv.contains("/opt/remora/vendor/native/fwd:/remora/fwd:ro"));
        QVERIFY(argv.contains(
            "/opt/remora/vendor/container-scripts/remora-netfix.sh:/remora/netfix.sh:ro"));
        // and the overlay pair is what /data is made of, so nothing may sit beneath it
        QVERIFY(argv.contains(QStringLiteral("/home/user/.remora-data-base:/data-base")));
        for (const QString &a : argv) QVERIFY(!a.contains(":/data/"));
    }

    // vm resolves no netfix paths (its netfix is folded into the guest bringup), so nothing rides.
    void vmEmitsNoNetfixMounts() {
        const QStringList argv = buildDockerRunArgv(macvlanCfg());
        for (const QString &a : argv) {
            QVERIFY(!a.endsWith("/remora/fwd:ro"));
            QVERIFY(!a.endsWith("/remora/netfix.sh:ro"));
        }
    }

    // anti-stale-bake, the bare half: no node resolved -> neither token, and no --device at all.
    void bareGuestModeEmitsNoGpuDevice() {
        const QStringList argv = buildDockerRunArgv(bareCfg());
        QVERIFY(!argv.contains("--device"));
        for (const QString &a : argv) {
            QVERIFY(!a.startsWith("androidboot.remora_gpu_node="));
            QVERIFY(!a.startsWith("androidboot.remora_gralloc="));
        }
    }

    // gralloc is independent of the node: an explicit override on a non-xe host must still ride.
    void grallocEmittedWithoutXeDefault() {
        ResolvedConfig c = bareCfg();
        c.gpuMode = GpuMode::Host;
        c.gpuNode = QString("/dev/dri/renderD128");
        // Unknown driver -> gpu_config.sh's host-mode default (gbm) applies. On a mesa_source image
        // the script turns that into minigbm_gbm_mesa.
        c.gralloc = std::nullopt;
        const QStringList argv = buildDockerRunArgv(c);
        QVERIFY(argv.contains("androidboot.remora_gpu_node=/dev/dri/renderD128"));
        for (const QString &a : argv) QVERIFY(!a.startsWith("androidboot.remora_gralloc="));
    }

    // Composer HAL selection (bd remora-emoe / 28ix.4 R4). Remora's own HAL is the only composer in
    // the image, and gpu_config.sh picks it (remora) in both GPU modes when nothing is set; any
    // other name finds no composer. UNSET MUST EMIT NOTHING: an empty token would name no library.
    void hwcomposerSelectionRidesOnlyWhenAsked() {
        ResolvedConfig c = bareCfg();
        for (const QString &a : buildDockerRunArgv(c))
            QVERIFY(!a.startsWith("androidboot.remora_hwc="));

        c.hwcomposer = QString("remora");
        QVERIFY(buildDockerRunArgv(c).contains("androidboot.remora_hwc=remora"));

        // Guest mode too: the composer is selected the same way whichever GPU path is in use, so
        // tying this to the host-GPU resolution would make it silently inert on SwiftShader.
        ResolvedConfig g = bareCfg();
        g.gpuMode = GpuMode::Guest;
        g.hwcomposer = QString("remora");
        QVERIFY(buildDockerRunArgv(g).contains("androidboot.remora_hwc=remora"));
    }

    // The image defaults behind the two tests above. The builder emits the gralloc and composer
    // tokens only when they are set, so an unset one boots on the word gpu_config.sh falls back to.
    // The mode token is always sent; its default is for a container started without one.
    void gpuConfigDefaultsBehindTheUnsetTokens() {
        QFile f(sourcePath(QStringLiteral("vendor/source-build/vendor-remora/gpu_config.sh")));
        QVERIFY2(f.open(QIODevice::ReadOnly | QIODevice::Text),
                 qPrintable(QStringLiteral("cannot open %1: %2").arg(f.fileName(), f.errorString())));
        QStringList code;
        for (const QString &line : QString::fromUtf8(f.readAll()).split(QLatin1Char('\n')))
            if (!line.trimmed().startsWith(QLatin1Char('#'))) code << line;
        const QString script = code.join(QLatin1Char('\n'));

        const auto captures = [&script](const QString &pattern) {
            QStringList out;
            auto it = QRegularExpression(pattern).globalMatch(script);
            while (it.hasNext()) out << it.next().captured(1);
            return out;
        };
        // Everything between the property name and the closing parenthesis, so gbm_other is not gbm.
        const auto defaults = [&captures](const QString &key) {
            return captures(QStringLiteral("getprop ro\\.boot\\.%1 ([^)\\n]*)\\)").arg(key));
        };
        QCOMPARE(defaults(QStringLiteral("remora_gpu_mode")), QStringList{"guest"});
        QCOMPARE(defaults(QStringLiteral("remora_gralloc")), QStringList{"gbm"});
        // Twice: host mode and guest mode each name the composer, and nothing else may name it.
        QCOMPARE(defaults(QStringLiteral("remora_hwc")), (QStringList{"remora", "remora"}));
        const QString pick = QStringLiteral("\"$(getprop ro.boot.remora_hwc remora)\"");
        QCOMPARE(captures(QStringLiteral(
                     "setprop\\s+[\"']?ro\\.hardware\\.hwcomposer[\"']?\\s+(\"[^\"\\n]*\"|\\S+)")),
                 (QStringList{pick, pick}));
    }

    void mirrorDefaultVectorAndEnv() {
        const auto [env, argv] = buildMirrorArgv(bareCfg(), "localhost:5555");
        // The in-house client is flag-configured: no SDL vars, no env at all.
        QVERIFY(env.isEmpty());
        // Client-side GPU decode is on for every profile: auto picks NVDEC/VAAPI itself and
        // falls back to software when the host has no usable decoder, so an off switch only ever
        // bought a slower mirror. It still has to be switchable from remorarc.
        RemoraConfig empty;
        QVERIFY(resolve(empty, Backend::Bare).hwDecode);
        empty.mirror.hwDecode = false;
        QVERIFY(!resolve(empty, Backend::Bare).hwDecode);
        ResolvedConfig sw = bareCfg();
        sw.hwDecode = false;
        QVERIFY(!buildMirrorArgv(sw, "localhost:5555").second.contains("--hwdec=auto"));
        // The golden default vector: `remora mirror` plus only what the profile resolves. Input
        // behavior (sdk-style touch, nav buttons, Alt chords) and stretched rendering are built
        // into the client — no flags exist for them.
        const QStringList expected{
            "remora", "mirror", "-s", "localhost:5555", "--max-size=0", "--video-bit-rate=30M",
            "--hwdec=auto"};
        QCOMPARE(argv, expected);
    }

    void mirrorMaxFpsCapWiring() {
        // Unset (the ≤60fps proven default) → no flag; the default vector stays stable.
        ResolvedConfig c = bareCfg();
        auto [e0, a0] = buildMirrorArgv(c, "localhost:5555");
        for (const QString &t : a0) QVERIFY(!t.startsWith("--max-fps"));
        // Resolved cap → emitted (the agent forwards it to the c2-va drop, remora-rjh).
        c.maxFps = 60;
        auto [e1, a1] = buildMirrorArgv(c, "localhost:5555");
        QVERIFY(a1.contains("--max-fps=60"));
    }

    void mirrorMaxFpsValueVerbatim() {
        // A cap other than the auto-cap's 60 reaches the client as given, and only once: every
        // --max-fps token is collected undeduplicated, so a hardcoded 60 or a repeat both fail.
        ResolvedConfig c = bareCfg();
        c.maxFps = 90;
        const QStringList argv = buildMirrorArgv(c, "localhost:5555").second;
        QStringList caps;
        for (const QString &t : argv)
            if (t.startsWith("--max-fps")) caps << t;
        QCOMPARE(caps, QStringList{"--max-fps=90"});
        QVERIFY(!argv.contains("--max-fps=60"));
    }

    // The cap sits outside the device-codec chain on purpose: the client forwards it in compose
    // mode too, so the host-encoded mirror keeps it, and the PIP's drop list must not take it.
    void mirrorMaxFpsSurvivesHostEncodeAndPip() {
        ResolvedConfig c = bareCfg();
        c.maxFps = 90;
        c.hostEncodeDrivesMirror = true;
        c.hostEncodeVideoSocket = QStringLiteral("/tmp/remora-video-test.sock");
        const QStringList argv = buildMirrorArgv(c, QStringLiteral("localhost:5555"), false).second;
        QVERIFY(argv.contains(QStringLiteral("--external-video-socket=/tmp/remora-video-test.sock")));
        QCOMPARE(argv.count(QStringLiteral("--max-fps=90")), 1);

        const QStringList pip = buildPipMirrorArgv(c, QStringLiteral("localhost:5555"),
                                                   QStringLiteral("Android 17"))
                                    .second;
        QCOMPARE(pip.count(QStringLiteral("--max-fps=90")), 1);
    }

    // The Viewer's Navigation card is an ACTION-first view of two button/letter-indexed mirror
    // knobs, so the resolved default has to give every action a distinct trigger — the old bhbn
    // put Back on both right-click and the 4th button and left Recents unreachable, which the card
    // cannot even display, let alone edit back.
    void resolverBakesNavigationDefaults() {
        // The resolver bakes the navigation knobs (the GUI's Navigation card edits them) and the
        // client now HONOURS them: mouse_bind, key_bind and shortcut_mod all reach it as flags
        // (bd remora-28ix.2.6, which is what made the card's settings real). There is no keyboard
        // mode flag — sdk-style typing is built in and has no alternative to select.
        RemoraConfig c;
        QCOMPARE(resolve(c, Backend::Bare).mouseBind, QStringLiteral("bhsn:++++"));
        QCOMPARE(resolve(c, Backend::Remote).mouseBind, QStringLiteral("bhsn:++++"));
        QVERIFY(resolve(c, Backend::Bare).shortcutMod.isEmpty());
        c.input.mouseBind = QStringLiteral("++++:bhsn");
        c.input.shortcutMod = QStringLiteral("lsuper");
        c.input.keyBind = QStringLiteral("Pause:b");
        QCOMPARE(resolve(c, Backend::Bare).mouseBind, QStringLiteral("++++:bhsn"));
        QCOMPARE(resolve(c, Backend::Bare).shortcutMod, QStringLiteral("lsuper"));
        QCOMPARE(resolve(c, Backend::Bare).keyBind, QStringLiteral("Pause:b"));
        ResolvedConfig r = bareCfg();
        r.shortcutMod = "lctrl+lalt";
        r.keyBind = "F1:b,F2:h,F3:s";
        const auto argv = buildMirrorArgv(r, "localhost:5555").second;
        QVERIFY(argv.contains(QStringLiteral("--shortcut-mod=lctrl+lalt")));
        QVERIFY(argv.contains(QStringLiteral("--key-bind=F1:b,F2:h,F3:s")));
        for (const QString &t : argv)
            QVERIFY2(!t.startsWith("--keyboard"), qPrintable(t));
    }

    void resolverBakesSixtyFpsDefault() {
        // Regression guard for bd remora-bm7.1: an empty config MUST resolve to 60 Hz. While this
        // was `r.fps = d.fps`, a blank field emitted no fps boot arg at all and the image
        // fell back to its own built-in 30 — the entire UI ran at half rate, undetected, while the
        // GUI placeholder, tooltip and card subtitle all promised 60. An explicit value still wins.
        RemoraConfig c;
        QCOMPARE(*resolve(c, Backend::Bare).fps, 60);
        QCOMPARE(*resolve(c, Backend::Remote).fps, 60);
        QVERIFY(buildDockerRunArgv(resolve(c, Backend::Bare))
                    .contains(QStringLiteral("androidboot.remora_fps=60")));
        c.display.fps = 120;
        QCOMPARE(*resolve(c, Backend::Remote).fps, 120);
    }

    // bd remora-5byu — the size and density neighbours of the fps guard. The goldens start from
    // the hand-built bareCfg(), so nothing else reads what resolve() picks for a blank or explicit
    // display. Distinct override values catch a field picked from its neighbour.
    void resolverBakesDisplayDefaultsAndOverrides() {
        RemoraConfig c;
        for (const Backend b : {Backend::Bare, Backend::Remote}) {
            const ResolvedConfig r = resolve(c, b);
            QCOMPARE(r.width, 3760);
            QCOMPARE(r.height, 1992);
            QCOMPARE(r.dpi, 320);
        }
        QStringList argv = buildDockerRunArgv(resolve(c, Backend::Bare));
        QVERIFY(argv.contains(QStringLiteral("androidboot.remora_width=3760")));
        QVERIFY(argv.contains(QStringLiteral("androidboot.remora_height=1992")));
        QVERIFY(argv.contains(QStringLiteral("androidboot.remora_dpi=320")));

        c.display.width = 1001;
        c.display.height = 1002;
        c.display.dpi = 1003;
        for (const Backend b : {Backend::Bare, Backend::Remote}) {
            const ResolvedConfig r = resolve(c, b);
            QCOMPARE(r.width, 1001);
            QCOMPARE(r.height, 1002);
            QCOMPARE(r.dpi, 1003);
        }
        argv = buildDockerRunArgv(resolve(c, Backend::Bare));
        QVERIFY(argv.contains(QStringLiteral("androidboot.remora_width=1001")));
        QVERIFY(argv.contains(QStringLiteral("androidboot.remora_height=1002")));
        QVERIFY(argv.contains(QStringLiteral("androidboot.remora_dpi=1003")));

        RemoraConfig dpiOnly;
        dpiOnly.display.dpi = 240;
        for (const Backend b : {Backend::Bare, Backend::Remote}) {
            const ResolvedConfig r = resolve(dpiOnly, b);
            QCOMPARE(r.width, 3760);
            QCOMPARE(r.height, 1992);
            QCOMPARE(r.dpi, 240);
        }
        argv = buildDockerRunArgv(resolve(dpiOnly, Backend::Bare));
        QCOMPARE(argv.count(QStringLiteral("androidboot.remora_dpi=240")), qsizetype(1));
    }

    // bd remora-iqgx — the mirror block's turn. bareCfg() sets the bit rate by hand, so the golden
    // mirror vector never reads what resolve() picks for a blank profile, nor whether a pinned
    // value survives it. Distinct override values catch a field picked from its neighbour.
    void resolverBakesMirrorDefaultsAndOverrides() {
        for (const Backend b : {Backend::Bare, Backend::Remote}) {
            const ResolvedConfig r = resolve(RemoraConfig{}, b);
            QCOMPARE(r.videoBitRate, QStringLiteral("30M"));
            QCOMPARE(r.maxSize, 0);
            QVERIFY(!r.windowFullscreen);
            QVERIFY(!r.fullscreenSeparateDisplay);
            QVERIFY(!r.desktopNewWindow);
            QVERIFY(!r.windowWidth.has_value());
            QVERIFY(!r.windowHeight.has_value());
            QVERIFY(!r.windowX.has_value());
            QVERIFY(!r.windowY.has_value());
            QVERIFY(!r.fullscreenDisplay.has_value());
            QVERIFY(!r.fullscreenApp.has_value());
        }
        const QStringList argv =
            buildMirrorArgv(resolve(RemoraConfig{}, Backend::Bare), "localhost:5555").second;
        QVERIFY(argv.contains(QStringLiteral("--max-size=0")));
        QVERIFY(argv.contains(QStringLiteral("--video-bit-rate=30M")));

        RemoraConfig c;
        c.mirror.videoBitRate = QStringLiteral("8M");
        c.mirror.maxSize = 1920;
        c.mirror.windowWidth = 1001;
        c.mirror.windowHeight = 1002;
        c.mirror.windowX = -1920;  // left of the primary monitor
        c.mirror.windowY = 1003;
        c.mirror.windowFullscreen = true;
        c.mirror.fullscreenSeparateDisplay = true;
        c.mirror.fullscreenDisplay = QStringLiteral("1280x720/160");
        c.mirror.fullscreenApp = QStringLiteral("com.example.app");
        c.mirror.desktopNewWindow = true;
        for (const Backend b : {Backend::Bare, Backend::Remote}) {
            const ResolvedConfig r = resolve(c, b);
            QCOMPARE(r.videoBitRate, QStringLiteral("8M"));
            QCOMPARE(r.maxSize, 1920);
            QCOMPARE(r.windowWidth, std::optional<int>(1001));
            QCOMPARE(r.windowHeight, std::optional<int>(1002));
            QCOMPARE(r.windowX, std::optional<int>(-1920));
            QCOMPARE(r.windowY, std::optional<int>(1003));
            QVERIFY(r.windowFullscreen);
            QVERIFY(r.fullscreenSeparateDisplay);
            QCOMPARE(r.fullscreenDisplay, std::optional<QString>(QStringLiteral("1280x720/160")));
            QCOMPARE(r.fullscreenApp, std::optional<QString>(QStringLiteral("com.example.app")));
            QVERIFY(r.desktopNewWindow);
        }

        // Three switches that are all on cannot show a swap, so each is also pinned alone.
        for (const Backend b : {Backend::Bare, Backend::Remote}) {
            for (int on = 0; on < 3; ++on) {
                RemoraConfig one;
                if (on == 0) one.mirror.windowFullscreen = true;
                if (on == 1) one.mirror.fullscreenSeparateDisplay = true;
                if (on == 2) one.mirror.desktopNewWindow = true;
                const ResolvedConfig r = resolve(one, b);
                QCOMPARE(r.windowFullscreen, on == 0);
                QCOMPARE(r.fullscreenSeparateDisplay, on == 1);
                QCOMPARE(r.desktopNewWindow, on == 2);
            }
        }
    }

    // bd remora-4ei.57 — the bare backend used to hardcode gpuNode = nullopt, so gpu_mode=host
    // half-applied: host mode was emitted with no node and no /dev/dri, which leaves the image's
    // gpu_config.sh unable to find a node (its auto-scan case list has no xe entry) and silently
    // on SwiftShader. The node must come from the live probe, never a bake.
    void resolverBareHostGpuUsesLiveXeNode() {
        RemoraConfig c;
        c.gpu.mode = GpuMode::Host;
        HostCapabilities caps;
        caps.hostRenderNode = QStringLiteral("/dev/dri/renderD129");
        caps.hostRenderDriver = QStringLiteral("xe");
        const ResolvedConfig r = resolve(c, Backend::Bare, caps);
        QCOMPARE(r.gpuMode, GpuMode::Host);
        QCOMPARE(*r.gpuNode, QStringLiteral("/dev/dri/renderD129"));
        // xe confirmed by the probe -> minigbm_intel, because gbm_gralloc SIGFPEs on xe buffers
        QCOMPARE(*r.gralloc, QStringLiteral("minigbm_intel"));
    }

    // bd remora-4ei.56 — Venus AUTO. The whole point of the three-part precondition is that
    // enabling this by default can never switch a box onto a stack whose pieces are absent.
    void resolverVenusAutoNeedsAllThreePrerequisites() {
        SKIP_ON_WINDOWS("venus and host encode are bare only, and Windows has no bare");
        RemoraConfig c;
        c.gpu.mode = GpuMode::Host;
        HostCapabilities caps;
        caps.hostRenderNode = QStringLiteral("/dev/dri/renderD129");
        caps.hostRenderDriver = QStringLiteral("xe");
        // NVIDIA node alone is not enough — the host prerequisites still have to be installed.
        caps.hostNvidiaRenderNode = QStringLiteral("/dev/dri/renderD128");
        QVERIFY(!resolve(c, Backend::Bare, caps).venus);
        // server but no libs
        caps.venusServerPath = QStringLiteral("/opt/venus/bin/virgl_test_server");
        QVERIFY(!resolve(c, Backend::Bare, caps).venus);
        // libs but no NVIDIA node — an Intel-only box must never be switched onto this path
        caps.venusLibDir = QStringLiteral("/opt/venus/guest-libs");
        HostCapabilities noNvidia = caps;
        noNvidia.hostNvidiaRenderNode = std::nullopt;
        QVERIFY(!resolve(c, Backend::Bare, noNvidia).venus);
        // all three present -> auto-on
        const ResolvedConfig r = resolve(c, Backend::Bare, caps);
        QVERIFY(r.venus);
        QCOMPARE(*r.venusNode, QStringLiteral("/dev/dri/renderD128"));
        // gpuNode stays the XE node: NVIDIA is reached only over the socket, and the Intel node is
        // what the gbm wrapper and the VAAPI encoder open.
        QCOMPARE(*r.gpuNode, QStringLiteral("/dev/dri/renderD129"));
        // Venus must beat the xe->minigbm_intel rule, or allocations never reach the render server.
        QCOMPARE(*r.gralloc, QStringLiteral("minigbm_gbm_mesa"));
    }

    void resolverVenusExplicitFalsePinsItOff() {
        // Everything available, but the operator said no — auto must not override an explicit key.
        RemoraConfig c;
        c.gpu.mode = GpuMode::Host;
        c.gpu.venus = false;
        HostCapabilities caps;
        caps.hostRenderNode = QStringLiteral("/dev/dri/renderD129");
        caps.hostRenderDriver = QStringLiteral("xe");
        caps.hostNvidiaRenderNode = QStringLiteral("/dev/dri/renderD128");
        caps.venusServerPath = QStringLiteral("/opt/venus/bin/virgl_test_server");
        caps.venusLibDir = QStringLiteral("/opt/venus/guest-libs");
        const ResolvedConfig r = resolve(c, Backend::Bare, caps);
        QVERIFY(!r.venus);
        QVERIFY(!r.venusNode.has_value());
        QCOMPARE(*r.gralloc, QStringLiteral("minigbm_intel"));  // back to the xe rule
    }

    // bd remora-xqt1 — the Vulkan ICD is resolved HOST-side, because the image cannot work it out:
    // gpu_config.sh's setup_vulkan reads /sys/kernel/debug/dri, which is not mounted in a Remora
    // container, so it has never set anything on any host. The Venus case is the one that proves
    // the decision has to live here rather than being a repaired in-image lookup.
    void resolverVulkanIcdFollowsTheRenderPathNotTheNode() {
        RemoraConfig c;
        c.gpu.mode = GpuMode::Host;
        HostCapabilities caps;
        caps.hostRenderNode = QStringLiteral("/dev/dri/renderD129");

        caps.hostRenderDriver = QStringLiteral("xe");
        QCOMPARE(*resolve(c, Backend::Bare, caps).vulkan, QStringLiteral("intel"));
        caps.hostRenderDriver = QStringLiteral("amdgpu");
        QCOMPARE(*resolve(c, Backend::Bare, caps).vulkan, QStringLiteral("radeon"));

        // An unmapped driver emits NOTHING rather than a plausible guess — same rule as va_driver,
        // so a missing ICD shows up as missing instead of as the wrong one.
        caps.hostRenderDriver = QStringLiteral("someothergpu");
        QVERIFY(!resolve(c, Backend::Bare, caps).vulkan.has_value());

        // An explicit vulkan= is the user's statement and beats every rule above.
        c.gpu.vulkan = QStringLiteral("pastel");
        QCOMPARE(*resolve(c, Backend::Bare, caps).vulkan, QStringLiteral("pastel"));
    }

    // The legacy `radeon` kernel driver is not amdgpu and is unmapped: it gets no automatic ICD,
    // least of all the radeon one, while amdgpu on the same node still does. Pinned on both
    // targets, and an explicit vulkan= still goes through.
    void resolverVulkanIcdNoneForLegacyRadeonDriver() {
        for (const Backend backend : {Backend::Bare, Backend::Remote}) {
            RemoraConfig c;
            c.gpu.mode = GpuMode::Host;
            HostCapabilities caps;
            caps.hostRenderNode = QStringLiteral("/dev/dri/renderD128");
            const QString vkPrefix = QStringLiteral("androidboot.remora_vulkan=");

            caps.hostRenderDriver = QStringLiteral("radeon");
            const ResolvedConfig legacy = resolve(c, backend, caps);
            QCOMPARE(*legacy.gpuNode, QStringLiteral("/dev/dri/renderD128"));
            QVERIFY(!legacy.vulkan.has_value());
            QVERIFY(buildDockerRunArgv(legacy).filter(vkPrefix).isEmpty());

            caps.hostRenderDriver = QStringLiteral("amdgpu");
            const ResolvedConfig amd = resolve(c, backend, caps);
            QCOMPARE(*amd.vulkan, QStringLiteral("radeon"));
            QVERIFY(buildDockerRunArgv(amd).contains(vkPrefix + QStringLiteral("radeon")));

            // No mapping is not a prohibition: the user's explicit choice is honoured.
            caps.hostRenderDriver = QStringLiteral("radeon");
            c.gpu.vulkan = QStringLiteral("radeon");
            const ResolvedConfig chosen = resolve(c, backend, caps);
            QCOMPARE(*chosen.vulkan, QStringLiteral("radeon"));
            QVERIFY(buildDockerRunArgv(chosen).contains(vkPrefix + QStringLiteral("radeon")));
        }
    }

    // …and the Venus route, which a node's own driver cannot reveal.
    void resolverVulkanIcdIsVirtioUnderVenus() {
        SKIP_ON_WINDOWS("venus is bare only, and Windows has no bare");
        RemoraConfig c;
        c.gpu.mode = GpuMode::Host;
        HostCapabilities caps;
        caps.hostRenderNode = QStringLiteral("/dev/dri/renderD129");
        // THE CASE THAT SETTLES IT. With Venus the selected node stays the INTEL one — that is
        // where gralloc allocates — while rendering leaves for NVIDIA over vtest. Reading the
        // node's own driver would answer "intel"; the right answer is virtio, and only the host
        // knows that, because only the host decided to route through Venus at all.
        caps.hostRenderDriver = QStringLiteral("xe");
        caps.hostNvidiaRenderNode = QStringLiteral("/dev/dri/renderD128");
        caps.venusServerPath = QStringLiteral("/opt/venus/bin/virgl_test_server");
        caps.venusLibDir = QStringLiteral("/opt/venus/guest-libs");
        const ResolvedConfig venus = resolve(c, Backend::Bare, caps);
        QVERIFY(venus.venus);
        QCOMPARE(*venus.gpuNode, QStringLiteral("/dev/dri/renderD129"));  // still the Intel node
        QCOMPARE(*venus.vulkan, QStringLiteral("virtio"));

        // An explicit vulkan= is the user's statement and beats every rule above, Venus included.
        c.gpu.vulkan = QStringLiteral("pastel");
        QCOMPARE(*resolve(c, Backend::Bare, caps).vulkan, QStringLiteral("pastel"));
    }

    // Guest mode has no node and no gralloc, but it DOES have a Vulkan answer, and it is the one
    // the image cannot supply for itself: gpu_setup_guest's own setprop of pastel loses to
    // /vendor/build.prop, which init loads before any action runs (bd remora-xqt1).
    void resolverVulkanIcdIsPastelInGuestMode() {
        RemoraConfig c;  // no gpu.mode -> bare defaults to Guest
        HostCapabilities caps;
        const ResolvedConfig r = resolve(c, Backend::Bare, caps);
        QCOMPARE(r.gpuMode, GpuMode::Guest);
        QVERIFY(!r.gpuNode.has_value());
        QVERIFY(!r.gralloc.has_value());
        QCOMPARE(*r.vulkan, QStringLiteral("pastel"));
        QVERIFY(buildDockerRunArgv(r).contains(QStringLiteral("androidboot.remora_vulkan=pastel")));
    }

    void resolverVenusNeverOnGuestMode() {
        // Guest mode is SwiftShader by definition. Venus is a HOST-GPU path, so a box with every
        // prerequisite installed must still resolve to plain SwiftShader here.
        RemoraConfig c;  // no gpu.mode -> bare defaults to Guest
        HostCapabilities caps;
        caps.hostNvidiaRenderNode = QStringLiteral("/dev/dri/renderD128");
        caps.venusServerPath = QStringLiteral("/opt/venus/bin/virgl_test_server");
        caps.venusLibDir = QStringLiteral("/opt/venus/guest-libs");
        const ResolvedConfig r = resolve(c, Backend::Bare, caps);
        QCOMPARE(r.gpuMode, GpuMode::Guest);
        QVERIFY(!r.venus);
    }

    void resolverBareHostGpuWithoutProbeHasNoNode() {
        // No caps = no live probe. Host mode still resolves (the user asked for it) but nothing is
        // invented to point it at — the preflight is what reports the gap.
        RemoraConfig c;
        c.gpu.mode = GpuMode::Host;
        const ResolvedConfig r = resolve(c, Backend::Bare);
        QCOMPARE(r.gpuMode, GpuMode::Host);
        QVERIFY(!r.gpuNode.has_value());
        QVERIFY(!r.gralloc.has_value());
    }

    void resolverEmptyConfigStillBootsBareOnGuest() {
        // The load-bearing invariant: an empty RemoraConfig resolves to a bootable instance. No GPU
        // config must mean SwiftShader with nothing GPU-shaped emitted at all.
        RemoraConfig c;
        HostCapabilities caps;
        caps.hostRenderNode = QStringLiteral("/dev/dri/renderD129");
        caps.hostRenderDriver = QStringLiteral("xe");
        const ResolvedConfig r = resolve(c, Backend::Bare, caps);
        QCOMPARE(r.gpuMode, GpuMode::Guest);
        QVERIFY(!r.gpuNode.has_value());
        QVERIFY(!r.gralloc.has_value());
    }

    void resolverGrallocOnlyClaimedForConfirmedXe() {
        // An explicitly configured node the probe did NOT identify as xe must keep the image's own
        // default (gbm) — guessing minigbm_intel on some other vendor's driver would be wrong.
        RemoraConfig c;
        c.gpu.mode = GpuMode::Host;
        c.gpu.gpuNode = QStringLiteral("/dev/dri/renderD128");
        HostCapabilities caps;
        caps.hostRenderNode = QStringLiteral("/dev/dri/renderD129");
        caps.hostRenderDriver = QStringLiteral("xe");
        const ResolvedConfig r = resolve(c, Backend::Bare, caps);
        QCOMPARE(*r.gpuNode, QStringLiteral("/dev/dri/renderD128"));
        QVERIFY(!r.gralloc.has_value());
        // ...but naming the xe node explicitly gets the same treatment as the probed one
        c.gpu.gpuNode = QStringLiteral("/dev/dri/renderD129");
        QCOMPARE(*resolve(c, Backend::Bare, caps).gralloc, QStringLiteral("minigbm_intel"));
        // ...and an explicit override always wins
        c.gpu.gralloc = QStringLiteral("gbm");
        QCOMPARE(*resolve(c, Backend::Bare, caps).gralloc, QStringLiteral("gbm"));
    }

    // bd remora-4ei.72 — the minigbm_intel rule is a DRIVER decision, not a node-identity one. A
    // probed node on some other driver (the amdgpu box, bd remora-4ei.69) must still be used as
    // the default node, but claim NO gralloc: the image default (gbm) is correct there, and
    // matching on the node alone would smuggle the xe override onto every future driver.
    // An UNMAPPED driver claims no gralloc — the image default stands until a driver's needs are
    // measured. amdgpu is no longer the example here: it grew its own mapping (cros) when the
    // default was measured to SIGFPE on the encoder's YUV allocations (bd remora-4ei.69).
    void resolverProbedUnmappedDriverClaimsNoGralloc() {
        RemoraConfig c;
        c.gpu.mode = GpuMode::Host;
        HostCapabilities caps;
        caps.hostRenderNode = QStringLiteral("/dev/dri/renderD129");
        caps.hostRenderDriver = QStringLiteral("nouveau");
        const ResolvedConfig r = resolve(c, Backend::Bare, caps);
        QCOMPARE(*r.gpuNode, QStringLiteral("/dev/dri/renderD129"));
        QVERIFY(!r.gralloc.has_value());
        // …and the probe landing on amdgpu claims cros, the same way xe claims minigbm_intel.
        caps.hostRenderDriver = QStringLiteral("amdgpu");
        QCOMPARE(*resolve(c, Backend::Bare, caps).gralloc, QStringLiteral("cros"));
    }

    void resolverAutoCapsAboveSixtyFps() {
        // fps ≤ 60 (or unset) → no cap; fps > 60 → auto-cap 60 (the SF-backpressure guard);
        // an explicit max_fps always wins.
        RemoraConfig c;
        QCOMPARE(resolve(c, Backend::Remote).maxFps.has_value(), false);
        c.display.fps = 60;
        QCOMPARE(resolve(c, Backend::Remote).maxFps.has_value(), false);
        c.display.fps = 240;
        QCOMPARE(*resolve(c, Backend::Remote).maxFps, 60);
        c.display.maxFps = 90;
        QCOMPARE(*resolve(c, Backend::Remote).maxFps, 90);
    }

    // Audio is one switch. --audio is the only audio flag the mirror takes, so with mirrorAudio
    // off no audio token may appear at all, and with it on exactly that one — never a codec or
    // buffer option the client does not have (the retired audio_codec/audio_buffer keys).
    void mirrorEmitsAudioFlagOnlyWhenAudioIsOn() {
        ResolvedConfig c = bareCfg();
        for (const QString &t : buildMirrorArgv(c, "localhost:5555").second)
            QVERIFY2(!t.contains(QLatin1String("audio")), qPrintable(t));
        c.mirrorAudio = true;
        QStringList audio;
        for (const QString &t : buildMirrorArgv(c, "localhost:5555").second)
            if (t.contains(QLatin1String("audio"))) audio << t;
        QCOMPARE(audio, QStringList{QStringLiteral("--audio")});
    }

    void mirrorFullscreenMirroredStretch() {
        ResolvedConfig c = bareCfg();
        c.windowWidth = 1880;
        c.windowHeight = 996;
        // fullscreen = genuine mirrored fullscreen (the client always renders stretched);
        // no new-display
        auto [e, a] = buildMirrorArgv(c, "localhost:5555", /*fullscreenDisplay=*/true);
        QVERIFY(a.contains("--fullscreen"));
        for (const QString &t : a) QVERIFY(!t.startsWith("--new-display"));
        for (const QString &t : a) QVERIFY(!t.startsWith("--window-width"));  // dropped in fullscreen
    }

    void mirrorFullscreenSeparateDisplay() {
        ResolvedConfig c = bareCfg();
        c.fullscreenSeparateDisplay = true;  // desktop mode
        c.fullscreenDisplay = "3840x2160/240";
        c.fullscreenApp = "tv.pluto.android";
        c.windowWidth = 1880;
        c.windowHeight = 996;
        auto [e, a] = buildMirrorArgv(c, "localhost:5555", /*fullscreenDisplay=*/true);
        QVERIFY(a.contains("--new-display=3840x2160/240"));
        QVERIFY(a.contains("--start-app=tv.pluto.android"));
        // Measured on the hwc2 image: a new virtual display composes NOTHING without
        // flex_display — the server looks healthy while the encoder starves. Every new-display
        // session must carry it (bd remora-28ix.2).
        QVERIFY(a.contains("--server-param=flex_display=true"));
        // opens WINDOWED (no --fullscreen), at the mirror's frame so it matches the windowed mirror
        for (const QString &t : a) QVERIFY(t != QLatin1String("--fullscreen"));
        QVERIFY(a.contains("--window-width=1880"));
        QVERIFY(a.contains("--window-height=996"));
        // empty resolution → --new-display=auto (server-chosen size)
        c.fullscreenDisplay = QString();
        auto [e2, a2] = buildMirrorArgv(c, "localhost:5555", true);
        QVERIFY(a2.contains("--new-display=auto"));
        // windowed path unaffected by the desktop-mode flag: no new-display, no flex param
        auto [e3, a3] = buildMirrorArgv(c, "localhost:5555", /*fullscreenDisplay=*/false);
        for (const QString &t : a3) {
            QVERIFY(!t.startsWith("--new-display"));
            QVERIFY(!t.startsWith("--server-param"));
        }
    }

    void mirrorH264PinsSoftwareEncoderOnHwc2() {
        // the hwc2 image's vendor AVC c2 entry can't start — h264 must pin the sw encoder there
        ResolvedConfig c = macvlanCfg();
        c.imageTag = "remora23:x86_64-gapps-wv-hwc2";
        const auto [e, a] = buildMirrorArgv(c, "192.168.0.77:5555");
        QVERIFY(a.contains("--video-encoder=c2.android.avc.encoder"));
        // h265 on hwc2 pins the VAAPI HW HEVC encoder (encoder auto-select intermittently probes
        // it, fails the capability config, and falls back to software AVC — pinning forces the HW
        // VDENC)
        c.videoCodec = "h265";
        const auto [e2, a2] = buildMirrorArgv(c, "192.168.0.77:5555");
        QVERIFY(a2.contains("--video-codec=h265"));
        QVERIFY(a2.contains("--video-encoder=c2.remora.vaapi.hevc.encoder"));
        // non-hwc2 images keep the default vector untouched
        const auto [e3, a3] = buildMirrorArgv(bareCfg(), "localhost:5555");
        for (const QString &t : a3) QVERIFY(!t.startsWith("--video-encoder"));
    }

    // bd remora-phvx — the public image carries the c2-va codecs (hw_video_decode) under a name with
    // no "-hwc2" in it, so the pins key on the registry, not the spelling: plain h264 must still
    // avoid the vendor AVC entry that cannot start, and h265 must still reach the VAAPI encoder.
    void mirrorEncoderPinsFollowTheRegistryNotTheTagSpelling() {
        ResolvedConfig c = macvlanCfg();
        c.imageTag = "remora24:x86_64-public";
        const auto [e, a] = buildMirrorArgv(c, "192.168.0.77:5555");
        QVERIFY(a.contains("--video-encoder=c2.android.avc.encoder"));
        c.videoCodec = "h265";
        const auto [e2, a2] = buildMirrorArgv(c, "192.168.0.77:5555");
        QVERIFY(a2.contains("--video-encoder=c2.remora.vaapi.hevc.encoder"));
        // a registered tag WITHOUT hw_video_decode stays untouched
        c.imageTag = "remora24:x86_64";
        c.videoCodec.clear();
        const auto [e3, a3] = buildMirrorArgv(c, "192.168.0.77:5555");
        for (const QString &t : a3) QVERIFY(!t.startsWith("--video-encoder"));
        // bd remora-wzaa.3 — an UNREGISTERED image (the Play overlay of the public base) where no
        // VAAPI encoder can run pins the software AVC encoder; with VA encode available it doesn't.
        c.imageTag = "remora-local:play-public-test";
        const auto [e4, a4] = buildMirrorArgv(c, "192.168.0.77:5555");
        for (const QString &t : a4) QVERIFY(!t.startsWith("--video-encoder"));
        c.vaEncodeUnusable = true;
        const auto [e5, a5] = buildMirrorArgv(c, "192.168.0.77:5555");
        QVERIFY(a5.contains("--video-encoder=c2.android.avc.encoder"));
        // …and a registered non-c2va tag stays untouched even then
        c.imageTag = "remora24:x86_64";
        const auto [e6, a6] = buildMirrorArgv(c, "192.168.0.77:5555");
        for (const QString &t : a6) QVERIFY(!t.startsWith("--video-encoder"));
    }

    void tunedPublicImageKeepsEncoderCapabilities_data() {
        QTest::addColumn<Backend>("backend");
        QTest::addColumn<QString>("codec");
        QTest::addColumn<QString>("encoder");
        for (const Backend backend : {Backend::Bare, Backend::Remote}) {
            const QByteArray prefix = backend == Backend::Bare ? "bare-" : "remote-";
            QTest::newRow(prefix + "h265")
                << backend << QStringLiteral("h265")
                << QStringLiteral("--video-encoder=c2.remora.vaapi.hevc.encoder");
            QTest::newRow(prefix + "h264")
                << backend << QStringLiteral("h264")
                << QStringLiteral("--video-encoder=c2.android.avc.encoder");
        }
    }

    void tunedPublicImageKeepsEncoderCapabilities() {
        QFETCH(Backend, backend);
        QFETCH(QString, codec);
        QFETCH(QString, encoder);
        RemoraConfig cfg;
        cfg.image.androidVersion = 17;
        cfg.image.features = QStringList{QStringLiteral("public_release")};
        cfg.image.archVariant = QStringLiteral("broadwell");
        cfg.gpu.mode = GpuMode::Host;
        cfg.mirror.videoCodec = codec;
        const QString base = QStringLiteral("remora24:x86_64-public");
        const QString tuned = QStringLiteral("remora24:x86_64-public-broadwell");
        const auto check = [&](const ResolvedConfig &r, const QString &deployed) {
            QCOMPARE(r.imageTag, deployed);
            QVERIFY(buildDockerRunArgv(r).contains(deployed));
            QVERIFY(r.unregisteredImage.isEmpty());
            QVERIFY(r.agentBaked);
            QVERIFY(!r.updaterDir.isEmpty());
            QCOMPARE(r.capabilityTag(), base);
            QVERIFY(imageCarriesC2Va(r.capabilityTag()));
            QCOMPARE(r.videoCodec, codec);
            const auto argv = buildMirrorArgv(r, r.target).second;
            QCOMPARE(argv.contains(QStringLiteral("--video-codec=h265")),
                     codec == QLatin1String("h265"));
            QCOMPARE(argv.filter(QStringLiteral("--video-encoder=")), QStringList{encoder});
        };
        check(resolve(cfg, backend), tuned);
        cfg.image.imageTag = tuned;
        check(resolve(cfg, backend), tuned);
        cfg.image.imageTag.reset();

        cfg.image.googlePlay = true;
        cfg.image.playOverlay = QStringLiteral("remora-local:play-tuned");
        auto r = resolve(cfg, backend);
        QCOMPARE(r.playBaseTag, tuned);
        check(r, *cfg.image.playOverlay);

        cfg.image.addons = QStringList{QStringLiteral("arm_translate")};
        cfg.image.addonOverlay = QStringLiteral("remora-local:addons-tuned");
        r = resolve(cfg, backend);
        QCOMPARE(r.playBaseTag, tuned);
        QCOMPARE(r.addonBaseTag, *cfg.image.playOverlay);
        check(r, *cfg.image.addonOverlay);

        cfg.image.googlePlay = false;
        r = resolve(cfg, backend);
        QCOMPARE(r.addonBaseTag, tuned);
        check(r, *cfg.image.addonOverlay);
    }

    void unrelatedImagePinDoesNotInheritTunedCapabilities_data() {
        QTest::addColumn<QString>("pin");
        QTest::addColumn<QString>("variant");
        const QString variant = QStringLiteral("broadwell");
        const QString tuned = QStringLiteral("remora24:x86_64-public-broadwell");
        QTest::newRow("local") << QStringLiteral("remora-local:custom") << variant;
        QTest::newRow("same-suffix") << QStringLiteral("remora-local:custom-broadwell") << variant;
        QTest::newRow("other-build") << QStringLiteral("remora24:x86_64-broadwell") << variant;
        QTest::newRow("empty-pin") << QStringLiteral("") << variant;
        QTest::newRow("longer") << tuned + QStringLiteral("-src") << variant;
        QTest::newRow("newline") << tuned + QStringLiteral("\nextra") << variant;
        QTest::newRow("different-variant") << tuned << QStringLiteral("alderlake");
        QTest::newRow("longer-variant") << tuned << QStringLiteral("broadwell-extra");
        QTest::newRow("newline-variant") << tuned << QStringLiteral("broadwell\nextra");
        QTest::newRow("empty-variant") << tuned << QStringLiteral("");
        QTest::newRow("unset-variant") << tuned << QString();
    }

    void unrelatedImagePinDoesNotInheritTunedCapabilities() {
        QFETCH(QString, pin);
        QFETCH(QString, variant);
        RemoraConfig cfg;
        cfg.image.androidVersion = 17;
        cfg.image.features = QStringList{QStringLiteral("public_release")};
        cfg.image.imageTag = pin;
        if (!variant.isNull()) cfg.image.archVariant = variant;
        cfg.gpu.mode = GpuMode::Host;
        for (const Backend backend : {Backend::Bare, Backend::Remote}) {
            for (const QString &codec : {QStringLiteral("h265"), QStringLiteral("h264")}) {
                cfg.mirror.videoCodec = codec;
                const auto r = resolve(cfg, backend);
                QCOMPARE(r.imageTag, pin);
                QCOMPARE(r.unregisteredImage, pin);
                QVERIFY(!r.agentBaked);
                QVERIFY(r.updaterDir.isEmpty());
                QCOMPARE(r.capabilityTag(), pin);
                QVERIFY(!imageCarriesC2Va(r.capabilityTag()));
                const auto argv = buildMirrorArgv(r, r.target).second;
                QVERIFY(argv.filter(QStringLiteral("--video-encoder=")).isEmpty());
            }
        }
    }

    // bd remora-6laf.8 — with the google_play option the container runs a remora-local: overlay,
    // and every question about what the image can do is still answered by its base: the resolver
    // swaps the overlay in LAST, and the encoder pins read capabilityTag(). The overlay's own name
    // is in no registry, so asking it would answer "nothing".
    void playOverlayKeepsTheBaseCapabilities() {
        RemoraConfig cfg;
        cfg.image.androidVersion = 17;
        cfg.image.imageTag = QStringLiteral("remora24:x86_64-public");
        cfg.image.googlePlay = true;
        cfg.image.playTerms = QStringLiteral("terms-v1");
        ResolvedConfig r = resolve(cfg, Backend::Bare);
        QVERIFY(r.googlePlay);
        QVERIFY(!r.playIncluded);
        QCOMPARE(r.playTerms, QStringLiteral("terms-v1"));
        // not materialized yet (plan, the GUI): the base is what resolves, and nothing is swapped
        QCOMPARE(r.imageTag, QStringLiteral("remora24:x86_64-public"));
        QVERIFY(r.playBaseTag.isEmpty());
        const QString overlay = QStringLiteral("remora-local:play-08c62ac56c4d-07db5d1f5dc7");
        cfg.image.playOverlay = overlay;
        r = resolve(cfg, Backend::Bare);
        QCOMPARE(r.imageTag, overlay);
        QCOMPARE(r.playBaseTag, QStringLiteral("remora24:x86_64-public"));
        QCOMPARE(r.capabilityTag(), QStringLiteral("remora24:x86_64-public"));
        QVERIFY(r.agentBaked);  // decided from the base, which bakes the agent
        QVERIFY(buildDockerRunArgv(r).contains(overlay));
        QVERIFY(!buildDockerRunArgv(r).contains(QStringLiteral("remora24:x86_64-public")));
        r.videoCodec = QStringLiteral("h265");
        const auto [e, a] = buildMirrorArgv(r, r.target);
        QVERIFY(a.contains("--video-encoder=c2.remora.vaapi.hevc.encoder"));
        // a recorded overlay is inert while the option is off: the base deploys
        cfg.image.googlePlay = false;
        QCOMPARE(resolve(cfg, Backend::Bare).imageTag, QStringLiteral("remora24:x86_64-public"));
        // a base that already carries Google apps has nothing to add, recorded overlay or not
        cfg.image.googlePlay = true;
        cfg.image.imageTag = QStringLiteral("remora24:x86_64-gapps-wv-hwc2");
        r = resolve(cfg, Backend::Bare);
        QVERIFY(r.playIncluded);
        QCOMPARE(r.imageTag, QStringLiteral("remora24:x86_64-gapps-wv-hwc2"));
        QVERIFY(r.playBaseTag.isEmpty());
        // the h265 availability the Image page greys by: the public image ships the encoder under
        // a name with no "hwc2" in it, and a hand-pinned overlay is still unknown
        QVERIFY(imageCarriesC2Va(QStringLiteral("remora24:x86_64-public")));
        QVERIFY(imageCarriesC2Va(QStringLiteral("remora24:x86_64-gapps-wv-hwc2-alderlake")));
        QVERIFY(!imageCarriesC2Va(QStringLiteral("remora24:x86_64")));
        QVERIFY(!imageCarriesC2Va(overlay));
    }

    // bd remora-1fdc — a CPU-tuned tag (arch_variant appends "-<variant>") is the same build as
    // the registered tag it extends, so every capability question is asked under the registered
    // name. Read as unregistered, a tuned A17 image would lose the baked agent (the dev binds
    // return), the updater channel, and Google apps, and be queued for the engine to probe.
    void archVariantTagAnswersThroughItsRegistryEntry() {
        forgetImageRoots();
        const auto cleanup = qScopeGuard([] { forgetImageRoots(); });
        RemoraConfig cfg;
        cfg.image.androidVersion = 17;
        cfg.image.archVariant = QStringLiteral("broadwell");
        ResolvedConfig r = resolve(cfg, Backend::Bare);
        QVERIFY2(r.imageTag.endsWith(QStringLiteral("-broadwell")), qPrintable(r.imageTag));
        // the right reason: no feature was asked for, so only the registry entry of the untuned
        // tag can supply the agent and the updater, and the tuned name itself is in no registry
        QVERIFY(cfg.image.features.isEmpty());
        const QString base = r.imageTag.chopped(QStringLiteral("-broadwell").size());
        const ImageTag *entry = findImageTag(base);
        QVERIFY2(entry, qPrintable(base));
        QVERIFY(entry->provides.contains(QStringLiteral("mirror_agent")));
        QVERIFY(entry->provides.contains(QStringLiteral("system_updater")));
        QVERIFY(!findImageTag(r.imageTag));
        QVERIFY2(r.unregisteredImage.isEmpty(), qPrintable(r.unregisteredImage));
        QVERIFY(r.agentBaked);
        QVERIFY(!r.updaterDir.isEmpty());
        QCOMPARE(r.capabilityTag(), base);

        // An explicit tuned gapps tag keeps its Google apps: nothing to overlay, nothing swapped.
        // The pin counts as tuned only when the profile's own release and features select the
        // untuned tag, so that is checked first. The features name neither mirror_agent nor
        // system_updater, which leaves the registry as the only source of both here too.
        const QString gappsBase = QStringLiteral("remora24:x86_64-gapps-wv-hwc2");
        const QString gappsTuned = QStringLiteral("remora24:x86_64-gapps-wv-hwc2-broadwell");
        RemoraConfig gapps;
        gapps.image.androidVersion = 17;
        gapps.image.features = QStringList{QStringLiteral("gapps"), QStringLiteral("widevine_l3"),
                                           QStringLiteral("hw_video_decode")};
        const QStringList &asked = gapps.image.features;
        QCOMPARE(selectImage(QSet<QString>(asked.begin(), asked.end()), 17).tag, gappsBase);
        QVERIFY(!findImageTag(gappsTuned));
        gapps.image.imageTag = gappsTuned;
        gapps.image.archVariant = QStringLiteral("broadwell");
        gapps.image.googlePlay = true;
        gapps.image.playOverlay = QStringLiteral("remora-local:play-ef9798c4d406-07db5d1f5dc7");
        r = resolve(gapps, Backend::Bare);
        QVERIFY(r.googlePlay);
        QVERIFY(r.playIncluded);
        QVERIFY(r.playBaseTag.isEmpty());
        QCOMPARE(r.imageTag, gappsTuned);
        QCOMPARE(r.capabilityTag(), gappsBase);
        QVERIFY(r.unregisteredImage.isEmpty());
        QVERIFY(r.agentBaked);
        QVERIFY(!r.updaterDir.isEmpty());
    }

    // bd remora-3czv — a profile pinned to a layer built by hand over a registered image
    // (image_tag=remora-local:…, no registry entry) answers through the registered image its labels
    // name, once the engine has read them. Before, it answered "nothing": the Viewer page greyed
    // h265 out of an image that ships the encoder and reset the profile's codec to h264.
    void pinnedLocalLayerAnswersThroughItsRecordedRoot() {
        forgetImageRoots();
        RemoraConfig cfg;
        cfg.image.androidVersion = 17;
        const QString pin = QStringLiteral("remora-local:shamiko-native-68e16ba0-075");
        const QString root = QStringLiteral("remora24:x86_64-public");
        cfg.image.imageTag = pin;
        // never asked: named for the engine to ask about, and still answering nothing
        ResolvedConfig r = resolve(cfg, Backend::Bare);
        QCOMPARE(r.unregisteredImage, pin);
        QVERIFY(r.imageRootTag.isEmpty());
        QCOMPARE(r.capabilityTag(), pin);
        QVERIFY(!r.agentBaked);
        QVERIFY(r.updaterDir.isEmpty());
        // asked, and the image names no root: the same. Recorded under the key the resolver
        // reads: "" for this machine's docker, the guest's name where that is Remora's guest.
        const QString host = imageHostKey(r);
        recordImageRoot(host, pin, QString());
        r = resolve(cfg, Backend::Bare);
        QVERIFY(r.imageRootTag.isEmpty());
        QCOMPARE(r.capabilityTag(), pin);
        // the root learned: every capability question follows it, and the pin is still what runs
        recordImageRoot(host, pin, root);
        r = resolve(cfg, Backend::Bare);
        QCOMPARE(r.imageTag, pin);
        QCOMPARE(r.imageRootTag, root);
        QCOMPARE(r.capabilityTag(), root);
        QVERIFY(r.agentBaked);
        QVERIFY(!r.updaterDir.isEmpty());
        QVERIFY(imageCarriesC2Va(r.capabilityTag()));
        QVERIFY(buildDockerRunArgv(r).contains(pin));
        r.videoCodec = QStringLiteral("h265");
        const auto [e, a] = buildMirrorArgv(r, r.target);
        QVERIFY(a.contains("--video-encoder=c2.remora.vaapi.hevc.encoder"));
        // …through a Play layer over the pin as well: the root is the bottom of the whole stack
        cfg.image.googlePlay = true;
        cfg.image.playOverlay = QStringLiteral("remora-local:play-ef9798c4d406-07db5d1f5dc7");
        r = resolve(cfg, Backend::Bare);
        QCOMPARE(r.playBaseTag, pin);
        QCOMPARE(r.capabilityTag(), root);
        cfg.image.googlePlay.reset();
        cfg.image.playOverlay.reset();
        // keyed by docker host: the same name on another daemon is another image
        cfg.backend.sshHost = QStringLiteral("user@host");
        r = resolve(cfg, Backend::Remote);
        QCOMPARE(r.unregisteredImage, pin);
        QVERIFY(r.imageRootTag.isEmpty());
        recordImageRoot(QStringLiteral("user@host"), pin, root);
        QCOMPARE(resolve(cfg, Backend::Remote).capabilityTag(), root);
        // a registered tag is never asked about
        cfg.image.imageTag = root;
        QVERIFY(resolve(cfg, Backend::Remote).unregisteredImage.isEmpty());
        forgetImageRoots();
    }

    void recordedImageRootsDistinguishMissFromEmptyPerHost() {
        forgetImageRoots();
        const auto cleanup = qScopeGuard([] { forgetImageRoots(); });
        const QString pin = QStringLiteral("remora-local:lineage-test");
        const QString root = QStringLiteral("remora24:x86_64-public");
        const QString remoteRoot = QStringLiteral("remora24:x86_64");
        const QString remoteHost = QStringLiteral("user@host");
        const QString paddedHost = QStringLiteral("  user@host  ");

        ResolvedConfig bare;
        bare.backend = Backend::Bare;
        bare.sshHost = paddedHost;
        QCOMPARE(imageHostKey(bare), QString());
        ResolvedConfig remote;
        remote.backend = Backend::Remote;
        remote.sshHost = paddedHost;
        QCOMPARE(imageHostKey(remote), remoteHost);

        QVERIFY(recordedImageRoot(QString(), pin) == std::nullopt);
        recordImageRoot(imageHostKey(bare), pin, QString());
        const auto recordedEmpty = recordedImageRoot(QString(), pin);
        QVERIFY(recordedEmpty.has_value());
        QVERIFY(recordedEmpty.value().isEmpty());
        QVERIFY(recordedImageRoot(remoteHost, pin) == std::nullopt);

        recordImageRoot(imageHostKey(bare), pin, root);
        QVERIFY(recordedImageRoot(QString(), pin) == root);
        QVERIFY(recordedImageRoot(remoteHost, pin) == std::nullopt);

        recordImageRoot(imageHostKey(remote), pin, remoteRoot);
        QVERIFY(recordedImageRoot(remoteHost, pin) == remoteRoot);
        QVERIFY(recordedImageRoot(QString(), pin) == root);
        QVERIFY(recordedImageRoot(paddedHost, pin) == std::nullopt);

        forgetImageRoots();
        QVERIFY(recordedImageRoot(QString(), pin) == std::nullopt);
        QVERIFY(recordedImageRoot(remoteHost, pin) == std::nullopt);
        QVERIFY(recordedImageRoot(paddedHost, pin) == std::nullopt);
    }

    // The root image's tags come back from the docker host; the registry speaks in names.
    void registeredTagAmongPrefersExactThenTheLongestRegisteredPrefix() {
        const QString pub = QStringLiteral("remora24:x86_64-public");
        QCOMPARE(registeredTagAmong({pub, pub + "-20261113.035540", pub + "-src"}), pub);
        QCOMPARE(registeredTagAmong({pub + "-20261113.035540", pub}), pub);  // exact wins anywhere
        // an older release keeps only its dated tag once the plain name has moved on
        QCOMPARE(registeredTagAmong({pub + "-20261101.010101"}), pub);
        // a CPU-tuned variant is its registered build, and the longest name wins over gapps-wv
        QCOMPARE(registeredTagAmong({QStringLiteral("remora24:x86_64-gapps-wv-hwc2-alderlake")}),
                 QStringLiteral("remora24:x86_64-gapps-wv-hwc2"));
        // a prefix counts only at a '-': "public2" is not "public"
        QCOMPARE(registeredTagAmong({QStringLiteral("remora24:x86_64-public2")}),
                 QStringLiteral("remora24:x86_64"));
        QCOMPARE(registeredTagAmong({QStringLiteral("example/android:16.0.0-latest")}), QString());
        QCOMPARE(registeredTagAmong({}), QString());
    }

    // What probeImageRoot's script prints (bd remora-3czv): the labels first, and without them the
    // layers — a layer built over a registered image starts with exactly that image's layers.
    void imageRootProbeReadsLabelsThenLayers() {
        const QString pin = QStringLiteral("remora-local:mine");
        const QString pub = QStringLiteral("remora24:x86_64-public");
        // labels: the root's tags come back, and the registered one is picked
        QCOMPARE(parseImageRootProbe("ROOT\n" + pub + "-20261113.035540\nLAYERS\n", pin), pub);
        // no labels: the registered image the pin's layers start with, the deepest of them
        const QString layers = QStringLiteral(
            "LAYERS\n"
            "sha256:a,sha256:b,sha256:c,sha256:d remora-local:mine\n"
            "sha256:a remora24:x86_64\n"
            "sha256:a,sha256:b,sha256:c remora24:x86_64-public,remora24:x86_64-public-src\n"
            "sha256:a,sha256:x remora24:x86_64-gapps\n");
        QCOMPARE(parseImageRootProbe("ROOT\n" + layers, pin), pub);
        // the labels win when both answer
        QCOMPARE(parseImageRootProbe("ROOT\nremora24:x86_64-gapps-wv-hwc2\n" + layers, pin),
                 QStringLiteral("remora24:x86_64-gapps-wv-hwc2"));
        // the pin under a registered name too is that image, retagged
        QCOMPARE(parseImageRootProbe("ROOT\nLAYERS\nsha256:a remora-local:mine," + pub + "\n", pin),
                 pub);
        // a name given without a tag is name:latest to docker
        QCOMPARE(parseImageRootProbe("ROOT\nLAYERS\nsha256:a,sha256:b mine:latest\n"
                                     "sha256:a " + pub + "\n", QStringLiteral("mine")),
                 pub);
        // layers are evidence: a registered image they do not start with is not the base
        QCOMPARE(parseImageRootProbe("ROOT\nLAYERS\nsha256:z remora-local:mine\nsha256:a " + pub +
                                     "\n", pin),
                 QString());
        // …and the name-suffix rule is the label path's alone
        QCOMPARE(parseImageRootProbe("ROOT\nLAYERS\nsha256:a,sha256:b remora-local:mine\n"
                                     "sha256:a " + pub + "-20261101.000000\n", pin),
                 QString());
        // the pin not on the host, or nothing printed at all
        QCOMPARE(parseImageRootProbe("ROOT\nLAYERS\nsha256:a " + pub + "\n", pin), QString());
        QCOMPARE(parseImageRootProbe(QString(), pin), QString());
        // labels naming nothing registered, or a LAYERS row with no tags, answer nothing
        QCOMPARE(parseImageRootProbe("ROOT\nexample/android:16.0.0-latest\nLAYERS\n", pin),
                 QString());
        QCOMPARE(parseImageRootProbe("ROOT\nLAYERS\nsha256:a\n", pin), QString());
    }

    void imageRootProbeFindsDeepestLayerPrefixBeforePin() {
        const QString pin = QStringLiteral("remora-local:mine");
        const QString root = QStringLiteral("remora24:x86_64-public");
        const QString layers = QStringLiteral(
            "LAYERS\n"
            "sha256:a,sha256:b remora24:x86_64-public\n"
            "sha256:a remora24:x86_64\n"
            "sha256:a,sha256:b,sha256:c remora-local:mine\n");

        // An unknown root tag falls back to the deepest registered layer prefix.
        QCOMPARE(parseImageRootProbe(
                     QStringLiteral("ROOT\nexample/android:16.0.0-latest\n") + layers, pin),
                 root);
        // With no root tag, the deepest prefix still wins when the pin is last.
        QCOMPARE(parseImageRootProbe(QStringLiteral("ROOT\n") + layers, pin), root);
    }

    void imageRootProbeMatchesRegistryPortPins() {
        const QString pin = QStringLiteral("registry.example:5000/team/base");
        const QString root = QStringLiteral("remora24:x86_64-public");

        QCOMPARE(parseImageRootProbe(QStringLiteral(
                     "ROOT\nLAYERS\n"
                     "sha256:a,sha256:b registry.example:5000/team/base:latest\n"
                     "sha256:a remora24:x86_64-public\n"), pin),
                 root);
        QCOMPARE(parseImageRootProbe(QStringLiteral(
                     "ROOT\nLAYERS\n"
                     "sha256:x,sha256:y registry.example:5000/team/base:latest\n"
                     "sha256:a,sha256:b registry.example:5000/team/base:v2\n"
                     "sha256:a remora24:x86_64-public\n"), pin + QStringLiteral(":v2")),
                 root);
        QCOMPARE(parseImageRootProbe(QStringLiteral(
                     "ROOT\nLAYERS\n"
                     "sha256:a,sha256:b registry.example:5000/team/base-other:latest\n"
                     "sha256:a remora24:x86_64-public\n"), pin),
                 QString());
    }

    // Labels that name the pin itself say nothing about a base: its own tags — every alias of it,
    // not only the pin's spelling — must not supply a root by the name-suffix rule.
    void imageRootProbeIgnoresALabelNamingThePinItself() {
        const QString pin = QStringLiteral("remora24:x86_64-public-mine");
        const QString other = QStringLiteral("remora24:x86_64-public-other");
        const QString self = "sha256:a,sha256:b " + pin + "," + other + "\n";
        // two tags, and one: no registered image under its layers, so no root
        QCOMPARE(parseImageRootProbe("ROOT\n" + pin + "\n" + other + "\nLAYERS\n" + self, pin),
                 QString());
        QCOMPARE(parseImageRootProbe("ROOT\n" + pin + "\nLAYERS\nsha256:a,sha256:b " + pin + "\n",
                                     pin),
                 QString());
        // a pin spelled without its tag is still itself
        QCOMPARE(parseImageRootProbe("ROOT\nmine:latest\nremora24:x86_64-public-other\nLAYERS\n"
                                     "sha256:a mine:latest," + other + "\n",
                                     QStringLiteral("mine")),
                 QString());
        // the layers still answer: a registered image they genuinely start with is the root
        QCOMPARE(parseImageRootProbe("ROOT\n" + pin + "\n" + other + "\nLAYERS\n" + self +
                                     "sha256:a remora24:x86_64\n", pin),
                 QStringLiteral("remora24:x86_64"));
        // and a registered alias of the pin itself is that image, retagged
        const QString pub = QStringLiteral("remora24:x86_64-public");
        QCOMPARE(parseImageRootProbe("ROOT\nremora-local:mine\n" + pub +
                                     "\nLAYERS\nsha256:a remora-local:mine," + pub + "\n",
                                     QStringLiteral("remora-local:mine")),
                 pub);
        // a label naming another image keeps answering, under its registered alias
        QCOMPARE(parseImageRootProbe("ROOT\n" + pub + "-src\n" + pub +
                                     "\nLAYERS\n" + self, pin),
                 pub);
    }

    // The in-Android updater's channel (it was a VM-only bind until the vm backend retired): one
    // directory per container, bind-mounted where RemoraUpdater looks, and only for an image that
    // carries the updater.
    void updaterChannelIsOnePerContainerAndOnlyWithTheUpdater() {
        RemoraConfig cfg;
        cfg.image.androidVersion = 17;
        cfg.image.imageTag = QStringLiteral("remora24:x86_64-public");  // registered with it
        // another container on the same host gets its own: one Apply cannot reach both devices
        cfg.backend.containerName = QStringLiteral("remora-b");
        QVERIFY(resolve(cfg, Backend::Bare).updaterDir.endsWith("/remora-b"));
        // remote: spelled for the remote shell, which expands it in the run and in the probe
        cfg.backend.sshHost = QStringLiteral("user@host");
        QCOMPARE(resolve(cfg, Backend::Remote).updaterDir,
                 QStringLiteral("$HOME/.local/share/remora/updater/remora-b"));
        // the feature asked for on an image the registry does not know counts too…
        cfg.backend.sshHost.reset();
        cfg.image.imageTag = QStringLiteral("remora-local:custom");
        cfg.image.features = QStringList{QStringLiteral("system_updater")};
        QVERIFY(!resolve(cfg, Backend::Bare).updaterDir.isEmpty());
        // …and an image without the updater (every A17 tag has it; the A16 ones do not) gets no
        // channel and no bind
        cfg.image.features.clear();
        cfg.image.androidVersion = 16;
        cfg.image.imageTag = QStringLiteral("remora23:x86_64-gapps");
        const ResolvedConfig r = resolve(cfg, Backend::Bare);
        QVERIFY(r.updaterDir.isEmpty());
        for (const QString &t : buildDockerRunArgv(r)) QVERIFY(!t.contains("/rezmods"));
    }

    // On bare the channel is a directory in this machine's home, bound ahead of the image.
    void bareUpdaterChannelIsInThisHome() {
        SKIP_ON_WINDOWS("bare's channel is a directory on this machine, and Windows has no bare");
        RemoraConfig cfg;
        cfg.image.androidVersion = 17;
        cfg.image.imageTag = QStringLiteral("remora24:x86_64-public");
        cfg.backend.containerName = QStringLiteral("remora-a");
        const ResolvedConfig r = resolve(cfg, Backend::Bare);
        const QString dir = QDir::homePath() + "/.local/share/remora/updater/remora-a";
        QCOMPARE(r.updaterDir, dir);
        const QStringList argv = buildDockerRunArgv(r);
        QVERIFY(argv.contains(dir + ":/rezmods/updater"));
        QVERIFY(argv.indexOf(dir + ":/rezmods/updater") < argv.indexOf(r.imageTag));
    }

    void updaterBindStalenessReadsTheMountPointOnly() {
        ResolvedConfig r = bareCfg();
        r.updaterDir = QStringLiteral("$HOME/.local/share/remora/updater/remora-bm");
        // a remote container reports its bind source expanded; the mount point is what counts
        QVERIFY(!containerLacksUpdaterBind(
            "/srv/x:/data-diff\n/home/u/.local/share/remora/updater/remora-bm:/rezmods/updater\n",
            r));
        QVERIFY(containerLacksUpdaterBind("/srv/x:/data-diff\n", r));
        r.updaterDir.clear();  // no updater, nothing can be missing
        QVERIFY(!containerLacksUpdaterBind(QString(), r));
        // the bind source is made before docker run, opened to Android's system uid only when
        // this host's user is not that same uid
        const QString prep = updaterDirPrepScript(QStringLiteral("/h/u/d"));
        QVERIFY(prep.contains("D=\"/h/u/d\""));
        QVERIFY(prep.contains("mkdir -p \"$D\""));
        QVERIFY(prep.contains("[ \"$(id -u)\" = 1000 ] || chmod 0777 \"$D\""));
    }

    void mirrorVideoCodecOptIn() {
        // default (h264 / empty) emits no --video-codec token…
        const auto [e0, a0] = buildMirrorArgv(bareCfg(), "localhost:5555");
        for (const QString &t : a0) QVERIFY(!t.startsWith("--video-codec"));
        // …h265 does (needs an on-device HEVC encoder → use_codec2)
        ResolvedConfig c = bareCfg();
        c.videoCodec = "h265";
        const auto [e1, a1] = buildMirrorArgv(c, "localhost:5555");
        QVERIFY(a1.contains("--video-codec=h265"));
    }

    void dockerUseRemoraC2OptIn() {
        QVERIFY(!buildDockerRunArgv(bareCfg()).contains("androidboot.use_remora_c2=1"));
        ResolvedConfig c = bareCfg();
        c.useCodec2 = true;
        QVERIFY(buildDockerRunArgv(c).contains("androidboot.use_remora_c2=1"));
    }

    void mirrorWindowGeometryOptIn() {
        // default: no window-geometry tokens
        const auto [e0, a0] = buildMirrorArgv(bareCfg(), "localhost:5555");
        for (const QString &t : a0) QVERIFY(!t.startsWith("--window-"));
        ResolvedConfig c = bareCfg();
        c.windowWidth = 1880;
        c.windowHeight = 996;
        const auto [e1, a1] = buildMirrorArgv(c, "localhost:5555");
        QVERIFY(a1.contains("--window-width=1880"));
        QVERIFY(a1.contains("--window-height=996"));
        // The frame belongs to the desktop: Remora never asks for a borderless window, at any
        // geometry. (The client has no aspect lock to release — an explicit size just holds.)
        QVERIFY(!a1.contains("--window-borderless"));
        c.windowFullscreen = true;
        const auto [e2, a2] = buildMirrorArgv(c, "localhost:5555");
        QVERIFY(a2.contains("--fullscreen"));
    }

    // Window position: emitted on the windowed path whenever it is set, including 0 (the left or
    // top edge, so the check is has_value, not truthiness) and negative values (a monitor left of
    // or above the primary) verbatim. Neither fullscreen mode carries a position: the mirrored
    // --fullscreen path drops all geometry and --new-display keeps width/height only.
    void mirrorWindowPositionWindowedOnly() {
        const auto noPosition = [](const QStringList &argv) {
            for (const QString &t : argv)
                if (t.startsWith("--window-x") || t.startsWith("--window-y")) return false;
            return true;
        };
        ResolvedConfig c = bareCfg();
        c.windowX = 0;
        c.windowY = -1080;
        const auto [e0, a0] = buildMirrorArgv(c, "localhost:5555");
        QVERIFY(a0.contains("--window-x=0"));
        QVERIFY(a0.contains("--window-y=-1080"));
        c.windowX = -1920;
        const auto [e1, a1] = buildMirrorArgv(c, "localhost:5555");
        QVERIFY(a1.contains("--window-x=-1920"));
        QVERIFY(a1.contains("--window-y=-1080"));
        // Only one of the pair set: the other stays absent.
        ResolvedConfig onlyY = bareCfg();
        onlyY.windowY = 0;
        const auto [e2, a2] = buildMirrorArgv(onlyY, "localhost:5555");
        QVERIFY(a2.contains("--window-y=0"));
        for (const QString &t : a2) QVERIFY(!t.startsWith("--window-x"));

        // Mirrored fullscreen: --fullscreen, no position (nor size).
        c.windowWidth = 1880;
        c.windowHeight = 996;
        const auto [e3, a3] = buildMirrorArgv(c, "localhost:5555", true);
        QVERIFY(a3.contains("--fullscreen"));
        QVERIFY(noPosition(a3));
        for (const QString &t : a3) QVERIFY(!t.startsWith("--new-display"));

        // Separate display: a --new-display session, windowed at the size, no position.
        c.fullscreenSeparateDisplay = true;
        const auto [e4, a4] = buildMirrorArgv(c, "localhost:5555", true);
        bool hasNewDisplay = false;
        for (const QString &t : a4) hasNewDisplay = hasNewDisplay || t.startsWith("--new-display");
        QVERIFY(hasNewDisplay);
        QVERIFY(!a4.contains("--fullscreen"));
        QVERIFY(a4.contains("--window-width=1880"));
        QVERIFY(a4.contains("--window-height=996"));
        QVERIFY(noPosition(a4));
    }

    // Companion apps (bd remora-fgj.1/.2): a Remora-built APK directory bound read-only at
    // /system/system_ext/app/<Name> so PackageManager scans it off a system partition and the app
    // gets FLAG_SYSTEM — the precondition SettingsLib's TileUtils enforces before showing a
    // Settings tile. system_ext is nested under system/ in this device tree, hence the path.
    void companionAppBindVectors() {
        QCOMPARE(companionAppBind(QStringLiteral("/home/u/rezmods/apps/RemoraTweaks")),
                 QStringLiteral("/home/u/rezmods/apps/RemoraTweaks:"
                                "/system/system_ext/app/RemoraTweaks:ro"));
        QCOMPARE(companionAppBind(QStringLiteral("/apps/RemoraTweaks/")),  // trailing slash
                 QStringLiteral("/apps/RemoraTweaks/:/system/system_ext/app/RemoraTweaks:ro"));
        QCOMPARE(companionAppBind(QStringLiteral("/apps/build-out:RemoraTweaks")),  // explicit name
                 QStringLiteral("/apps/build-out:/system/system_ext/app/RemoraTweaks:ro"));

        // "local:" means the dir is HERE and Remora stages it, so the BIND must name the staged
        // host path — never the local one, which does not exist on the guest.
        const QString loc = QStringLiteral("local:/home/u/aosp/out/RemoraTweaks");
        QVERIFY(companionAppIsLocal(loc));
        QCOMPARE(companionAppName(loc), QStringLiteral("RemoraTweaks"));
        QCOMPARE(companionAppSourceDir(loc), QStringLiteral("/home/u/aosp/out/RemoraTweaks"));
        QCOMPARE(companionAppBind(loc, QStringLiteral("/home/u/rezmods")),
                 QStringLiteral("/home/u/rezmods/apps/RemoraTweaks:"
                                "/system/system_ext/app/RemoraTweaks:ro"));
        // …and with no rezmods dir (bare: the docker host IS this machine) it binds in place.
        QCOMPARE(companionAppBind(loc, QString()),
                 QStringLiteral("/home/u/aosp/out/RemoraTweaks:"
                                "/system/system_ext/app/RemoraTweaks:ro"));
        // an explicit name survives the prefix, and the source is still the local dir
        const QString named = QStringLiteral("local:/home/u/out/app-dir:Tweaks");
        QCOMPARE(companionAppSourceDir(named), QStringLiteral("/home/u/out/app-dir"));
        QCOMPARE(companionAppBind(named, QStringLiteral("/rz")),
                 QStringLiteral("/rz/apps/Tweaks:/system/system_ext/app/Tweaks:ro"));
        // unprefixed entries never report a local source — nothing to stage
        QVERIFY(!companionAppIsLocal(QStringLiteral("/apps/RemoraTweaks")));
        QVERIFY(companionAppSourceDir(QStringLiteral("/apps/RemoraTweaks")).isEmpty());

        ResolvedConfig c = macvlanCfg();
        c.companionApps = {QStringLiteral("/apps/RemoraTweaks"), QStringLiteral("/apps/o:Other")};
        const QStringList a = buildDockerRunArgv(c);
        const int i = a.indexOf(
            QStringLiteral("/apps/RemoraTweaks:/system/system_ext/app/RemoraTweaks:ro"));
        QVERIFY(i > 0 && a[i - 1] == QStringLiteral("-v"));
        QVERIFY(a.contains(QStringLiteral("/apps/o:/system/system_ext/app/Other:ro")));
        QVERIFY(i < a.indexOf(c.imageTag));  // binds precede the image, or docker takes them as args
    }

    // bd remora-pzq. "local:" staging was VmDeployer's step and went with the vm backend, so on a
    // remote docker host the form has no execution path: the bind would name a directory on the
    // wrong machine and docker would create it empty — the app silently not installing. The
    // refusal must name exactly the local entries and both ways out, and stay silent for entries
    // that already name a host path.
    void localCompanionAppsAreRefusedForRemote() {
        // Nothing local: silence — host-path entries are the remote-native form.
        QVERIFY(companionAppsRemoteRefusal({}).isEmpty());
        QVERIFY(companionAppsRemoteRefusal({QStringLiteral("/apps/RemoraTweaks")}).isEmpty());
        // One local entry: named, with both remedies.
        const QString one = companionAppsRemoteRefusal(
            {QStringLiteral("local:/home/u/out/RemoraTweaks")});
        QVERIFY(one.contains(QStringLiteral("RemoraTweaks")));
        QVERIFY(one.contains(QStringLiteral("local:")));
        QVERIFY(one.contains(QStringLiteral("drop the \"local:\" prefix")));
        // Mixed: only the local ones are named — the host-path entry is not the problem.
        const QString mixed = companionAppsRemoteRefusal(
            {QStringLiteral("/apps/HostSide"), QStringLiteral("local:/home/u/out/x:Tweaks")});
        QVERIFY(mixed.contains(QStringLiteral("Tweaks")));
        QVERIFY(!mixed.contains(QStringLiteral("HostSide")));
    }

    // Unlike shared folders, these are NOT suppressed by overlayfs: that guard exists because the
    // init-time overlay covers /data and shadows sub-binds beneath it, and /system is not /data.
    void companionAppsSurviveOverlayfs() {
        ResolvedConfig c = macvlanCfg();
        c.useOverlayfs = true;
        c.dataBaseDir = QStringLiteral("/home/u/base");
        c.sharedFolders = {QStringLiteral("/srv/media")};
        c.companionApps = {QStringLiteral("/apps/RemoraTweaks")};
        const QString argv = buildDockerRunArgv(c).join(QLatin1Char(' '));
        QVERIFY(!argv.contains(QLatin1String("/data/media/0/")));       // share suppressed
        QVERIFY(argv.contains(QLatin1String("/system/system_ext/app/RemoraTweaks:ro")));
    }

    // The empty-config contract: an unconfigured profile must produce the argv it produced before
    // this option existed, and adding apps must ADD ONLY the bind pairs — never reorder or drop
    // anything. Comparing an empty list against itself would prove nothing, so the invariant is
    // stated as: argv(with apps) minus the new "-v <bind>" pairs == argv(without), exactly.
    void companionAppsArePurelyAdditive() {
        for (Backend b : {Backend::Bare, Backend::Remote}) {
            ResolvedConfig c = (b == Backend::Remote) ? macvlanCfg() : bareCfg();
            const QStringList without = buildDockerRunArgv(c);
            QVERIFY(!without.join(QLatin1Char(' ')).contains(QLatin1String("system_ext")));

            c.companionApps = {QStringLiteral("/apps/RemoraTweaks")};
            QStringList with = buildDockerRunArgv(c);
            const QString bind =
                QStringLiteral("/apps/RemoraTweaks:/system/system_ext/app/RemoraTweaks:ro");
            const int at = with.indexOf(bind);
            QVERIFY(at > 0 && with[at - 1] == QStringLiteral("-v"));
            with.removeAt(at);
            with.removeAt(at - 1);       // its "-v"
            QCOMPARE(with, without);     // nothing else moved
        }
        // and an empty resolve carries no companion apps at all
        RemoraConfig fresh;
        QVERIFY(resolve(fresh, Backend::Bare).companionApps.isEmpty());
    }

    // The grant has to resolve a PACKAGE from a DIRECTORY: an entry names the bind target, not an
    // app id. `pm list packages -f` reports codePath=package, and the codePath is exactly what we
    // mounted, so the lookup needs no extra config. Must tolerate failure — a platform-signed app
    // already holds the permission by signature and pm grant refuses it outright.
    void companionAppGrantIsResolvedOnDevice() {
        ResolvedConfig c = bareCfg();
        const QString plain = buildDeviceTuneArgv(c, "localhost:5555").last();
        QVERIFY(!plain.contains(QLatin1String("WRITE_SECURE_SETTINGS")));  // default vector clean

        c.companionApps = {QStringLiteral("/apps/RemoraTweaks"), QStringLiteral("/apps/o:Other")};
        const QString tuned = buildDeviceTuneArgv(c, "localhost:5555").last();
        // looks the package up by the path it was mounted at, for both naming forms
        QVERIFY(tuned.contains(QLatin1String("/system/system_ext/app/RemoraTweaks/")));
        QVERIFY(tuned.contains(QLatin1String("/system/system_ext/app/Other/")));
        QVERIFY(!tuned.contains(QLatin1String("/apps/o")));  // host path never reaches the device
        QCOMPARE(tuned.count(QLatin1String("pm grant")), 2);
        QVERIFY(tuned.contains(QLatin1String("android.permission.WRITE_SECURE_SETTINGS")));
        // tolerant: a signature-granted app makes pm grant fail, which must not fail the step
        QVERIFY(tuned.contains(QLatin1String("2>/dev/null; true")));
        // and it is appended, so the pre-existing tune settings are still there
        QVERIFY(tuned.startsWith(plain));
    }

    void sharedFolderBindVectors() {
        QCOMPARE(sharedFolderBind(QStringLiteral("/srv/media")),
                 QStringLiteral("/srv/media:/data/media/0/media"));
        QCOMPARE(sharedFolderBind(QStringLiteral("/srv/media/")),  // trailing slash: same name
                 QStringLiteral("/srv/media/:/data/media/0/media"));
        QCOMPARE(sharedFolderBind(QStringLiteral("/srv/in:Downloads")),
                 QStringLiteral("/srv/in:/data/media/0/Downloads"));
        ResolvedConfig c = macvlanCfg();
        c.sharedFolders = {QStringLiteral("/srv/media"), QStringLiteral("/srv/in:Downloads")};
        const QStringList a = buildDockerRunArgv(c);
        const int i = a.indexOf(QStringLiteral("/srv/media:/data/media/0/media"));
        QVERIFY(i > 0 && a[i - 1] == QStringLiteral("-v"));
        QVERIFY(a.contains(QStringLiteral("/srv/in:/data/media/0/Downloads")));
        QVERIFY(i < a.indexOf(c.imageTag));  // bind options precede the image
        // no shares → the proven default vectors are untouched
        QVERIFY(!buildDockerRunArgv(macvlanCfg())
                     .join(QLatin1Char(' '))
                     .contains(QLatin1String("/data/media/0/")));
    }

    // The grant that makes "Open device storage" work. Golden because it runs as ROOT on the
    // user's machine against a user-chosen path.
    void storageAclVector() {
        // Exact vector: one setfacl, no shell. The elevator's prompt names what it is about to
        // run as root, and there is no script for a path to break out of.
        QCOMPARE(buildStorageAclArgv(QStringLiteral("/home/user/.remora-android-17/upper/media"),
                                     1000),
                 QStringList({"pkexec", "setfacl", "-R", "-m", "u:1000:rwX,d:u:1000:rwx", "--",
                              "/home/user/.remora-android-17/upper/media"}));
        // Both halves in one -m: the access entry AND the default one new children inherit.
        // Drop either and the grant either misses what exists or goes stale on the next file
        // the device writes — the whole reason this is an ACL and not a chmod.
        const QString spec = buildStorageAclArgv(QStringLiteral("/m"), 1000)[4];
        QVERIFY(spec.contains(QStringLiteral("u:1000:rwX")));   // what is there now
        QVERIFY(spec.contains(QStringLiteral("d:u:1000:rwx"))); // what the device creates later
        // A path that would break out of a shell must ride through as one argv element, and the
        // '--' keeps a leading-dash dir from being read as a flag.
        const QStringList evil = buildStorageAclArgv(QStringLiteral("-rf /; echo \"x"), 1000);
        QCOMPARE(evil.last(), QStringLiteral("-rf /; echo \"x"));
        QCOMPARE(evil.at(evil.size() - 2), QStringLiteral("--"));
        // the elevator is swappable for a terminal run, and nothing else moves
        const QStringList sudo =
            buildStorageAclArgv(QStringLiteral("/m"), 1000, QStringLiteral("sudo"));
        QCOMPARE(sudo.first(), QStringLiteral("sudo"));
        QCOMPARE(sudo.mid(1), buildStorageAclArgv(QStringLiteral("/m"), 1000).mid(1));
    }

    // bd remora-z84a — a data dir under /tmp is a ramdisk and gets the sync pair. Only /tmp
    // itself and what is below it; the spellings a user really types fold to the same answer.
    void volatileDataDirIsExactlyUnderTmp() {
        for (const char *p : {"/tmp", "/tmp/", "/tmp/remora", "/tmp/remora/", "//tmp/remora",
                              "/tmp//remora", "///tmp", "/tmp/./remora", "/home/../tmp/remora",
                              "/tmp/a b\nc"})
            QVERIFY2(isVolatileDataDir(QString::fromUtf8(p)), p);
        for (const char *p : {"/tmpfoo", "/tmpfoo/remora", "/tmp.d/remora", "/var/tmp/remora",
                              "/home/user/tmp/remora", "tmp/remora", "./tmp", "~/tmp",
                              "~/remora-data", "~", "", "/", "/tmp/../home/remora", " /tmp"})
            QVERIFY2(!isVolatileDataDir(QString::fromUtf8(p)), p);
    }

    void dataSyncInGolden() {
        const QStringList a = buildDataSyncInArgv(QStringLiteral("/home/user/.remora-ram-disk"),
                                                  QStringLiteral("/tmp/remora-ram"));
        const QString script = QStringLiteral(
            "set -e\n"
            "cd /sync/parent\n"
            "d=./$1\n"
            "if [ -L \"$d\" ] || { [ -e \"$d\" ] && [ ! -d \"$d\" ]; }; then\n"
            "  echo \"remora: the durable data dir $1 is not a plain directory\" >&2; exit 1\n"
            "fi\n"
            "if [ -d \"$d.remora-ready\" ]; then\n"
            "  if [ -e \"$d\" ]; then rm -rf \"$d.remora-old\"; mv \"$d\" \"$d.remora-old\"; fi\n"
            "  mv \"$d.remora-ready\" \"$d\"\n"
            "fi\n"
            "if [ ! -e \"$d\" ] && [ -d \"$d.remora-old\" ]; then mv \"$d.remora-old\" \"$d\"; fi\n"
            "rm -rf \"$d.remora-old\" \"$d.remora-new\"\n"
            "live=$(ls -A /sync/live)\n"
            "if [ -n \"$live\" ]; then echo \"remora: the live data dir is not empty, kept\"; "
            "exit 0; fi\n"
            "if [ ! -d \"$d\" ]; then exit 0; fi\n"
            "src=$(ls -A \"$d\")\n"
            "if [ -z \"$src\" ]; then exit 0; fi\n"
            "cp -a \"$d/.\" /sync/live/\n");
        QCOMPARE(a, QStringList({"docker", "run", "--rm", "--privileged", "--network", "none",
                                 "--mount", "type=bind,source=/home/user,target=/sync/parent",
                                 "--mount", "type=bind,source=/tmp/remora-ram,target=/sync/live",
                                 "busybox", "sh", "-c", script, "remora-sync",
                                 ".remora-ram-disk"}));
    }

    void dataSyncOutGolden() {
        const QStringList a = buildDataSyncOutArgv(QStringLiteral("/tmp/remora-ram"),
                                                   QStringLiteral("/home/user/.remora-ram-disk"));
        QCOMPARE(a.mid(0, 10),
                 QStringList({"docker", "run", "--rm", "--privileged", "--network", "none",
                              "--mount", "type=bind,source=/home/user,target=/sync/parent",
                              "--mount",
                              "type=bind,source=/tmp/remora-ram,target=/sync/live,readonly"}));
        QCOMPARE(a.mid(10, 3), QStringList({"busybox", "sh", "-c"}));
        QCOMPARE(a.mid(14), QStringList({"remora-sync", ".remora-ram-disk"}));
        // same prologue (finish an interrupted swap) as sync-in, then the copy-aside-and-swap body
        const QString prologue = buildDataSyncInArgv(QStringLiteral("/home/user/.remora-ram-disk"),
                                                     QStringLiteral("/tmp/remora-ram"))
                                     .at(13)
                                     .section(QStringLiteral("live=$("), 0, 0);
        QCOMPARE(a.at(13), prologue + QStringLiteral(
                                          "cp -a /sync/live \"$d.remora-new\"\n"
                                          "sync\n"
                                          "mv \"$d.remora-new\" \"$d.remora-ready\"\n"
                                          "sync\n"
                                          "if [ -e \"$d\" ]; then mv \"$d\" \"$d.remora-old\"; fi\n"
                                          "mv \"$d.remora-ready\" \"$d\"\n"
                                          "rm -rf \"$d.remora-old\"\n"
                                          "sync\n"));
        // the durable copy is only ever replaced by a COMPLETE one: the copy lands in .remora-new
        // and is renamed .remora-ready only after it finished; the swap happens after that
        const QString s = a.at(13);
        QVERIFY(s.indexOf(QStringLiteral("cp -a /sync/live")) <
                s.indexOf(QStringLiteral("mv \"$d.remora-new\" \"$d.remora-ready\"")));
        QVERIFY(s.indexOf(QStringLiteral("mv \"$d.remora-new\" \"$d.remora-ready\"")) <
                s.indexOf(QStringLiteral("mv \"$d\" \"$d.remora-old\"; fi\nmv")));
        QVERIFY(s.startsWith(QStringLiteral("set -e\n")));
    }

    // Paths reach the container only as mount sources and as $1 — never as script text — and a
    // path docker's mount syntax would split is quoted rather than split.
    void dataSyncPathsNeverEnterTheScript() {
        const QString evil = QStringLiteral("/home/user/x\"; rm -rf / #,y:z/$(reboot) data");
        const QStringList in = buildDataSyncInArgv(evil, QStringLiteral("/tmp/r,a:m"));
        const QStringList out = buildDataSyncOutArgv(QStringLiteral("/tmp/r,a:m"), evil);
        for (const QStringList &a : {in, out}) {
            QCOMPARE(a.size(), 16);
            QCOMPARE(a.at(15), QStringLiteral("$(reboot) data"));  // $1, as one argv element
            QVERIFY(!a.at(13).contains(QStringLiteral("reboot")));
            QVERIFY(!a.at(13).contains(QStringLiteral("user")));
            QCOMPARE(a.at(7), QStringLiteral(
                                  "type=bind,\"source=/home/user/x\"\"; rm -rf / #,y:z\","
                                  "target=/sync/parent"));
            QVERIFY(a.at(9).startsWith(
                QStringLiteral("type=bind,\"source=/tmp/r,a:m\",target=/sync/live")));
        }
        // a name starting with '-' is not an option anywhere: the script works on ./<name>
        const QStringList dash = buildDataSyncOutArgv(QStringLiteral("/tmp/r"),
                                                      QStringLiteral("/home/user/-rf"));
        QCOMPARE(dash.last(), QStringLiteral("-rf"));
        QVERIFY(dash.at(13).contains(QStringLiteral("d=./$1\n")));
        // the spellings fold: trailing slash, "//", "."
        QCOMPARE(buildDataSyncOutArgv(QStringLiteral("/tmp//r/"), QStringLiteral("/home//user/./d/")),
                 buildDataSyncOutArgv(QStringLiteral("/tmp/r"), QStringLiteral("/home/user/d")));
        // a durable dir right under / still has a parent to mount
        QCOMPARE(buildDataSyncInArgv(QStringLiteral("/d"), QStringLiteral("/tmp/r")).at(7),
                 QStringLiteral("type=bind,source=/,target=/sync/parent"));
    }

    // A pair that cannot be synced safely yields no argv at all, for the caller to refuse.
    void dataSyncRefusesUnsafePairs() {
        const QList<QPair<QString, QString>> bad{
            {QString(), QStringLiteral("/tmp/r")},                       // durable empty
            {QStringLiteral("/home/user/d"), QString()}, // live empty
            {QStringLiteral("~/d"), QStringLiteral("/tmp/r")},           // not absolute
            {QStringLiteral("/home/user/d"), QStringLiteral("tmp/r")}, // not absolute
            {QStringLiteral("/"), QStringLiteral("/tmp/r")},             // durable is /
            {QStringLiteral("//"), QStringLiteral("/tmp/r")},            // still /
            {QStringLiteral("/tmp/r"), QStringLiteral("/tmp/r/")},       // the same dir
            {QStringLiteral("/tmp/r"), QStringLiteral("/tmp/r/live")},   // live inside durable
            {QStringLiteral("/tmp/r/d"), QStringLiteral("/tmp/r")},      // durable inside live
            {QStringLiteral("/home/d"), QStringLiteral("/")},            // durable inside live /
            {QStringLiteral("/home/d"), QStringLiteral("/home/d.remora-new")},  // sync's own sibling
            {QStringLiteral("/home/d"), QStringLiteral("/home/d.remora-old/x")},
        };
        for (const auto &[durable, live] : bad) {
            QVERIFY2(buildDataSyncInArgv(durable, live).isEmpty(), qPrintable(durable + " " + live));
            QVERIFY2(buildDataSyncOutArgv(live, durable).isEmpty(), qPrintable(durable + " " + live));
        }
        // a longer name that merely CONTAINS the other is a different directory, and fine
        QVERIFY(!buildDataSyncOutArgv(QStringLiteral("/tmp/rr"), QStringLiteral("/tmp/r")).isEmpty());
        QVERIFY(!buildDataSyncOutArgv(QStringLiteral("/tmp/r"), QStringLiteral("/tmp/rr")).isEmpty());
        QVERIFY(!buildDataSyncOutArgv(QStringLiteral("/home/d.remora"), QStringLiteral("/home/d"))
                     .isEmpty());
    }

    // The resolver hands a local profile's /tmp data dir through untouched: not rewritten to the
    // home default, not refused for being on a tmpfs.
    void resolverKeepsALocalDataDirUnderTmp() {
        for (const char *p : {"/tmp/remora-ram", "/tmp"}) {
            RemoraConfig rc;
            rc.backend.dataDir = QString::fromUtf8(p);
            const ResolvedConfig r = resolve(rc, Backend::Bare);
            QCOMPARE(r.dataDir, QString::fromUtf8(p));
            QVERIFY(isVolatileDataDir(r.dataDir));
        }
    }

    void deviceTuneVector() {
        // independent audio is unconditional; the animation duration scales are NOT written at
        // all any more, so Developer options is the one place they are set (they used to be
        // re-pinned on every connect, which silently undid the user's choice).
        const QStringList expected{
            "adb", "-s", "localhost:5555", "shell",
            "settings put system multi_audio_focus_enabled 1; "
            "settings put global verifier_verify_adb_installs 0; "
            "settings put global package_verifier_enable 0"
            "; dumpsys webviewupdate 2>/dev/null | grep -q 'Current WebView package is null' && "
            "{ w=$(dumpsys webviewupdate 2>/dev/null | grep -m1 -oE 'Valid package [a-zA-Z0-9._]+' "
            "| cut -d' ' -f3); [ -n \"$w\" ] && cmd webviewupdate set-webview-implementation \"$w\""
            "; }; true"};
        QCOMPARE(buildDeviceTuneArgv(bareCfg(), "localhost:5555"), expected);
        ResolvedConfig c = bareCfg();
        QVERIFY(!buildDeviceTuneArgv(c, "localhost:5555").last().contains("animation_scale"));
        QVERIFY(!buildDeviceTuneArgv(c, "localhost:5555").last().contains("animator_duration"));
        // fps ≤ 60 (or unset) → no refresh-rate settings (the 60Hz default policy is correct);
        // fps > 60 → peak+min pinned so SF's render clamp follows the raised mode (remora-mzw).
        QVERIFY(!buildDeviceTuneArgv(c, "localhost:5555").last().contains("peak_refresh_rate"));
        c.fps = 120;
        const QString tuned = buildDeviceTuneArgv(c, "localhost:5555").last();
        QVERIFY(tuned.contains("peak_refresh_rate 120"));
        QVERIFY(tuned.contains("min_refresh_rate 120"));
        // WebView provider selection (bd remora-4ei.48): unconditional in the vector, but a no-op
        // on a device that already has one — the whole thing hangs off the "is null" probe, so a
        // healthy device is never re-selected (which would restart relros under running WebViews).
        QVERIFY(tuned.contains("Current WebView package is null"));
        QVERIFY(tuned.contains("cmd webviewupdate set-webview-implementation"));
        // the package is READ from dumpsys, never hardcoded: naming the wrong provider is a no-op
        // that leaves the device broken while looking fixed
        QVERIFY(!tuned.contains("set-webview-implementation com."));
        QVERIFY(tuned.contains("grep -m1 -oE 'Valid package"));
        // and the step never fails the connect: no provider found ⇒ the && short-circuits and the
        // block's own trailing `true` swallows it. Checked as the block's tail rather than the
        // vector's, because fps and companion-app grants append after it.
        QVERIFY(tuned.contains("; }; true"));
    }

    // The refresh-rate pin starts strictly above 60. An explicit 60 is what a default profile
    // resolves to, so a `>= 60` threshold would rewrite the refresh-rate settings on every
    // default connect.
    void deviceTuneRefreshRateBoundary() {
        ResolvedConfig c = bareCfg();
        const QStringList unset = buildDeviceTuneArgv(c, "localhost:5555");
        c.fps = 60;
        const QStringList at60 = buildDeviceTuneArgv(c, "localhost:5555");
        QVERIFY(!at60.last().contains("peak_refresh_rate"));
        QVERIFY(!at60.last().contains("min_refresh_rate"));
        QCOMPARE(at60, unset);
        // Check each full command so a longer value or a second write cannot slip through.
        for (int fps : {61, 90}) {
            c.fps = fps;
            const QStringList commands = buildDeviceTuneArgv(c, "localhost:5555").last().split("; ");
            QCOMPARE(commands.filter("peak_refresh_rate"),
                     QStringList{QStringLiteral("settings put system peak_refresh_rate %1").arg(fps)});
            QCOMPARE(commands.filter("min_refresh_rate"),
                     QStringList{QStringLiteral("settings put system min_refresh_rate %1").arg(fps)});
        }
    }

    // Guest timezone (bd remora-c8t): emitted only when resolved (the resolver leaves it empty —
    // the host fill is engine-side, so the default tune vector above stays byte-identical),
    // guarded on the current value because a CHANGE broadcasts to every app, and validated to
    // IANA shape because the zone lands inside a quoted shell word.
    void deviceTuneTimezone() {
        ResolvedConfig c = bareCfg();
        QVERIFY(!buildDeviceTuneArgv(c, "localhost:5555").last().contains("timezone"));
        c.timezone = QStringLiteral("Europe/Berlin");
        const QString tz = buildDeviceTuneArgv(c, "localhost:5555").last();
        QVERIFY(tz.contains(QStringLiteral(
            "[ \"$(getprop persist.sys.timezone)\" = 'Europe/Berlin' ] || "
            "setprop persist.sys.timezone 'Europe/Berlin'")));
        // A zone that fails the pattern is DROPPED, not quoted harder — it reaches a shell.
        c.timezone = QStringLiteral("Bad'; reboot; '");
        QVERIFY(!buildDeviceTuneArgv(c, "localhost:5555").last().contains("reboot"));
        QVERIFY(!buildDeviceTuneArgv(c, "localhost:5555").last().contains("timezone"));
    }

    void sourcePatchApplyCommands() {
        // Fixture repointed (bd remora-31sq): omx_codecs was deleted with the other
        // series that patched projects no longer in any tree. sensors_hal is a live equivalent —
        // a distinct project, so the per-project command grouping is still what is under test.
        const QStringList cmds = buildApplyPatchCommands(
            {"sensors_hal", "minigbm_rendernode"}, "/src/tree", "/opt/remora/vendor/source-patches", 16);
        QVERIFY(cmds.filter("hardware/interfaces").size() >= 3);
        // NO `git init` anywhere (bd remora-31sq): no current series creates a project, and
        // initing an absent one manufactured an empty repo whose every per-file step then failed
        // "does not exist in index" — plus zero-commit litter no manifest owns. Absent is now a
        // one-line SKIP (or a FATAL when a feature requires the series); the gate is exercised
        // for real in test_engine's absentProjectIsSkippedNotInited.
        for (const QString &c : cmds) QVERIFY(!c.contains("git init"));
        QVERIFY(!cmds.filter("is not in this tree").isEmpty());
        QVERIFY(!cmds.filter("0001-cros_gralloc").isEmpty());
        // a disabled patch contributes nothing
        for (const QString &c : cmds) QVERIFY(!c.contains("v4l2_codec2"));
        // defaults are the golden stack (hw_encoder is deliberately NOT among them any more —
        // c2-va is staged from vendor/source-build, see c2vaIsNotInTheApplyPath)
        QVERIFY(defaultSourcePatchSet(16).contains("minigbm_rendernode"));
        // the sensors pair is opt-in (NOT default) and spans two projects when enabled
        QVERIFY(!defaultSourcePatchSet(16).contains("sensors_hal"));
        QVERIFY(!defaultSourcePatchSet(16).contains("sensors_product"));
        const QStringList sens = buildApplyPatchCommands(
            {"sensors_hal", "sensors_product"}, "/src/tree", "/root", 16);
        QVERIFY(!sens.filter("hardware/interfaces").isEmpty());
        QVERIFY(!sens.filter("0001-sensors-example-HAL-remora-host-injectable-accel-gyr.patch")
                     .isEmpty());
        QVERIFY(!sens.filter("$d/sensors.patch").isEmpty());
        // ...and the dir it resolves from is emitted, shared series + -a<N> override
        QVERIFY(!sens.filter("d=/root/device-remora-sensors-a16").isEmpty());
    }

    // Two patches sharing one project must reset that project only ONCE — else the later patch's
    // reset wipes the earlier one.
    void sourcePatchSharedProjectResetsOnce() {
        // Fixture repointed (bd remora-31sq): device_sepolicy is gone. minigbm_amdgpu_no_dri
        // and minigbm_gralloc0_metadata are two live series sharing external/minigbm, which is the
        // only property this test needs — one unconditional pre-apply reset for a shared project.
        const QStringList apply = buildApplyPatchCommands(
            {"minigbm_amdgpu_no_dri", "minigbm_gralloc0_metadata"}, "/src/tree", "/root", 16);
        // Count only the UNCONDITIONAL pre-apply reset. Each patch command also carries a
        // reset --hard on its failure path (rewinding a conflicted 3-way so it is a clean skip),
        // which is a different thing and must not be counted here — that one runs only when a
        // patch fails, and it rewinds to the last committed patch rather than wiping the series.
        int resets = 0;
        for (const QString &c : apply)
            if (c.contains("external/minigbm") && c.contains("reset --hard")
                && !c.contains("tree left clean")) ++resets;
        QCOMPARE(resets, 1);
        // both projects' patches still applied
        QVERIFY(!apply.filter("minigbm").isEmpty());
        // and the pre-sync reset dedups too
        const QStringList reset =
            buildResetCommands({"minigbm_amdgpu_no_dri", "minigbm_gralloc0_metadata"}, "/src/tree");
        QCOMPARE(reset.filter("external/minigbm").size(), 1);
    }

    // A series that stops applying across an Android bump gets a per-version override directory,
    // while the shared series keeps serving every other version untouched. The choice is emitted
    // as shell rather than decided here, because patchRoot lives on the build host — which may be
    // a remote box — so probing the directory in C++ would test the wrong filesystem.
    void sourcePatchVersionAwareDir() {
        for (int ver : {16, 17}) {
            const QStringList cmds =
                buildApplyPatchCommands({"minigbm_rendernode"}, "/src/tree", "/root", ver);
            const QString pick = cmds.filter(QStringLiteral("d=/root/external-minigbm")).value(0);
            QVERIFY(!pick.isEmpty());
            // prefers the version override...
            QVERIFY(pick.contains(QStringLiteral("d=/root/external-minigbm-a%1").arg(ver)));
            // ...and falls back to the shared series when that directory is absent
            QVERIFY(pick.contains("[ -d \"$d\" ] || d=/root/external-minigbm"));
            // patches are read through the resolved variable, never a baked-in path
            QVERIFY(!cmds.filter("$d/0001-cros_gralloc").isEmpty());
            for (const QString &c : cmds) QVERIFY(!c.contains("/root/external-minigbm/0001-"));
            // The resolution must be ONE compound command. Callers join with " && ", so a bare
            // `d=A; [ -d ] || d=B` splits the chain: after any earlier patch fails the assignment
            // is skipped, yet the step following the `;` still runs — applying this group's
            // patches out of the previous group's directory. Shipped exactly that bug once.
            QVERIFY(pick.startsWith("{ ") && pick.endsWith("; }"));
        }
    }

    // `git apply --3way` stages what it applies, and `git am` refuses to run against a dirty
    // index ("Dirty index: cannot apply patches"), so a plain-diff step MUST commit or a mailbox
    // patch behind it in the same project dies. A real build hit this.
    // NO PROJECT MIXES THE TWO STYLES TODAY (checked against the registry, bd
    // remora-31sq; the one that did left the manifests). The obligation is
    // therefore asserted on the plain-diff step ALONE rather than through a mixed pair: it has to
    // commit whether or not a mailbox patch currently follows it, because the day one does is
    // exactly the day nobody re-derives this.
    void sourcePatchPlainDiffCommitsBeforeMbox() {
        const QStringList cmds = buildApplyPatchCommands(
            {"boot_animation"}, "/src/tree", "/root", 17);
        const QString diffStep = cmds.filter("apply --reverse --check").value(0);
        QVERIFY(!diffStep.isEmpty());
        QVERIFY(diffStep.contains("commit -qm"));
        // and it must not commit an empty index (git commit would fail the chain)
        QVERIFY(diffStep.contains("diff --cached --quiet ||"));
        // The mbox branch's own 3-way fallback stages too, so it has the same obligation —
        // missing it let one fallback take every later mailbox patch in the project down.
        const QStringList mbox = buildApplyPatchCommands(
            {"surfaceview_secure", "shell_update_owner", "statusbar_hide_list"}, "/src/tree",
            "/root", 17);
        const QString amStep = mbox.filter("am --keep-cr").value(0);
        QVERIFY(!amStep.isEmpty());
        QVERIFY(amStep.contains("apply --3way"));
        QVERIFY(amStep.contains("commit -qm"));
        QVERIFY(amStep.contains("diff --cached --quiet ||"));
        // ...and a conflicted 3-way must rewind rather than leave <<<<<<< in the tree
        QVERIFY(amStep.contains("reset --hard"));
        QVERIFY(amStep.contains("tree left clean"));
        // one project, so the unconditional pre-apply reset happens exactly once
        int resets = 0;
        for (const QString &c : cmds)
            if (c.contains("device/remora") && c.contains("reset --hard")
                && !c.contains("tree left clean")) ++resets;
        QCOMPARE(resets, 1);
    }

    // A patch that fails to apply used to end in an echo that EXITS 0 — callers join with " && ",
    // so the build completed green hours later with the feature's code absent from the image
    // (bd remora-82c.1; the sensors incident of bd remora-4ei.53 arrived by the other door). A
    // patch some requested feature depends on must instead fail the pass loudly, named; a patch
    // no feature asked for keeps the warn-and-continue that lets a series being ported limp.
    void sourcePatchRequiredByFeatureFailsLoudlyOnConflict() {
        // The registry ties sensors → {sensors_hal, sensors_product}; the map is what the apply
        // commands consume.
        const QMap<QString, QString> owners =
            featureRequiredPatchOwners({QStringLiteral("sensors")});
        QCOMPARE(owners.value(QStringLiteral("sensors_hal")), QStringLiteral("sensors"));
        QCOMPARE(owners.value(QStringLiteral("sensors_product")), QStringLiteral("sensors"));
        // An empty feature set resolves to the default build set, which does not include sensors.
        QVERIFY(!featureRequiredPatchOwners({}).contains(QStringLiteral("sensors_hal")));

        const QStringList cmds = buildApplyPatchCommands(
            {"sensors_hal", "minigbm_rendernode"}, "/src/tree", "/root", 16, {}, owners);
        // The required patch's failure arm hard-fails, naming the feature — and still rewinds
        // first, so the tree hygiene contract is unchanged.
        const QString required = cmds.filter("FATAL: patch").value(0);
        QVERIFY(!required.isEmpty());
        QVERIFY(required.contains(QStringLiteral("sensors_hal")));
        QVERIFY(required.contains(QStringLiteral("feature(s) sensors")));
        QVERIFY(required.contains(QStringLiteral("false; }")));
        QVERIFY(required.contains(QStringLiteral("reset --hard")));
        QVERIFY(!required.contains(QStringLiteral("SKIPPED")));
        // The unrequired patch keeps the soft skip, byte-identical to before. Select its APPLY
        // command — the same filename also appears in the missing-file guard, which has no arm.
        QString soft;
        for (const QString &c : cmds)
            if (c.contains(QStringLiteral("0001-cros_gralloc")) &&
                c.contains(QStringLiteral("--3way")))
                soft = c;
        QVERIFY(!soft.isEmpty());
        QVERIFY(soft.contains(QStringLiteral("WARN patch SKIPPED (conflicts)")));
        QVERIFY(!soft.contains(QStringLiteral("FATAL")));
        // And with no owners map at all, everything keeps the old contract.
        const QStringList plain = buildApplyPatchCommands(
            {"sensors_hal"}, "/src/tree", "/root", 16);
        QVERIFY(plain.filter("FATAL: patch").isEmpty());
    }

    // The globbed backport series skips a patch already in history by matching `git log
    // --format=%f` against the filename slug. %f re-slugifies the subject, so the fallback must
    // commit under the BARE slug — a "backport: <slug>" subject yields "backport-<slug>", never
    // matches, and the whole series re-applies on every run (measured: one patch landed 5×).
    void sourcePatchBackportCommitMatchesSkipCheck() {
        const QStringList cmds = buildApplyPatchCommands(
            {"lineage_platform_backport"}, "/src/tree", "/root", 17);
        const QString loop = cmds.filter("am --keep-cr").value(0);
        QVERIFY(!loop.isEmpty());
        QVERIFY(loop.contains("grep -q \"^$s\""));    // PREFIX: $s is the truncated filename slug
        QVERIFY2(!loop.contains("grep -qx"), "exact match never fires — %f is the full slug");
        QVERIFY(loop.contains("commit -qm \"$s\""));  // must round-trip through %f
        QVERIFY2(!loop.contains("backport: $s"), "prefixed subject breaks the skip check");
    }

    // A series can be subsumed upstream for one Android version — the A17 device tree already
    // carries every hunk of the v4l2_codec2 series — where re-applying is a no-op that only emits
    // alarming "patch does not apply" noise. A SKIP marker in the override dir turns the whole
    // series off for that version while the shared series keeps serving the others.
    void sourcePatchSkipMarkerGuardsEveryApply() {
        const QStringList cmds =
            buildApplyPatchCommands({"v4l2_encoder"}, "/src/tree", "/root", 17);
        // the marker is announced once, from the resolution step
        QVERIFY(!cmds.filter("[ -f \"$d/SKIP\" ] && echo").isEmpty());
        // and every apply command is guarded by it — a half-guarded series would apply in part
        int applies = 0;
        for (const QString &c : cmds) {
            if (!c.contains("am --keep-cr") && !c.contains("apply --reverse --check")) continue;
            ++applies;
            QVERIFY2(c.contains("[ -f \"$d/SKIP\" ] ||"), qPrintable("unguarded apply: " + c));
        }
        QCOMPARE(applies, 5);  // the series' five patches (the AV1 enum is its own entry now)
    }

    // vendor/remora's rc files exec /vendor/bin binaries that only its vendor.mk installs, as a
    // copied file or as a built package. An exec of a binary the image lacks fails silently at
    // boot (remora.common.rc records that happening once), so every exec target must be one of
    // them, every copied source must exist, and every package must be a module defined here.
    // Read from the SOURCE tree: the project is staged into the build, never installed.
    void vendorMkInstallsEveryVendorBinTheRcFilesExec() {
        const QString dir = sourcePath(QStringLiteral("vendor/source-build/vendor-remora"));
        struct Entry {
            QString value;
            int line;
        };
        // Values assigned to `var` in a makefile, each with its 1-based line. As make reads it:
        // backslash continuations join physical lines into one logical line FIRST, then a '#'
        // comments out the rest of that logical line (so a comment ending in '\' swallows the
        // next line too); `+=` appends, `:=`/`=`/`?=` reset.
        const auto mkValues = [](const QString &text, const QString &var) {
            static const QRegularExpression assign(
                QStringLiteral("^\\s*(?:override\\s+)?([A-Za-z0-9_.]+)\\s*(\\+=|:=|\\?=|=)"));
            static const QRegularExpression ws(QStringLiteral("\\s+"));
            QList<Entry> out;
            QList<Entry> logical;  // the physical pieces of one logical line
            const auto flush = [&] {
                bool comment = false, matched = false, mine = false;
                for (int k = 0; k < logical.size(); ++k) {
                    QString body = logical.at(k).value;
                    if (comment) break;
                    const int hash = body.indexOf(QLatin1Char('#'));
                    if (hash >= 0) {
                        body.truncate(hash);
                        comment = true;
                    }
                    if (k == 0) {
                        const auto m = assign.match(body);
                        if (!m.hasMatch()) break;
                        matched = true;
                        mine = m.captured(1) == var;
                        if (mine && m.captured(2) != QLatin1String("+=")) out.clear();
                        body = body.mid(m.capturedEnd(0));
                    }
                    if (matched && mine)
                        for (const QString &v : body.split(ws, Qt::SkipEmptyParts))
                            out.append({v, logical.at(k).line});
                }
                logical.clear();
            };
            const QStringList lines = text.split(QLatin1Char('\n'));
            for (int i = 0; i < lines.size(); ++i) {
                QString raw = lines.at(i);
                if (raw.endsWith(QLatin1Char('\r'))) raw.chop(1);
                const bool next = raw.trimmed().endsWith(QLatin1Char('\\'));
                if (next) raw = raw.trimmed().chopped(1);
                logical.append({raw, i + 1});
                if (!next) flush();
            }
            flush();
            return out;
        };
        // The command an rc `exec` runs (the first word after `--`), with its line; comments skipped.
        const auto rcExecs = [](const QString &text) {
            static const QRegularExpression exec(
                QStringLiteral("^exec(?:_background)?(?:\\s+\\S+)*?\\s+--\\s+(\\S+)"));
            QList<Entry> out;
            const QStringList lines = text.split(QLatin1Char('\n'));
            for (int i = 0; i < lines.size(); ++i) {
                const QString t = lines.at(i).trimmed();
                if (t.startsWith(QLatin1Char('#'))) continue;
                const auto m = exec.match(t);
                if (m.hasMatch()) out.append({m.captured(1), i + 1});
            }
            return out;
        };
        // The modules a blueprint declares: type, top-level name, and the properties that move a
        // binary's installed name (stem/filename, suffix, relative_install_path/sub_dir). One
        // property per line, as bpfmt writes them; `//` comments dropped, braces counted outside
        // string literals. An install-name property in a nested block (arch:, target:) is not
        // resolved, only recorded, so such a module never satisfies an exec by a guessed name.
        struct BpModule {
            QString type, name, stem, suffix, dir;
            bool nested = false;
        };
        const auto bpModules = [](const QString &text) {
            static const QRegularExpression start(QStringLiteral("^\\s*([A-Za-z0-9_]+)\\s*\\{"));
            static const QRegularExpression prop(QStringLiteral(
                "^\\s*(name|stem|filename|suffix|relative_install_path|sub_dir)\\s*:\\s*\"([^\"]*)\""));
            QList<BpModule> out;
            int depth = 0;
            bool inModule = false;
            for (const QString &raw : text.split(QLatin1Char('\n'))) {
                QString code;
                int braces = 0;
                bool str = false;
                for (int k = 0; k < raw.size(); ++k) {
                    const QChar c = raw.at(k);
                    if (str) {
                        if (c == u'\\' && k + 1 < raw.size()) {
                            code += c;
                            code += raw.at(++k);
                            continue;
                        }
                        if (c == u'"') str = false;
                    } else if (c == u'"') {
                        str = true;
                    } else if (c == u'/' && k + 1 < raw.size() && raw.at(k + 1) == u'/') {
                        break;
                    } else if (c == u'{') {
                        ++braces;
                    } else if (c == u'}') {
                        --braces;
                    }
                    code += c;
                }
                if (depth == 0) {
                    const auto m = start.match(code);
                    inModule = m.hasMatch();
                    if (inModule) {
                        BpModule mod;
                        mod.type = m.captured(1);
                        out.append(mod);
                    }
                } else if (inModule) {
                    const auto m = prop.match(code);
                    if (m.hasMatch()) {
                        const QString key = m.captured(1), value = m.captured(2);
                        BpModule &mod = out.last();
                        if (depth > 1) {
                            if (key != QLatin1String("name")) mod.nested = true;
                        } else if (key == QLatin1String("name")) {
                            mod.name = value;
                        } else if (key == QLatin1String("stem") || key == QLatin1String("filename")) {
                            mod.stem = value;
                        } else if (key == QLatin1String("suffix")) {
                            mod.suffix = value;
                        } else {
                            mod.dir = value;
                        }
                    }
                }
                depth = qMax(0, depth + braces);
                if (depth == 0) inModule = false;
            }
            return out;
        };
        const QString kBin = QStringLiteral("$(TARGET_COPY_OUT_VENDOR)/bin/");
        // Why an exec of /vendor/bin/<bin> is NOT covered, or empty when it is: a copy lands on
        // that path, or a package names a binary module whose installed name is exactly <bin>.
        const auto execFault = [&kBin](const QString &bin, const QStringList &copiedBins,
                                       const QStringList &packages,
                                       const QList<BpModule> &modules) -> QString {
            if (copiedBins.contains(bin)) return {};
            static const QStringList binaryTypes{QStringLiteral("cc_binary"),
                                                 QStringLiteral("sh_binary")};
            QStringList why;
            for (const BpModule &m : modules) {
                if (m.name.isEmpty() || !packages.contains(m.name)) continue;
                const QString base = (m.stem.isEmpty() ? m.name : m.stem) + m.suffix;
                const QString installed = m.dir.isEmpty() ? base : m.dir + QLatin1Char('/') + base;
                if (m.name != bin && installed != bin) continue;
                if (!binaryTypes.contains(m.type))
                    why << QStringLiteral("package %1 is a %2, not a binary").arg(m.name, m.type);
                else if (m.nested)
                    why << QStringLiteral("package %1 sets its install name in a nested block")
                               .arg(m.name);
                else if (installed != bin)
                    why << QStringLiteral("package %1 installs as %2%3").arg(m.name, kBin, installed);
                else
                    return {};
            }
            return QStringLiteral("vendor.mk neither copies a file to %1%2 nor names a binary "
                                  "package installed as %2")
                       .arg(kBin, bin) +
                   (why.isEmpty() ? QString()
                                  : QStringLiteral(" (") + why.join(QStringLiteral("; ")) +
                                        QLatin1Char(')'));
        };
        const auto values = [](const QList<Entry> &es) {
            QStringList out;
            for (const auto &e : es) out.append(e.value);
            return out;
        };

        // The parsers themselves, on the forms an edit really leaves behind.
        const QString mkSample = QStringLiteral(
            "# PRODUCT_PACKAGES += commented_out\n"
            "PRODUCT_PACKAGES := reset_away\n"
            "PRODUCT_PACKAGES :=\n"
            "PRODUCT_PACKAGES += \\\n"
            "    a_pkg \\\r\n"
            "    b_pkg c_pkg \\\n"
            "    # a comment ending in a backslash \\\n"
            "    swallowed_by_the_comment \\\n"
            "\n"
            "PRODUCT_PACKAGES_EXTRA += not_this_var\n"
            "PRODUCT_PACKAGES+=d_pkg # trailing\n"
            "OTHER := x \\\n"
            "    not_a_pkg\n");
        QCOMPARE(values(mkValues(mkSample, QStringLiteral("PRODUCT_PACKAGES"))),
                 (QStringList{QStringLiteral("a_pkg"), QStringLiteral("b_pkg"),
                              QStringLiteral("c_pkg"), QStringLiteral("d_pkg")}));
        QCOMPARE(mkValues(mkSample, QStringLiteral("PRODUCT_PACKAGES")).at(2).line, 6);
        QCOMPARE(mkValues(mkSample, QStringLiteral("PRODUCT_PACKAGES")).at(3).line, 11);
        QCOMPARE(values(mkValues(mkSample, QStringLiteral("PRODUCT_PACKAGES_EXTRA"))),
                 QStringList{QStringLiteral("not_this_var")});
        QVERIFY(mkValues(QStringLiteral("PRODUCT_PACKAGES += a\nPRODUCT_PACKAGES :=\n"),
                         QStringLiteral("PRODUCT_PACKAGES"))
                    .isEmpty());
        const auto rcSample = rcExecs(QStringLiteral(
            "on init\n"
            "    # exec -- /vendor/bin/commented\n"
            "    exec -- /vendor/bin/plain arg\n"
            "    exec - system system -- /vendor/bin/as_user\n"
            "\texec_background u:r:x:s0 -- /vendor/bin/bg\r\n"
            "    exec_start some_service\n"
            "    execute -- /vendor/bin/not_exec\n"
            "    exec -- /system/bin/sh -c x\n"));
        QCOMPARE(values(rcSample),
                 (QStringList{QStringLiteral("/vendor/bin/plain"), QStringLiteral("/vendor/bin/as_user"),
                              QStringLiteral("/vendor/bin/bg"), QStringLiteral("/system/bin/sh")}));
        QCOMPARE(rcSample.at(0).line, 3);
        const QList<BpModule> bpSample = bpModules(QStringLiteral(
            "// cc_binary { name: \"in_comment\" }\n"
            "cc_binary {\n"
            "    name: \"plain\",\n"
            "    srcs: [\"x.cpp\"], // name: \"trailing\"\n"
            "    cflags: [\"-DS=\\\"{\\\"\"],\n"
            "}\n"
            "cc_binary {\n"
            "    name: \"renamed\",\n"
            "    target: {\n"
            "        android: {\n"
            "            name: \"not_the_name\",\n"
            "        },\n"
            "    },\n"
            "    stem: \"other\",\n"
            "    suffix: \"64\",\n"
            "    relative_install_path: \"hw\",\n"
            "}\n"
            "cc_binary {\n"
            "    name: \"nested\",\n"
            "    arch: {\n"
            "        x86_64: {\n"
            "            stem: \"nested64\",\n"
            "        },\n"
            "    },\n"
            "}\n"
            "cc_library_shared {\n"
            "    name: \"lib\",\n"
            "}\n"
            "sh_binary {\n"
            "    name: \"script\",\n"
            "    filename: \"s.sh\",\n"
            "    sub_dir: \"d\",\n"
            "}\n"));
        QStringList bpNames;
        for (const BpModule &m : bpSample) bpNames << m.type + QLatin1Char(':') + m.name;
        QCOMPARE(bpNames, (QStringList{QStringLiteral("cc_binary:plain"),
                                       QStringLiteral("cc_binary:renamed"),
                                       QStringLiteral("cc_binary:nested"),
                                       QStringLiteral("cc_library_shared:lib"),
                                       QStringLiteral("sh_binary:script")}));
        const QStringList samplePkgs{QStringLiteral("plain"), QStringLiteral("renamed"),
                                     QStringLiteral("nested"), QStringLiteral("lib"),
                                     QStringLiteral("script")};
        const QStringList sampleCopies{QStringLiteral("copied.sh")};
        const auto sampleFault = [&](const char *bin) {
            return execFault(QString::fromLatin1(bin), sampleCopies, samplePkgs, bpSample);
        };
        QVERIFY(sampleFault("copied.sh").isEmpty());
        QVERIFY(sampleFault("plain").isEmpty());
        QVERIFY(sampleFault("hw/other64").isEmpty());
        QVERIFY(sampleFault("d/s.sh").isEmpty());
        QVERIFY(sampleFault("renamed").contains(QStringLiteral("installs as")));
        QVERIFY(sampleFault("lib").contains(QStringLiteral("cc_library_shared, not a binary")));
        QVERIFY(sampleFault("nested").contains(QStringLiteral("nested block")));
        QVERIFY(sampleFault("script").contains(QStringLiteral("installs as")));
        QVERIFY(!sampleFault("missing").isEmpty());
        QVERIFY(!sampleFault("plai").isEmpty());
        QVERIFY(!sampleFault("plain2").isEmpty());
        QVERIFY(!execFault(QStringLiteral("plain"), sampleCopies, {}, bpSample).isEmpty());

        // The real files.
        QFile mk(dir + QStringLiteral("/vendor.mk"));
        QVERIFY2(mk.open(QIODevice::ReadOnly | QIODevice::Text),
                 qPrintable(QStringLiteral("cannot read vendor.mk in ") + dir));
        const QString mkText = QString::fromUtf8(mk.readAll());
        const QList<Entry> packages = mkValues(mkText, QStringLiteral("PRODUCT_PACKAGES"));
        const QList<Entry> copies = mkValues(mkText, QStringLiteral("PRODUCT_COPY_FILES"));
        // Never vacuous: a vendor.mk this parser cannot read must not pass every check below.
        QVERIFY2(!packages.isEmpty(), "vendor.mk: no PRODUCT_PACKAGES entries parsed");
        QVERIFY2(!copies.isEmpty(), "vendor.mk: no PRODUCT_COPY_FILES entries parsed");

        QList<BpModule> modules;
        QStringList moduleNames, rcFiles;
        QDirIterator it(dir, QDir::Files, QDirIterator::Subdirectories);
        while (it.hasNext()) {
            const QString path = it.next();
            if (path.endsWith(QStringLiteral(".rc"))) rcFiles.append(path);
            if (!path.endsWith(QStringLiteral("/Android.bp"))) continue;
            QFile bp(path);
            QVERIFY2(bp.open(QIODevice::ReadOnly | QIODevice::Text), qPrintable(path));
            for (const BpModule &m : bpModules(QString::fromUtf8(bp.readAll()))) {
                modules.append(m);
                if (!m.name.isEmpty()) moduleNames.append(m.name);
            }
        }
        QVERIFY2(!moduleNames.isEmpty(), qPrintable(QStringLiteral("no Android.bp module under ") + dir));
        QVERIFY2(!rcFiles.isEmpty(), qPrintable(QStringLiteral("no .rc file under ") + dir));
        rcFiles.sort();

        QStringList faults;
        const QString kSrc = QStringLiteral("vendor/remora/");
        QStringList installedBins;
        int ownSources = 0;
        for (const auto &c : copies) {
            const QStringList parts = c.value.split(QLatin1Char(':'));
            if (parts.size() < 2 || parts.at(0).isEmpty() || parts.at(1).isEmpty()) {
                faults << QStringLiteral("vendor.mk:%1: PRODUCT_COPY_FILES entry \"%2\" is not "
                                         "<source>:<destination>")
                              .arg(c.line)
                              .arg(c.value);
                continue;
            }
            if (parts.at(1).startsWith(kBin)) installedBins << parts.at(1).mid(kBin.size());
            if (!parts.at(0).startsWith(kSrc)) continue;
            ++ownSources;
            const QString rel = parts.at(0).mid(kSrc.size());
            if (!QFileInfo(dir + QLatin1Char('/') + rel).isFile())
                faults << QStringLiteral("vendor.mk:%1: PRODUCT_COPY_FILES source %2 has no file "
                                         "%3 in vendor/source-build/vendor-remora/")
                              .arg(c.line)
                              .arg(parts.at(0), rel);
        }
        QVERIFY2(ownSources > 0, "vendor.mk: no PRODUCT_COPY_FILES source under vendor/remora/");
        for (const auto &p : packages)
            if (!moduleNames.contains(p.value))
                faults << QStringLiteral("vendor.mk:%1: PRODUCT_PACKAGES entry %2 is not the name: "
                                         "of any Android.bp under vendor/source-build/vendor-remora/")
                              .arg(p.line)
                              .arg(p.value);
        const QStringList packageNames = values(packages);
        const QString kVendorBin = QStringLiteral("/vendor/bin/");
        int vendorExecs = 0;
        for (const QString &path : std::as_const(rcFiles)) {
            QFile rc(path);
            QVERIFY2(rc.open(QIODevice::ReadOnly | QIODevice::Text), qPrintable(path));
            const QString rel = QDir(dir).relativeFilePath(path);
            for (const auto &e : rcExecs(QString::fromUtf8(rc.readAll()))) {
                if (!e.value.startsWith(kVendorBin)) continue;
                ++vendorExecs;
                const QString why =
                    execFault(e.value.mid(kVendorBin.size()), installedBins, packageNames, modules);
                if (!why.isEmpty())
                    faults << QStringLiteral("%1:%2: exec of %3, but %4").arg(rel).arg(e.line).arg(e.value, why);
            }
        }
        QVERIFY2(vendorExecs > 0, "no rc file under vendor-remora execs a /vendor/bin binary");
        QVERIFY2(faults.isEmpty(), qPrintable(faults.join(QLatin1Char('\n'))));
    }

    // lineage.mk's LINEAGE_BUILD takes effect only because remora_x86_64.mk inherits remora.mk
    // (which inherits lineage.mk) BEFORE vendor/lineage/config/common.mk, whose version.mk reads
    // it; moved, the version suffix silently empties. Its WITH_ADB_INSECURE keeps common.mk from
    // emitting a second ro.adb.secure, a hard build.prop error hours into a build. Nothing else
    // reads these makefiles offline, and splitting remora.mk is exactly the edit that breaks them.
    // Read from the SOURCE tree: these files are staged into the build, never installed.
    void deviceTreeKeepsTheLineageInheritOrder() {
        const QString dir = sourcePath(QStringLiteral("vendor/source-build/device-remora"));
        using MkLines = QList<QPair<int, QString>>;
        // The logical lines that say something, each with its first physical line (1-based). As
        // make reads it: backslash continuations join first, then a '#' comments out the rest.
        // Trailing blanks are kept, because make keeps them in a variable's value.
        const auto parseMk = [](const QString &text) {
            static const QRegularExpression lead(QStringLiteral("^\\s+"));
            MkLines out;
            QString logical;
            int first = 0;
            const QStringList lines = text.split(QLatin1Char('\n'));
            for (int i = 0; i < lines.size(); ++i) {
                QString t = lines.at(i);
                if (t.endsWith(QLatin1Char('\r'))) t.chop(1);
                if (logical.isEmpty()) first = i + 1;
                const bool more = t.endsWith(QLatin1Char('\\'));
                logical += more ? t.chopped(1).trimmed() + QLatin1Char(' ') : t;
                if (more && i + 1 < lines.size()) continue;
                logical = logical.section(QLatin1Char('#'), 0, 0).remove(lead);
                if (!logical.isEmpty()) out.append({first, logical});
                logical.clear();
            }
            return out;
        };
        const auto readMk = [&](const QString &name, MkLines &out) {
            QFile f(dir + QLatin1Char('/') + name);
            if (!f.open(QIODevice::ReadOnly | QIODevice::Text)) return false;
            out = parseMk(QString::fromUtf8(f.readAll()));
            return true;
        };
        // First line inheriting exactly `path` (a longer path containing it does not count).
        const auto inheritLine = [](const MkLines &mk, const QString &path) {
            const QRegularExpression re(
                QStringLiteral("^\\$\\(call\\s+inherit-product(-if-exists)?\\s*,\\s*%1\\s*\\)")
                    .arg(QRegularExpression::escape(path)));
            for (const auto &l : mk)
                if (re.match(l.second).hasMatch()) return l.first;
            return -1;
        };
        // Whether `var` ends up as `var := value`, exactly. The LAST assignment decides, so a later
        // reassignment is caught too.
        const auto endsAs = [](const MkLines &mk, const QString &var, const QString &value) {
            const QRegularExpression assign(
                QStringLiteral("^(export\\s+|override\\s+)?%1\\s*[:?+]*=").arg(var));
            const QRegularExpression wanted(QStringLiteral("^%1\\s*:=\\s*%2$").arg(var, value));
            QString last;
            for (const auto &l : mk)
                if (assign.match(l.second).hasMatch()) last = l.second;
            return wanted.match(last).hasMatch();
        };
        const QString kRemoraMk = QStringLiteral("$(LOCAL_PATH)/remora.mk");
        const QString kCommonMk = QStringLiteral("vendor/lineage/config/common.mk");
        const QString kBuild = QStringLiteral("LINEAGE_BUILD");
        const QString kProduct = QStringLiteral("remora_x86_64");
        const QString kAdb = QStringLiteral("WITH_ADB_INSECURE");
        const QString kTrue = QStringLiteral("true");

        // The matchers themselves, on the forms an edit really leaves behind.
        QCOMPARE(inheritLine(parseMk(QStringLiteral(
                                 "  # $(call inherit-product, $(LOCAL_PATH)/remora.mk)\n"
                                 "# a comment ending in a backslash \\\n"
                                 "$(call inherit-product, $(LOCAL_PATH)/remora.mk)\n"
                                 "PRODUCT_PACKAGES += a_pkg \\\n"
                                 "$(call inherit-product, $(LOCAL_PATH)/remora.mk)\n"
                                 "$(call inherit-product, $(LOCAL_PATH)/remora.mk.orig)\n"
                                 "$(call inherit-product, foo/$(LOCAL_PATH)/remora.mk)\n"
                                 "\n"
                                 "\t$(call inherit-product-if-exists , \\\r\n"
                                 "    $(LOCAL_PATH)/remora.mk ) # why\r\n"
                                 "$(call inherit-product, $(LOCAL_PATH)/remora.mk)\n")),
                             kRemoraMk),
                 9);
        QCOMPARE(inheritLine(parseMk(QString()), kRemoraMk), -1);
        for (const char *good : {"WITH_ADB_INSECURE := true\n", "WITH_ADB_INSECURE:=true# keep\r\n",
                                 "WITH_ADB_INSECURE :=\nWITH_ADB_INSECURE := \\\n    true"})
            QVERIFY2(endsAs(parseMk(QString::fromLatin1(good)), kAdb, kTrue), good);
        for (const char *bad :
             {"", "# WITH_ADB_INSECURE := true\n", "WITH_ADB_INSECURE_X := true\n",
              "WITH_ADB_INSECURE :=\n", "WITH_ADB_INSECURE := true\nWITH_ADB_INSECURE :=\n",
              "WITH_ADB_INSECURE := true\nWITH_ADB_INSECURE += x\n", "WITH_ADB_INSECURE := truex\n",
              "WITH_ADB_INSECURE := true # the blank before this comment stays in the value\n",
              "PRODUCT_PACKAGES += a_pkg \\\nWITH_ADB_INSECURE := true\n"})
            QVERIFY2(!endsAs(parseMk(QString::fromLatin1(bad)), kAdb, kTrue), bad);
        QVERIFY(!endsAs(parseMk(QStringLiteral("LINEAGE_BUILD := remora_x86_64_tv\n")), kBuild,
                        kProduct));

        // The real files.
        MkLines product, remora, lineage;
        QVERIFY2(readMk(QStringLiteral("remora_x86_64.mk"), product),
                 qPrintable(QStringLiteral("cannot read remora_x86_64.mk in ") + dir));
        QVERIFY2(readMk(QStringLiteral("remora.mk"), remora),
                 qPrintable(QStringLiteral("cannot read remora.mk in ") + dir));
        QVERIFY2(readMk(QStringLiteral("lineage.mk"), lineage),
                 qPrintable(QStringLiteral("cannot read lineage.mk in ") + dir));

        const int remoraAt = inheritLine(product, kRemoraMk);
        const int commonAt = inheritLine(product, kCommonMk);
        QVERIFY2(remoraAt > 0,
                 "remora_x86_64.mk no longer inherits $(LOCAL_PATH)/remora.mk: lineage.mk (and its "
                 "LINEAGE_BUILD) is never read, so the LineageOS version suffix is empty (see the "
                 "LINEAGE_BUILD comment in lineage.mk)");
        QVERIFY2(commonAt > 0,
                 "remora_x86_64.mk no longer inherits vendor/lineage/config/common.mk, the inherit "
                 "lineage.mk's LINEAGE_BUILD comment says it must precede");
        QVERIFY2(remoraAt < commonAt,
                 qPrintable(QStringLiteral(
                                "remora_x86_64.mk inherits vendor/lineage/config/common.mk (line %1) "
                                "before $(LOCAL_PATH)/remora.mk (line %2): version.mk runs before "
                                "LINEAGE_BUILD is set and the version suffix silently empties "
                                "(lineage.mk: \"Move either inherit and this silently reverts to an "
                                "empty suffix\")")
                                .arg(commonAt)
                                .arg(remoraAt)));
        QVERIFY2(inheritLine(remora, QStringLiteral("$(LOCAL_PATH)/lineage.mk")) > 0,
                 "remora.mk no longer inherits $(LOCAL_PATH)/lineage.mk: LINEAGE_BUILD is never "
                 "set, so the version suffix silently empties, and WITH_ADB_INSECURE is unset, so "
                 "build.prop generation fails hours into a build (see the LINEAGE_BUILD and "
                 "WITH_ADB_INSECURE comments in lineage.mk)");
        QVERIFY2(endsAs(lineage, kBuild, kProduct),
                 "lineage.mk no longer ends with exactly LINEAGE_BUILD := remora_x86_64: the lunch "
                 "target is not lineage_-prefixed, so the version suffix silently empties "
                 "(lineage.mk: \"it comes out EMPTY ... Set it explicitly\")");
        QVERIFY2(endsAs(lineage, kAdb, kTrue),
                 "lineage.mk no longer ends with exactly WITH_ADB_INSECURE := true: common.mk then "
                 "emits a second ro.adb.secure, a hard build.prop error hours into a build "
                 "(lineage.mk: \"leaving this unset does not merely make adb awkward — it fails the "
                 "build\")");
    }

    // Every patch file the registry NAMES must exist. A missing one does not fail loudly: the
    // apply loop reports "can't open patch ... No such file or directory" and then SKIPS THE WHOLE
    // ENTRY, hard-resetting the tree — so one stale filename silently discards every OTHER patch in
    // that entry. That shipped: a patch was moved to its own directory while the old entry kept
    // naming it, which took device_sepolicy down with it and lost the hal_codec2 sepolicy labeling,
    // with no error until nine minutes into a build.
    // Checks the SOURCE tree, not REMORA_VENDOR_DIR. The registry and the patch files are versioned
    // together in git, so that is the pair this test exists to keep consistent. Checking the
    // installed tree was tried first and is wrong: it fails on every newly added patch until the
    // next `remora-install`, which inverts the development order. Install drift is a separate
    // concern — see bd remora-4ei.33, install(DIRECTORY) never prunes.
    void everyRegisteredPatchFileExists() {
        const QString vendor =
            sourcePath(QStringLiteral("vendor")) + QStringLiteral("/source-patches");
        QVERIFY2(QDir(vendor).exists(), qPrintable(QStringLiteral("no source-patches at ") + vendor));
        for (const SourcePatch &p : sourcePatches())
            for (const QString &f : p.patches) {
                const QString path = vendor + QLatin1Char('/') + p.dir + QLatin1Char('/') + f;
                QVERIFY2(QFile::exists(path),
                         qPrintable(QStringLiteral("patch '%1' names a missing file: %2")
                                        .arg(p.key, path)));
            }
    }

    // The test above points one way, and until now EVERY guard did: a declared file that is
    // missing hard-fails, but an undeclared file sitting in a registered dir was invisible — the
    // apply loop never reaches it, so it is a silent no-op forever. Third instance of the shape
    // (bd remora-82c.9): the c2-va 15th patch (bd remora-4ei.42), the unpinned patch nothing
    // announced (bd remora-4ei.38), and the System-update overlay that sat on disk from the day
    // it was committed without ever applying. Globbed series (empty patch list = every
    // NNNN-*.patch in the dir) consume everything by construction, so their dirs are exempt;
    // version-variant dirs (<dir>-a<N>) resolve through the same entries, so the same names are
    // the law there too. Dirs no entry references at all are out of scope — they are not part of
    // any apply path.
    void everyPatchFileOnDiskIsRegistered() {
        const QString vendor =
            sourcePath(QStringLiteral("vendor")) + QStringLiteral("/source-patches");
        QHash<QString, QSet<QString>> declared;  // dir → union of names across entries
        QSet<QString> globbed;
        for (const SourcePatch &p : sourcePatches()) {
            if (p.patches.isEmpty()) {
                globbed.insert(p.dir);
                continue;
            }
            for (const QString &f : p.patches) declared[p.dir].insert(f);
        }
        static const QRegularExpression kVariant(QStringLiteral("-a[0-9]+$"));
        for (auto it = declared.constBegin(); it != declared.constEnd(); ++it) {
            if (globbed.contains(it.key())) continue;  // served both ways: the glob eats the rest
            // The shared dir plus every version-variant dir that exists beside it.
            QStringList dirs{it.key()};
            for (const QFileInfo &d :
                 QDir(vendor).entryInfoList({it.key() + QStringLiteral("-a*")}, QDir::Dirs))
                if (kVariant.match(d.fileName()).hasMatch()) dirs << d.fileName();
            for (const QString &d : dirs)
                for (const QFileInfo &fi : QDir(vendor + QLatin1Char('/') + d)
                                               .entryInfoList({QStringLiteral("*.patch")},
                                                              QDir::Files))
                    QVERIFY2(it.value().contains(fi.fileName()),
                             qPrintable(QStringLiteral(
                                            "%1/%2 is on disk but no registry entry names it — "
                                            "the apply loop will NEVER reach it (bd remora-82c.9)")
                                            .arg(d, fi.fileName())));
        }
    }

    // True when a line the patch ADDS (a single leading '+', never the '+++' file header) contains
    // `marker`. A context or removed line does not count: a gate that a refresh dropped still
    // shows up there.
    static bool addedLinesCarry(const QString &patch, const QString &marker) {
        for (const QString &line : patch.split(QLatin1Char('\n'))) {
            if (!line.startsWith(QLatin1Char('+')) || line.startsWith(QStringLiteral("+++")))
                continue;
            if (line.contains(marker)) return true;
        }
        return false;
    }

    // The check itself must tell a gate from its echo, or the test below passes on a patch that
    // lost its gate.
    void addedLinesCarryCountsOnlyAddedLines() {
        const QString m = QStringLiteral("/dev/.remora-container");
        QVERIFY(addedLinesCarry(QStringLiteral("@@ -1 +1 @@\n+  if (access(\"%1\", F_OK) == 0)\n")
                                    .arg(m),
                                m));
        QVERIFY(addedLinesCarry(QStringLiteral("@@\r\n+x %1\r\n").arg(m), m));
        QVERIFY(!addedLinesCarry(QStringLiteral("@@\n-  if (access(\"%1\"))\n+  if (1)\n").arg(m), m));
        QVERIFY(!addedLinesCarry(QStringLiteral("@@\n   if (access(\"%1\"))\n").arg(m), m));
        QVERIFY(!addedLinesCarry(QStringLiteral("+++ b%1\n--- a%1\n").arg(m), m));
        QVERIFY(!addedLinesCarry(QStringLiteral("Subject: gate on %1\n\n+x\n").arg(m), m));
        QVERIFY(!addedLinesCarry(QString(), m));
    }

    // The container-only patches, relative to vendor/, each with the marker its added lines must
    // carry. The list is the container-patches README's. Both tests below read it: one pins every
    // entry's gate, the other fails a marker-carrying patch nobody listed, which nothing pins.
    static QList<QPair<QString, QString>> gatedPatches() {
        const QString marker = QStringLiteral("/dev/.remora-container");
        const QString define = QStringLiteral("REMORA_CONTAINER");
        const QString cp = QStringLiteral("source-build/container-patches/android-17.0.0/");
        return {
            {cp + QStringLiteral("system/core/0001-A17-container-compat-split-init-routing-cgroup-"
                                 "ns-to.patch"),
             define},
            {cp + QStringLiteral("system/core/0001-A17-init-parse-androidboot.-from-proc-self-"
                                 "cmdline.patch"),
             marker},
            {cp + QStringLiteral("external/selinux/0002-libselinux-take-the-container-short-"
                                 "circuits-only-in.patch"),
             marker},
            {cp + QStringLiteral("external/minijail/0002-minijail-skip-the-seccomp-filter-only-in-"
                                 "a-Remora-co.patch"),
             marker},
            {cp + QStringLiteral("external/swiftshader/0001-marl-shorten-idle-spins-in-"
                                 "software-containers.patch"),
             marker},
            {cp + QStringLiteral("external/swiftshader/0002-Expose-two-queues-for-software-"
                                 "HWUI.patch"),
             marker},
            {cp + QStringLiteral("frameworks/base/0002-HWUI-direct-Skia-for-Remora-software-"
                                 "apps.patch"),
             marker},
            {cp + QStringLiteral("system/libvintf/0003-libvintf-a-kernel-that-fails-the-framework-"
                                 "matrix-is.patch"),
             marker},
            {cp + QStringLiteral("frameworks/native/0007-libbinder-drop-binder-security-contexts-"
                                 "only-in-a-Re.patch"),
             marker},
            {cp + QStringLiteral("system/libhwbinder/0002-libhwbinder-drop-binder-security-"
                                 "contexts-only-in-a-.patch"),
             marker},
            {cp + QStringLiteral("system/hwservicemanager/0002-hwservicemanager-tolerate-a-"
                                 "missing-calling-SID-only.patch"),
             marker},
            {cp + QStringLiteral("system/netd/0001-A17-container-compat-make-netd-tolerate-the-"
                                 "containe.patch"),
             marker},
            {cp + QStringLiteral("packages/modules/Connectivity/0001-A17-container-compat-"
                                 "NetBpfLoad-non-fatal-ClatCoordi.patch"),
             marker},
            {cp + QStringLiteral("frameworks/native/0008-SurfaceFlinger-mark-the-mirror-displays-"
                                 "secure-only-.patch"),
             marker},
            {cp + QStringLiteral("frameworks/native/0009-SurfaceFlinger-copy-opaque-software-"
                                 "display-frames.patch"),
             marker},
            {cp + QStringLiteral("lineage-sdk/0004-A17-LineageOS-SDK-Trust-warnings-are-off-until-"
                                 "the-u.patch"),
             marker},
            {cp + QStringLiteral("packages/apps/LineageParts/0001-A17-LineageParts-Trust-s-alert-"
                                 "switches-start-off.patch"),
             marker},
            {QStringLiteral("source-patches/frameworks-base-a17/0001-surfaceview-ignore-"
                            "secure.patch"),
             marker},
        };
    }

    // The directories, relative to vendor/, that the reverse check walks. They are named here
    // rather than taken from the list, so dropping an entry cannot also drop its directory from
    // the walk; the reverse check fails an entry that lies under none of them.
    static QStringList gatedPatchRoots() {
        return {QStringLiteral("source-build/container-patches/android-17.0.0/"),
                QStringLiteral("source-patches/frameworks-base-a17/")};
    }

    // Every *.patch under each root (`vendor` ends in '/'), paired with each marker one of its
    // added lines names, by its path relative to `vendor`. A root that is not a directory, or
    // holds no patch, lands in `problems`, so a walk that found nothing cannot read as clean.
    static QList<QPair<QString, QString>> markerCarryingPatches(const QString &vendor,
                                                                const QStringList &roots,
                                                                QStringList *problems) {
        const QDir base(vendor);
        QList<QPair<QString, QString>> found;
        for (const QString &root : roots) {
            const QString dir = QDir::cleanPath(vendor + root);
            if (!QFileInfo(dir).isDir()) {
                *problems << QStringLiteral("gated-patch root is not a directory: ") + dir;
                continue;
            }
            int patches = 0;
            QDirIterator it(dir, {QStringLiteral("*.patch")}, QDir::Files,
                            QDirIterator::Subdirectories | QDirIterator::FollowSymlinks);
            while (it.hasNext()) {
                QFile f(it.next());
                ++patches;
                if (!f.open(QIODevice::ReadOnly | QIODevice::Text)) {
                    *problems << QStringLiteral("cannot read ") + f.fileName();
                    continue;
                }
                const QString text = QString::fromUtf8(f.readAll());
                for (const QString &m : {QStringLiteral("/dev/.remora-container"),
                                         QStringLiteral("REMORA_CONTAINER")})
                    if (addedLinesCarry(text, m))
                        found.append({base.relativeFilePath(f.fileName()), m});
            }
            if (patches == 0) *problems << QStringLiteral("no *.patch under ") + dir;
        }
        std::sort(found.begin(), found.end());
        return found;
    }

    // Makes `link` a directory link to `target`, both absolute, and returns why it could not:
    // empty when it did. On Windows QFile::link writes a shortcut file, which no walk enters, and
    // a symbolic link needs a privilege; a junction is a directory link that needs none.
    static QString linkDirectory(const QString &target, const QString &link) {
#ifdef Q_OS_WIN
        QProcess p;
        p.setProcessChannelMode(QProcess::MergedChannels);
        p.setProgram(QStringLiteral("cmd.exe"));
        // Quoted here because QProcess quotes only for spaces, and cmd also splits at & and ^.
        p.setNativeArguments(
            QStringLiteral("/d /c mklink /J \"%1\" \"%2\"")
                .arg(QDir::toNativeSeparators(link), QDir::toNativeSeparators(target)));
        p.start();
        if (!p.waitForStarted() || !p.waitForFinished())
            return QStringLiteral("mklink did not run to its end: ") + p.errorString();
        if (p.exitStatus() == QProcess::NormalExit && p.exitCode() == 0) return {};
        return QStringLiteral("mklink exited %1: ").arg(p.exitCode()) +
               QString::fromLocal8Bit(p.readAll());
#else
        QFile f(target);
        return f.link(link) ? QString() : f.errorString();
#endif
    }

    // The walk must reach nested and linked directories, count only added lines, and report
    // a root it could not walk rather than return an empty, clean-looking result.
    void markerCarryingPatchesWalksEveryPatch() {
        QTemporaryDir tmp;
        QVERIFY(tmp.isValid());
        const QString vendor = tmp.path() + QLatin1Char('/');
        auto write = [&](const QString &rel, const QByteArray &body) {
            QVERIFY(QDir().mkpath(QFileInfo(vendor + rel).path()));
            QFile f(vendor + rel);
            QVERIFY(f.open(QIODevice::WriteOnly));
            QVERIFY(f.write(body) == body.size());
        };
        write(QStringLiteral("r/gated.patch"),
              "+++ b/x\n@@\n+if (access(\"/dev/.remora-container\"))\n");
        write(QStringLiteral("r/sub/deep/define.patch"), "@@\r\n+#ifdef REMORA_CONTAINER\r\n");
        write(QStringLiteral("r/echo.patch"),
              "Subject: gate on /dev/.remora-container\n+++ b/REMORA_CONTAINER\n@@\n"
              "-if (access(\"/dev/.remora-container\"))\n REMORA_CONTAINER\n+if (1)\n");
        write(QStringLiteral("r/both.patch"), "@@\n+REMORA_CONTAINER /dev/.remora-container\n");
        write(QStringLiteral("r/stale.patch.orig"), "@@\n+/dev/.remora-container\n");
        write(QStringLiteral("outside/linked.patch"), "@@\n+  /dev/.remora-container\n");
        write(QStringLiteral("plain/clean.patch"), "@@\n+nothing here\n");
        write(QStringLiteral("afile"), "not a directory");
        QVERIFY(QDir().mkpath(vendor + QStringLiteral("empty/sub")));
        const QString link = vendor + QStringLiteral("r/link");
#ifdef Q_OS_WIN
        // Runs before tmp removes the tree, early returns included, so that removal never meets
        // the junction. rmdir takes the junction alone and leaves what it points to.
        const auto dropJunction = qScopeGuard([&] { QDir().rmdir(link); });
#endif
        const QString linkError = linkDirectory(vendor + QStringLiteral("outside"), link);
        QVERIFY2(linkError.isEmpty(), qPrintable(linkError));
        // The link must open as a directory on every platform, or the walk below proves nothing.
        QVERIFY(QFile::exists(link + QStringLiteral("/linked.patch")));

        QStringList problems;
        const QList<QPair<QString, QString>> want{
            {QStringLiteral("r/both.patch"), QStringLiteral("/dev/.remora-container")},
            {QStringLiteral("r/both.patch"), QStringLiteral("REMORA_CONTAINER")},
            {QStringLiteral("r/gated.patch"), QStringLiteral("/dev/.remora-container")},
            {QStringLiteral("r/link/linked.patch"), QStringLiteral("/dev/.remora-container")},
            {QStringLiteral("r/sub/deep/define.patch"), QStringLiteral("REMORA_CONTAINER")},
        };
        QCOMPARE(markerCarryingPatches(vendor, {QStringLiteral("r/"), QStringLiteral("plain")},
                                       &problems),
                 want);
        QCOMPARE(problems, QStringList());

        const QList<QPair<QString, QString>> none = markerCarryingPatches(
            vendor, {QStringLiteral("empty/"), QStringLiteral("afile/"), QStringLiteral("gone/")},
            &problems);
        QVERIFY(none.isEmpty());
        QCOMPARE(problems.size(), 3);
        QVERIFY2(problems[0].startsWith(QStringLiteral("no *.patch under ")),
                 qPrintable(problems[0]));
        for (int i : {1, 2})
            QVERIFY2(problems[i].startsWith(QStringLiteral("gated-patch root is not a directory: ")),
                     qPrintable(problems[i]));
    }

    // ADR-0003: one system.img boots both the container and an installed PC only while every
    // container-only patch tests the container at run time (or, for the split-init routing, is
    // compiled under REMORA_CONTAINER). The list is named in full so a refreshed patch that lost
    // its gate, or a renamed one, fails here instead of compiling SELinux-off, seccomp-off or a
    // secure bypass into every real boot.
    void containerOnlyPatchesStillTestTheMarker() {
        const QString vendor = sourcePath(QStringLiteral("vendor")) + QLatin1Char('/');
        for (const auto &[rel, want] : gatedPatches()) {
            QFile f(vendor + rel);
            QVERIFY2(f.open(QIODevice::ReadOnly | QIODevice::Text),
                     qPrintable(QStringLiteral("container-only patch missing: ") + f.fileName()));
            QVERIFY2(addedLinesCarry(QString::fromUtf8(f.readAll()), want),
                     qPrintable(QStringLiteral("%1 adds no line naming %2: its container-only "
                                               "change would run on a real boot (ADR-0003)")
                                    .arg(f.fileName(), want)));
        }
    }

    // The reverse: a patch newly gated on either marker that nobody adds to the list is never
    // pinned, so the next refresh could drop its gate and still pass, and its container-only
    // change would compile into the installed target's boot. Every patch under the roots whose
    // added lines name a marker must be listed, and every entry must lie under a root.
    void everyMarkerCarryingPatchIsInTheGatedList() {
        const QStringList roots = gatedPatchRoots();
        QSet<QString> listed;
        for (const auto &[rel, want] : gatedPatches()) {
            listed.insert(rel);
            bool walked = false;
            for (const QString &root : roots) walked |= rel.startsWith(root);
            QVERIFY2(walked, qPrintable(QStringLiteral("%1 lies under no root the reverse check "
                                                       "walks: add its directory to "
                                                       "gatedPatchRoots()")
                                            .arg(rel)));
        }
        QStringList problems;
        const QList<QPair<QString, QString>> found = markerCarryingPatches(
            sourcePath(QStringLiteral("vendor")) + QLatin1Char('/'), roots, &problems);
        QVERIFY2(problems.isEmpty(), qPrintable(problems.join(QStringLiteral("; "))));
        for (const auto &[rel, marker] : found)
            QVERIFY2(listed.contains(rel),
                     qPrintable(QStringLiteral("%1 adds a line naming %2 but is not in the gated "
                                               "list: nothing pins its gate, so a refresh could "
                                               "drop it and compile a container-only change into "
                                               "the installed target (ADR-0003)")
                                    .arg(rel, marker)));
    }

    // The source-patches README records the two sets ADR-0003's review found and how each one
    // stands: surfaceview_secure tests the marker at run time, no_lineage_sepolicy empties a build
    // input for every image, so it has no gate and the installed target is owed that policy. A
    // README that drops either name, a surfaceview refresh that lost its gate, or a sepolicy
    // patch that gains a marker line (and so reads as gated when nothing can gate it) fails here.
    void reviewedSourcePatchSetsAreNamedWithTheirGates() {
        const QString marker = QStringLiteral("/dev/.remora-container");
        const QString define = QStringLiteral("REMORA_CONTAINER");
        const QString sp = sourcePath(QStringLiteral("vendor")) + QStringLiteral("/source-patches/");
        auto read = [](const QString &path) {
            QFile f(path);
            return f.open(QIODevice::ReadOnly | QIODevice::Text) ? QString::fromUtf8(f.readAll())
                                                                 : QString();
        };

        const QString readme = read(sp + QStringLiteral("README.md"));
        QVERIFY2(!readme.isEmpty(), qPrintable(QStringLiteral("no README in ") + sp));
        static const QRegularExpression kBlank(QStringLiteral("\\n[ \\t]*\\n"));
        QString paragraph;
        for (const QString &p : readme.split(kBlank))
            if (p.simplified().startsWith(QStringLiteral("Reviewed for the installed target "
                                                         "(ADR-0003)")))
                paragraph = p.simplified();
        QVERIFY2(!paragraph.isEmpty(), "source-patches README lost its ADR-0003 review paragraph");

        struct Reviewed {
            QString key, dir, file;
        };
        const QList<Reviewed> sets{
            {QStringLiteral("surfaceview_secure"), QStringLiteral("frameworks-base"),
             QStringLiteral("0001-surfaceview-ignore-secure.patch")},
            {QStringLiteral("no_lineage_sepolicy"), QStringLiteral("device-lineage-sepolicy"),
             QStringLiteral("no-lineage-sepolicy.patch")},
        };
        for (const Reviewed &r : sets) {
            QVERIFY2(paragraph.contains(QLatin1Char('`') + r.key + QLatin1Char('`')),
                     qPrintable(QStringLiteral("README review paragraph does not name `%1`")
                                    .arg(r.key)));
            bool registered = false;
            for (const SourcePatch &p : sourcePatches())
                registered |= p.key == r.key && p.dir == r.dir && p.patches.contains(r.file);
            QVERIFY2(registered, qPrintable(QStringLiteral("no registry entry %1 applying %2/%3")
                                                .arg(r.key, r.dir, r.file)));
        }

        const QString surface =
            read(sp + QStringLiteral("frameworks-base-a17/0001-surfaceview-ignore-secure.patch"));
        QVERIFY2(!surface.isEmpty(), "frameworks-base-a17 surfaceview patch missing or empty");
        QVERIFY2(addedLinesCarry(surface, marker),
                 "frameworks-base-a17 surfaceview patch lost its container gate (ADR-0003)");

        const QString sepolicy =
            read(sp + QStringLiteral("device-lineage-sepolicy/no-lineage-sepolicy.patch"));
        QVERIFY2(!sepolicy.isEmpty(), "no-lineage-sepolicy.patch missing or empty");
        for (const QString &m : {marker, define})
            QVERIFY2(!addedLinesCarry(sepolicy, m),
                     qPrintable(QStringLiteral("no-lineage-sepolicy.patch now adds a line naming "
                                               "%1, but a build-time change cannot be gated")
                                    .arg(m)));
        QVERIFY2(!sepolicy.contains(QStringLiteral("sepolicy.mk.orig")),
                 "no-lineage-sepolicy.patch names sepolicy.mk.orig, which nothing creates");
    }

    // The text from the line that starts with `lead` to the next blank line (or the end), with
    // whitespace folded; empty when no line starts with `lead`. A lead in mid-line does not count.
    static QString blockFrom(const QString &text, const QString &lead) {
        static const QRegularExpression kBlank(QStringLiteral("\\n[ \\t]*\\n"));
        const qsizetype from =
            text.startsWith(lead) ? 0 : text.indexOf(QLatin1Char('\n') + lead);
        if (from < 0) return QString();
        const QRegularExpressionMatch end = kBlank.match(text, from + 1);
        return text.mid(from, end.hasMatch() ? end.capturedStart() - from : -1).simplified();
    }

    void blockFromFoldsOneBlockFromItsLeadLine() {
        const QString lead = QStringLiteral("Tolerant:");
        QCOMPARE(blockFrom(QStringLiteral("Tolerant: a\n  b\n \t\nnext"), lead),
                 QStringLiteral("Tolerant: a b"));
        // Starts at its own line inside a shared block, and runs to the end without a blank line.
        QCOMPARE(blockFrom(QStringLiteral("x\n- y\nTolerant: a\nb"), lead),
                 QStringLiteral("Tolerant: a b"));
        QCOMPARE(blockFrom(QStringLiteral("x\n\nTolerant: a\n\nTolerant: b"), lead),
                 QStringLiteral("Tolerant: a"));
        QCOMPARE(blockFrom(QStringLiteral("see Tolerant: a\n"), lead), QString());
        QCOMPARE(blockFrom(QString(), lead), QString());
    }

    // ADR-0003 classes four container patches as tolerant: each only tolerates an error a real
    // boot does not meet, so none tests a marker and each applies on every boot. The
    // container-patches README names them, and its marker bullet must not list the BPF loader's
    // tolerance as gated: the gated one is NetBpfLoad's, in the Connectivity patch. A README that
    // drops one of the four, a patch that gains a marker line (it then belongs in gatedPatches()),
    // or a bullet that again calls the BPF loader gated fails here.
    void ungatedTolerantPatchesAreNamedAndUngated() {
        const QString cp = sourcePath(QStringLiteral("vendor")) +
                           QStringLiteral("/source-build/container-patches/android-17.0.0/");
        auto read = [](const QString &path) {
            QFile f(path);
            return f.open(QIODevice::ReadOnly | QIODevice::Text) ? QString::fromUtf8(f.readAll())
                                                                 : QString();
        };
        const QString readme = read(cp + QStringLiteral("README.md"));
        QVERIFY2(!readme.isEmpty(), qPrintable(QStringLiteral("no README in ") + cp));

        const QString tolerant = blockFrom(readme, QStringLiteral("Tolerant, so not gated:"));
        QVERIFY2(!tolerant.isEmpty(),
                 "container-patches README lost its 'Tolerant, so not gated:' paragraph");
        const QString gated = blockFrom(readme, QStringLiteral("- **`/dev/.remora-container`**"));
        QVERIFY2(!gated.isEmpty(), "container-patches README lost its /dev/.remora-container bullet");
        QVERIFY2(gated.contains(QStringLiteral("NetBpfLoad")),
                 qPrintable(QStringLiteral("the marker bullet no longer names NetBpfLoad: ") + gated));
        static const QRegularExpression kBpfLoader(QStringLiteral("\\bbpf[\\s-]*loader"),
                                                   QRegularExpression::CaseInsensitiveOption);
        QVERIFY2(!gated.contains(kBpfLoader),
                 qPrintable(QStringLiteral("the marker bullet calls the BPF loader's tolerance "
                                           "gated, but system/bpf tests no marker: ") +
                            gated));

        struct Tolerant {
            QString project, file;
        };
        const QList<Tolerant> patches{
            {QStringLiteral("system/apex"),
             QStringLiteral("0001-A17-container-compat-apexd-loop-device-creation-mkdi.patch")},
            {QStringLiteral("system/bpf"),
             QStringLiteral("0001-A17-container-compat-bpf-loader-non-fatal.patch")},
            {QStringLiteral("system/vold"),
             QStringLiteral("0001-A17-container-compat-ignore-project-quota-error.patch")},
            {QStringLiteral("frameworks/base"),
             QStringLiteral("0001-A17-container-compat-ProcessList-cgroup-tolerance.patch")},
        };
        for (const Tolerant &t : patches) {
            const QString path = cp + t.project + QLatin1Char('/') + t.file;
            const QString text = read(path);
            // A missing or truncated patch would add no marker line and pass the check below.
            QVERIFY2(text.contains(QStringLiteral("\n@@ ")),
                     qPrintable(QStringLiteral("tolerant patch missing or holds no hunk: ") + path));
            for (const QString &m : {QStringLiteral("/dev/.remora-container"),
                                     QStringLiteral("REMORA_CONTAINER")})
                QVERIFY2(!addedLinesCarry(text, m),
                         qPrintable(QStringLiteral("%1 now adds a line naming %2: list it in "
                                                   "gatedPatches() and take it out of the "
                                                   "README's tolerant paragraph")
                                        .arg(path, m)));
            const QString named =
                QLatin1Char('`') + t.project + QStringLiteral("` ") + t.file.left(4);
            QVERIFY2(tolerant.contains(named),
                     qPrintable(QStringLiteral("the README's tolerant paragraph does not name %1")
                                    .arg(named)));
        }
    }

    // The patches are hand-edited, and a hunk whose @@ -a,b +c,d @@ counts no longer match its
    // body is otherwise caught only by git am inside the image build, hours in. Every hunk under
    // both roots is walked: context (an empty line is context) and minus lines make the old
    // count, context and plus lines the new one, '\ No newline' lines count for neither, and an
    // omitted count is 1. A hunk ends when both counts are used up; the line after it must not be
    // one more body line (the format-patch signature '-- ' is not one). Each root must yield a
    // hunk, so an empty walk cannot pass; every bad hunk is reported with its file and header.
    void everyPatchHunkHeaderMatchesItsBody() {
        const QString vendor = sourcePath(QStringLiteral("vendor")) + QLatin1Char('/');
        static const QRegularExpression header(
            QStringLiteral("^@@ -\\d+(?:,(\\d+))? \\+\\d+(?:,(\\d+))? @@"));
        const auto isBody = [](const QString &l) {
            return l.isEmpty() || l.startsWith(QLatin1Char(' ')) || l.startsWith(QLatin1Char('+')) ||
                   (l.startsWith(QLatin1Char('-')) && l != QStringLiteral("-- "));
        };
        QStringList bad;
        for (const QString &root : {QStringLiteral("source-patches"),
                                    QStringLiteral("source-build/container-patches")}) {
            QVERIFY2(QFileInfo(vendor + root).isDir(),
                     qPrintable(QStringLiteral("not a directory: ") + vendor + root));
            int hunks = 0;
            QDirIterator it(vendor + root, {QStringLiteral("*.patch")}, QDir::Files,
                            QDirIterator::Subdirectories);
            while (it.hasNext()) {
                QFile f(it.next());
                const QString rel = QDir(vendor).relativeFilePath(f.fileName());
                QVERIFY2(f.open(QIODevice::ReadOnly), qPrintable(f.fileName()));
                QStringList lines = QString::fromUtf8(f.readAll()).split(QLatin1Char('\n'));
                // What follows the final newline is not a line: counted as empty context, it would
                // stand in for one missing from the file's last hunk.
                if (lines.last().isEmpty()) lines.removeLast();
                for (qsizetype i = 0; i < lines.size(); ++i) {
                    if (!lines[i].startsWith(QStringLiteral("@@ "))) continue;
                    const QString hdr = lines[i];
                    const QRegularExpressionMatch m = header.match(hdr);
                    if (!m.hasMatch()) {
                        bad << rel + QStringLiteral(": malformed hunk header ") + hdr;
                        continue;
                    }
                    ++hunks;
                    const int wantOld = m.captured(1).isEmpty() ? 1 : m.captured(1).toInt();
                    const int wantNew = m.captured(2).isEmpty() ? 1 : m.captured(2).toInt();
                    int oldN = 0, newN = 0;
                    QString why;
                    qsizetype j = i + 1;
                    while (oldN < wantOld || newN < wantNew) {
                        if (j >= lines.size()) {
                            why = QStringLiteral("end of file");
                            break;
                        }
                        const QString &l = lines[j];
                        if (l.startsWith(QLatin1Char('\\'))) {
                            ++j;
                            continue;
                        }
                        if (l.startsWith(QStringLiteral("diff ")) || l.startsWith(QStringLiteral("@@ ")) ||
                            !isBody(l)) {
                            why = QStringLiteral("body ends at '%1'").arg(l.left(60));
                            break;
                        }
                        if (l.startsWith(QLatin1Char('-'))) {
                            ++oldN;
                        } else if (l.startsWith(QLatin1Char('+'))) {
                            ++newN;
                        } else {
                            ++oldN;
                            ++newN;
                        }
                        ++j;
                    }
                    if (why.isEmpty() && (oldN != wantOld || newN != wantNew))
                        why = QStringLiteral("body overruns a count");
                    if (why.isEmpty()) {
                        while (j < lines.size() && lines[j].startsWith(QLatin1Char('\\'))) ++j;
                        // Blank lines are allowed after a file's last hunk, before the next diff or
                        // mail or at end of file; any other body line, or a blank one before the
                        // next hunk (which git apply refuses), means the header undercounts.
                        qsizetype k = j;
                        while (k < lines.size() && lines[k].isEmpty()) ++k;
                        const bool trailingBlanks =
                            k > j && (k >= lines.size() ||
                                      (!isBody(lines[k]) && !lines[k].startsWith(QStringLiteral("@@ "))));
                        if (j < lines.size() && isBody(lines[j]) && !trailingBlanks &&
                            !(lines[j].startsWith(QStringLiteral("--- ")) && j + 1 < lines.size() &&
                              lines[j + 1].startsWith(QStringLiteral("+++ "))))
                            why = QStringLiteral("one more body line follows: '%1'")
                                      .arg(lines[j].left(60));
                    }
                    if (!why.isEmpty())
                        bad << QStringLiteral("%1: %2 has -%3 +%4 lines (%5)")
                                   .arg(rel, hdr).arg(oldN).arg(newN).arg(why);
                }
            }
            QVERIFY2(hunks > 0, qPrintable(QStringLiteral("no hunk in any *.patch under ") + root));
            qInfo("%s: %d hunks", qPrintable(root), hunks);
        }
        QVERIFY2(bad.isEmpty(), qPrintable(QStringLiteral("hunk counts do not match their bodies:\n") +
                                           bad.join(QLatin1Char('\n'))));
    }

    // Every emitted command must be a BALANCED shell compound. The guards here nest several
    // brace groups deep, and a substring assertion happily passes while the shell is unparseable
    // — which shipped once: adding the SKIP guard left one '{' unclosed in both apply branches,
    // and every build died instantly with "syntax error: unexpected end of file from `{'".
    void sourcePatchCommandsAreBalanced() {
        QStringList keys;
        for (const SourcePatch &p : sourcePatches()) keys << p.key;
        for (int ver : {16, 17}) {
            const QStringList cmds = buildApplyPatchCommands(keys, "/src/tree", "/root", ver);
            QVERIFY(!cmds.isEmpty());
            for (const QString &c : cmds) {
                const int opens = c.count(QLatin1Char('{'));
                const int closes = c.count(QLatin1Char('}'));
                QVERIFY2(opens == closes,
                         qPrintable(QStringLiteral("unbalanced braces (%1 open, %2 close): %3")
                                        .arg(opens).arg(closes).arg(c.left(120))));
                QCOMPARE(c.count(QLatin1Char('(')), c.count(QLatin1Char(')')));
            }
        }
    }

    // Every emitted command must survive being joined with " && ": no bare top-level ';' that
    // would let a later step run after an earlier failure. Checked with and without the incremental
    // guards, since the guard wraps the body in one more brace group.
    // A patch file that is enabled but ABSENT must stop the build, not warn. bd remora-fgj.11:
    // /usr/bin/remora had been reinstalled and /usr/share/remora/vendor/source-patches had not, so
    // the registry knew statusbar_tuner_entry and the file was missing. `git am` could not open it,
    // the 3-way fallback failed too, and the chain printed "WARN patch SKIPPED (conflicts)" — a
    // warning, and the wrong diagnosis — then produced a green image without the patch. Every other
    // signal (ticked checkbox, key in remorarc, changed SHAs from the re-applied series) said it
    // had worked. Executed for real, because this is shell: the guard is only worth anything if it
    // actually exits non-zero, and quoting bugs in these strings have shipped before.
    void sourcePatchMissingFileHardFails() {
        SKIP_ON_WINDOWS("runs the generated guard through sh");
        QTemporaryDir root;
        QVERIFY(root.isValid());
        const QString dir = root.path() + QStringLiteral("/frameworks-base");
        QVERIFY(QDir().mkpath(dir));
        const QStringList cmds =
            buildApplyPatchCommands({"surfaceview_secure"}, "/src/tree", root.path(), 17);
        // the resolved directory must be announced — with <dir> and <dir>-a<N> both possible,
        // nothing previously said which one a series came out of
        QVERIFY2(!cmds.filter(QStringLiteral("patches: surfaceview_secure <- ")).isEmpty(),
                 "the resolved patch directory is not logged");
        const QString guard = cmds.filter(QStringLiteral("MISSING PATCH:")).value(0);
        QVERIFY2(!guard.isEmpty(), "no missing-file guard was emitted for an explicit patch list");
        const auto sh = [](const QString &cmd) {
            QProcess p;
            p.start(QStringLiteral("sh"), {QStringLiteral("-c"), cmd});
            if (!p.waitForFinished(30000)) return -1;
            return p.exitStatus() == QProcess::NormalExit ? p.exitCode() : -1;
        };
        // $d is set by an earlier command in the chain; supply it the same way the build does.
        const QString withD = QStringLiteral("d=%1; %2").arg(dir, guard);
        QCOMPARE(sh(withD) == 0, false);  // file absent → must fail
        QFile f(dir + QStringLiteral("/0001-surfaceview-ignore-secure.patch"));
        QVERIFY(f.open(QIODevice::WriteOnly));
        f.close();
        QCOMPARE(sh(withD), 0);  // file present → must pass
        // …and a series deliberately skipped for this Android version may legitimately be
        // incomplete, so SKIP has to win over the guard.
        QVERIFY(f.remove());
        QFile skip(dir + QStringLiteral("/SKIP"));
        QVERIFY(skip.open(QIODevice::WriteOnly));
        skip.close();
        QCOMPARE(sh(withD), 0);
    }

    void sourcePatchGlobSkip_data() {
        QTest::addColumn<QString>("marker");
        QTest::addColumn<bool>("hasPatch");
        QTest::addColumn<bool>("applies");
        QTest::newRow("skip-file") << QStringLiteral("file") << true << false;
        QTest::newRow("skip-without-patch") << QStringLiteral("file") << false << false;
        QTest::newRow("skip-symlink-to-file") << QStringLiteral("symlink") << true << false;
        QTest::newRow("skip-directory") << QStringLiteral("directory") << true << true;
        QTest::newRow("no-skip") << QString() << true << true;
        QTest::newRow("missing-series") << QString() << false << false;
    }

    void sourcePatchGlobSkip() {
        SKIP_ON_WINDOWS("runs the generated commands through sh and git");
        QFETCH(QString, marker);
        QFETCH(bool, hasPatch);
        QFETCH(bool, applies);
        QTemporaryDir tmp;
        QVERIFY(tmp.isValid());
        const QDir root(tmp.path());
        const QString proj = QStringLiteral("tree/packages/apps/Settings");
        const QString series = QStringLiteral("patches/lineage-backport-packages-apps-Settings-a17");
        const QString skip = root.filePath(series + QStringLiteral("/SKIP"));
        QVERIFY(root.mkpath(proj));
        QVERIFY(root.mkpath(series));
        QVERIFY(root.mkpath(QStringLiteral("source-build")));

        const auto write = [&](const QString &path, const QByteArray &bytes) {
            QFile file(root.filePath(path));
            return file.open(QIODevice::WriteOnly) && file.write(bytes) == bytes.size();
        };
        if (marker == QStringLiteral("directory")) {
            QVERIFY(root.mkpath(skip));
        } else if (marker == QStringLiteral("symlink")) {
            QVERIFY(write(QStringLiteral("skip-reason"), "upstream already has it\n"));
            QVERIFY(QFile::link(root.filePath(QStringLiteral("skip-reason")), skip));
        } else if (marker == QStringLiteral("file")) {
            QVERIFY(write(skip, ""));
        }
        // Record invocation separately from Git and worktree state.
        QVERIFY(write(QStringLiteral("source-build/dedupe-res.py"),
                      "from pathlib import Path\nPath('dedupe-ran').touch()\n"));

        QByteArray output;
        QProcessEnvironment env = QProcessEnvironment::systemEnvironment();
        env.insert(QStringLiteral("HOME"), tmp.path());
        env.insert(QStringLiteral("XDG_CONFIG_HOME"), tmp.path());
        const auto sh = [&](const QString &cmd) {
            QProcess p;
            p.setWorkingDirectory(tmp.path());
            p.setProcessEnvironment(env);
            p.setProcessChannelMode(QProcess::MergedChannels);
            p.start(QStringLiteral("sh"), {QStringLiteral("-c"), cmd});
            if (!p.waitForFinished(30000)) return -1;
            output = p.readAll();
            return p.exitStatus() == QProcess::NormalExit ? p.exitCode() : -1;
        };
        QCOMPARE(sh(QStringLiteral(
                     "git -C %1 init -q && git -C %1 config user.name Tester && "
                     "git -C %1 config user.email tester@example.invalid && "
                     "git -C %1 commit -q --allow-empty -m base").arg(proj)), 0);
        QCOMPARE(sh(QStringLiteral("git -C %1 rev-parse HEAD").arg(proj)), 0);
        const QByteArray base = output;
        if (hasPatch) {
            QVERIFY(write(proj + QStringLiteral("/patched.txt"), "patched\n"));
            QCOMPARE(sh(QStringLiteral(
                         "git -C %1 add patched.txt && git -C %1 commit -qm 'add patched file' && "
                         "git -C %1 format-patch -1 --stdout > %2/0001-add-patched-file.patch && "
                         "git -C %1 reset --hard -q HEAD^").arg(proj, series)), 0);
        } else {
            QVERIFY(write(series + QStringLiteral("/unnumbered.patch"), ""));
        }

        const QStringList commands =
            buildApplyPatchCommands({"lineage_platform_backport"}, "tree",
                                    root.filePath(QStringLiteral("patches")), 17);
        const int result = sh(commands.join(QStringLiteral(" && ")));
        if (marker == QStringLiteral("file") || marker == QStringLiteral("symlink")) {
            QVERIFY2(result == 0, output.constData());
            QVERIFY2(output.contains("SKIP lineage-backport-packages-apps-Settings on A17:"),
                     output.constData());
        } else if (hasPatch) {
            QVERIFY2(result == 0, output.constData());
        } else {
            QVERIFY2(result > 0, output.constData());
            QVERIFY2(output.contains("MISSING PATCH SERIES:"), output.constData());
        }
        const auto exists = [&](const QString &path) { return QFile::exists(root.filePath(path)); };
        QCOMPARE(exists(proj + QStringLiteral("/.git/info/attributes")), applies);
        QCOMPARE(exists(proj + QStringLiteral("/patched.txt")), applies);
        QCOMPARE(exists(QStringLiteral("dedupe-ran")), applies);
        QCOMPARE(sh(QStringLiteral("git -C %1 status --porcelain --untracked-files=all").arg(proj)), 0);
        QVERIFY2(output.isEmpty(), output.constData());
        const QString revision = applies ? QStringLiteral("HEAD^") : QStringLiteral("HEAD");
        QCOMPARE(sh(QStringLiteral("git -C %1 rev-parse %2").arg(proj, revision)), 0);
        QCOMPARE(output, base);
    }

    // The union-merge attributes file must land in the PROJECT'S git dir no matter what the
    // shell's cwd is. bd remora-eoy.12: the command used `git -C <proj> rev-parse --git-path
    // info/attributes`, which prints a bare relative ".git/info/attributes" with nothing tying it
    // to <proj>, so the mkdir and redirect landed in the shell's cwd — the tree ROOT, because
    // repoBringupCmd does `cd <tree>` and the whole chain shares one shell. That manufactured a
    // husk .git at the root (which then broke build-marker recording, bd remora-eoy.11) and left
    // the real driver un-updated. Executed from a deliberately different cwd, because that is the
    // entire failure: a string-level test would have passed against the broken version.
    void sourcePatchUnionAttributesIgnoreCwd() {
        SKIP_ON_WINDOWS("runs the generated command through sh and git");
        QTemporaryDir tmp;
        QVERIFY(tmp.isValid());
        const QString proj = tmp.path() + QStringLiteral("/tree/packages/apps/Settings");
        const QString elsewhere = tmp.path() + QStringLiteral("/elsewhere");
        QVERIFY(QDir().mkpath(proj));
        QVERIFY(QDir().mkpath(elsewhere));
        const auto sh = [](const QString &cmd) {
            QProcess p;
            p.start(QStringLiteral("sh"), {QStringLiteral("-c"), cmd});
            if (!p.waitForFinished(30000)) return -1;
            return p.exitStatus() == QProcess::NormalExit ? p.exitCode() : -1;
        };
        QCOMPARE(sh(QStringLiteral("git -C %1 init -q").arg(proj)), 0);
        const QStringList cmds = buildApplyPatchCommands({"lineage_platform_backport"},
                                                         tmp.path() + QStringLiteral("/tree"),
                                                         QStringLiteral("/root"), 17);
        const QString attrs = cmds.filter(QStringLiteral("info/attributes")).value(0);
        QVERIFY2(!attrs.isEmpty(), "no union-attributes command was emitted");
        // run it from a cwd that is NOT the project — the broken form wrote ./.git/info/attributes
        QCOMPARE(sh(QStringLiteral("cd %1 && d=. && %2").arg(elsewhere, attrs)), 0);
        QVERIFY2(QFile::exists(proj + QStringLiteral("/.git/info/attributes")),
                 "union attributes did not land in the project's git dir");
        QVERIFY2(!QFile::exists(elsewhere + QStringLiteral("/.git")),
                 "union attributes manufactured a husk .git in the shell's cwd");
    }

    void sourcePatchCommandsAreAndSafe() {
        for (const QMap<QString, QString> &marks :
             {QMap<QString, QString>{}, patchProjectMarks(QStringLiteral("/src/tree"))}) {
            const QStringList cmds =
                buildApplyPatchCommands({"minigbm_rendernode", "surfaceview_secure", "lineage_soong"},
                                        "/src/tree", "/root", 17, marks);
            for (const QString &c : cmds) {
                const QString g = guardOf(c);
                const QString body = g.isEmpty() ? c : c.mid(c.indexOf(QLatin1String("|| ")) + 3);
                if (body.startsWith("{ ")) continue;  // brace-wrapped compounds are single units
                QVERIFY2(!body.contains("; "), qPrintable("splits the && chain: " + c));
            }
        }
    }

    // A registered default-on patch missing from an explicit enabled set must be ANNOUNCED. It is
    // the only drop in the pipeline that used to be silent — EXCLUDE drops and missing files both
    // name themselves, but the enabled-set filter is a `continue` at the top of the apply loop, so
    // an unpinned patch produced no output whatsoever and its absence was indistinguishable from
    // the patch not working. Twice in one day that cost a build (bd remora-4ei.38); the second died
    // on the exact KeyError buildprop_touch_rotation exists to fix, with the patch staged on disk
    // and simply not in remorarc's list.
    void sourcePatchUnenabledDefaultsAreAnnounced() {
        QVERIFY(defaultSourcePatchSet(17).contains("buildprop_touch_rotation"));
        const QStringList missed = unappliedDefaultPatches({"minigbm_rendernode"}, 17);
        QVERIFY(missed.contains("buildprop_touch_rotation"));
        QVERIFY(missed.contains("soong_gomemlimit"));
        QVERIFY2(!missed.contains("minigbm_rendernode"), "an enabled patch must not be reported");
        // opt-in patches are deliberately off — reporting them would drown the real signal
        QVERIFY(!missed.contains("sensors_hal"));
        QVERIFY(!missed.contains("boot_animation"));
        // the full default stack is complete by definition — a fresh profile never warns
        QVERIFY(unappliedDefaultPatches(defaultSourcePatchSet(17), 17).isEmpty());
        QVERIFY(unappliedDefaultPatches(defaultSourcePatchSet(16), 16).isEmpty());
        // empty is "unset ⇒ defaults apply" everywhere else in the codebase, not a pin of nothing
        QVERIFY(unappliedDefaultPatches({}, 17).isEmpty());

        // …and it reaches the build log, unguarded, ahead of every apply step
        const QMap<QString, QString> marks = patchProjectMarks(QStringLiteral("/src/tree"));
        const QStringList cmds =
            buildApplyPatchCommands({"minigbm_rendernode"}, "/src/tree", "/root", 17, marks);
        const QStringList warns = cmds.filter("NOT APPLIED");
        QVERIFY2(!warns.isEmpty(), "an unenabled default-on patch was dropped silently");
        QCOMPARE(warns.size(), missed.size());  // every one of them, not just the first
        QVERIFY2(!warns.filter("buildprop_touch_rotation").isEmpty(),
                 "the patch that cost the second build is not named");
        QCOMPARE(cmds.indexOf(warns.last()), warns.size() - 1);  // ahead of every apply step
        // The incremental pass skipping every project must not also skip the warning — the
        // condition is about the profile, not about any project's on-disk state.
        for (const QString &w : warns)
            QVERIFY2(guardOf(w).isEmpty(), qPrintable("mark-guarded, can be skipped: " + w));
    }

    // THE MIRROR CASE, silent for the same structural reason: buildApplyPatchCommands walks the
    // REGISTRY and filters by `enabled`, so a key the PROFILE names that the registry no longer
    // has is never visited and produces no output at all. Found live rather than imagined — the
    // remorarc [Instance-AMD build] profile still lists six entries deleted when the projects they
    // patched left the manifests (bd remora-31sq), so six of its source_patches are phantoms and
    // nothing said so.
    void staleProfilePatchKeysAreNamed() {
        const QMap<QString, QString> marks = patchProjectMarks(QStringLiteral("/src/tree"));
        const QStringList cmds = buildApplyPatchCommands(
            {"minigbm_rendernode", "device_sepolicy", "omx_codecs"}, "/src/tree", "/root", 17, marks);
        const QStringList stale = cmds.filter("STALE PROFILE ENTRY");
        QCOMPARE(stale.size(), 2);  // every one of them, not just the first
        QVERIFY2(!stale.filter("device_sepolicy").isEmpty(), "the deleted key is not named");
        QVERIFY2(!stale.filter("omx_codecs").isEmpty(), "only one stale key was reported");
        QVERIFY2(stale.filter("minigbm_rendernode").isEmpty(), "a registered key was reported");
        // Announced ahead of every apply step, immediately after the NOT APPLIED block.
        const QStringList notApplied = cmds.filter("NOT APPLIED");
        QCOMPARE(cmds.indexOf(stale.last()), notApplied.size() + stale.size() - 1);
        // Never mark-guarded: the condition is about the profile, not about any project's on-disk
        // state, so an incremental pass that skips every project must still say it.
        for (const QString &w : stale)
            QVERIFY2(guardOf(w).isEmpty(), qPrintable("mark-guarded, can be skipped: " + w));
        // A profile carrying only registry keys is silent — the warning must not fire on the
        // golden stack, or it is noise that gets trained away.
        for (int ver : {16, 17})
            QVERIFY(buildApplyPatchCommands(defaultSourcePatchSet(ver), "/src/tree", "/root", ver,
                                            marks)
                        .filter(QStringLiteral("STALE PROFILE ENTRY"))
                        .isEmpty());
    }

    // defaultOn describes ONE golden stack and that stack is A17's, so the first cut of the warning
    // above told an A16 profile to enable eight patches written for A17. Verified against the real
    // lineage-23.0 tree before scoping them: build/make ALREADY emits RecoveryDefaultTouchRotation
    // (upstream, LuK1337's TARGET_RECOVERY_DEFAULT_TOUCH_ROTATION commit) so buildprop_touch_rotation
    // is inert there by its own description; the three statusbar patches are byte-identical to their
    // frameworks-base-a17 copies and all three fail `git apply --check` against A16's SystemUI; and
    // no_lineage_sepolicy / lineage_legal_url / lineage_version_props / lineage_backport_deps exist
    // only to compensate for lineage-24.0 being pristine AOSP (bd remora-cbd.1) — lineage-23.0 has
    // that natively, and no_lineage_sepolicy would REMOVE working sepolicy. A warning that fires on
    // bd remora-82c.10 — the Source page renders by group, so a patch whose group is unknown (or
    // empty) would be built into no section and never appear: enabled in the pin, applied by every
    // build, invisible on the page. Checked in BOTH directions, because a group nothing uses
    // renders as an empty heading with a master checkbox that toggles nothing.
    void everyPatchHasARealGroup() {
        QSet<QString> known, used;
        for (const auto &g : patchGroups()) {
            QVERIFY2(!known.contains(g.first),
                     qPrintable(QStringLiteral("duplicate group '%1'").arg(g.first)));
            known.insert(g.first);
            QVERIFY(!g.second.isEmpty());  // the heading the user reads
        }
        for (const SourcePatch &p : sourcePatches()) {
            QVERIFY2(known.contains(p.group),
                     qPrintable(QStringLiteral("patch '%1' has unknown group '%2'")
                                    .arg(p.key, p.group)));
            used.insert(p.group);
        }
        for (const QString &g : known)
            QVERIFY2(used.contains(g), qPrintable(QStringLiteral("group '%1' has no patches").arg(g)));
    }

    // The page tiers on patchIsDefaultFor, so its scoping is load-bearing for what a user sees,
    // not only for what a build applies.
    void patchIsDefaultForHonoursVersionScope() {
        const SourcePatch *statusbar = nullptr;  // defaultOn, scoped {17}
        const SourcePatch *cursor = nullptr;     // defaultOn, every version
        const SourcePatch *bootanim = nullptr;   // opt-in everywhere
        for (const SourcePatch &p : sourcePatches()) {
            if (p.key == QLatin1String("statusbar_hide_list")) statusbar = &p;
            if (p.key == QLatin1String("cursor_on_motion")) cursor = &p;
            if (p.key == QLatin1String("boot_animation")) bootanim = &p;
        }
        QVERIFY(statusbar && cursor && bootanim);
        QVERIFY(patchIsDefaultFor(*statusbar, 17));
        QVERIFY(!patchIsDefaultFor(*statusbar, 16));  // registered, but never vetted on A16
        QVERIFY(patchIsDefaultFor(*cursor, 16));
        QVERIFY(patchIsDefaultFor(*cursor, 17));
        QVERIFY(!patchIsDefaultFor(*bootanim, 16));
        QVERIFY(!patchIsDefaultFor(*bootanim, 17));
        // and it agrees with the set the build actually applies, on both releases
        for (int v : {16, 17})
            for (const SourcePatch &p : sourcePatches())
                QCOMPARE(patchIsDefaultFor(p, v), defaultSourcePatchSet(v).contains(p.key));
    }

    // every A16 build is worse than the silence it replaced.
    // bd remora-82c.5 — consolidating entries must not cost existing profiles the capability.
    // source_patches is a PIN: once written it is never re-seeded from the defaults, so an
    // absorbed key left unmapped would simply never be reached by the apply loop — silently, which
    // is the failure mode that already cost two builds in bd remora-4ei.38.
    void canonicalPatchKeysRetiresAbsorbedEntries() {
        // exactly what the live A17 profile has pinned for the status bar
        const QStringList pinned{"statusbar_hide_list", "statusbar_clock_hide",
                                 "statusbar_battery_hide", "statusbar_tuner_entry"};
        const QStringList out = canonicalPatchKeys(pinned);
        QCOMPARE(out, QStringList{"statusbar_hide_list"});  // four collapse to the survivor, once

        // a profile that pinned ONLY an absorbed key still gets the capability
        QCOMPARE(canonicalPatchKeys({"statusbar_battery_hide"}),
                 QStringList{"statusbar_hide_list"});

        // order is preserved and unrelated keys are untouched
        const QStringList mixed{"minigbm_rendernode", "statusbar_clock_hide", "soong_gomemlimit"};
        QCOMPARE(canonicalPatchKeys(mixed),
                 (QStringList{"minigbm_rendernode", "statusbar_hide_list", "soong_gomemlimit"}));

        // an unrecognised key passes through rather than being dropped — it is inert either way,
        // and silently discarding a key the user wrote is worse than carrying it
        QCOMPARE(canonicalPatchKeys({"some_future_key"}), QStringList{"some_future_key"});
        QVERIFY(canonicalPatchKeys({}).isEmpty());

        // every retired key must map to an entry that ACTUALLY EXISTS, or the migration quietly
        // points at nothing
        for (const QString &k : canonicalPatchKeys(pinned)) {
            bool known = false;
            for (const SourcePatch &p : sourcePatches())
                if (p.key == k) known = true;
            QVERIFY2(known, qPrintable("retirement target is not a registered patch: " + k));
        }
    }

    // bd remora-22n — the reverse migration: SPLITTING an entry must not cost existing profiles
    // the piece that moved out. Every live profile pinned v4l2_encoder back when the AV1 enum
    // patch was its fifth file; without the expansion the enum patch would silently stop applying
    // for all of them and every A17 source build would die on the missing enum member again.
    void canonicalPatchKeysExpandsSplitEntries() {
        // the old key now stands for both pieces, in place, encoder first
        QCOMPARE(canonicalPatchKeys({"v4l2_encoder"}),
                 (QStringList{"v4l2_encoder", "v4l2_av1_enum"}));

        // a profile saved AFTER the split (both keys present) round-trips unchanged
        QCOMPARE(canonicalPatchKeys({"v4l2_encoder", "v4l2_av1_enum"}),
                 (QStringList{"v4l2_encoder", "v4l2_av1_enum"}));

        // neighbours keep their positions around the expansion
        QCOMPARE(canonicalPatchKeys({"minigbm_rendernode", "v4l2_encoder", "soong_gomemlimit"}),
                 (QStringList{"minigbm_rendernode", "v4l2_encoder", "v4l2_av1_enum",
                              "soong_gomemlimit"}));

        // every expansion target must be a registered entry, same contract as retirement
        for (const QString &k : canonicalPatchKeys({"v4l2_encoder"})) {
            bool known = false;
            for (const SourcePatch &p : sourcePatches())
                if (p.key == k) known = true;
            QVERIFY2(known, qPrintable("expansion target is not a registered patch: " + k));
        }
    }

    // The absorbed patch FILES must all still be applied — a merge that loses a file is a silent
    // capability drop wearing the same key.
    void mergedStatusbarEntryCarriesEveryPatchFile() {
        const SourcePatch *sb = nullptr;
        for (const SourcePatch &p : sourcePatches())
            if (p.key == QLatin1String("statusbar_hide_list")) sb = &p;
        QVERIFY(sb);
        // RENUMBERED (bd remora-31sq): the series moved out of the shared frameworks-base
        // directory into frameworks-base-statusbar and restarted at 0001, so a version override can
        // skip it on A16 without also skipping the two keys that share the old directory and apply
        // there fine. The property under test is unchanged — every file, in apply order.
        // THREE (bd remora-q6t5): 0004, the tuner entry's activity-alias, is
        // declared by lineage-24.0 itself, so carrying it too failed the manifest merger.
        QCOMPARE(sb->patches.size(), 3);
        QCOMPARE(sb->dir, QStringLiteral("frameworks-base-statusbar"));
        for (const char *n : {"0001-statusbar", "0002-statusbar", "0003-statusbar"})
            QVERIFY2(!sb->patches.filter(QLatin1String(n)).isEmpty(),
                     qPrintable(QStringLiteral("merged entry lost %1").arg(QLatin1String(n))));
        // and in apply order, since the icon_blacklist patch is what the other three build on
        QVERIFY(sb->patches.first().startsWith(QLatin1String("0001")));
        QVERIFY(sb->patches.first().contains(QLatin1String("icon_blacklist")));
    }

    void defaultPatchSetIsScopedToTheAndroidVersion() {
        // statusbar_clock_hide / _battery_hide / _tuner_entry were absorbed into
        // statusbar_hide_list (bd remora-82c.5) — the capability is unchanged, the key count is
        // not. canonicalPatchKeysRetiresAbsorbedEntries covers the migration itself.
        // lineage_legal_url and lineage_version_props left this list with their registry entries
        // (bd remora-31sq) — both patched a device project that no longer exists in
        // any tree. The property under test is unchanged: a version-scoped default must be in A17's
        // set and out of A16's.
        const QStringList a17Only{"no_lineage_sepolicy",      "lineage_backport_deps",
                                  "buildprop_touch_rotation", "statusbar_hide_list"};
        for (const QString &k : a17Only) {
            QVERIFY2(defaultSourcePatchSet(17).contains(k), qPrintable("dropped from A17: " + k));
            QVERIFY2(!defaultSourcePatchSet(16).contains(k), qPrintable("still default on A16: " + k));
        }
        // the hardware/build-infra patches carry no scope and must stay default on BOTH
        for (const char *k : {"v4l2_encoder", "v4l2_av1_enum", "minigbm_rendernode",
                              "soong_gomemlimit"})
            for (int v : {16, 17})
                QVERIFY2(defaultSourcePatchSet(v).contains(QLatin1String(k)),
                         qPrintable(QStringLiteral("%1 lost its default on A%2")
                                        .arg(QLatin1String(k)).arg(v)));
        // THE REGRESSION, stated as the live profiles saw it: an A16 profile carrying the whole A16
        // default set must produce NO warning. Before scoping, this one reported all eight.
        QVERIFY(unappliedDefaultPatches(defaultSourcePatchSet(16), 16).isEmpty());
        // …and the A17-only keys must not be silently unreachable — they still warn on A17.
        const QStringList onA17 = unappliedDefaultPatches({"minigbm_rendernode"}, 17);
        for (const QString &k : a17Only) QVERIFY2(onA17.contains(k), qPrintable("lost on A17: " + k));
        // The apply chain is scoped by the SAME version it applies with, or the log contradicts
        // what the build actually did.
        const QStringList a16 =
            buildApplyPatchCommands({"minigbm_rendernode"}, "/src/tree", "/root", 16);
        for (const QString &k : a17Only)
            QVERIFY2(a16.filter(QStringLiteral("NOT APPLIED")).filter(k).isEmpty(),
                     qPrintable("A16 build log still nags about " + k));
    }

    // The union-merge attributes file must be written with printf '%s', NEVER '%%s' (bd
    // remora-4ei.41). QString::arg does not collapse %% — only QString::asprintf does — so the shell
    // received a format with NO conversion specification, printf printed it once and dropped its
    // arguments, and info/attributes became the single line "%s": the merge driver was silently
    // inert, which costs ~24 of the 98 backport patches. It looked fine only because info/attributes
    // lives under .repo/projects/<p>.git/ and survives both `git reset --hard` and `repo sync`, so a
    // hand-written copy from the day the feature landed stayed on disk and kept working.
    void sourcePatchUnionAttributesFormatIsUsable() {
        const QStringList cmds =
            buildApplyPatchCommands({"lineage_platform_backport"}, "/src/tree", "/root", 17);
        const QString attrs = cmds.filter("info/attributes").value(0);
        QVERIFY(!attrs.isEmpty());
        QVERIFY2(attrs.contains("printf '%s\\n'"), qPrintable("bad printf format: " + attrs));
        QVERIFY2(!attrs.contains("'%%s"), "%% reaches the shell verbatim and prints a literal %s");
        QVERIFY(attrs.contains("res/values/cm_strings.xml merge=union"));
    }

    // c2-va must stay OUT of the apply path (bd remora-4ei.42). It used to have two sources of
    // truth: a patch series under vendor/source-patches/ (since removed), and the live tree under
    // vendor/source-build/ that stage-features.sh `rm -rf`s the checkout and replaces with.
    // The staged copy always won — it runs after the apply — so the series was never what built,
    // and by it had drifted 290 lines plus an entire 1449-line VaapiVideoDecoderHEVC.cpp
    // behind. Nothing could have caught that: hardware/remora/c2-va is in no repo manifest, so no
    // sync resets it, and the apply loop skips any patch whose subject slug is already in the log.
    // Re-registering the series would quietly reintroduce a second, older source.
    void c2vaIsNotInTheApplyPath() {
        for (const SourcePatch &p : sourcePatches()) {
            QVERIFY2(!p.projectPath.contains(QLatin1String("c2-va")),
                     qPrintable(QStringLiteral("'%1' puts c2-va back in the apply path — it is "
                                               "staged from vendor/source-build/c2-va, and a patch "
                                               "series can only build something older")
                                    .arg(p.key)));
            QVERIFY(!p.dir.contains(QLatin1String("c2-va")));
        }
        // enabling it by name (a stale remorarc key) must stay a no-op, not resurrect the project
        for (const QString &c : buildApplyPatchCommands({"hw_encoder"}, "/src/tree", "/root", 17))
            QVERIFY2(!c.contains(QLatin1String("c2-va")), qPrintable("c2-va reached the tree: " + c));
    }

    // bd remora-ykhz R3. mesa_source's ONE safety property is that it refuses a partial GL/DRI
    // payload, and it is a property of a MAKEFILE, so nothing in C++ could ever have asserted it.
    // It matters more than its size suggests: the DRI loader ABI changed between the prebuilt Mesa
    // 24.0.8 and 26.x, so a half-swapped cluster links, installs, and then fails at RUNTIME — the
    // one failure mode this project keeps paying for. The Vulkan half must stay INDEPENDENT of
    // that refusal, or the incremental per-driver path the feature exists to offer disappears.
    void mesaSourceRefusesAPartialGlCluster() {
        SKIP_ON_WINDOWS("runs mesa.mk through make, as the Linux image build does");
#ifdef Q_OS_FREEBSD
        const QString make = QStringLiteral("gmake");
#else
        const QString make = QStringLiteral("make");
#endif
        if (QStandardPaths::findExecutable(make).isEmpty())
            QSKIP("GNU make not on PATH");
        QTemporaryDir tmp;
        QVERIFY(tmp.isValid());
        const QString d = tmp.path();
        for (const QString &sub : {QStringLiteral("lib64/dri"), QStringLiteral("lib64/egl"),
                                   QStringLiteral("lib64/hw"), QStringLiteral("lib64/gbm")})
            QVERIFY(QDir().mkpath(d + QLatin1Char('/') + sub));
        QVERIFY(QFile::copy(sourcePath(QStringLiteral("vendor"))
                                + QStringLiteral("/source-build/features/mesa_source/mesa.mk"),
                            d + QStringLiteral("/mesa.mk")));
        // inherit-product-if-exists is the only build-system callable mesa.mk still uses; stubbing
        // exactly that keeps the harness from asserting anything the real build does not (an empty
        // LOCAL_PATH made an early run match the HOST's /lib64/libgbm.so.1).
        //
        // THE PAYLOAD ROOT IS REDIRECTED VIA MESA_SRC_ROOT ON make's COMMAND LINE, not by stubbing
        // my-dir. mesa.mk stopped using $(call my-dir) (bd remora-ykhz) — my-dir does not resolve
        // to the file's own directory when a product mk is inherited, which is the bug that shipped
        // an image with no radeon ICD — so it now hard-codes the tree-relative MESA_SRC_ROOT :=
        // vendor/mesa_source. A command-line assignment overrides a makefile's := , so this is the
        // seam that lets the harness point the same file at a synthetic payload. Stubbing my-dir
        // silently stopped working at that change: LOCAL_PATH became the relative
        // vendor/mesa_source, every wildcard found nothing, and the new empty-payload $(error)
        // fired on EVERY case — so the test failed on its first assertion and none of the refusal
        // logic below ran at all.
        {
            QFile h(d + QStringLiteral("/harness.mk"));
            QVERIFY(h.open(QIODevice::WriteOnly | QIODevice::Text));
            h.write("define inherit-product-if-exists\nendef\n"
                    "PRODUCT_PACKAGES :=\nPRODUCT_PACKAGES_REMOVE :=\n"
                    "include $(HARNESS)/mesa.mk\nall:\n"
                    "\t@echo \"P: $(PRODUCT_PACKAGES)\"\n\t@echo \"R: $(PRODUCT_PACKAGES_REMOVE)\"\n");
        }
        // ONE deadline for every make run of the case, not a wait per run: a run slowed by a busy
        // machine may take most of it, yet the nine runs together cannot outlast QtTest's
        // per-function watchdog (QTEST_FUNCTION_TIMEOUT, 300 s by default), which would abort the
        // whole suite instead of failing this case. A run that does not start, does not finish in
        // time or crashes reports why in `error`, and every call site fails on it, so a stale exit
        // code and partial output are never compared as if make had answered.
        constexpr qint64 makeBudgetMs = 240000;
        const QDeadlineTimer makeDeadline(makeBudgetMs);
        struct MakeRun {
            int first = -1;
            QString second;
            QString error;
        };
        const auto run = [&] {
            MakeRun r;
            QProcess p;
            p.start(make,
                    {QStringLiteral("-s"), QStringLiteral("-f"), d + QStringLiteral("/harness.mk"),
                     QStringLiteral("HARNESS=") + d, QStringLiteral("MESA_SRC_ROOT=") + d,
                     QStringLiteral("all")});
            if (!p.waitForStarted(int(qMax<qint64>(1, makeDeadline.remainingTime())))) {
                r.error = QStringLiteral("%1 did not start: %2").arg(make, p.errorString());
                p.kill();
                p.waitForFinished(5000);
                return r;
            }
            const bool finished = p.waitForFinished(int(makeDeadline.remainingTime()));
            const QString out = QString::fromUtf8(p.readAllStandardOutput())
                                + QString::fromUtf8(p.readAllStandardError());
            if (!finished) {
                p.kill();
                p.waitForFinished(5000);
                r.error = QStringLiteral("timeout: %1 did not finish within the case's %2 s budget "
                                         "for its make runs; killed it rather than read an exit "
                                         "code it never returned (output so far: %3)")
                              .arg(make)
                              .arg(makeBudgetMs / 1000)
                              .arg(out);
                return r;
            }
            if (p.exitStatus() != QProcess::NormalExit) {
                r.error = QStringLiteral("%1 crashed: %2 (output: %3)").arg(make, p.errorString(), out);
                return r;
            }
            r.first = p.exitCode();
            r.second = out;
            return r;
        };
        const auto touch = [&](const QString &rel) {
            QFile f(d + QStringLiteral("/lib64/") + rel);
            QVERIFY(f.open(QIODevice::WriteOnly));
        };
        // FIVE, not seven — this list tracks what Mesa 26.x ACTUALLY BUILDS, and two members of the
        // 24.0.8 prebuilt cluster are deliberately not in it (bd remora-bm7.4):
        //   libglapi.so.0           shared-glapi was REMOVED from Mesa upstream; there is no
        //                           counterpart to build, and Mesa 26's libEGL_mesa does not link
        //                           it. Its prebuilt stays.
        //   libgallium_drv_video    needs a VA frontend whose libva-drm AOSP's external/libva does
        //                           not define. Its prebuilt stays, and that is not a "mixed pair":
        //                           drv_video is loaded by libva, not by the DRI loader.
        // Requiring either would make the gate refuse every payload the build can produce.
        // SEVEN since bd remora-ykhz.1: gbm/dri_gbm.so is libgbm's runtime backend (a libgbm
        // without it fails gbm_create_device for every consumer, gralloc.gbm included) and
        // libgbm_mesa_wrapper.so is the baked local-gbm allocator wrapper — both produced by the
        // same build-mesa.sh pass, both cluster members by the move-together rule. Order mirrors
        // MESA_SRC_GL_SET; the subset walk below asserts the mk names the NEXT missing entry.
        const QStringList gl = {QStringLiteral("dri/libgallium_dri.so"),
                                QStringLiteral("egl/libEGL_mesa.so"),
                                QStringLiteral("egl/libGLESv1_CM_mesa.so"),
                                QStringLiteral("egl/libGLESv2_mesa.so"),
                                QStringLiteral("libgbm.so.1"),
                                QStringLiteral("gbm/dri_gbm.so"),
                                QStringLiteral("libgbm_mesa_wrapper.so")};

        // NO PAYLOAD AT ALL IS REFUSED, and this assertion is the inverse of what it originally
        // said. It used to read "a clean no-op, NOT an error: the feature can be on while only the
        // Vulkan half has been built" — but bd remora-ykhz established that if this file is being
        // parsed then WITH_MESA_SOURCE is set and stage-features.sh has already verified lib64/
        // exists, so finding NOTHING is a contradiction that can only mean the paths are wrong.
        // Continuing from there removes the prebuilts and installs nothing in their place, which is
        // exactly how an image shipped with no radeon Vulkan ICD at all. The Vulkan-only case below
        // is what covers "only half has been built"; it needs a payload, not an empty directory.
        auto r = run();
        QVERIFY2(r.error.isEmpty(), qPrintable(r.error));
        QVERIFY2(r.first != 0, "an empty payload was accepted — a path bug in mesa.mk would go silent "
                               "again and the build would subtract a driver");
        QVERIFY(r.second.contains(QLatin1String("yielded NO drivers")));
        QVERIFY(!r.second.contains(QLatin1String("remora_mesa_")));

        // Vulkan alone proceeds, per driver, and touches nothing in the GL cluster.
        touch(QStringLiteral("hw/vulkan.intel.so"));
        touch(QStringLiteral("hw/vulkan.radeon.so"));
        r = run();
        QVERIFY2(r.error.isEmpty(), qPrintable(r.error));
        QCOMPARE(r.first, 0);
        QVERIFY(r.second.contains(QLatin1String("remora_mesa_vulkan_intel")));
        QVERIFY(r.second.contains(QLatin1String("remora_mesa_vulkan_radeon")));
        QVERIFY(r.second.contains(QLatin1String("vulkan.intel")));
        QVERIFY(!r.second.contains(QLatin1String("libEGL_mesa")));

        // ANY proper subset of the GL cluster is refused, and the message names what is missing.
        for (int n = 1; n < gl.size(); ++n) {
            touch(gl.at(n - 1));
            r = run();
            QVERIFY2(r.error.isEmpty(), qPrintable(r.error));
            QVERIFY2(r.first != 0, qPrintable(QStringLiteral("%1 of %2 GL files was accepted")
                                                  .arg(n)
                                                  .arg(gl.size())));
            QVERIFY(r.second.contains(QLatin1String("INCOMPLETE")));
            QVERIFY(r.second.contains(gl.at(n)));  // the next one is named as missing
        }

        // …and the complete set is taken, together with the prebuilts it displaces.
        touch(gl.last());
        r = run();
        QVERIFY2(r.error.isEmpty(), qPrintable(r.error));
        QCOMPARE(r.first, 0);
        // remora_mesa_glapi is NOT among these any more, and its absence is the assertion: Mesa
        // 26.x does not build a libglapi, so declaring one would claim an install path with no file
        // behind it and leave the prebuilt — the only libglapi that exists — removed.
        for (const QString &m : {QStringLiteral("remora_mesa_gallium_dri"),
                                 QStringLiteral("remora_mesa_egl"), QStringLiteral("remora_mesa_gbm"),
                                 QStringLiteral("remora_mesa_gbm_backend"),
                                 QStringLiteral("remora_mesa_gbm_wrapper")})
            QVERIFY2(r.second.contains(m), qPrintable(m));
        for (const QString &m : {QStringLiteral("remora_mesa_glapi"),
                                 QStringLiteral("remora_mesa_gallium_drv_video")})
            QVERIFY2(!r.second.contains(m), qPrintable(m));
        for (const QString &m : {QStringLiteral("libgallium_dri"), QStringLiteral("libEGL_mesa"),
                                 QStringLiteral("libGLESv1_CM_mesa")})
            QVERIFY2(r.second.contains(m), qPrintable(m));
    }

    // bd remora-22n's residue, generalised: the repo's tests pin the SOURCE tree against the
    // registry, but builds stage from the INSTALLED tree, and nothing checked that one. A binary
    // whose registry names a directory or a file /usr/share does not carry is already fatal — the
    // apply loop hard-fails (bd remora-fgj.11) — but only after repo bring-up. auditPatchAssets
    // asks the same question up front, so `check` can report it and a build can refuse cheaply.
    void patchAssetAuditFindsAStaleTree() {
        // A multi-file entry, so dropping ONE leaves the directory present — that is the partial
        // -staleness shape, distinct from the whole-directory case exercised below. Chosen by
        // shape rather than by name so a registry edit cannot quietly make this test vacuous.
        const SourcePatch *multi = nullptr;
        for (const SourcePatch &p : sourcePatches())
            if (p.patches.size() >= 2) { multi = &p; break; }
        QVERIFY2(multi, "no multi-file patch entry in the registry to audit");
        const QString base = QStringLiteral("source-patches/") + multi->dir;
        const QString first = multi->patches.first();

        // A tree carrying every file the registry names for this entry reports no gap for it.
        FakeVendor full;
        for (const QString &f : multi->patches) full.files[base + QLatin1Char('/') + f] = "x";
        for (const PatchAssetGap &g : auditPatchAssets(17, full))
            QVERIFY2(g.key != multi->key, qPrintable("false gap on a complete series: "
                                                     + g.missing.join(QStringLiteral(","))));

        // Drop one file — the stale-install shape — and it is named, with its directory.
        FakeVendor partial = full;
        partial.files.remove(base + QLatin1Char('/') + first);
        bool found = false;
        for (const PatchAssetGap &g : auditPatchAssets(17, partial))
            if (g.key == multi->key) {
                found = true;
                QVERIFY2(g.missing.contains(first), qPrintable(g.missing.join(QStringLiteral(","))));
                QCOMPARE(g.dir, base);
            }
        QVERIFY2(found, "a missing patch file was not reported — the build would find out late");

        // A SKIP is a deliberate absence for that release, NOT a gap — and it must not mask the
        // OTHER versions, which still resolve to the shared dir and are still audited.
        FakeVendor skipped = partial;
        skipped.files[base + QStringLiteral("-a17/SKIP")] = "";
        for (const PatchAssetGap &g : auditPatchAssets(17, skipped))
            QVERIFY2(g.key != multi->key, "a SKIP'd series was reported as missing files");
        bool still = false;
        for (const PatchAssetGap &g : auditPatchAssets(16, skipped))
            if (g.key == multi->key) still = true;
        QVERIFY2(still, "the -a17 SKIP masked A16's gap — versions must be audited independently");

        // AN ENTRY WITH NO DIRECTORY AT ALL is the headline stale-install shape — a registry entry
        // added after the tree was installed — so it must be reported, not skipped. patchAppliesTo
        // cannot tell that from "this version ships nothing" and correctly hides the row; the
        // apply loop still reaches it if the profile pinned the key, and hard-fails. An empty tree
        // is therefore maximal staleness: every entry is named.
        FakeVendor bare;
        const QVector<PatchAssetGap> all = auditPatchAssets(17, bare);
        QCOMPARE(all.size(), sourcePatches().size());
        for (const PatchAssetGap &g : all)
            QVERIFY2(g.missing.contains(QStringLiteral("<no patch directory>")),
                     qPrintable(g.key + ": " + g.missing.join(QStringLiteral(","))));

        // THE REGRESSION THIS EXISTS FOR, against the REAL tree: every entry the shipped registry
        // names must be backed on every buildable version. A failure here means the repo itself is
        // inconsistent; the same call against /usr/share is what catches a stale install.
        auto sourceTree = [](const QString &rel) {
            QList<QPair<QString, QByteArray>> out;
            const QString root = sourcePath(QStringLiteral("vendor")) + QLatin1Char('/');
            QDirIterator it(root + rel, QDir::Files, QDirIterator::Subdirectories);
            while (it.hasNext()) {
                QFile f(it.next());
                if (f.open(QIODevice::ReadOnly))
                    out << qMakePair(f.fileName().mid(root.size()), f.readAll());
            }
            std::sort(out.begin(), out.end());
            return out;
        };
        for (int v : {16, 17})
            for (const PatchAssetGap &g : auditPatchAssets(v, sourceTree))
                QVERIFY2(false, qPrintable(QStringLiteral("A%1 %2: %3 lacks %4")
                                               .arg(v).arg(g.key, g.dir,
                                                           g.missing.join(QStringLiteral(", ")))));
    }

    void patchSeriesSkipMarker_data() {
        QTest::addColumn<bool>("useOverride");
        QTest::addColumn<QString>("marker");
        QTest::addColumn<bool>("patchPresent");
        QTest::addColumn<bool>("applies");
        QTest::addColumn<bool>("missing");
        QTest::newRow("nested-override-complete")
            << true << QStringLiteral("nested/SKIP") << true << true << false;
        QTest::newRow("nested-override-missing")
            << true << QStringLiteral("nested/SKIP") << false << true << true;
        QTest::newRow("root-override-skip")
            << true << QStringLiteral("SKIP") << false << false << false;
        QTest::newRow("nested-shared-missing")
            << false << QStringLiteral("nested/SKIP") << false << true << true;
        QTest::newRow("root-shared-skip")
            << false << QStringLiteral("SKIP") << false << false << false;
        QTest::newRow("marker-name-with-suffix")
            << true << QStringLiteral("SKIP\nbackup") << true << true << false;
        QTest::newRow("directory-named-skip")
            << true << QStringLiteral("SKIP/keep") << true << true << false;
    }

    void patchSeriesSkipMarker() {
        QFETCH(bool, useOverride);
        QFETCH(QString, marker);
        QFETCH(bool, patchPresent);
        QFETCH(bool, applies);
        QFETCH(bool, missing);

        const SourcePatch *patch = nullptr;
        for (const SourcePatch &p : sourcePatches())
            if (p.key == QStringLiteral("v4l2_av1_enum")) { patch = &p; break; }
        QVERIFY(patch);
        QCOMPARE(patch->patches.size(), 1);
        const QString file = patch->patches.first();
        const QString base = QStringLiteral("source-patches/") + patch->dir;
        const QString dir = useOverride ? base + QStringLiteral("-a17") : base;
        FakeVendor tree;
        if (useOverride) tree.files[base + QLatin1Char('/') + file] = "x";
        tree.files[dir + QLatin1Char('/') + marker] = "";
        if (patchPresent) tree.files[dir + QLatin1Char('/') + file] = "x";

        const bool actualApplies = patchAppliesTo(*patch, 17, tree);
        int gapCount = 0;
        for (const PatchAssetGap &gap : auditPatchAssets(17, tree)) {
            if (gap.key != patch->key) continue;
            ++gapCount;
            QCOMPARE(gap.dir, dir);
            QCOMPARE(gap.missing, QStringList{file});
            QVERIFY(gap.unknown.isEmpty());
        }
        QCOMPARE(gapCount, missing ? 1 : 0);
        QCOMPARE(actualApplies, applies);
    }

    // The stale-BINARY direction of the same audit (bd remora-y9y9): a .patch file present in a
    // dir the registry claims but NAMED BY NO ENTRY is silently not applied — the build succeeds
    // and ships without it, which is how /usr/bin/remora would have staged five of the six
    // minigbm patches its newer tree carried. Presence-of-what-the-registry-names cannot see it;
    // this side of the audit exists for exactly that file.
    void patchAssetAuditFlagsFilesTheRegistryDoesNotName() {
        const SourcePatch *multi = nullptr;
        for (const SourcePatch &p : sourcePatches())
            if (p.patches.size() >= 2) { multi = &p; break; }
        QVERIFY2(multi, "no multi-file patch entry in the registry to audit");
        const QString base = QStringLiteral("source-patches/") + multi->dir;

        // A complete series plus one file the registry does not name: the stray is reported, on
        // this entry's key, and the declared files are not disturbed into false "missing" rows.
        FakeVendor tree;
        for (const QString &f : multi->patches) tree.files[base + QLatin1Char('/') + f] = "x";
        tree.files[base + QStringLiteral("/9999-added-after-this-binary.patch")] = "y";
        bool flagged = false;
        for (const PatchAssetGap &g : auditPatchAssets(17, tree))
            if (g.key == multi->key) {
                QVERIFY2(g.missing.isEmpty(), qPrintable("false missing: " + g.missing.join(",")));
                flagged = g.unknown.contains(
                    QStringLiteral("9999-added-after-this-binary.patch"));
            }
        QVERIFY2(flagged, "an unnamed .patch in a claimed dir was not reported — a build would "
                          "silently ship without it");

        // NESTED is unnamed too: the apply loop reads the dir's top level only, so a .patch in a
        // subdirectory is just as unapplied, and its basename must not hide behind a declared
        // name it happens to share.
        FakeVendor nested;
        for (const QString &f : multi->patches) nested.files[base + QLatin1Char('/') + f] = "x";
        nested.files[base + QStringLiteral("/sub/") + multi->patches.first()] = "y";
        bool nestedFlagged = false;
        for (const PatchAssetGap &g : auditPatchAssets(17, nested))
            if (g.key == multi->key && g.unknown.contains(QStringLiteral("sub/")
                                                          + multi->patches.first()))
                nestedFlagged = true;
        QVERIFY2(nestedFlagged, "a nested .patch was not reported");

        // ENTRIES SHARE DIRS (frameworks-base carries several), so "unnamed" means named by NO
        // sharing entry — one entry's file must never read as another entry's stray — and a real
        // stray is reported once per sharing key, because the callers scope refusals by key.
        const SourcePatch *first = nullptr, *second = nullptr;
        for (const SourcePatch &p : sourcePatches()) {
            if (p.patches.isEmpty()) continue;
            for (const SourcePatch &q : sourcePatches()) {
                if (&p != &q && q.dir == p.dir && !q.patches.isEmpty()) {
                    first = &p;
                    second = &q;
                    break;
                }
            }
            if (first) break;
        }
        QVERIFY2(first, "no two explicit entries share a dir — pick a new shape for this test");
        const QString shared = QStringLiteral("source-patches/") + first->dir;
        FakeVendor both;
        for (const QString &f : first->patches) both.files[shared + QLatin1Char('/') + f] = "x";
        for (const QString &f : second->patches) both.files[shared + QLatin1Char('/') + f] = "x";
        for (const PatchAssetGap &g : auditPatchAssets(17, both))
            QVERIFY2(g.unknown.isEmpty() || (g.key != first->key && g.key != second->key),
                     qPrintable("a sharing entry's own file read as a stray: "
                                + g.unknown.join(",")));
        both.files[shared + QStringLiteral("/9999-stray.patch")] = "y";
        QSet<QString> strayKeys;
        for (const PatchAssetGap &g : auditPatchAssets(17, both))
            if (g.unknown.contains(QStringLiteral("9999-stray.patch"))) strayKeys.insert(g.key);
        QVERIFY2(strayKeys.contains(first->key) && strayKeys.contains(second->key),
                 "a stray in a shared dir must be reported for every sharing key");

        // A GLOBBED series consumes every NNNN-*.patch by design — nothing in its dir can be
        // unnamed, or regenerating the backport (which renumbers freely) would trip the audit.
        const SourcePatch *globbed = nullptr;
        for (const SourcePatch &p : sourcePatches())
            if (p.patches.isEmpty()) { globbed = &p; break; }
        QVERIFY2(globbed, "no globbed series in the registry to audit");
        FakeVendor glob;
        const QString gbase = QStringLiteral("source-patches/") + globbed->dir;
        glob.files[gbase + QStringLiteral("/0001-anything.patch")] = "x";
        glob.files[gbase + QStringLiteral("/0002-else.patch")] = "x";
        for (const PatchAssetGap &g : auditPatchAssets(17, glob))
            QVERIFY2(g.key != globbed->key || g.unknown.isEmpty(),
                     "a globbed series reported unnamed files — the glob applies them all");

        // A SKIP'd dir is deliberately dead for that release; whatever else it carries is not a
        // skew, it is the series waiting for the versions that do use it.
        FakeVendor skp;
        for (const QString &f : multi->patches) skp.files[base + QLatin1Char('/') + f] = "x";
        skp.files[base + QStringLiteral("/9999-stray.patch")] = "y";
        skp.files[base + QStringLiteral("-a17/SKIP")] = "";
        for (const PatchAssetGap &g : auditPatchAssets(17, skp))
            QVERIFY2(g.key != multi->key || g.unknown.isEmpty(),
                     "a SKIP'd series reported unnamed files");
    }

    // The CONTENT half (bd remora-y9y9 option b): same names on both sides says nothing about
    // same bytes, and the byte-stale failure is the quiet one — a green build shipping the OLD
    // patch. Pure compare over two injected readers; the engine decides which real trees they
    // are and which direction is loud.
    void sourcePatchTreeCompareFindsByteDrift() {
        FakeVendor mine, other;
        const QString d = QStringLiteral("source-patches/some-entry/");
        mine.files[d + QStringLiteral("0001-a.patch")] = "same";
        other.files[d + QStringLiteral("0001-a.patch")] = "same";
        QVERIFY2(compareSourcePatchTrees(mine, other).isEmpty(),
                 "identical trees reported drift");

        // The y9y9 shape itself: one file's bytes moved, every name still present.
        other.files[d + QStringLiteral("0001-a.patch")] = "edited";
        QVector<VendorDriftRow> rows = compareSourcePatchTrees(mine, other);
        QCOMPARE(rows.size(), 1);
        QCOMPARE(rows.first().dir, QStringLiteral("some-entry"));
        QCOMPARE(rows.first().differs, QStringList{QStringLiteral("0001-a.patch")});
        QVERIFY(rows.first().onlyInMine.isEmpty() && rows.first().onlyInOther.isEmpty());

        // Presence drift lands on the right side of the row, per dir.
        other.files[d + QStringLiteral("0001-a.patch")] = "same";
        mine.files[QStringLiteral("source-patches/new-entry/0001-n.patch")] = "n";
        other.files[QStringLiteral("source-patches/old-entry/0001-o.patch")] = "o";
        rows = compareSourcePatchTrees(mine, other);
        QCOMPARE(rows.size(), 2);  // QMap order: new-entry, old-entry
        QCOMPARE(rows[0].dir, QStringLiteral("new-entry"));
        QCOMPARE(rows[0].onlyInMine, QStringList{QStringLiteral("0001-n.patch")});
        QCOMPARE(rows[1].dir, QStringLiteral("old-entry"));
        QCOMPARE(rows[1].onlyInOther, QStringList{QStringLiteral("0001-o.patch")});

        // A loose file directly under source-patches must be compared, not silently ignored —
        // ignoring one would be this bead all over again.
        FakeVendor looseA, looseB;
        looseA.files[QStringLiteral("source-patches/README")] = "a";
        looseB.files[QStringLiteral("source-patches/README")] = "b";
        rows = compareSourcePatchTrees(looseA, looseB);
        QCOMPARE(rows.size(), 1);
        QCOMPARE(rows.first().dir, QStringLiteral("<root>"));
    }

    // The per-project state and mark files are named after the project path, so two projects must
    // never slug to the same name — one would silently answer for the other.
    void patchProjectSlugsAreDistinct() {
        QStringList slugs;
        for (const QString &p : sourcePatchProjects()) slugs << patchProjectSlug(p);
        QCOMPARE(slugs.size(), sourcePatchProjects().size());
        QCOMPARE(QSet<QString>(slugs.cbegin(), slugs.cend()).size(), slugs.size());
        // nested paths flatten. device/lineage/sepolicy is the only live project with two
        // slashes, so it is also the only thing keeping
        // this arm honest — if it ever goes, flattening loses its last witness.
        QVERIFY(slugs.contains("device-lineage-sepolicy"));
        for (const QString &s : slugs) QVERIFY(!s.contains(QLatin1Char('/')));
    }

    // THE case this whole mechanism exists to survive: a patch's CONTENT changes while its SUBJECT —
    // and so its filename, and the slug the apply loop skips on — does not. That is the common shape
    // of iterating on a fix, and if the fingerprint does not move, the project is never force-synced,
    // `git log --format=%f` still matches the old commit, and THE OLD PATCH SILENTLY BUILDS.
    // bd remora-82c.3 — patch applicability is DERIVED from the assets, so the set of offerable
    // version/patch combinations widens automatically as per-version series are added, instead of
    // tracking a hand-maintained allow-list that can only go stale and shrink.
    void patchApplicabilityFollowsTheAssets() {
        const SourcePatch *shared = nullptr;   // a series with only the version-neutral dir
        const SourcePatch *perVer = nullptr;   // one that also has an -a17 override
        for (const SourcePatch &p : sourcePatches()) {
            if (p.dir == QLatin1String("frameworks-base")) perVer = &p;
            if (p.dir == QLatin1String("device-remora")) shared = &p;
        }
        QVERIFY(perVer);
        QVERIFY(shared);

        FakeVendor v;
        // shared series only → applies to every version, including ones nobody has heard of
        v.files["source-patches/frameworks-base/0001-x.patch"] = "shared";
        QVERIFY(patchAppliesTo(*perVer, 16, v));
        QVERIFY(patchAppliesTo(*perVer, 17, v));
        QVERIFY(patchAppliesTo(*perVer, 18, v));

        // an -a17 override does not narrow the others — 16 and 18 still resolve to the shared dir
        v.files["source-patches/frameworks-base-a17/0001-x.patch"] = "a17";
        QVERIFY(patchAppliesTo(*perVer, 16, v));
        QVERIFY(patchAppliesTo(*perVer, 17, v));
        QVERIFY(patchAppliesTo(*perVer, 18, v));

        // SKIP means the series is absorbed upstream for that release: nothing to apply, so it is
        // not offered THERE and stays offered everywhere else.
        FakeVendor sk;
        sk.files["source-patches/frameworks-base/0001-x.patch"] = "shared";
        sk.files["source-patches/frameworks-base-a17/SKIP"] = "";
        QVERIFY(!patchAppliesTo(*perVer, 17, sk));
        QVERIFY(patchAppliesTo(*perVer, 16, sk));

        // no assets at all → not offered on any version
        FakeVendor none;
        QVERIFY(!patchAppliesTo(*perVer, 16, none));
        QVERIFY(!patchAppliesTo(*perVer, 17, none));
        QVERIFY(!patchAppliesTo(*shared, 17, none));
    }

    void applicableKeysAreASubsetOfTheRegistry() {
        FakeVendor v;
        v.files["source-patches/frameworks-base/0001-x.patch"] = "one";
        const QStringList keys = applicableSourcePatchKeys(17, v);
        QVERIFY(!keys.isEmpty());
        QVERIFY(keys.size() < sourcePatches().size());  // only the one with assets
        for (const QString &k : keys) {
            bool known = false;
            for (const SourcePatch &p : sourcePatches())
                if (p.key == k) known = true;
            QVERIFY(known);
        }
    }

    void patchFingerprintsScopeToOneProject() {
        FakeVendor v;
        v.files["source-build/apply-container-patches.sh"] = "container";
        v.files["source-build/container-patches/android-17.0.0/system/core/0001-boot.patch"] = "cc";
        v.files["source-build/pinned-manifest-a17.xml"] = "<manifest/>";
        v.files["source-patches/frameworks-base/0001-surfaceview-ignore-secure.patch"] = "one";
        v.files["source-patches/external-minigbm/0001-cros_gralloc-honor.patch"] = "two";
        const QStringList on{"surfaceview_secure", "minigbm_rendernode"};
        const QMap<QString, QString> base = patchProjectFingerprints(on, 17, v);
        // EVERY registered project is fingerprinted, not just the ones with something enabled:
        // unticking the last patch of a project has to register as a change for that project, and by
        // then it is not in `enabled` at all.
        QCOMPARE(base.size(), sourcePatchProjects().size());
        for (const QString &p : sourcePatchProjects()) QVERIFY(base.contains(p));

        // content edited, subject and filename identical
        FakeVendor edited = v;
        edited.files["source-patches/frameworks-base/0001-surfaceview-ignore-secure.patch"] =
            "one, but fixed";
        const QMap<QString, QString> after = patchProjectFingerprints(on, 17, edited);
        QVERIFY(after["frameworks/base"] != base["frameworks/base"]);
        // ...and NO other project is disturbed, which is the whole point: the other ~1180 projects
        // keep their mtimes and Soong keeps its analysis of them.
        for (const QString &p : sourcePatchProjects())
            if (p != QLatin1String("frameworks/base")) QCOMPARE(after[p], base[p]);
        // A source-patch edit must NOT move the repo fingerprint — that would force the global sync
        // this change exists to avoid.
        QCOMPARE(repoStateFingerprint("u", "r", true, 17, edited),
                 repoStateFingerprint("u", "r", true, 17, v));

        // Unticking a project's only enabled patch is a change FOR THAT PROJECT: its old commits are
        // still applied and have to be synced away.
        const QMap<QString, QString> off = patchProjectFingerprints({"minigbm_rendernode"}, 17, v);
        QVERIFY(off["frameworks/base"] != base["frameworks/base"]);
        QCOMPARE(off["external/minigbm"], base["external/minigbm"]);

        // A per-version override directory is an input even though the shell picks between them.
        FakeVendor override17 = v;
        override17.files["source-patches/frameworks-base-a17/0001-surfaceview-ignore-secure.patch"] =
            "a17 variant";
        QVERIFY(patchProjectFingerprints(on, 17, override17)["frameworks/base"]
                != base["frameworks/base"]);
        // ...but only for the version that would read it.
        QCOMPARE(patchProjectFingerprints(on, 16, override17)["frameworks/base"],
                 patchProjectFingerprints(on, 16, v)["frameworks/base"]);
    }

    void patchFingerprintsTrackSettingsDeduper() {
        const QString settings = QStringLiteral("packages/apps/Settings");
        const QString deduper = QStringLiteral("source-build/dedupe-res.py");
        const QStringList disabled{"surfaceview_secure"};
        const QStringList enabled{"surfaceview_secure", "lineage_platform_backport"};

        FakeVendor missing;
        missing.files["source-patches/lineage-backport-packages-apps-Settings/0001-settings.patch"] =
            "settings patch";
        missing.files["source-patches/frameworks-base/0001-surfaceview-ignore-secure.patch"] =
            "frameworks patch";
        FakeVendor added = missing;
        added.files[deduper] = "# deduper\n";
        FakeVendor edited = added;
        edited.files[deduper] += "# revised\n";

        const struct {
            const char *name;
            const FakeVendor &before;
            const FakeVendor &after;
        } cases[] = {
            {"add", missing, added},
            {"edit", added, edited},
            {"remove", edited, missing},
        };
        for (const auto &change : cases) {
            const auto before = patchProjectFingerprints(enabled, 17, change.before);
            const auto after = patchProjectFingerprints(enabled, 17, change.after);
            for (const QString &project : sourcePatchProjects()) {
                const QByteArray context = QByteArray(change.name) + ": " + project.toUtf8();
                QVERIFY2(before.contains(project) && after.contains(project), context.constData());
                if (project != settings)
                    QVERIFY2(after.value(project) == before.value(project), context.constData());
            }
            QVERIFY2(after.value(settings) != before.value(settings), change.name);
            QVERIFY2(repoStateFingerprint("url", "ref", true, 17, change.after) ==
                         repoStateFingerprint("url", "ref", true, 17, change.before), change.name);

            const auto beforeDisabled = patchProjectFingerprints(disabled, 17, change.before);
            const auto afterDisabled = patchProjectFingerprints(disabled, 17, change.after);
            QVERIFY2(beforeDisabled.contains(settings) && afterDisabled.contains(settings),
                     change.name);
            QVERIFY2(afterDisabled.value(settings) == beforeDisabled.value(settings), change.name);
        }
    }

    // The repo fingerprint owns everything a per-project sync cannot fix. The container-compat
    // patches are in it even though they are patches: they land on ~30 projects that have no source
    // patches and therefore no per-project record, so the only safe answer to a change is a global
    // sync of the whole tree.
    void repoFingerprintCoversWhatOnlyAGlobalSyncCanFix() {
        FakeVendor v;
        v.files["source-build/apply-container-patches.sh"] = "container";
        v.files["source-build/container-patches/android-17.0.0/system/core/0001-boot.patch"] = "cc";
        v.files["source-build/container-patches/android-16.0.0_r2/system/core/0001-boot.patch"] = "old";
        v.files["source-build/pinned-manifest-a17.xml"] = "<manifest/>";
        v.files["source-build/local_manifests/remora-a17.xml"] = "<local/>";
        const QString base = repoStateFingerprint("url", "lineage-24.0", true, 17, v);
        QVERIFY(repoStateFingerprint("other", "lineage-24.0", true, 17, v) != base);
        QVERIFY(repoStateFingerprint("url", "lineage-23.2", true, 17, v) != base);
        QVERIFY(repoStateFingerprint("url", "lineage-24.0", false, 17, v) != base);
        QVERIFY(repoStateFingerprint("url", "lineage-24.0", true, 16, v) != base);
        // the container patch set for THIS version
        FakeVendor cc = v;
        cc.files["source-build/container-patches/android-17.0.0/system/core/0001-boot.patch"] = "cc2";
        QVERIFY(repoStateFingerprint("url", "lineage-24.0", true, 17, cc) != base);
        // ...and not another version's, which cannot reach this tree
        FakeVendor other = v;
        other.files["source-build/container-patches/android-16.0.0_r2/system/core/0001-boot.patch"] = "x";
        QCOMPARE(repoStateFingerprint("url", "lineage-24.0", true, 17, other), base);
        // the pinned manifest when pinned...
        FakeVendor pin = v;
        pin.files["source-build/pinned-manifest-a17.xml"] = "<manifest2/>";
        QVERIFY(repoStateFingerprint("url", "lineage-24.0", true, 17, pin) != base);
        // ...and the local manifests only when they are the ones being used (a pinned build deletes
        // them, so hashing them there would force full passes that cannot change anything).
        FakeVendor loc = v;
        loc.files["source-build/local_manifests/remora-a17.xml"] = "<local2/>";
        QCOMPARE(repoStateFingerprint("url", "lineage-24.0", true, 17, loc), base);
        QVERIFY(repoStateFingerprint("url", "lineage-24.0", false, 17, loc)
                != repoStateFingerprint("url", "lineage-24.0", false, 17, v));
    }

    // A kind that says AOSP while the profile's evidence says LineageOS is refused with the
    // reason named, never reinterpreted: the aosp arm skips the manifest sync and every
    // container-compat patch, so building anyway produces the wrong image silently. One stray
    // combo flip cost a 22-minute aborted build.
    void aospKindConflictNamesTheLineageEvidence() {
        // a lineage branch ref is lineage-exclusive; android-* tags are what AOSP syncs
        QVERIFY(aospKindConflict("lineage-24.0", {}).contains("lineage-24.0"));
        QVERIFY(aospKindConflict("android-17.0.0_r1", {}).isEmpty());
        QVERIFY(aospKindConflict(QString(), {}).isEmpty());
        // lineage-tree patches are named, non-lineage ones are not
        QVERIFY(aospKindConflict(QString(), {"lineage_soong"}).contains("lineage_soong"));
        QVERIFY(aospKindConflict(QString(), {"minigbm_rendernode"}).isEmpty());
        // both reasons compose into one refusal
        const QString both = aospKindConflict("lineage-24.0", {"lineage_soong"});
        QVERIFY(both.contains("lineage-24.0") && both.contains("lineage_soong"));
    }

    // bd remora-bahe — the container-patched projects, enumerated from the patchset the same way
    // apply-container-patches.sh walks it: dir ⇒ project, only dirs that actually hold patches.
    void containerPatchProjectsEnumerateThePatchset() {
        FakeVendor v;
        v.files["source-build/container-patches/android-17.0.0/system/core/0001-boot.patch"] = "a";
        v.files["source-build/container-patches/android-17.0.0/device/gpu-prebuilts/0001-va.patch"] = "b";
        v.files["source-build/container-patches/android-17.0.0/device/gpu-prebuilts/0002-ihd.patch"] = "c";
        v.files["source-build/container-patches/android-17.0.0/README.md"] = "prose, not a patch";
        QCOMPARE(containerPatchProjects(17, v),
                 (QStringList{"device/gpu-prebuilts", "system/core"}));
        // no patchset registered for the version ⇒ empty, matching the apply step's own refusal
        QCOMPARE(containerPatchProjects(6, v), QStringList());
    }

    // bd remora-bahe — a matching input fingerprint alone no longer skips a project: the state
    // records each project's post-apply HEAD and the prologue verifies the tree still sits on it.
    // Measured failure this guards: a prebuilts project at the bare pin (its 3 container
    // patches lost by an interrupted pass) while the record said applied — the incremental pass
    // applied nothing and kati died on a duplicate iHD_drv_video module.
    void patchStateVerifiesTheTreeNotJustItsOwnRecords() {
        const QMap<QString, QString> fp{{QStringLiteral("frameworks/base"), QStringLiteral("f1")}};
        const QStringList cc{QStringLiteral("device/gpu-prebuilts")};
        const QString pro = buildPatchStatePrologue("/src/tree", "repofp", fp, cc);
        // the container projects ride as slug|path entries of their own — they have no input
        // fingerprint, so the HEAD record is their only per-project state
        QVERIFY(pro.contains("RP_C='cp-device_gpu-prebuilts|device/gpu-prebuilts'"));
        // THE SLUG IS A CONTRACT WITH apply-container-patches.sh, not a private choice
        // (bd remora-taab). That script stamps the SAME state directory as this code reads, using
        // "cp-" + the project path with slashes as UNDERSCORES. While this side used
        // patchProjectSlug's hyphens instead, the prologue's unrecognised-record sweep rejected
        // all 24 container stamps on EVERY build and forced a full reset, sync and re-apply — the
        // exact work the state exists to skip. Pin the script's own line so the two cannot drift
        // apart again silently; a change there must be made here too.
        QFile acp(sourcePath(QStringLiteral("vendor"))
                  + QStringLiteral("/source-build/apply-container-patches.sh"));
        QVERIFY(acp.open(QIODevice::ReadOnly));
        QVERIFY2(QString::fromUtf8(acp.readAll())
                     .contains(QStringLiteral("cp-$(echo \"$1\" | tr '/' '_')")),
                 "apply-container-patches.sh changed how it names its stamps — cpEntries() must "
                 "produce the same names or every build forces a full pass (bd remora-taab)");
        // both loops verify against the tree, not the bookkeeping
        QVERIFY(pro.contains("rev-parse HEAD"));
        QVERIFY(pro.contains("h-\"$s\""));
        QVERIFY(pro.contains("bd remora-bahe"));
        // the unrecognised-record sweep must accept the h- records or every second build would
        // read its own HEAD records as foreign and force a full pass
        QVERIFY(pro.contains("n=${b#h-}"));
        // bd remora-taab / bd remora-bahe — a project in BOTH sets must not keep an enabled-patch
        // skip mark once the CONTAINER check has sent it for a re-sync: the reset wipes the
        // enabled patches too, so skipping their re-apply ships a half-patched project. This
        // fired for real the first time the fast path was ever reached — external/v4l2_codec2 was
        // re-synced while its own patch stayed marked applied, and c2-va then failed to compile
        // against a VideoCodec enum missing the AV1 member that patch adds.
        QVERIFY2(pro.contains("[ \"$xp\" = \"$p\" ]"),
                 "the RP_C re-sync branch must invalidate RP_E state for the same project");
        // aosp-kind: no container machinery, no container entries — empty, not absent
        QVERIFY(buildPatchStatePrologue("/src/tree", "repofp", fp, {}).contains("RP_C=''"));
        // the epilogue writes the HEAD records the prologue reads, for BOTH sets
        const QString epi = buildPatchStateEpilogue("/src/tree", "repofp");
        QVERIFY(epi.contains("for e in $RP_E $RP_C"));
        QVERIFY(epi.contains("rev-parse HEAD"));
        QVERIFY(epi.contains("h-\"$s\""));
    }

    // The guard is per COMMAND but the condition is per PROJECT, and that has to stay true: the apply
    // steps set $d (the resolved patch directory) in one command and dereference it in the next, so a
    // guard that let one through while blocking the other would apply this group's patches out of the
    // PREVIOUS group's directory — the failure this file already documents shipping once.
    void patchGuardsKeepProjectGroupsWhole() {
        const QMap<QString, QString> marks = patchProjectMarks(QStringLiteral("/src/tree"));
        QStringList keys;
        for (const SourcePatch &p : sourcePatches()) keys << p.key;
        for (int ver : {16, 17}) {
            const QStringList cmds =
                buildApplyPatchCommands(keys, "/src/tree", "/root", ver, marks);
            QVERIFY(!cmds.isEmpty());
            QString group;  // the guard of the `d=` assignment currently in effect
            int checked = 0;
            for (const QString &c : cmds) {
                const QString g = guardOf(c);
                QVERIFY2(!g.isEmpty(), qPrintable("unguarded patch step: " + c.left(90)));
                QVERIFY2(marks.values().contains(g), qPrintable("guard is not a project mark: " + g));
                if (c.contains(QLatin1String("d=/root/"))) {
                    group = g;
                    continue;
                }
                if (!c.contains(QLatin1String("$d"))) continue;
                ++checked;
                QVERIFY2(g == group,
                         qPrintable(QStringLiteral("step reads $d under a different guard (%1 vs "
                                                   "%2): %3").arg(g, group, c.left(90))));
            }
            QVERIFY(checked > 20);  // the assertion above is only worth anything if it ran
        }
        // Without marks nothing is guarded — that is the standalone "Apply patches" button, which
        // always applies everything.
        for (const QString &c : buildApplyPatchCommands(keys, "/src/tree", "/root", 17))
            QVERIFY(guardOf(c).isEmpty());
        // The pre-sync reset is guarded the same way: resetting a project the pass is leaving alone
        // would rewrite files for nothing.
        for (const QString &c : buildResetCommands(keys, "/src/tree", marks))
            QVERIFY(marks.values().contains(guardOf(c)));
    }

    // The prologue and the epilogue are the only places here where a wrong answer is SILENT: a
    // surviving mark means a project is skipped and its OLD patches ship. Substring assertions cannot
    // show that, so this runs the generated shell for real against a temporary tree. Still an offline
    // unit test — /bin/sh and a temp directory, no network, no docker, no source tree.
    void patchStateShellScopesWorkPerProject() {
        SKIP_ON_WINDOWS("runs the generated prologue and epilogue through sh and git");
        QTemporaryDir tmp;
        QVERIFY(tmp.isValid());
        const QString tree = tmp.path();
        const PatchStateFiles f = patchStateFiles(tree);
        // frameworks/base is a manifest project, so repo can reset it. hardware/remora/c2-va is not
        // (Remora creates it), and it must never reach `repo sync`, which would abort the build with
        // "project not found".
        //
        // MEMBERSHIP IS .repo/project.list, which repo rewrites on every sync — NOT the presence of
        // a .repo/projects/<p>.git object store, which outlives its manifest entry. c2-va is given
        // exactly such a stale store below and must STILL stay off the sync list. That combination
        // is not hypothetical: device/remora kept a store from before it became a staged project,
        // the old test passed, and the build died on "error: project device/remora not found"
        // (bd remora-ykhz).
        QVERIFY(QDir().mkpath(tree + QStringLiteral("/.repo/projects/frameworks/base.git")));
        QVERIFY(QDir().mkpath(tree + QStringLiteral("/.repo/projects/hardware/remora/c2-va.git")));
        {
            QFile pl(tree + QStringLiteral("/.repo/project.list"));
            QVERIFY(pl.open(QIODevice::WriteOnly | QIODevice::Text));
            pl.write("frameworks/base\n");
        }
        const auto fps = [](const QString &fb, const QString &c2) {
            return QMap<QString, QString>{{QStringLiteral("frameworks/base"), fb},
                                          {QStringLiteral("hardware/remora/c2-va"), c2}};
        };
        const auto sh = [](const QString &cmd) {
            QProcess p;
            p.start(QStringLiteral("sh"), {QStringLiteral("-c"), cmd});
            if (!p.waitForFinished(30000)) return -1;
            return p.exitStatus() == QProcess::NormalExit ? p.exitCode() : -1;
        };
        const auto lines = [](const QString &path) {
            QFile fh(path);
            if (!fh.open(QIODevice::ReadOnly)) return QStringList();
            return QString::fromUtf8(fh.readAll()).split(QLatin1Char('\n'), Qt::SkipEmptyParts);
        };
        const QString fbMark = f.markDir + QStringLiteral("/frameworks-base");
        const QString c2Mark = f.markDir + QStringLiteral("/hardware-remora-c2-va");
        const QString fbState = f.stateDir + QStringLiteral("/frameworks-base");
        // The prologue and epilogue run in ONE shell in production and the epilogue reads $RP_E from
        // the prologue, so a "successful build" is modelled by joining them exactly as the build does.
        const auto pass = [&](const QString &repoFp, const QString &fb, const QString &c2,
                              const QStringList &cc = {}) {
            return sh(buildPatchStatePrologue(tree, repoFp, fps(fb, c2), cc)
                      + QStringLiteral(" && ") + buildPatchStateEpilogue(tree, repoFp));
        };

        // 1. First build: no records → full pass, no marks, nothing to sync piecemeal.
        QCOMPARE(sh(buildPatchStatePrologue(tree, "R1", fps("A", "B"), {})), 0);
        QVERIFY(!QFile::exists(f.skipMark));
        QVERIFY(!QFile::exists(fbMark));
        QVERIFY(lines(f.syncList).isEmpty());

        // 2. The build succeeds: one record per project, marks cleaned up behind it.
        QCOMPARE(pass("R1", "A", "B"), 0);
        QCOMPARE(lines(f.repoState), QStringList{"R1"});
        QCOMPARE(lines(fbState), QStringList{"A"});
        QCOMPARE(lines(f.stateDir + QStringLiteral("/hardware-remora-c2-va")), QStringList{"B"});
        QVERIFY(!QFile::exists(f.skipMark));
        QVERIFY(!QFile::exists(fbMark));

        // 3. Nothing changed → the fast path: everything marked, nothing synced, Soong keeps the lot.
        QCOMPARE(sh(buildPatchStatePrologue(tree, "R1", fps("A", "B"), {})), 0);
        QVERIFY(QFile::exists(f.skipMark));
        QVERIFY(QFile::exists(fbMark));
        QVERIFY(QFile::exists(c2Mark));
        QVERIFY(lines(f.syncList).isEmpty());

        // 4. ONE project's patches changed. Only it loses its mark and gets force-synced. Its stale
        //    record is dropped NOW rather than after the build, so a build that dies half way cannot
        //    leave a record claiming a state the tree is not in.
        QCOMPARE(sh(buildPatchStatePrologue(tree, "R1", fps("A2", "B"), {})), 0);
        QVERIFY(QFile::exists(f.skipMark));
        QVERIFY(!QFile::exists(fbMark));
        QVERIFY(QFile::exists(c2Mark));
        QVERIFY(!QFile::exists(fbState));
        QCOMPARE(lines(f.syncList), QStringList{"frameworks/base"});

        // 5. A project repo does not manage is re-applied but never handed to `repo sync`.
        QCOMPARE(pass("R1", "A2", "B"), 0);
        QCOMPARE(sh(buildPatchStatePrologue(tree, "R1", fps("A2", "B2"), {})), 0);
        QVERIFY(QFile::exists(f.skipMark));
        QVERIFY(QFile::exists(fbMark));
        QVERIFY(!QFile::exists(c2Mark));
        QVERIFY(lines(f.syncList).isEmpty());

        // 6. FAIL-SAFE. A changed repo fingerprint means a global sync, which wipes every project, so
        //    every per-project record has to go BEFORE it runs — a survivor would claim "applied" for
        //    a project that was just reset to upstream. Made safe by construction, not by reasoning.
        QCOMPARE(pass("R1", "A2", "B2"), 0);
        // Leave the marker behind as an interrupted incremental build would.
        QCOMPARE(sh(buildPatchStatePrologue(tree, "R1", fps("A2", "B2"), {})), 0);
        QVERIFY(QFile::exists(f.skipMark));
        const QString fullPrologue = buildPatchStatePrologue(tree, "R2", fps("A2", "B2"), {});
        const QString downstream = tree + QStringLiteral("/global-sync-ran");
        const QString recordSync = QStringLiteral(": > %1").arg(downstream);
        const QString globalSyncGuard = QStringLiteral("[ -f %1 ] || { %2 ; }")
                                            .arg(f.skipMark, recordSync);
        QCOMPARE(sh(fullPrologue + QStringLiteral(" && ") + globalSyncGuard), 0);
        QVERIFY(!QFile::exists(f.skipMark));
        QVERIFY(QFile::exists(downstream));
        QVERIFY(QDir(f.stateDir).entryList(QDir::Files).isEmpty());
        QVERIFY(!QFile::exists(fbMark));
        QVERIFY(!QFile::exists(c2Mark));

        QVERIFY(QFile::remove(downstream));
        QVERIFY(QDir().mkdir(f.skipMark));
        QCOMPARE(sh(fullPrologue + QStringLiteral(" && ") + recordSync), 1);
        QVERIFY(QFileInfo(f.skipMark).isDir());
        QVERIFY(!QFile::exists(downstream));
        QVERIFY(QDir().rmdir(f.skipMark));

        QVERIFY(QFile::link(f.stateDir, f.skipMark));
        QCOMPARE(sh(fullPrologue + QStringLiteral(" && ") + globalSyncGuard), 0);
        QVERIFY(!QFileInfo(f.skipMark).isSymLink());
        QVERIFY(QFileInfo(f.stateDir).isDir());
        QVERIFY(QFile::exists(downstream));

        // 7. A record for a project this build does not manage — a registry entry that went away, or
        //    a tree written by a different Remora. Nothing can be concluded about it, so: full pass.
        QCOMPARE(pass("R2", "A2", "B2"), 0);
        QFile orphan(f.stateDir + QStringLiteral("/some-old-project"));
        QVERIFY(orphan.open(QIODevice::WriteOnly));
        orphan.write("X");
        orphan.close();
        QCOMPARE(sh(buildPatchStatePrologue(tree, "R2", fps("A2", "B2"), {})), 0);
        QVERIFY(!QFile::exists(f.skipMark));
        QVERIFY(QDir(f.stateDir).entryList(QDir::Files).isEmpty());

        // 8. bd remora-bahe — the records all say applied and no INPUT changed, but the TREE
        //    moved: a git project off its post-apply HEAD must be re-synced, and only it. This is
        //    the exact shape that shipped a duplicate iHD_drv_video into kati: the container-only
        //    project (no input fingerprint of its own) reset to the bare pin while the incremental
        //    pass concluded "no project was re-synced, so none needs re-patching".
        const QString ccProj = QStringLiteral("device/gpu-prebuilts");
        const QString ccDir = tree + QLatin1Char('/') + ccProj;
        QVERIFY(QDir().mkpath(ccDir));
        QVERIFY(QDir().mkpath(tree + QStringLiteral("/.repo/projects/") + ccProj
                              + QStringLiteral(".git")));
        {   // ...and into project.list, since that is what decides manifest membership now
            QFile pl(tree + QStringLiteral("/.repo/project.list"));
            QVERIFY(pl.open(QIODevice::WriteOnly | QIODevice::Append | QIODevice::Text));
            pl.write(ccProj.toUtf8() + "\n");
        }
        const auto gitq = [&](const QStringList &args) {
            QProcess p;
            p.setWorkingDirectory(ccDir);
            p.start(QStringLiteral("git"), args);
            if (!p.waitForFinished(15000)) return -1;
            return p.exitStatus() == QProcess::NormalExit ? p.exitCode() : -1;
        };
        const auto commitAll = [&](const char *msg) {
            QFile w(ccDir + QStringLiteral("/Android.mk"));
            QVERIFY(w.open(QIODevice::WriteOnly));
            w.write(msg);
            w.close();
            QCOMPARE(gitq({"add", "-A"}), 0);
            QCOMPARE(gitq({"-c", "user.email=t@local", "-c", "user.name=t", "commit", "-qm",
                           QString::fromLatin1(msg)}), 0);
        };
        QCOMPARE(gitq({"init", "-q"}), 0);
        commitAll("post-apply state");
        QCOMPARE(pass("R2", "A2", "B2", {ccProj}), 0);  // records the container project's HEAD
        QString stampKey = ccProj;
        stampKey.replace(QLatin1Char('/'), QLatin1Char('_'));
        QFile contentStamp(f.stateDir + QStringLiteral("/cp-") + stampKey);
        const QByteArray stampContents = QByteArray(64, 'a') + "  Android.mk\n";
        QVERIFY(contentStamp.open(QIODevice::WriteOnly | QIODevice::NewOnly));
        QCOMPARE(contentStamp.write(stampContents), qint64(stampContents.size()));
        QVERIFY(contentStamp.flush());
        contentStamp.close();
        // unchanged tree → the fast path still holds with the container project watched
        QCOMPARE(sh(buildPatchStatePrologue(tree, "R2", fps("A2", "B2"), {ccProj})), 0);
        QVERIFY(contentStamp.exists());
        QVERIFY(contentStamp.open(QIODevice::ReadOnly));
        QCOMPARE(contentStamp.readAll(), stampContents);
        contentStamp.close();
        QVERIFY(QFile::exists(f.skipMark));
        QVERIFY(lines(f.syncList).isEmpty());
        // the tree drifts behind the bookkeeping's back (here a new commit; the measured case was
        // a reset to the pin — any HEAD move means the recorded state is gone)
        commitAll("drift");
        QCOMPARE(sh(buildPatchStatePrologue(tree, "R2", fps("A2", "B2"), {ccProj})), 0);
        QVERIFY(QFile::exists(f.skipMark));  // still incremental: Soong keeps the other ~1200
        QCOMPARE(lines(f.syncList), QStringList{ccProj});  // ...but the drifted project re-syncs
    }

    void patchStateShellInvalidatesSharedProject_data() {
        QTest::addColumn<bool>("moveHead");
        QTest::newRow("container-record-stale") << false;
        QTest::newRow("both-records-stale") << true;
    }

    void patchStateShellInvalidatesSharedProject() {
        SKIP_ON_WINDOWS("runs the generated prologue and epilogue through sh and git");
        QFETCH(bool, moveHead);

        QTemporaryDir tmp;
        QVERIFY(tmp.isValid());
        const QString tree = tmp.path();
        const PatchStateFiles f = patchStateFiles(tree);
        const QString shared = QStringLiteral("frameworks/base");
        const QString warm = QStringLiteral("frameworks/base-extra");
        const QString sharedDir = tmp.filePath(shared);
        const QString sharedMark = f.markDir + QStringLiteral("/frameworks-base");
        const QString warmMark = f.markDir + QStringLiteral("/frameworks-base-extra");
        const QString sourceFp = f.stateDir + QStringLiteral("/frameworks-base");
        const QString sourceHead = f.stateDir + QStringLiteral("/h-frameworks-base");
        const QString containerHead = f.stateDir + QStringLiteral("/h-cp-frameworks_base");
        const auto read = [](const QString &path) {
            QFile file(path);
            return file.open(QIODevice::ReadOnly) ? file.readAll() : QByteArray();
        };
        const auto run = [](const QString &dir, const QString &program, const QStringList &args) {
            QProcess p;
            p.setWorkingDirectory(dir);
            p.start(program, args);
            if (!p.waitForFinished(30000)) return -1;
            return p.exitStatus() == QProcess::NormalExit ? p.exitCode() : -1;
        };
        const auto commit = [&](const QString &dir, const QString &message) {
            return run(dir, QStringLiteral("git"),
                       {"-c", "user.name=Fixture", "-c", "user.email=fixture@example.invalid",
                        "-c", "commit.gpgsign=false", "commit", "--allow-empty", "-m", message});
        };
        for (const QString &project : {shared, warm}) {
            const QString dir = tmp.filePath(project);
            QVERIFY(QDir().mkpath(dir));
            QCOMPARE(run(dir, QStringLiteral("git"), {"init", "-q"}), 0);
            QCOMPARE(commit(dir, QStringLiteral("Applied patches")), 0);
        }
        QVERIFY(QDir().mkpath(tmp.filePath(QStringLiteral(".repo"))));
        {
            QFile projects(tmp.filePath(QStringLiteral(".repo/project.list")));
            QVERIFY(projects.open(QIODevice::WriteOnly | QIODevice::NewOnly));
            const QByteArray list = shared.toUtf8() + '\n' + warm.toUtf8() + '\n';
            QCOMPARE(projects.write(list), qint64(list.size()));
            QVERIFY(projects.flush());
        }

        const QString repoFp = QStringLiteral("R1");
        const QMap<QString, QString> fingerprints{{shared, "A"}, {warm, "B"}};
        const QString prologue = buildPatchStatePrologue(tree, repoFp, fingerprints, {shared});
        const auto sh = [&](const QString &script) {
            return run(tree, QStringLiteral("sh"), {"-c", script});
        };
        QCOMPARE(sh(prologue + QStringLiteral(" && ") + buildPatchStateEpilogue(tree, repoFp)), 0);
        QCOMPARE(read(sourceFp), QByteArray("A"));
        const QByteArray recordedHead = read(sourceHead);
        QVERIFY(!recordedHead.trimmed().isEmpty());
        QVERIFY(recordedHead.trimmed() != "no-git");
        QCOMPARE(read(containerHead), recordedHead);
        // Prove both source marks can be created before introducing any drift.
        QCOMPARE(sh(prologue), 0);
        QVERIFY(QFile::exists(f.skipMark));
        QVERIFY(QFile::exists(sharedMark));
        QVERIFY(QFile::exists(warmMark));
        QVERIFY(QFile::exists(f.syncList));
        QCOMPARE(QFileInfo(f.syncList).size(), qint64(0));

        if (moveHead) {
            // Both records now point at the parent of the shared project's HEAD.
            QCOMPARE(commit(sharedDir, QStringLiteral("Move shared HEAD")), 0);
        } else {
            QFile stale(containerHead);
            QVERIFY(stale.open(QIODevice::WriteOnly | QIODevice::Truncate));
            const QByteArray wrongHead(recordedHead.size(), '0');
            QVERIFY(wrongHead != recordedHead);
            QCOMPARE(stale.write(wrongHead), qint64(wrongHead.size()));
            QVERIFY(stale.flush());
        }
        QCOMPARE(read(sourceFp), QByteArray("A"));
        QCOMPARE(read(sourceHead), recordedHead);

        QCOMPARE(sh(prologue), 0);
        QVERIFY(QFile::exists(f.skipMark));
        QVERIFY(!QFile::exists(sharedMark));
        QVERIFY(!QFile::exists(sourceFp));
        QVERIFY(!QFile::exists(sourceHead));
        QVERIFY(!QFile::exists(containerHead));
        QVERIFY(QFile::exists(warmMark));
        QCOMPARE(read(f.syncList), shared.toUtf8() + '\n');
    }

    void repoSyncVerifierShell_data() {
        QTest::addColumn<bool>("targeted");
        QTest::addColumn<QByteArray>("scenario");
        for (const bool targeted : {false, true}) {
            for (const QByteArray &scenario : {QByteArray("match"), QByteArray("mismatch"),
                                              QByteArray("partial-head"), QByteArray("partial-manifest"),
                                              QByteArray("unset-manifest"), QByteArray("empty-manifest"),
                                              QByteArray("multiline-head")}) {
                const QByteArray row = (targeted ? "targeted-" : "all-") + scenario;
                QTest::newRow(row.constData()) << targeted << scenario;
            }
        }
    }

    void repoSyncVerifierShell() {
        SKIP_ON_WINDOWS("runs the generated verifier through /bin/sh");
        QFETCH(bool, targeted);
        QFETCH(QByteArray, scenario);

        QTemporaryDir tmp;
        QVERIFY(tmp.isValid());
        const QString bin = tmp.filePath(QStringLiteral("bin"));
        QVERIFY(QDir().mkdir(bin));
        const auto writeStub = [&bin](const QString &name, const QByteArray &script) {
            QFile file(QDir(bin).filePath(name));
            if (!file.open(QIODevice::WriteOnly | QIODevice::NewOnly)) return false;
            if (file.write(script) != script.size() || !file.flush()) return false;
            return file.setPermissions(QFileDevice::ReadOwner | QFileDevice::WriteOwner
                                       | QFileDevice::ExeOwner);
        };
        QVERIFY(writeStub(QStringLiteral("repo"), R"SH(#!/bin/sh
[ "$1" = forall ] || exit 2
shift
projects=
while [ "$#" -gt 0 ] && [ "$1" != -e ]; do
    case "$1" in
        system/core|frameworks/base) projects="${projects:+$projects }$1" ;;
        *) exit 2 ;;
    esac
    shift
done
[ "$#" -eq 4 ] && [ "$1" = -e ] && [ "$2" = -j8 ] && [ "$3" = -c ] || exit 2
[ "$projects" = "$VERIFY_PROJECTS" ] || exit 2
for project in ${projects:-system/core frameworks/base}; do
    export REPO_PATH="$project" REPO_LREV=manifest-pin
    if [ "$project" = frameworks/base ]; then
        case "$VERIFY_SCENARIO" in
            unset-manifest) unset REPO_LREV ;;
            empty-manifest) REPO_LREV= ;;
        esac
    fi
    /bin/sh -e -c "$4" || exit "$?"
done
)SH"));
        QVERIFY(writeStub(QStringLiteral("git"), R"SH(#!/bin/sh
[ "$#" -eq 2 ] && [ "$1" = rev-parse ] || exit 2
case "$2" in
    HEAD)
        if [ "$REPO_PATH" = frameworks/base ]; then
            case "$VERIFY_SCENARIO" in
                mismatch) printf '%s\n' abc1234; exit 0 ;;
                multiline-head) printf '%s\n' abc123 extra; exit 0 ;;
                partial-head) printf '%s' abc123; exit 1 ;;
            esac
        fi
        ;;
    manifest-pin)
        if [ "$REPO_PATH" = frameworks/base ] && [ "$VERIFY_SCENARIO" = partial-manifest ]; then
            printf '%s' abc123
            exit 1
        fi
        ;;
    *) exit 1 ;;
esac
printf '%s\n' abc123
)SH"));

        const QString projects = targeted ? QStringLiteral("frameworks/base") : QString();
        QProcessEnvironment env = QProcessEnvironment::systemEnvironment();
        env.insert(QStringLiteral("PATH"), bin + QLatin1Char(':') + env.value(QStringLiteral("PATH")));
        env.insert(QStringLiteral("VERIFY_SCENARIO"), QString::fromLatin1(scenario));
        env.insert(QStringLiteral("VERIFY_PROJECTS"), projects);
        QProcess shell;
        shell.setWorkingDirectory(tmp.path());
        shell.setProcessEnvironment(env);
        shell.setProcessChannelMode(QProcess::MergedChannels);
        shell.start(QStringLiteral("/bin/sh"),
                    {QStringLiteral("-c"), repoSyncVerifyCommand(projects)
                                               + QStringLiteral(" && echo CONTINUED")});
        QVERIFY2(shell.waitForFinished(30000), qPrintable(shell.errorString()));
        QCOMPARE(shell.exitStatus(), QProcess::NormalExit);
        const QByteArray output = shell.readAll();
        if (scenario == "match") {
            QVERIFY2(shell.exitCode() == 0, output.constData());
            QVERIFY(output.split('\n').contains("CONTINUED"));
        } else {
            QVERIFY2(shell.exitCode() != 0, output.constData());
            QVERIFY2(output.contains("sync verify: frameworks/base "), output.constData());
            QVERIFY2(!output.contains("CONTINUED"), output.constData());
        }
    }

    void patchStateEpilogueCleanup_data() {
        QTest::addColumn<QString>("obstruction");
        QTest::addColumn<bool>("createMarkers");
        QTest::newRow("ordinary-cleanup") << QString() << true;
        QTest::newRow("missing-markers") << QString() << false;
        QTest::newRow("symlink-marker") << QStringLiteral("symlink-marker") << true;
        QTest::newRow("sync-list-directory") << QStringLiteral("sync-list") << true;
        QTest::newRow("project-mark-directory") << QStringLiteral("project-mark") << true;
    }

    void patchStateEpilogueCleanup() {
        SKIP_ON_WINDOWS("runs the generated epilogue through sh");
        QFETCH(QString, obstruction);
        QFETCH(bool, createMarkers);
        QTemporaryDir tmp;
        QVERIFY(tmp.isValid());
        const QString tree = tmp.path();
        const PatchStateFiles f = patchStateFiles(tree);
        QVERIFY(QDir().mkdir(f.markDir));
        const QString mark = f.markDir + QStringLiteral("/project");
        QString blockedPath;
        if (obstruction == QStringLiteral("sync-list")) blockedPath = f.syncList;
        if (obstruction == QStringLiteral("project-mark")) blockedPath = mark;
        const QString linkTarget = tree + QStringLiteral("/link-target");
        const bool linkMarker = obstruction == QStringLiteral("symlink-marker");
        if (linkMarker) QVERIFY(QDir().mkdir(linkTarget));
        if (createMarkers) {
            for (const QString &path : {f.skipMark, f.syncList, mark}) {
                if (path == blockedPath) {
                    QVERIFY(QDir().mkdir(path));
                } else if (linkMarker && path == mark) {
                    QVERIFY(QFile::link(linkTarget, path));
                } else {
                    QFile marker(path);
                    QVERIFY(marker.open(QIODevice::WriteOnly));
                }
            }
        }

        QProcess shell;
        shell.start(QStringLiteral("sh"), {QStringLiteral("-c"),
                    QStringLiteral("RP_E=; RP_C=; ") + buildPatchStateEpilogue(tree, "FP")
                    + QStringLiteral(" && echo CONTINUED")});
        QVERIFY(shell.waitForFinished(30000));
        QCOMPARE(shell.exitStatus(), QProcess::NormalExit);
        const QByteArray output = shell.readAllStandardOutput();
        if (blockedPath.isEmpty()) {
            QCOMPARE(shell.exitCode(), 0);
            QCOMPARE(output, QByteArray("patch state recorded\nCONTINUED\n"));
            QVERIFY(!QFile::exists(f.skipMark));
            QVERIFY(!QFile::exists(f.syncList));
            QVERIFY(!QFile::exists(mark));
            if (linkMarker) QVERIFY(QFileInfo(linkTarget).isDir());
        } else {
            QVERIFY(shell.exitCode() != 0);
            QVERIFY(!output.contains("patch state recorded"));
            QVERIFY(!output.contains("CONTINUED"));
            QVERIFY(QFileInfo(blockedPath).isDir());
        }
    }

    // The targeted sync and the container-compat pass must both be inert on the paths where they do
    // not belong: no `repo sync` when the global bring-up already ran, and no container pass over
    // projects that still carry theirs.
    void targetedSyncAndContainerPatchesFollowTheSkipMark() {
        const PatchStateFiles f = patchStateFiles(QStringLiteral("/src/tree"));
        // Every one of these is joined into the build chain with " && ", so each has to be a SINGLE
        // compound command. A bare top-level ';' splits the chain and lets the build run on after a
        // failed step — which the first cut of the global version of this did.
        const QString pro = buildPatchStatePrologue(QStringLiteral("/src/tree"), "FP",
                                                    {{QStringLiteral("frameworks/base"), "a"}},
                                                    {QStringLiteral("system/core")});
        QVERIFY(pro.startsWith(QStringLiteral("{ ")) && pro.endsWith(QStringLiteral("; }")));
        const QString epi = buildPatchStateEpilogue(QStringLiteral("/src/tree"), "FP");
        QVERIFY(epi.startsWith(QStringLiteral("{ ")) && epi.endsWith(QStringLiteral("; }")));
        // ...and the bookkeeping all lives at the tree ROOT, outside every repo project, so a sync
        // of any project cannot wipe the record that says what that project holds.
        for (const QString &p : {f.repoState, f.stateDir, f.skipMark, f.markDir, f.syncList})
            QCOMPARE(p.mid(QStringLiteral("/src/tree/").size()).contains(QLatin1Char('/')), false);
        const QString sync = buildTargetedSyncCommand(QStringLiteral("/src/tree"));
        // only when the global sync was skipped AND something actually needs it
        QVERIFY(sync.startsWith(QStringLiteral("if [ -f %1 ] && [ -s %2 ]; then")
                                    .arg(f.skipMark, f.syncList)));
        QVERIFY(sync.contains("repo sync -c -j8 --fail-fast --force-sync --verbose $(cat "));
        QVERIFY(sync.contains("cd /src/tree &&"));  // the bring-up that cds into the tree did not run
        QVERIFY(sync.endsWith(QStringLiteral("; fi")));  // one compound: && -join safe
        // bd remora-4ei.81: repo's exit code lied ("Checking out local projects failed", exit 0),
        // so the sync is followed by a HEAD-vs-manifest verify — restricted to the synced projects
        // — and it must sit BEFORE the lfs pull, whose `|| true` is the one legitimate swallow.
        const QString verify = repoSyncVerifyCommand(QStringLiteral("$(cat %1)").arg(f.syncList));
        QVERIFY(sync.contains(verify));
        QVERIFY(sync.indexOf(verify) < sync.indexOf(QStringLiteral("git lfs pull")));
        QVERIFY(verify.contains(QStringLiteral("-e")));  // one bad project fails the whole forall
        QVERIFY(verify.contains(QStringLiteral("exit 1")));
        QVERIFY(verify.contains(QStringLiteral("$REPO_LREV")));  // judged against the manifest
        QVERIFY(!verify.contains(QLatin1Char('%')));  // safe inside callers' .arg templates

        const QString cc = buildContainerPatchCommand(QStringLiteral("/src/tree"),
                                                      QStringLiteral("/sb"), 17);
        QVERIFY(cc.contains("/sb/container-patches/android-17.0.0"));
        QVERIFY(!cc.contains("android-16"));  // version sets never cross over
        QVERIFY(cc.contains(QStringLiteral("if [ -s %1 ]; then").arg(f.syncList)));
        QVERIFY(cc.contains(QStringLiteral("$(cat %1)").arg(f.syncList)));  // restricted form
        QVERIFY(cc.endsWith(QStringLiteral("; fi")));
        QCOMPARE(buildContainerPatchCommand("/src/tree", "/sb", 16)
                     .contains("/sb/container-patches/android-16.0.0_r2"), true);
    }

    void optInBootArgs() {
        ResolvedConfig c = bareCfg();
        c.fps = 60;
        c.useOverlayfs = true;
        c.dataBaseDir = "/home/user/.remora-data-base";
        c.roOverrides = QStringList{"secure=0"};
        c.dns = QStringList{"192.168.0.4"};
        const QStringList argv = buildDockerRunArgv(c);
        QVERIFY(argv.contains("androidboot.remora_fps=60"));
        QVERIFY(argv.contains("androidboot.use_remora_overlayfs=1"));
        QVERIFY(argv.contains("androidboot.ro.secure=0"));
        QVERIFY(argv.contains("androidboot.remora_net_ndns=1"));
        QVERIFY(argv.contains("androidboot.remora_net_dns1=192.168.0.4"));
    }

    // 60 is also the resolver's default, so a builder that hardcoded it or wrote the token twice
    // would pass the cases above: a non-default rate must come through once, and unset, not at all.
    void bootArgFpsCarriesResolvedValue() {
        ResolvedConfig c = bareCfg();
        c.fps = 90;
        const QStringList argv = buildDockerRunArgv(c);
        QCOMPARE(argv.count(QStringLiteral("androidboot.remora_fps=90")), qsizetype(1));
        QVERIFY(!argv.contains(QStringLiteral("androidboot.remora_fps=60")));

        const QStringList unset = buildDockerRunArgv(bareCfg());
        for (const QString &tok : unset)
            QVERIFY2(!tok.startsWith(QStringLiteral("androidboot.remora_fps=")), qPrintable(tok));
    }

    // The proxy boot args ipconfigstore reads (ro.boot.remora_net_proxy_*): host and port are
    // emitted only under a type, and each only when set. The whole remora_net_proxy_ family is
    // compared, so a token added, dropped, renamed or reordered fails here (bd remora-toe1).
    void proxyBootArgs_data() {
        QTest::addColumn<std::optional<QString>>("type");
        QTest::addColumn<std::optional<QString>>("host");
        QTest::addColumn<std::optional<int>>("port");
        QTest::addColumn<QStringList>("expected");
        const QString t = QStringLiteral("androidboot.remora_net_proxy_type=");
        const QString h = QStringLiteral("androidboot.remora_net_proxy_host=");
        const QString p = QStringLiteral("androidboot.remora_net_proxy_port=");
        QTest::newRow("static with host and port")
            << std::optional<QString>(QStringLiteral("static"))
            << std::optional<QString>(QStringLiteral("proxy.example")) << std::optional<int>(3128)
            << QStringList{t + "static", h + "proxy.example", p + "3128"};
        QTest::newRow("static without host")
            << std::optional<QString>(QStringLiteral("static")) << std::optional<QString>()
            << std::optional<int>(3128) << QStringList{t + "static", p + "3128"};
        QTest::newRow("none alone")
            << std::optional<QString>(QStringLiteral("none")) << std::optional<QString>()
            << std::optional<int>() << QStringList{t + "none"};
        QTest::newRow("no type, host and port set")
            << std::optional<QString>() << std::optional<QString>(QStringLiteral("proxy.example"))
            << std::optional<int>(3128) << QStringList{};
    }

    void proxyBootArgs() {
        QFETCH(std::optional<QString>, type);
        QFETCH(std::optional<QString>, host);
        QFETCH(std::optional<int>, port);
        QFETCH(QStringList, expected);
        ResolvedConfig c = bareCfg();
        c.proxyType = type;
        c.proxyHost = host;
        c.proxyPort = port;
        const QStringList boot = buildBootArgs(c);
        QStringList proxy;
        for (const QString &arg : boot)
            if (arg.contains(QStringLiteral("remora_net_proxy_")))
                proxy << arg;
        QCOMPARE(proxy, expected);
        // …and they reach the container exactly as built: the docker argv's tail is buildBootArgs.
        const QStringList argv = buildDockerRunArgv(c);
        for (const QString &arg : expected)
            QVERIFY2(argv.contains(arg), qPrintable(arg));
    }

    // ── bd remora-4u4.2: per-profile identity, pinned at creation ──

    void profileSlugging() {
        QCOMPARE(profileSlug(QStringLiteral("Android 17")), QStringLiteral("android-17"));
        QCOMPARE(profileSlug(QStringLiteral("  My Phone!!  ")), QStringLiteral("my-phone"));
        QCOMPARE(profileSlug(QStringLiteral("a//b__c")), QStringLiteral("a-b-c"));
        // never empty, or the caller builds "~/.remora-" and two such profiles collide
        QCOMPARE(profileSlug(QStringLiteral("!!!")), QStringLiteral("profile"));
        QCOMPARE(profileSlug(QString()), QStringLiteral("profile"));
    }

    void instanceIdentityIsPerProfileAndPortsDoNotCollide() {
        // first profile on a fresh install keeps the historical 5555 — single-instance unchanged
        const InstanceIdentity a =
            allocateInstanceIdentity(QStringLiteral("Android 17"), QStringLiteral("/home/user"), {});
        QCOMPARE(a.containerName, QStringLiteral("remora-android-17"));
        // named for the profile, nothing else — the folder on disk has to be recognisable
        QCOMPARE(a.dataDir, QStringLiteral("/home/user/.remora-android-17"));
        QCOMPARE(a.hostAdbPort, 5555);
        // second profile gets its own everything — this is the whole bead
        const InstanceIdentity b = allocateInstanceIdentity(
            QStringLiteral("Android 16"), QStringLiteral("/home/user"), {5555});
        QCOMPARE(b.containerName, QStringLiteral("remora-android-16"));
        QCOMPARE(b.dataDir, QStringLiteral("/home/user/.remora-android-16"));
        QCOMPARE(b.hostAdbPort, 5556);
        QVERIFY(a.containerName != b.containerName);
        QVERIFY(a.dataDir != b.dataDir);
        QVERIFY(a.hostAdbPort != b.hostAdbPort);
        // holes are filled rather than skipped past, so ports stay dense and predictable
        QCOMPARE(allocateInstanceIdentity(QStringLiteral("x"), QStringLiteral("/h"), {5555, 5557})
                     .hostAdbPort,
                 5556);
    }

    // The resolver's per-backend defaults must NOT move. An existing profile that pins nothing
    // already resolves to them, and repointing its dataDir would hand a live instance an empty
    // /data. Creation-time pinning is what makes new profiles distinct; the fallbacks stay put.
    // RENAMED (bd remora-28ix.4 step 4), and the test name is now a promise about SHAPE
    // rather than about strings. These per-backend fallbacks were deliberately left on the
    // pre-rename spelling long after the identity flip, because they decide where an UNPINNED
    // profile's /data lives and moving them relocates it. Two things closed that: every profile
    // created since the flip gets remora-<slug> from allocateInstanceIdentity, so only a profile
    // that never pinned a name reaches these; and the adoption shim that used to carry such a
    // container across is gone, so nothing was preserving them anyway.
    // CONSEQUENCE, stated rather than discovered: an unpinned profile deployed before this looks
    // for a new, empty data dir and comes up as a fresh device. Its old one is untouched on disk;
    // pinning data_dir to it in remorarc restores the instance exactly.
    void resolverBackendDefaultsAreRemoraNamed() {
        RemoraConfig rc;
        QCOMPARE(resolve(rc, Backend::Remote).containerName, QStringLiteral("remora-remote"));
        // and every resolved default carries the Remora identity, nothing else
        static const QRegularExpression remoraLeaf(QStringLiteral("/\\.?remora-[^/]+$"));
        for (Backend b : {Backend::Bare, Backend::Remote}) {
            const ResolvedConfig r = resolve(rc, b);
            QVERIFY2(r.containerName.startsWith(QLatin1String("remora-")),
                     qPrintable(r.containerName));
            QVERIFY2(remoraLeaf.match(r.dataDir).hasMatch(), qPrintable(r.dataDir));
            QVERIFY2(remoraLeaf.match(r.dataBaseDir).hasMatch(), qPrintable(r.dataBaseDir));
            for (const QString &id : {r.containerName, r.dataDir, r.dataBaseDir})
                for (const QString &name : forbiddenNames())
                    QVERIFY2(!id.contains(name, Qt::CaseInsensitive), qPrintable(id));
        }
    }

    // The remote arm's baked defaults, each one pinned: changing any of them silently moves an
    // unpinned remote profile's /data or resizes its guest. A local docker that is not the guest,
    // so a blank ssh_host is this machine and the target is localhost.
    void remoteBackendDefaultsArePinned() {
        const ScopedLocalDockerIsGuest daemon(false);
        const ResolvedConfig r = resolve(RemoraConfig{}, Backend::Remote);
        QCOMPARE(r.containerName, QStringLiteral("remora-remote"));
        QCOMPARE(r.dataDir, QStringLiteral("~/remora-data"));
        QCOMPARE(r.dataBaseDir, QStringLiteral("~/remora-data-base"));
        QCOMPARE(r.dataSyncDir, QString());
        QVERIFY(!r.rezmodsDir.has_value());
        QCOMPARE(r.gpuMode, GpuMode::Guest);
        QCOMPARE(r.networkMode, QStringLiteral("bridge"));
        QCOMPARE(r.hostAdbPort, 5555);
        QCOMPARE(r.containerAdbPort, 5556);
        // empty, not loopback: docker publishes on every interface
        QCOMPARE(r.adbBindAddress, QString());
        QCOMPARE(r.guestAccel, QStringLiteral("auto"));
        QCOMPARE(r.guestMemoryMb, 6144);
        QCOMPARE(r.guestCpus, 0);
        QCOMPARE(r.sshHost.value_or(QStringLiteral("unset")), QString());
        QCOMPARE(r.target, QStringLiteral("localhost:5555"));
    }

    // A padded ssh_host is trimmed once, and the adb target is the host part after the user.
    void remoteBackendTrimsSshHostIntoTarget() {
        const ScopedLocalDockerIsGuest daemon(false);
        RemoraConfig rc;
        rc.backend.sshHost = QStringLiteral(" me@nas ");
        const ResolvedConfig r = resolve(rc, Backend::Remote);
        QCOMPARE(r.sshHost.value_or(QString()), QStringLiteral("me@nas"));
        QCOMPARE(r.target, QStringLiteral("nas:5555"));
        // the rest of the remote defaults do not depend on the host being named
        QCOMPARE(r.dataDir, QStringLiteral("~/remora-data"));
        QCOMPARE(r.adbBindAddress, QString());
        QCOMPARE(r.containerAdbPort, 5556);
    }

    // …bare's own, which an unpinned local profile has had all along.
    void bareBackendDefaultsAreRemoraNamed() {
        SKIP_ON_WINDOWS("bare's defaults, and Windows has no bare");
        RemoraConfig rc;
        QCOMPARE(resolve(rc, Backend::Bare).containerName, QStringLiteral("remora-bm"));
        QVERIFY(resolve(rc, Backend::Bare).dataDir.endsWith(QStringLiteral("/.remora-bm-data")));
        QCOMPARE(resolve(rc, Backend::Bare).hostAdbPort, 5555);
        QVERIFY(resolve(rc, Backend::Bare).dataBaseDir.endsWith("/.remora-data-base"));
    }

    // bd remora-4u4.9 — a CAPTURING profile gets its own venus socket dir, hence its own render
    // server. Frame capture is fixed at server start, so a host_encode profile needs a server to
    // itself by definition; deriving the path from the container name makes two impossible to
    // collide without probing anything.
    void hostEncodeProfilesGetTheirOwnVenusSocketDir() {
        SKIP_ON_WINDOWS("venus and host encode are bare only, and Windows has no bare");
        RemoraConfig rc;
        rc.gpu.mode = GpuMode::Host;
        rc.gpu.venus = true;
        rc.mirror.hostEncode = true;
        rc.backend.containerName = QStringLiteral("remora-alpha");
        const ResolvedConfig a = resolve(rc, Backend::Bare);
        QVERIFY(a.hostEncode);
        QVERIFY(a.venusSocketDir.has_value());
        QVERIFY(a.venusSocketDir->endsWith(QStringLiteral("/venus-remora-alpha")));

        rc.backend.containerName = QStringLiteral("remora-beta");
        const ResolvedConfig b = resolve(rc, Backend::Bare);
        QVERIFY(b.venusSocketDir.has_value());
        QVERIFY(*a.venusSocketDir != *b.venusSocketDir);  // two capturing profiles cannot collide
    }

    // …and a RENDER-ONLY profile keeps the shared default. That is where sharing is real
    // (--multi-clients) and a second server would cost GPU memory for nothing.
    void renderOnlyProfilesShareTheDefaultVenusSocketDir() {
        SKIP_ON_WINDOWS("venus and host encode are bare only, and Windows has no bare");
        RemoraConfig rc;
        rc.gpu.mode = GpuMode::Host;
        rc.gpu.venus = true;
        rc.mirror.hostEncode = false;
        rc.backend.containerName = QStringLiteral("remora-alpha");
        const ResolvedConfig a = resolve(rc, Backend::Bare);
        QVERIFY(!a.hostEncode);
        QVERIFY(a.venusSocketDir.has_value());
        QVERIFY(a.venusSocketDir->endsWith(QStringLiteral("/remora/venus")));
        rc.backend.containerName = QStringLiteral("remora-beta");
        QCOMPARE(*resolve(rc, Backend::Bare).venusSocketDir, *a.venusSocketDir);  // shared
    }

    // An explicit venus_socket_dir still wins — the derivation is a DEFAULT, not an override.
    void explicitVenusSocketDirBeatsThePerProfileDefault() {
        SKIP_ON_WINDOWS("venus and host encode are bare only, and Windows has no bare");
        RemoraConfig rc;
        rc.gpu.mode = GpuMode::Host;
        rc.gpu.venus = true;
        rc.gpu.venusSocketDir = QStringLiteral("/run/my-venus");
        rc.mirror.hostEncode = true;
        rc.backend.containerName = QStringLiteral("remora-alpha");
        QCOMPARE(*resolve(rc, Backend::Bare).venusSocketDir, QStringLiteral("/run/my-venus"));
    }

    void overlayfsDataMounts() {
        // overlayfs on → the /data bind is REPLACED by the base+diff pair the image's init
        // overlays onto /data (lowerdir=/data-base, upper/work in /data-diff)
        ResolvedConfig c = bareCfg();
        c.useOverlayfs = true;
        c.dataBaseDir = "/home/user/.remora-data-base";
        const QStringList a = buildDockerRunArgv(c);
        QVERIFY(a.contains(QStringLiteral("/home/user/.remora-data-base:/data-base")));
        QVERIFY(a.contains(QStringLiteral("/home/user/.remora-bm-data:/data-diff")));
        QVERIFY(!a.contains(QStringLiteral("/home/user/.remora-bm-data:/data")));
        // shared folders can't survive the overlay mount covering /data — omitted, not emitted dead
        c.sharedFolders = {QStringLiteral("/srv/media")};
        QVERIFY(!buildDockerRunArgv(c)
                     .contains(QStringLiteral("/srv/media:/data/media/0/media")));
        // the ssh-docker-host branch takes the same pair
        ResolvedConfig v = macvlanCfg();
        v.useOverlayfs = true;
        v.dataBaseDir = "/home/user/remora-data-base";
        const QStringList av = buildDockerRunArgv(v);
        QVERIFY(av.contains(QStringLiteral("/home/user/remora-data-base:/data-base")));
        QVERIFY(av.contains(QStringLiteral("/home/user/remora-lineage-data:/data-diff")));
        // off → the proven plain-bind vector, and never a base mount
        QVERIFY(buildDockerRunArgv(bareCfg())
                    .contains(QStringLiteral("/home/user/.remora-bm-data:/data")));
        QVERIFY(!buildDockerRunArgv(bareCfg())
                     .join(QLatin1Char(' '))
                     .contains(QLatin1String(":/data-base")));
        // resolver defaults: a static per-backend base path every profile shares (bare's is
        // bareBackendDefaultsAreRemoraNamed's)
        RemoraConfig rc;
        QCOMPARE(resolve(rc, Backend::Remote).dataBaseDir, QStringLiteral("~/remora-data-base"));
    }

    // bd remora-4ei.36: shared_inputs passes through resolution untouched, on BOTH docker-argv
    // backends. Names, not nodes — event numbers churn across replugs, so the deploy and its
    // watcher resolve them against the docker host's live device list at run time.
    void sharedInputsPassThroughResolve() {
        RemoraConfig c;
        c.input.sharedInputs = QStringList{QStringLiteral("Keychron K8 Pro Keyboard"),
                                           QStringLiteral("SteelSeries Rival 3")};
        QCOMPARE(resolve(c, Backend::Bare).sharedInputs, c.input.sharedInputs);
        QCOMPARE(resolve(c, Backend::Remote).sharedInputs, c.input.sharedInputs);
        QVERIFY(resolve(RemoraConfig{}, Backend::Bare).sharedInputs.isEmpty());
    }

    // bd remora-4ei.34. The identity is what Gboard gates physical-keyboard mode on, so picking
    // the wrong one silently is worse than picking none.
    void kbdIdentitySelection() {
        // Designated initialisers: this struct has gained fields twice and positional init broke
        // silently-compiling tests both times.
        const KbdIdentity keychron{.name = "Keychron K8 Pro Keyboard", .phys = "04:42:1a:5d:4a:cd",
                                   .sysfs = "/devices/virtual/misc/uhid/0005:3434:0280.000D",
                                   .node = "event22", .alphabetic = true,
                                   .bus = 0x5, .vendor = 0x3434, .product = 0x280, .version = 0x129};
        const KbdIdentity logi{.name = "Logitech USB Receiver", .phys = "usb-0000:00:14.0-9.1/input0",
                               .sysfs = "/devices/pci0000:00/0000:00:14.0/usb1/1-9/input3",
                               .node = "event3", .alphabetic = true,
                               .bus = 0x3, .vendor = 0x46d, .product = 0xc548, .version = 0x111};
        const QList<KbdIdentity> ks{keychron, logi};

        // auto = first real keyboard
        QCOMPARE(selectKbdIdentity(ks, std::nullopt)->name, keychron.name);
        QCOMPARE(selectKbdIdentity(ks, QStringLiteral(""))->name, keychron.name);
        // explicit exact name, and a case-insensitive substring for convenience
        QCOMPARE(selectKbdIdentity(ks, QStringLiteral("Logitech USB Receiver"))->name, logi.name);
        QCOMPARE(selectKbdIdentity(ks, QStringLiteral("keychron"))->name, keychron.name);
        // opting out must NOT fall through to auto
        QVERIFY(!selectKbdIdentity(ks, QStringLiteral("none")).has_value());
        QVERIFY(!selectKbdIdentity(ks, QStringLiteral("NONE")).has_value());
        // a named keyboard that is absent (e.g. a BT keyboard switched off) returns nothing rather
        // than quietly impersonating a different one
        QVERIFY(!selectKbdIdentity(ks, QStringLiteral("Das Keyboard")).has_value());
        QVERIFY(!selectKbdIdentity({}, std::nullopt).has_value());
    }

    // Sunshine's passthrough and our own persist-kbd are uinput devices that look like keyboards.
    // Auto-picking one would make the guest impersonate a device that is itself an impersonation.
    void kbdIdentitySkipsSyntheticDevicesOnAuto() {
        const KbdIdentity sunshine{.name = "Keyboard passthrough",
                                   .sysfs = "/devices/virtual/input/input25", .node = "event25",
                                   .alphabetic = true, .bus = 0x3, .vendor = 0xbeef,
                                   .product = 0xdead, .version = 0x111};
        const KbdIdentity real{.name = "Keychron K8 Pro Keyboard", .phys = "04:42:1a:5d:4a:cd",
                               .sysfs = "/devices/virtual/misc/uhid/x", .node = "event22",
                               .alphabetic = true, .bus = 0x5, .vendor = 0x3434,
                               .product = 0x280, .version = 0x129};
        // synthetic listed FIRST — source order must not decide it
        QCOMPARE(selectKbdIdentity({sunshine, real}, std::nullopt)->name, real.name);
        // nothing but synthetic devices: decline rather than self-impersonate
        QVERIFY(!selectKbdIdentity({sunshine}, std::nullopt).has_value());
        // an explicit name can still reach one, if that is genuinely what the operator wants
        QCOMPARE(selectKbdIdentity({sunshine, real}, QStringLiteral("passthrough"))->name,
                 sunshine.name);
    }

    void kbdIdentityEnvIsHexAndComplete() {
        const KbdIdentity k{.name = "Keychron K8 Pro Keyboard", .phys = "04:42:1a:5d:4a:cd",
                            .sysfs = "/devices/virtual/misc/uhid/x", .node = "event22",
                            .alphabetic = true, .bus = 0x5, .vendor = 0x3434,
                            .product = 0x280, .version = 0x129};
        QCOMPARE(kbdIdentityEnv(k),
                 (QStringList{"REMORA_KBD_NAME=Keychron K8 Pro Keyboard",
                              "REMORA_KBD_BUS=0x0005",
                              "REMORA_KBD_VENDOR=0x3434",
                              "REMORA_KBD_PRODUCT=0x0280",
                              "REMORA_KBD_VERSION=0x0129",
                              "REMORA_KBD_PHYS=04:42:1a:5d:4a:cd"}));
    }

    // bd remora-4ei.38. PIP is a SECOND mirror beside the main one, so the two things that make it
    // work at all are a distinct window class and staying off the hardware encoder.
    void pipMirrorArgvIsADistinctSecondMirror() {
        RemoraConfig cfg;
        cfg.mirror.windowWidth = 1880;   // main-mirror geometry that PIP must NOT inherit
        cfg.mirror.windowHeight = 996;
        const ResolvedConfig rc = resolve(cfg, Backend::Remote);
        const auto [env, a] = buildPipMirrorArgv(rc, QStringLiteral("dev:5555"));

        // The unique window class: without it both windows share the binary's class and no KWin
        // or Krohnkite rule can tell them apart. A flag now — the client sets Wayland app_id and
        // X11 WM_CLASS from it.
        QVERIFY(a.contains(QStringLiteral("--app-id=remora-pip")));
        QVERIFY(env.isEmpty());

        // The rate/size caps are what keep a second session cheap — a 480x270 window needs neither
        // the mirror's 60M nor its full panel resolution.
        QVERIFY(a.contains(QStringLiteral("--video-bit-rate=6M")));
        QVERIFY(a.contains(QStringLiteral("--max-size=960")));
        QVERIFY(!a.contains(QStringLiteral("--video-bit-rate=60M")));

        // PIP geometry wins; the main window's does not leak in.
        QVERIFY(a.contains(QStringLiteral("--window-width=480")));
        QVERIFY(a.contains(QStringLiteral("--window-height=270")));
        QVERIFY(!a.contains(QStringLiteral("--window-width=1880")));
        QVERIFY(a.contains(QStringLiteral("--always-on-top")));

        // Silent by construction: the client has no audio path at all.
        for (const QString &t : a) QVERIFY(!t.contains(QLatin1String("audio")));

        // No instance ⇒ the bare title.
        QVERIFY(a.contains(QStringLiteral("--window-title=Remora PIP")));
    }

    // `video_bit_rate=` with nothing after it loads as an engaged, empty string. Passed on, it
    // became `--video-bit-rate=`, which the client reads as a rate of 0 (bd remora-oaf6).
    void blankVideoBitRateFallsBackToDefault() {
        const QStringList blanks{QString(), QStringLiteral(""), QStringLiteral("  "),
                                 QStringLiteral("\t"), QStringLiteral("\n")};
        for (const Backend backend : {Backend::Bare, Backend::Remote}) {
            for (const QString &blank : blanks) {
                RemoraConfig cfg;
                cfg.mirror.videoBitRate = blank;
                const ResolvedConfig rc = resolve(cfg, backend);
                QCOMPARE(rc.videoBitRate, QStringLiteral("30M"));
                const QStringList a = buildMirrorArgv(rc, QStringLiteral("dev:5555")).second;
                QVERIFY(a.contains(QStringLiteral("--video-bit-rate=30M")));
                QVERIFY(!a.contains(QStringLiteral("--video-bit-rate=")));
            }

            // Anything that is not blank is the profile's own choice, passed on exactly as written.
            for (const QString &pinned : {QStringLiteral("8M"), QStringLiteral(" 8M ")}) {
                RemoraConfig cfg;
                cfg.mirror.videoBitRate = pinned;
                const ResolvedConfig rc = resolve(cfg, backend);
                QCOMPARE(rc.videoBitRate, pinned);
                QVERIFY(buildMirrorArgv(rc, QStringLiteral("dev:5555"))
                            .second.contains(QStringLiteral("--video-bit-rate=%1").arg(pinned)));
            }
        }
    }

    // The setting is free text, and the client refuses a rate it cannot read, so one that is no rate
    // resolves to the default instead of stopping the mirror (bd remora-kb6c).
    void unreadableVideoBitRateFallsBackToDefault() {
        const QStringList unreadable{
            QStringLiteral("30Mbps"), QStringLiteral("30 Mbit"), QStringLiteral("2,5M"),
            QStringLiteral("fast"),   QStringLiteral("0"),       QStringLiteral("-5M"),
            QStringLiteral("nan"),    QStringLiteral("inf"),     QStringLiteral("3000M"),
            QStringLiteral("0.0001K"), QStringLiteral("8M\n9M")};
        for (const Backend backend : {Backend::Bare, Backend::Remote}) {
            for (const QString &text : unreadable) {
                RemoraConfig cfg;
                cfg.mirror.videoBitRate = text;
                const ResolvedConfig rc = resolve(cfg, backend);
                QCOMPARE(rc.videoBitRate, QStringLiteral("30M"));
                const QStringList a = buildMirrorArgv(rc, QStringLiteral("dev:5555")).second;
                QCOMPARE(a.filter(QStringLiteral("--video-bit-rate")),
                         (QStringList{QStringLiteral("--video-bit-rate=30M")}));
            }

            // A rate the client can read is passed on exactly as written, not rewritten.
            for (const QString &pinned :
                 {QStringLiteral("8M"), QStringLiteral(" 8M "), QStringLiteral("8000K"),
                  QStringLiteral("2.5M"), QStringLiteral("2500000")}) {
                RemoraConfig cfg;
                cfg.mirror.videoBitRate = pinned;
                const ResolvedConfig rc = resolve(cfg, backend);
                QCOMPARE(rc.videoBitRate, pinned);
                const QStringList a = buildMirrorArgv(rc, QStringLiteral("dev:5555")).second;
                QCOMPARE(a.filter(QStringLiteral("--video-bit-rate")),
                         (QStringList{QStringLiteral("--video-bit-rate=%1").arg(pinned)}));
            }
        }
    }

    // Every profile's app-menu folder carries its own PIP entry, so two profiles can have a PIP up
    // at once. The TITLE is what separates them (cmdPip toggles by matching it): with a shared
    // title, launching profile B's entry while A's PIP is up would close A's and open nothing.
    // The app_id must NOT be per-profile — one constant class is what lets a single
    // KWin/Krohnkite rule cover every PIP, which is the whole reason the class exists.
    void pipWindowTitleIsPerProfileButTheClassIsNot() {
        const ResolvedConfig rc = resolve(RemoraConfig{}, Backend::Remote);
        const auto [envA, a] = buildPipMirrorArgv(rc, QStringLiteral("dev:5555"),
                                                  QStringLiteral("Android 16"));
        const auto [envB, b] = buildPipMirrorArgv(rc, QStringLiteral("dev:5556"),
                                                  QStringLiteral("Android 17"));

        QVERIFY(a.contains(QStringLiteral("--window-title=Remora PIP — Android 16")));
        QVERIFY(b.contains(QStringLiteral("--window-title=Remora PIP — Android 17")));
        QVERIFY(a.contains(QStringLiteral("--app-id=remora-pip")));
        QVERIFY(b.contains(QStringLiteral("--app-id=remora-pip")));
        Q_UNUSED(envA);
        Q_UNUSED(envB);

        // The builder and the toggle must agree on the title, or the toggle silently never matches
        // and every press opens another window.
        QVERIFY(a.contains(QStringLiteral("--window-title=%1")
                               .arg(pipWindowTitle(QStringLiteral("Android 16")))));
        QCOMPARE(pipWindowTitle(QString()), QStringLiteral("Remora PIP"));
    }

    // The host side of the container's one -p publish, or nothing.
    static QString adbPublish(const ResolvedConfig &rc) {
        const QStringList a = buildDockerRunArgv(rc);
        const int i = a.indexOf(QStringLiteral("-p"));
        return i < 0 ? QString() : a.value(i + 1);
    }

    // adb is a root shell into the device, so where its port is published is a security decision.
    // A bare instance is only ever reached from this machine: publish on loopback, not on every
    // interface the host has. Remote is reached from another machine, so it keeps publishing
    // everywhere; adb_bind= overrides either, and macvlan publishes nothing at all.
    void adbPublishedOnLoopbackForBare() {
        SKIP_ON_WINDOWS("bare's publish, and Windows has no bare");
        RemoraConfig cfg;
        QCOMPARE(adbPublish(resolve(cfg, Backend::Bare)), QStringLiteral("127.0.0.1:5555:5556"));
        QCOMPARE(resolve(cfg, Backend::Bare).target, QStringLiteral("localhost:5555"));
        RemoraConfig open;
        open.backend.adbBindAddress = QStringLiteral("0.0.0.0");
        QCOMPARE(adbPublish(resolve(open, Backend::Bare)), QStringLiteral("5555:5556"));
        RemoraConfig mv;
        mv.network.networkMode = QStringLiteral("macvlan");
        QVERIFY(adbPublish(resolve(mv, Backend::Bare)).isEmpty());
    }
    void adbPublishedEverywhereForRemote() {
        RemoraConfig cfg;
        cfg.backend.sshHost = QStringLiteral("me@dockerhost");
        QCOMPARE(adbPublish(resolve(cfg, Backend::Remote)), QStringLiteral("5555:5556"));
        RemoraConfig narrow;
        narrow.backend.sshHost = QStringLiteral("me@dockerhost");
        narrow.backend.adbBindAddress = QStringLiteral("10.0.0.2");
        QCOMPARE(adbPublish(resolve(narrow, Backend::Remote)),
                 QStringLiteral("10.0.0.2:5555:5556"));
    }

    // A quoted remorarc value keeps its padding, and every consumer compares the mode exactly, so
    // an untrimmed " macvlan " used to deploy a bridged container without a word (bd remora-yqqb).
    void paddedNetworkModeResolvesToTheModeItNames() {
        RemoraConfig cfg;
        cfg.backend.sshHost = QStringLiteral("me@dockerhost");
        cfg.network.networkMode = QStringLiteral(" macvlan ");
        cfg.network.macvlanIp = QStringLiteral("192.0.2.77");
        const ResolvedConfig r = resolve(cfg, Backend::Remote);
        QCOMPARE(r.networkMode, QStringLiteral("macvlan"));
        QCOMPARE(r.target, QStringLiteral("192.0.2.77:5556"));
        QVERIFY(adbPublish(r).isEmpty());
        cfg.network.networkMode = QStringLiteral("\tmacvlan\n");
        QCOMPARE(resolve(cfg, Backend::Remote).networkMode, QStringLiteral("macvlan"));
        cfg.network.networkMode = QStringLiteral(" bridge ");
        QCOMPARE(resolve(cfg, Backend::Remote).networkMode, QStringLiteral("bridge"));
        // Trimming is not matching: a longer name that contains the mode is still not the mode.
        cfg.network.networkMode = QStringLiteral("macvlan2");
        QVERIFY(resolve(cfg, Backend::Remote).networkMode != QLatin1String("macvlan"));
    }
    void paddedNetworkModeResolvesOnBare() {
        SKIP_ON_WINDOWS("bare's target, and Windows has no bare");
        RemoraConfig cfg;
        cfg.network.networkMode = QStringLiteral(" macvlan ");
        cfg.network.macvlanIp = QStringLiteral("192.0.2.77");
        const ResolvedConfig r = resolve(cfg, Backend::Bare);
        QCOMPARE(r.networkMode, QStringLiteral("macvlan"));
        QCOMPARE(r.target, QStringLiteral("192.0.2.77:5556"));
        QCOMPARE(r.dockerNetwork.value_or(QString()), QStringLiteral("lan"));
        // A blank mode is unset: the default bridge, published on loopback, no LAN address kept.
        cfg.network.networkMode = QStringLiteral("  ");
        const ResolvedConfig blank = resolve(cfg, Backend::Bare);
        QCOMPARE(blank.networkMode, QStringLiteral("bridge"));
        QCOMPARE(blank.target, QStringLiteral("localhost:5555"));
        QVERIFY(!blank.macvlanIp.has_value());
        cfg.network.networkMode = QString();
        QCOMPARE(resolve(cfg, Backend::Bare).networkMode, QStringLiteral("bridge"));
    }

    // bd remora-hsdz. Guest mode has no host GPU in the container, so the VAAPI HEVC encoder has
    // nothing to open and the session never produces a frame. The default h265 must resolve to
    // h264 there — and say why — so the hwc2 vector pins the software AVC encoder instead.
    void guestModeResolvesH264() {
        RemoraConfig cfg;
        cfg.gpu.mode = GpuMode::Guest;
        cfg.image.imageTag = QStringLiteral("remora24:x86_64-gapps-wv-hwc2");
        const ResolvedConfig g = resolve(cfg, Backend::Bare);
        QCOMPARE(g.videoCodec, QStringLiteral("h264"));
        QVERIFY(g.videoCodecFallback.has_value());
        QVERIFY(g.videoCodecFallback->contains(QStringLiteral("gpu_mode=guest")));
        const auto [env, argv] = buildMirrorArgv(g, QStringLiteral("dev:5555"), false);
        QVERIFY(argv.contains(QStringLiteral("--video-encoder=c2.android.avc.encoder")));
        for (const QString &a : argv) QVERIFY2(!a.startsWith(QStringLiteral("--video-codec")), qPrintable(a));
        Q_UNUSED(env);
        // Host mode keeps the h265 default.
        cfg.gpu.mode = GpuMode::Host;
        QCOMPARE(resolve(cfg, Backend::Bare).videoCodec, QStringLiteral("h265"));
    }

    // bd remora-e5x.4. h265 resolves to c2.remora.vaapi.hevc.encoder, the image's ONLY HEVC
    // encoder (it ships no software one), so on a host with no VA encode entrypoint that component
    // cannot start and the mirror never connects — the symptom being a mirror that exits
    // immediately. A host whose only GPU is NVIDIA is exactly that: its VA driver is NVDEC,
    // decode-only. Downgrade to h264, which the image can always encode.
    void h265FallsBackToH264WithoutVaEncode() {
        // The predicate itself: NVIDIA is the case that matters, and it is NOT merely "no VA
        // driver" — NVIDIA has one, it just has no encoder.
        QVERIFY(driverHasVaEncode(QStringLiteral("xe")));
        QVERIFY(driverHasVaEncode(QStringLiteral("i915")));
        QVERIFY(driverHasVaEncode(QStringLiteral("amdgpu")));
        QVERIFY(!driverHasVaEncode(QStringLiteral("nvidia")));
        QVERIFY(!driverHasVaEncode(QStringLiteral("nouveau")));  // unknown => conservative

        RemoraConfig cfg;
        cfg.mirror.videoCodec = QStringLiteral("h265");
        cfg.gpu.mode = GpuMode::Host;

        HostCapabilities nvidiaOnly;
        nvidiaOnly.hostRenderNode = QStringLiteral("/dev/dri/renderD128");
        nvidiaOnly.hostRenderDriver = QStringLiteral("nvidia");
        const ResolvedConfig nv = resolve(cfg, Backend::Bare, nvidiaOnly);
        QCOMPARE(nv.videoCodec, QStringLiteral("h264"));
        QVERIFY(nv.videoCodecFallback.has_value());  // and it says why
        // The whole point: no VAAPI encoder is pinned, so the mirror can actually start.
        const auto [nenv, nargv] = buildMirrorArgv(nv, QStringLiteral("dev:5555"), false);
        QVERIFY(!nargv.contains(QStringLiteral("--video-encoder=c2.remora.vaapi.hevc.encoder")));

        // An Intel host keeps h265 — the downgrade must not fire where encode exists.
        HostCapabilities intel;
        intel.hostRenderNode = QStringLiteral("/dev/dri/renderD129");
        intel.hostRenderDriver = QStringLiteral("xe");
        const ResolvedConfig ix = resolve(cfg, Backend::Bare, intel);
        QCOMPARE(ix.videoCodec, QStringLiteral("h265"));
        QVERIFY(!ix.videoCodecFallback.has_value());

        // An explicit va_driver= is the user asserting a capability the probe cannot see; trust it.
        cfg.gpu.vaDriver = QStringLiteral("nvidia");
        QCOMPARE(resolve(cfg, Backend::Bare, nvidiaOnly).videoCodec, QStringLiteral("h265"));
    }

    // An h265 profile must get an h265 PIP, hardware encoder included. This once forced h264 on the
    // belief that the hardware HEVC encoder is single-instance. It is not: measured on the live
    // A16 instance, a second VAAPI HEVC session alongside the full-res mirror initialises and runs
    // (the component is created, "vaInitialize() OK on renderD129",
    // "VaapiVideoEncoder ready: coded=960x512") — two HEVC sessions plus a software one at once.
    void pipMirrorArgvInheritsTheSelectedCodec() {
        RemoraConfig cfg;
        cfg.mirror.videoCodec = QStringLiteral("h265");
        cfg.gpu.mode = GpuMode::Host;  // guest mode resolves h264 (bd remora-hsdz)
        const ResolvedConfig rc = resolve(cfg, Backend::Remote);
        const auto [menv, m] = buildMirrorArgv(rc, QStringLiteral("dev:5555"), false);
        const auto [penv, p] = buildPipMirrorArgv(rc, QStringLiteral("dev:5555"));

        // Whatever codec/encoder the mirror was given, the PIP carries the same tokens.
        const auto video = [](const QStringList &v) {
            QStringList out;
            for (const QString &x : v)
                if (x.startsWith(QStringLiteral("--video-codec"))
                    || x.startsWith(QStringLiteral("--video-encoder")))
                    out << x;
            return out;
        };
        QVERIFY(p.contains(QStringLiteral("--video-codec=h265")));
        QCOMPARE(video(p), video(m));

        // …but still capped: inheriting the codec must not drag the mirror's bit rate in with it.
        QVERIFY(p.contains(QStringLiteral("--video-bit-rate=6M")));
        QVERIFY(p.contains(QStringLiteral("--max-size=960")));
    }

    // ── Remora's own Linux guest (bd remora-7oih.5) ──
    // Golden: how QEMU is started is the guest's whole contract with the host, as the docker argv
    // is the container's. The loopback-only forwards are a security property, not a detail.
    void guestQemuArgvIsTheContract() {
        GuestLaunch g;
        g.qemu = QStringLiteral("qemu-system-x86_64");
        g.firmwareDir = QStringLiteral("C:/Remora/qemu/share");
        g.accel = QStringLiteral("whpx");
        g.memoryMb = 6144;
        g.cpus = 4;
        g.kernel = QStringLiteral("C:/Remora/guest/vmlinuz");
        g.cmdline = QStringLiteral("root=/dev/vda rw");
        g.systemDisk = QStringLiteral("C:/state/system-overlay.qcow2");
        g.dataDisk = QStringLiteral("C:/state/data,1.qcow2");  // a comma QEMU must not split on
        g.sshPort = 47022;
        g.adbLocalFirst = 47555;
        g.adbCount = 2;
        g.qmpPort = 47021;
        g.authorizedKey = QStringLiteral("C:/state,guest/client.pub");
        g.hostKey = QStringLiteral("C:/state,guest/ssh_host_ed25519_key");
        g.consoleLog = QStringLiteral("C:/state/console.log");
        const QStringList want{
            "qemu-system-x86_64", "-name", "remora-guest", "-accel", "whpx",
            "-machine", "q35", "-cpu", "max,vmx=off,svm=off", "-smp", "4", "-m", "6144",
            "-nodefaults",
            "-no-user-config", "-display", "none", "-L", "C:/Remora/qemu/share",
            "-kernel", "C:/Remora/guest/vmlinuz", "-append", "root=/dev/vda rw",
            "-drive", "file=C:/state/system-overlay.qcow2,if=virtio,format=qcow2",
            "-drive", "file=C:/state/data,,1.qcow2,if=virtio,format=qcow2,discard=unmap,"
                      "detect-zeroes=unmap",
            "-netdev", "user,id=n0,hostfwd=tcp:127.0.0.1:47022-:22,"
                       "hostfwd=tcp:127.0.0.1:47555-:5555,hostfwd=tcp:127.0.0.1:47556-:5556",
            "-device", "virtio-net-pci,netdev=n0,romfile=", "-device", "virtio-rng-pci",
            "-fw_cfg", "name=opt/remora/authorized_key,file=C:/state,,guest/client.pub",
            "-fw_cfg", "name=opt/remora/host_key,file=C:/state,,guest/ssh_host_ed25519_key",
            "-serial", "file:C:/state/console.log", "-monitor", "none",
            "-qmp", "tcp:127.0.0.1:47021,server=on,wait=off"};
        QCOMPARE(buildGuestQemuArgv(g), want);
        // The retry for a guest WHPX's own interrupt controller does not boot: QEMU's, and the
        // CPU model as it was before, with nothing else changed.
        g.qemuIrqchip = true;
        QStringList fallback = want;
        fallback[fallback.indexOf(QStringLiteral("-accel")) + 1] = "whpx,kernel-irqchip=off";
        fallback[fallback.indexOf(QStringLiteral("-cpu")) + 1] = "max";
        QCOMPARE(buildGuestQemuArgv(g), fallback);
        // KVM passes the CPU through; an initramfs, when an image ships one, is handed over.
        // The retry is WHPX's alone.
        g.accel = QStringLiteral("kvm");
        g.initrd = QStringLiteral("/img/initramfs");
        const QStringList kvm = buildGuestQemuArgv(g);
        QVERIFY(kvm.join(' ').contains(QStringLiteral("-accel kvm -machine q35 -cpu host")));
        QVERIFY(kvm.join(' ').contains(QStringLiteral("-initrd /img/initramfs -append")));

        g.accel = QStringLiteral("tcg");
        const QStringList emulated = buildGuestQemuArgv(g);
        QVERIFY(emulated.join(' ').contains(
            QStringLiteral("-accel tcg,thread=multi -machine q35 -cpu max -smp")));

        // The video prototype's QEMU keeps its own interrupt controller and CPU either way.
        g.accel = QStringLiteral("whpx");
        g.videoDisplay = QStringLiteral("sdl,gl=on");
        const QStringList videoFallback = buildGuestQemuArgv(g);
        QCOMPARE(videoFallback.value(videoFallback.indexOf(QStringLiteral("-accel")) + 1), "whpx");
        QCOMPARE(videoFallback.value(videoFallback.indexOf(QStringLiteral("-cpu")) + 1), "host");
        g.qemuIrqchip = false;
        const QStringList video = buildGuestQemuArgv(g);
        QCOMPARE(video.value(video.indexOf(QStringLiteral("-name")) + 1), "remora-guest-video");
        QCOMPARE(video.value(video.indexOf(QStringLiteral("-display")) + 1), "sdl,gl=on");
        QCOMPARE(video.value(video.indexOf(QStringLiteral("-accel")) + 1), "whpx");
        QCOMPARE(video.value(video.indexOf(QStringLiteral("-cpu")) + 1), "host");
        QCOMPARE(video.value(video.indexOf(QStringLiteral("-append")) + 1),
                 "root=/dev/vda rw clearcpuid=xsavec");
        QVERIFY(video.contains(QStringLiteral("virtio-gpu-gl-pci,blob=on,hostmem=4G,venus=on,romfile=")));

        g.disableXsave = true;
        const QStringList videoRetry = buildGuestQemuArgv(g);
        QCOMPARE(videoRetry.value(videoRetry.indexOf(QStringLiteral("-append")) + 1),
                 "root=/dev/vda rw clearcpuid=xsave");
        QCOMPARE(videoRetry.value(videoRetry.indexOf(QStringLiteral("-accel")) + 1), "whpx");
        QCOMPARE(videoRetry.value(videoRetry.indexOf(QStringLiteral("-display")) + 1), "sdl,gl=on");

        g.videoDisplay.clear();
        const QStringList compatibility = buildGuestQemuArgv(g);
        QCOMPARE(compatibility.value(compatibility.indexOf(QStringLiteral("-append")) + 1),
                 "root=/dev/vda rw clearcpuid=xsave");
        g.accel = QStringLiteral("tcg");
        const QStringList tcg = buildGuestQemuArgv(g);
        QCOMPARE(tcg.value(tcg.indexOf(QStringLiteral("-append")) + 1), "root=/dev/vda rw");
    }

    void detectsAnEarlyXsavePanicInTheGuestConsole() {
        const QString trace = QStringLiteral(
            "RIP: 0010:fpstate_reset+0x1a/0xa0\r\n"
            "Call Trace:\r\n"
            " fpu__init_system_xstate+0x1507/0x1630\r\n");
        const QString panic = QStringLiteral("Kernel panic - not syncing: Attempted to kill the idle task!\r\n");
        QVERIFY(guestXsaveInitPanicked(trace + panic));
        QVERIFY(!guestXsaveInitPanicked(trace));
        QVERIFY(!guestXsaveInitPanicked(panic));
        QVERIFY(!guestXsaveInitPanicked(trace + panic + panic));
    }

    // Where this machine's docker is the guest (Windows), a profile with no ssh_host is the guest:
    // remote, reached by its reserved name, with adb on the loopback port QEMU forwards to the
    // one the profile publishes in the guest. Nowhere else does any of that change.
    void blankHostIsTheGuestWhereLocalDockerIsTheGuest() {
        const std::optional<ManagedHost> before = managedHost(guestAlias());
        const auto restore = qScopeGuard([&] {
            forgetManagedHost(guestAlias());
            if (before) registerManagedHost(*before);
        });
        ManagedHost h;
        h.alias = guestAlias();
        h.user = QStringLiteral("remora");
        h.sshPort = 47022;
        h.identityFile = QStringLiteral("/state/client");
        h.knownHostsFile = QStringLiteral("/state/known_hosts");
        h.adbLocalFirst = 47555;
        h.adbCount = 20;
        registerManagedHost(h);
        const RemoraConfig blank;
        {
            const ScopedLocalDockerIsGuest daemon(false);
            QCOMPARE(inferBackend(blank), Backend::Bare);
            QCOMPARE(resolve(blank, Backend::Bare).target, QStringLiteral("localhost:5555"));
        }
        {
            const ScopedLocalDockerIsGuest guest(true);
            QCOMPARE(inferBackend(blank), Backend::Remote);
            QCOMPARE(backendFromString(QStringLiteral("bare")), Backend::Remote);
            const ResolvedConfig rc = resolve(blank, Backend::Bare);
            QCOMPARE(rc.sshHost.value_or(QString()), guestAlias());
            QCOMPARE(rc.target, QStringLiteral("127.0.0.1:47555"));
            // A real host stays a real host, guest or no guest.
            RemoraConfig named;
            named.backend.sshHost = QStringLiteral("me@nas");
            QCOMPARE(resolve(named, Backend::Remote).target, QStringLiteral("nas:5555"));
        }
        forgetManagedHost(guestAlias());
        // Unregistered, the name stays a name: the deploy path provisions before dialling it.
        RemoraConfig guest;
        guest.backend.sshHost = guestAlias();
        QCOMPARE(resolve(guest, Backend::Remote).target, QStringLiteral("remora-guest:5555"));
    }

    // A wrong answer here deploys to the wrong machine: the host decides only where backend= is
    // unset, and a host of nothing but whitespace is no host.
    void backendComesFromTheKeyThenFromTheHost() {
        RemoraConfig hostOnly;
        hostOnly.backend.sshHost = QStringLiteral("me@nas");
        RemoraConfig whitespaceHost;
        whitespaceHost.backend.sshHost = QStringLiteral(" \t\n ");
        RemoraConfig bareWithHost;
        bareWithHost.backend.backend = Backend::Bare;
        bareWithHost.backend.sshHost = QStringLiteral("me@nas");
        RemoraConfig bareOnly;
        bareOnly.backend.backend = Backend::Bare;
        {
            const ScopedLocalDockerIsGuest daemon(false);
            QCOMPARE(inferBackend(hostOnly), Backend::Remote);
            QCOMPARE(inferBackend(whitespaceHost), Backend::Bare);
            QCOMPARE(inferBackend(bareWithHost), Backend::Bare);
            QCOMPARE(inferBackend(bareOnly), Backend::Bare);
        }
        {
            // Bare is the guest over ssh here, explicit or inferred.
            const ScopedLocalDockerIsGuest guest(true);
            QCOMPARE(inferBackend(hostOnly), Backend::Remote);
            QCOMPARE(inferBackend(whitespaceHost), Backend::Remote);
            QCOMPARE(inferBackend(bareWithHost), Backend::Remote);
            QCOMPARE(inferBackend(bareOnly), Backend::Remote);
        }
    }

    // A profile may name the guest bare, as user@alias, or with stray whitespace; any other name is
    // no managed host. A blank ssh_host is the guest only where the local docker is the guest.
    void managedHostLooksUpByAliasOrUserAtAlias() {
        const std::optional<ManagedHost> before = managedHost(guestAlias());
        const auto restore = qScopeGuard([&] {
            forgetManagedHost(guestAlias());
            if (before) registerManagedHost(*before);
        });
        ManagedHost h;
        h.alias = guestAlias();
        h.user = QStringLiteral("remora");
        h.sshPort = 47022;
        registerManagedHost(h);
        QVERIFY(managedHost(guestAlias()).has_value());
        QVERIFY(managedHost(QStringLiteral("remora@") + guestAlias()).has_value());
        QVERIFY(managedHost(QStringLiteral("  ") + guestAlias() + QStringLiteral(" ")).has_value());
        QCOMPARE(managedHost(QStringLiteral("remora@") + guestAlias())->sshPort, 47022);
        QVERIFY(!managedHost(QStringLiteral("me@nas")).has_value());
        {
            const ScopedLocalDockerIsGuest guest(true);
            QCOMPARE(dockerHostOf(QString()), guestAlias());
        }
        {
            const ScopedLocalDockerIsGuest daemon(false);
            QCOMPARE(dockerHostOf(QString()), QString());
        }
        QCOMPARE(dockerHostOf(QStringLiteral(" me@nas ")), QStringLiteral("me@nas"));
        forgetManagedHost(guestAlias());
        QVERIFY(!managedHost(guestAlias()).has_value());
    }

    // A padded ssh_host (a quoted remorarc value keeps its spaces) is the host it names: ssh,
    // docker and the adb target all get the trimmed name, and whitespace alone is blank.
    void paddedSshHostIsTrimmedForRemote() {
        const std::optional<ManagedHost> before = managedHost(guestAlias());
        const auto restore = qScopeGuard([&] {
            forgetManagedHost(guestAlias());
            if (before) registerManagedHost(*before);
        });
        {
            const ScopedLocalDockerIsGuest daemon(false);
            RemoraConfig padded;
            padded.backend.sshHost = QStringLiteral(" me@nas ");
            const ResolvedConfig rc = resolve(padded, Backend::Remote);
            QCOMPARE(rc.sshHost.value_or(QString()), QStringLiteral("me@nas"));
            QCOMPARE(rc.target, QStringLiteral("nas:5555"));
            RemoraConfig bare;
            bare.backend.sshHost = QStringLiteral("\tnas\n");
            const ResolvedConfig rb = resolve(bare, Backend::Remote);
            QCOMPARE(rb.sshHost.value_or(QString()), QStringLiteral("nas"));
            QCOMPARE(rb.target, QStringLiteral("nas:5555"));
            RemoraConfig spaces;
            spaces.backend.sshHost = QStringLiteral("   ");
            const ResolvedConfig rs = resolve(spaces, Backend::Remote);
            QCOMPARE(rs.sshHost.value_or(QStringLiteral("unset")), QString());
            QCOMPARE(rs.target, QStringLiteral("localhost:5555"));
        }
        {
            const ScopedLocalDockerIsGuest guest(true);
            forgetManagedHost(guestAlias());
            RemoraConfig spaces;
            spaces.backend.sshHost = QStringLiteral("   ");
            const ResolvedConfig rs = resolve(spaces, Backend::Remote);
            QCOMPARE(rs.sshHost.value_or(QString()), guestAlias());
            QCOMPARE(rs.target, QStringLiteral("remora-guest:5555"));
            RemoraConfig padded;
            padded.backend.sshHost = QStringLiteral(" me@nas ");
            QCOMPARE(resolve(padded, Backend::Remote).target, QStringLiteral("nas:5555"));
        }
    }

    void managedAdbPortsCoverOnlyTheForwardedRange() {
        ManagedHost h;
        h.adbLocalFirst = 47555;
        h.adbCount = 20;
        QCOMPARE(managedAdbPort(h, 5555), std::optional<int>(47555));
        QCOMPARE(managedAdbPort(h, 5574), std::optional<int>(47574));
        QCOMPARE(managedAdbPort(h, 5575), std::optional<int>());
        QCOMPARE(managedAdbPort(h, 5554), std::optional<int>());
        QCOMPARE(managedSshDestination(h), QStringLiteral("127.0.0.1"));
        h.user = QStringLiteral("remora");
        QCOMPARE(managedSshDestination(h), QStringLiteral("remora@127.0.0.1"));
        QCOMPARE(managedSshOptions(h, false).first(), QStringLiteral("-p"));
        QCOMPARE(managedSshOptions(h, true).first(), QStringLiteral("-P"));
    }

    // The whole option list, in order, for both tools: ssh and scp differ only in the port flag.
    void managedSshOptionsAreGoldenForSshAndScp() {
        ManagedHost h;
        h.sshPort = 47022;
        h.identityFile = QStringLiteral("/state/client");
        h.knownHostsFile = QStringLiteral("/state/known_hosts");
        const QStringList ssh = {
            QStringLiteral("-p"), QStringLiteral("47022"),
            QStringLiteral("-i"), QStringLiteral("/state/client"),
            QStringLiteral("-o"), QStringLiteral("IdentitiesOnly=yes"),
            QStringLiteral("-o"), QStringLiteral("BatchMode=yes"),
            QStringLiteral("-o"), QStringLiteral("StrictHostKeyChecking=yes"),
            QStringLiteral("-o"), QStringLiteral("UserKnownHostsFile=/state/known_hosts")};
        const QStringList scp = {
            QStringLiteral("-P"), QStringLiteral("47022"),
            QStringLiteral("-i"), QStringLiteral("/state/client"),
            QStringLiteral("-o"), QStringLiteral("IdentitiesOnly=yes"),
            QStringLiteral("-o"), QStringLiteral("BatchMode=yes"),
            QStringLiteral("-o"), QStringLiteral("StrictHostKeyChecking=yes"),
            QStringLiteral("-o"), QStringLiteral("UserKnownHostsFile=/state/known_hosts")};
        QCOMPARE(managedSshOptions(h, false), ssh);
        QCOMPARE(managedSshOptions(h, true), scp);
    }

    // ── The Windows Start-menu folder (bd remora-7oih) ──
    // The app list is remora-app-menu.sh's awk contract: a marker, the name (spaces and all), the
    // package last. Anything else on the client's stdout is not an app.
    void listAppsParsesTheMenuContract() {
        const QVector<ListedApp> apps = parseListApps(QStringLiteral(
            "[server] listing apps\n"
            " * Google Play Store  com.android.vending\r\n"
            " - Chrome   com.android.chrome\n"
            " - NoPackage  nodots\n"
            "   *  Files by Google  com.google.android.apps.nbu.files  \n"
            "* lone.package.only\n"));
        QCOMPARE(apps.size(), 3);
        QCOMPARE(apps[0].name, QStringLiteral("Google Play Store"));
        QCOMPARE(apps[0].pkg, QStringLiteral("com.android.vending"));
        QCOMPARE(apps[1].name, QStringLiteral("Chrome"));
        QCOMPARE(apps[2].name, QStringLiteral("Files by Google"));
        QCOMPARE(apps[2].pkg, QStringLiteral("com.google.android.apps.nbu.files"));
    }

    // The package, not the name, is the app: two installs that share a label are two entries.
    void listAppsKeepsAppsSharingADisplayName() {
        const QVector<ListedApp> apps = parseListApps(QStringLiteral(
            " - Notes  org.example.notes\n"
            " - Notes  org.example.quicknotes\n"));
        QCOMPARE(apps.size(), 2);
        QStringList pkgs;
        for (const ListedApp &a : apps) {
            QCOMPARE(a.name, QStringLiteral("Notes"));
            pkgs << a.pkg;
        }
        pkgs.sort();
        QCOMPARE(pkgs, (QStringList{QStringLiteral("org.example.notes"),
                                    QStringLiteral("org.example.quicknotes")}));
    }

    // A shortcut's arguments are one command line, which the program's argv parser
    // (CommandLineToArgvW, and Qt's on Windows) splits back up: these are its rules, golden.
    void windowsArgumentsSurviveTheRoundTrip() {
        QCOMPARE(windowsQuoteArg(QStringLiteral("com.a")), QStringLiteral("com.a"));
        QCOMPARE(windowsQuoteArg(QStringLiteral("My Phone")), QStringLiteral("\"My Phone\""));
        QCOMPARE(windowsQuoteArg(QString()), QStringLiteral("\"\""));
        QCOMPARE(windowsQuoteArg(QStringLiteral("say \"hi\"")),
                 QStringLiteral("\"say \\\"hi\\\"\""));
        // Backslashes are literal, except before a quote, including the closing one.
        QCOMPARE(windowsQuoteArg(QStringLiteral("C:\\dir\\x")), QStringLiteral("C:\\dir\\x"));
        QCOMPARE(windowsQuoteArg(QStringLiteral("C:\\my dir\\")),
                 QStringLiteral("\"C:\\my dir\\\\\""));
        QCOMPARE(windowsQuoteArg(QStringLiteral("a\\\"b")), QStringLiteral("\"a\\\\\\\"b\""));
        QCOMPARE(windowsArgs({QStringLiteral("app"), QStringLiteral("My Phone"),
                              QStringLiteral("com.a"), QStringLiteral("--title"),
                              QStringLiteral("App A")}),
                 QStringLiteral("app \"My Phone\" com.a --title \"App A\""));
    }

    void windowsFileNamesAreOnesWindowsAccepts() {
        QCOMPARE(windowsFileName(QStringLiteral("Android 16")), QStringLiteral("Android 16"));
        QCOMPARE(windowsFileName(QStringLiteral("Phone: Pro?")), QStringLiteral("Phone_ Pro_"));
        QCOMPARE(windowsFileName(QStringLiteral("a/b\\c|d*")), QStringLiteral("a_b_c_d_"));
        QCOMPARE(windowsFileName(QStringLiteral("Done. ")), QStringLiteral("Done"));
        QCOMPARE(windowsFileName(QStringLiteral("CON")), QStringLiteral("CON_"));
        QCOMPARE(windowsFileName(QStringLiteral("nul.txt")), QStringLiteral("nul_.txt"));
        QCOMPARE(windowsFileName(QStringLiteral("Console")), QStringLiteral("Console"));
        QCOMPARE(windowsFileName(QString()), QStringLiteral("_"));
        QCOMPARE(windowsFileName(QString(300, QLatin1Char('x'))).size(), 100);
        QCOMPARE(windowsFileName(QStringLiteral("Com1.Tar.Gz")), QStringLiteral("Com1_.Tar.Gz"));
        QCOMPARE(windowsFileName(QStringLiteral("Console.txt")), QStringLiteral("Console.txt"));
        QCOMPARE(windowsFileName(QStringLiteral("Lpt9.\nlog")), QStringLiteral("Lpt9_._log"));
        QCOMPARE(windowsFileName(QStringLiteral("PRN.")), QStringLiteral("PRN_"));
        QCOMPARE(windowsFileName(QStringLiteral("NUL.") + QString(96, QLatin1Char('x'))),
                 QStringLiteral("NUL_.") + QString(95, QLatin1Char('x')));
        QCOMPARE(windowsFileName(QStringLiteral("AUX.") + QString(94, QLatin1Char('x')) +
                                 QStringLiteral(".x")),
                 QStringLiteral("AUX_.") + QString(94, QLatin1Char('x')));
        for (const QString &name : {QStringLiteral("CON"), QStringLiteral("nul.txt"),
                                    QStringLiteral("Com1.Tar.Gz")}) {
            const QString shortcut = windowsFileName(name) + QStringLiteral(".lnk");
            QCOMPARE(windowsFileName(shortcut), shortcut);
        }
    }

    void windowsFileNamesStayValidAfterTruncation_data() {
        QTest::addColumn<QString>("name");
        QTest::addColumn<QString>("expected");
        const QString x98(98, QLatin1Char('x'));
        const QString x99 = x98 + QLatin1Char('x');
        const QString face = QStringLiteral("\U0001F600");
        const QString devicePrefix = QStringLiteral("NUL.") + QString(94, QLatin1Char('x'));
        QTest::newRow("dot") << x99 + QStringLiteral(".suffix") << x99;
        QTest::newRow("space") << x99 + QStringLiteral(" suffix") << x99;
        QTest::newRow("dot-before-space") << x98 + QStringLiteral(". suffix") << x98;
        QTest::newRow("split-pair") << x99 + face << x99;
        QTest::newRow("whole-pair") << x98 + face + QStringLiteral("suffix") << x98 + face;
        QTest::newRow("overlength") << QString(300, QLatin1Char('x')) << x99 + QLatin1Char('x');
        QTest::newRow("device-split-pair") << devicePrefix + face
                                          << QStringLiteral("NUL_.") + QString(94, QLatin1Char('x'));
        QTest::newRow("dots-only-prefix") << QString(100, QLatin1Char('.')) + QLatin1Char('x')
                                         << QStringLiteral("_");
    }

    void windowsFileNamesStayValidAfterTruncation() {
        QFETCH(QString, name);
        QFETCH(QString, expected);
        const QString result = windowsFileName(name);
        QCOMPARE(result, expected);
        QVERIFY(result.size() <= 100);
        QVERIFY(!result.isEmpty() && result.isValidUtf16());
    }

    void windowsFileNamesEscapeSuperscriptDevices() {
        for (const QString &prefix : {QStringLiteral("COM"), QStringLiteral("LPT")}) {
            for (const QChar digit : {QChar(0x00B9), QChar(0x00B2), QChar(0x00B3)}) {
                const QString name = prefix + digit;
                QCOMPARE(windowsFileName(name), name + QStringLiteral("_"));
                QCOMPARE(windowsFileName(name + QStringLiteral(".lnk")),
                         name + QStringLiteral("_.lnk"));
            }
        }

        const QString lptThree = QStringLiteral("lpt") + QChar(0x00B3);
        QCOMPARE(windowsFileName(lptThree + QStringLiteral(".TxT")),
                 lptThree + QStringLiteral("_.TxT"));
        QCOMPARE(windowsFileName(lptThree + QStringLiteral(".\nlog")),
                 lptThree + QStringLiteral("_._log"));
        QCOMPARE(windowsFileName(lptThree + QStringLiteral(". ")), lptThree + QStringLiteral("_"));

        const QString comOne = QStringLiteral("COM") + QChar(0x00B9);
        const QString lookalike = comOne + QStringLiteral("x");
        QCOMPARE(windowsFileName(lookalike), lookalike);
        QCOMPARE(windowsFileName(comOne + QStringLiteral(".") + QString(95, QLatin1Char('x'))),
                 comOne + QStringLiteral("_.") + QString(94, QLatin1Char('x')));
    }

    // The agent renders 192-pixel PNGs; Windows reads a PNG inside an .ico as it is.
    void icoWrapsThePngItWasGiven() {
        const QByteArray p = iconPng();
        const QByteArray ico = icoFromPng(p);
        QCOMPARE(ico.size(), 6 + 16 + p.size());
        QCOMPARE(ico.left(6), QByteArray("\0\0\1\0\1\0", 6));  // an icon, one image
        QCOMPARE(quint8(ico[6]), quint8(192));                   // width
        QCOMPARE(quint8(ico[7]), quint8(192));                   // height
        QCOMPARE(ico.mid(8, 6), QByteArray("\0\0\1\0\x20\0", 6));  // palette, reserved, planes, depth
        QCOMPARE(qFromLittleEndian<quint32>(ico.constData() + 14), quint32(p.size()));
        QCOMPARE(qFromLittleEndian<quint32>(ico.constData() + 18), quint32(22));  // where it starts
        QCOMPARE(ico.mid(22), p);
        const QByteArray squareIco = icoFromPng(pngWithDimensions(256, 256));
        QCOMPARE(squareIco.size(), ico.size());
        QCOMPARE(quint8(squareIco[6]), quint8(0));  // 0 means 256
        QCOMPARE(quint8(squareIco[7]), quint8(0));
        QVERIFY(icoFromPng(pngWithDimensions(300, 300)).isEmpty());
        QVERIFY(icoFromPng(pngWithDimensions(192, 257)).isEmpty());
        QVERIFY(icoFromPng(pngWithDimensions(257, 192)).isEmpty());
        QVERIFY(icoFromPng(QByteArray("GIF89a not a png at all")).isEmpty());
        QVERIFY(icoFromPng(QByteArray()).isEmpty());  // a failed render is an empty file

        const QByteArray tallPng = pngWithDimensions(192, 256);
        const QByteArray tallIco = icoFromPng(tallPng);
        QCOMPARE(tallIco.size(), 22 + tallPng.size());
        QCOMPARE(quint8(tallIco[6]), quint8(192));
        QCOMPARE(quint8(tallIco[7]), quint8(0));  // 0 means 256
        QCOMPARE(tallIco.mid(22), tallPng);
    }

    void icoChecksPngHeaderBounds_data() {
        QTest::addColumn<QByteArray>("input");

        const QByteArray valid = iconPng();
        QByteArray wrongTag = valid;
        wrongTag.replace(12, 4, "IDAT");
        QTest::newRow("truncated-height") << valid.left(23);
        QTest::newRow("wrong-first-chunk-tag") << wrongTag;
        QTest::newRow("zero-width") << pngWithDimensions(0, 192);
        QTest::newRow("zero-height") << pngWithDimensions(192, 0);
    }

    void icoChecksPngHeaderBounds() {
        QFETCH(QByteArray, input);
        QVERIFY(icoFromPng(input).isEmpty());
    }

    void icoRejectsInvalidPngChunks_data() {
        QTest::addColumn<QByteArray>("png");
        const QByteArray complete = iconPng();
        const qsizetype idat = 8 + 12 + 13;
        const qsizetype iend = complete.size() - 12;

        QTest::newRow("incomplete-IHDR") << complete.left(24);
        QTest::newRow("truncated-IHDR-CRC") << complete.left(idat - 1);
        QByteArray shortIhdr = complete;
        shortIhdr[11] = 12;
        shortIhdr.remove(28, 1);
        QTest::newRow("incorrect-IHDR-length") << shortIhdr;
        QByteArray hugeIdat = complete;
        hugeIdat.replace(idat, 4, QByteArray(4, '\xff'));
        QTest::newRow("chunk-length-exceeds-remaining") << hugeIdat;
        QTest::newRow("missing-IDAT") << (complete.left(idat) + complete.mid(iend));
        QTest::newRow("missing-IEND") << complete.left(iend);
        QTest::newRow("truncated-IEND") << complete.chopped(1);
        QByteArray nonemptyIend = complete;
        nonemptyIend[iend + 3] = 1;
        nonemptyIend.insert(iend + 8, '\0');
        QTest::newRow("nonempty-IEND") << nonemptyIend;
        QTest::newRow("bytes-after-IEND") << (complete + '\n');
    }

    void icoRejectsInvalidPngChunks() {
        QFETCH(QByteArray, png);
        QVERIFY(icoFromPng(png).isEmpty());
    }
};

QTEST_MAIN(TestBuilders)
#include "test_builders.moc"
